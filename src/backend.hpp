// SPDX-License-Identifier: MIT
// Internal: interface between the platform backends and the core.
#pragma once

#include <dirwatch/error.hpp>
#include <dirwatch/event.hpp>
#include <dirwatch/glob.hpp>
#include <dirwatch/options.hpp>

#include <expected>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <vector>

namespace dirwatch::detail {

namespace fs = std::filesystem;

/// What a backend reports. Backends report Renamed for every rename/move whose two halves they
/// could pair; the core decides per root whether that is Renamed, Moved, Created or Deleted.
struct RawEvent {
    Action action = Action::Modified;  // Created | Modified | Deleted | Renamed
    EntryType type = EntryType::Unknown;
    fs::path path;                     // absolute (new path for Renamed)
    fs::path old_path;                 // absolute, Renamed only
    std::optional<WatchId> source{};   // set: deliver only to this root; unset: route to every root
    bool metadata_only = false;        // Modified caused by attribute/xattr/owner change only
    bool scanned = false;              // Created from a scan of existing entries, not a live change
    bool closed_write = false;         // hint, not an event: `path` was closed after writing (settles it)
};

/// Implemented by the core. Thread-safe; backends call it from their own threads.
class Sink {
public:
    virtual void push(std::vector<RawEvent>&& events) = 0;
    virtual void report(Error error) = 0;

protected:
    ~Sink() = default;
};

/// Everything a backend needs to know about one root.
struct RootSpec {
    WatchId id = 0;
    fs::path root;  // canonical, absolute
    WatchOptions options;
    GlobSet exclude;  // compiled options.exclude

    /// Should a (non-root) directory below `root` be watched / descended into?
    [[nodiscard]] bool wants_directory(const fs::path& dir) const;
    /// Is `p` (absolute) something this root reports on? (Below the root, within the recursion
    /// depth, and not excluded.) `is_dir` only matters for directory-only ("name/") patterns.
    [[nodiscard]] bool in_scope(const fs::path& p, bool is_dir = false) const;
};

class Backend {
public:
    virtual ~Backend() = default;
    /// Begin watching. Events may arrive before add() returns (the core tolerates that). Events
    /// that arrive after remove() returns are dropped by the core's routing.
    virtual std::expected<void, Error> add(const RootSpec& spec) = 0;
    virtual void remove(WatchId id) = 0;
    /// Backends that keep a snapshot (Poll) compare it with the filesystem now and push the
    /// differences; returns false if the backend cannot (the core then reports a full scan).
    virtual bool rescan(WatchId) { return false; }
};

[[nodiscard]] std::expected<std::unique_ptr<Backend>, Error> make_native_backend(Sink& sink, const WatcherOptions& opts);
[[nodiscard]] std::unique_ptr<Backend> make_poll_backend(Sink& sink, const WatcherOptions& opts);

// ---- shared helpers ------------------------------------------------------------------------

/// lstat-based classification; Unknown if the entry no longer exists.
[[nodiscard]] EntryType entry_type(const fs::path& p) noexcept;
[[nodiscard]] bool exists_nofollow(const fs::path& p) noexcept;

/// '/'-separated UTF-8 path of `p` relative to `root`; nullopt if `p` is not strictly below `root`.
[[nodiscard]] std::optional<std::string> relative_utf8(const fs::path& p, const fs::path& root);

/// Report Created for everything inside `dir` (used for newly appeared directories).
void synthesize_children(const RootSpec& spec, const fs::path& dir, std::vector<RawEvent>& out);

/// Report Created (scanned) for everything in scope below the root, in chunks passed to `emit`.
void scan_existing(const RootSpec& spec, const std::function<void(std::vector<RawEvent>&&)>& emit);

/// A directory `to` arrived by a rename from `from`. If `from` was outside what `spec` reports on
/// (e.g. excluded) its contents were never reported, so report them now like a move-in.
void synthesize_if_newly_visible(const RootSpec& spec, const fs::path& from, const fs::path& to,
                                 std::vector<RawEvent>& out);

/// Depth-first walk below `dir` (not including `dir`), never following symlinks. `visit` returns
/// whether to descend into the entry (ignored for non-directories). A directory that cannot be
/// opened or read (e.g. it vanished mid-walk) is skipped without ending the walk; that matters
/// because std::recursive_directory_iterator turns into the end iterator on the first error.
/// Returns false only if `dir` itself cannot be opened. If `vanished` is given, it is set when a
/// listed subdirectory no longer existed by the time the walk reached it (the tree changed during
/// the walk, so the result mixes before and after).
bool walk_tree(const fs::path& dir, const std::function<bool(const fs::directory_entry&)>& visit,
               bool* vanished = nullptr);

#if defined(_WIN32)
/// Prefix with \\?\ when needed so deep trees work without the LongPathsEnabled policy.
[[nodiscard]] std::wstring win_long_path(const fs::path& p);
#endif

/// Maps an errno/Win32 error to an ErrorCode.
[[nodiscard]] ErrorCode classify(std::error_code ec) noexcept;

/// Run closures on a backend's own thread and wait for their result. The owner provides a
/// `wake` callable that interrupts its event loop, calls drain() from that loop, and calls close()
/// when the loop ends for any reason. After close(), and for anything still queued at that moment,
/// run() returns `on_closed()` instead of waiting forever for a thread that is gone.
class CommandQueue {
public:
    template <class F, class C>
    auto run(F&& f, C&& on_closed, const std::function<void()>& wake) -> std::invoke_result_t<F&> {
        using R = std::invoke_result_t<F&>;
        auto promise = std::make_shared<std::promise<R>>();
        auto fut = promise->get_future();
        Job job = [promise, f = std::forward<F>(f), c = std::forward<C>(on_closed)](bool closed) mutable {
            try {
                if constexpr (std::is_void_v<R>) {
                    closed ? c() : f();
                    promise->set_value();
                } else {
                    promise->set_value(closed ? R(c()) : R(f()));
                }
            } catch (...) {
                promise->set_exception(std::current_exception());
            }
        };
        bool queued = false;
        {
            std::lock_guard lk(mu_);
            if (!closed_) {
                q_.push_back(std::move(job));
                queued = true;
            }
        }
        if (queued) wake();
        else job(true);
        return fut.get();
    }

    void drain() { run_all(take(false), false); }
    void close() { run_all(take(true), true); }

private:
    using Job = std::function<void(bool closed)>;

    std::vector<Job> take(bool close) {
        std::vector<Job> work;
        std::lock_guard lk(mu_);
        if (close) closed_ = true;
        work.swap(q_);
        return work;
    }
    static void run_all(std::vector<Job> work, bool closed) {
        for (auto& w : work) w(closed);
    }

    std::mutex mu_;
    std::vector<Job> q_;
    bool closed_ = false;
};

}  // namespace dirwatch::detail

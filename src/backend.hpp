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
};

class Backend {
public:
    virtual ~Backend() = default;
    /// Begin watching. Events may arrive before add() returns (the core tolerates that). Events
    /// that arrive after remove() returns are dropped by the core's routing.
    virtual std::expected<void, Error> add(const RootSpec& spec) = 0;
    virtual void remove(WatchId id) = 0;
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

#if defined(_WIN32)
/// Prefix with \\?\ when needed so deep trees work without the LongPathsEnabled policy.
[[nodiscard]] std::wstring win_long_path(const fs::path& p);
#endif

/// Maps an errno/Win32 error to an ErrorCode.
[[nodiscard]] ErrorCode classify(std::error_code ec) noexcept;

/// Run closures on a backend's own thread and wait for their result. The owner provides a
/// `wake` callable that interrupts its event loop, and calls drain() from that loop.
class CommandQueue {
public:
    template <class F>
    auto run(F&& f, const std::function<void()>& wake) -> decltype(f()) {
        using R = decltype(f());
        auto task = std::make_shared<std::packaged_task<R()>>(std::forward<F>(f));
        auto fut = task->get_future();
        {
            std::lock_guard lk(mu_);
            q_.emplace_back([task] { (*task)(); });
        }
        wake();
        return fut.get();
    }
    void drain() {
        std::vector<std::function<void()>> work;
        {
            std::lock_guard lk(mu_);
            work.swap(q_);
        }
        for (auto& w : work) w();
    }

private:
    std::mutex mu_;
    std::vector<std::function<void()>> q_;
};

}  // namespace dirwatch::detail

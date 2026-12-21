// SPDX-License-Identifier: MIT
// Linux backend: one inotify watch per directory, one thread, eventfd for wake-ups.
#include "backend.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <map>
#include <thread>
#include <unordered_map>

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <unistd.h>

namespace dirwatch::detail {
namespace {

using Clock = std::chrono::steady_clock;

constexpr std::uint32_t kMask = IN_CREATE | IN_DELETE | IN_MODIFY | IN_ATTRIB | IN_MOVED_FROM | IN_MOVED_TO |
                                IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR | IN_DONT_FOLLOW | IN_EXCL_UNLINK;

// The two halves of a rename normally arrive in the same read(); this bounds how long we wait
// for IN_MOVED_TO before deciding the entry left the watched tree.
constexpr auto kMovePairWindow = std::chrono::milliseconds{25};

bool is_under(const fs::path::string_type& child, const fs::path::string_type& dir) {
    return child.size() > dir.size() && child.compare(0, dir.size(), dir) == 0 && child[dir.size()] == '/';
}

class InotifyBackend final : public Backend {
public:
    InotifyBackend(Sink& sink, int fd, int wake_fd) : sink_(sink), fd_(fd), wake_fd_(wake_fd) {
        thread_ = std::thread([this] { loop(); });
    }

    ~InotifyBackend() override {
        stop_.store(true);
        wake();
        thread_.join();
        ::close(fd_);
        ::close(wake_fd_);
    }

    std::expected<void, Error> add(const RootSpec& spec) override {
        return cmds_.run([&]() -> std::expected<void, Error> { return do_add(spec); },
                         [&]() -> std::expected<void, Error> { return std::unexpected(thread_gone(spec)); },
                         [this] { wake(); });
    }

    void remove(WatchId id) override {
        cmds_.run([&] {
            roots_.erase(id);
            prune();
        }, [] {}, [this] { wake(); });
    }

private:
    struct PendingMove {
        fs::path path;
        bool dir;
        Clock::time_point when;
    };

    static Error thread_gone(const RootSpec& spec) {
        return Error{.code = ErrorCode::BackendFailure, .path = spec.root, .watch = spec.id,
                     .detail = "inotify backend thread has stopped"};
    }

    void wake() const {
        const std::uint64_t one = 1;
        [[maybe_unused]] auto n = ::write(wake_fd_, &one, sizeof one);
    }

    // ---- watch bookkeeping (backend thread only) ----------------------------------------------

    std::error_code add_dir(const fs::path& dir) {
        const int wd = ::inotify_add_watch(fd_, dir.c_str(), kMask);
        if (wd < 0) return {errno, std::generic_category()};
        if (auto old = wd_path_.find(wd); old != wd_path_.end() && old->second != dir) path_wd_.erase(old->second.native());
        wd_path_[wd] = dir;
        path_wd_[dir.native()] = wd;
        return {};
    }

    /// Does any root want "closed after writing" hints (WatchOptions::settle)?
    [[nodiscard]] bool wants_close_hints() const {
        for (const auto& [_, r] : roots_)
            if (r.options.settle.count() > 0) return true;
        return false;
    }

    [[nodiscard]] bool wanted(const fs::path& dir) const {
        for (const auto& [_, r] : roots_)
            if (r.wants_directory(dir)) return true;
        return false;
    }

    /// Watch `dir` and every wanted directory below it. Returns the first error that should stop
    /// the operation (resource exhaustion); vanished/unreadable subdirectories are skipped.
    std::error_code watch_tree(const fs::path& dir) {
        if (auto ec = add_dir(dir)) return ec;
        std::error_code fatal;
        walk_tree(dir, [&](const fs::directory_entry& de) {
            if (fatal) return false;
            std::error_code sec;
            if (!de.is_directory(sec) || de.is_symlink(sec)) return false;
            if (!wanted(de.path())) return false;
            if (auto aec = add_dir(de.path())) {
                if (aec == std::errc::no_space_on_device || aec == std::errc::too_many_files_open) fatal = aec;
                return false;  // otherwise vanished or unreadable: skip it
            }
            return true;
        });
        return fatal;
    }

    void remove_wd(int wd) {
        ::inotify_rm_watch(fd_, wd);  // IN_IGNORED for it will arrive later and be ignored
        if (auto it = wd_path_.find(wd); it != wd_path_.end()) {
            if (auto p = path_wd_.find(it->second.native()); p != path_wd_.end() && p->second == wd) path_wd_.erase(p);
            wd_path_.erase(it);
        }
    }

    /// Drop watches no root wants any more.
    void prune() {
        std::vector<int> drop;
        for (const auto& [wd, p] : wd_path_)
            if (!wanted(p)) drop.push_back(wd);
        for (int wd : drop) remove_wd(wd);
    }

    void remove_subtree(const fs::path& dir) {
        std::vector<int> drop;
        for (const auto& [wd, p] : wd_path_)
            if (p == dir || is_under(p.native(), dir.native())) drop.push_back(wd);
        for (int wd : drop) remove_wd(wd);
    }

    void rewrite_subtree(const fs::path& from, const fs::path& to) {
        const auto& f = from.native();
        std::vector<std::pair<int, fs::path>> changed;
        for (const auto& [wd, p] : wd_path_) {
            if (p == from) changed.emplace_back(wd, to);
            else if (is_under(p.native(), f)) changed.emplace_back(wd, fs::path(to.native() + p.native().substr(f.size())));
        }
        for (const auto& [wd, _] : changed) path_wd_.erase(wd_path_[wd].native());
        for (auto& [wd, p] : changed) {
            path_wd_[p.native()] = wd;
            wd_path_[wd] = std::move(p);
        }
    }

    std::expected<void, Error> do_add(const RootSpec& spec) {
        roots_[spec.id] = spec;
        std::error_code ec = add_dir(spec.root);
        if (!ec && spec.options.recursive) ec = watch_tree(spec.root);
        if (ec) {
            roots_.erase(spec.id);
            prune();
            Error e{.code = classify(ec), .system = ec, .path = spec.root, .watch = spec.id};
            if (ec == std::errc::no_space_on_device)
                e.detail = "inotify watch limit reached; raise fs.inotify.max_user_watches or use WatchBackend::Poll";
            return std::unexpected(std::move(e));
        }
        return {};
    }

    /// A directory appeared at `dir`: watch it (if wanted) and report what is already inside.
    void on_new_dir(const fs::path& dir, std::vector<RawEvent>& out) {
        if (!wanted(dir)) return;
        if (auto ec = watch_tree(dir); ec && ec != std::errc::no_such_file_or_directory)
            sink_.report(Error{.code = classify(ec), .system = ec, .path = dir, .detail = "cannot watch new directory"});
        for (const auto& [_, r] : roots_)
            if (r.wants_directory(dir)) synthesize_children(r, dir, out);
    }

    // ---- event loop ----------------------------------------------------------------------------

    void loop() {
        event_loop();
        cmds_.close();  // however the loop ended, add()/remove() must not wait for this thread
    }

    void event_loop() {
        alignas(struct inotify_event) char buf[64 * 1024];
        while (!stop_.load()) {
            pollfd fds[2] = {{fd_, POLLIN, 0}, {wake_fd_, POLLIN, 0}};
            const int timeout = moves_.empty() ? -1 : int(kMovePairWindow.count());
            if (::poll(fds, 2, timeout) < 0) {
                if (errno == EINTR) continue;
                sink_.report(Error{.code = ErrorCode::BackendFailure, .system = {errno, std::generic_category()}, .detail = "poll"});
                return;
            }
            if (fds[1].revents & POLLIN) {
                std::uint64_t v;
                [[maybe_unused]] auto n = ::read(wake_fd_, &v, sizeof v);
                cmds_.drain();
                if (stop_.load()) break;
            }

            std::vector<RawEvent> out;
            if (fds[0].revents & POLLIN) {
                for (;;) {
                    const ssize_t n = ::read(fd_, buf, sizeof buf);
                    if (n <= 0) break;  // EAGAIN: drained
                    for (ssize_t off = 0; off < n;) {
                        const auto* ie = reinterpret_cast<const inotify_event*>(buf + off);
                        handle(*ie, out);
                        off += static_cast<ssize_t>(sizeof(inotify_event) + ie->len);
                    }
                }
            }
            expire_moves(out, Clock::now());
            if (!out.empty()) sink_.push(std::move(out));
        }
    }

    static RawEvent ev(Action a, EntryType t, fs::path p, fs::path old = {}) {
        RawEvent r;
        r.action = a;
        r.type = t;
        r.path = std::move(p);
        r.old_path = std::move(old);
        return r;
    }

    void handle(const inotify_event& ie, std::vector<RawEvent>& out) {
        if (ie.mask & IN_Q_OVERFLOW) {
            for (const auto& [id, r] : roots_) {
                sink_.report(Error{.code = ErrorCode::Overflow, .path = r.root, .watch = id});
                // New directories may have gone unwatched while events were dropped.
                if (r.options.recursive) (void)watch_tree(r.root);
            }
            return;
        }
        auto it = wd_path_.find(ie.wd);
        if (it == wd_path_.end()) return;  // stale (already removed)
        if (ie.mask & IN_IGNORED) {
            remove_wd(ie.wd);
            return;
        }
        const fs::path dir = it->second;
        const bool isdir = (ie.mask & IN_ISDIR) != 0;

        if (ie.mask & (IN_DELETE_SELF | IN_MOVE_SELF)) {
            // Only interesting for roots; other directories are reported by their parent.
            std::vector<WatchId> lost;
            for (const auto& [id, r] : roots_)
                if (r.root == dir) lost.push_back(id);
            for (WatchId id : lost) {
                sink_.report(Error{.code = ErrorCode::RootRemoved, .path = dir, .watch = id});
                roots_.erase(id);
            }
            if (!lost.empty()) {
                if (ie.mask & IN_MOVE_SELF) remove_subtree(dir);  // paths below are now meaningless
                prune();
            }
            return;
        }

        const fs::path full = ie.len ? dir / ie.name : dir;
        auto file_type = [&] {
            const auto t = entry_type(full);
            return t == EntryType::Unknown ? EntryType::File : t;
        };

        if (ie.mask & IN_CREATE) {
            out.push_back(ev(Action::Created, isdir ? EntryType::Directory : file_type(), full));
            if (isdir) on_new_dir(full, out);
        }
        if (ie.mask & IN_MODIFY) out.push_back(ev(Action::Modified, isdir ? EntryType::Directory : file_type(), full));
        if (ie.mask & IN_ATTRIB) {
            auto e = ev(Action::Modified, isdir ? EntryType::Directory : file_type(), full);
            e.metadata_only = true;
            out.push_back(std::move(e));
        }
        if ((ie.mask & IN_CLOSE_WRITE) && !isdir && wants_close_hints()) {
            auto e = ev(Action::Modified, EntryType::File, full);
            e.closed_write = true;
            out.push_back(std::move(e));
        }
        // inotify only says "not a directory" for deletions; File is the overwhelmingly common case.
        if (ie.mask & IN_DELETE) out.push_back(ev(Action::Deleted, isdir ? EntryType::Directory : EntryType::File, full));
        if (ie.mask & IN_MOVED_FROM) moves_[ie.cookie] = {full, isdir, Clock::now()};
        if (ie.mask & IN_MOVED_TO) {
            if (auto m = moves_.find(ie.cookie); m != moves_.end()) {
                const fs::path from = std::move(m->second.path);
                moves_.erase(m);
                out.push_back(ev(Action::Renamed, isdir ? EntryType::Directory : file_type(), full, from));
                if (isdir) {
                    rewrite_subtree(from, full);
                    prune();  // e.g. moved into an excluded directory
                    if (wanted(full)) (void)watch_tree(full);  // e.g. moved out of an excluded directory
                    // Roots that could not see the old location (excluded, or another root) get
                    // this as Created: report its contents too, as for any directory moved in.
                    for (const auto& [_, r] : roots_) synthesize_if_newly_visible(r, from, full, out);
                }
            } else {  // moved in from outside every watched directory
                out.push_back(ev(Action::Created, isdir ? EntryType::Directory : file_type(), full));
                if (isdir) on_new_dir(full, out);
            }
        }
    }

    void expire_moves(std::vector<RawEvent>& out, Clock::time_point now) {
        for (auto it = moves_.begin(); it != moves_.end();) {
            if (now - it->second.when < kMovePairWindow) {
                ++it;
                continue;
            }
            // Moved out of every watched directory: it is gone as far as we can tell.
            out.push_back(ev(Action::Deleted, it->second.dir ? EntryType::Directory : EntryType::File, it->second.path));
            if (it->second.dir) remove_subtree(it->second.path);
            it = moves_.erase(it);
        }
    }

    Sink& sink_;
    const int fd_;
    const int wake_fd_;
    std::atomic<bool> stop_{false};
    CommandQueue cmds_;

    // Backend-thread state.
    std::map<WatchId, RootSpec> roots_;
    std::unordered_map<int, fs::path> wd_path_;
    std::unordered_map<fs::path::string_type, int> path_wd_;
    std::unordered_map<std::uint32_t, PendingMove> moves_;

    std::thread thread_;
};

}  // namespace

std::expected<std::unique_ptr<Backend>, Error> make_native_backend(Sink& sink, const WatcherOptions&) {
    const int fd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) {
        const std::error_code ec{errno, std::generic_category()};
        return std::unexpected(Error{.code = classify(ec), .system = ec, .detail = "inotify_init1"});
    }
    const int wfd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wfd < 0) {
        const std::error_code ec{errno, std::generic_category()};
        ::close(fd);
        return std::unexpected(Error{.code = classify(ec), .system = ec, .detail = "eventfd"});
    }
    return std::make_unique<InotifyBackend>(sink, fd, wfd);
}

}  // namespace dirwatch::detail

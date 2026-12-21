// SPDX-License-Identifier: MIT
#include <dirwatch/watcher.hpp>

#include "backend.hpp"
#include "coalescer.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace dirwatch {

namespace fs = std::filesystem;
using detail::Coalescer;
using detail::RawEvent;
using detail::RootSpec;
using Clock = Coalescer::Clock;

namespace {

struct Subscription {
    SubscriptionId id = 0;
    ActionMask actions;
    GlobSet include;
    GlobSet exclude;
    TypeMask types;
    std::optional<WatchId> watch;
    Handler handler;  // exactly one of handler / batch is set
    BatchHandler batch;
    std::shared_ptr<std::atomic<bool>> active = std::make_shared<std::atomic<bool>>(true);

    [[nodiscard]] bool matches(const Event& e) const {
        if (!actions.contains(e.action) || !types.contains(e.type)) return false;
        if (watch && *watch != e.watch) return false;
        if (include.empty() && exclude.empty()) return true;
        const bool two_paths = e.action == Action::Renamed || e.action == Action::Moved;
        const bool is_dir = e.type == EntryType::Directory;
        const std::string rel = to_utf8(e.relative_path());
        const std::string rel_old = two_paths ? to_utf8(e.relative_old_path()) : std::string{};
        if (!include.empty() && !include.matches(rel, is_dir) && !(two_paths && include.matches(rel_old, is_dir))) return false;
        if (!exclude.empty()) {
            const bool ex_new = exclude.matches_self_or_ancestor(rel, is_dir);
            const bool ex_old = two_paths ? exclude.matches_self_or_ancestor(rel_old, is_dir) : true;
            if (ex_new && ex_old) return false;
        }
        return true;
    }
};

using SubList = std::vector<std::shared_ptr<const Subscription>>;

/// One watched root. Mutable fields are guarded by Impl::mu_.
struct Root {
    RootSpec spec;
    BackendKind kind = BackendKind::Native;
    WatchState state = WatchState::Active;
    bool attached = false;           // currently registered with its backend
    Clock::time_point next_check{};  // next rewatch attempt while Lost
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
};

/// Does the filesystem holding `root` treat names that differ only in case as the same entry?
bool case_insensitive_fs([[maybe_unused]] const fs::path& root) {
#if defined(_WIN32)
    return true;  // NTFS default (per-directory case sensitivity is rare)
#elif defined(__APPLE__)
    return ::pathconf(root.c_str(), _PC_CASE_SENSITIVE) == 0;
#else
    return false;
#endif
}

/// Level-triggered "dispatch() has work" signal for DispatchMode::Manual.
class WakeSignal {
public:
    WakeSignal() {
#if defined(_WIN32)
        event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
#else
        if (::pipe(fds_) == 0) {
            for (int fd : fds_) {
                ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
                ::fcntl(fd, F_SETFD, FD_CLOEXEC);
            }
        } else {
            fds_[0] = fds_[1] = -1;
        }
#endif
    }
    ~WakeSignal() {
#if defined(_WIN32)
        if (event_) ::CloseHandle(event_);
#else
        for (int fd : fds_)
            if (fd >= 0) ::close(fd);
#endif
    }
    WakeSignal(const WakeSignal&) = delete;
    WakeSignal& operator=(const WakeSignal&) = delete;

    void set() {
#if defined(_WIN32)
        if (event_) ::SetEvent(event_);
#else
        const char one = 1;
        [[maybe_unused]] auto n = ::write(fds_[1], &one, 1);  // EAGAIN: already readable
#endif
    }
    void clear() {
#if defined(_WIN32)
        if (event_) ::ResetEvent(event_);
#else
        char buf[64];
        while (::read(fds_[0], buf, sizeof buf) > 0) {
        }
#endif
    }
    [[nodiscard]] WaitHandle handle() const noexcept {
#if defined(_WIN32)
        return event_;
#else
        return fds_[0];
#endif
    }

private:
#if defined(_WIN32)
    HANDLE event_ = nullptr;
#else
    int fds_[2] = {-1, -1};
#endif
};

}  // namespace

class Watcher::Impl final : public detail::Sink {
public:
    explicit Impl(WatcherOptions opts) : opts_(opts), coalescer_(opts.debounce, opts.max_latency) {
        if (opts_.dispatch == DispatchMode::Manual) wake_ = std::make_unique<WakeSignal>();
    }

    ~Impl() {
        stop();
        std::lock_guard jl(join_mu_);
        for (std::thread* t : {&dispatcher_, &maintenance_}) {
            if (!t->joinable()) continue;
            if (t->get_id() == std::this_thread::get_id())
                t->detach();  // last owner is this thread itself, which is about to return
            else
                t->join();
        }
    }

    void start(const std::shared_ptr<Impl>& self) {
        if (opts_.dispatch == DispatchMode::Thread)
            dispatcher_ = std::thread([self] { self->dispatcher_loop(); });
        maintenance_ = std::thread([self] { self->maintenance_loop(); });
    }

    // ---- Sink (backend threads) -------------------------------------------------------------

    void push(std::vector<RawEvent>&& raw) override {
        const auto now = Clock::now();
        const auto wall = std::chrono::system_clock::now();
        {
            std::lock_guard lk(mu_);
            if (stopping_) return;
            for (const RawEvent& r : raw) route(r, now, wall);
        }
        cv_.notify_all();
    }

    void report(Error error) override {
        {
            std::lock_guard lk(mu_);
            if (stopping_) return;
            if (error.watch) {
                auto it = roots_.find(*error.watch);
                if (it == roots_.end()) return;  // unwatched meanwhile: nobody cares
                Root& r = *it->second;
                if (error.code == ErrorCode::Overflow) {
                    ++overflows_;
                    if (r.spec.options.rescan_on_overflow && r.state == WatchState::Active) rescans_.push_back(r.spec.id);
                }
                if (error.code == ErrorCode::RootRemoved) {
                    if (r.state == WatchState::Lost) return;  // already reported
                    lose(r);
                }
            }
            ++errors_count_;
            errors_.push_back(std::move(error));
        }
        cv_.notify_all();
    }

    // ---- roots ------------------------------------------------------------------------------

    std::expected<WatchId, Error> watch(const fs::path& dir, WatchOptions options) {
        std::error_code ec;
        const auto st = fs::status(dir, ec);
        if (ec || !fs::exists(st))
            return std::unexpected(Error{.code = ec ? detail::classify(ec) : ErrorCode::InvalidPath, .system = ec, .path = dir});
        if (!fs::is_directory(st)) return std::unexpected(Error{.code = ErrorCode::NotADirectory, .path = dir});
        fs::path canon = fs::canonical(dir, ec);
        if (ec) return std::unexpected(Error{.code = detail::classify(ec), .system = ec, .path = dir});
        if ((options.debounce && options.debounce->count() < 0) || options.settle.count() < 0)
            return std::unexpected(Error{.code = ErrorCode::InvalidArgument, .path = dir, .detail = "negative duration"});

        auto root = std::make_shared<Root>();
        root->spec.root = std::move(canon);
        root->spec.exclude = GlobSet(options.exclude, options.case_insensitive_globs);
        root->spec.options = std::move(options);

        const auto& o = root->spec.options;
        const bool want_poll = o.backend == WatchBackend::Poll || (o.backend == WatchBackend::Default && opts_.backend == BackendKind::Poll);
        const bool may_fallback = o.backend == WatchBackend::Default && opts_.backend == BackendKind::Auto;
        const bool fold = case_insensitive_fs(root->spec.root);

        {
            std::lock_guard lk(mu_);
            if (stopping_) return std::unexpected(stopped_error(dir));
            root->spec.id = next_watch_++;
            // Register before the backend starts so early events are routed.
            root->kind = want_poll ? BackendKind::Poll : BackendKind::Native;
            roots_[root->spec.id] = root;
            coalescer_.configure_watch(root->spec.id, o.debounce, fold);
        }
        const WatchId id = root->spec.id;

        // No lock is held while a backend sets up the watch: the poll backend's first snapshot of a
        // big tree, or inotify adding thousands of watches, must not stall other threads.
        std::shared_ptr<detail::Backend> backend;
        if (!want_poll) {
            auto native = native_backend();
            std::optional<Error> native_error;
            if (!native) {
                native_error = native.error();
            } else if (auto added = (*native)->add(root->spec); added) {
                backend = *native;
            } else {
                native_error = added.error();
            }
            if (!backend) {
                const auto c = native_error->code;
                const bool recoverable = c == ErrorCode::ResourceLimit || c == ErrorCode::Unsupported || c == ErrorCode::BackendFailure;
                if (!may_fallback || !recoverable || stopped()) {
                    erase_root(id);
                    native_error->watch = id;
                    return std::unexpected(std::move(*native_error));
                }
                std::lock_guard lk(mu_);
                root->kind = BackendKind::Poll;
            }
        }
        if (!backend) {
            auto poll = poll_backend();
            if (!poll) {
                erase_root(id);
                return std::unexpected(stopped_error(dir));
            }
            if (auto added = poll->add(root->spec); !added) {
                erase_root(id);
                return std::unexpected(added.error());
            }
            backend = std::move(poll);
        }

        bool still_wanted = false;
        {
            std::lock_guard lk(mu_);
            still_wanted = !stopping_ && roots_.contains(id);
            if (still_wanted) root->attached = true;
        }
        if (!still_wanted) {  // unwatch() or stop() ran while the backend was busy
            backend->remove(id);
            if (stopped()) return std::unexpected(stopped_error(dir));
            return id;
        }
        if (root->spec.options.report_existing) scan_report(root->spec);
        return id;
    }

    bool unwatch(WatchId id) {
        std::shared_ptr<Root> root;
        {
            std::lock_guard lk(mu_);
            auto it = roots_.find(id);
            if (it == roots_.end()) return false;
            root = it->second;
            roots_.erase(it);
            root->alive->store(false);
            root->attached = false;
            coalescer_.drop_watch(id);
            drop_settling(id);
        }
        // If watch() is still setting it up, it notices and removes it itself; removing a watch the
        // backend no longer has (e.g. a lost root) is harmless.
        if (auto backend = backend_for(root->kind)) backend->remove(id);
        return true;
    }

    std::vector<WatchId> watches() const {
        std::lock_guard lk(mu_);
        std::vector<WatchId> out;
        for (const auto& [id, _] : roots_) out.push_back(id);
        return out;
    }

    std::optional<fs::path> root(WatchId id) const {
        std::lock_guard lk(mu_);
        auto it = roots_.find(id);
        if (it == roots_.end()) return std::nullopt;
        return it->second->spec.root;
    }

    std::optional<BackendKind> backend(WatchId id) const {
        std::lock_guard lk(mu_);
        auto it = roots_.find(id);
        if (it == roots_.end()) return std::nullopt;
        return it->second->kind;
    }

    std::optional<WatchState> state(WatchId id) const {
        std::lock_guard lk(mu_);
        auto it = roots_.find(id);
        if (it == roots_.end()) return std::nullopt;
        return it->second->state;
    }

    std::optional<WatchInfo> info(WatchId id) const {
        std::lock_guard lk(mu_);
        auto it = roots_.find(id);
        if (it == roots_.end()) return std::nullopt;
        return make_info(*it->second);
    }

    std::vector<WatchInfo> infos() const {
        std::lock_guard lk(mu_);
        std::vector<WatchInfo> out;
        out.reserve(roots_.size());
        for (const auto& [_, r] : roots_) out.push_back(make_info(*r));
        return out;
    }

    bool rescan(WatchId id) {
        RootSpec spec;
        BackendKind kind{};
        {
            std::lock_guard lk(mu_);
            auto it = roots_.find(id);
            if (it == roots_.end() || it->second->state != WatchState::Active) return false;
            spec = it->second->spec;
            kind = it->second->kind;
        }
        auto backend = backend_for(kind);
        if (!backend || !backend->rescan(id)) scan_report(spec);
        return true;
    }

    // ---- handlers ---------------------------------------------------------------------------

    SubscriptionId subscribe(ActionMask actions, Filter filter, Handler handler, BatchHandler batch) {
        auto sub = std::make_shared<Subscription>();
        sub->actions = actions;
        sub->include = GlobSet(filter.include, filter.case_insensitive);
        sub->exclude = GlobSet(filter.exclude, filter.case_insensitive);
        sub->types = filter.types;
        sub->watch = filter.watch;
        sub->handler = std::move(handler);
        sub->batch = std::move(batch);
        std::lock_guard lk(mu_);
        sub->id = next_sub_++;
        auto next = std::make_shared<SubList>(*subs_);
        next->push_back(std::move(sub));
        subs_ = std::move(next);
        return next_sub_ - 1;
    }

    bool unsubscribe(SubscriptionId id) {
        std::lock_guard lk(mu_);
        auto next = std::make_shared<SubList>();
        bool found = false;
        for (const auto& s : *subs_) {
            if (s->id == id) {
                s->active->store(false);  // stops delivery even from an in-flight snapshot
                found = true;
            } else {
                next->push_back(s);
            }
        }
        if (found) subs_ = std::move(next);
        return found;
    }

    void set_error_handler(ErrorHandler h) {
        std::lock_guard lk(mu_);
        error_handler_ = std::make_shared<const ErrorHandler>(std::move(h));
    }

    void set_state_handler(StateHandler h) {
        std::lock_guard lk(mu_);
        state_handler_ = std::make_shared<const StateHandler>(std::move(h));
    }

    // ---- control ----------------------------------------------------------------------------

    std::size_t dispatch(std::chrono::milliseconds max_wait) {
        if (opts_.dispatch != DispatchMode::Manual) return 0;
        // Called from inside a handler that dispatch() is running: handlers never nest, and
        // locking manual_mu_ again would deadlock. The outer call delivers what is ready.
        if (manual_owner_.load() == std::this_thread::get_id()) return 0;
        std::lock_guard dl(manual_mu_);  // handlers must never run concurrently
        manual_owner_.store(std::this_thread::get_id());
        struct Release {
            std::atomic<std::thread::id>& owner;
            ~Release() { owner.store(std::thread::id{}); }
        } release{manual_owner_};
        Batch batch;
        {
            std::unique_lock lk(mu_);
            // Clear before taking: anything that becomes ready after take() signals again.
            wake_->clear();
            signaled_ = false;
            cv_.notify_all();  // the maintenance thread re-arms its deadline
            const auto give_up = Clock::now() + max_wait;
            for (;;) {
                batch = take(lk);
                if (!batch.empty() || stopping_) break;
                const auto now = Clock::now();
                if (now >= give_up) break;
                auto until = give_up;
                if (auto dl2 = coalescer_.next_deadline()) until = std::min(until, *dl2);
                cv_.wait_until(lk, until);
            }
        }
        return deliver(batch);
    }

    WaitHandle wait_handle() const noexcept { return wake_ ? wake_->handle() : kNoWaitHandle; }

    Stats stats() const {
        std::lock_guard lk(mu_);
        Stats s;
        s.watches = roots_.size();
        for (const auto& [_, r] : roots_) s.lost_watches += r->state == WatchState::Lost ? 1 : 0;
        s.pending_events = coalescer_.size();
        s.settling_files = settling_.size();
        s.events_delivered = delivered_.load();
        s.errors = errors_count_;
        s.overflows = overflows_;
        return s;
    }

    void stop() {
        {
            std::lock_guard lk(mu_);
            stopping_ = true;
            stopped_.store(true);
        }
        cv_.notify_all();
        std::shared_ptr<detail::Backend> native, poll;
        {
            std::lock_guard bl(backend_mu_);
            native = std::move(native_);
            poll = std::move(poll_);
        }
        // Destroying a backend joins its thread; anything it pushes meanwhile is ignored. (A
        // watch() still running on another thread keeps its backend alive until it returns.)
        native.reset();
        poll.reset();
        // From inside a handler we cannot join ourselves: the loop exits after the handler returns.
        std::lock_guard jl(join_mu_);
        for (std::thread* t : {&dispatcher_, &maintenance_})
            if (t->joinable() && t->get_id() != std::this_thread::get_id()) t->join();
    }

    bool running() const {
        std::lock_guard lk(mu_);
        return !stopping_;
    }

    const WatcherOptions& options() const noexcept { return opts_; }

private:
    struct Notice {
        WatchId id;
        WatchState state;
    };

    struct Batch {
        std::vector<Event> events;
        std::vector<std::shared_ptr<std::atomic<bool>>> alive;  // per event: its root's flag
        std::vector<Error> errors;
        std::vector<Notice> notices;
        std::shared_ptr<const SubList> subs;
        std::shared_ptr<const ErrorHandler> on_error;
        std::shared_ptr<const StateHandler> on_state;
        [[nodiscard]] bool empty() const noexcept { return events.empty() && errors.empty() && notices.empty(); }
    };

    /// A file being watched for WatchOptions::settle.
    struct Settling {
        fs::path path;
        fs::path root;
        std::chrono::milliseconds settle{};
        Clock::time_point last_change{};
        std::uintmax_t size = 0;
        fs::file_time_type mtime{};
        bool have_stat = false;
        bool closed = false;  // closed after writing (Linux): settles at the next check
        std::uint64_t gen = 0;
    };
    using SettleKey = std::pair<WatchId, fs::path::string_type>;

    static Error stopped_error(const fs::path& dir) {
        return Error{.code = ErrorCode::InvalidArgument, .path = dir, .detail = "watcher is stopped"};
    }

    bool stopped() const noexcept { return stopped_.load(); }

    static WatchInfo make_info(const Root& r) {
        return WatchInfo{.id = r.spec.id, .root = r.spec.root, .backend = r.kind, .state = r.state, .options = r.spec.options};
    }

    // ---- backends ---------------------------------------------------------------------------

    std::expected<std::shared_ptr<detail::Backend>, Error> native_backend() {
        std::lock_guard bl(backend_mu_);
        if (stopped()) return std::unexpected(Error{.code = ErrorCode::InvalidArgument, .detail = "watcher is stopped"});
        if (!native_) {
            auto made = detail::make_native_backend(*this, opts_);
            if (!made) return std::unexpected(made.error());
            native_ = std::move(*made);
        }
        return native_;
    }

    std::shared_ptr<detail::Backend> poll_backend() {
        std::lock_guard bl(backend_mu_);
        if (stopped()) return nullptr;
        if (!poll_) poll_ = detail::make_poll_backend(*this, opts_);
        return poll_;
    }

    /// The existing backend of a kind (never creates one).
    std::shared_ptr<detail::Backend> backend_for(BackendKind kind) {
        std::lock_guard bl(backend_mu_);
        return kind == BackendKind::Poll ? poll_ : native_;
    }

    // ---- state changes (mu_ held) -----------------------------------------------------------

    void lose(Root& r) {
        r.state = WatchState::Lost;
        r.next_check = Clock::now() + opts_.rewatch_interval;
        detach_.push_back(r.spec.id);  // stop the backend reporting on (or resurrecting) it
        notices_.push_back({r.spec.id, WatchState::Lost});
        drop_settling(r.spec.id);
    }

    void erase_root(WatchId id) {
        std::lock_guard lk(mu_);
        if (auto it = roots_.find(id); it != roots_.end()) {
            it->second->alive->store(false);
            roots_.erase(it);
        }
        coalescer_.drop_watch(id);
        drop_settling(id);
    }

    void drop_settling(WatchId id) {
        auto it = settling_.lower_bound(SettleKey{id, {}});
        while (it != settling_.end() && it->first.first == id) it = settling_.erase(it);
    }

    // ---- delivery ---------------------------------------------------------------------------

    Batch take(std::unique_lock<std::mutex>&) {
        Batch b;
        b.events = coalescer_.take_ready(Clock::now());
        b.alive.reserve(b.events.size());
        for (const Event& e : b.events) {
            auto it = roots_.find(e.watch);
            b.alive.push_back(it == roots_.end() ? nullptr : it->second->alive);
        }
        b.errors.assign(std::make_move_iterator(errors_.begin()), std::make_move_iterator(errors_.end()));
        errors_.clear();
        b.notices.assign(notices_.begin(), notices_.end());
        notices_.clear();
        b.subs = subs_;
        b.on_error = error_handler_;
        b.on_state = state_handler_;
        return b;
    }

    void dispatcher_loop() {
        for (;;) {
            Batch batch;
            {
                std::unique_lock lk(mu_);
                for (;;) {
                    if (stopping_) return;
                    batch = take(lk);
                    if (!batch.empty()) break;
                    if (auto deadline = coalescer_.next_deadline())
                        cv_.wait_until(lk, *deadline);
                    else
                        cv_.wait(lk);
                }
            }
            deliver(batch);
        }
    }

    /// Runs handlers (no lock held). Returns the number of events delivered.
    std::size_t deliver(const Batch& b) {
        auto raise = [&](Error e) {
            if (b.on_error && *b.on_error) {
                try { (*b.on_error)(e); } catch (...) {}  // an error handler that throws is ignored
            }
        };
        auto guarded = [&](const Event* ev, auto&& call) {
            Error err{.code = ErrorCode::HandlerException};
            if (ev) {
                err.path = ev->path;
                err.watch = ev->watch;
            }
            try {
                call();
                return;
            } catch (const std::exception& ex) {
                err.detail = ex.what();
            } catch (...) {
                err.detail = "non-std exception";
            }
            raise(std::move(err));
        };
        for (const Error& e : b.errors) raise(e);
        for (const Notice& n : b.notices)
            if (b.on_state && *b.on_state) guarded(nullptr, [&] { (*b.on_state)(n.id, n.state); });

        // Unwatched after the event was queued? (An atomic flag: no lock per event.)
        auto live = [&](std::size_t i) { return !stopped() && b.alive[i] && b.alive[i]->load(); };
        std::size_t delivered = 0;
        bool any_batch = false;
        for (std::size_t i = 0; i < b.events.size(); ++i) {
            if (!live(i)) continue;
            const Event& ev = b.events[i];
            ++delivered;
            for (const auto& sub : *b.subs) {
                if (sub->batch) {
                    any_batch = true;
                    continue;
                }
                if (!sub->active->load() || !sub->matches(ev)) continue;
                guarded(&ev, [&] { sub->handler(ev); });
            }
        }
        if (any_batch) {
            std::vector<Event> selected;
            for (const auto& sub : *b.subs) {
                if (!sub->batch) continue;
                selected.clear();
                for (std::size_t i = 0; i < b.events.size(); ++i)
                    if (live(i) && sub->matches(b.events[i])) selected.push_back(b.events[i]);
                if (selected.empty() || !sub->active->load()) continue;
                guarded(nullptr, [&] { sub->batch(std::span<const Event>(selected)); });
            }
        }
        delivered_.fetch_add(delivered);
        return delivered;
    }

    // ---- routing (mu_ held) -----------------------------------------------------------------

    /// Turn one backend event into zero or more per-root events.
    void route(const RawEvent& r, Clock::time_point now, std::chrono::system_clock::time_point wall) {
        auto visit = [&](Root& root) {
            if (root.state != WatchState::Active) return;  // stragglers from a lost root
            const auto& o = root.spec.options;
            const bool is_dir = r.type == EntryType::Directory;
            if (r.closed_write) {
                if (o.settle.count() > 0)
                    if (auto it = settling_.find(SettleKey{root.spec.id, r.path.native()}); it != settling_.end()) {
                        it->second.closed = true;
                        ++it->second.gen;
                        next_settle_check_ = now;  // settle it promptly
                    }
                return;
            }
            if (r.metadata_only && !o.report_metadata_changes) return;
            if (r.action == Action::Modified && is_dir && !o.report_directory_modifications) return;

            Event ev;
            ev.type = r.type;
            ev.watch = root.spec.id;
            ev.root = root.spec.root;
            ev.time = wall;
            ev.scanned = r.scanned;
            const bool in_new = root.spec.in_scope(r.path, is_dir);
            if (r.action == Action::Renamed) {
                const bool in_old = root.spec.in_scope(r.old_path, is_dir);
                if (in_old && in_new) {
                    ev.action = Coalescer::classify_rename(r.old_path, r.path);
                    ev.path = r.path;
                    ev.old_path = r.old_path;
                } else if (in_new) {
                    ev.action = Action::Created;
                    ev.path = r.path;
                } else if (in_old) {
                    ev.action = Action::Deleted;
                    ev.path = r.old_path;
                } else {
                    return;
                }
            } else {
                if (!in_new) return;
                ev.action = r.action;
                ev.path = r.path;
            }
            if (o.settle.count() > 0) track_settle(root, ev, now);
            coalescer_.add(std::move(ev), now);
        };

        if (r.source) {
            if (auto it = roots_.find(*r.source); it != roots_.end()) visit(*it->second);
        } else {
            for (const auto& [_, root] : roots_) visit(*root);
        }
    }

    void track_settle(const Root& root, const Event& ev, Clock::time_point now) {
        const WatchId id = root.spec.id;
        auto touch = [&](const fs::path& p) {
            Settling& s = settling_[SettleKey{id, p.native()}];
            s.path = p;
            s.root = root.spec.root;
            s.settle = root.spec.options.settle;
            s.last_change = now;
            s.closed = false;
            ++s.gen;
        };
        auto forget_under = [&](const fs::path& dir) {  // a directory went away or moved
            const auto& d = dir.native();
            for (auto it = settling_.lower_bound(SettleKey{id, d}); it != settling_.end() && it->first.first == id;) {
                const auto& p = it->first.second;
                if (p.compare(0, d.size(), d) != 0) break;
                const bool below = p.size() > d.size() && (p[d.size()] == '/' || p[d.size()] == fs::path::preferred_separator);
                if (p.size() == d.size() || below) it = settling_.erase(it);
                else ++it;
            }
        };
        const bool file = ev.type == EntryType::File || ev.type == EntryType::Unknown;
        switch (ev.action) {
            case Action::Created:
            case Action::Modified:
                if (file) touch(ev.path);
                break;
            case Action::Deleted:
                settling_.erase(SettleKey{id, ev.path.native()});
                if (ev.type != EntryType::File) forget_under(ev.path);
                break;
            case Action::Renamed:
            case Action::Moved:
                if (file) {
                    settling_.erase(SettleKey{id, ev.old_path.native()});
                    touch(ev.path);  // e.g. "download.part" -> "download.zip": settle the final name
                } else {
                    forget_under(ev.old_path);
                }
                break;
            case Action::Settled:
                break;
        }
    }

    // ---- maintenance thread -----------------------------------------------------------------
    // Detaches lost roots from their backends, restores them (rewatch), runs overflow rescans,
    // checks settling files, and drives the Manual-mode wait handle.

    void maintenance_loop() {
        std::unique_lock lk(mu_);
        while (!stopping_) {
            if (!detach_.empty()) {
                auto ids = std::exchange(detach_, {});
                lk.unlock();
                for (WatchId id : ids) detach(id);
                lk.lock();
                continue;
            }
            if (!rescans_.empty()) {
                auto ids = std::exchange(rescans_, {});
                lk.unlock();
                for (WatchId id : ids) rescan(id);
                lk.lock();
                continue;
            }

            const auto now = Clock::now();
            std::optional<Clock::time_point> wake_at;
            auto wake_by = [&](Clock::time_point t) { wake_at = wake_at ? std::min(*wake_at, t) : t; };

            std::vector<std::shared_ptr<Root>> due;
            for (const auto& [_, r] : roots_) {
                if (r->state != WatchState::Lost || r->attached || !r->spec.options.rewatch) continue;
                if (r->next_check <= now) {
                    r->next_check = now + opts_.rewatch_interval;
                    due.push_back(r);
                }
                wake_by(r->next_check);
            }
            if (!due.empty()) {
                lk.unlock();
                for (const auto& r : due) try_restore(r);
                lk.lock();
                continue;
            }

            if (!settling_.empty()) {
                if (now >= next_settle_check_) {
                    check_settling(lk);
                    continue;
                }
                wake_by(next_settle_check_);
            }

            if (wake_ && !signaled_) {
                const auto deadline = coalescer_.next_deadline();
                if (!errors_.empty() || !notices_.empty() || (deadline && *deadline <= now)) {
                    wake_->set();
                    signaled_ = true;
                } else if (deadline) {
                    wake_by(*deadline);
                }
            }

            if (wake_at) cv_.wait_until(lk, *wake_at);
            else cv_.wait(lk);
        }
    }

    /// A root was lost: stop its backend reporting on (or resurrecting) it.
    void detach(WatchId id) {
        BackendKind kind{};
        {
            std::lock_guard lk(mu_);
            auto it = roots_.find(id);
            if (it == roots_.end() || !it->second->attached) return;
            kind = it->second->kind;
        }
        if (auto backend = backend_for(kind)) backend->remove(id);
        std::lock_guard lk(mu_);
        if (auto it = roots_.find(id); it != roots_.end() && it->second->state == WatchState::Lost)
            it->second->attached = false;
    }

    void try_restore(const std::shared_ptr<Root>& root) {
        std::error_code ec;
        if (!fs::is_directory(root->spec.root, ec)) return;
        std::shared_ptr<detail::Backend> backend;
        if (root->kind == BackendKind::Poll) {
            backend = poll_backend();
        } else if (auto native = native_backend()) {
            backend = *native;
        }
        if (!backend || !backend->add(root->spec)) return;  // try again next interval
        bool restored = false;
        {
            std::lock_guard lk(mu_);
            if (!stopping_ && roots_.contains(root->spec.id) && root->state == WatchState::Lost) {
                root->state = WatchState::Active;
                root->attached = true;
                notices_.push_back({root->spec.id, WatchState::Active});
                restored = true;
            }
        }
        if (!restored) {
            backend->remove(root->spec.id);
            return;
        }
        cv_.notify_all();
        scan_report(root->spec);
    }

    /// Stat every settling file (without the lock) and report those that have stopped changing.
    void check_settling(std::unique_lock<std::mutex>& lk) {
        struct Probe {
            SettleKey key;
            fs::path path;
            std::uint64_t gen;
            bool exists = false;
            std::uintmax_t size = 0;
            fs::file_time_type mtime{};
        };
        std::vector<Probe> probes;
        probes.reserve(settling_.size());
        auto period = std::chrono::milliseconds{250};
        for (const auto& [k, s] : settling_) {
            probes.push_back({k, s.path, s.gen});
            period = std::min(period, s.settle / 4);
        }
        lk.unlock();
        for (Probe& p : probes) {
            std::error_code ec;
            if (!fs::is_regular_file(p.path, ec)) continue;
            p.size = fs::file_size(p.path, ec);
            if (ec) continue;
            p.mtime = fs::last_write_time(p.path, ec);
            p.exists = !ec;
        }
        lk.lock();
        const auto now = Clock::now();
        const auto wall = std::chrono::system_clock::now();
        bool emitted = false;
        for (const Probe& p : probes) {
            auto it = settling_.find(p.key);
            if (it == settling_.end() || it->second.gen != p.gen) continue;  // changed meanwhile
            Settling& s = it->second;
            if (!p.exists) {  // gone, or no longer a regular file: its own event reports that
                settling_.erase(it);
                continue;
            }
            const bool same = s.have_stat && s.size == p.size && s.mtime == p.mtime;
            if (s.closed || (same && now - s.last_change >= s.settle)) {
                auto root = roots_.find(p.key.first);
                if (root != roots_.end() && root->second->state == WatchState::Active) {
                    Event ev;
                    ev.action = Action::Settled;
                    ev.type = EntryType::File;
                    ev.path = s.path;
                    ev.watch = p.key.first;
                    ev.root = s.root;
                    ev.time = wall;
                    coalescer_.add(std::move(ev), now);
                    emitted = true;
                }
                settling_.erase(it);
                continue;
            }
            if (!same) {
                if (s.have_stat) s.last_change = now;  // still being written
                s.have_stat = true;
                s.size = p.size;
                s.mtime = p.mtime;
            }
        }
        next_settle_check_ = now + std::clamp(period, std::chrono::milliseconds{10}, std::chrono::milliseconds{250});
        if (emitted) cv_.notify_all();
    }

    /// Report everything inside a root as Created (scanned). No lock held.
    void scan_report(const RootSpec& spec) {
        detail::scan_existing(spec, [this](std::vector<RawEvent>&& chunk) { push(std::move(chunk)); });
    }

    // ---- data -------------------------------------------------------------------------------

    const WatcherOptions opts_;

    mutable std::mutex mu_;  // guards everything below except backends
    std::condition_variable cv_;
    Coalescer coalescer_;
    std::deque<Error> errors_;
    std::deque<Notice> notices_;
    std::map<WatchId, std::shared_ptr<Root>> roots_;
    std::map<SettleKey, Settling> settling_;
    Clock::time_point next_settle_check_{};
    std::vector<WatchId> detach_;   // lost roots to remove from their backend
    std::vector<WatchId> rescans_;  // rescan_on_overflow requests
    std::shared_ptr<const SubList> subs_ = std::make_shared<const SubList>();
    std::shared_ptr<const ErrorHandler> error_handler_;
    std::shared_ptr<const StateHandler> state_handler_;
    WatchId next_watch_ = 1;
    SubscriptionId next_sub_ = 1;
    bool stopping_ = false;
    bool signaled_ = false;  // wake_ is set
    std::uint64_t errors_count_ = 0;
    std::uint64_t overflows_ = 0;

    std::atomic<bool> stopped_{false};
    std::atomic<std::uint64_t> delivered_{0};
    std::unique_ptr<WakeSignal> wake_;  // Manual mode only

    // Guards creating/releasing the backend pointers only; never held while calling a backend.
    std::mutex backend_mu_;
    std::shared_ptr<detail::Backend> native_;
    std::shared_ptr<detail::Backend> poll_;

    std::mutex manual_mu_;
    std::atomic<std::thread::id> manual_owner_{};  // thread inside dispatch(), if any
    std::mutex join_mu_;
    std::thread dispatcher_;
    std::thread maintenance_;
};

// ---- Watcher (thin forwarding layer) --------------------------------------------------------

Watcher::Watcher() : Watcher(WatcherOptions{}) {}

Watcher::Watcher(WatcherOptions options) : impl_(std::make_shared<Impl>(options)) { impl_->start(impl_); }

Watcher::~Watcher() {
    if (impl_) impl_->stop();
}

Watcher::Watcher(Watcher&&) noexcept = default;

Watcher& Watcher::operator=(Watcher&& other) noexcept {
    if (this != &other) {
        if (impl_) impl_->stop();
        impl_ = std::move(other.impl_);
    }
    return *this;
}

namespace {
Error moved_from() { return Error{.code = ErrorCode::InvalidArgument, .detail = "use of moved-from Watcher"}; }
}  // namespace

std::expected<WatchId, Error> Watcher::watch(const fs::path& directory, WatchOptions options) {
    if (!impl_) return std::unexpected(moved_from());
    return impl_->watch(directory, std::move(options));
}
bool Watcher::unwatch(WatchId id) { return impl_ && impl_->unwatch(id); }
std::vector<WatchId> Watcher::watches() const { return impl_ ? impl_->watches() : std::vector<WatchId>{}; }
std::optional<fs::path> Watcher::root(WatchId id) const { return impl_ ? impl_->root(id) : std::nullopt; }
std::optional<BackendKind> Watcher::backend(WatchId id) const { return impl_ ? impl_->backend(id) : std::nullopt; }
std::optional<WatchState> Watcher::state(WatchId id) const { return impl_ ? impl_->state(id) : std::nullopt; }
std::optional<WatchInfo> Watcher::info(WatchId id) const { return impl_ ? impl_->info(id) : std::nullopt; }
std::vector<WatchInfo> Watcher::infos() const { return impl_ ? impl_->infos() : std::vector<WatchInfo>{}; }
bool Watcher::rescan(WatchId id) { return impl_ && impl_->rescan(id); }

SubscriptionId Watcher::on(ActionMask actions, Handler handler) { return on(actions, Filter{}, std::move(handler)); }
SubscriptionId Watcher::on(ActionMask actions, Filter filter, Handler handler) {
    return impl_ ? impl_->subscribe(actions, std::move(filter), std::move(handler), {}) : 0;
}
SubscriptionId Watcher::on_batch(ActionMask actions, Filter filter, BatchHandler handler) {
    return impl_ ? impl_->subscribe(actions, std::move(filter), {}, std::move(handler)) : 0;
}
bool Watcher::off(SubscriptionId id) { return impl_ && impl_->unsubscribe(id); }

void ScopedSubscription::reset() noexcept {
    if (auto impl = std::exchange(impl_, {}).lock()) {
        try {
            impl->unsubscribe(id_);
        } catch (...) {  // allocation failure while copying the list: nothing sensible to do here
        }
    }
}
void Watcher::on_error(ErrorHandler handler) {
    if (impl_) impl_->set_error_handler(std::move(handler));
}
void Watcher::on_state_change(StateHandler handler) {
    if (impl_) impl_->set_state_handler(std::move(handler));
}

std::size_t Watcher::dispatch(std::chrono::milliseconds max_wait) { return impl_ ? impl_->dispatch(max_wait) : 0; }
WaitHandle Watcher::wait_handle() const noexcept { return impl_ ? impl_->wait_handle() : kNoWaitHandle; }
Stats Watcher::stats() const { return impl_ ? impl_->stats() : Stats{}; }
void Watcher::stop() {
    if (impl_) impl_->stop();
}
bool Watcher::running() const noexcept { return impl_ && impl_->running(); }

const WatcherOptions& Watcher::options() const noexcept {
    static const WatcherOptions defaults{};
    return impl_ ? impl_->options() : defaults;
}

}  // namespace dirwatch

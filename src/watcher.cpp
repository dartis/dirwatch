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

namespace dirwatch {

namespace fs = std::filesystem;
using detail::Coalescer;
using detail::RawEvent;
using detail::RootSpec;

namespace {

struct Subscription {
    SubscriptionId id = 0;
    ActionMask actions;
    GlobSet include;
    GlobSet exclude;
    TypeMask types;
    std::optional<WatchId> watch;
    Handler handler;
    std::shared_ptr<std::atomic<bool>> active = std::make_shared<std::atomic<bool>>(true);

    [[nodiscard]] bool matches(const Event& e) const {
        if (!actions.contains(e.action) || !types.contains(e.type)) return false;
        if (watch && *watch != e.watch) return false;
        if (include.empty() && exclude.empty()) return true;
        const bool two_paths = e.action == Action::Renamed || e.action == Action::Moved;
        const std::string rel = to_utf8(e.relative_path());
        const std::string rel_old = two_paths ? to_utf8(e.relative_old_path()) : std::string{};
        if (!include.empty() && !include.matches(rel) && !(two_paths && include.matches(rel_old))) return false;
        if (!exclude.empty()) {
            const bool ex_new = exclude.matches_self_or_ancestor(rel);
            const bool ex_old = two_paths ? exclude.matches_self_or_ancestor(rel_old) : true;
            if (ex_new && ex_old) return false;
        }
        return true;
    }
};

using SubList = std::vector<std::shared_ptr<const Subscription>>;

struct Root {
    RootSpec spec;
    BackendKind kind = BackendKind::Native;

    /// Is `p` (absolute) something this root reports on?
    [[nodiscard]] bool in_scope(const fs::path& p) const {
        const auto rel = detail::relative_utf8(p, spec.root);
        if (!rel) return false;
        if (!spec.options.recursive && rel->find('/') != std::string::npos) return false;
        return !spec.exclude.matches_self_or_ancestor(*rel);
    }
};

}  // namespace

class Watcher::Impl final : public detail::Sink {
public:
    explicit Impl(WatcherOptions opts) : opts_(opts), coalescer_(opts.debounce, opts.max_latency) {}

    ~Impl() {
        stop();
        std::lock_guard jl(join_mu_);
        if (dispatcher_.joinable()) {
            if (dispatcher_.get_id() == std::this_thread::get_id())
                dispatcher_.detach();  // last owner is the dispatcher itself, which is about to return
            else
                dispatcher_.join();
        }
    }

    void start(const std::shared_ptr<Impl>& self) {
        if (opts_.dispatch == DispatchMode::Thread)
            dispatcher_ = std::thread([self] { self->dispatcher_loop(); });
    }

    // ---- Sink (backend threads) -------------------------------------------------------------

    void push(std::vector<RawEvent>&& raw) override {
        const auto now = Coalescer::Clock::now();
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

        auto root = std::make_shared<Root>();
        root->spec.root = std::move(canon);
        root->spec.exclude = GlobSet(options.exclude, options.case_insensitive_globs);
        root->spec.options = std::move(options);

        const bool want_poll = root->spec.options.backend == WatchBackend::Poll ||
                               (root->spec.options.backend == WatchBackend::Default && opts_.backend == BackendKind::Poll);
        const bool may_fallback = root->spec.options.backend == WatchBackend::Default && opts_.backend == BackendKind::Auto;

        std::lock_guard bl(backend_mu_);
        {
            std::lock_guard lk(mu_);
            if (stopping_) return std::unexpected(Error{.code = ErrorCode::InvalidArgument, .path = dir, .detail = "watcher is stopped"});
            root->spec.id = next_watch_++;
            // Register before the backend starts so early events are routed.
            root->kind = want_poll ? BackendKind::Poll : BackendKind::Native;
            roots_[root->spec.id] = root;
        }
        const WatchId id = root->spec.id;

        std::optional<Error> native_error;
        if (!want_poll) {
            if (!native_) {
                auto made = detail::make_native_backend(*this, opts_);
                if (made) native_ = std::move(*made);
                else native_error = made.error();
            }
            if (native_) {
                auto added = native_->add(root->spec);
                if (added) return id;
                native_error = added.error();
            }
            const auto c = native_error->code;
            const bool recoverable = c == ErrorCode::ResourceLimit || c == ErrorCode::Unsupported || c == ErrorCode::BackendFailure;
            if (!may_fallback || !recoverable) {
                erase_root(id);
                native_error->watch = id;
                return std::unexpected(std::move(*native_error));
            }
            std::lock_guard lk(mu_);
            root->kind = BackendKind::Poll;
        }

        if (!poll_) poll_ = detail::make_poll_backend(*this, opts_);
        if (auto added = poll_->add(root->spec); !added) {
            erase_root(id);
            return std::unexpected(added.error());
        }
        return id;
    }

    bool unwatch(WatchId id) {
        std::shared_ptr<const Root> root;
        {
            std::lock_guard lk(mu_);
            auto it = roots_.find(id);
            if (it == roots_.end()) return false;
            root = it->second;
            roots_.erase(it);
            coalescer_.drop_watch(id);
        }
        std::lock_guard bl(backend_mu_);
        auto& backend = root->kind == BackendKind::Poll ? poll_ : native_;
        if (backend) backend->remove(id);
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

    // ---- handlers ---------------------------------------------------------------------------

    SubscriptionId subscribe(ActionMask actions, Filter filter, Handler handler) {
        auto sub = std::make_shared<Subscription>();
        sub->actions = actions;
        sub->include = GlobSet(filter.include, filter.case_insensitive);
        sub->exclude = GlobSet(filter.exclude, filter.case_insensitive);
        sub->types = filter.types;
        sub->watch = filter.watch;
        sub->handler = std::move(handler);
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

    // ---- control ----------------------------------------------------------------------------

    std::size_t dispatch(std::chrono::milliseconds max_wait) {
        if (opts_.dispatch != DispatchMode::Manual) return 0;
        std::lock_guard dl(manual_mu_);  // handlers must never run concurrently
        Batch batch;
        {
            std::unique_lock lk(mu_);
            const auto give_up = Coalescer::Clock::now() + max_wait;
            for (;;) {
                batch = take(lk);
                if (!batch.empty() || stopping_) break;
                const auto now = Coalescer::Clock::now();
                if (now >= give_up) break;
                auto until = give_up;
                if (auto dl2 = coalescer_.next_deadline()) until = std::min(until, *dl2);
                cv_.wait_until(lk, until);
            }
        }
        deliver(batch);
        return batch.events.size();
    }

    void stop() {
        {
            std::lock_guard lk(mu_);
            stopping_ = true;
        }
        cv_.notify_all();
        {
            // Destroying a backend joins its thread; anything it pushes meanwhile is ignored.
            std::lock_guard bl(backend_mu_);
            native_.reset();
            poll_.reset();
        }
        // From inside a handler we cannot join ourselves: the loop exits after the handler returns.
        std::lock_guard jl(join_mu_);
        if (dispatcher_.joinable() && dispatcher_.get_id() != std::this_thread::get_id()) dispatcher_.join();
    }

    bool running() const {
        std::lock_guard lk(mu_);
        return !stopping_;
    }

    const WatcherOptions& options() const noexcept { return opts_; }

private:
    struct Batch {
        std::vector<Event> events;
        std::vector<Error> errors;
        std::shared_ptr<const SubList> subs;
        std::shared_ptr<const ErrorHandler> on_error;
        [[nodiscard]] bool empty() const noexcept { return events.empty() && errors.empty(); }
    };

    Batch take(std::unique_lock<std::mutex>&) {
        Batch b;
        b.events = coalescer_.take_ready(Coalescer::Clock::now());
        b.errors.assign(std::make_move_iterator(errors_.begin()), std::make_move_iterator(errors_.end()));
        errors_.clear();
        b.subs = subs_;
        b.on_error = error_handler_;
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

    void deliver(const Batch& b) {
        auto raise = [&](Error e) {
            if (b.on_error && *b.on_error) {
                try { (*b.on_error)(e); } catch (...) {}  // an error handler that throws is ignored
            }
        };
        for (const Error& e : b.errors) raise(e);
        for (const Event& ev : b.events) {
            if (!watch_alive(ev.watch)) continue;  // unwatched after the event was queued
            for (const auto& sub : *b.subs) {
                if (!sub->active->load() || !sub->matches(ev)) continue;
                try {
                    sub->handler(ev);
                } catch (const std::exception& ex) {
                    raise(Error{.code = ErrorCode::HandlerException, .path = ev.path, .watch = ev.watch, .detail = ex.what()});
                } catch (...) {
                    raise(Error{.code = ErrorCode::HandlerException, .path = ev.path, .watch = ev.watch, .detail = "non-std exception"});
                }
            }
        }
    }

    bool watch_alive(WatchId id) const {
        std::lock_guard lk(mu_);
        return !stopping_ && roots_.contains(id);
    }

    void erase_root(WatchId id) {
        std::lock_guard lk(mu_);
        roots_.erase(id);
        coalescer_.drop_watch(id);
    }

    /// Turn one backend event into zero or more per-root events. Called with mu_ held.
    void route(const RawEvent& r, Coalescer::Clock::time_point now, std::chrono::system_clock::time_point wall) {
        auto visit = [&](const Root& root) {
            const auto& o = root.spec.options;
            if (r.metadata_only && !o.report_metadata_changes) return;
            if (r.action == Action::Modified && r.type == EntryType::Directory && !o.report_directory_modifications) return;

            Event ev;
            ev.type = r.type;
            ev.watch = root.spec.id;
            ev.root = root.spec.root;
            ev.time = wall;
            const bool in_new = root.in_scope(r.path);
            if (r.action == Action::Renamed) {
                const bool in_old = root.in_scope(r.old_path);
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
            coalescer_.add(std::move(ev), now);
        };

        if (r.source) {
            if (auto it = roots_.find(*r.source); it != roots_.end()) visit(*it->second);
        } else {
            for (const auto& [_, root] : roots_) visit(*root);
        }
    }

    const WatcherOptions opts_;

    mutable std::mutex mu_;  // guards everything below except backends
    std::condition_variable cv_;
    Coalescer coalescer_;
    std::deque<Error> errors_;
    std::map<WatchId, std::shared_ptr<const Root>> roots_;
    std::shared_ptr<const SubList> subs_ = std::make_shared<const SubList>();
    std::shared_ptr<const ErrorHandler> error_handler_;
    WatchId next_watch_ = 1;
    SubscriptionId next_sub_ = 1;
    bool stopping_ = false;

    std::mutex backend_mu_;  // guards backend creation/destruction; never held with mu_ while calling a backend
    std::unique_ptr<detail::Backend> native_;
    std::unique_ptr<detail::Backend> poll_;

    std::mutex manual_mu_;
    std::mutex join_mu_;
    std::thread dispatcher_;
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

SubscriptionId Watcher::on(ActionMask actions, Handler handler) { return on(actions, Filter{}, std::move(handler)); }
SubscriptionId Watcher::on(ActionMask actions, Filter filter, Handler handler) {
    return impl_ ? impl_->subscribe(actions, std::move(filter), std::move(handler)) : 0;
}
bool Watcher::off(SubscriptionId id) { return impl_ && impl_->unsubscribe(id); }
void Watcher::on_error(ErrorHandler handler) {
    if (impl_) impl_->set_error_handler(std::move(handler));
}

std::size_t Watcher::dispatch(std::chrono::milliseconds max_wait) { return impl_ ? impl_->dispatch(max_wait) : 0; }
void Watcher::stop() {
    if (impl_) impl_->stop();
}
bool Watcher::running() const noexcept { return impl_ && impl_->running(); }

const WatcherOptions& Watcher::options() const noexcept {
    static const WatcherOptions defaults{};
    return impl_ ? impl_->options() : defaults;
}

}  // namespace dirwatch

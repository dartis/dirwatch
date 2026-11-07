// SPDX-License-Identifier: MIT
#pragma once

#include <dirwatch/error.hpp>
#include <dirwatch/event.hpp>
#include <dirwatch/options.hpp>

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace dirwatch {

using Handler = std::function<void(const Event&)>;
using ErrorHandler = std::function<void(const Error&)>;
using SubscriptionId = std::uint64_t;

/// Watches any number of directory trees and invokes handlers when entries are created,
/// modified, deleted, renamed or moved.
///
/// Threading:
///  * All public member functions are thread-safe, and may be called from inside handlers.
///  * Handlers (event and error) are invoked serially: never concurrently with each other.
///    In DispatchMode::Thread they run on the Watcher's dispatcher thread; in Manual mode
///    they run inside dispatch(). Long-running work should be handed off to your own pool.
///  * Exceptions thrown by handlers are caught and reported as ErrorCode::HandlerException.
///
/// Ordering: events are delivered in the order they were first observed. Coalescing
/// (see WatcherOptions::debounce) merges later changes into the earlier event's slot.
class Watcher {
public:
    Watcher();
    explicit Watcher(WatcherOptions options);
    ~Watcher();  ///< Stops; pending (not yet delivered) events are discarded.

    Watcher(const Watcher&) = delete;
    Watcher& operator=(const Watcher&) = delete;
    Watcher(Watcher&&) noexcept;
    Watcher& operator=(Watcher&&) noexcept;

    // ---- roots -------------------------------------------------------------------------

    /// Start watching `directory`. The path is canonicalised (symlinks resolved); events report
    /// paths under the canonical root. Watching overlapping roots is allowed: each root gets
    /// its own copy of an event, tagged with its WatchId.
    [[nodiscard]] std::expected<WatchId, Error> watch(const std::filesystem::path& directory,
                                                      WatchOptions options = {});

    /// Stop watching. Returns false for an unknown id. No events for `id` are delivered after
    /// this returns (unless called from inside a handler that is delivering one right now).
    bool unwatch(WatchId id);

    [[nodiscard]] std::vector<WatchId> watches() const;
    [[nodiscard]] std::optional<std::filesystem::path> root(WatchId id) const;
    /// Backend actually serving a watch (Native or Poll), useful after BackendKind::Auto fallback.
    [[nodiscard]] std::optional<BackendKind> backend(WatchId id) const;

    // ---- handlers ----------------------------------------------------------------------

    SubscriptionId on(ActionMask actions, Handler handler);
    SubscriptionId on(ActionMask actions, Filter filter, Handler handler);
    SubscriptionId on_any(Handler handler) { return on(ActionMask::all(), std::move(handler)); }

    SubscriptionId on_created(Handler h)  { return on(Action::Created, std::move(h)); }
    SubscriptionId on_modified(Handler h) { return on(Action::Modified, std::move(h)); }
    SubscriptionId on_deleted(Handler h)  { return on(Action::Deleted, std::move(h)); }
    SubscriptionId on_renamed(Handler h)  { return on(Action::Renamed, std::move(h)); }
    SubscriptionId on_moved(Handler h)    { return on(Action::Moved, std::move(h)); }

    /// Remove a handler. Returns false for an unknown id. Safe to call from inside the handler.
    bool off(SubscriptionId id);

    /// Receives asynchronous errors (overflow, root removed, handler exceptions, ...).
    /// Without one, errors are silently dropped.
    void on_error(ErrorHandler handler);

    // ---- control -----------------------------------------------------------------------

    /// DispatchMode::Manual only: deliver every event that is ready, waiting up to `max_wait`
    /// for at least one. Returns the number of events delivered. In Thread mode returns 0.
    std::size_t dispatch(std::chrono::milliseconds max_wait = std::chrono::milliseconds{0});

    /// Stop all backends and the dispatcher. Idempotent. If called from a handler, the
    /// dispatcher finishes the current handler and then exits.
    void stop();

    [[nodiscard]] bool running() const noexcept;
    [[nodiscard]] const WatcherOptions& options() const noexcept;

    class Impl;

private:
    // shared_ptr: the dispatcher thread co-owns the state so that destroying the Watcher from
    // inside one of its own handlers is safe.
    std::shared_ptr<Impl> impl_;
};

/// RAII handle: removes the subscription when destroyed. The Watcher must outlive it.
class [[nodiscard]] ScopedSubscription {
public:
    ScopedSubscription() = default;
    ScopedSubscription(Watcher& w, SubscriptionId id) noexcept : w_(&w), id_(id) {}
    ScopedSubscription(ScopedSubscription&& o) noexcept : w_(std::exchange(o.w_, nullptr)), id_(o.id_) {}
    ScopedSubscription& operator=(ScopedSubscription&& o) noexcept {
        if (this != &o) { reset(); w_ = std::exchange(o.w_, nullptr); id_ = o.id_; }
        return *this;
    }
    ~ScopedSubscription() { reset(); }
    void reset() noexcept { if (w_) { w_->off(id_); w_ = nullptr; } }
    [[nodiscard]] SubscriptionId id() const noexcept { return id_; }

private:
    Watcher* w_ = nullptr;
    SubscriptionId id_ = 0;
};

}  // namespace dirwatch

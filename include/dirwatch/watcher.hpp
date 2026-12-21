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
#include <span>
#include <utility>
#include <vector>

namespace dirwatch {

/// Whether a watch is currently delivering events.
enum class WatchState : std::uint8_t {
    Active,  ///< Watching.
    Lost,    ///< The root was deleted or moved away (reported as ErrorCode::RootRemoved). Inert
             ///< until it comes back if WatchOptions::rewatch is set; otherwise until unwatch().
};

[[nodiscard]] constexpr std::string_view to_string(WatchState s) noexcept {
    return s == WatchState::Active ? "active" : "lost";
}

/// A snapshot of one watch's configuration and status.
struct WatchInfo {
    WatchId id = 0;
    std::filesystem::path root;  ///< Canonical root directory.
    BackendKind backend = BackendKind::Native;  ///< Native or Poll (after any Auto fallback).
    WatchState state = WatchState::Active;
    WatchOptions options;
};

/// Counters for monitoring. Totals count since the Watcher was created.
struct Stats {
    std::size_t watches = 0;          ///< Watches, including lost ones.
    std::size_t lost_watches = 0;
    std::size_t pending_events = 0;   ///< Waiting for their debounce period to pass.
    std::size_t settling_files = 0;   ///< Files being tracked for WatchOptions::settle.
    std::uint64_t events_delivered = 0;
    std::uint64_t errors = 0;
    std::uint64_t overflows = 0;
};

/// Readable (POSIX file descriptor) or signalled (Windows event HANDLE) while DispatchMode::Manual
/// has work for dispatch(). Add it to epoll/kqueue/poll, WaitForMultipleObjects, asio, Qt's
/// QSocketNotifier/QWinEventNotifier, ... and call dispatch() when it fires. Do not read from it.
#if defined(_WIN32)
using WaitHandle = void*;
inline constexpr WaitHandle kNoWaitHandle = nullptr;
#else
using WaitHandle = int;
inline constexpr WaitHandle kNoWaitHandle = -1;
#endif

using Handler = std::function<void(const Event&)>;
/// Receives every matching event of one delivery round at once (in order), e.g. to process a
/// burst in one database transaction.
using BatchHandler = std::function<void(std::span<const Event>)>;
using ErrorHandler = std::function<void(const Error&)>;
using StateHandler = std::function<void(WatchId, WatchState)>;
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
    [[nodiscard]] std::optional<WatchState> state(WatchId id) const;
    [[nodiscard]] std::optional<WatchInfo> info(WatchId id) const;
    /// Every watch, in id order.
    [[nodiscard]] std::vector<WatchInfo> infos() const;

    /// Re-synchronise a watch, e.g. after ErrorCode::Overflow. Poll-backed watches compare a fresh
    /// snapshot with the previous one and report the differences. Native watches keep no snapshot:
    /// they report every existing entry as Created with Event::scanned set (entries deleted while
    /// events were being lost are not reported). Returns false for an unknown or lost watch.
    bool rescan(WatchId id);

    // ---- handlers ----------------------------------------------------------------------

    SubscriptionId on(ActionMask actions, Handler handler);
    SubscriptionId on(ActionMask actions, Filter filter, Handler handler);
    SubscriptionId on_any(Handler handler) { return on(ActionMask::all(), std::move(handler)); }

    SubscriptionId on_created(Handler h)  { return on(Action::Created, std::move(h)); }
    SubscriptionId on_modified(Handler h) { return on(Action::Modified, std::move(h)); }
    SubscriptionId on_deleted(Handler h)  { return on(Action::Deleted, std::move(h)); }
    SubscriptionId on_renamed(Handler h)  { return on(Action::Renamed, std::move(h)); }
    SubscriptionId on_moved(Handler h)    { return on(Action::Moved, std::move(h)); }
    SubscriptionId on_settled(Handler h)  { return on(Action::Settled, std::move(h)); }

    /// Batch handlers: called once per delivery round with all matching events (never empty).
    /// Removed with off() like any other subscription.
    SubscriptionId on_batch(ActionMask actions, Filter filter, BatchHandler handler);
    SubscriptionId on_batch(BatchHandler handler) { return on_batch(ActionMask::all(), Filter{}, std::move(handler)); }

    /// Remove a handler. Returns false for an unknown id. Safe to call from inside the handler.
    bool off(SubscriptionId id);

    /// Receives asynchronous errors (overflow, root removed, handler exceptions, ...).
    /// Without one, errors are silently dropped.
    void on_error(ErrorHandler handler);

    /// Called when a watch becomes Lost or is restored (WatchOptions::rewatch). Runs serially with
    /// the other handlers, after the RootRemoved error that caused a loss.
    void on_state_change(StateHandler handler);

    // ---- control -----------------------------------------------------------------------

    /// DispatchMode::Manual only: deliver every event that is ready, waiting up to `max_wait`
    /// for at least one. Returns the number of events delivered. In Thread mode returns 0.
    std::size_t dispatch(std::chrono::milliseconds max_wait = std::chrono::milliseconds{0});

    /// DispatchMode::Manual only: see WaitHandle. kNoWaitHandle in Thread mode. Valid for the
    /// Watcher's lifetime.
    [[nodiscard]] WaitHandle wait_handle() const noexcept;

    [[nodiscard]] Stats stats() const;

    /// Stop all backends and the dispatcher. Idempotent. If called from a handler, the
    /// dispatcher finishes the current handler and then exits.
    void stop();

    [[nodiscard]] bool running() const noexcept;
    [[nodiscard]] const WatcherOptions& options() const noexcept;

    class Impl;

private:
    friend class ScopedSubscription;
    // shared_ptr: the dispatcher thread co-owns the state so that destroying the Watcher from
    // inside one of its own handlers is safe.
    std::shared_ptr<Impl> impl_;
};

/// RAII handle: removes the subscription when destroyed. It follows the Watcher's state, not the
/// Watcher object, so it stays correct if the Watcher is moved, and does nothing if the Watcher
/// has already been destroyed.
class [[nodiscard]] ScopedSubscription {
public:
    ScopedSubscription() = default;
    ScopedSubscription(Watcher& w, SubscriptionId id) noexcept : impl_(w.impl_), id_(id) {}
    ScopedSubscription(ScopedSubscription&& o) noexcept : impl_(std::exchange(o.impl_, {})), id_(o.id_) {}
    ScopedSubscription& operator=(ScopedSubscription&& o) noexcept {
        if (this != &o) { reset(); impl_ = std::exchange(o.impl_, {}); id_ = o.id_; }
        return *this;
    }
    ~ScopedSubscription() { reset(); }
    void reset() noexcept;
    [[nodiscard]] SubscriptionId id() const noexcept { return id_; }

private:
    std::weak_ptr<Watcher::Impl> impl_;
    SubscriptionId id_ = 0;
};

}  // namespace dirwatch

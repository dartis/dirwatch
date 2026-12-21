// SPDX-License-Identifier: MIT
// Internal: debouncing / coalescing of routed events. Not thread-safe (the core locks around it).
#pragma once

#include <dirwatch/event.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <list>
#include <optional>
#include <unordered_map>
#include <vector>

namespace dirwatch::detail {

/// Merge rules for events on the same (watch, path) that arrive within the debounce window:
///
///   Created  + Modified -> Created       Modified + Modified -> Modified
///   Created  + Deleted  -> (nothing)     Modified + Deleted  -> Deleted
///   Deleted  + Created  -> Modified      (file replaced, e.g. delete-and-rewrite saves), unless the
///                                         entry type changed (file -> directory): both are kept
///   Created(a) + Renamed(a->b)    -> Created(b)    (temp file then rename: "atomic save")
///   Renamed(a->b) + Renamed(b->c) -> Renamed/Moved(a->c);  a->b + b->a -> (nothing)
///   Renamed(a->b) + Deleted(b)    -> Deleted(a)
///   Settled is never merged.
///
/// Each watch has its own queue and debounce. Within a watch, delivery is in order of first
/// observation and head-of-line: a later ready entry waits for an earlier unready one, which
/// preserves causal order (a directory's Created is never delivered after the Created of a file
/// inside it). Across watches, a busy or slow watch never holds back another one; events that are
/// ready at the same time are returned in order of first observation.
class Coalescer {
public:
    using Clock = std::chrono::steady_clock;

    Coalescer(std::chrono::milliseconds debounce, std::chrono::milliseconds max_latency) noexcept
        : debounce_(debounce), max_latency_(max_latency) {}

    /// Per-watch settings. `debounce` overrides the default; `fold_case` makes paths that differ only
    /// in ASCII case the same entry (case-insensitive filesystems). Unconfigured watches use the
    /// defaults.
    void configure_watch(WatchId id, std::optional<std::chrono::milliseconds> debounce, bool fold_case);

    void add(Event ev, Clock::time_point now);
    [[nodiscard]] std::vector<Event> take_ready(Clock::time_point now);
    [[nodiscard]] std::optional<Clock::time_point> next_deadline() const;
    /// Drops the watch's pending events and its settings.
    void drop_watch(WatchId id);
    [[nodiscard]] std::size_t size() const noexcept { return size_; }

    /// Renamed if the parent directory is unchanged, otherwise Moved.
    [[nodiscard]] static Action classify_rename(const std::filesystem::path& from, const std::filesystem::path& to);

private:
    struct Entry {
        Event ev;
        Clock::time_point first;
        Clock::time_point last;
        std::uint64_t seq = 0;
    };
    using List = std::list<Entry>;
    using Iter = List::iterator;

    struct WatchQueue {
        List q;
        std::chrono::milliseconds debounce{};
        std::chrono::milliseconds max_latency{};
        bool fold_case = false;
        bool configured = false;
    };

    struct Key {
        WatchId watch;
        std::filesystem::path::string_type path;
        bool operator==(const Key&) const = default;
    };
    struct KeyHash {
        std::size_t operator()(const Key& k) const noexcept {
            return std::hash<std::filesystem::path::string_type>{}(k.path) ^ (std::hash<WatchId>{}(k.watch) * 0x9E3779B97F4A7C15ull);
        }
    };
    [[nodiscard]] Key key(WatchId w, const std::filesystem::path& p) const;

    WatchQueue& queue(WatchId id);
    Iter push(WatchQueue& wq, Event ev, Clock::time_point now);
    [[nodiscard]] bool ready(const WatchQueue& wq, const Entry& e, Clock::time_point now) const noexcept;
    void add_simple(Event ev, Clock::time_point now);
    void add_rename(Event ev, Clock::time_point now);
    void erase(Iter it);
    /// Re-parent pending events of `watch` whose paths are below `from` to below `to`.
    void rebase(WatchId watch, const std::filesystem::path& from, const std::filesystem::path& to);
    void unmap(Iter it);

    std::chrono::milliseconds debounce_;
    std::chrono::milliseconds max_latency_;
    std::unordered_map<WatchId, WatchQueue> queues_;
    std::uint64_t next_seq_ = 0;
    std::size_t size_ = 0;
    // Latest Created/Modified/Deleted entry per path (only while it is still the newest thing that
    // happened to that path).
    std::unordered_map<Key, Iter, KeyHash> simple_;
    // Pending Renamed/Moved entries by their *new* path.
    std::unordered_map<Key, Iter, KeyHash> renamed_to_;
};

}  // namespace dirwatch::detail

// SPDX-License-Identifier: MIT
// Internal: debouncing / coalescing of routed events. Not thread-safe (the core locks around it).
#pragma once

#include <dirwatch/event.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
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
///   Deleted  + Created  -> Modified      (file replaced, e.g. delete-and-rewrite saves)
///   Created(a) + Renamed(a->b)    -> Created(b)    (temp file then rename: "atomic save")
///   Renamed(a->b) + Renamed(b->c) -> Renamed/Moved(a->c);  a->b + b->a -> (nothing)
///   Renamed(a->b) + Deleted(b)    -> Deleted(a)
///
/// Delivery order is the order of first observation. An entry is ready when it has been quiet
/// for `debounce`, or has been pending for `max_latency`. Delivery is head-of-line: a later
/// ready entry waits for an earlier unready one, which preserves causal order (a directory's
/// Created is never delivered after the Created of a file inside it).
class Coalescer {
public:
    using Clock = std::chrono::steady_clock;

    Coalescer(std::chrono::milliseconds debounce, std::chrono::milliseconds max_latency) noexcept
        : debounce_(debounce), max_latency_(std::max(max_latency, debounce)) {}

    void add(Event ev, Clock::time_point now);
    [[nodiscard]] std::vector<Event> take_ready(Clock::time_point now);
    [[nodiscard]] std::optional<Clock::time_point> next_deadline() const;
    void drop_watch(WatchId id);
    [[nodiscard]] std::size_t size() const noexcept { return q_.size(); }

    /// Renamed if the parent directory is unchanged, otherwise Moved.
    [[nodiscard]] static Action classify_rename(const std::filesystem::path& from, const std::filesystem::path& to);

private:
    struct Entry {
        Event ev;
        Clock::time_point first;
        Clock::time_point last;
    };
    using Iter = std::list<Entry>::iterator;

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
    static Key key(WatchId w, const std::filesystem::path& p) { return {w, p.native()}; }

    void add_simple(Event ev, Clock::time_point now);
    void add_rename(Event ev, Clock::time_point now);
    void erase(Iter it);
    void unmap(Iter it);

    std::chrono::milliseconds debounce_;
    std::chrono::milliseconds max_latency_;
    std::list<Entry> q_;
    // Latest Created/Modified/Deleted entry per path (only while it is still the newest thing that
    // happened to that path).
    std::unordered_map<Key, Iter, KeyHash> simple_;
    // Pending Renamed/Moved entries by their *new* path.
    std::unordered_map<Key, Iter, KeyHash> renamed_to_;
};

}  // namespace dirwatch::detail

// SPDX-License-Identifier: MIT
#pragma once

#include <dirwatch/event.hpp>

#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace dirwatch {

using namespace std::chrono_literals;

/// How events are detected.
enum class BackendKind : std::uint8_t {
    Auto,    ///< Native backend; per-watch fallback to Poll if native setup fails for a recoverable reason.
    Native,  ///< inotify (Linux) / ReadDirectoryChangesExW (Windows) / FSEvents (macOS). No fallback.
    Poll,    ///< Periodic snapshot diffing. Portable; works on network filesystems (NFS/SMB) where
             ///< kernel notifications miss changes made by other machines.
};

/// Where handlers run.
enum class DispatchMode : std::uint8_t {
    Thread,  ///< A dedicated dispatcher thread invokes handlers serially (default).
    Manual,  ///< Handlers run inside Watcher::dispatch(), called from your own loop (GUI/event loop
             ///< integration). Watcher::wait_handle() becomes readable when there is work.
};

/// Options for the Watcher as a whole.
struct WatcherOptions {
    BackendKind backend = BackendKind::Auto;
    DispatchMode dispatch = DispatchMode::Thread;

    /// Quiet period before an event is delivered. Bursts on the same path inside this window are
    /// coalesced (e.g. Created+Modified*N -> Created; Created+Deleted -> nothing). 0 = deliver raw.
    std::chrono::milliseconds debounce = 50ms;

    /// Upper bound on how long a continuously-changing path can delay delivery.
    std::chrono::milliseconds max_latency = 1000ms;

    /// Scan period for the Poll backend.
    std::chrono::milliseconds poll_interval = 1000ms;

    /// How often a lost root (see WatchOptions::rewatch) is checked for having come back.
    std::chrono::milliseconds rewatch_interval = 1000ms;
};

/// Per-watch override of the Watcher's backend.
enum class WatchBackend : std::uint8_t { Default, Native, Poll };

/// Options for one watched root.
struct WatchOptions {
    /// Watch the whole subtree (true) or only direct children (false).
    bool recursive = true;

    /// Globs (relative to the root) to ignore entirely; matching directories are not descended
    /// into, which saves OS watch handles. Example: {".git", "node_modules", "*.swp", "build/**"}.
    std::vector<std::string> exclude{};

    /// Report attribute/permission/xattr/timestamp-only changes as Modified.
    bool report_metadata_changes = false;

    /// Report Modified on directories. Off by default: Windows and macOS fire these whenever a child
    /// changes, which is almost always noise next to the child's own event.
    bool report_directory_modifications = false;

    /// When a directory appears (created or moved in), scan it and report Created for entries that
    /// already exist inside it. Closes the race where files are created before the OS watch on the
    /// new directory is in place, and makes "folder dropped into inbox" produce per-file events.
    bool scan_new_directories = true;

    /// Case-insensitive glob matching for `exclude`.
    bool case_insensitive_globs = false;

    /// Backend override for this watch (e.g. Poll for a network share while local roots stay native).
    WatchBackend backend = WatchBackend::Default;

    /// Quiet period for this watch, overriding WatcherOptions::debounce (0 = deliver raw).
    std::optional<std::chrono::milliseconds> debounce{};

    /// Report Settled for a file once it has stopped changing for this long (size and modification
    /// time unchanged; on Linux a close after writing settles it at once). 0 = off. Use it to start
    /// work on files only once they are completely written (uploads, copies, scanner output).
    std::chrono::milliseconds settle{0};

    /// Report Created (with Event::scanned set) for everything already inside the root when the
    /// watch starts, so a startup backlog goes through the same handlers as live changes.
    bool report_existing = false;

    /// When the root is deleted or moved away the watch becomes WatchState::Lost. With this set it
    /// is restored automatically once a directory exists at the same path again, and its contents
    /// are reported as Created (scanned). Useful for network shares and folders that get recreated.
    bool rewatch = false;

    /// After an Overflow error (events were lost), automatically call Watcher::rescan() for this
    /// watch.
    bool rescan_on_overflow = false;
};

/// Which events a handler receives (in addition to its ActionMask).
struct Filter {
    /// If non-empty, at least one glob must match (for Renamed/Moved: the old or the new path).
    std::vector<std::string> include{};
    /// If any glob matches, the event is skipped (for Renamed/Moved: only if both paths match).
    std::vector<std::string> exclude{};
    /// Entry types to receive.
    TypeMask types = TypeMask::all();
    /// Restrict to one watch.
    std::optional<WatchId> watch{};
    bool case_insensitive = false;
};

}  // namespace dirwatch

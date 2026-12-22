# DirWatch library reference

Everything the library does, in detail. For a quick start see the [README](../README.md).

Contents: [Features](#features) · [Event semantics](#event-semantics) ·
[Managing watches at run time](#managing-watches-at-run-time) · [Options](#options) ·
[Threading & lifetime](#threading--lifetime) · [Errors](#errors) · [Platform notes](#platform-notes) ·
[Building](#building) · [Examples](#examples) · [Layout](#layout)

## Features

* No dependencies beyond the standard library and the OS. Not even for the tests.
* Native backends: **inotify** (Linux), **ReadDirectoryChangesExW** + I/O completion port (Windows),
  **FSEvents** with file-level events (macOS). Plus a **polling** backend for network filesystems
  and other platforms.
* Debouncing/coalescing built in: a burst of writes is one `Modified`; write-to-temp-then-rename
  saves are one event on the real file; transient files never surface.
* Recursive or flat watches, gitignore-style exclude globs, per-handler include/exclude/type filters.
* **`Settled`** events when a file has finished being written, a startup **backlog report**,
  **rescan** after lost events, and **automatic re-watching** of roots that disappear and come back.
* Handlers run on a dispatcher thread (or your own event loop via `DispatchMode::Manual` and a
  pollable wait handle), serially, with exceptions caught and reported. Per-event or batch handlers.

## Event semantics

| Action     | Meaning                                                                    | `old_path` |
|------------|----------------------------------------------------------------------------|------------|
| `Created`  | Entry appeared, including **moved in** from outside the watched root       | –          |
| `Modified` | Content changed (metadata too if `report_metadata_changes`)                | –          |
| `Deleted`  | Entry disappeared, including **moved out** of the watched root             | –          |
| `Renamed`  | Name changed, same parent directory                                        | ✓          |
| `Moved`    | Parent directory changed (name may also have changed), within the root    | ✓          |
| `Settled`  | A file finished being written (only with `WatchOptions::settle`, see below) | –          |

Every `Event` carries `path`, `old_path`, `type` (`File`/`Directory`/`Symlink`/`Other`/`Unknown`),
the `watch` id, the canonical `root`, and a timestamp. `relative_path()` gives the path below the root.
`scanned` is true for `Created` events that come from a scan of existing contents
(`report_existing`, `rescan()`, a root coming back) rather than a live change.

A directory rename is **one** event; the entries inside it are not reported individually.
A directory that appears with contents (moved in, or created faster than the OS watch could be
attached) yields `Created` for each entry inside it (`scan_new_directories`, on by default).

### Coalescing (`WatcherOptions::debounce`, default 50 ms)

Changes to the same path within the quiet period are merged:

| Observed                                   | Delivered                 |
|--------------------------------------------|---------------------------|
| Created → Modified × N                     | Created                   |
| Modified × N                               | Modified                  |
| Created → … → Deleted                      | *(nothing)*               |
| Deleted → Created                          | Modified (replaced)       |
| Deleted(file) → Created(directory)         | Deleted, Created          |
| Created(tmp) → Renamed(tmp → file)         | Created(file)             |
| Renamed(a → b) → Renamed(b → c)            | Renamed/Moved(a → c)      |
| Renamed(a → b) → Deleted(b)                | Deleted(a)                |

Within a watch, events are delivered in order of first observation (a directory's `Created` always
precedes its children's); a slow watch never holds back another. A path that keeps changing is
flushed after `max_latency` (default 1 s). Set `debounce = 0ms` for raw events, or override it per
watch with `WatchOptions::debounce`. On case-insensitive filesystems (macOS default, Windows) paths
that differ only in case are coalesced as one entry.

> **Recipe — "react when a file's content changes":** subscribe to `Created | Modified`. Editors
> that save atomically (temp file + rename over the original) produce `Created` on Linux/macOS,
> because those kernels don't say that the rename replaced an existing file.

### Files that are completely written (`WatchOptions::settle`)

A `Created` event arrives as soon as a file appears, often long before an upload or copy has
finished. With `settle` set, DirWatch also tracks each new or changed file and reports `Settled`
once its size and modification time have stayed the same for that long. On Linux, closing a file
after writing it settles it immediately. A file renamed into place (`x.part` → `x`) settles under
its final name. Deleted files and directories never settle.

```cpp
auto id = w.watch("/srv/uploads", {.settle = 2s, .report_existing = true});
w.on_settled([](const dirwatch::Event& e) { process(e.path); });   // backlog included
```

## Managing watches at run time

An application that lets users add, change and remove watched folders can treat the `Watcher` as
its registry:

```cpp
auto id = w.watch(dir, opts);                       // add
w.on(Action::Created, {.watch = *id}, handler);     // per-directory actions: filter by watch id
w.infos();                                          // list: root, backend, state, options
w.unwatch(*id); id = w.watch(dir, new_opts);        // change options = re-add
w.on_state_change([](WatchId id, WatchState s) { /* show "lost"/"active" */ });
w.stats();                                          // watches, lost, pending, delivered, errors, overflows
```

* **`report_existing`** reports a root's current contents as `Created` (`scanned`) when the watch
  starts, so the backlog goes through the same handlers as live events.
* **`rescan(id)`** re-synchronises after `Overflow`: poll-backed watches report a true diff; native
  watches report every existing entry as `Created` (`scanned`), since they keep no snapshot.
  `rescan_on_overflow = true` does this automatically.
* **Lost roots:** when a watched directory is deleted or moved away you get `RootRemoved`, and the
  watch becomes `WatchState::Lost` on every backend. With **`rewatch = true`** it is restored
  automatically once a directory exists at that path again (checked every
  `WatcherOptions::rewatch_interval`) and its contents are reported as `Created` (`scanned`).
* **Batch handlers:** `on_batch(actions, filter, fn)` receives all matching events of a delivery
  round as one `std::span`, e.g. to write a burst in one database transaction.
* **Event-loop integration:** in `DispatchMode::Manual`, `w.wait_handle()` is a file descriptor
  (POSIX) or event `HANDLE` (Windows) that is readable/signalled exactly when `dispatch()` has
  something to deliver. Add it to epoll/kqueue/`poll`, `WaitForMultipleObjects`, asio, or Qt.

## Options

```cpp
dirwatch::WatcherOptions {
    .backend          = BackendKind::Auto,      // Auto | Native | Poll
    .dispatch         = DispatchMode::Thread,   // Thread | Manual (call w.dispatch())
    .debounce         = 50ms,
    .max_latency      = 1000ms,
    .poll_interval    = 1000ms,
    .rewatch_interval = 1000ms,                 // how often lost roots are checked (rewatch)
};

dirwatch::WatchOptions {
    .recursive                      = true,
    .exclude                        = {},     // globs; matching dirs are not descended into
    .report_metadata_changes        = false,  // chmod/chown/xattr/touch-only changes
    .report_directory_modifications = false,  // Windows/macOS fire these for every child change
    .scan_new_directories           = true,
    .case_insensitive_globs         = false,
    .backend                        = WatchBackend::Default,  // per-watch Native/Poll override
    .debounce                       = std::nullopt,  // per-watch override of the Watcher's debounce
    .settle                         = 0ms,    // > 0: report Settled when a file stops changing
    .report_existing                = false,  // report current contents as Created at start
    .rewatch                        = false,  // restore the watch when a removed root comes back
    .rescan_on_overflow             = false,
};

dirwatch::Filter {             // per handler
    .include = {}, .exclude = {}, .types = TypeMask::all(), .watch = {}, .case_insensitive = false,
};
```

**Globs** are matched against the `/`-separated path relative to the root. `*`, `?`, `[a-z]`,
`[!x]`, `**` (any number of directories), `{a,b}` alternatives (`*.{jpg,png}`), `\` escapes. A
pattern without `/` matches the entry *name* at any depth (`*.txt`); one with `/` matches the whole
relative path (`src/**/*.cpp`). A trailing `/` matches directories only (`cache/`). A leading `!`
negates, and the last matching pattern wins (`{"*.log", "!keep.log"}`). Exclusions apply to the
whole subtree (`node_modules` excludes everything below it); as in `.gitignore`, a negation cannot
bring back an entry whose parent directory is excluded (use `build/*`, not `build`, for that).
On macOS, exclude patterns that name a literal directory (`node_modules`, `build/out`) are also
passed to FSEvents so the kernel skips them.

`BackendKind::Auto` uses the native backend and falls back to polling per watch when the native
one can't be set up (e.g. the Linux inotify watch limit). `w.backend(id)` tells you which one is serving.

**Network filesystems:** kernel notifications on NFS/SMB mounts only see changes made *by the
local machine*. Use `{.backend = WatchBackend::Poll}` for those watches while keeping local ones native.

## Threading & lifetime

* Every `Watcher` member function is thread-safe and may be called from inside a handler
  (`off()` the current subscription, `unwatch()`, even `stop()` or destroying the `Watcher`).
* Handlers are never invoked concurrently. Keep them short and hand heavy work to your own pool
  (see `examples/inbox_processor.cpp`).
* After `off(id)` / `unwatch(id)` returns, that handler / watch receives nothing further.
* Handler exceptions become `ErrorCode::HandlerException` errors; delivery continues.

## Errors

`watch()` returns `std::expected<WatchId, Error>`. Asynchronous problems go to `on_error()`:

| Code            | When                                                                                 |
|-----------------|--------------------------------------------------------------------------------------|
| `Overflow`      | The kernel dropped events (huge bursts). Call `rescan(id)` (or set `rescan_on_overflow`). |
| `RootRemoved`   | The watched directory itself was deleted/moved. The watch becomes `Lost` (see `rewatch`). |
| `ResourceLimit` | e.g. `fs.inotify.max_user_watches` reached (one watch per directory on Linux).       |
| `HandlerException` | A handler threw.                                                                 |

## Platform notes

| | Linux (inotify) | Windows (RDCW-Ex) | macOS (FSEvents) | Poll |
|---|---|---|---|---|
| Rename pairing | cookie | file id | inode | inode / file id |
| Deleted entry type | dir vs. file | exact | exact | exact |
| Cost | 1 kernel watch per directory | 1 handle per root | 1 stream per root | full scan per interval |
| `Settled` | on close after writing, or quiet period | quiet period | quiet period | quiet period |

* **Linux:** each directory needs an inotify watch; large trees may need
  `sysctl fs.inotify.max_user_watches=524288`. A deleted non-directory is reported as `File`.
* **Windows:** requires Windows 10 1709+ for typed deletions and cross-directory `Moved`; on older
  systems and filesystems without the extended API it falls back automatically, reporting moves as
  `Deleted` + `Created` and deletions with type `Unknown`. Paths beyond `MAX_PATH` work.
* **macOS:** requires 10.13+. FSEvents reports accumulated flags rather than discrete operations;
  DirWatch interprets them against current filesystem state (see comments in
  `src/backend_fsevents.cpp`). Non-recursive watches are filtered in user space. Copies that keep
  the source's creation date (Finder, `ditto`, `cp -p`) are reported as `Created`, except when the
  source itself was created less than a minute before the watch started. In the first minute of a
  watch, a file created and deleted within one burst may surface as a lone `Deleted`.
* **Poll:** on filesystems with coarse timestamps (FAT, HFS+, some network filesystems) a file
  rewritten with the same size within one timestamp tick is still detected: recently modified files
  up to 1 MiB are also compared by content hash. A scan that catches a directory or file mid-move
  is retried, so moves aren't misreported as delete + create.

## Building

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release   # add -DDIRWATCH_CXX_STANDARD=26 for C++26 (GCC 14+/Clang 17+)
cmake --build build
ctest --test-dir build --output-on-failure
```

Requires CMake ≥ 3.21 and a C++23 standard library with `<expected>` and `<format>`:
GCC 13+, Clang 17+ with libc++, Clang 19+ with libstdc++, MSVC 19.36+ (VS 2022 17.6), Xcode 15+.
(Clang ≤ 18 cannot use libstdc++'s `<expected>`; use `-stdlib=libc++` or a newer Clang.)

Use it from another project:

```cmake
add_subdirectory(third_party/dirwatch)            # or FetchContent, or:
find_package(dirwatch CONFIG REQUIRED)            # after `cmake --install`
target_link_libraries(app PRIVATE dirwatch::dirwatch)
```

Cross-compiling for Windows from Linux: `-DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake`.

## Examples

* **`dirwatch-cli DIR...`**: prints every event; `--poll`, `--flat`, `--exclude`, `--include`, `--debounce`.
* **`inbox_processor DIR`**: the smallest useful drop-folder program.
* **`inbox_service --inbox DIR`**: the same idea built to run unattended. It processes the backlog
  at start-up, waits for files to stop changing, moves them to `processed/` or `failed/` without
  overwriting, recovers from overflow and from the inbox being deleted, rescans on `SIGHUP` /
  `paramchange`, and stops gracefully. It runs as a Windows service with `--service`.
  [`examples/inbox_service/deploy/`](../examples/inbox_service/deploy/README.md) has the files to start
  it at boot with systemd, launchd or the Windows Service Control Manager.

## Layout

```
include/dirwatch/   public API: watcher.hpp, event.hpp, options.hpp, error.hpp, glob.hpp
src/watcher.cpp     routing (raw event -> per-root event), dispatcher, subscriptions
src/coalescer.*     debounce/merge rules (pure, unit-tested with injected time)
src/backend_*.cpp   inotify | windows | fsevents | poll | none
examples/           dirwatch-cli (print events), inbox_processor (minimal drop folder),
                    inbox_service (production drop-folder service + systemd/launchd/Windows service files)
tests/              unit tests + integration tests that run every scenario on native and poll
```

Backends only report raw facts (absolute paths, rename pairs, types). The core decides, per
watched root, whether a rename is `Renamed`, `Moved`, `Created` (moved in) or `Deleted` (moved
out), applies excludes and recursion, then coalesces, so semantics are identical across platforms.

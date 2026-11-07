# dirwatch

Cross-platform, event-driven directory watching for C++23 (C++26-ready). Register handlers for
files and directories being **created, modified, deleted, renamed or moved**, on **Linux, Windows
and macOS**, with one API and consistent semantics.

```cpp
#include <dirwatch/dirwatch.hpp>

dirwatch::Watcher w;

w.on(dirwatch::Action::Created | dirwatch::Action::Moved,
     {.include = {"*.csv"}, .types = dirwatch::EntryType::File},
     [](const dirwatch::Event& e) { ingest(e.path); });

w.on_renamed([](const dirwatch::Event& e) {
    std::cout << std::format("{}\n", e);   // "renamed   file    /a/old.txt -> /a/new.txt"
});

w.on_error([](const dirwatch::Error& e) { log(e.message()); });

if (auto id = w.watch("/data/inbox", {.exclude = {".git", "*.part"}}); !id)
    std::cerr << id.error().message() << '\n';
```

* No dependencies beyond the standard library and the OS. Not even for the tests.
* Native backends: **inotify** (Linux), **ReadDirectoryChangesExW** + I/O completion port (Windows),
  **FSEvents** with file-level events (macOS). Plus a **polling** backend for network filesystems
  and other platforms.
* Debouncing/coalescing built in: a burst of writes is one `Modified`; write-to-temp-then-rename
  saves are one event on the real file; transient files never surface.
* Recursive or flat watches, gitignore-style exclude globs, per-handler include/exclude/type filters.
* Handlers run on a dispatcher thread (or your own loop via `DispatchMode::Manual`), serially,
  with exceptions caught and reported.

## Event semantics

| Action     | Meaning                                                                    | `old_path` |
|------------|----------------------------------------------------------------------------|------------|
| `Created`  | Entry appeared, including **moved in** from outside the watched root       | –          |
| `Modified` | Content changed (metadata too if `report_metadata_changes`)                | –          |
| `Deleted`  | Entry disappeared, including **moved out** of the watched root             | –          |
| `Renamed`  | Name changed, same parent directory                                        | ✓          |
| `Moved`    | Parent directory changed (name may also have changed), within the root    | ✓          |

Every `Event` carries `path`, `old_path`, `type` (`File`/`Directory`/`Symlink`/`Other`/`Unknown`),
the `watch` id, the canonical `root`, and a timestamp. `relative_path()` gives the path below the root.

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
| Created(tmp) → Renamed(tmp → file)         | Created(file)             |
| Renamed(a → b) → Renamed(b → c)            | Renamed/Moved(a → c)      |
| Renamed(a → b) → Deleted(b)                | Deleted(a)                |

Events are delivered in order of first observation (a directory's `Created` always precedes its
children's). A path that keeps changing is flushed after `max_latency` (default 1 s). Set
`debounce = 0ms` for raw events.

> **Recipe — "react when a file's content changes":** subscribe to `Created | Modified`. Editors
> that save atomically (temp file + rename over the original) produce `Created` on Linux/macOS,
> because those kernels don't say that the rename replaced an existing file.

## Options

```cpp
dirwatch::WatcherOptions {
    .backend       = BackendKind::Auto,      // Auto | Native | Poll
    .dispatch      = DispatchMode::Thread,   // Thread | Manual (call w.dispatch())
    .debounce      = 50ms,
    .max_latency   = 1000ms,
    .poll_interval = 1000ms,
};

dirwatch::WatchOptions {
    .recursive                      = true,
    .exclude                        = {},     // globs; matching dirs are not descended into
    .report_metadata_changes        = false,  // chmod/chown/xattr/touch-only changes
    .report_directory_modifications = false,  // Windows/macOS fire these for every child change
    .scan_new_directories           = true,
    .case_insensitive_globs         = false,
    .backend                        = WatchBackend::Default,  // per-watch Native/Poll override
};

dirwatch::Filter {             // per handler
    .include = {}, .exclude = {}, .types = TypeMask::all(), .watch = {}, .case_insensitive = false,
};
```

**Globs** are matched against the `/`-separated path relative to the root. `*`, `?`, `[a-z]`,
`[!x]`, `**` (any number of directories), `\` escapes. A pattern without `/` matches the entry
*name* at any depth (`*.txt`); one with `/` matches the whole relative path (`src/**/*.cpp`).
Exclusions apply to the whole subtree (`node_modules` excludes everything below it).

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
| `Overflow`      | The kernel dropped events (huge bursts). Rescan if you need exact state.             |
| `RootRemoved`   | The watched directory itself was deleted/moved. The watch is inert; `unwatch()` it.  |
| `ResourceLimit` | e.g. `fs.inotify.max_user_watches` reached (one watch per directory on Linux).       |
| `HandlerException` | A handler threw.                                                                 |

## Platform notes

| | Linux (inotify) | Windows (RDCW-Ex) | macOS (FSEvents) | Poll |
|---|---|---|---|---|
| Rename pairing | cookie | file id | inode | inode / file id |
| Deleted entry type | dir vs. file | exact | exact | exact |
| Cost | 1 kernel watch per directory | 1 handle per root | 1 stream per root | full scan per interval |

* **Linux:** each directory needs an inotify watch; large trees may need
  `sysctl fs.inotify.max_user_watches=524288`. A deleted non-directory is reported as `File`.
* **Windows:** requires Windows 10 1709+ for typed deletions and cross-directory `Moved`; on older
  systems and filesystems without the extended API it falls back automatically, reporting moves as
  `Deleted` + `Created` and deletions with type `Unknown`. Paths beyond `MAX_PATH` work.
* **macOS:** requires 10.13+. FSEvents reports accumulated flags rather than discrete operations;
  dirwatch interprets them against current filesystem state (see comments in
  `src/backend_fsevents.cpp`). Non-recursive watches are filtered in user space.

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
  [`examples/inbox_service/deploy/`](examples/inbox_service/deploy/README.md) has the files to start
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

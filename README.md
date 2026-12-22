# DirWatch

Watch folders for changes from C++. You get an event when a file or directory is **created,
modified, deleted, renamed or moved**, with the same API and the same behaviour on **Linux,
Windows and macOS**.

It is a C++23 library with no dependencies beyond the standard library and the OS.

## Try it

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
build/examples/dirwatch-cli ~/Downloads
```

Now add, rename or delete a file in that folder:

```
watching [1] /home/me/Downloads
    1.002s [1] created   file    /home/me/Downloads/report.csv
    1.506s [1] renamed   file    /home/me/Downloads/report.csv -> /home/me/Downloads/done.csv
```

You need CMake 3.21+ and a C++23 compiler: GCC 13+, Clang 17+ with libc++ (19+ with libstdc++),
Visual Studio 2022 17.6+ or Xcode 15+. With Visual Studio the program is at
`build\examples\Release\dirwatch-cli.exe`.

## Use the library

```cpp
#include <dirwatch/dirwatch.hpp>

#include <iostream>

int main() {
    dirwatch::Watcher w;

    // Print every change.
    w.on_any([](const dirwatch::Event& e) { std::cout << std::format("{}\n", e); });

    // React only to new CSV files.
    w.on(dirwatch::Action::Created | dirwatch::Action::Moved,
         {.include = {"*.csv"}, .types = dirwatch::EntryType::File},
         [](const dirwatch::Event& e) { std::cout << "new CSV: " << e.path << '\n'; });

    w.on_error([](const dirwatch::Error& e) { std::cerr << e.message() << '\n'; });

    if (auto id = w.watch("/data/inbox", {.exclude = {".git", "*.part"}}); !id) {
        std::cerr << id.error().message() << '\n';
        return 1;
    }

    std::cin.get();   // handlers run on a background thread; press Enter to quit
}
```

Add it to your CMake project:

```cmake
add_subdirectory(third_party/dirwatch)            # or FetchContent, or find_package after installing
target_link_libraries(app PRIVATE dirwatch::dirwatch)
```

Good to know from the start:

* Watches are recursive, and a burst of changes to one file arrives as one event.
* Handlers run one at a time on the watcher's own thread. Keep them short.
* A `Created` event arrives as soon as a file appears, which can be before it is completely
  written. To act on finished files, watch with `{.settle = 2s}` and use `w.on_settled(...)`.
* To also get the files that are already in the folder, add `.report_existing = true`.
* On network drives (NFS, SMB) use `{.backend = dirwatch::WatchBackend::Poll}`.

Everything else (all options, glob patterns, exact event rules, errors, platform differences) is
in the [library reference](docs/library.md).

## Examples

* `dirwatch-cli DIR...` prints every event.
* `inbox_processor DIR` is the smallest useful drop-folder program.
* `inbox_service --inbox DIR` is the same idea built to run unattended, with
  [files to start it at boot](examples/inbox_service/deploy/README.md).

## License

MIT, see [LICENSE](LICENSE).

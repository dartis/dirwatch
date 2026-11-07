// SPDX-License-Identifier: MIT
// Integration tests against the real filesystem. Every scenario runs on the native backend and on
// the polling backend.
#include "harness.hpp"

#include <dirwatch/dirwatch.hpp>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <random>
#include <thread>

using namespace dirwatch;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

struct TempDir {
    fs::path path;
    TempDir() {
        std::random_device rd;
        const auto base = fs::temp_directory_path() / ("dirwatch-test-" + std::to_string(rd()) + std::to_string(rd()));
        fs::create_directories(base);
        path = fs::canonical(base);  // macOS: /var -> /private/var
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    fs::path operator/(const char* rel) const { return path / fs::path(rel); }
};

void write_file(const fs::path& p, std::string_view content = "hello") {
    std::ofstream(p, std::ios::binary | std::ios::app) << content;
}

struct Recorder {
    std::mutex m;
    std::condition_variable cv;
    std::vector<Event> events;
    std::vector<Error> errors;

    void attach(Watcher& w) {
        w.on_any([this](const Event& e) {
            std::lock_guard lk(m);
            events.push_back(e);
            cv.notify_all();
        });
        w.on_error([this](const Error& e) {
            std::lock_guard lk(m);
            errors.push_back(e);
            cv.notify_all();
        });
    }

    static bool same(const fs::path& a, const fs::path& b) { return a.lexically_normal() == b.lexically_normal(); }

    bool has_locked(Action a, const fs::path& p, const fs::path& old) const {
        for (const auto& e : events)
            if (e.action == a && same(e.path, p) && (old.empty() || same(e.old_path, old))) return true;
        return false;
    }

    bool wait(Action a, const fs::path& p, const fs::path& old = {}, std::chrono::milliseconds t = 4000ms) {
        std::unique_lock lk(m);
        return cv.wait_for(lk, t, [&] { return has_locked(a, p, old); });
    }

    bool wait_error(ErrorCode c, std::chrono::milliseconds t = 4000ms) {
        std::unique_lock lk(m);
        return cv.wait_for(lk, t, [&] {
            for (const auto& e : errors)
                if (e.code == c) return true;
            return false;
        });
    }

    bool any_about(const fs::path& p) {
        std::lock_guard lk(m);
        for (const auto& e : events)
            if (same(e.path, p) || same(e.old_path, p)) return true;
        return false;
    }

    std::size_t count() {
        std::lock_guard lk(m);
        return events.size();
    }

    void clear() {
        std::lock_guard lk(m);
        events.clear();
    }

    void dump() {
        std::lock_guard lk(m);
        for (const auto& e : events) std::printf("    event: %s\n", to_string(e).c_str());
        for (const auto& e : errors) std::printf("    error: %s\n", e.message().c_str());
    }
};

WatcherOptions options_for(BackendKind k) {
    WatcherOptions o;
    o.backend = k;
    o.debounce = 30ms;
    o.poll_interval = 40ms;
    return o;
}

// Long enough for any in-flight event to be delivered and for the poll backend to rescan.
void settle() { std::this_thread::sleep_for(250ms); }

#define EXPECT_EVENT(rec, ...)                    \
    do {                                          \
        if (!(rec).wait(__VA_ARGS__)) {           \
            CHECK(!"expected " #__VA_ARGS__);     \
            (rec).dump();                         \
        }                                         \
    } while (0)

#define BACKEND_TEST(name)                                                          \
    static void DW_CAT(body_, __LINE__)(BackendKind);                               \
    TEST("native: " name) { DW_CAT(body_, __LINE__)(BackendKind::Native); }         \
    TEST("poll:   " name) { DW_CAT(body_, __LINE__)(BackendKind::Poll); }           \
    static void DW_CAT(body_, __LINE__)([[maybe_unused]] BackendKind kind)

}  // namespace

BACKEND_TEST("create, modify, delete") {
    TempDir d;
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    auto id = w.watch(d.path);
    REQUIRE(id.has_value());
    CHECK(w.backend(*id) == kind);

    write_file(d / "a.txt");
    EXPECT_EVENT(r, Action::Created, d / "a.txt");
    settle();
    write_file(d / "a.txt", " more");
    EXPECT_EVENT(r, Action::Modified, d / "a.txt");
    settle();
    fs::remove(d / "a.txt");
    EXPECT_EVENT(r, Action::Deleted, d / "a.txt");

    std::lock_guard lk(r.m);
    for (const auto& e : r.events) {
        CHECK(e.watch == *id);
        CHECK(e.root == d.path);
        CHECK(e.relative_path() == "a.txt");
        // The legacy Windows API (pre-1709, some network shares) cannot type a deletion.
        CHECK(e.type == EntryType::File || (e.action == Action::Deleted && e.type == EntryType::Unknown));
    }
}

BACKEND_TEST("rename within a directory is Renamed, across directories is Moved") {
    TempDir d;
    fs::create_directories(d / "sub");
    write_file(d / "a.txt");
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    REQUIRE(w.watch(d.path));
    settle();

    fs::rename(d / "a.txt", d / "b.txt");
    EXPECT_EVENT(r, Action::Renamed, d / "b.txt", d / "a.txt");
    settle();
    fs::rename(d / "b.txt", d / "sub/b.txt");
    EXPECT_EVENT(r, Action::Moved, d / "sub/b.txt", d / "b.txt");
}

BACKEND_TEST("directory rename is one event and later paths follow it") {
    TempDir d;
    fs::create_directories(d / "old/deep");
    write_file(d / "old/deep/f.txt");
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    REQUIRE(w.watch(d.path));
    settle();

    fs::rename(d / "old", d / "new");
    EXPECT_EVENT(r, Action::Renamed, d / "new", d / "old");
    settle();
    CHECK(!r.any_about(d / "new/deep/f.txt"));  // children are implied by the directory rename
    write_file(d / "new/deep/g.txt");
    EXPECT_EVENT(r, Action::Created, d / "new/deep/g.txt");
}

BACKEND_TEST("moving in and out of the tree is Created and Deleted") {
    TempDir d, outside;
    write_file(outside / "in.txt");
    write_file(d / "out.txt");
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    REQUIRE(w.watch(d.path));
    settle();

    fs::rename(outside / "in.txt", d / "in.txt");
    EXPECT_EVENT(r, Action::Created, d / "in.txt");
    fs::rename(d / "out.txt", outside / "out.txt");
    EXPECT_EVENT(r, Action::Deleted, d / "out.txt");
}

BACKEND_TEST("directory moved in with contents reports each entry") {
    TempDir d, outside;
    fs::create_directories(outside / "pkg/inner");
    write_file(outside / "pkg/a.csv");
    write_file(outside / "pkg/inner/b.csv");
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    REQUIRE(w.watch(d.path));
    settle();

    fs::rename(outside / "pkg", d / "pkg");
    EXPECT_EVENT(r, Action::Created, d / "pkg");
    EXPECT_EVENT(r, Action::Created, d / "pkg/a.csv");
    EXPECT_EVENT(r, Action::Created, d / "pkg/inner/b.csv");
}

BACKEND_TEST("rapidly created nested tree is fully reported") {
    TempDir d;
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    REQUIRE(w.watch(d.path));

    fs::create_directories(d / "x/y/z");
    write_file(d / "x/y/z/f1");
    write_file(d / "x/f2");
    EXPECT_EVENT(r, Action::Created, d / "x");
    EXPECT_EVENT(r, Action::Created, d / "x/y/z");
    EXPECT_EVENT(r, Action::Created, d / "x/y/z/f1");
    EXPECT_EVENT(r, Action::Created, d / "x/f2");
    settle();
    write_file(d / "x/y/z/f3");  // the new directories are watched now
    EXPECT_EVENT(r, Action::Created, d / "x/y/z/f3");
}

BACKEND_TEST("atomic save via temp file + rename reports only the target") {
    TempDir d;
    write_file(d / "config.json", "{}");
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    REQUIRE(w.watch(d.path));
    settle();

    write_file(d / ".config.json.tmp", "{\"a\":1}");
    fs::rename(d / ".config.json.tmp", d / "config.json");
    const bool got = r.wait(Action::Created, d / "config.json", {}, 1500ms) || r.wait(Action::Modified, d / "config.json", {}, 10ms);
    CHECK(got);
    settle();
    CHECK(!r.any_about(d / ".config.json.tmp"));
    if (!got) r.dump();
}

BACKEND_TEST("exclude globs prune subtrees") {
    TempDir d;
    fs::create_directories(d / "node_modules/lib");
    fs::create_directories(d / "src");
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    REQUIRE(w.watch(d.path, {.exclude = {"node_modules", "*.swp"}}));
    settle();

    write_file(d / "node_modules/lib/x.js");
    write_file(d / "src/.main.cpp.swp");
    write_file(d / "src/main.cpp");
    EXPECT_EVENT(r, Action::Created, d / "src/main.cpp");
    settle();
    CHECK(!r.any_about(d / "node_modules/lib/x.js"));
    CHECK(!r.any_about(d / "src/.main.cpp.swp"));
}

BACKEND_TEST("non-recursive watch ignores subdirectories") {
    TempDir d;
    fs::create_directories(d / "sub");
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    REQUIRE(w.watch(d.path, {.recursive = false}));
    settle();

    write_file(d / "sub/deep.txt");
    write_file(d / "top.txt");
    EXPECT_EVENT(r, Action::Created, d / "top.txt");
    settle();
    CHECK(!r.any_about(d / "sub/deep.txt"));
}

BACKEND_TEST("subscription filters by action, glob and type") {
    TempDir d;
    Watcher w(options_for(kind));
    Recorder all;
    all.attach(w);
    std::mutex m;
    std::vector<fs::path> csv_created;
    w.on(Action::Created, {.include = {"*.csv"}, .types = EntryType::File}, [&](const Event& e) {
        std::lock_guard lk(m);
        csv_created.push_back(e.path);
    });
    REQUIRE(w.watch(d.path));

    fs::create_directories(d / "dir.csv");
    write_file(d / "a.txt");
    write_file(d / "b.csv");
    EXPECT_EVENT(all, Action::Created, d / "b.csv");
    EXPECT_EVENT(all, Action::Created, d / "a.txt");
    EXPECT_EVENT(all, Action::Created, d / "dir.csv");
    settle();
    std::lock_guard lk(m);
    CHECK(csv_created.size() == 1);
    CHECK(!csv_created.empty() && csv_created[0] == d / "b.csv");
}

BACKEND_TEST("overlapping roots each get their own event") {
    TempDir d;
    fs::create_directories(d / "sub");
    Watcher w(options_for(kind));
    std::mutex m;
    std::vector<WatchId> ids;
    w.on_created([&](const Event& e) {
        std::lock_guard lk(m);
        ids.push_back(e.watch);
    });
    auto outer = w.watch(d.path);
    auto inner = w.watch(d / "sub");
    REQUIRE(outer && inner);
    settle();
    write_file(d / "sub/f");
    std::this_thread::sleep_for(400ms);
    std::lock_guard lk(m);
    CHECK(ids.size() == 2);
    CHECK(std::ranges::count(ids, *outer) == 1);
    CHECK(std::ranges::count(ids, *inner) == 1);
}

BACKEND_TEST("unwatch stops delivery") {
    TempDir d;
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    auto id = w.watch(d.path);
    REQUIRE(id);
    write_file(d / "1");
    EXPECT_EVENT(r, Action::Created, d / "1");
    CHECK(w.unwatch(*id));
    CHECK(!w.unwatch(*id));
    CHECK(w.watches().empty());
    write_file(d / "2");
    settle();
    CHECK(!r.any_about(d / "2"));
}

BACKEND_TEST("handler exceptions are reported and do not stop delivery") {
    TempDir d;
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    w.on_created([](const Event& e) {
        if (e.path.filename() == "boom") throw std::runtime_error("kaboom");
    });
    REQUIRE(w.watch(d.path));
    write_file(d / "boom");
    CHECK(r.wait_error(ErrorCode::HandlerException));
    settle();
    write_file(d / "after");
    EXPECT_EVENT(r, Action::Created, d / "after");
}

BACKEND_TEST("removing the root reports RootRemoved") {
    TempDir d;
    fs::create_directories(d / "root/child");
    write_file(d / "root/child/f");
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    REQUIRE(w.watch(d / "root"));
    settle();
    fs::remove_all(d / "root");
    CHECK(r.wait_error(ErrorCode::RootRemoved));
}

BACKEND_TEST("manual dispatch delivers on the caller's thread") {
    TempDir d;
    auto o = options_for(kind);
    o.dispatch = DispatchMode::Manual;
    Watcher w(o);
    std::thread::id handler_thread;
    std::vector<Event> got;
    w.on_any([&](const Event& e) {
        handler_thread = std::this_thread::get_id();
        got.push_back(e);
    });
    REQUIRE(w.watch(d.path));
    write_file(d / "m.txt");
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    while (got.empty() && std::chrono::steady_clock::now() < deadline) w.dispatch(100ms);
    REQUIRE(!got.empty());
    CHECK(handler_thread == std::this_thread::get_id());
    CHECK(got[0].action == Action::Created);
}

BACKEND_TEST("stop and unsubscribe from inside a handler") {
    TempDir d;
    Watcher w(options_for(kind));
    std::atomic<int> calls{0};
    SubscriptionId sub = 0;
    sub = w.on_any([&](const Event&) {
        ++calls;
        w.off(sub);
    });
    std::atomic<bool> stopped{false};
    w.on_created([&](const Event& e) {
        if (e.path.filename() == "stop") {
            w.stop();
            stopped = true;
        }
    });
    REQUIRE(w.watch(d.path));
    write_file(d / "a");
    write_file(d / "b");
    settle();
    CHECK(calls == 1);
    write_file(d / "stop");
    for (int i = 0; i < 100 && !stopped; ++i) std::this_thread::sleep_for(20ms);
    CHECK(stopped);
    CHECK(!w.running());
}

TEST("watch() validates its argument") {
    TempDir d;
    write_file(d / "file");
    Watcher w;
    auto missing = w.watch(d / "nope");
    REQUIRE(!missing);
    CHECK(missing.error().code == ErrorCode::InvalidPath);
    auto notdir = w.watch(d / "file");
    REQUIRE(!notdir);
    CHECK(notdir.error().code == ErrorCode::NotADirectory);
}

TEST("watcher can be destroyed from inside its own handler") {
    TempDir d;
    auto w = std::make_unique<Watcher>(options_for(BackendKind::Native));
    std::atomic<bool> done{false};
    w->on_any([&](const Event&) {
        if (w) {
            w.reset();
            done = true;
        }
    });
    REQUIRE(w->watch(d.path));
    write_file(d / "x");
    for (int i = 0; i < 200 && !done; ++i) std::this_thread::sleep_for(20ms);
    CHECK(done);
}

int main(int argc, char** argv) { return dwtest::run_all(argc, argv); }

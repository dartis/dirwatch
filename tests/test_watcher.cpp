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

#if defined(__APPLE__)
#include <sys/attr.h>
#include <unistd.h>
#endif
#if !defined(_WIN32)
#include <poll.h>
#endif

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

/// Give `p` an old creation (birth) time, as copy tools like ditto, Finder and cp -p do. Only
/// macOS exposes a settable birth time; elsewhere this is a no-op.
void backdate_birth_time([[maybe_unused]] const fs::path& p) {
#if defined(__APPLE__)
    attrlist al{};
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.commonattr = ATTR_CMN_CRTIME;
    timespec ts{.tv_sec = 1577836800, .tv_nsec = 0};  // 2020-01-01
    ::setattrlist(p.c_str(), &al, &ts, sizeof ts, 0);
#endif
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

BACKEND_TEST("copy via temp file + rename keeping an old creation date is Created") {
    TempDir d;
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    REQUIRE(w.watch(d.path));
    settle();

    // What ditto / Finder do: write a temp file, give it the source's creation date, rename it.
    write_file(d / ".copy.tmp", "payload");
    backdate_birth_time(d / ".copy.tmp");
    fs::rename(d / ".copy.tmp", d / "copied.txt");
    EXPECT_EVENT(r, Action::Created, d / "copied.txt");
    settle();
    CHECK(!r.any_about(d / ".copy.tmp"));
}

BACKEND_TEST("directory moved out of an excluded subtree reports its contents") {
    TempDir d;
    fs::create_directories(d / "excluded/pkg/inner");
    write_file(d / "excluded/pkg/a.csv");
    write_file(d / "excluded/pkg/inner/b.csv");
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    REQUIRE(w.watch(d.path, {.exclude = {"excluded"}}));
    settle();

    fs::rename(d / "excluded/pkg", d / "pkg");
    EXPECT_EVENT(r, Action::Created, d / "pkg");
    EXPECT_EVENT(r, Action::Created, d / "pkg/a.csv");
    EXPECT_EVENT(r, Action::Created, d / "pkg/inner/b.csv");
    settle();
    write_file(d / "pkg/inner/c.csv");  // and it is watched from now on
    EXPECT_EVENT(r, Action::Created, d / "pkg/inner/c.csv");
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

namespace {

/// Event lines "action relpath" for one watch, in delivery order.
std::vector<std::string> lines(Recorder& r) {
    std::lock_guard lk(r.m);
    std::vector<std::string> out;
    for (const auto& e : r.events) out.push_back(std::string(to_string(e.action)) + " " + to_utf8(e.relative_path()));
    return out;
}

std::ptrdiff_t index_of(const std::vector<std::string>& v, const std::string& s) {
    auto it = std::ranges::find(v, s);
    return it == v.end() ? -1 : it - v.begin();
}

}  // namespace

BACKEND_TEST("settle reports Settled once a file stops changing, after its Created") {
    TempDir d;
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    WatchOptions o;
    o.settle = 300ms;
    REQUIRE(w.watch(d.path, o));
    // Keep writing for a while: no Settled may arrive before the writes stop. (On Linux every
    // close settles at once, so write through one open handle as a real copy would.)
    {
        std::ofstream f(d / "upload.bin", std::ios::binary);
        for (int i = 0; i < 8; ++i) {
            f << std::string(1024, 'x') << std::flush;
            std::this_thread::sleep_for(60ms);
        }
        CHECK(index_of(lines(r), "settled upload.bin") < 0);  // still being written
    }
    EXPECT_EVENT(r, Action::Settled, d / "upload.bin", {}, 6000ms);
    const auto l = lines(r);
    CHECK(index_of(l, "created upload.bin") >= 0);
    CHECK(index_of(l, "created upload.bin") < index_of(l, "settled upload.bin"));
    CHECK(std::ranges::count(l, "settled upload.bin") == 1);
    // Directories never settle; deleted files never settle.
    fs::create_directories(d / "dir");
    write_file(d / "gone.txt");
    fs::remove(d / "gone.txt");
    std::this_thread::sleep_for(900ms);
    CHECK(index_of(lines(r), "settled dir") < 0);
#if !defined(__linux__)  // Linux: closed after writing = settled, even if deleted right after
    CHECK(index_of(lines(r), "settled gone.txt") < 0);
#endif
    CHECK(w.stats().settling_files == 0);
}

BACKEND_TEST("settle tracks the final name of a file renamed into place") {
    TempDir d;
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    WatchOptions o;
    o.settle = 800ms;
    REQUIRE(w.watch(d.path, o));
    write_file(d / "report.pdf.part", "partial");
    settle();
    fs::rename(d / "report.pdf.part", d / "report.pdf");
    EXPECT_EVENT(r, Action::Settled, d / "report.pdf");
#if !defined(__linux__)  // on Linux the close after writing settles the .part file at once
    CHECK(index_of(lines(r), "settled report.pdf.part") < 0);
#endif
}

BACKEND_TEST("report_existing reports what is already there as scanned Created") {
    TempDir d;
    fs::create_directories(d / "sub");
    fs::create_directories(d / "skip");
    write_file(d / "a.txt");
    write_file(d / "sub/b.txt");
    write_file(d / "skip/c.txt");
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    WatchOptions o;
    o.report_existing = true;
    o.exclude = {"skip"};
    REQUIRE(w.watch(d.path, o));
    EXPECT_EVENT(r, Action::Created, d / "sub/b.txt");
    EXPECT_EVENT(r, Action::Created, d / "a.txt");
    settle();
    const auto l = lines(r);
    CHECK(index_of(l, "created sub") >= 0 && index_of(l, "created sub") < index_of(l, "created sub/b.txt"));
    CHECK(!r.any_about(d / "skip/c.txt"));
    std::lock_guard lk(r.m);
    for (const auto& e : r.events) CHECK(e.scanned);
}

BACKEND_TEST("rescan re-synchronises a watch") {
    TempDir d;
    write_file(d / "a.txt");
    auto opts = options_for(kind);
    opts.poll_interval = 60s;  // the poll backend would otherwise find the change by itself
    Watcher w(opts);
    Recorder r;
    r.attach(w);
    auto id = w.watch(d.path);
    REQUIRE(id);
    settle();
    if (kind == BackendKind::Poll) {
        write_file(d / "b.txt");  // missed until the next poll, a minute away
        settle();
        CHECK(!r.any_about(d / "b.txt"));
        CHECK(w.rescan(*id));
        EXPECT_EVENT(r, Action::Created, d / "b.txt");
        CHECK(!r.any_about(d / "a.txt"));  // a diff, not a full report
    } else {
        CHECK(w.rescan(*id));
        EXPECT_EVENT(r, Action::Created, d / "a.txt");
        settle();
        std::lock_guard lk(r.m);
        // (FSEvents may also deliver a stray live event for the write made just before the watch.)
        for (const auto& e : r.events)
            if (e.action == Action::Created) CHECK(e.scanned);
    }
    CHECK(!w.rescan(*id + 100));
}

BACKEND_TEST("a lost root stays inert without rewatch") {
    TempDir d;
    fs::create_directories(d / "root");
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    std::atomic<int> lost{0};
    w.on_state_change([&](WatchId, WatchState s) { lost += s == WatchState::Lost ? 1 : 0; });
    auto id = w.watch(d / "root");
    REQUIRE(id);
    settle();
    fs::remove_all(d / "root");
    CHECK(r.wait_error(ErrorCode::RootRemoved));
    settle();
    CHECK(w.state(*id) == WatchState::Lost);
    CHECK(lost == 1);
    CHECK(w.stats().lost_watches == 1);
    r.clear();
    fs::create_directories(d / "root");
    write_file(d / "root/new.txt");
    std::this_thread::sleep_for(600ms);
    CHECK(!r.any_about(d / "root/new.txt"));  // the poll backend used to resurrect it
    CHECK(w.state(*id) == WatchState::Lost);
    std::lock_guard lk(r.m);
    CHECK(std::ranges::count_if(r.errors, [](const Error& e) { return e.code == ErrorCode::RootRemoved; }) == 1);
}

BACKEND_TEST("rewatch restores a root that comes back and reports its contents") {
    TempDir d;
    fs::create_directories(d / "share");
    auto opts = options_for(kind);
    opts.rewatch_interval = 50ms;
    Watcher w(opts);
    Recorder r;
    r.attach(w);
    std::mutex sm;
    std::vector<WatchState> states;
    w.on_state_change([&](WatchId, WatchState s) {
        std::lock_guard lk(sm);
        states.push_back(s);
    });
    WatchOptions o;
    o.rewatch = true;
    auto id = w.watch(d / "share", o);
    REQUIRE(id);
    settle();
    fs::remove_all(d / "share");
    CHECK(r.wait_error(ErrorCode::RootRemoved));
    settle();
    CHECK(w.state(*id) == WatchState::Lost);

    fs::create_directories(d / "share");
    write_file(d / "share/back.txt");
    EXPECT_EVENT(r, Action::Created, d / "share/back.txt");
    CHECK(w.state(*id) == WatchState::Active);
    settle();
    write_file(d / "share/live.txt");  // and it is really watched again
    EXPECT_EVENT(r, Action::Created, d / "share/live.txt");
    std::lock_guard lk(sm);
    CHECK((states == std::vector{WatchState::Lost, WatchState::Active}));
}

BACKEND_TEST("batch handlers get a whole delivery round at once") {
    TempDir d;
    Watcher w(options_for(kind));
    std::mutex m;
    std::vector<std::size_t> sizes;
    std::size_t total = 0;
    Filter f;
    f.include = {"*.txt"};
    w.on_batch(Action::Created, f, [&](std::span<const Event> batch) {
        std::lock_guard lk(m);
        sizes.push_back(batch.size());
        total += batch.size();
    });
    REQUIRE(w.watch(d.path));
    for (int i = 0; i < 5; ++i) write_file(d.path / ("f" + std::to_string(i) + ".txt"));
    write_file(d / "ignored.bin");
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    for (;;) {
        {
            std::lock_guard lk(m);
            if (total >= 5 || std::chrono::steady_clock::now() > deadline) break;
        }
        std::this_thread::sleep_for(20ms);
    }
    settle();
    std::lock_guard lk(m);
    CHECK(total == 5);
    CHECK(sizes.size() < 5);  // not one call per event
    for (auto n : sizes) CHECK(n > 0);
}

BACKEND_TEST("a file replaced by a directory is Deleted then Created") {
    TempDir d;
    write_file(d / "thing");
    // FSEvents can still deliver the write above if the stream starts right after it.
    std::this_thread::sleep_for(1s);
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    REQUIRE(w.watch(d.path));
    settle();
    fs::remove(d / "thing");
    fs::create_directories(d / "thing");
    EXPECT_EVENT(r, Action::Created, d / "thing");
    settle();
    const auto l = lines(r);
    CHECK(index_of(l, "modified thing") < 0);
    CHECK(index_of(l, "deleted thing") >= 0 && index_of(l, "deleted thing") < index_of(l, "created thing"));
}

BACKEND_TEST("same-size rewrite that keeps the modification time is still Modified") {
    // Simulates a coarse-timestamp filesystem: the poll backend relies on content hashes of
    // recently modified files. Native backends get the event from the kernel.
    TempDir d;
    write_file(d / "f.txt", "aaaa");
    const auto mtime = fs::last_write_time(d / "f.txt");
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    REQUIRE(w.watch(d.path));
    settle();
    { std::ofstream(d / "f.txt", std::ios::binary | std::ios::trunc) << "bbbb"; }
    fs::last_write_time(d / "f.txt", mtime);
    EXPECT_EVENT(r, Action::Modified, d / "f.txt");
}

BACKEND_TEST("directory-only exclude patterns leave same-named files alone") {
    TempDir d;
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    WatchOptions o;
    o.exclude = {"cache/"};
    REQUIRE(w.watch(d.path, o));
    fs::create_directories(d / "sub/cache");
    write_file(d / "sub/cache/x.tmp");
    write_file(d / "cache");  // a file, not a directory
    EXPECT_EVENT(r, Action::Created, d / "cache");
    settle();
    CHECK(!r.any_about(d / "sub/cache/x.tmp"));
    CHECK(!r.any_about(d / "sub/cache"));
}

BACKEND_TEST("deleting a file created shortly before the watch started is Deleted") {
    TempDir d;
    write_file(d / "recent.txt");
    std::this_thread::sleep_for(1s);
    Watcher w(options_for(kind));
    Recorder r;
    r.attach(w);
    REQUIRE(w.watch(d.path));
    settle();
    fs::remove(d / "recent.txt");
    EXPECT_EVENT(r, Action::Deleted, d / "recent.txt");
}

TEST("watch info, infos and stats describe the watcher") {
    TempDir d;
    fs::create_directories(d / "b");
    Watcher w(options_for(BackendKind::Poll));
    Recorder r;
    r.attach(w);
    WatchOptions o;
    o.exclude = {"*.tmp"};
    o.settle = 2s;
    auto a = w.watch(d.path, o);
    auto b = w.watch(d / "b", WatchOptions{.recursive = false});
    REQUIRE(a && b);
    auto ia = w.info(*a);
    REQUIRE(ia);
    CHECK(ia->root == d.path);
    CHECK(ia->backend == BackendKind::Poll);
    CHECK(ia->state == WatchState::Active);
    CHECK(ia->options.exclude == std::vector<std::string>{"*.tmp"});
    CHECK(ia->options.settle == 2s);
    const auto all = w.infos();
    REQUIRE(all.size() == 2);
    CHECK(all[0].id == *a);
    CHECK(!all[1].options.recursive);
    CHECK(!w.info(999));

    write_file(d / "x.txt");
    CHECK(r.wait(Action::Created, d / "x.txt"));
    const Stats s = w.stats();
    CHECK(s.watches == 2);
    CHECK(s.lost_watches == 0);
    CHECK(s.events_delivered >= 1);
    CHECK(s.settling_files == 1);  // x.txt: settle is 2 s
    CHECK(w.unwatch(*a));
    CHECK(w.stats().settling_files == 0);
    CHECK(w.stats().watches == 1);
}

#if !defined(_WIN32)
TEST("manual mode wait handle is readable exactly when dispatch() has work") {
    TempDir d;
    auto o = options_for(BackendKind::Native);
    o.dispatch = DispatchMode::Manual;
    Watcher w(o);
    std::size_t got = 0;
    w.on_any([&](const Event&) { ++got; });
    const int fd = w.wait_handle();
    REQUIRE(fd >= 0);
    auto readable = [&](int timeout_ms) {
        pollfd p{fd, POLLIN, 0};
        return ::poll(&p, 1, timeout_ms) == 1 && (p.revents & POLLIN);
    };
    REQUIRE(w.watch(d.path));
    CHECK(!readable(100));
    write_file(d / "a.txt");
    REQUIRE(readable(4000));
    // Readable means ready now, not "something happened": no waiting needed.
    CHECK(w.dispatch(0ms) >= 1);
    CHECK(got >= 1);
    std::this_thread::sleep_for(150ms);  // let any trailing events (e.g. Modified) through
    w.dispatch(0ms);
    CHECK(!readable(200));
    WatcherOptions thread_mode;
    Watcher t(thread_mode);
    CHECK(t.wait_handle() == kNoWaitHandle);
}
#endif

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

TEST("dispatch() called from inside a handler returns instead of deadlocking") {
    TempDir d;
    auto o = options_for(BackendKind::Native);
    o.dispatch = DispatchMode::Manual;
    Watcher w(o);
    std::atomic<int> nested{-1};
    w.on_any([&](const Event&) {
        if (nested < 0) nested = static_cast<int>(w.dispatch(std::chrono::milliseconds{0}));
    });
    REQUIRE(w.watch(d.path));
    write_file(d / "x");
    std::atomic<bool> finished{false};
    std::thread t([&] {
        const auto deadline = std::chrono::steady_clock::now() + 4s;
        while (nested < 0 && std::chrono::steady_clock::now() < deadline) w.dispatch(100ms);
        finished = true;
    });
    for (int i = 0; i < 300 && !finished; ++i) std::this_thread::sleep_for(20ms);
    if (!finished) {
        std::printf("  dispatch() deadlocked when re-entered from a handler\n");
        std::fflush(stdout);
        std::_Exit(1);  // the stuck thread cannot be joined
    }
    t.join();
    CHECK(nested == 0);
}

TEST("ScopedSubscription follows its Watcher across a move and outlives it safely") {
    Watcher a(options_for(BackendKind::Native));
    ScopedSubscription s(a, a.on_any([](const Event&) {}));
    Watcher b(std::move(a));
    s.reset();
    CHECK(!b.off(s.id()));  // already removed by the reset, from the Watcher it moved into

    ScopedSubscription outlives;
    {
        Watcher c(options_for(BackendKind::Native));
        outlives = ScopedSubscription(c, c.on_any([](const Event&) {}));
    }
    outlives.reset();  // the Watcher is gone: must be a harmless no-op
}

int main(int argc, char** argv) { return dwtest::run_all(argc, argv); }

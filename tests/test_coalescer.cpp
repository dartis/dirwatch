// SPDX-License-Identifier: MIT
// Deterministic tests of the debounce/coalescing rules (no filesystem, injected time).
#include "harness.hpp"

#include "../src/coalescer.hpp"

using namespace dirwatch;
using detail::Coalescer;
using namespace std::chrono_literals;

namespace {

const auto T0 = Coalescer::Clock::time_point{} + 1h;

Event E(Action a, const char* p, const char* old = "", EntryType type = EntryType::File) {
    Event e;
    e.action = a;
    e.type = type;
    e.path = p;
    e.old_path = old;
    e.watch = 1;
    return e;
}

std::string str(const std::vector<Event>& v) {
    std::string s;
    for (const auto& e : v) {
        if (!s.empty()) s += " | ";
        s += std::string(to_string(e.action)) + " " + e.path.generic_string();
        if (!e.old_path.empty()) s += " <- " + e.old_path.generic_string();
    }
    return s;
}

std::string run(std::initializer_list<Event> evs) {
    Coalescer c(50ms, 1000ms);
    auto t = T0;
    for (const auto& e : evs) {
        c.add(e, t);
        t += 1ms;
    }
    return str(c.take_ready(t + 50ms));
}

}  // namespace

TEST("coalescer: create+modify collapses to create") {
    CHECK(run({E(Action::Created, "/r/a"), E(Action::Modified, "/r/a"), E(Action::Modified, "/r/a")}) == "created /r/a");
}

TEST("coalescer: transient file disappears entirely") {
    CHECK(run({E(Action::Created, "/r/a"), E(Action::Modified, "/r/a"), E(Action::Deleted, "/r/a")}) == "");
}

TEST("coalescer: delete then create is a modification") {
    CHECK(run({E(Action::Deleted, "/r/a"), E(Action::Created, "/r/a")}) == "modified /r/a");
    CHECK(run({E(Action::Modified, "/r/a"), E(Action::Deleted, "/r/a")}) == "deleted /r/a");
}

TEST("coalescer: atomic save (temp + rename) becomes create of target") {
    CHECK(run({E(Action::Created, "/r/.a.tmp"), E(Action::Modified, "/r/.a.tmp"),
               E(Action::Renamed, "/r/a", "/r/.a.tmp")}) == "created /r/a");
    // ...and over a just-deleted target: modified.
    CHECK(run({E(Action::Deleted, "/r/a"), E(Action::Created, "/r/a.tmp"), E(Action::Renamed, "/r/a", "/r/a.tmp")}) ==
          "modified /r/a");
}

TEST("coalescer: rename chains collapse, round trips cancel") {
    CHECK(run({E(Action::Renamed, "/r/b", "/r/a"), E(Action::Renamed, "/r/c", "/r/b")}) == "renamed /r/c <- /r/a");
    CHECK(run({E(Action::Renamed, "/r/b", "/r/a"), E(Action::Moved, "/r/d/c", "/r/b")}) == "moved /r/d/c <- /r/a");
    CHECK(run({E(Action::Renamed, "/r/b", "/r/a"), E(Action::Renamed, "/r/a", "/r/b")}) == "");
}

TEST("coalescer: rename then delete reports delete of the original") {
    CHECK(run({E(Action::Renamed, "/r/b", "/r/a"), E(Action::Deleted, "/r/b")}) == "deleted /r/a");
}

TEST("coalescer: events after a rename stay separate and ordered") {
    CHECK(run({E(Action::Modified, "/r/a"), E(Action::Renamed, "/r/b", "/r/a"), E(Action::Modified, "/r/b"),
               E(Action::Created, "/r/a")}) == "modified /r/a | renamed /r/b <- /r/a | modified /r/b | created /r/a");
}

TEST("coalescer: order of first observation is preserved") {
    CHECK(run({E(Action::Created, "/r/d"), E(Action::Created, "/r/d/f"), E(Action::Modified, "/r/d")}) ==
          "created /r/d | created /r/d/f");
}

TEST("coalescer: debounce, max latency and head-of-line") {
    Coalescer c(50ms, 200ms);
    c.add(E(Action::Created, "/r/a"), T0);
    c.add(E(Action::Created, "/r/b"), T0 + 10ms);
    CHECK(c.take_ready(T0 + 49ms).empty());
    CHECK(*c.next_deadline() == T0 + 50ms);
    // Keep touching /r/a: it stays pending, and /r/b (ready) waits behind it.
    for (int i = 1; i <= 6; ++i) c.add(E(Action::Modified, "/r/a"), T0 + i * 30ms);
    CHECK(c.take_ready(T0 + 199ms).empty());
    CHECK(str(c.take_ready(T0 + 200ms)) == "created /r/a | created /r/b");  // max_latency forces it out
    CHECK(c.size() == 0);
}

TEST("coalescer: zero debounce passes everything through") {
    Coalescer c(0ms, 0ms);
    c.add(E(Action::Created, "/r/a"), T0);
    c.add(E(Action::Deleted, "/r/a"), T0);
    CHECK(str(c.take_ready(T0)) == "created /r/a | deleted /r/a");
}

TEST("coalescer: separate watches never merge") {
    Coalescer c(50ms, 1000ms);
    auto a = E(Action::Created, "/r/a");
    auto b = E(Action::Deleted, "/r/a");
    b.watch = 2;
    c.add(a, T0);
    c.add(b, T0);
    CHECK(c.take_ready(T0 + 1s).size() == 2);
}

TEST("coalescer: drop_watch removes pending events") {
    Coalescer c(50ms, 1000ms);
    c.add(E(Action::Created, "/r/a"), T0);
    c.drop_watch(1);
    CHECK(c.size() == 0);
    c.add(E(Action::Modified, "/r/a"), T0);  // map entries were cleaned up too
    CHECK(str(c.take_ready(T0 + 1s)) == "modified /r/a");
}

TEST("coalescer: renaming a just-created directory carries its pending children along") {
    // mkdir a; touch a/x; mv a b  -- all inside one window
    CHECK(run({E(Action::Created, "/r/a", "", EntryType::Directory), E(Action::Created, "/r/a/x"),
               E(Action::Renamed, "/r/b", "/r/a", EntryType::Directory)}) == "created /r/b | created /r/b/x");
    // later events on the child use the new path and still merge
    CHECK(run({E(Action::Created, "/r/a", "", EntryType::Directory), E(Action::Created, "/r/a/x"),
               E(Action::Renamed, "/r/b", "/r/a", EntryType::Directory), E(Action::Modified, "/r/b/x")}) ==
          "created /r/b | created /r/b/x");
    // a sibling that merely shares the prefix is untouched
    CHECK(run({E(Action::Created, "/r/a", "", EntryType::Directory), E(Action::Created, "/r/ab"),
               E(Action::Renamed, "/r/b", "/r/a", EntryType::Directory)}) == "created /r/b | created /r/ab");
}

TEST("coalescer: repeated atomic saves through the same temp name") {
    // Used to leave a dangling index entry for the temp path (use-after-free on the second save).
    CHECK(run({E(Action::Created, "/r/.f.tmp"), E(Action::Renamed, "/r/f", "/r/.f.tmp"),
               E(Action::Created, "/r/.f.tmp"), E(Action::Renamed, "/r/f", "/r/.f.tmp")}) == "created /r/f");
    CHECK(run({E(Action::Deleted, "/r/f"), E(Action::Created, "/r/.f.tmp"), E(Action::Renamed, "/r/f", "/r/.f.tmp"),
               E(Action::Created, "/r/.f.tmp"), E(Action::Renamed, "/r/f", "/r/.f.tmp")}) == "modified /r/f");
}

TEST("coalescer: a file replaced by a directory is Deleted then Created, not Modified") {
    CHECK(run({E(Action::Deleted, "/r/a"), E(Action::Created, "/r/a", "", EntryType::Directory)}) ==
          "deleted /r/a | created /r/a");
    // Unknown types (legacy Windows deletions) still merge.
    CHECK(run({E(Action::Deleted, "/r/a", "", EntryType::Unknown), E(Action::Created, "/r/a")}) == "modified /r/a");
}

TEST("coalescer: Settled is never merged and later changes stay after it") {
    CHECK(run({E(Action::Created, "/r/f"), E(Action::Settled, "/r/f"), E(Action::Modified, "/r/f")}) ==
          "created /r/f | settled /r/f | modified /r/f");
}

TEST("coalescer: per-watch debounce, and a slow watch does not hold back others") {
    Coalescer c(50ms, 1000ms);
    c.configure_watch(1, 0ms, false);      // raw
    c.configure_watch(2, 500ms, false);    // slow
    Event slow = E(Action::Created, "/s/a");
    slow.watch = 2;
    c.add(slow, T0);
    Event fast = E(Action::Created, "/r/b");
    c.add(fast, T0 + 1ms);
    c.add(E(Action::Modified, "/r/b"), T0 + 2ms);  // debounce 0: not merged
    CHECK(str(c.take_ready(T0 + 3ms)) == "created /r/b | modified /r/b");
    CHECK(c.next_deadline() == T0 + 500ms);
    CHECK(str(c.take_ready(T0 + 499ms)) == "");
    CHECK(str(c.take_ready(T0 + 500ms)) == "created /s/a");
    CHECK(c.size() == 0);
}

TEST("coalescer: events ready together come out in order of first observation across watches") {
    Coalescer c(50ms, 1000ms);
    Event a = E(Action::Created, "/r/a");
    Event b = E(Action::Created, "/s/b");
    b.watch = 2;
    Event a2 = E(Action::Created, "/r/c");
    c.add(a, T0);
    c.add(b, T0 + 1ms);
    c.add(a2, T0 + 2ms);
    CHECK(str(c.take_ready(T0 + 100ms)) == "created /r/a | created /s/b | created /r/c");
}

TEST("coalescer: case-insensitive watches merge paths that differ only in case") {
    Coalescer c(50ms, 1000ms);
    c.configure_watch(1, std::nullopt, true);
    c.add(E(Action::Created, "/r/Report.TXT"), T0);
    c.add(E(Action::Modified, "/r/report.txt"), T0 + 1ms);
    CHECK(str(c.take_ready(T0 + 100ms)) == "created /r/Report.TXT");
    // A case-only rename of a just-created file keeps one Created, at the new spelling.
    c.add(E(Action::Created, "/r/a.txt"), T0 + 200ms);
    c.add(E(Action::Renamed, "/r/A.txt", "/r/a.txt"), T0 + 201ms);
    CHECK(str(c.take_ready(T0 + 300ms)) == "created /r/A.txt");
    // Case-sensitive (default): distinct entries.
    Coalescer cs(50ms, 1000ms);
    cs.add(E(Action::Created, "/r/A"), T0);
    cs.add(E(Action::Created, "/r/a"), T0);
    CHECK(str(cs.take_ready(T0 + 100ms)) == "created /r/A | created /r/a");
}

// SPDX-License-Identifier: MIT
// Deterministic tests of the debounce/coalescing rules (no filesystem, injected time).
#include "harness.hpp"

#include "../src/coalescer.hpp"

using namespace dirwatch;
using detail::Coalescer;
using namespace std::chrono_literals;

namespace {

const auto T0 = Coalescer::Clock::time_point{} + 1h;

Event E(Action a, const char* p, const char* old = "") {
    Event e;
    e.action = a;
    e.type = EntryType::File;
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

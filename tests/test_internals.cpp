// SPDX-License-Identifier: MIT
// Tests of internal helpers shared by the backends.
#include "harness.hpp"

#include "../src/backend.hpp"

#include <fstream>
#include <future>
#include <random>
#include <set>
#include <thread>

using namespace dirwatch;
namespace fs = std::filesystem;

namespace {

struct Scratch {
    fs::path path;
    Scratch() {
        std::random_device rd;
        path = fs::temp_directory_path() / ("dirwatch-unit-" + std::to_string(rd()) + std::to_string(rd()));
        fs::create_directories(path);
    }
    ~Scratch() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

}  // namespace

TEST("walk_tree: a directory vanishing mid-walk skips only that directory") {
    Scratch s;
    const std::vector<std::string> dirs{"a", "b", "c", "d"};
    for (const auto& d : dirs) {
        fs::create_directories(s.path / d / "inner");
        std::ofstream(s.path / d / "inner" / "f.txt") << "x";
    }
    std::set<std::string> seen;
    std::string victim;
    const bool ok = detail::walk_tree(s.path, [&](const fs::directory_entry& de) {
        const std::string rel = de.path().lexically_relative(s.path).generic_string();
        if (victim.empty() && rel.find('/') == std::string::npos) {
            // The first top-level directory disappears after being listed, before it is opened.
            victim = rel;
            fs::remove_all(de.path());
            return true;
        }
        seen.insert(rel);
        return true;
    });
    CHECK(ok);
    REQUIRE(!victim.empty());
    for (const auto& d : dirs)
        if (d != victim) CHECK(seen.contains(d + "/inner/f.txt"));
}

TEST("walk_tree: visitor controls descent; a missing root is reported") {
    Scratch s;
    fs::create_directories(s.path / "keep/deep");
    fs::create_directories(s.path / "skip/deep");
    std::set<std::string> seen;
    CHECK(detail::walk_tree(s.path, [&](const fs::directory_entry& de) {
        const std::string rel = de.path().lexically_relative(s.path).generic_string();
        seen.insert(rel);
        return rel != "skip";
    }));
    CHECK(seen.contains("keep/deep"));
    CHECK(seen.contains("skip"));
    CHECK(!seen.contains("skip/deep"));
    CHECK(!detail::walk_tree(s.path / "missing", [](const fs::directory_entry&) { return true; }));
}

TEST("command queue: runs on the owner's thread while it is alive") {
    detail::CommandQueue q;
    auto wake = [&] { q.drain(); };  // the "owner loop" here is the wake call itself
    CHECK(q.run([] { return 7; }, [] { return -1; }, wake) == 7);
    int side = 0;
    q.run([&] { side = 1; }, [] {}, wake);
    CHECK(side == 1);
}

TEST("command queue: never hangs once the owner's thread has gone") {
    detail::CommandQueue q;
    // Queued while the owner is alive, but the owner exits (close) without draining it.
    std::promise<void> queued;
    int result = 0;
    std::thread caller([&] { result = q.run([] { return 1; }, [] { return -1; }, [&] { queued.set_value(); }); });
    queued.get_future().wait();
    q.close();
    caller.join();
    CHECK(result == -1);
    // After close(): answered immediately, without calling wake.
    bool woke = false;
    CHECK(q.run([] { return 1; }, [] { return -2; }, [&] { woke = true; }) == -2);
    CHECK(!woke);
}

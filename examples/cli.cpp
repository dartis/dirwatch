// SPDX-License-Identifier: MIT
// dirwatch-cli: print filesystem events for one or more directories until Ctrl-C.
//
//   dirwatch-cli [--poll] [--flat] [--debounce MS] [--exclude GLOB]... [--include GLOB]... DIR...
#include <dirwatch/dirwatch.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <iostream>
#include <string>
#include <thread>

namespace {
std::atomic<bool> g_quit{false};
extern "C" void on_signal(int) { g_quit = true; }

int usage() {
    std::cerr << "usage: dirwatch-cli [--poll] [--flat] [--debounce MS] [--exclude GLOB]... "
                 "[--include GLOB]... DIR...\n";
    return 2;
}
}  // namespace

int main(int argc, char** argv) {
    dirwatch::WatcherOptions wopts;
    dirwatch::WatchOptions opts;
    dirwatch::Filter filter;
    std::vector<std::string> dirs;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        if (a == "--poll") wopts.backend = dirwatch::BackendKind::Poll;
        else if (a == "--flat") opts.recursive = false;
        else if (a == "--debounce") { auto v = next(); if (!v) return usage(); wopts.debounce = std::chrono::milliseconds(std::stoi(v)); }
        else if (a == "--exclude") { auto v = next(); if (!v) return usage(); opts.exclude.emplace_back(v); }
        else if (a == "--include") { auto v = next(); if (!v) return usage(); filter.include.emplace_back(v); }
        else if (a.starts_with("-")) return usage();
        else dirs.push_back(a);
    }
    if (dirs.empty()) return usage();

    dirwatch::Watcher watcher(wopts);
    const auto start = std::chrono::system_clock::now();
    watcher.on(dirwatch::ActionMask::all(), filter, [start](const dirwatch::Event& e) {
        const std::chrono::duration<double> t = e.time - start;
        std::cout << std::format("{:9.3f}s [{}] {}\n", t.count(), e.watch, e) << std::flush;
    });
    watcher.on_error([](const dirwatch::Error& e) { std::cerr << "error: " << e.message() << '\n'; });

    for (const auto& d : dirs) {
        auto id = watcher.watch(d, opts);
        if (!id) {
            std::cerr << "cannot watch " << d << ": " << id.error().message() << '\n';
            return 1;
        }
        const bool polled = watcher.backend(*id) == dirwatch::BackendKind::Poll;
        std::cerr << std::format("watching [{}] {}{}\n", *id, dirwatch::to_utf8(*watcher.root(*id)), polled ? " (polling)" : "");
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    while (!g_quit) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    return 0;
}

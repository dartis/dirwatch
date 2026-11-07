// SPDX-License-Identifier: MIT
// inbox_processor: a small "drop folder" service.
//
//   * Any *.csv that appears in INBOX (created, or moved/renamed in) is queued.
//   * A worker waits until the file stops growing, counts its rows, and moves it to INBOX/processed/.
//   * Deletions and renames are logged.
//
// Handlers only enqueue work: they run on the watcher's dispatcher thread and should stay fast.
#include <dirwatch/dirwatch.hpp>

#include <atomic>
#include <condition_variable>
#include <csignal>
#include <deque>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

std::atomic<bool> g_quit{false};
extern "C" void on_signal(int) { g_quit = true; }

class JobQueue {
public:
    void push(fs::path p) {
        { std::lock_guard lk(m_); q_.push_back(std::move(p)); }
        cv_.notify_one();
    }
    std::optional<fs::path> pop(std::chrono::milliseconds wait) {
        std::unique_lock lk(m_);
        if (!cv_.wait_for(lk, wait, [&] { return !q_.empty(); })) return std::nullopt;
        auto p = std::move(q_.front());
        q_.pop_front();
        return p;
    }

private:
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<fs::path> q_;
};

/// Writers may still be appending when Created fires: wait until the size is stable.
bool wait_until_stable(const fs::path& p) {
    std::error_code ec;
    auto last = fs::file_size(p, ec);
    for (int i = 0; i < 50 && !ec; ++i) {
        std::this_thread::sleep_for(200ms);
        const auto now = fs::file_size(p, ec);
        if (!ec && now == last) return true;
        last = now;
    }
    return false;
}

void process(const fs::path& file, const fs::path& done_dir) {
    if (!wait_until_stable(file)) {
        std::cerr << "skip (vanished or never settled): " << dirwatch::to_utf8(file) << '\n';
        return;
    }
    std::ifstream in(file);
    std::size_t rows = 0;
    for (std::string line; std::getline(in, line);) ++rows;
    in.close();

    std::error_code ec;
    fs::rename(file, done_dir / file.filename(), ec);
    std::cout << std::format("processed {} ({} rows){}\n", dirwatch::to_utf8(file.filename()), rows,
                             ec ? " [move failed: " + ec.message() + "]" : "");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: inbox_processor INBOX_DIR\n";
        return 2;
    }
    const fs::path inbox = argv[1];
    fs::create_directories(inbox / "processed");

    JobQueue jobs;
    std::atomic<bool> worker_quit{false};
    std::thread worker([&] {
        const fs::path done = fs::canonical(inbox / "processed");
        while (!worker_quit)
            if (auto f = jobs.pop(200ms)) process(*f, done);
    });

    dirwatch::Watcher watcher;  // native backend, 50 ms debounce
    const dirwatch::Filter csv_files{.include = {"*.csv"}, .types = dirwatch::EntryType::File};

    // New data: created in place, or moved/renamed into a *.csv name (e.g. "upload.tmp" -> "data.csv").
    watcher.on(dirwatch::Action::Created | dirwatch::Action::Renamed | dirwatch::Action::Moved, csv_files,
               [&](const dirwatch::Event& e) {
                   if (e.path.extension() == ".csv") jobs.push(e.path);
               });
    watcher.on(dirwatch::Action::Deleted, [](const dirwatch::Event& e) {
        std::cout << "left inbox: " << dirwatch::to_utf8(e.relative_path()) << '\n';  // deleted, or moved to processed/
    });
    watcher.on_renamed([](const dirwatch::Event& e) {
        std::cout << std::format("renamed: {} -> {}\n", dirwatch::to_utf8(e.relative_old_path()),
                                 dirwatch::to_utf8(e.relative_path()));
    });
    watcher.on_error([](const dirwatch::Error& e) { std::cerr << "watch error: " << e.message() << '\n'; });

    // Don't react to our own moves into processed/.
    if (auto id = watcher.watch(inbox, {.exclude = {"processed"}}); !id) {
        std::cerr << "cannot watch inbox: " << id.error().message() << '\n';
        return 1;
    }
    std::cout << "watching " << dirwatch::to_utf8(fs::canonical(inbox)) << " for *.csv (Ctrl-C to quit)\n";

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    while (!g_quit) std::this_thread::sleep_for(100ms);

    watcher.stop();
    worker_quit = true;
    worker.join();
}

// SPDX-License-Identifier: MIT
//
// inbox_service: a drop-folder service meant to run unattended (systemd, launchd, Windows service).
//
//   * On start-up, processes every matching file already in the inbox (oldest first), so files that
//     arrived while the service was down are not lost.
//   * Then reacts to files created in, or renamed/moved into, the inbox.
//   * Waits until a file has stopped changing, runs the action, and moves the file to processed/
//     (or failed/ if the action throws).
//   * Survives the inbox being deleted (recreates and re-watches it) and kernel event overflow
//     (rescans).
//   * Stops cleanly on SIGINT/SIGTERM (POSIX), Ctrl-C (Windows console) or a service stop request.
//     A file being processed is finished; queued files stay in the inbox for the next start.
//   * SIGHUP (`systemctl reload`) or the Windows "paramchange" control triggers a rescan.
//
// Usage:
//   inbox_service --inbox DIR [--processed DIR] [--failed DIR] [--include GLOB]...
//                 [--settle MS] [--log FILE] [--poll] [--service]
//
// Replace `process_file()` with your own action.
#include <dirwatch/dirwatch.hpp>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <csignal>
#include <ctime>
#include <deque>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

#if !defined(_WIN32)
#include <signal.h>
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using dirwatch::to_utf8;

namespace {

// ---- configuration --------------------------------------------------------------------------

struct Config {
    fs::path inbox;
    fs::path processed;  // default: <inbox>/processed
    fs::path failed;     // default: <inbox>/failed
    std::vector<std::string> include{"*.csv"};
    std::chrono::milliseconds settle = 1000ms;  // file must be unchanged this long before processing
    std::optional<fs::path> log_file;
    bool poll = false;     // use polling (network shares)
    bool service = false;  // Windows: run under the Service Control Manager
};

void usage() {
    std::cerr << "usage: inbox_service --inbox DIR [--processed DIR] [--failed DIR] [--include GLOB]...\n"
                 "                     [--settle MS] [--log FILE] [--poll] [--service]\n";
}

std::optional<Config> parse_args(int argc, char** argv) {
    Config c;
    bool custom_include = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&]() -> std::optional<std::string> {
            if (i + 1 >= argc) return std::nullopt;
            return std::string(argv[++i]);
        };
        std::optional<std::string> v;
        if (a == "--inbox" && (v = value())) c.inbox = fs::path(*v);
        else if (a == "--processed" && (v = value())) c.processed = fs::path(*v);
        else if (a == "--failed" && (v = value())) c.failed = fs::path(*v);
        else if (a == "--include" && (v = value())) {
            if (!custom_include) c.include.clear();
            custom_include = true;
            c.include.push_back(*v);
        } else if (a == "--settle" && (v = value())) c.settle = std::chrono::milliseconds(std::stoll(*v));
        else if (a == "--log" && (v = value())) c.log_file = fs::path(*v);
        else if (a == "--poll") c.poll = true;
        else if (a == "--service") c.service = true;
        else return std::nullopt;
    }
    if (c.inbox.empty()) return std::nullopt;
    // Services start in an arbitrary working directory (System32 on Windows, / under systemd):
    // resolve everything to absolute paths up front.
    c.inbox = fs::absolute(c.inbox);
    if (c.processed.empty()) c.processed = c.inbox / "processed";
    if (c.failed.empty()) c.failed = c.inbox / "failed";
    c.processed = fs::absolute(c.processed);
    c.failed = fs::absolute(c.failed);
    if (c.log_file) c.log_file = fs::absolute(*c.log_file);
    return c;
}

// ---- stop / rescan requests (set from signal handlers, console handlers or the SCM) ----------

std::atomic<bool> g_stop{false};
std::atomic<bool> g_rescan{false};

#if !defined(_WIN32)
extern "C" void on_stop_signal(int) { g_stop = true; }
extern "C" void on_hup_signal(int) { g_rescan = true; }
#endif

// ---- logging ----------------------------------------------------------------------------------

class Logger {
public:
    explicit Logger(const std::optional<fs::path>& file) {
        if (file) {
            fs::create_directories(file->parent_path());
            out_.open(*file, std::ios::app);
        }
    }

    template <class... Args>
    void info(std::format_string<Args...> fmt, Args&&... args) { write("INFO ", std::format(fmt, std::forward<Args>(args)...)); }
    template <class... Args>
    void warn(std::format_string<Args...> fmt, Args&&... args) { write("WARN ", std::format(fmt, std::forward<Args>(args)...)); }
    template <class... Args>
    void error(std::format_string<Args...> fmt, Args&&... args) { write("ERROR", std::format(fmt, std::forward<Args>(args)...)); }

private:
    static std::string timestamp() {
        const auto now = std::chrono::system_clock::now();
        const std::time_t t = std::chrono::system_clock::to_time_t(now);
        std::tm tm{};
#if defined(_WIN32)
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        char buf[32];
        std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tm);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
        return std::format("{}.{:03}", buf, ms);
    }

    void write(std::string_view level, const std::string& msg) {
        const std::string line = std::format("{} {} {}\n", timestamp(), level, msg);
        std::lock_guard lk(mu_);
        if (out_.is_open()) out_ << line << std::flush;
        else std::cerr << line << std::flush;  // systemd/launchd capture stderr
    }

    std::mutex mu_;
    std::ofstream out_;
};

// ---- the action ----------------------------------------------------------------------------

/// Your business logic goes here. Throw to send the file to failed/.
void process_file(const fs::path& file, Logger& log) {
    std::ifstream in(file, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open for reading");
    std::size_t rows = 0;
    for (std::string line; std::getline(in, line);) ++rows;
    if (rows == 0) throw std::runtime_error("file is empty");
    log.info("processed {} ({} rows)", to_utf8(file.filename()), rows);
}

// ---- work queue (deduplicating) ----------------------------------------------------------------

/// A path is queued at most once until the worker is done with it, so the startup scan, the
/// Created event and later Modified events for the same file collapse into one job.
class WorkQueue {
public:
    bool push(const fs::path& p) {
        {
            std::lock_guard lk(mu_);
            if (closed_ || !pending_.insert(p.native()).second) return false;
            q_.push_back(p);
        }
        cv_.notify_one();
        return true;
    }

    std::optional<fs::path> pop() {
        std::unique_lock lk(mu_);
        cv_.wait(lk, [&] { return closed_ || !q_.empty(); });
        if (closed_ || q_.empty()) return std::nullopt;
        fs::path p = std::move(q_.front());
        q_.pop_front();
        return p;
    }

    void done(const fs::path& p) {
        std::lock_guard lk(mu_);
        pending_.erase(p.native());
    }

    void close() {
        {
            std::lock_guard lk(mu_);
            closed_ = true;
        }
        cv_.notify_all();
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<fs::path> q_;
    std::set<fs::path::string_type> pending_;
    bool closed_ = false;
};

// ---- helpers ---------------------------------------------------------------------------------

/// Wait until size and mtime have been unchanged for `settle`. Returns false if the file vanished
/// or the service is stopping (the file is then left for the next run).
bool wait_until_stable(const fs::path& p, std::chrono::milliseconds settle) {
    std::error_code ec;
    auto size = fs::file_size(p, ec);
    auto mtime = fs::last_write_time(p, ec);
    if (ec) return false;
    auto stable_since = std::chrono::steady_clock::now();
    while (!g_stop) {
        if (std::chrono::steady_clock::now() - stable_since >= settle) return true;
        std::this_thread::sleep_for(std::min<std::chrono::milliseconds>(settle / 4 + 1ms, 250ms));
        const auto s = fs::file_size(p, ec);
        const auto m = fs::last_write_time(p, ec);
        if (ec) return false;
        if (s != size || m != mtime) {
            size = s;
            mtime = m;
            stable_since = std::chrono::steady_clock::now();
        }
    }
    return false;
}

/// Move `file` into `dir`, never overwriting: "name.csv" -> "name.1.csv" ... Falls back to
/// copy+delete across filesystems, and retries briefly while another process still holds the file
/// open (sharing violations on Windows).
fs::path move_into(const fs::path& file, const fs::path& dir) {
    fs::create_directories(dir);
    fs::path target = dir / file.filename();
    for (int n = 1; fs::exists(target); ++n)
        target = dir / (file.stem().native() + fs::path(std::format(".{}", n)).native() + file.extension().native());

    std::error_code ec;
    for (int attempt = 0; attempt < 10; ++attempt) {
        fs::rename(file, target, ec);
        if (!ec) return target;
        if (ec == std::errc::cross_device_link) {
            fs::copy_file(file, target, fs::copy_options::none, ec);
            if (!ec) fs::remove(file, ec);
            if (!ec) return target;
        }
        std::this_thread::sleep_for(500ms);
    }
    throw fs::filesystem_error("cannot move file", file, target, ec);
}

// ---- the service ---------------------------------------------------------------------------

class InboxService {
public:
    InboxService(Config cfg, Logger& log)
        : cfg_(std::move(cfg)),
          log_(log),
#if defined(_WIN32) || defined(__APPLE__)
          include_(cfg_.include, /*case_insensitive=*/true),
#else
          include_(cfg_.include, /*case_insensitive=*/false),
#endif
          watcher_(dirwatch::WatcherOptions{.backend = cfg_.poll ? dirwatch::BackendKind::Poll : dirwatch::BackendKind::Auto}) {
    }

    /// Blocks until g_stop. `on_ready` is called once the watch is up and the backlog is queued.
    int run(const std::function<void()>& on_ready) {
        std::error_code ec;
        for (const auto* d : {&cfg_.inbox, &cfg_.processed, &cfg_.failed}) {
            fs::create_directories(*d, ec);
            if (ec) {
                log_.error("cannot create {}: {}", to_utf8(*d), ec.message());
                return 1;
            }
        }
        // Event paths are canonical (symlinks resolved); compare against the same form. Fixed from
        // here on: the dispatcher and worker threads read it without locking.
        cfg_.inbox = fs::canonical(cfg_.inbox);

        // Flat watch: processed/ and failed/ may live inside the inbox without being re-processed.
        watcher_.on(dirwatch::Action::Created | dirwatch::Action::Modified | dirwatch::Action::Renamed |
                        dirwatch::Action::Moved,
                    {.types = dirwatch::EntryType::File}, [this](const dirwatch::Event& e) { offer(e.path); });
        watcher_.on_error([this](const dirwatch::Error& e) {
            switch (e.code) {
                case dirwatch::ErrorCode::Overflow:
                    log_.warn("event overflow, rescanning inbox");
                    g_rescan = true;
                    break;
                case dirwatch::ErrorCode::RootRemoved:
                    log_.warn("inbox was removed; will recreate and re-watch it");
                    rewatch_ = true;
                    break;
                default:
                    log_.error("watcher: {}", e.message());
            }
        });

        if (!start_watch()) return 1;
        std::thread worker([this] { worker_loop(); });
        scan_backlog();  // after the watch is up, so nothing slips through between the two
        log_.info("service running");
        if (on_ready) on_ready();

        while (!g_stop) {
            std::this_thread::sleep_for(200ms);
            if (rewatch_.exchange(false) && !start_watch()) {
                rewatch_ = true;  // try again shortly
                std::this_thread::sleep_for(2s);
                continue;
            }
            if (g_rescan.exchange(false)) scan_backlog();
        }

        log_.info("stopping: finishing the current file");
        watcher_.stop();
        queue_.close();
        worker.join();
        log_.info("stopped");
        return 0;
    }

private:
    bool start_watch() {
        if (watch_id_) watcher_.unwatch(*watch_id_);
        watch_id_.reset();
        std::error_code ec;
        fs::create_directories(cfg_.inbox, ec);
        auto id = watcher_.watch(cfg_.inbox, {.recursive = false});
        if (!id) {
            log_.error("cannot watch {}: {}", to_utf8(cfg_.inbox), id.error().message());
            return false;
        }
        watch_id_ = *id;
        const bool polled = watcher_.backend(*id) == dirwatch::BackendKind::Poll;
        log_.info("watching {} for {} ({})", to_utf8(cfg_.inbox), join(cfg_.include), polled ? "polling" : "native");
        return true;
    }

    void offer(const fs::path& p) {
        if (p.parent_path() != cfg_.inbox) return;
        if (!include_.matches(to_utf8(p.filename()))) return;
        if (queue_.push(p)) log_.info("queued {}", to_utf8(p.filename()));
    }

    void scan_backlog() {
        std::vector<std::pair<fs::file_time_type, fs::path>> files;
        std::error_code ec;
        for (const auto& de : fs::directory_iterator(cfg_.inbox, ec)) {
            std::error_code fe;
            if (de.is_regular_file(fe) && include_.matches(to_utf8(de.path().filename())))
                files.emplace_back(de.last_write_time(fe), de.path());
        }
        if (ec) {
            log_.error("cannot scan {}: {}", to_utf8(cfg_.inbox), ec.message());
            return;
        }
        std::ranges::sort(files);  // oldest first
        if (!files.empty()) log_.info("backlog: {} file(s)", files.size());
        for (auto& [_, p] : files) offer(cfg_.inbox / p.filename());
    }

    void worker_loop() {
        while (auto file = queue_.pop()) {
            handle(*file);
            queue_.done(*file);
        }
    }

    void handle(const fs::path& file) {
        if (!fs::exists(file)) return;  // already moved or deleted
        if (!wait_until_stable(file, cfg_.settle)) return;
        try {
            process_file(file, log_);
            move_into(file, cfg_.processed);
        } catch (const std::exception& ex) {
            log_.error("failed {}: {}", to_utf8(file.filename()), ex.what());
            try {
                const auto dest = move_into(file, cfg_.failed);
                log_.info("moved to {}", to_utf8(dest));
            } catch (const std::exception& mex) {
                log_.error("cannot move {} to failed/: {}", to_utf8(file.filename()), mex.what());
            }
        }
    }

    static std::string join(const std::vector<std::string>& v) {
        std::string s;
        for (const auto& x : v) s += (s.empty() ? "" : " ") + x;
        return s;
    }

    Config cfg_;
    Logger& log_;
    dirwatch::GlobSet include_;
    WorkQueue queue_;
    dirwatch::Watcher watcher_;
    std::optional<dirwatch::WatchId> watch_id_;
    std::atomic<bool> rewatch_{false};
};

int run(const Config& cfg, const std::function<void()>& on_ready = {}) {
    Logger log(cfg.log_file);
    try {
        InboxService svc(cfg, log);
        return svc.run(on_ready);
    } catch (const std::exception& e) {
        log.error("fatal: {}", e.what());
        return 1;
    }
}

// ---- Windows service plumbing --------------------------------------------------------------

#if defined(_WIN32)
Config g_service_config;
SERVICE_STATUS_HANDLE g_status_handle = nullptr;
SERVICE_STATUS g_status{};

void report(DWORD state, DWORD exit_code = NO_ERROR, DWORD wait_hint_ms = 0) {
    static DWORD checkpoint = 1;
    g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_status.dwCurrentState = state;
    g_status.dwControlsAccepted = state == SERVICE_RUNNING ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_PARAMCHANGE) : 0;
    if (exit_code != NO_ERROR) {
        g_status.dwWin32ExitCode = ERROR_SERVICE_SPECIFIC_ERROR;
        g_status.dwServiceSpecificExitCode = exit_code;
    } else {
        g_status.dwWin32ExitCode = NO_ERROR;
    }
    g_status.dwWaitHint = wait_hint_ms;
    g_status.dwCheckPoint = (state == SERVICE_RUNNING || state == SERVICE_STOPPED) ? 0 : checkpoint++;
    ::SetServiceStatus(g_status_handle, &g_status);
}

DWORD WINAPI service_control(DWORD control, DWORD, LPVOID, LPVOID) {
    switch (control) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            report(SERVICE_STOP_PENDING, NO_ERROR, 30'000);
            g_stop = true;
            return NO_ERROR;
        case SERVICE_CONTROL_PARAMCHANGE:  // `sc.exe control <name> paramchange` -> rescan
            g_rescan = true;
            return NO_ERROR;
        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;
        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

void WINAPI service_main(DWORD, LPWSTR*) {
    // The name is ignored for SERVICE_WIN32_OWN_PROCESS services.
    g_status_handle = ::RegisterServiceCtrlHandlerExW(L"", service_control, nullptr);
    if (!g_status_handle) return;
    report(SERVICE_START_PENDING, NO_ERROR, 10'000);
    const int rc = run(g_service_config, [] { report(SERVICE_RUNNING); });
    report(SERVICE_STOPPED, static_cast<DWORD>(rc));
}

BOOL WINAPI console_control(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT || type == CTRL_SHUTDOWN_EVENT) {
        g_stop = true;
        return TRUE;
    }
    return FALSE;
}
#endif

}  // namespace

int main(int argc, char** argv) {
    const auto cfg = parse_args(argc, argv);
    if (!cfg) {
        usage();
        return 2;
    }

#if defined(_WIN32)
    if (cfg->service) {
        g_service_config = *cfg;
        SERVICE_TABLE_ENTRYW table[] = {{const_cast<LPWSTR>(L""), service_main}, {nullptr, nullptr}};
        if (!::StartServiceCtrlDispatcherW(table)) {
            std::cerr << "--service: not started by the Service Control Manager (error " << ::GetLastError() << ")\n";
            return 1;
        }
        return 0;
    }
    ::SetConsoleCtrlHandler(console_control, TRUE);
#else
    if (cfg->service) std::cerr << "note: --service only has an effect on Windows\n";
    struct sigaction sa {};
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);
    sa.sa_handler = on_hup_signal;
    ::sigaction(SIGHUP, &sa, nullptr);
#endif
    return run(*cfg);
}

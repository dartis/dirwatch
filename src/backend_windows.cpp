// SPDX-License-Identifier: MIT
// Windows backend: ReadDirectoryChangesExW (extended info: file ids + attributes) on an I/O
// completion port, one thread for all roots. Falls back to ReadDirectoryChangesW per root when
// the extended call is unavailable (pre-1709 Windows, some network redirectors).
#include "backend.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <map>
#include <thread>
#include <unordered_map>
#include <utility>

namespace dirwatch::detail {
namespace {

using Clock = std::chrono::steady_clock;

// Our own copy of FILE_NOTIFY_EXTENDED_INFORMATION so we neither depend on SDK version macros nor
// import ReadDirectoryChangesExW statically (which would stop the DLL loading on old Windows).
struct NotifyExtended {
    DWORD NextEntryOffset;
    DWORD Action;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastModificationTime;
    LARGE_INTEGER LastChangeTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER AllocatedLength;
    LARGE_INTEGER FileSize;
    DWORD FileAttributes;
    DWORD ReparsePointTagOrEaSize;
    LARGE_INTEGER FileId;
    LARGE_INTEGER ParentFileId;
    DWORD FileNameLength;
    WCHAR FileName[1];
};
static_assert(offsetof(NotifyExtended, FileId) == 64 && offsetof(NotifyExtended, FileNameLength) == 80,
              "layout must match FILE_NOTIFY_EXTENDED_INFORMATION");

constexpr int kReadDirectoryNotifyExtendedInformation = 2;
using ReadDirectoryChangesExW_t = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, BOOL, DWORD, LPDWORD, LPOVERLAPPED,
                                                LPOVERLAPPED_COMPLETION_ROUTINE, int);

constexpr DWORD kBufferBytes = 64 * 1024;  // network shares reject larger buffers
constexpr ULONG_PTR kWakeKey = ~ULONG_PTR{0};
constexpr auto kMovePairWindow = std::chrono::milliseconds{30};
constexpr auto kRootCheckInterval = std::chrono::milliseconds{1000};

std::error_code win_error(DWORD e) { return {static_cast<int>(e), std::system_category()}; }

/// The API sometimes reports 8.3 short names; expand them when the entry still exists.
fs::path expand_short_name(fs::path p) {
    if (p.native().find(L'~') == std::wstring::npos) return p;
    const std::wstring lp = win_long_path(p);
    const DWORD n = ::GetLongPathNameW(lp.c_str(), nullptr, 0);
    if (n == 0) return p;
    std::wstring out(n, L'\0');
    const DWORD m = ::GetLongPathNameW(lp.c_str(), out.data(), n);
    if (m == 0 || m >= n) return p;
    out.resize(m);
    if (out.starts_with(LR"(\\?\UNC\)")) out = LR"(\\)" + out.substr(8);
    else if (out.starts_with(LR"(\\?\)")) out.erase(0, 4);
    return fs::path(std::move(out));
}

EntryType type_from_attributes(DWORD attrs) {
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) return EntryType::Symlink;
    if (attrs & FILE_ATTRIBUTE_DIRECTORY) return EntryType::Directory;
    return EntryType::File;
}

class WindowsBackend final : public Backend {
public:
    WindowsBackend(Sink& sink, HANDLE iocp, ReadDirectoryChangesExW_t ex) : sink_(sink), iocp_(iocp), rdc_ex_(ex) {
        thread_ = std::thread([this] { loop(); });
    }

    ~WindowsBackend() override {
        stop_.store(true);
        wake();
        thread_.join();
        ::CloseHandle(iocp_);
    }

    std::expected<void, Error> add(const RootSpec& spec) override {
        return cmds_.run([&]() -> std::expected<void, Error> { return do_add(spec); },
                         [&]() -> std::expected<void, Error> {
                             return std::unexpected(Error{.code = ErrorCode::BackendFailure, .path = spec.root, .watch = spec.id,
                                                          .detail = "Windows backend thread has stopped"});
                         },
                         [this] { wake(); });
    }

    void remove(WatchId id) override {
        cmds_.run([&] {
            if (auto it = watches_.find(id); it != watches_.end()) close(it);
        }, [] {}, [this] { wake(); });
    }

private:
    struct Removed {
        fs::path path;
        EntryType type;
        Clock::time_point when;
    };

    struct Watch {
        RootSpec spec;
        HANDLE dir = INVALID_HANDLE_VALUE;
        OVERLAPPED ov{};
        std::unique_ptr<DWORD[]> buf = std::make_unique<DWORD[]>(kBufferBytes / sizeof(DWORD));  // DWORD-aligned
        DWORD filter = 0;
        bool extended = true;
        bool io_pending = false;
        bool closing = false;
        fs::path rename_old;  // RENAMED_OLD_NAME awaiting its RENAMED_NEW_NAME
        EntryType rename_old_type = EntryType::Unknown;
        Clock::time_point rename_old_when{};
        std::unordered_map<LONGLONG, Removed> removed;  // by file id, awaiting a matching ADDED
    };
    using WatchMap = std::map<WatchId, std::unique_ptr<Watch>>;

    void wake() const { ::PostQueuedCompletionStatus(iocp_, 0, kWakeKey, nullptr); }

    DWORD issue(Watch& w) {
        DWORD unused = 0;
        const BOOL subtree = w.spec.options.recursive ? TRUE : FALSE;
        if (w.extended && rdc_ex_) {
            if (rdc_ex_(w.dir, w.buf.get(), kBufferBytes, subtree, w.filter, &unused, &w.ov, nullptr,
                        kReadDirectoryNotifyExtendedInformation)) {
                w.io_pending = true;
                return ERROR_SUCCESS;
            }
            const DWORD e = ::GetLastError();
            if (e != ERROR_INVALID_FUNCTION && e != ERROR_NOT_SUPPORTED && e != ERROR_INVALID_PARAMETER) return e;
            w.extended = false;  // filesystem doesn't support it: use the classic call from now on
        }
        w.extended = false;
        if (::ReadDirectoryChangesW(w.dir, w.buf.get(), kBufferBytes, subtree, w.filter, &unused, &w.ov, nullptr)) {
            w.io_pending = true;
            return ERROR_SUCCESS;
        }
        return ::GetLastError();
    }

    std::expected<void, Error> do_add(const RootSpec& spec) {
        // A removed watch stays in the map until its cancelled read completes; its completion key
        // is the WatchId, so the id cannot be reused before then. (Only the core's rewatch reuses
        // ids, and it simply tries again later.)
        if (watches_.contains(spec.id))
            return std::unexpected(Error{.code = ErrorCode::BackendFailure, .path = spec.root, .watch = spec.id,
                                         .detail = "previous watch of this id is still closing"});
        auto w = std::make_unique<Watch>();
        w->spec = spec;
        w->filter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE |
                    FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_CREATION;
        if (spec.options.report_metadata_changes) w->filter |= FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SECURITY;
        if (!rdc_ex_) w->extended = false;

        w->dir = ::CreateFileW(win_long_path(spec.root).c_str(), FILE_LIST_DIRECTORY,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        if (w->dir == INVALID_HANDLE_VALUE) {
            const auto ec = win_error(::GetLastError());
            return std::unexpected(Error{.code = classify(ec), .system = ec, .path = spec.root, .watch = spec.id});
        }
        if (!::CreateIoCompletionPort(w->dir, iocp_, static_cast<ULONG_PTR>(spec.id), 0)) {
            const auto ec = win_error(::GetLastError());
            ::CloseHandle(w->dir);
            return std::unexpected(Error{.code = ErrorCode::BackendFailure, .system = ec, .path = spec.root, .watch = spec.id});
        }
        if (const DWORD e = issue(*w); e != ERROR_SUCCESS) {
            ::CloseHandle(w->dir);
            const auto ec = win_error(e);
            return std::unexpected(Error{.code = classify(ec), .system = ec, .path = spec.root, .watch = spec.id,
                                         .detail = "ReadDirectoryChangesW"});
        }
        watches_[spec.id] = std::move(w);
        return {};
    }

    /// Cancel and (once the cancellation completes) free a watch. The buffer and OVERLAPPED must
    /// stay alive until the kernel is done with them.
    void close(WatchMap::iterator it) {
        Watch& w = *it->second;
        if (w.closing) return;
        w.closing = true;
        if (w.io_pending && ::CancelIoEx(w.dir, &w.ov)) return;  // freed in on_completion
        if (w.io_pending && ::GetLastError() != ERROR_NOT_FOUND) return;
        ::CloseHandle(w.dir);
        watches_.erase(it);
    }

    void loop() {
        event_loop();
        cmds_.close();  // however the loop ended, add()/remove() must not wait for this thread
    }

    void event_loop() {
        bool shutting_down = false;
        auto next_root_check = Clock::now() + kRootCheckInterval;
        for (;;) {
            bool any_pending_pairs = false;
            for (const auto& [_, w] : watches_) any_pending_pairs |= !w->removed.empty() || !w->rename_old.empty();
            const auto wait = any_pending_pairs ? kMovePairWindow / 2 : kRootCheckInterval;

            DWORD bytes = 0;
            ULONG_PTR key = 0;
            OVERLAPPED* ov = nullptr;
            const BOOL ok = ::GetQueuedCompletionStatus(iocp_, &bytes, &key, &ov, static_cast<DWORD>(wait.count()));
            const DWORD err = ok ? ERROR_SUCCESS : ::GetLastError();

            std::vector<RawEvent> out;
            if (!ok && ov == nullptr) {
                if (err != WAIT_TIMEOUT) {
                    sink_.report(Error{.code = ErrorCode::BackendFailure, .system = win_error(err), .detail = "GetQueuedCompletionStatus"});
                    return;
                }
            } else if (key == kWakeKey) {
                cmds_.drain();
            } else {
                on_completion(static_cast<WatchId>(key), ok != FALSE, err, bytes, out);
            }

            const auto now = Clock::now();
            for (auto& [_, w] : watches_) expire_removed(*w, now, out);
            if (!out.empty()) sink_.push(std::move(out));
            if (now >= next_root_check) {
                check_roots();
                next_root_check = now + kRootCheckInterval;
            }

            if (stop_.load() && !shutting_down) {
                shutting_down = true;
                for (auto it = watches_.begin(); it != watches_.end();) close(it++);
            }
            if (shutting_down && watches_.empty()) return;
        }
    }

    /// Not every filesystem (or emulation layer) fails the pending read when the watched directory
    /// itself is deleted; a cheap periodic existence check makes RootRemoved reliable.
    void check_roots() {
        for (auto it = watches_.begin(); it != watches_.end();) {
            auto cur = it++;
            Watch& w = *cur->second;
            if (w.closing || ::GetFileAttributesW(win_long_path(w.spec.root).c_str()) != INVALID_FILE_ATTRIBUTES) continue;
            sink_.report(Error{.code = ErrorCode::RootRemoved, .system = win_error(::GetLastError()), .path = w.spec.root,
                               .watch = w.spec.id});
            close(cur);  // cancels the pending read; freed when its completion arrives
        }
    }

    void on_completion(WatchId id, bool ok, DWORD err, DWORD bytes, std::vector<RawEvent>& out) {
        auto it = watches_.find(id);
        if (it == watches_.end()) return;
        Watch& w = *it->second;
        w.io_pending = false;
        if (w.closing) {
            ::CloseHandle(w.dir);
            watches_.erase(it);
            return;
        }
        if (!ok) {
            if (err == ERROR_NOTIFY_ENUM_DIR) {
                w.rename_old.clear();  // its partner was among the lost notifications
                sink_.report(Error{.code = ErrorCode::Overflow, .path = w.spec.root, .watch = id});
            } else if (err == ERROR_OPERATION_ABORTED) {
                // Cancelled by someone else (e.g. the thread that issued it exited). Re-arm below.
            } else {
                lost(it, err);
                return;
            }
        } else if (bytes == 0) {
            w.rename_old.clear();
            sink_.report(Error{.code = ErrorCode::Overflow, .path = w.spec.root, .watch = id});
        } else if (w.extended) {
            parse_extended(w, out);
        } else {
            parse_classic(w, out);
        }
        if (const DWORD e = issue(w); e != ERROR_SUCCESS) lost(it, e);
    }

    void lost(WatchMap::iterator it, DWORD err) {
        Watch& w = *it->second;
        const bool gone = err == ERROR_ACCESS_DENIED || err == ERROR_DELETE_PENDING || err == ERROR_NETNAME_DELETED ||
                          err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND || !exists_nofollow(w.spec.root);
        sink_.report(Error{.code = gone ? ErrorCode::RootRemoved : ErrorCode::BackendFailure, .system = win_error(err),
                           .path = w.spec.root, .watch = w.spec.id});
        ::CloseHandle(w.dir);
        watches_.erase(it);
    }

    RawEvent ev(const Watch& w, Action a, EntryType t, fs::path p, fs::path old = {}) const {
        RawEvent r;
        r.action = a;
        r.type = t;
        r.path = std::move(p);
        r.old_path = std::move(old);
        r.source = w.spec.id;  // each root has its own handle: never cross-deliver
        return r;
    }

    void added(Watch& w, const fs::path& full, EntryType type, std::vector<RawEvent>& out) {
        out.push_back(ev(w, Action::Created, type, full));
        // A directory may have been moved in with contents (moves only report the directory).
        if (type == EntryType::Directory && w.spec.wants_directory(full)) synthesize_children(w.spec, full, out);
    }

    /// A rename (or remove+add pair) within this root.
    void renamed(Watch& w, const fs::path& full, EntryType type, fs::path old, std::vector<RawEvent>& out) {
        out.push_back(ev(w, Action::Renamed, type, full, old));
        // From an excluded location the directory's contents were never reported.
        if (type == EntryType::Directory) synthesize_if_newly_visible(w.spec, old, full, out);
    }

    void parse_extended(Watch& w, std::vector<RawEvent>& out) {
        const auto* base = reinterpret_cast<const std::byte*>(w.buf.get());
        const auto now = Clock::now();
        for (DWORD off = 0;;) {
            const auto* n = reinterpret_cast<const NotifyExtended*>(base + off);
            const fs::path full = expand_short_name(w.spec.root / std::wstring_view(n->FileName, n->FileNameLength / sizeof(WCHAR)));
            const EntryType type = type_from_attributes(n->FileAttributes);
            const LONGLONG id = n->FileId.QuadPart;
            switch (n->Action) {
                case FILE_ACTION_ADDED:
                    if (auto r = id ? w.removed.find(id) : w.removed.end(); r != w.removed.end()) {
                        // Same file id removed then added: a move between directories of this tree.
                        fs::path old = std::move(r->second.path);
                        w.removed.erase(r);
                        renamed(w, full, type, std::move(old), out);
                    } else {
                        added(w, full, type, out);
                    }
                    break;
                case FILE_ACTION_REMOVED:
                    if (id) w.removed[id] = {full, type, now};
                    else out.push_back(ev(w, Action::Deleted, type, full));
                    break;
                case FILE_ACTION_MODIFIED:
                    out.push_back(ev(w, Action::Modified, type, full));
                    break;
                case FILE_ACTION_RENAMED_OLD_NAME:
                    w.rename_old = full;
                    w.rename_old_type = type;
                    w.rename_old_when = now;
                    break;
                case FILE_ACTION_RENAMED_NEW_NAME:
                    if (!w.rename_old.empty()) renamed(w, full, type, std::exchange(w.rename_old, {}), out);
                    else added(w, full, type, out);
                    break;
                default:
                    break;
            }
            if (n->NextEntryOffset == 0) break;
            off += n->NextEntryOffset;
        }
    }

    void parse_classic(Watch& w, std::vector<RawEvent>& out) {
        const auto* base = reinterpret_cast<const std::byte*>(w.buf.get());
        for (DWORD off = 0;;) {
            const auto* n = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(base + off);
            const fs::path full = expand_short_name(w.spec.root / std::wstring_view(n->FileName, n->FileNameLength / sizeof(WCHAR)));
            switch (n->Action) {
                case FILE_ACTION_ADDED:
                    added(w, full, entry_type(full), out);
                    break;
                case FILE_ACTION_REMOVED:  // the classic API cannot tell what it was
                    out.push_back(ev(w, Action::Deleted, EntryType::Unknown, full));
                    break;
                case FILE_ACTION_MODIFIED:
                    out.push_back(ev(w, Action::Modified, entry_type(full), full));
                    break;
                case FILE_ACTION_RENAMED_OLD_NAME:
                    w.rename_old = full;
                    w.rename_old_type = EntryType::Unknown;
                    w.rename_old_when = Clock::now();
                    break;
                case FILE_ACTION_RENAMED_NEW_NAME:
                    if (!w.rename_old.empty()) renamed(w, full, entry_type(full), std::exchange(w.rename_old, {}), out);
                    else added(w, full, entry_type(full), out);
                    break;
                default:
                    break;
            }
            if (n->NextEntryOffset == 0) break;
            off += n->NextEntryOffset;
        }
    }

    void expire_removed(Watch& w, Clock::time_point now, std::vector<RawEvent>& out) {
        // An old name whose new name never came: renamed out of sight. Without this it could pair
        // with an unrelated RENAMED_NEW_NAME much later.
        if (!w.rename_old.empty() && now - w.rename_old_when >= kMovePairWindow)
            out.push_back(ev(w, Action::Deleted, w.rename_old_type, std::exchange(w.rename_old, {})));
        for (auto it = w.removed.begin(); it != w.removed.end();) {
            if (now - it->second.when < kMovePairWindow) {
                ++it;
                continue;
            }
            out.push_back(ev(w, Action::Deleted, it->second.type, std::move(it->second.path)));
            it = w.removed.erase(it);
        }
    }

    Sink& sink_;
    HANDLE iocp_;
    ReadDirectoryChangesExW_t rdc_ex_;
    std::atomic<bool> stop_{false};
    CommandQueue cmds_;
    WatchMap watches_;  // backend thread only
    std::thread thread_;
};

}  // namespace

std::expected<std::unique_ptr<Backend>, Error> make_native_backend(Sink& sink, const WatcherOptions&) {
    HANDLE iocp = ::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    if (!iocp) {
        const auto ec = win_error(::GetLastError());
        return std::unexpected(Error{.code = ErrorCode::BackendFailure, .system = ec, .detail = "CreateIoCompletionPort"});
    }
    ReadDirectoryChangesExW_t ex = nullptr;
    if (HMODULE k32 = ::GetModuleHandleW(L"kernel32.dll"))
        ex = reinterpret_cast<ReadDirectoryChangesExW_t>(reinterpret_cast<void*>(::GetProcAddress(k32, "ReadDirectoryChangesExW")));
    return std::make_unique<WindowsBackend>(sink, iocp, ex);
}

}  // namespace dirwatch::detail

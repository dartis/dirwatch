// SPDX-License-Identifier: MIT
// Portable polling backend: periodic snapshot + diff. Detects renames via inode (POSIX) or file
// id (Windows); where the filesystem has no stable ids, via a unique (type, size, mtime) match.
#include "backend.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <map>
#include <thread>
#include <unordered_map>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#endif

namespace dirwatch::detail {
namespace {

struct Entry {
    EntryType type = EntryType::Unknown;
    std::uintmax_t size = 0;
    std::int64_t mtime = 0;  // nanoseconds (POSIX) / 100 ns FILETIME ticks (Windows); only compared
    std::uint64_t dev = 0;
    std::uint64_t ino = 0;  // 0 = no stable id
};

using Snapshot = std::unordered_map<fs::path::string_type, Entry>;

#if !defined(_WIN32)
std::optional<Entry> stat_entry(const fs::directory_entry& de) {
    struct stat st {};
    if (::lstat(de.path().c_str(), &st) != 0) return std::nullopt;
    Entry e;
    if (S_ISREG(st.st_mode)) e.type = EntryType::File;
    else if (S_ISDIR(st.st_mode)) e.type = EntryType::Directory;
    else if (S_ISLNK(st.st_mode)) e.type = EntryType::Symlink;
    else e.type = EntryType::Other;
    e.size = e.type == EntryType::Directory ? 0 : static_cast<std::uintmax_t>(st.st_size);
#if defined(__APPLE__)
    e.mtime = std::int64_t{st.st_mtimespec.tv_sec} * 1'000'000'000 + st.st_mtimespec.tv_nsec;
#else
    e.mtime = std::int64_t{st.st_mtim.tv_sec} * 1'000'000'000 + st.st_mtim.tv_nsec;
#endif
    e.dev = static_cast<std::uint64_t>(st.st_dev);
    e.ino = static_cast<std::uint64_t>(st.st_ino);
    return e;
}

/// Returns nullopt if the root itself is gone/unreadable.
std::optional<Snapshot> scan(const RootSpec& spec) {
    std::error_code ec;
    if (!fs::is_directory(spec.root, ec)) return std::nullopt;
    Snapshot snap;
    fs::recursive_directory_iterator it(spec.root, fs::directory_options::skip_permission_denied, ec);
    if (ec) return std::nullopt;
    for (const fs::recursive_directory_iterator end; it != end; it.increment(ec)) {
        if (ec) { ec.clear(); continue; }  // entry vanished mid-scan; keep going
        const fs::directory_entry& de = *it;
        if (!spec.options.recursive) it.disable_recursion_pending();
        const auto rel = relative_utf8(de.path(), spec.root);
        if (rel && spec.exclude.matches_self_or_ancestor(*rel)) {
            it.disable_recursion_pending();
            continue;
        }
        if (auto e = stat_entry(de)) snap.emplace(de.path().native(), *e);
    }
    return snap;
}

#else  // _WIN32

/// Enumerates with GetFileInformationByHandleEx(FileIdBothDirectoryInfo): batches of entries that
/// include each entry's NTFS/ReFS file id, so renames are detected exactly.
std::optional<Snapshot> scan(const RootSpec& spec) {
    Snapshot snap;
    std::vector<fs::path> pending{spec.root};
    constexpr DWORD kBuf = 64 * 1024;
    auto buf = std::make_unique<std::uint64_t[]>(kBuf / sizeof(std::uint64_t));  // 8-byte aligned
    bool first = true;
    while (!pending.empty()) {
        const fs::path dir = std::move(pending.back());
        pending.pop_back();
        HANDLE h = ::CreateFileW(win_long_path(dir).c_str(), FILE_LIST_DIRECTORY,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            if (first) return std::nullopt;  // the root itself is gone
            continue;                        // a subdirectory vanished or is unreadable
        }
        first = false;
        FILE_INFO_BY_HANDLE_CLASS cls = FileIdBothDirectoryRestartInfo;
        while (::GetFileInformationByHandleEx(h, cls, buf.get(), kBuf)) {
            cls = FileIdBothDirectoryInfo;
            const auto* base = reinterpret_cast<const std::byte*>(buf.get());
            for (DWORD off = 0;;) {
                const auto* e = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(base + off);
                const std::wstring_view name(e->FileName, e->FileNameLength / sizeof(WCHAR));
                if (name != L"." && name != L"..") {
                    fs::path p = dir / name;
                    const auto rel = relative_utf8(p, spec.root);
                    if (!rel || !spec.exclude.matches_self_or_ancestor(*rel)) {
                        Entry en;
                        const DWORD a = e->FileAttributes;
                        en.type = (a & FILE_ATTRIBUTE_REPARSE_POINT) ? EntryType::Symlink
                                  : (a & FILE_ATTRIBUTE_DIRECTORY)   ? EntryType::Directory
                                                                     : EntryType::File;
                        en.size = en.type == EntryType::File ? static_cast<std::uintmax_t>(e->EndOfFile.QuadPart) : 0;
                        en.mtime = e->LastWriteTime.QuadPart;
                        en.ino = static_cast<std::uint64_t>(e->FileId.QuadPart);
                        if (en.type == EntryType::Directory && spec.options.recursive) pending.push_back(p);
                        snap.emplace(p.native(), en);
                    }
                }
                if (e->NextEntryOffset == 0) break;
                off += e->NextEntryOffset;
            }
        }
        ::CloseHandle(h);
    }
    return snap;
}

#endif

RawEvent make(Action a, EntryType t, fs::path p, WatchId id, fs::path old = {}) {
    RawEvent r;
    r.action = a;
    r.type = t;
    r.path = std::move(p);
    r.old_path = std::move(old);
    r.source = id;
    return r;
}

bool is_under(const fs::path::string_type& child, const fs::path::string_type& dir) {
    return child.size() > dir.size() && child.compare(0, dir.size(), dir) == 0 &&
           (child[dir.size()] == fs::path::preferred_separator || child[dir.size()] == '/');
}

void diff(const RootSpec& spec, const Snapshot& before, const Snapshot& after, std::vector<RawEvent>& out) {
    using Item = std::pair<fs::path::string_type, Entry>;
    std::vector<Item> removed, added;
    std::vector<fs::path::string_type> modified;

    for (const auto& [p, e] : before) {
        auto it = after.find(p);
        if (it == after.end()) {
            removed.emplace_back(p, e);
        } else if (it->second.type != e.type || (e.ino && it->second.ino != e.ino)) {
            removed.emplace_back(p, e);  // replaced by a different entry
            added.emplace_back(p, it->second);
        } else if (it->second.size != e.size || it->second.mtime != e.mtime) {
            modified.push_back(p);
        }
    }
    for (const auto& [p, e] : after)
        if (!before.contains(p)) added.emplace_back(p, e);

    // ---- pair renames ----
    struct Pair { std::size_t from, to; };
    std::vector<Pair> pairs;
    std::vector<bool> r_used(removed.size()), a_used(added.size());
    {
        std::map<std::pair<std::uint64_t, std::uint64_t>, std::size_t> by_id;
        std::map<std::tuple<int, std::uintmax_t, std::int64_t>, std::ptrdiff_t> by_sig;  // -1 = ambiguous
        for (std::size_t i = 0; i < removed.size(); ++i) {
            const Entry& e = removed[i].second;
            if (e.ino) by_id[{e.dev, e.ino}] = i;
            else {
                auto [it, fresh] = by_sig.try_emplace({int(e.type), e.size, e.mtime}, std::ptrdiff_t(i));
                if (!fresh) it->second = -1;
            }
        }
        std::map<std::tuple<int, std::uintmax_t, std::int64_t>, int> added_sig_count;
        for (const auto& [p, e] : added)
            if (!e.ino) ++added_sig_count[{int(e.type), e.size, e.mtime}];

        for (std::size_t j = 0; j < added.size(); ++j) {
            const Entry& e = added[j].second;
            std::optional<std::size_t> i;
            if (e.ino) {
                if (auto it = by_id.find({e.dev, e.ino}); it != by_id.end()) i = it->second;
            } else {
                const auto sig = std::tuple{int(e.type), e.size, e.mtime};
                if (auto it = by_sig.find(sig); it != by_sig.end() && it->second >= 0 && added_sig_count[sig] == 1)
                    i = std::size_t(it->second);
            }
            if (i && !r_used[*i] && removed[*i].second.type == e.type && removed[*i].first != added[j].first) {
                r_used[*i] = a_used[j] = true;
                pairs.push_back({*i, j});
            }
        }
    }

    // A directory rename implies renames of everything below it: report only the directory.
    std::vector<std::pair<fs::path::string_type, fs::path::string_type>> dir_moves;
    for (const Pair& pr : pairs)
        if (added[pr.to].second.type == EntryType::Directory) dir_moves.emplace_back(removed[pr.from].first, added[pr.to].first);
    auto implied = [&](const Pair& pr) {
        const auto& from = removed[pr.from].first;
        const auto& to = added[pr.to].first;
        for (const auto& [df, dt] : dir_moves)
            if (is_under(from, df) && is_under(to, dt) && from.compare(df.size(), fs::path::string_type::npos, to, dt.size()) == 0)
                return true;
        return false;
    };

    struct Rename { fs::path::string_type from, to; EntryType type; bool changed; };
    std::vector<Rename> renames;
    std::vector<fs::path::string_type> extra_modified;
    for (const Pair& pr : pairs) {
        const Entry& a = removed[pr.from].second;
        const Entry& b = added[pr.to].second;
        const bool changed = b.type == EntryType::File && (a.size != b.size || a.mtime != b.mtime);
        if (implied(pr)) {
            if (changed) extra_modified.push_back(added[pr.to].first);
            continue;
        }
        renames.push_back({removed[pr.from].first, added[pr.to].first, b.type, changed});
    }

    std::vector<Item> dels, adds;
    for (std::size_t i = 0; i < removed.size(); ++i) if (!r_used[i]) dels.push_back(std::move(removed[i]));
    for (std::size_t j = 0; j < added.size(); ++j) if (!a_used[j]) adds.push_back(std::move(added[j]));
    std::ranges::sort(dels, std::greater<>{}, &Item::first);   // children before parents
    std::ranges::sort(adds, std::less<>{}, &Item::first);      // parents before children
    std::ranges::sort(renames, std::less<>{}, &Rename::to);
    modified.insert(modified.end(), extra_modified.begin(), extra_modified.end());
    std::ranges::sort(modified);

    for (auto& [p, e] : dels) out.push_back(make(Action::Deleted, e.type, fs::path(p), spec.id));
    for (auto& r : renames) {
        out.push_back(make(Action::Renamed, r.type, fs::path(r.to), spec.id, fs::path(r.from)));
        if (r.changed) out.push_back(make(Action::Modified, r.type, fs::path(r.to), spec.id));
    }
    for (auto& [p, e] : adds) out.push_back(make(Action::Created, e.type, fs::path(p), spec.id));
    for (auto& p : modified) out.push_back(make(Action::Modified, after.at(p).type, fs::path(p), spec.id));
}

class PollBackend final : public Backend {
public:
    PollBackend(Sink& sink, std::chrono::milliseconds interval)
        : sink_(sink), interval_(std::max(interval, std::chrono::milliseconds{10})), thread_([this] { loop(); }) {}

    ~PollBackend() override {
        {
            std::lock_guard lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }

    std::expected<void, Error> add(const RootSpec& spec) override {
        auto state = std::make_shared<State>();
        state->spec = spec;
        auto snap = scan(spec);  // baseline, on the caller's thread
        if (!snap) return std::unexpected(Error{.code = ErrorCode::InvalidPath, .path = spec.root, .watch = spec.id});
        state->snap = std::move(*snap);
        std::lock_guard lk(mu_);
        roots_[spec.id] = std::move(state);
        return {};
    }

    void remove(WatchId id) override {
        std::unique_lock lk(mu_);
        roots_.erase(id);
        // Wait for an in-flight scan of this root to finish so nothing is pushed afterwards.
        cv_.wait(lk, [&] { return scanning_ != id; });
    }

private:
    struct State {
        RootSpec spec;
        Snapshot snap;
        bool lost = false;
    };

    void loop() {
        auto next = std::chrono::steady_clock::now() + interval_;
        std::unique_lock lk(mu_);
        while (!stop_) {
            if (cv_.wait_until(lk, next, [&] { return stop_; })) break;
            next = std::chrono::steady_clock::now() + interval_;
            std::vector<std::shared_ptr<State>> roots;
            for (auto& [_, s] : roots_) roots.push_back(s);
            for (auto& st : roots) {
                if (stop_) break;
                if (!roots_.contains(st->spec.id)) continue;  // removed meanwhile
                scanning_ = st->spec.id;
                lk.unlock();
                poll_one(*st);
                lk.lock();
                scanning_ = 0;
                cv_.notify_all();
            }
        }
    }

    void poll_one(State& st) {
        std::vector<RawEvent> out;
        auto snap = scan(st.spec);
        if (!snap) {
            if (!st.lost) {
                st.lost = true;
                diff(st.spec, st.snap, {}, out);
                st.snap.clear();
                if (!out.empty()) sink_.push(std::move(out));
                sink_.report(Error{.code = ErrorCode::RootRemoved, .path = st.spec.root, .watch = st.spec.id});
            }
            return;
        }
        st.lost = false;
        diff(st.spec, st.snap, *snap, out);
        st.snap = std::move(*snap);
        if (!out.empty()) sink_.push(std::move(out));
    }

    Sink& sink_;
    const std::chrono::milliseconds interval_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::map<WatchId, std::shared_ptr<State>> roots_;
    WatchId scanning_ = 0;
    bool stop_ = false;
    std::thread thread_;  // last: starts after everything else is initialised
};

}  // namespace

std::unique_ptr<Backend> make_poll_backend(Sink& sink, const WatcherOptions& opts) {
    return std::make_unique<PollBackend>(sink, opts.poll_interval);
}

}  // namespace dirwatch::detail

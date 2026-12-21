// SPDX-License-Identifier: MIT
// macOS backend: one FSEvents stream per root with file-level events and extended data (inode
// numbers, macOS 10.13+), delivered on a private serial dispatch queue.
//
// FSEvents reports *flags accumulated per path*, not discrete operations, so each event is
// interpreted against the current filesystem state:
//   * renames arrive as two ItemRenamed events sharing an inode; whichever path still exists is
//     the destination. An unpaired half means the entry moved in or out of the watched tree.
//   * ItemCreated can be "sticky": still set on later events for the same path, including for
//     entries created up to ~30 s *before* the stream started (measured on macOS 15). A path is
//     only reported Created once, and only if it is new: born after the stream started, or born
//     too long ago for a sticky flag (kStickyCreatedWindow) yet changed after the start. The second
//     case is a copy made by a tool that preserves the source's birth time (ditto, Finder,
//     cp -p): its birth time is old but it is new to us. (Such a copy of a source born less than
//     kStickyCreatedWindow before the stream started is still missed.)
#include "backend.hpp"

#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <sys/stat.h>
#include <time.h>

#include <chrono>
#include <cstring>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace dirwatch::detail {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kRenamePairWindow = std::chrono::milliseconds{50};
constexpr std::size_t kSeenLimit = 100'000;
constexpr std::chrono::seconds kStickyCreatedWindow{60};

constexpr FSEventStreamEventFlags kDropped = kFSEventStreamEventFlagMustScanSubDirs |
                                             kFSEventStreamEventFlagUserDropped |
                                             kFSEventStreamEventFlagKernelDropped;
constexpr FSEventStreamEventFlags kMetadata = kFSEventStreamEventFlagItemInodeMetaMod |
                                              kFSEventStreamEventFlagItemXattrMod |
                                              kFSEventStreamEventFlagItemChangeOwner |
                                              kFSEventStreamEventFlagItemFinderInfoMod;

std::string to_std(CFStringRef s) {
    if (!s) return {};
    const CFIndex max = CFStringGetMaximumSizeOfFileSystemRepresentation(s);
    std::string out(static_cast<std::size_t>(max), '\0');
    if (!CFStringGetFileSystemRepresentation(s, out.data(), max)) return {};
    out.resize(std::strlen(out.c_str()));
    return out;
}

EntryType type_from_flags(FSEventStreamEventFlags f) {
    if (f & kFSEventStreamEventFlagItemIsDir) return EntryType::Directory;
    if (f & kFSEventStreamEventFlagItemIsSymlink) return EntryType::Symlink;
    if (f & (kFSEventStreamEventFlagItemIsFile | kFSEventStreamEventFlagItemIsHardlink)) return EntryType::File;
    return EntryType::Unknown;
}

bool at_or_after(const timespec& a, const timespec& b) {
    return a.tv_sec > b.tv_sec || (a.tv_sec == b.tv_sec && a.tv_nsec >= b.tv_nsec);
}

/// Is the entry at `p`, which carries ItemCreated, really new since `started`? See the top comment.
bool is_new_since(const fs::path& p, const timespec& started) {
    struct stat st {};
    if (::lstat(p.c_str(), &st) != 0) return false;
    if (at_or_after(st.st_birthtimespec, started)) return true;
    timespec sticky_limit = started;
    sticky_limit.tv_sec -= static_cast<time_t>(kStickyCreatedWindow.count());
    return !at_or_after(st.st_birthtimespec, sticky_limit) && at_or_after(st.st_ctimespec, started);
}

/// Directories the kernel can skip for us: FSEventStreamSetExclusionPaths takes up to 8 absolute
/// paths. Only exclude patterns that name a literal path (no wildcards) qualify; "build" is a
/// basename pattern matching at any depth, so excluding <root>/build in the kernel covers part of
/// it and the core's filtering covers the rest. Skipped entirely if any pattern is a negation.
std::vector<fs::path> kernel_exclusions(const RootSpec& spec) {
    constexpr std::size_t kMaxExclusionPaths = 8;
    std::vector<fs::path> out;
    for (const auto& pat : spec.options.exclude)
        if (pat.starts_with('!')) return {};
    for (const auto& pat : spec.options.exclude) {
        if (out.size() == kMaxExclusionPaths) break;
        std::string_view v = pat;
        if (v.find_first_of("*?[{\\") != std::string_view::npos) continue;
        if (v.starts_with("./")) v.remove_prefix(2);
        else if (v.starts_with('/')) v.remove_prefix(1);
        while (v.ends_with('/')) v.remove_suffix(1);
        if (v.empty() || v == "." || v.find("..") != std::string_view::npos) continue;
        fs::path p = spec.root / fs::path(std::string(v));
        std::error_code ec;
        if (fs::is_directory(fs::symlink_status(p, ec))) out.push_back(std::move(p));
    }
    return out;
}

struct State;

struct Stream {
    RootSpec spec;
    FSEventStreamRef ref = nullptr;
    State* state = nullptr;
    timespec started{};

    struct Half {
        fs::path path;
        EntryType type;
        FSEventStreamEventFlags flags;
        Clock::time_point when;
    };
    std::unordered_map<std::uint64_t, Half> renames;  // by inode
    std::unordered_set<std::string> seen;             // paths already reported Created
};

/// Everything touched from the dispatch queue. Shared with pending timers via weak_ptr so a timer
/// that fires after the backend is gone does nothing.
struct State {
    explicit State(Sink& s, dispatch_queue_t q) : sink(s), queue(q) {}
    Sink& sink;
    dispatch_queue_t queue;
    std::weak_ptr<State> self;
    std::map<WatchId, std::unique_ptr<Stream>> streams;
};

RawEvent ev(const Stream& s, Action a, EntryType t, fs::path p, fs::path old = {}) {
    RawEvent r;
    r.action = a;
    r.type = t;
    r.path = std::move(p);
    r.old_path = std::move(old);
    r.source = s.spec.id;
    return r;
}

void remember(Stream& s, const fs::path& p) {
    if (s.seen.size() > kSeenLimit) s.seen.clear();
    s.seen.insert(p.native());
}

/// Rename halves whose partner never came: moved into or out of the watched tree.
void flush_renames(Stream& s, Clock::time_point now, bool all, std::vector<RawEvent>& out) {
    for (auto it = s.renames.begin(); it != s.renames.end();) {
        if (!all && now - it->second.when < kRenamePairWindow) {
            ++it;
            continue;
        }
        const Stream::Half& h = it->second;
        if (exists_nofollow(h.path)) {
            out.push_back(ev(s, Action::Created, h.type, h.path));
            remember(s, h.path);
            if (h.type == EntryType::Directory && s.spec.wants_directory(h.path)) synthesize_children(s.spec, h.path, out);
        } else {
            out.push_back(ev(s, Action::Deleted, h.type, h.path));
            s.seen.erase(h.path.native());
        }
        it = s.renames.erase(it);
    }
}

void schedule_flush(Stream& s);

void handle(Stream& s, const fs::path& p, FSEventStreamEventFlags f, std::uint64_t inode, std::vector<RawEvent>& out) {
    if (f & kDropped) {
        s.state->sink.report(Error{.code = ErrorCode::Overflow, .path = s.spec.root, .watch = s.spec.id});
        return;
    }
    if (f & kFSEventStreamEventFlagRootChanged) {
        if (!exists_nofollow(s.spec.root))
            s.state->sink.report(Error{.code = ErrorCode::RootRemoved, .path = s.spec.root, .watch = s.spec.id});
        return;
    }
    if (f & (kFSEventStreamEventFlagHistoryDone | kFSEventStreamEventFlagMount | kFSEventStreamEventFlagUnmount)) return;
    if (p == s.spec.root) return;

    const bool exists = exists_nofollow(p);
    // Type flags accumulate per path, so after "delete file x, mkdir x" both IsFile and IsDir are
    // set: trust the filesystem for what is there now.
    EntryType type = type_from_flags(f);
    if (exists && !(f & kFSEventStreamEventFlagItemRenamed))
        if (const EntryType now = entry_type(p); now != EntryType::Unknown) type = now;
    const bool created = (f & kFSEventStreamEventFlagItemCreated) && !s.seen.contains(p.native());

    if (f & kFSEventStreamEventFlagItemRenamed) {
        if (!inode) {  // no extended data: best effort from current state
            out.push_back(ev(s, exists ? Action::Created : Action::Deleted, type, p));
            return;
        }
        auto it = s.renames.find(inode);
        if (it == s.renames.end()) {
            s.renames.emplace(inode, Stream::Half{p, type, f, Clock::now()});
            schedule_flush(s);
            return;
        }
        Stream::Half other = std::move(it->second);
        s.renames.erase(it);
        const bool other_exists = exists_nofollow(other.path);
        fs::path from = other.path, to = p;  // default: arrival order
        FSEventStreamEventFlags from_flags = other.flags;
        if (!exists && other_exists) {
            from = p;
            to = other.path;
            from_flags = f;
        }
        // A temp file created and renamed in one burst ("atomic save"): report its creation so the
        // coalescer can fold Created(tmp)+Renamed(tmp->target) into Created(target).
        if ((from_flags & kFSEventStreamEventFlagItemCreated) && !s.seen.contains(from.native()) &&
            is_new_since(to, s.started))
            out.push_back(ev(s, Action::Created, type, from));
        out.push_back(ev(s, Action::Renamed, type, to, from));
        // From an excluded location the directory's contents were never reported.
        if (type == EntryType::Directory) synthesize_if_newly_visible(s.spec, from, to, out);
        s.seen.erase(from.native());
        remember(s, to);
        return;
    }

    if (!exists) {
        // Created and removed in one burst: a transient entry, and the coalescer cancels the pair.
        // But soon after the stream starts ItemCreated may be a sticky leftover from before it, and
        // the entry is gone, so its birth time can't tell. Then report the deletion: a Deleted for
        // a transient file is harmless, losing the deletion of a file that was there is not.
        timespec now{};
        ::clock_gettime(CLOCK_REALTIME, &now);
        const bool may_be_sticky = now.tv_sec - s.started.tv_sec <= kStickyCreatedWindow.count();
        if (created && !may_be_sticky) out.push_back(ev(s, Action::Created, type, p));
        if (created || (f & kFSEventStreamEventFlagItemRemoved)) out.push_back(ev(s, Action::Deleted, type, p));
        s.seen.erase(p.native());
        return;
    }

    // Replaced by a different kind of entry: the flags also name the kind that was removed.
    EntryType replaced = EntryType::Unknown;
    if (f & kFSEventStreamEventFlagItemRemoved) {
        if ((f & kFSEventStreamEventFlagItemIsDir) && type != EntryType::Directory) replaced = EntryType::Directory;
        else if ((f & (kFSEventStreamEventFlagItemIsFile | kFSEventStreamEventFlagItemIsHardlink)) && type != EntryType::File)
            replaced = EntryType::File;
        else if ((f & kFSEventStreamEventFlagItemIsSymlink) && type != EntryType::Symlink) replaced = EntryType::Symlink;
    }
    if (replaced != EntryType::Unknown) out.push_back(ev(s, Action::Deleted, replaced, p));

    const bool is_new = created && is_new_since(p, s.started);
    if (is_new) {
        out.push_back(ev(s, Action::Created, type, p));
        remember(s, p);
    } else if ((f & kFSEventStreamEventFlagItemRemoved) && (f & kFSEventStreamEventFlagItemCreated)) {
        // Removed and re-created: replaced.
        out.push_back(ev(s, replaced != EntryType::Unknown ? Action::Created : Action::Modified, type, p));
    }
    if (!is_new && (f & kFSEventStreamEventFlagItemModified)) {
        out.push_back(ev(s, Action::Modified, type, p));
    } else if (!is_new && (f & kMetadata)) {
        auto e = ev(s, Action::Modified, type, p);
        e.metadata_only = true;
        out.push_back(std::move(e));
    }
}

void callback(ConstFSEventStreamRef, void* info, size_t n, void* paths, const FSEventStreamEventFlags flags[],
              const FSEventStreamEventId[]) {
    auto& s = *static_cast<Stream*>(info);
    auto arr = static_cast<CFArrayRef>(paths);
    std::vector<RawEvent> out;
    for (size_t i = 0; i < n; ++i) {
        auto dict = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(arr, static_cast<CFIndex>(i)));
        auto cfpath = static_cast<CFStringRef>(CFDictionaryGetValue(dict, kFSEventStreamEventExtendedDataPathKey));
        auto cfid = static_cast<CFNumberRef>(CFDictionaryGetValue(dict, kFSEventStreamEventExtendedFileIDKey));
        std::uint64_t inode = 0;
        if (cfid) CFNumberGetValue(cfid, kCFNumberSInt64Type, &inode);
        handle(s, fs::path(to_std(cfpath)), flags[i], inode, out);
    }
    if (!out.empty()) s.state->sink.push(std::move(out));
}

struct TimerCtx {
    std::weak_ptr<State> state;
    WatchId id;
};

void schedule_flush(Stream& s) {
    auto* ctx = new TimerCtx{s.state->self, s.spec.id};
    const auto delay = std::chrono::duration_cast<std::chrono::nanoseconds>(kRenamePairWindow + std::chrono::milliseconds{5});
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, delay.count()), s.state->queue, ctx, [](void* p) {
        std::unique_ptr<TimerCtx> c(static_cast<TimerCtx*>(p));
        auto st = c->state.lock();
        if (!st) return;
        auto it = st->streams.find(c->id);
        if (it == st->streams.end()) return;
        std::vector<RawEvent> out;
        flush_renames(*it->second, Clock::now(), false, out);
        if (!out.empty()) st->sink.push(std::move(out));
    });
}

class FSEventsBackend final : public Backend {
public:
    explicit FSEventsBackend(Sink& sink)
        : queue_(dispatch_queue_create("dirwatch.fsevents", DISPATCH_QUEUE_SERIAL)),
          state_(std::make_shared<State>(sink, queue_)) {
        state_->self = state_;
    }

    ~FSEventsBackend() override {
        sync([this] {
            for (auto& [_, s] : state_->streams) stop_stream(*s);
            state_->streams.clear();
        });
        state_.reset();  // pending timers hold only weak references
        dispatch_release(queue_);
    }

    std::expected<void, Error> add(const RootSpec& spec) override {
        std::expected<void, Error> result;
        sync([&] { result = do_add(spec); });
        return result;
    }

    void remove(WatchId id) override {
        sync([&] {
            if (auto it = state_->streams.find(id); it != state_->streams.end()) {
                stop_stream(*it->second);
                state_->streams.erase(it);
            }
        });
    }

private:
    template <class F>
    void sync(F&& f) {
        using Fn = std::remove_reference_t<F>;
        dispatch_sync_f(queue_, &f, [](void* c) { (*static_cast<Fn*>(c))(); });
    }

    static void stop_stream(Stream& s) {
        if (!s.ref) return;
        FSEventStreamStop(s.ref);
        FSEventStreamInvalidate(s.ref);
        FSEventStreamRelease(s.ref);
        s.ref = nullptr;
    }

    std::expected<void, Error> do_add(const RootSpec& spec) {
        auto s = std::make_unique<Stream>();
        s->spec = spec;
        s->state = state_.get();
        ::clock_gettime(CLOCK_REALTIME, &s->started);

        CFStringRef cfroot = CFStringCreateWithFileSystemRepresentation(nullptr, spec.root.c_str());
        if (!cfroot) return std::unexpected(Error{.code = ErrorCode::InvalidPath, .path = spec.root, .watch = spec.id});
        const void* values[] = {cfroot};
        CFArrayRef paths = CFArrayCreate(nullptr, values, 1, &kCFTypeArrayCallBacks);
        FSEventStreamContext ctx{0, s.get(), nullptr, nullptr, nullptr};
        const FSEventStreamCreateFlags flags = kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer |
                                               kFSEventStreamCreateFlagWatchRoot | kFSEventStreamCreateFlagUseCFTypes |
                                               kFSEventStreamCreateFlagUseExtendedData;
        // Small latency: we do our own debouncing; NoDefer delivers the first event of a burst at once.
        s->ref = FSEventStreamCreate(nullptr, &callback, &ctx, paths, kFSEventStreamEventIdSinceNow, 0.01, flags);
        CFRelease(paths);
        CFRelease(cfroot);
        if (!s->ref)
            return std::unexpected(Error{.code = ErrorCode::BackendFailure, .path = spec.root, .watch = spec.id, .detail = "FSEventStreamCreate"});
        if (const auto excluded = kernel_exclusions(spec); !excluded.empty()) {
            CFMutableArrayRef arr = CFArrayCreateMutable(nullptr, static_cast<CFIndex>(excluded.size()), &kCFTypeArrayCallBacks);
            for (const auto& p : excluded) {
                if (CFStringRef cf = CFStringCreateWithFileSystemRepresentation(nullptr, p.c_str())) {
                    CFArrayAppendValue(arr, cf);
                    CFRelease(cf);
                }
            }
            FSEventStreamSetExclusionPaths(s->ref, arr);  // best effort: filtering stays in the core
            CFRelease(arr);
        }
        FSEventStreamSetDispatchQueue(s->ref, queue_);
        if (!FSEventStreamStart(s->ref)) {
            FSEventStreamInvalidate(s->ref);
            FSEventStreamRelease(s->ref);
            return std::unexpected(Error{.code = ErrorCode::BackendFailure, .path = spec.root, .watch = spec.id, .detail = "FSEventStreamStart"});
        }
        state_->streams[spec.id] = std::move(s);
        return {};
    }

    dispatch_queue_t queue_;
    std::shared_ptr<State> state_;
};

}  // namespace

std::expected<std::unique_ptr<Backend>, Error> make_native_backend(Sink& sink, const WatcherOptions&) {
    return std::make_unique<FSEventsBackend>(sink);
}

}  // namespace dirwatch::detail

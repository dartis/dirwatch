// SPDX-License-Identifier: MIT
// macOS backend: one FSEvents stream per root with file-level events and extended data (inode
// numbers, macOS 10.13+), delivered on a private serial dispatch queue.
//
// FSEvents reports *flags accumulated per path*, not discrete operations, so each event is
// interpreted against the current filesystem state:
//   * renames arrive as two ItemRenamed events sharing an inode; whichever path still exists is
//     the destination. An unpaired half means the entry moved in or out of the watched tree.
//   * ItemCreated can be "sticky" (still set on later events for the same path). A path is only
//     reported Created once, and only if its birth time is after the stream started.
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

bool born_after(const fs::path& p, const timespec& t) {
    struct stat st {};
    if (::lstat(p.c_str(), &st) != 0) return false;
    const timespec& b = st.st_birthtimespec;
    return b.tv_sec > t.tv_sec || (b.tv_sec == t.tv_sec && b.tv_nsec >= t.tv_nsec);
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

    const EntryType type = type_from_flags(f);
    const bool exists = exists_nofollow(p);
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
            born_after(to, s.started))
            out.push_back(ev(s, Action::Created, type, from));
        out.push_back(ev(s, Action::Renamed, type, to, from));
        s.seen.erase(from.native());
        remember(s, to);
        return;
    }

    if (!exists) {
        if (created) out.push_back(ev(s, Action::Created, type, p));  // transient; coalescer cancels the pair
        if (created || (f & kFSEventStreamEventFlagItemRemoved)) out.push_back(ev(s, Action::Deleted, type, p));
        s.seen.erase(p.native());
        return;
    }

    const bool is_new = created && born_after(p, s.started);
    if (is_new) {
        out.push_back(ev(s, Action::Created, type, p));
        remember(s, p);
    } else if ((f & kFSEventStreamEventFlagItemRemoved) && (f & kFSEventStreamEventFlagItemCreated)) {
        out.push_back(ev(s, Action::Modified, type, p));  // removed and re-created: replaced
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

// SPDX-License-Identifier: MIT
#include "coalescer.hpp"

namespace dirwatch::detail {

Action Coalescer::classify_rename(const std::filesystem::path& from, const std::filesystem::path& to) {
    return from.parent_path() == to.parent_path() ? Action::Renamed : Action::Moved;
}

void Coalescer::add(Event ev, Clock::time_point now) {
    if (debounce_.count() <= 0) {
        q_.push_back({std::move(ev), now, now});
        return;
    }
    if (ev.action == Action::Renamed || ev.action == Action::Moved)
        add_rename(std::move(ev), now);
    else
        add_simple(std::move(ev), now);
}

void Coalescer::add_simple(Event ev, Clock::time_point now) {
    // Renamed(a->b) followed by Deleted(b): report Deleted(a).
    if (ev.action == Action::Deleted) {
        if (auto r = renamed_to_.find(key(ev.watch, ev.path)); r != renamed_to_.end()) {
            Iter it = r->second;
            renamed_to_.erase(r);
            it->ev.action = Action::Deleted;
            it->ev.path = std::move(it->ev.old_path);
            it->ev.old_path.clear();
            if (ev.type != EntryType::Unknown) it->ev.type = ev.type;
            it->last = now;
            // Only becomes the merge target for the old path if nothing newer happened there.
            simple_.try_emplace(key(it->ev.watch, it->ev.path), it);
            return;
        }
    }

    const Key k = key(ev.watch, ev.path);
    auto found = simple_.find(k);
    if (found == simple_.end()) {
        q_.push_back({std::move(ev), now, now});
        simple_.emplace(k, std::prev(q_.end()));
        return;
    }

    Iter it = found->second;
    Event& cur = it->ev;
    const Action a = cur.action, b = ev.action;
    if (a == Action::Created && b == Action::Deleted) {  // transient entry: never existed for the user
        erase(it);
        return;
    }
    if (a == Action::Created)
        cur.action = Action::Created;  // Created + Modified/Created
    else if (a == Action::Modified)
        cur.action = (b == Action::Deleted) ? Action::Deleted : Action::Modified;
    else  // a == Deleted
        cur.action = (b == Action::Deleted) ? Action::Deleted : Action::Modified;  // replaced
    if (ev.type != EntryType::Unknown) cur.type = ev.type;
    it->last = now;
}

void Coalescer::add_rename(Event ev, Clock::time_point now) {
    const Key from = key(ev.watch, ev.old_path);
    const Key to = key(ev.watch, ev.path);

    // Created(a) + Renamed(a->b) -> Created(b)
    if (auto s = simple_.find(from); s != simple_.end() && s->second->ev.action == Action::Created) {
        Event created = std::move(s->second->ev);
        erase(s->second);
        created.path = std::move(ev.path);
        if (ev.type != EntryType::Unknown) created.type = ev.type;
        add_simple(std::move(created), now);
        return;
    }

    // Renamed(x->a) + Renamed(a->b) -> Renamed/Moved(x->b), or nothing if b == x.
    if (auto r = renamed_to_.find(from); r != renamed_to_.end()) {
        Iter it = r->second;
        renamed_to_.erase(r);
        if (it->ev.old_path == ev.path) {
            erase(it);
            return;
        }
        it->ev.path = std::move(ev.path);
        it->ev.action = classify_rename(it->ev.old_path, it->ev.path);
        if (ev.type != EntryType::Unknown) it->ev.type = ev.type;
        it->last = now;
        simple_.erase(to);
        renamed_to_[to] = it;
        return;
    }

    // Plain rename. Earlier simple events on either path stay before it in the queue but can no
    // longer absorb later events, which describe a different file.
    simple_.erase(from);
    simple_.erase(to);
    if (auto r = renamed_to_.find(to); r != renamed_to_.end()) renamed_to_.erase(r);
    q_.push_back({std::move(ev), now, now});
    renamed_to_[to] = std::prev(q_.end());
}

void Coalescer::unmap(Iter it) {
    const Event& e = it->ev;
    if (auto s = simple_.find(key(e.watch, e.path)); s != simple_.end() && s->second == it) simple_.erase(s);
    if (auto r = renamed_to_.find(key(e.watch, e.path)); r != renamed_to_.end() && r->second == it) renamed_to_.erase(r);
}

void Coalescer::erase(Iter it) {
    unmap(it);
    q_.erase(it);
}

std::vector<Event> Coalescer::take_ready(Clock::time_point now) {
    std::vector<Event> out;
    while (!q_.empty()) {
        Entry& e = q_.front();
        const bool ready = debounce_.count() <= 0 || now - e.last >= debounce_ || now - e.first >= max_latency_;
        if (!ready) break;
        unmap(q_.begin());
        out.push_back(std::move(e.ev));
        q_.pop_front();
    }
    return out;
}

std::optional<Coalescer::Clock::time_point> Coalescer::next_deadline() const {
    if (q_.empty()) return std::nullopt;
    const Entry& e = q_.front();
    if (debounce_.count() <= 0) return e.first;
    return std::min(e.last + debounce_, e.first + max_latency_);
}

void Coalescer::drop_watch(WatchId id) {
    for (auto it = q_.begin(); it != q_.end();) {
        auto next = std::next(it);
        if (it->ev.watch == id) erase(it);
        it = next;
    }
}

}  // namespace dirwatch::detail

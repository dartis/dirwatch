// SPDX-License-Identifier: MIT
#include "coalescer.hpp"

namespace dirwatch::detail {

Action Coalescer::classify_rename(const std::filesystem::path& from, const std::filesystem::path& to) {
    return from.parent_path() == to.parent_path() ? Action::Renamed : Action::Moved;
}

void Coalescer::configure_watch(WatchId id, std::optional<std::chrono::milliseconds> debounce, bool fold_case) {
    WatchQueue& wq = queues_[id];
    wq.debounce = debounce.value_or(debounce_);
    wq.max_latency = std::max(max_latency_, wq.debounce);
    wq.fold_case = fold_case;
    wq.configured = true;
}

Coalescer::WatchQueue& Coalescer::queue(WatchId id) {
    auto [it, fresh] = queues_.try_emplace(id);
    if (fresh) {
        it->second.debounce = debounce_;
        it->second.max_latency = std::max(max_latency_, debounce_);
    }
    return it->second;
}

Coalescer::Key Coalescer::key(WatchId w, const std::filesystem::path& p) const {
    Key k{w, p.native()};
    if (auto it = queues_.find(w); it != queues_.end() && it->second.fold_case)
        for (auto& c : k.path)
            if (c >= 'A' && c <= 'Z') c = static_cast<std::filesystem::path::value_type>(c - 'A' + 'a');
    return k;
}

Coalescer::Iter Coalescer::push(WatchQueue& wq, Event ev, Clock::time_point now) {
    wq.q.push_back({std::move(ev), now, now, next_seq_++});
    ++size_;
    return std::prev(wq.q.end());
}

bool Coalescer::ready(const WatchQueue& wq, const Entry& e, Clock::time_point now) const noexcept {
    return wq.debounce.count() <= 0 || now - e.last >= wq.debounce || now - e.first >= wq.max_latency;
}

void Coalescer::add(Event ev, Clock::time_point now) {
    WatchQueue& wq = queue(ev.watch);
    if (wq.debounce.count() <= 0) {
        push(wq, std::move(ev), now);
        return;
    }
    if (ev.action == Action::Settled) {
        // Never merged. Later events for the path happened after it, so they must not fold into an
        // entry queued before it.
        simple_.erase(key(ev.watch, ev.path));
        push(wq, std::move(ev), now);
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
        WatchQueue& wq = queue(ev.watch);
        simple_.emplace(k, push(wq, std::move(ev), now));
        return;
    }

    Iter it = found->second;
    Event& cur = it->ev;
    const Action a = cur.action, b = ev.action;
    if (a == Action::Created && b == Action::Deleted) {  // transient entry: never existed for the user
        erase(it);
        return;
    }
    if (a == Action::Deleted && b == Action::Created && cur.type != EntryType::Unknown &&
        ev.type != EntryType::Unknown && cur.type != ev.type) {
        // Replaced by a different kind of entry (file -> directory): "modified" would be wrong.
        // Keep the Deleted where it is and queue the Created after it.
        found->second = push(queue(ev.watch), std::move(ev), now);
        return;
    }
    if (a == Action::Created)
        cur.action = Action::Created;  // Created + Modified/Created
    else if (a == Action::Modified)
        cur.action = (b == Action::Deleted) ? Action::Deleted : Action::Modified;
    else  // a == Deleted
        cur.action = (b == Action::Deleted) ? Action::Deleted : Action::Modified;  // replaced
    if (ev.type != EntryType::Unknown) cur.type = ev.type;
    cur.scanned = cur.scanned && ev.scanned;
    it->last = now;
}

void Coalescer::add_rename(Event ev, Clock::time_point now) {
    const Key from = key(ev.watch, ev.old_path);
    const Key to = key(ev.watch, ev.path);

    // Created(a) + Renamed(a->b) -> Created(b)
    if (auto s = simple_.find(from); s != simple_.end() && s->second->ev.action == Action::Created) {
        const Iter it = s->second;
        simple_.erase(s);
        // `a` never existed for the user, so neither did anything inside it: pending events for
        // entries below a directory created in this window now describe entries below `b`.
        rebase(ev.watch, ev.old_path, ev.path);
        if (!simple_.contains(to) && !renamed_to_.contains(to)) {
            // Keep the Created in its original slot so it still precedes its children's events.
            it->ev.path = std::move(ev.path);
            if (ev.type != EntryType::Unknown) it->ev.type = ev.type;
            it->last = now;
            simple_.emplace(to, it);
            return;
        }
        // Something is pending for `b` already (e.g. it was deleted and is now replaced): merge.
        unmap(it);
        Event created = std::move(it->ev);
        queues_.at(created.watch).q.erase(it);
        --size_;
        created.path = std::move(ev.path);
        if (ev.type != EntryType::Unknown) created.type = ev.type;
        add_simple(std::move(created), now);
        return;
    }

    // Renamed(x->a) + Renamed(a->b) -> Renamed/Moved(x->b), or nothing if b == x.
    if (auto r = renamed_to_.find(from); r != renamed_to_.end()) {
        Iter it = r->second;
        renamed_to_.erase(r);
        if (key(ev.watch, it->ev.old_path) == to) {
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
    const WatchId w = ev.watch;
    renamed_to_[to] = push(queue(w), std::move(ev), now);
}

void Coalescer::rebase(WatchId watch, const std::filesystem::path& from, const std::filesystem::path& to) {
    using string_type = std::filesystem::path::string_type;
    auto qit = queues_.find(watch);
    if (qit == queues_.end()) return;
    const string_type& f = from.native();
    auto move_under = [&](std::filesystem::path& p) {
        const string_type& s = p.native();
        if (s.size() <= f.size() || s.compare(0, f.size(), f) != 0) return;
        const auto sep = s[f.size()];
        if (sep != '/' && sep != std::filesystem::path::preferred_separator) return;
        p = std::filesystem::path(to.native() + s.substr(f.size()));
    };
    for (auto it = qit->second.q.begin(); it != qit->second.q.end(); ++it) {
        const Key old_key = key(watch, it->ev.path);
        bool was_simple = false, was_renamed = false;
        if (auto m = simple_.find(old_key); m != simple_.end() && m->second == it) {
            simple_.erase(m);
            was_simple = true;
        }
        if (auto m = renamed_to_.find(old_key); m != renamed_to_.end() && m->second == it) {
            renamed_to_.erase(m);
            was_renamed = true;
        }
        move_under(it->ev.path);
        move_under(it->ev.old_path);
        if (was_simple) simple_[key(watch, it->ev.path)] = it;
        if (was_renamed) renamed_to_[key(watch, it->ev.path)] = it;
    }
}

void Coalescer::unmap(Iter it) {
    const Event& e = it->ev;
    const Key k = key(e.watch, e.path);
    if (auto s = simple_.find(k); s != simple_.end() && s->second == it) simple_.erase(s);
    if (auto r = renamed_to_.find(k); r != renamed_to_.end() && r->second == it) renamed_to_.erase(r);
}

void Coalescer::erase(Iter it) {
    unmap(it);
    queues_.at(it->ev.watch).q.erase(it);
    --size_;
}

std::vector<Event> Coalescer::take_ready(Clock::time_point now) {
    std::vector<std::pair<std::uint64_t, Event>> ready_events;
    for (auto qit = queues_.begin(); qit != queues_.end();) {
        WatchQueue& wq = qit->second;
        while (!wq.q.empty() && ready(wq, wq.q.front(), now)) {
            unmap(wq.q.begin());
            ready_events.emplace_back(wq.q.front().seq, std::move(wq.q.front().ev));
            wq.q.pop_front();
            --size_;
        }
        if (wq.q.empty() && !wq.configured) qit = queues_.erase(qit);
        else ++qit;
    }
    std::ranges::sort(ready_events, {}, &std::pair<std::uint64_t, Event>::first);
    std::vector<Event> out;
    out.reserve(ready_events.size());
    for (auto& [_, e] : ready_events) out.push_back(std::move(e));
    return out;
}

std::optional<Coalescer::Clock::time_point> Coalescer::next_deadline() const {
    std::optional<Clock::time_point> best;
    for (const auto& [_, wq] : queues_) {
        if (wq.q.empty()) continue;
        const Entry& e = wq.q.front();
        const auto t = wq.debounce.count() <= 0 ? e.first : std::min(e.last + wq.debounce, e.first + wq.max_latency);
        if (!best || t < *best) best = t;
    }
    return best;
}

void Coalescer::drop_watch(WatchId id) {
    auto qit = queues_.find(id);
    if (qit == queues_.end()) return;
    for (auto it = qit->second.q.begin(); it != qit->second.q.end(); ++it) unmap(it);
    size_ -= qit->second.q.size();
    queues_.erase(qit);
}

}  // namespace dirwatch::detail

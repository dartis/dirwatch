// SPDX-License-Identifier: MIT
#include "backend.hpp"

#include <utility>

namespace dirwatch::detail {

EntryType entry_type(const fs::path& p) noexcept {
    std::error_code ec;
    const auto st = fs::symlink_status(p, ec);
    if (ec) return EntryType::Unknown;
    switch (st.type()) {
        case fs::file_type::regular:   return EntryType::File;
        case fs::file_type::directory: return EntryType::Directory;
        case fs::file_type::symlink:   return EntryType::Symlink;
        case fs::file_type::not_found:
        case fs::file_type::none:      return EntryType::Unknown;
        default:                       return EntryType::Other;
    }
}

bool exists_nofollow(const fs::path& p) noexcept {
    std::error_code ec;
    return fs::exists(fs::symlink_status(p, ec));
}

std::optional<std::string> relative_utf8(const fs::path& p, const fs::path& root) {
    // Component-wise prefix test; cheaper and stricter than lexically_relative().
    auto pi = p.begin();
    for (auto ri = root.begin(); ri != root.end(); ++ri, ++pi) {
        if (ri->empty()) { --pi; continue; }  // trailing separator on root yields an empty element
        if (pi == p.end() || *pi != *ri) return std::nullopt;
    }
    std::string rel;
    for (; pi != p.end(); ++pi) {
        if (pi->empty()) continue;
        if (!rel.empty()) rel += '/';
        rel += to_utf8(*pi);
    }
    if (rel.empty()) return std::nullopt;  // p == root
    return rel;
}

bool RootSpec::wants_directory(const fs::path& dir) const {
    if (dir == root) return true;
    if (!options.recursive) return false;
    const auto rel = relative_utf8(dir, root);
    return rel && !exclude.matches_self_or_ancestor(*rel, true);
}

bool RootSpec::in_scope(const fs::path& p, bool is_dir) const {
    const auto rel = relative_utf8(p, root);
    if (!rel) return false;
    if (!options.recursive && rel->find('/') != std::string::npos) return false;
    return !exclude.matches_self_or_ancestor(*rel, is_dir);
}

bool walk_tree(const fs::path& dir, const std::function<bool(const fs::directory_entry&)>& visit, bool* vanished) {
    if (vanished) *vanished = false;
    std::vector<fs::path> stack{dir};
    bool is_root = true;
    while (!stack.empty()) {
        const fs::path d = std::move(stack.back());
        stack.pop_back();
        std::error_code ec;
        fs::directory_iterator it(d, fs::directory_options::skip_permission_denied, ec);
        if (ec) {
            if (is_root) return false;
            if (vanished && (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory)) *vanished = true;
            continue;  // vanished or unreadable since its parent was listed: skip just this one
        }
        is_root = false;
        // An error while reading ends this directory's listing (the iterator becomes end) but
        // never the walk.
        for (const fs::directory_iterator end; it != end; it.increment(ec)) {
            const fs::directory_entry& de = *it;
            std::error_code sec;
            const bool is_dir = de.is_directory(sec) && !de.is_symlink(sec);
            if (visit(de) && is_dir) stack.push_back(de.path());
        }
    }
    return true;
}

void synthesize_children(const RootSpec& spec, const fs::path& dir, std::vector<RawEvent>& out) {
    if (!spec.options.scan_new_directories || !spec.options.recursive) return;
    // Depth-first with each directory reported before it is descended into: a parent's Created
    // always precedes its children's.
    walk_tree(dir, [&](const fs::directory_entry& de) {
        const fs::path& p = de.path();
        const auto rel = relative_utf8(p, spec.root);
        std::error_code ec;
        if (rel && spec.exclude.matches_self_or_ancestor(*rel, de.is_directory(ec) && !de.is_symlink(ec))) return false;
        RawEvent ev;
        ev.action = Action::Created;
        ev.type = entry_type(p);
        ev.path = p;
        ev.source = spec.id;
        out.push_back(std::move(ev));
        return true;
    });
}

void scan_existing(const RootSpec& spec, const std::function<void(std::vector<RawEvent>&&)>& emit) {
    constexpr std::size_t kChunk = 1024;
    std::vector<RawEvent> out;
    walk_tree(spec.root, [&](const fs::directory_entry& de) {
        std::error_code ec;
        const bool is_dir = de.is_directory(ec) && !de.is_symlink(ec);
        if (!spec.in_scope(de.path(), is_dir)) return false;
        RawEvent ev;
        ev.action = Action::Created;
        ev.type = entry_type(de.path());
        ev.path = de.path();
        ev.source = spec.id;
        ev.scanned = true;
        out.push_back(std::move(ev));
        if (out.size() >= kChunk) emit(std::exchange(out, {}));
        return spec.options.recursive;
    });
    if (!out.empty()) emit(std::move(out));
}

void synthesize_if_newly_visible(const RootSpec& spec, const fs::path& from, const fs::path& to,
                                 std::vector<RawEvent>& out) {
    if (!spec.in_scope(from, true) && spec.in_scope(to, true) && spec.wants_directory(to)) synthesize_children(spec, to, out);
}

#if defined(_WIN32)
std::wstring win_long_path(const fs::path& p) {
    constexpr std::size_t kMaxPath = 260;  // MAX_PATH
    const std::wstring& s = p.native();
    if (s.size() < kMaxPath - 12 || s.starts_with(LR"(\\?\)")) return s;
    if (s.starts_with(LR"(\\)")) return LR"(\\?\UNC\)" + s.substr(2);
    return LR"(\\?\)" + s;
}
#endif

ErrorCode classify(std::error_code ec) noexcept {
    if (ec == std::errc::no_such_file_or_directory) return ErrorCode::InvalidPath;
    if (ec == std::errc::permission_denied || ec == std::errc::operation_not_permitted) return ErrorCode::AccessDenied;
    if (ec == std::errc::not_a_directory) return ErrorCode::NotADirectory;
    if (ec == std::errc::no_space_on_device || ec == std::errc::too_many_files_open ||
        ec == std::errc::too_many_files_open_in_system || ec == std::errc::not_enough_memory)
        return ErrorCode::ResourceLimit;
    if (ec == std::errc::not_supported || ec == std::errc::function_not_supported) return ErrorCode::Unsupported;
    return ErrorCode::BackendFailure;
}

}  // namespace dirwatch::detail

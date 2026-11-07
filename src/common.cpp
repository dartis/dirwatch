// SPDX-License-Identifier: MIT
#include "backend.hpp"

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
    return rel && !exclude.matches_self_or_ancestor(*rel);
}

void synthesize_children(const RootSpec& spec, const fs::path& dir, std::vector<RawEvent>& out) {
    if (!spec.options.scan_new_directories || !spec.options.recursive) return;
    std::error_code ec;
    fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
    for (const fs::recursive_directory_iterator end; !ec && it != end; it.increment(ec)) {
        const fs::path& p = it->path();
        const auto rel = relative_utf8(p, spec.root);
        if (rel && spec.exclude.matches_self_or_ancestor(*rel)) {
            if (it->is_directory(ec)) it.disable_recursion_pending();
            ec.clear();
            continue;
        }
        RawEvent ev;
        ev.action = Action::Created;
        ev.type = entry_type(p);
        ev.path = p;
        ev.source = spec.id;
        out.push_back(std::move(ev));
    }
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

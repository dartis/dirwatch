// SPDX-License-Identifier: MIT
#include <dirwatch/glob.hpp>

#include <cstddef>
#include <ranges>

namespace dirwatch {
namespace {

constexpr char fold(char c, bool icase) noexcept {
    return (icase && c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

/// Match one pattern token at p[i] against character c. On success `next` is the index
/// just past the token.
bool token_matches(std::string_view p, std::size_t i, char c, bool icase, std::size_t& next) {
    const char pc = p[i];
    if (pc == '?') { next = i + 1; return true; }
    if (pc == '\\' && i + 1 < p.size()) { next = i + 2; return fold(p[i + 1], icase) == fold(c, icase); }
    if (pc == '[') {
        std::size_t j = i + 1;
        bool negate = false;
        if (j < p.size() && (p[j] == '!' || p[j] == '^')) { negate = true; ++j; }
        bool matched = false;
        bool first = true;
        const char fc = fold(c, icase);
        while (j < p.size() && (p[j] != ']' || first)) {
            first = false;
            char lo = p[j];
            if (lo == '\\' && j + 1 < p.size()) lo = p[++j];
            char hi = lo;
            if (j + 2 < p.size() && p[j + 1] == '-' && p[j + 2] != ']') {
                hi = p[j + 2];
                if (hi == '\\' && j + 3 < p.size()) { hi = p[j + 3]; ++j; }
                j += 2;
            }
            ++j;
            const char flo = fold(lo, icase), fhi = fold(hi, icase);
            if ((fc >= flo && fc <= fhi) || (c >= lo && c <= hi)) matched = true;
        }
        if (j < p.size()) {  // found closing ']'
            next = j + 1;
            return matched != negate;
        }
        // Unterminated class: treat '[' as a literal.
    }
    next = i + 1;
    return fold(pc, icase) == fold(c, icase);
}

/// Wildcard match within one path segment ('*' never crosses '/'). Iterative with
/// single-star backtracking: O(|p|*|s|) worst case.
bool segment_match(std::string_view p, std::string_view s, bool icase) {
    std::size_t pi = 0, si = 0;
    std::size_t star_p = std::string_view::npos, star_s = 0;
    while (si < s.size()) {
        if (pi < p.size()) {
            if (p[pi] == '*') { star_p = ++pi; star_s = si; continue; }
            std::size_t next = 0;
            if (token_matches(p, pi, s[si], icase, next)) { pi = next; ++si; continue; }
        }
        if (star_p != std::string_view::npos) { pi = star_p; si = ++star_s; continue; }
        return false;
    }
    while (pi < p.size() && p[pi] == '*') ++pi;
    return pi == p.size();
}

std::vector<std::string_view> split(std::string_view s) {
    std::vector<std::string_view> out;
    for (auto part : s | std::views::split('/')) {
        std::string_view v(part.begin(), part.end());
        if (!v.empty() && v != ".") out.push_back(v);
    }
    return out;
}

bool match_segments(const std::vector<std::string>& pat, std::size_t i,
                    const std::vector<std::string_view>& path, std::size_t j, bool icase) {
    while (i < pat.size()) {
        if (pat[i] == "**") {
            // Collapse consecutive "**".
            while (i + 1 < pat.size() && pat[i + 1] == "**") ++i;
            if (i + 1 == pat.size()) return true;  // trailing ** matches everything below
            for (std::size_t k = j; k <= path.size(); ++k)
                if (match_segments(pat, i + 1, path, k, icase)) return true;
            return false;
        }
        if (j == path.size() || !segment_match(pat[i], path[j], icase)) return false;
        ++i;
        ++j;
    }
    return j == path.size();
}

}  // namespace

Glob::Glob(std::string_view pattern, bool case_insensitive) : pattern_(pattern), icase_(case_insensitive) {
    std::string_view p = pattern;
    bool anchored = false;
    if (p.starts_with("./")) { p.remove_prefix(2); anchored = true; }
    else if (p.starts_with('/')) { p.remove_prefix(1); anchored = true; }
    while (p.ends_with('/')) p.remove_suffix(1);
    basename_only_ = !anchored && p.find('/') == std::string_view::npos;
    for (auto seg : split(p)) segments_.emplace_back(seg);
}

bool Glob::match(std::string_view relative_path) const {
    if (segments_.empty()) return false;
    const auto parts = split(relative_path);
    if (parts.empty()) return false;
    if (basename_only_) return segment_match(segments_.front(), parts.back(), icase_);
    return match_segments(segments_, 0, parts, 0, icase_);
}

GlobSet::GlobSet(const std::vector<std::string>& patterns, bool case_insensitive) {
    globs_.reserve(patterns.size());
    for (const auto& p : patterns) globs_.emplace_back(p, case_insensitive);
}

bool GlobSet::matches(std::string_view relative_path) const {
    for (const auto& g : globs_)
        if (g.match(relative_path)) return true;
    return false;
}

bool GlobSet::matches_self_or_ancestor(std::string_view relative_path) const {
    if (globs_.empty()) return false;
    // Check "a", "a/b", "a/b/c" for "a/b/c".
    for (std::size_t pos = 0;;) {
        const std::size_t slash = relative_path.find('/', pos);
        if (matches(relative_path.substr(0, slash))) return true;
        if (slash == std::string_view::npos) return false;
        pos = slash + 1;
    }
}

}  // namespace dirwatch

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

/// Index just past the character class starting at p[i] == '[', or npos if unterminated.
std::size_t class_end(std::string_view p, std::size_t i) {
    std::size_t j = i + 1;
    if (j < p.size() && (p[j] == '!' || p[j] == '^')) ++j;
    if (j < p.size() && p[j] == ']') ++j;  // a leading ']' is a member
    for (; j < p.size(); ++j) {
        if (p[j] == '\\') { ++j; continue; }
        if (p[j] == ']') return j + 1;
    }
    return std::string_view::npos;
}

/// "a{b,c{d,e}}f" -> {"abf", "acdf", "acef"}. Braces without a top-level comma, unmatched braces,
/// escaped braces and braces inside [...] are literal. Capped to keep hostile patterns cheap.
std::vector<std::string> expand_braces(std::string_view p) {
    constexpr std::size_t kMaxAlternatives = 256;
    for (std::size_t i = 0; i < p.size(); ++i) {
        const char c = p[i];
        if (c == '\\') { ++i; continue; }
        if (c == '[') {
            if (const auto e = class_end(p, i); e != std::string_view::npos) i = e - 1;
            continue;
        }
        if (c != '{') continue;
        // Find the matching '}' and the top-level commas.
        std::vector<std::size_t> commas;
        std::size_t depth = 0, close = std::string_view::npos;
        for (std::size_t j = i + 1; j < p.size() && close == std::string_view::npos; ++j) {
            const char d = p[j];
            if (d == '\\') { ++j; continue; }
            if (d == '[') {
                if (const auto e = class_end(p, j); e != std::string_view::npos) j = e - 1;
                continue;
            }
            if (d == '{') ++depth;
            else if (d == '}') {
                if (depth == 0) close = j;
                else --depth;
            } else if (d == ',' && depth == 0) {
                commas.push_back(j);
            }
        }
        if (close == std::string_view::npos) break;  // unmatched: the rest is literal
        if (commas.empty()) continue;                 // "{x}" is literal
        const std::string_view prefix = p.substr(0, i), suffix = p.substr(close + 1);
        std::vector<std::string> out;
        std::size_t start = i + 1;
        commas.push_back(close);
        for (const std::size_t end : commas) {
            std::string alt{prefix};
            alt += p.substr(start, end - start);
            alt += suffix;
            for (auto& e : expand_braces(alt)) {
                if (out.size() >= kMaxAlternatives) return out;
                out.push_back(std::move(e));
            }
            start = end + 1;
        }
        return out;
    }
    return {std::string(p)};
}

}  // namespace

Glob::Glob(std::string_view pattern, bool case_insensitive) : pattern_(pattern), icase_(case_insensitive) {
    std::string_view p = pattern;
    if (p.ends_with('/') && !(p.size() >= 2 && p[p.size() - 2] == '\\')) {
        dir_only_ = true;
        while (p.ends_with('/')) p.remove_suffix(1);
    }
    for (const std::string& expanded : expand_braces(p)) {
        std::string_view e = expanded;
        Alternative alt;
        bool anchored = false;
        if (e.starts_with("./")) { e.remove_prefix(2); anchored = true; }
        else if (e.starts_with('/')) { e.remove_prefix(1); anchored = true; }
        while (e.ends_with('/')) e.remove_suffix(1);
        alt.basename_only = !anchored && e.find('/') == std::string_view::npos;
        for (auto seg : split(e)) alt.segments.emplace_back(seg);
        if (!alt.segments.empty()) alts_.push_back(std::move(alt));
    }
}

bool Glob::match(std::string_view relative_path, bool is_dir) const {
    if (alts_.empty() || (dir_only_ && !is_dir)) return false;
    const auto parts = split(relative_path);
    if (parts.empty()) return false;
    for (const Alternative& a : alts_) {
        if (a.basename_only ? segment_match(a.segments.front(), parts.back(), icase_)
                            : match_segments(a.segments, 0, parts, 0, icase_))
            return true;
    }
    return false;
}

GlobSet::GlobSet(const std::vector<std::string>& patterns, bool case_insensitive) {
    globs_.reserve(patterns.size());
    for (const auto& p : patterns) {
        const bool negated = p.starts_with('!');
        globs_.push_back({Glob(negated ? std::string_view(p).substr(1) : std::string_view(p), case_insensitive), negated});
    }
}

bool GlobSet::matches(std::string_view relative_path, bool is_dir) const {
    // Last matching pattern decides; walk backwards so the common case stops early.
    for (auto it = globs_.rbegin(); it != globs_.rend(); ++it)
        if (it->glob.match(relative_path, is_dir)) return !it->negated;
    return false;
}

bool GlobSet::matches_self_or_ancestor(std::string_view relative_path, bool is_dir) const {
    if (globs_.empty()) return false;
    // Check "a", "a/b" (directories), then "a/b/c" itself.
    for (std::size_t pos = 0;;) {
        const std::size_t slash = relative_path.find('/', pos);
        const bool self = slash == std::string_view::npos;
        if (matches(relative_path.substr(0, slash), self ? is_dir : true)) return true;
        if (self) return false;
        pos = slash + 1;
    }
}

}  // namespace dirwatch

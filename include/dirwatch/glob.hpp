// SPDX-License-Identifier: MIT
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace dirwatch {

/// A compiled glob pattern, matched against '/'-separated paths relative to a watch root.
///
///   *        any run of characters within one path segment
///   ?        any single character except '/'
///   [abc]    character class; ranges [a-z]; negation [!abc] or [^abc]
///   **       (a whole segment) zero or more segments: "src/**/*.cpp", "**/build"
///   {a,b}    alternatives (may nest and contain '/' and other wildcards): "*.{jpg,png}"
///   \x       escape: matches x literally
///
/// A pattern without '/' matches the entry's *name* at any depth ("*.txt" matches
/// "a/b/c.txt"); a pattern containing '/' must match the whole relative path.
/// A leading "./" or "/" anchors the pattern to the root. A trailing '/' matches directories
/// only ("logs/" matches the directory logs but not a file named logs).
class Glob {
public:
    explicit Glob(std::string_view pattern, bool case_insensitive = false);

    /// `is_dir`: whether the entry is a directory (only consulted by trailing-'/' patterns).
    [[nodiscard]] bool match(std::string_view relative_path, bool is_dir = false) const;
    [[nodiscard]] const std::string& pattern() const noexcept { return pattern_; }
    [[nodiscard]] bool directories_only() const noexcept { return dir_only_; }

private:
    struct Alternative {
        std::vector<std::string> segments;  // pattern split on '/'
        bool basename_only = false;
    };
    std::string pattern_;
    std::vector<Alternative> alts_;  // one per {a,b} expansion
    bool dir_only_ = false;
    bool icase_ = false;
};

/// Include/exclude sets built from glob strings.
///
/// A pattern starting with '!' negates: it un-matches paths that an earlier pattern matched, and
/// the last pattern that matches a path decides ({"*.log", "!keep.log"} matches every .log file
/// except keep.log). Use "\!" for a literal leading '!'. As in .gitignore, a negation cannot bring
/// back an entry whose parent directory is itself matched (see matches_self_or_ancestor()).
class GlobSet {
public:
    GlobSet() = default;
    GlobSet(const std::vector<std::string>& patterns, bool case_insensitive);

    [[nodiscard]] bool empty() const noexcept { return globs_.empty(); }
    /// True if the path itself is matched (last matching pattern is not a negation).
    [[nodiscard]] bool matches(std::string_view relative_path, bool is_dir = false) const;
    /// True if the path or one of its ancestor directories is matched
    /// (gitignore-like: excluding "build" excludes everything under build/).
    [[nodiscard]] bool matches_self_or_ancestor(std::string_view relative_path, bool is_dir = false) const;

private:
    struct Item {
        Glob glob;
        bool negated;
    };
    std::vector<Item> globs_;
};

}  // namespace dirwatch

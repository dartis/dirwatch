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
///   \x       escape: matches x literally
///
/// A pattern without '/' matches the entry's *name* at any depth ("*.txt" matches
/// "a/b/c.txt"); a pattern containing '/' must match the whole relative path.
/// A leading "./" or "/" anchors the pattern to the root.
class Glob {
public:
    explicit Glob(std::string_view pattern, bool case_insensitive = false);

    [[nodiscard]] bool match(std::string_view relative_path) const;
    [[nodiscard]] const std::string& pattern() const noexcept { return pattern_; }

private:
    std::string pattern_;
    std::vector<std::string> segments_;  // pattern split on '/'
    bool basename_only_ = false;
    bool icase_ = false;
};

/// Include/exclude sets built from glob strings.
class GlobSet {
public:
    GlobSet() = default;
    GlobSet(const std::vector<std::string>& patterns, bool case_insensitive);

    [[nodiscard]] bool empty() const noexcept { return globs_.empty(); }
    /// True if any pattern matches the path itself.
    [[nodiscard]] bool matches(std::string_view relative_path) const;
    /// True if any pattern matches the path or one of its ancestor directories
    /// (gitignore-like: excluding "build" excludes everything under build/).
    [[nodiscard]] bool matches_self_or_ancestor(std::string_view relative_path) const;

private:
    std::vector<Glob> globs_;
};

}  // namespace dirwatch

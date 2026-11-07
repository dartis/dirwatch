// SPDX-License-Identifier: MIT
#include "harness.hpp"

#include <dirwatch/glob.hpp>

using dirwatch::Glob;
using dirwatch::GlobSet;

TEST("glob: basename patterns match at any depth") {
    CHECK(Glob("*.txt").match("a.txt"));
    CHECK(Glob("*.txt").match("x/y/a.txt"));
    CHECK(!Glob("*.txt").match("a.txt/b"));
    CHECK(!Glob("*.txt").match("a.txt.bak"));
    CHECK(Glob("?.c").match("dir/a.c"));
    CHECK(!Glob("?.c").match("ab.c"));
}

TEST("glob: path patterns are anchored at the root") {
    CHECK(Glob("src/*.cpp").match("src/a.cpp"));
    CHECK(!Glob("src/*.cpp").match("lib/src/a.cpp"));
    CHECK(!Glob("src/*.cpp").match("src/x/a.cpp"));
    CHECK(Glob("./top.txt").match("top.txt"));
    CHECK(!Glob("./top.txt").match("sub/top.txt"));
    CHECK(Glob("/top.txt").match("top.txt"));
}

TEST("glob: double star spans segments") {
    CHECK(Glob("src/**/*.cpp").match("src/a.cpp"));
    CHECK(Glob("src/**/*.cpp").match("src/x/y/a.cpp"));
    CHECK(Glob("**/build").match("build"));
    CHECK(Glob("**/build").match("a/b/build"));
    CHECK(Glob("build/**").match("build/x/y"));
    CHECK(Glob("a/**/b/**/c").match("a/x/b/y/z/c"));
    CHECK(!Glob("a/**/b").match("a/x/c"));
}

TEST("glob: character classes and escapes") {
    CHECK(Glob("file[0-9].log").match("file7.log"));
    CHECK(!Glob("file[0-9].log").match("fileA.log"));
    CHECK(Glob("file[!0-9].log").match("fileA.log"));
    CHECK(Glob("file[^0-9].log").match("fileA.log"));
    CHECK(Glob("[]x]").match("]"));
    CHECK(Glob("a\\*b").match("a*b"));
    CHECK(!Glob("a\\*b").match("axb"));
    CHECK(Glob("[ab").match("[ab"));  // unterminated class is literal
}

TEST("glob: case insensitivity") {
    CHECK(!Glob("*.JPG").match("x.jpg"));
    CHECK(Glob("*.JPG", true).match("x.jpg"));
    CHECK(Glob("[A-C]*", true).match("beta"));
}

TEST("glob: star backtracking") {
    CHECK(Glob("*a*b*c").match("xxaxxbxxc"));
    CHECK(!Glob("*a*b*c").match("xxaxxcxxb"));
    CHECK(Glob("*").match("anything"));
    CHECK(Glob("a*").match("a"));
}

TEST("globset: ancestor matching excludes whole directories") {
    GlobSet ex({".git", "node_modules", "build/**"}, false);
    CHECK(ex.matches_self_or_ancestor(".git"));
    CHECK(ex.matches_self_or_ancestor(".git/objects/ab"));
    CHECK(ex.matches_self_or_ancestor("pkg/node_modules/x.js"));
    CHECK(ex.matches_self_or_ancestor("build/out.o"));
    CHECK(!ex.matches_self_or_ancestor("src/main.cpp"));
    CHECK(!ex.matches_self_or_ancestor("gitx"));
}

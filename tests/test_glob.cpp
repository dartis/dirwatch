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

TEST("glob: brace alternatives") {
    CHECK(Glob("*.{jpg,png}").match("a/b.png"));
    CHECK(Glob("*.{jpg,png}").match("b.jpg"));
    CHECK(!Glob("*.{jpg,png}").match("b.gif"));
    CHECK(Glob("{src,lib}/**/*.cpp").match("lib/x/a.cpp"));
    CHECK(!Glob("{src,lib}/**/*.cpp").match("test/a.cpp"));
    CHECK(Glob("a{b,c{d,e}}f").match("acef"));
    CHECK(Glob("a{b,c{d,e}}f").match("abf"));
    CHECK(!Glob("a{b,c{d,e}}f").match("acf"));
    CHECK(Glob("{x}").match("{x}"));        // no comma: literal
    CHECK(Glob("a{b").match("a{b"));        // unmatched: literal
    CHECK(Glob("\\{a,b\\}").match("{a,b}"));  // escaped: literal
    CHECK(Glob("[{]x").match("{x"));        // inside a class: literal
    CHECK(Glob("{a,}.txt").match(".txt"));  // empty alternative
}

TEST("glob: trailing slash matches directories only") {
    CHECK(Glob("logs/").match("logs", true));
    CHECK(!Glob("logs/").match("logs", false));
    CHECK(Glob("logs/").match("a/logs", true));
    CHECK(Glob("logs").match("logs", false));  // without the slash: anything
    GlobSet ex({"logs/"}, false);
    CHECK(ex.matches_self_or_ancestor("logs/today.txt"));        // ancestors are directories
    CHECK(!ex.matches_self_or_ancestor("logs", false));          // a file named logs
    CHECK(ex.matches_self_or_ancestor("logs", true));
}

TEST("globset: negation, last match wins") {
    GlobSet inc({"*.log", "!keep.log"}, false);
    CHECK(inc.matches("a.log"));
    CHECK(!inc.matches("keep.log"));
    CHECK(!inc.matches("x/keep.log"));
    CHECK(!inc.matches("a.txt"));
    GlobSet again({"*.log", "!keep.log", "keep.log"}, false);
    CHECK(again.matches("keep.log"));
    GlobSet ex({"build/*", "!build/keep.txt"}, false);
    CHECK(ex.matches_self_or_ancestor("build/out.o"));
    CHECK(!ex.matches_self_or_ancestor("build/keep.txt"));
    // As in .gitignore, an excluded directory cannot have entries brought back.
    GlobSet dir({"build", "!build/keep.txt"}, false);
    CHECK(dir.matches_self_or_ancestor("build/keep.txt"));
    CHECK(GlobSet({"\\!bang"}, false).matches("!bang"));
}

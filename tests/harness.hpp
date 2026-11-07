// SPDX-License-Identifier: MIT
// Minimal dependency-free test harness (keeps the library buildable on air-gapped machines).
#pragma once

#include <cstdio>
#include <exception>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace dwtest {

struct Case {
    const char* name;
    std::function<void()> fn;
};

inline std::vector<Case>& registry() {
    static std::vector<Case> r;
    return r;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) { registry().push_back({name, std::move(fn)}); }
};

struct Failure : std::exception {
    std::string msg;
    explicit Failure(std::string m) : msg(std::move(m)) {}
    const char* what() const noexcept override { return msg.c_str(); }
};

inline int& soft_failures() {
    static int n = 0;
    return n;
}

inline int run_all(int argc, char** argv) {
    int failed = 0, ran = 0;
    for (const auto& c : registry()) {
        bool selected = argc < 2;
        for (int i = 1; i < argc; ++i)
            if (std::string_view(c.name).find(argv[i]) != std::string_view::npos) selected = true;
        if (!selected) continue;
        ++ran;
        soft_failures() = 0;
        std::printf("[ RUN  ] %s\n", c.name);
        std::fflush(stdout);
        try {
            c.fn();
        } catch (const std::exception& e) {
            std::printf("  fatal: %s\n", e.what());
            ++soft_failures();
        }
        if (soft_failures()) {
            ++failed;
            std::printf("[ FAIL ] %s\n", c.name);
        } else {
            std::printf("[  OK  ] %s\n", c.name);
        }
    }
    std::printf("\n%d/%d passed\n", ran - failed, ran);
    return failed ? 1 : 0;
}

}  // namespace dwtest

#define DW_CAT2(a, b) a##b
#define DW_CAT(a, b) DW_CAT2(a, b)
#define DW_TEST_IMPL(name, fn)                                    \
    static void fn();                                             \
    static ::dwtest::Registrar DW_CAT(fn, _reg){name, &fn};       \
    static void fn()
#define TEST(name) DW_TEST_IMPL(name, DW_CAT(dw_test_, __COUNTER__))

#define CHECK(expr)                                                                   \
    do {                                                                              \
        if (!(expr)) {                                                                \
            std::printf("  %s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #expr);    \
            ++::dwtest::soft_failures();                                              \
        }                                                                             \
    } while (0)

#define REQUIRE(expr)                                                                 \
    do {                                                                              \
        if (!(expr))                                                                  \
            throw ::dwtest::Failure(std::string(__FILE__) + ":" + std::to_string(__LINE__) + ": REQUIRE(" #expr ")"); \
    } while (0)

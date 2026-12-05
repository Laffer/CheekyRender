#pragma once

#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace xrfb::test {

using TestFunction = void (*)();

struct TestCase {
    std::string name;
    TestFunction function{};
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

class Registrar {
public:
    Registrar(std::string name, const TestFunction function) {
        registry().push_back({std::move(name), function});
    }
};

inline void require(
    const bool condition,
    const std::string_view expression,
    const std::string_view file,
    const int line
) {
    if (!condition) {
        throw std::runtime_error(
            std::string{file} + ":" + std::to_string(line) +
            ": requirement failed: " + std::string{expression}
        );
    }
}

}  // namespace xrfb::test

#define XRFB_TEST(name)                                                   \
    static void name();                                                   \
    static ::xrfb::test::Registrar name##_registrar{#name, &name};        \
    static void name()

#define XRFB_REQUIRE(expression)                                          \
    ::xrfb::test::require(                                                \
        static_cast<bool>(expression),                                    \
        #expression,                                                      \
        __FILE__,                                                         \
        __LINE__                                                          \
    )


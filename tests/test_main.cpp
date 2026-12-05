#include "test_support.hpp"

#include <exception>
#include <iostream>

int main() {
    std::size_t failures{};
    for (const auto& test : xrfb::test::registry()) {
        try {
            test.function();
            std::cout << "[PASS] " << test.name << "\n";
        } catch (const std::exception& error) {
            ++failures;
            std::cerr << "[FAIL] " << test.name << ": "
                      << error.what() << "\n";
        } catch (...) {
            ++failures;
            std::cerr << "[FAIL] " << test.name
                      << ": unknown exception\n";
        }
    }

    std::cout << xrfb::test::registry().size() - failures
              << "/" << xrfb::test::registry().size()
              << " tests passed\n";
    return failures == 0U ? 0 : 1;
}


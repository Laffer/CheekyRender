#pragma once

#include "fh6_history_scanner.hpp"
#include <string_view>

namespace xrfb::fh6::optional_history_scan {
using history_scan::Image;

// Wildcard only relocation operands; packet offsets, opcodes and control flow
// remain part of the contract. Ambiguous matches never select the first hit.
struct Pattern {
    std::vector<int> bytes;
    explicit Pattern(const std::string_view text) {
        const auto digit = [](const char c) {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        for (std::size_t i{}; i < text.size();) {
            if (text[i] == ' ') { ++i; continue; }
            if (i + 1 >= text.size()) { bytes.clear(); return; }
            if (text[i] == '?' && text[i + 1] == '?') bytes.push_back(-1);
            else {
                const auto high = digit(text[i]), low = digit(text[i + 1]);
                if (high < 0 || low < 0) { bytes.clear(); return; }
                bytes.push_back(high * 16 + low);
            }
            i += 2;
        }
    }
    bool matches(const std::uint8_t* data, const std::size_t size) const noexcept {
        if (bytes.empty() || bytes.size() > size) return false;
        for (std::size_t i{}; i < bytes.size(); ++i)
            if (bytes[i] >= 0 && data[i] != bytes[i]) return false;
        return true;
    }
    bool at(const std::uintptr_t address) const {
        std::vector<std::uint8_t> actual(bytes.size());
        return !actual.empty() && history_scan::read(address, actual.data(), actual.size()) &&
            matches(actual.data(), actual.size());
    }
};

inline bool executable(const Image& img, const std::uintptr_t at, const std::size_t bytes = 1) noexcept {
    for (const auto& section : img.sections)
        if (section.executable && section.size >= bytes && at >= section.begin &&
            at - section.begin <= section.size - bytes) return true;
    return false;
}
inline bool storage(const Image& img, const std::uintptr_t at, const std::size_t bytes = 8) noexcept {
    for (const auto& section : img.sections)
        if (!section.executable && section.size >= bytes && at >= section.begin &&
            at - section.begin <= section.size - bytes) return true;
    return false;
}
inline std::optional<std::uintptr_t> relative(const Image& img, const std::uintptr_t instruction,
                                            const std::size_t operand, const std::size_t length) noexcept {
    const auto displacement = history_scan::get<std::int32_t>(instruction + operand);
    if (!displacement) return std::nullopt;
    const auto target = static_cast<std::uintptr_t>(static_cast<std::int64_t>(instruction + length) + *displacement);
    return history_scan::in_image(img, target) ? std::optional{target} : std::nullopt;
}
inline std::optional<std::uintptr_t> unique(const Image& img, const Pattern& pattern,
                                           const bool function_entry = false) {
    if (pattern.bytes.empty() || pattern.bytes.front() < 0) return std::nullopt;
    std::uintptr_t found{};
    bool ambiguous{};
    history_scan::scan(img, true, pattern.bytes.size(),
        [&](const history_scan::Section&, const std::uintptr_t at, const std::uint8_t* data, const std::size_t size) {
            if (data[0] != pattern.bytes.front() || !pattern.matches(data, size)) return true;
            if (function_entry) {
                const auto fn = history_scan::function_containing(img, at);
                if (!fn || img.base + fn->BeginAddress != at) return true;
            }
            if (found) { ambiguous = true; return false; }
            found = at;
            return true;
        });
    return found && !ambiguous ? std::optional{found} : std::nullopt;
}

template<std::size_t N>
std::optional<std::array<std::uintptr_t, N>> unique_many(const Image& img,
    const std::array<const Pattern*, N>& patterns, std::array<unsigned, N>& counts) {
    std::array<std::uintptr_t, N> found{};
    std::size_t minimum = SIZE_MAX, maximum{};
    for (const auto* pattern : patterns) {
        if (!pattern || pattern->bytes.empty() || pattern->bytes.front() < 0) return std::nullopt;
        minimum = (std::min)(minimum, pattern->bytes.size());
        maximum = (std::max)(maximum, pattern->bytes.size());
    }
    counts = {};
    history_scan::scan(img, true, minimum,
        [&](const history_scan::Section&, const std::uintptr_t at, const std::uint8_t* data, const std::size_t size) {
            for (std::size_t i{}; i < N; ++i) {
                if (counts[i] >= 2 || data[0] != patterns[i]->bytes.front() || !patterns[i]->matches(data, size)) continue;
                found[i] = at;
                ++counts[i];
            }
            return true;
        }, maximum);
    for (const auto count : counts) if (count != 1) return std::nullopt;
    return found;
}
} // namespace xrfb::fh6::optional_history_scan

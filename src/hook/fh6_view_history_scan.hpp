#pragma once

#include "fh6_history_scanner.hpp"
#include <array>
#include <cstdint>
#include <optional>

namespace xrfb::fh6::view_history_scan {

struct Addresses {
    std::uintptr_t sampler{}, publish{}, apply{}, render{}, setup{}, post{}, jitter{}, assign{};
    // publish / 3 apply / render / setup / post pointer slots
    std::array<std::uintptr_t, 7> slots{};
    // Validation-only locations retained so the log can audit every result.
    std::uintptr_t geometry_read{}, advance{}, geometry_writer{}, jitter_call{}, jitter_store{};
};

// Twenty independently reported locations; unchecked dependencies remain
// distinct from checked locations which failed uniqueness/validation.
struct Report {
    std::uint32_t found{}, checked{};
    void check(const unsigned bit, const bool valid) noexcept {
        checked |= 1U << bit;
        if (valid) found |= 1U << bit;
    }
};

inline bool post_render_contract(const history_scan::Image& img,
                                 const std::uintptr_t at) noexcept {
    constexpr std::array<std::uint8_t, 16> writer{
        0x48,0x8b,0x4e,0x38,0x48,0x85,0xc9,0x0f,0x84,0xb3,0x00,0x00,0x00,0x48,0x8b,0x11};
    std::array<std::uint8_t, writer.size()> actual{};
    return history_scan::in_image(img, at, 0x97 + writer.size()) &&
        history_scan::read(at + 0x97, actual.data(), actual.size()) && actual == writer;
}

// Find the final presentation-view table through the allocation/constructor
// path. Base/other derived tables share render/setup/PostRender and their
// ordering; those inherited methods alone cannot identify the active class.
inline std::optional<std::uintptr_t> presentation_table(const history_scan::Image& img,
    const std::uintptr_t cached_anchor = 0) {
    using namespace history_scan;
    constexpr std::array<std::uint8_t, 12> allocation{
        0xc6,0x87,0x52,0x44,0x00,0x00,0x01,0xb9,0xb0,0xdb,0x01,0x00};
    std::optional<std::uintptr_t> anchor;
    if (cached_anchor) {
        std::array<std::uint8_t, allocation.size()> actual{};
        if (!in_image(img,cached_anchor,actual.size()) ||
            !read(cached_anchor,actual.data(),actual.size()) || actual != allocation) return std::nullopt;
        anchor = cached_anchor;
    } else anchor = code(img, allocation);
    if (!anchor) return std::nullopt;
    const auto function = function_containing(img, *anchor);
    if (!function || function->EndAddress - function->BeginAddress > 0x1000)
        return std::nullopt;
    const auto begin = img.base + function->BeginAddress;
    std::vector<std::uint8_t> bytes(function->EndAddress - function->BeginAddress);
    if (!read(begin, bytes.data(), bytes.size())) return std::nullopt;
    constexpr std::array<std::uint8_t, 13> installation{
        0x48,0x89,0x03,0xc7,0x83,0xa0,0xdb,0x01,0x00,0x00,0x00,0x00,0x00};
    std::uintptr_t candidate{};
    for (std::size_t i{}; i + 7 + installation.size() <= bytes.size(); ++i) {
        if (bytes[i] != 0x48 || bytes[i+1] != 0x8d || bytes[i+2] != 0x05 ||
            std::memcmp(bytes.data() + i + 7, installation.data(), installation.size())) continue;
        std::int32_t displacement{};
        std::memcpy(&displacement, bytes.data() + i + 3, 4);
        const auto target = static_cast<std::uintptr_t>(
            static_cast<std::int64_t>(begin + i + 7) + displacement);
        if (begin + i <= *anchor || !in_image(img, target, 0x198)) continue;
        if (candidate) return std::nullopt;
        candidate = target;
    }
    return candidate ? std::optional<std::uintptr_t>{candidate} : std::nullopt;
}

// The assignment prologue is shared by unrelated functions. Resolve it from
// the two current/previous-camera copies in the verified application method,
// rather than requiring that short prologue to be globally unique.
inline std::optional<std::uintptr_t> camera_assignment(
    const history_scan::Image& img, const std::uintptr_t application) {
    using namespace history_scan;
    const auto entry = [&](const std::uintptr_t address) -> std::optional<RUNTIME_FUNCTION> {
        DWORD64 owner{};
        const auto metadata = RtlLookupFunctionEntry(address, &owner, nullptr);
        if (!metadata || owner != img.base) return std::nullopt;
        const auto function = get<RUNTIME_FUNCTION>(reinterpret_cast<std::uintptr_t>(metadata));
        if (!function || img.base + function->BeginAddress != address ||
            function->EndAddress <= function->BeginAddress ||
            !in_image(img, address, function->EndAddress - function->BeginAddress))
            return std::nullopt;
        return function;
    };
    const auto caller = entry(application);
    if (!caller || caller->EndAddress - caller->BeginAddress > 0x10000) return std::nullopt;
    std::vector<std::uint8_t> bytes(caller->EndAddress - caller->BeginAddress);
    if (!read(application, bytes.data(), bytes.size())) return std::nullopt;
    constexpr std::array<std::uint8_t, 64> prologue{
        0x48,0x89,0x5c,0x24,0x10,0x57,0x48,0x83,0xec,0x20,0x8b,0x02,0x48,0x8b,0xf9,0x89,
        0x01,0x8b,0x42,0x04,0x89,0x41,0x04,0x0f,0x10,0x42,0x10,0x0f,0x11,0x41,0x10,0x0f,
        0x10,0x42,0x20,0x0f,0x11,0x41,0x20,0x0f,0x10,0x42,0x30,0x0f,0x11,0x41,0x30,0x8b,
        0x42,0x40,0x89,0x41,0x40,0x8b,0x42,0x44,0x89,0x41,0x44,0x8b,0x42,0x48,0x89,0x41};
    std::uintptr_t candidate{};
    unsigned calls{};
    for (std::size_t i{}; i + 5 <= bytes.size(); ++i) {
        if (bytes[i] != 0xE8) continue;
        std::int32_t displacement{};
        std::memcpy(&displacement, bytes.data() + i + 1, 4);
        const auto target = static_cast<std::uintptr_t>(
            static_cast<std::int64_t>(application + i + 5) + displacement);
        if (!in_image(img, target, prologue.size())) continue;
        std::array<std::uint8_t, prologue.size()> actual{};
        if (!read(target, actual.data(), actual.size()) || actual != prologue || !entry(target))
            continue;
        if (candidate && candidate != target) return std::nullopt;
        candidate = target;
        ++calls;
        i += 4;
    }
    return candidate && calls == 2 ? std::optional<std::uintptr_t>{candidate} : std::nullopt;
}

// Fail closed on any missing/duplicate signature, changed native instruction
// contract or ambiguous vtable relationship. No hooks or writes during scan.
inline std::optional<Addresses> discover(HMODULE module, const char** failure = nullptr,
                                         Report* report = nullptr) {
    using namespace history_scan;
    if (report) *report = {};
    const auto checked = [&](const unsigned bit, const bool valid) {
        if (report) report->check(bit, valid);
    };
    const auto stage = [&](const char* message) { if (failure) *failure = message; };
    stage("invalid or unreadable PE image");
    const auto img = image(module);
    if (!img) return std::nullopt;
    constexpr std::array<std::uint8_t, 40> pub_sig{
        0x48,0x89,0x5c,0x24,0x18,0x48,0x89,0x6c,0x24,0x20,0x48,0x89,0x54,0x24,0x10,0x56,
        0x57,0x41,0x54,0x41,0x56,0x41,0x57,0x48,0x81,0xec,0xa0,0x00,0x00,0x00,0x45,0x8b,
        0xe0,0x48,0x8b,0xea,0x4c,0x8b,0xf1,0x48};
    constexpr std::array<std::uint8_t, 64> app_sig{
        0x48,0x89,0x5c,0x24,0x08,0x48,0x89,0x74,0x24,0x18,0x48,0x89,0x54,0x24,0x10,0x57,
        0x48,0x83,0xec,0x30,0x0f,0x29,0x74,0x24,0x20,0x48,0x8b,0xf2,0x48,0x8b,0x49,0x30,
        0x48,0x8b,0x01,0x41,0x8b,0xd0,0xff,0x90,0x50,0x04,0x00,0x00,0x48,0x8b,0xf8,0x0f,
        0x10,0xb0,0x80,0x07,0x00,0x00,0x48,0x8d,0x88,0x70,0x07,0x00,0x00,0x48,0x8d,0x90};
    constexpr std::array<std::uint8_t, 48> render_sig{
        0x48,0x8b,0xc4,0x55,0x53,0x56,0x57,0x41,0x54,0x41,0x55,0x41,0x56,0x41,0x57,0x48,
        0x8d,0xa8,0xd8,0xf9,0xff,0xff,0x48,0x81,0xec,0xe8,0x06,0x00,0x00,0x0f,0x29,0x70,
        0xa8,0x0f,0x29,0x78,0x98,0x44,0x0f,0x29,0x40,0x88,0x44,0x0f,0x29,0x88,0x78,0xff};
    constexpr std::array<std::uint8_t,16> jitter_sig{
        0x48,0x89,0x5c,0x24,0x08,0x57,0x48,0x83,0xec,0x20,0x33,0xc0,0x45,0x8b,0xd1,0x48};
    constexpr std::array<std::uint8_t, 48> setup_sig{
        0x48,0x8b,0xc4,0x48,0x89,0x58,0x18,0x4c,0x89,0x48,0x20,0x55,0x56,0x57,0x41,0x54,
        0x41,0x55,0x41,0x56,0x41,0x57,0x48,0x8d,0x68,0x88,0x48,0x81,0xec,0x40,0x01,0x00,
        0x00,0x0f,0x29,0x70,0xb8,0x49,0x8b,0xf1,0x4d,0x8b,0xf0,0x4c,0x8b,0xea,0x4c,0x8b};
    constexpr std::array<std::uint8_t, 39> post_sig{
        0x48,0x89,0x5c,0x24,0x10,0x48,0x89,0x74,0x24,0x18,0x48,0x89,0x7c,0x24,0x20,0x55,
        0x41,0x54,0x41,0x55,0x41,0x56,0x41,0x57,0x48,0x8d,0x6c,0x24,0xc9,0x48,0x81,0xec,
        0x90,0x00,0x00,0x00,0x48,0x8b,0xf1};
    constexpr std::array<std::uint8_t,16> geometry_read_sig{
        0x0f,0x10,0x86,0xa0,0x13,0x01,0x00,0x48,0x8d,0x9e,0x80,0x13,0x01,0x00,0x0f,0x11};
    constexpr std::array<std::uint8_t, 56> advance_sig{
        0x0f,0x10,0x81,0x60,0x02,0x00,0x00,0x0f,0x11,0x81,0xa0,0x02,0x00,0x00,0x0f,0x10,
        0x89,0x70,0x02,0x00,0x00,0x0f,0x11,0x89,0xb0,0x02,0x00,0x00,0x0f,0x10,0x81,0x80,
        0x02,0x00,0x00,0x0f,0x11,0x81,0xc0,0x02,0x00,0x00,0x0f,0x10,0x89,0x90,0x02,0x00,
        0x00,0x0f,0x11,0x89,0xd0,0x02,0x00,0x00};
    stage("entry-point/geometry/advance signature missing or ambiguous");
    std::size_t failed_signature{};
    std::array<std::uint8_t, 8> match_counts{};
    const auto functions = code_many(*img, std::array<Signature, 8>{
        Signature{pub_sig.data(),pub_sig.size()},
        Signature{app_sig.data(),app_sig.size()},
        Signature{render_sig.data(),render_sig.size()},
        Signature{jitter_sig.data(),jitter_sig.size()},
        Signature{setup_sig.data(),setup_sig.size()},
        Signature{post_sig.data(),post_sig.size(), &post_render_contract},
        Signature{geometry_read_sig.data(),geometry_read_sig.size()},
        Signature{advance_sig.data(),advance_sig.size()}}, &failed_signature, &match_counts);
    constexpr std::array<unsigned, 8> signature_bits{0,1,2,3,4,5,7,8};
    for (std::size_t i{}; i < signature_bits.size(); ++i)
        checked(signature_bits[i], match_counts[i] == 1);
    if (!functions) {
        constexpr std::array failures{
            "camera publication signature missing or ambiguous",
            "camera application signature missing or ambiguous",
            "presentation render signature missing or ambiguous",
            "jitter sampler function signature missing or ambiguous",
            "presentation setup signature missing or ambiguous",
            "PostRender signature missing or ambiguous",
            "geometry reader signature missing or ambiguous",
            "temporal advance signature missing or ambiguous"};
        if (failed_signature < failures.size()) stage(failures[failed_signature]);
        return std::nullopt;
    }
    const auto [pub, app, render, jitter, setup, post, geometry_read, advance] = *functions;
    stage("camera assignment CALL targets missing or ambiguous, or unwind function boundaries invalid");
    const auto assign = camera_assignment(*img, app);
    checked(6, assign.has_value());
    if (!assign) return std::nullopt;

    constexpr std::array<std::uint8_t, 16> geometry_writer{
        0x48,0x8b,0x4e,0x38,0x48,0x85,0xc9,0x0f,0x84,0xb3,0x00,0x00,0x00,0x48,0x8b,0x11};
    constexpr std::array<std::uint8_t, 7> jitter_store{
        0x0f,0x11,0x97,0x90,0x01,0x00,0x00};
    // Geometry writer is an interior block of the PostRender function.
    std::array<std::uint8_t, 16> bytes{};
    stage("PostRender geometry writer contract changed");
    const auto writer_valid = read(post + 0x97, bytes.data(), bytes.size()) && bytes == geometry_writer;
    checked(9, writer_valid);
    if (!writer_valid) return std::nullopt;

    // The jitter producer has to call our uniquely identified native sampler,
    // and store the result into its known shader input. Never use a stale
    // rel32 CALL opcode from the previous executable build.
    std::array<std::uintptr_t, 2> jitter_calls{};
    std::size_t jitter_call_count{};
    std::uintptr_t jitter_writer{};
    stage("jitter producer CALL/store missing, ambiguous or inconsistent");
    checked(10, false); checked(11, false);
    for (auto at = advance - img->base > 0x8000 ? advance - 0x8000 : img->base;
         at < advance && in_image(*img, at, 8); ++at) {
        std::array<std::uint8_t, 7> op{};
        if (!read(at, op.data(), op.size())) continue;
        if (std::memcmp(op.data(), jitter_store.data(), 7) == 0) {
            if (jitter_writer) return std::nullopt;
            jitter_writer = at;
        }
        if (op[0] != 0xE8) continue;
        std::int32_t displacement{};
        std::memcpy(&displacement, op.data() + 1, 4);
        if (static_cast<std::int64_t>(at + 5) + displacement == static_cast<std::int64_t>(jitter)) {
            if (jitter_call_count == jitter_calls.size()) return std::nullopt;
            jitter_calls[jitter_call_count++] = at;
        }
    }
    if (jitter_call_count != 2 || !jitter_writer || jitter_writer < jitter_calls[1] ||
        jitter_writer - jitter_calls[0] > 0x1000) return std::nullopt;
    const auto producer = function_containing(*img, jitter_writer);
    for (const auto at : jitter_calls) {
        const auto caller = function_containing(*img, at);
        if (!producer || !caller || producer->BeginAddress != caller->BeginAddress ||
            producer->EndAddress != caller->EndAddress) return std::nullopt;
    }
    checked(10, true); checked(11, true);

    stage("live temporal sampler missing or ambiguous (scene/DLSS data may not be initialized)");
    const auto sampler = temporal_sampler(*img);
    checked(12, sampler.has_value());
    if (!sampler) return std::nullopt;

    // Search pointer tables once, then require the known method ordering of
    // CPresentationView. Unrelated identical function pointers are rejected.
    stage("native hook pointer slots missing, ambiguous or inconsistent");
    for (unsigned i = 13; i < 20; ++i) checked(i, false);
    const auto table = presentation_table(*img);
    if (!table) return std::nullopt;
    std::array<std::vector<std::uintptr_t>, 5> found;
    const std::array targets{pub, app, render, setup, post};
    scan(*img, false, sizeof(std::uintptr_t), [&](const Section&, std::uintptr_t at,
        const std::uint8_t* data, std::size_t) {
        if (at & 7U) return true;
        std::uintptr_t value{};
        std::memcpy(&value, data, 8);
        for (std::size_t i{}; i < targets.size(); ++i)
            if (value == targets[i]) {
                found[i].push_back(at);
                if (found[i].size() > 64) return false;
            }
        return true;
    });
    if (found[0].size() != 1 || found[1].size() != 3) return std::nullopt;
    if (!contains(found[1], found[0][0] - 0x848)) return std::nullopt;
    std::uintptr_t render_slot{};
    for (auto candidate : found[2]) {
        if (candidate < 0x80 || candidate - 0x80 != *table) continue;
        if (!contains(found[4], candidate - 0x10) ||
            !contains(found[3], candidate + 0x110)) continue;
        if (render_slot) return std::nullopt;
        render_slot = candidate;
    }
    if (!render_slot) return std::nullopt;
    for (unsigned i = 13; i < 20; ++i) checked(i, true);
    std::sort(found[1].begin(), found[1].end());
    stage(nullptr);
    return Addresses{*sampler, pub, app, render, setup, post, jitter, *assign,
        {found[0][0], found[1][0], found[1][1], found[1][2],
         render_slot, render_slot + 0x110, render_slot - 0x10},
        geometry_read, advance, post + 0x97, jitter_calls[0], jitter_writer};
}

} // namespace xrfb::fh6::view_history_scan

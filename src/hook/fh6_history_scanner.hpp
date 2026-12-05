#pragma once

// Read-only, bounded FH6 image signature discovery for optional native history
// corrections. A missing or ambiguous signature never authorizes a hook.
// Keep this separate from the mandatory camera/profile update discovery: VR
// must remain usable when a game update changes any private renderer ABI.

#include <Windows.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <vector>

namespace xrfb::fh6::history_scan {

struct Section {
    std::uintptr_t begin{};
    std::size_t size{};
    bool executable{};
    bool writable{};
};

struct Image {
    std::uintptr_t base{};
    std::size_t size{};
    std::vector<Section> sections;
};

inline bool read(const std::uintptr_t address, void* out, std::size_t count) noexcept {
    SIZE_T received{};
    return address && out && count &&
        ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address),
                          out, count, &received) && received == count;
}

template<class T> inline std::optional<T> get(const std::uintptr_t address) noexcept {
    T out{};
    if (!read(address, &out, sizeof(out))) return std::nullopt;
    return out;
}

inline std::optional<Image> image(HMODULE module) {
    if (!module) return std::nullopt;
    const auto base = reinterpret_cast<std::uintptr_t>(module);
    const auto dos = get<IMAGE_DOS_HEADER>(base);
    if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        dos->e_lfanew > 0x100000) return std::nullopt;
    const auto nt = get<IMAGE_NT_HEADERS64>(base + static_cast<std::uintptr_t>(dos->e_lfanew));
    if (!nt || nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt->OptionalHeader.SizeOfImage < 0x100000 ||
        nt->FileHeader.NumberOfSections > 128) return std::nullopt;
    Image result{base, nt->OptionalHeader.SizeOfImage, {}};
    const auto first = base + dos->e_lfanew + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER) +
        nt->FileHeader.SizeOfOptionalHeader;
    for (std::uint16_t i{}; i < nt->FileHeader.NumberOfSections; ++i) {
        const auto section = get<IMAGE_SECTION_HEADER>(first + i * sizeof(IMAGE_SECTION_HEADER));
        if (!section) return std::nullopt;
        const auto offset = static_cast<std::size_t>(section->VirtualAddress);
        const auto size = static_cast<std::size_t>(section->Misc.VirtualSize);
        if (!size || offset >= result.size || size > result.size - offset) continue;
        result.sections.push_back({base + offset, size,
            (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0,
            (section->Characteristics & IMAGE_SCN_MEM_WRITE) != 0});
    }
    return result;
}

inline bool in_image(const Image& img, std::uintptr_t address, std::size_t bytes = 1) noexcept {
    return address >= img.base && bytes <= img.size &&
           address - img.base <= img.size - bytes;
}

inline std::optional<RUNTIME_FUNCTION> function_containing(
    const Image& img, const std::uintptr_t address) noexcept {
    if (!in_image(img, address)) return std::nullopt;
    DWORD64 owner{};
    const auto metadata = RtlLookupFunctionEntry(address, &owner, nullptr);
    if (!metadata || owner != img.base) return std::nullopt;
    const auto entry = get<RUNTIME_FUNCTION>(reinterpret_cast<std::uintptr_t>(metadata));
    if (!entry || entry->EndAddress <= entry->BeginAddress ||
        !in_image(img, img.base + entry->BeginAddress, entry->EndAddress - entry->BeginAddress) ||
        address < img.base + entry->BeginAddress || address >= img.base + entry->EndAddress)
        return std::nullopt;
    return entry;
}

// Walk each PE section in bounded windows, including overlap across chunk
// boundaries. Read failures skip a window; no raw memory dereferences.
template<class Visitor>
inline void scan(const Image& img, const bool code, const std::size_t minimum,
                 Visitor&& visitor, const std::size_t longest = 0) {
    constexpr std::size_t chunk = 2U * 1024U * 1024U;
    const auto overlap = (std::max)({minimum, longest, std::size_t{16}}) - 1;
    std::vector<std::uint8_t> buffer(chunk + overlap);
    for (const auto& section : img.sections) {
        if (section.executable != code || section.size < minimum) continue;
        for (std::size_t offset{}; offset < section.size;) {
            const auto bytes = (std::min)(buffer.size(), section.size - offset);
            if (bytes < minimum) break;
            if (read(section.begin + offset, buffer.data(), bytes)) {
                // Do not examine a start address twice in overlapping windows:
                // multiple sightings of one signature would look ambiguous.
                const auto last = (std::min)(chunk, bytes - minimum + 1);
                for (std::size_t j{}; j < last; ++j)
                    if (!visitor(section, section.begin + offset + j, buffer.data() + j, bytes - j)) return;
            }
            if (section.size - offset <= chunk) break;
            offset += chunk;
        }
    }
}

// Exact executable instruction signatures: unique or unavailable.
template<std::size_t N>
inline std::optional<std::uintptr_t> code(const Image& img,
                                            const std::array<std::uint8_t, N>& signature) {
    std::uintptr_t candidate{};
    bool ambiguous{};
    scan(img, true, N, [&](const Section&, const std::uintptr_t at,
                           const std::uint8_t* data, std::size_t) {
        if (data[0] != signature[0] || std::memcmp(data, signature.data(), N)) return true;
        if (candidate) { ambiguous = true; return false; }
        candidate = at;
        return true;
    });
    return candidate && !ambiguous ? std::optional<std::uintptr_t>{candidate} : std::nullopt;
}

// Resolve several unique code signatures in one image pass. This avoids
// rescanning the game's very large executable sections for every hook.
struct Signature {
    const std::uint8_t* bytes{};
    std::size_t size{};
    bool (*accept)(const Image&, std::uintptr_t) noexcept{};
};
template<std::size_t N>
inline std::optional<std::array<std::uintptr_t, N>> code_many(
    const Image& img, const std::array<Signature, N>& signatures,
    std::size_t* failed_index = nullptr,
    std::array<std::uint8_t, N>* match_counts = nullptr) {
    if (failed_index) *failed_index = N;
    std::array<std::uintptr_t, N> found{};
    std::array<std::uint8_t, N> counts{};
    std::size_t minimum = (std::numeric_limits<std::size_t>::max)();
    std::size_t longest{};
    for (const auto& signature : signatures) {
        if (!signature.bytes || !signature.size) return std::nullopt;
        // Preserve enough overlap for the longest signature. Using the
        // shortest drops longer matches straddling two scan windows.
        minimum = (std::min)(minimum, signature.size);
        longest = (std::max)(longest, signature.size);
    }
    scan(img, true, minimum, [&](const Section&, std::uintptr_t at,
                                 const std::uint8_t* data, std::size_t available) {
        for (std::size_t i{}; i < N; ++i) {
            const auto& pattern = signatures[i];
            if (available < pattern.size || data[0] != pattern.bytes[0] ||
                std::memcmp(data, pattern.bytes, pattern.size)) continue;
            if (pattern.accept && !pattern.accept(img, at)) continue;
            if (!counts[i]) found[i] = at;
            if (counts[i] < 2) ++counts[i];
        }
        return true;
    }, longest);
    if (match_counts) *match_counts = counts;
    for (std::size_t i{}; i < N; ++i) if (counts[i] != 1) {
        if (failed_index) *failed_index = i;
        return std::nullopt;
    }
    return found;
}

// Look only for real 8-byte-aligned absolute pointers in the non-code image.
inline std::vector<std::uintptr_t> slots(const Image& img, std::uintptr_t target,
                                         std::size_t limit = 128) {
    std::vector<std::uintptr_t> found;
    scan(img, false, sizeof(target), [&](const Section&, const std::uintptr_t at,
        const std::uint8_t* data, std::size_t) {
        if ((at & 7U) != 0) return true;
        std::uintptr_t value{};
        std::memcpy(&value, data, sizeof(value));
        if (value == target) {
            found.push_back(at);
            if (found.size() >= limit) return false;
        }
        return true;
    });
    return found;
}

inline bool contains(const std::vector<std::uintptr_t>& values, std::uintptr_t at) {
    return std::find(values.begin(), values.end(), at) != values.end();
}

// Find the *live* per-frame native temporal sampler. There is no safe constant
// address for it across executable versions. Require every independent known
// layout invariant to match, plus sane current/previous 4x4 matrices.
inline std::optional<std::uintptr_t> temporal_sampler(const Image& img) {
    std::uintptr_t candidate{};
    bool ambiguous{};
    scan(img, false, 0x848, [&](const Section& section, const std::uintptr_t at,
                                const std::uint8_t* data, std::size_t available) {
        if (!section.writable || (at & 15U) != 0 || available < 0x848) return true;
        std::uint32_t mode{}, pattern{}, count{}, width{}, height{};
        float scale{};
        std::memcpy(&mode, data + 0x1A4, 4);
        if (mode != 5) return true;
        std::memcpy(&pattern, data + 0x83C, 4);
        std::memcpy(&count, data + 0x840, 4);
        std::memcpy(&scale, data + 0x844, 4);
        std::memcpy(&width, data + 0x1B8, 4);
        std::memcpy(&height, data + 0x1BC, 4);
        if (pattern != 4 || count < 2 || count > 4096 || !std::isfinite(scale) ||
            scale <= 0.F || scale > 4.F || !width || width > 65536 ||
            !height || height > 65536) return true;
        constexpr std::array<std::size_t, 6> matrix_offsets{0x260,0x2A0,0x2E0,0x320,0x360,0x3A0};
        for (auto offset : matrix_offsets) {
            for (std::size_t i{}; i < 16; ++i) {
                float value{};
                std::memcpy(&value, data + offset + 4 * i, 4);
                if (!std::isfinite(value) || std::abs(value) > 1e12F) return true;
            }
        }
        float projection_x{}, projection_y{};
        std::memcpy(&projection_x, data + 0x2E0, 4);
        std::memcpy(&projection_y, data + 0x2E0 + 5 * 4, 4);
        if (std::abs(projection_x) <= 1e-6F || std::abs(projection_y) <= 1e-6F) return true;
        if (candidate) { ambiguous = true; return false; }
        candidate = at;
        return true;
    });
    return candidate && !ambiguous ? std::optional<std::uintptr_t>{candidate} : std::nullopt;
}

} // namespace xrfb::fh6::history_scan

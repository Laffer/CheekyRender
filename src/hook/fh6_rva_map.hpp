#pragma once

// Build-independent FH6 addresses.
//
// Source code names FH6 code and data by its RVA in the reference build
// (3.483.970.0, see fh6_rva_table.inl). FH6_RVA(reference) returns where that
// same instruction, function, table or global lives in the running build. On
// the reference build it is the identity. On any other build every entry is
// located once, on first use, by a verified recipe (unique code signature,
// RIP-relative/call reference, table slot neighbours, ...) generated offline
// by an offline RVA table generator.
//
// An address that cannot be located resolves to 0. Callers validate bytes or
// table contents before relying on an address, so 0 fails those checks.

#include <cstdint>
#include <type_traits>

namespace xrfb::fh6::rva_map {

[[nodiscard]] std::uintptr_t translate(std::uintptr_t reference_rva) noexcept;
// True when the running image is the reference build or every entry resolved.
[[nodiscard]] bool complete() noexcept;
// One-line summary plus the list of unresolved entries, for the log.
using LogFn = void (*)(const char*) noexcept;
void report(LogFn log) noexcept;

// A reference RVA that is translated when it is used, not when it is
// initialized. Use it for tables and constants at namespace scope: those are
// initialized while the DLL loads, before FH6 has prepared its code, so
// calling translate() there resolves against an unfinished image.
struct Rva {
    std::uintptr_t reference{};
    std::uintptr_t offset{};  // bytes past the located entry (a slot, a return site)
    constexpr Rva() noexcept = default;
    constexpr Rva(const std::uintptr_t value) noexcept : reference(value) {}
    constexpr Rva(const std::uintptr_t value, const std::uintptr_t delta) noexcept : reference(value), offset(delta) {}
    operator std::uintptr_t() const noexcept {
        const auto located = translate(reference);
        return located ? located + offset : 0;
    }
};
// Offsets inside the located object or function are applied after it is
// located; only `reference` itself is a table entry.
template<class T> requires std::is_integral_v<T>
constexpr Rva operator+(const Rva value, const T delta) noexcept {
    return Rva{value.reference, value.offset + static_cast<std::uintptr_t>(delta)};
}

}  // namespace xrfb::fh6::rva_map

#define FH6_RVA(reference) (::xrfb::fh6::rva_map::translate(static_cast<std::uintptr_t>(reference)))

#include "fh6_rva_map.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace xrfb::fh6::rva_map {
namespace {

enum class RecipeKind : std::uint8_t { Code, String, RipRelative, Slot, Deref, Relative, SlotValue };

struct RvaRecipe {
    std::uint32_t ref;
    RecipeKind kind;
    std::uint8_t auxiliary;
    std::int32_t offset;
    std::int32_t delta;
    std::uint8_t disp;
    std::uint8_t length;
    std::int16_t a;
    std::int16_t b;
    std::int8_t k;
    const char* sig;
};

#include "fh6_rva_table.inl"

struct Range {
    std::uintptr_t begin{};
    std::uintptr_t end{};
};

struct Pattern {
    std::vector<std::uint8_t> bytes;
    std::vector<std::uint8_t> mask;
    std::size_t anchor{};  // offset of the 4 fixed bytes used to find candidates
    bool usable{};
};

struct State {
    bool reference{};
    bool valid_image{};
    std::uintptr_t base{};
    std::size_t size{};
    std::uint32_t timestamp{};
    std::vector<std::uintptr_t> resolved;  // index -> rva, 0 = unresolved
    std::vector<std::uint32_t> by_ref;     // recipe indices sorted by reference rva
    std::size_t unresolved_used{};
    std::size_t unresolved_aux{};
    std::size_t unreadable_pages{};
    unsigned attempt{};
    double milliseconds{};
};

Pattern parse(const char* text) {
    Pattern p;
    for (const char* c = text; *c;) {
        while (*c == ' ') ++c;
        if (!*c) break;
        if (c[0] == '?' && c[1] == '?') {
            p.bytes.push_back(0);
            p.mask.push_back(0);
        } else {
            const auto digit = [](char v) -> int {
                return v >= '0' && v <= '9' ? v - '0' : v >= 'A' && v <= 'F' ? v - 'A' + 10 : v - 'a' + 10;
            };
            p.bytes.push_back(static_cast<std::uint8_t>(digit(c[0]) * 16 + digit(c[1])));
            p.mask.push_back(0xFF);
        }
        c += 2;
    }
    // Anchor on the longest run of fixed bytes (at least 4).
    std::size_t best{}, best_len{};
    for (std::size_t i{}; i < p.mask.size();) {
        if (!p.mask[i]) { ++i; continue; }
        std::size_t j = i;
        while (j < p.mask.size() && p.mask[j]) ++j;
        if (j - i > best_len) { best = i; best_len = j - i; }
        i = j;
    }
    p.anchor = best;
    p.usable = best_len >= 4;
    return p;
}

// FH6 changes page protections while it runs and may not have finished
// preparing its code when we first look. Copy sections through a fault-safe
// memcpy (page faults still reach the game's own handlers first) instead of
// trusting VirtualQuery or dereferencing the image directly.
bool guarded_copy(void* const destination, const void* const source, const std::size_t bytes) noexcept {
    __try {
        std::memcpy(destination, source, bytes);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ||
                GetExceptionCode() == EXCEPTION_GUARD_PAGE ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

struct Copy {
    std::uintptr_t begin{};
    std::vector<std::uint8_t> bytes;
    std::size_t failed_pages{};

    void take(const Range r) {
        begin = r.begin;
        bytes.assign(r.end > r.begin ? r.end - r.begin : 0, 0);
        constexpr std::size_t page = 0x1000;
        for (std::size_t off{}; off < bytes.size();) {
            const auto n = (std::min)(std::size_t{1} << 20, bytes.size() - off);
            if (!guarded_copy(bytes.data() + off, reinterpret_cast<const void*>(begin + off), n)) {
                // Retry this window page by page; unreadable pages stay zero.
                for (std::size_t q{}; q < n; q += page) {
                    const auto m = (std::min)(page, n - q);
                    if (!guarded_copy(bytes.data() + off + q, reinterpret_cast<const void*>(begin + off + q), m)) {
                        std::memset(bytes.data() + off + q, 0, m);
                        ++failed_pages;
                    }
                }
            }
            off += n;
        }
    }
    [[nodiscard]] bool contains(const std::uintptr_t address, const std::size_t n) const noexcept {
        return address >= begin && address - begin + n <= bytes.size();
    }
    template<class T> [[nodiscard]] bool get(const std::uintptr_t address, T& out) const noexcept {
        if (!contains(address, sizeof(T))) return false;
        std::memcpy(&out, bytes.data() + (address - begin), sizeof(T));
        return true;
    }
};

struct Match {
    std::uintptr_t at{};
    std::uint8_t count{};
};

// One pass over the given ranges for every pattern listed in `which`.
void scan(const Copy& copy, const std::vector<Pattern>& patterns,
          const std::vector<std::size_t>& which, std::vector<Match>& matches) {
    std::unordered_map<std::uint32_t, std::vector<std::size_t>> by_anchor;
    std::vector<std::uint64_t> filter(1U << 14);  // 2^20 bits
    const auto hash = [](std::uint32_t v) { return (v * 0x9E3779B1U) >> 12; };
    for (const auto i : which) {
        const auto& p = patterns[i];
        if (!p.usable) continue;
        std::uint32_t v{};
        std::memcpy(&v, p.bytes.data() + p.anchor, 4);
        by_anchor[v].push_back(i);
        const auto h = hash(v);
        filter[h >> 6] |= 1ULL << (h & 63);
    }
    if (by_anchor.empty()) return;
    {
        const auto* const data = copy.bytes.data();
        const std::size_t n = copy.bytes.size();
        for (std::size_t i{}; i + 4 <= n; ++i) {
            std::uint32_t v;
            std::memcpy(&v, data + i, 4);
            const auto h = hash(v);
            if (!(filter[h >> 6] & (1ULL << (h & 63)))) continue;
            const auto found = by_anchor.find(v);
            if (found == by_anchor.end()) continue;
            for (const auto idx : found->second) {
                const auto& p = patterns[idx];
                if (i < p.anchor) continue;
                const auto start = i - p.anchor;
                if (start + p.bytes.size() > n) continue;
                bool ok = true;
                for (std::size_t j{}; j < p.bytes.size() && ok; ++j)
                    ok = !p.mask[j] || data[start + j] == p.bytes[j];
                if (!ok) continue;
                auto& m = matches[idx];
                if (!m.count) m.at = copy.begin + start;
                if (m.count < 2) ++m.count;
            }
        }
    }
}

State build() {
    State s;
    const auto t0 = GetTickCount64();
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    s.base = base;
    s.resolved.assign(std::size(rva_recipes), 0);
    for (std::uint32_t i{}; i < std::size(rva_recipes); ++i) s.by_ref.push_back(i);
    std::sort(s.by_ref.begin(), s.by_ref.end(),
              [](std::uint32_t x, std::uint32_t y) { return rva_recipes[x].ref < rva_recipes[y].ref; });
    if (!base) return s;
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) return s;
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return s;
    s.size = nt->OptionalHeader.SizeOfImage;
    s.timestamp = nt->FileHeader.TimeDateStamp;
    if (s.timestamp == reference_timestamp && s.size == reference_image_size) {
        s.reference = s.valid_image = true;
        for (std::size_t i{}; i < std::size(rva_recipes); ++i) s.resolved[i] = rva_recipes[i].ref;
        return s;
    }
    // Only the game executable (tens of MB of code) is worth scanning.
    if (s.size < 0x4000000) return s;
    s.valid_image = true;

    Range text{}, rdata{}, data{};
    const auto* section = IMAGE_FIRST_SECTION(nt);
    for (WORD i{}; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        char name[9]{};
        std::memcpy(name, section->Name, 8);
        const Range r{base + section->VirtualAddress, base + section->VirtualAddress + section->Misc.VirtualSize};
        if (!std::strcmp(name, ".text")) text = r;
        else if (!std::strcmp(name, ".rdata")) rdata = r;
        else if (!std::strcmp(name, ".data")) data = r;
    }
    if (!text.begin || !rdata.begin || !data.begin) return s;
    Copy code_copy, table_copy;
    code_copy.take(text);
    // .rdata and .data together: tables, globals and strings.
    table_copy.take({rdata.begin, (std::max)(rdata.end, data.end)});
    s.unreadable_pages = code_copy.failed_pages + table_copy.failed_pages;

    const auto count = std::size(rva_recipes);
    std::vector<Pattern> patterns(count);
    std::vector<std::size_t> code_set, string_set;
    for (std::size_t i{}; i < count; ++i) {
        const auto& r = rva_recipes[i];
        if (r.kind == RecipeKind::Code || r.kind == RecipeKind::RipRelative) {
            patterns[i] = parse(r.sig);
            code_set.push_back(i);
        } else if (r.kind == RecipeKind::String) {
            patterns[i] = parse(r.sig);
            string_set.push_back(i);
        }
    }
    std::vector<Match> matches(count);
    scan(code_copy, patterns, code_set, matches);
    scan(table_copy, patterns, string_set, matches);

    const auto rva_of = [&](std::uintptr_t address) -> std::uintptr_t {
        return address > base && address - base < s.size ? address - base : 0;
    };
    // Recipes are emitted after the entries they depend on.
    for (std::size_t i{}; i < count; ++i) {
        const auto& r = rva_recipes[i];
        std::uintptr_t value{};
        switch (r.kind) {
        case RecipeKind::Code:
        case RecipeKind::String:
            if (matches[i].count == 1) value = rva_of(matches[i].at + r.offset);
            break;
        case RecipeKind::RipRelative:
            if (matches[i].count == 1) {
                const auto at = matches[i].at + r.offset;
                std::int32_t disp{};
                if (code_copy.get(at + r.disp, disp))
                    value = rva_of(at + r.length + static_cast<std::intptr_t>(disp) + r.delta);
            }
            break;
        case RecipeKind::Slot:
        case RecipeKind::SlotValue: {
            // Aligned table slot holding entry A's address with entry B's
            // address k slots away. Slot: that slot (unique) + delta.
            // SlotValue: the code pointer at slot + delta, equal in every match.
            const auto a = r.a >= 0 ? s.resolved[r.a] : 0, b = r.b >= 0 ? s.resolved[r.b] : 0;
            if (!a || !b) break;
            const auto want_a = base + a, want_b = base + b;
            std::uintptr_t found{}, held{};
            int hits{};
            bool consistent = true;
            const auto& t = table_copy;
            for (auto q = (t.begin + 7) & ~std::uintptr_t{7}; t.contains(q, 8); q += 8) {
                std::uintptr_t v{}, other{};
                static_cast<void>(t.get(q, v));
                if (v != want_a) continue;
                if (!t.get(q + static_cast<std::intptr_t>(r.k) * 8, other) || other != want_b) continue;
                found = q;
                ++hits;
                if (r.kind == RecipeKind::SlotValue) {
                    std::uintptr_t held_here{};
                    static_cast<void>(t.get(q + r.delta, held_here));
                    if (hits > 1 && held_here != held) consistent = false;
                    held = held_here;
                }
            }
            if (r.kind == RecipeKind::Slot) {
                if (hits == 1) value = rva_of(found + r.delta);
            } else if (hits >= 1 && consistent) {
                value = rva_of(held);
            }
            break;
        }
        case RecipeKind::Deref: {
            const auto a = r.a >= 0 ? s.resolved[r.a] : 0;
            std::uintptr_t held{};
            if (a && table_copy.get(base + a + r.offset, held)) value = rva_of(held);
            break;
        }
        case RecipeKind::Relative: {
            const auto a = r.a >= 0 ? s.resolved[r.a] : 0;
            if (a) value = a + r.offset;
            break;
        }
        }
        s.resolved[i] = value;
        if (!value) (r.auxiliary ? s.unresolved_aux : s.unresolved_used)++;
    }
    s.milliseconds = static_cast<double>(GetTickCount64() - t0);
    return s;
}

// The first lookup can come before FH6 has finished preparing its code
// (2026-11-30: 270 of 390 entries missing 1 s after launch, none missing in
// a later dump of the same process). Until every entry resolves, look again
// after 250 ms (first attempts) or 2 s, up to 24 attempts. Superseded states stay allocated
// because callers may still hold references to them.
std::atomic<const State*> current_state{};
std::mutex build_mutex;
std::atomic<ULONGLONG> next_attempt{};
std::atomic<LogFn> retry_log{};
constexpr unsigned max_attempts = 24;

void log_state(const State& s, LogFn log) noexcept;

bool settled(const State& s) noexcept {
    return s.reference || !s.valid_image || s.unresolved_used == 0 || s.attempt >= max_attempts;
}

const State& state() {
    const auto* s = current_state.load(std::memory_order_acquire);
    if (s && (settled(*s) || GetTickCount64() < next_attempt.load(std::memory_order_relaxed))) return *s;
    std::lock_guard lock{build_mutex};
    s = current_state.load(std::memory_order_acquire);
    if (s && (settled(*s) || GetTickCount64() < next_attempt.load(std::memory_order_relaxed))) return *s;
    auto* const next = new State(build());
    next->attempt = s ? s->attempt + 1 : 1;
    // Quick retries while the game is still starting, then every 2 s.
    next_attempt.store(GetTickCount64() + (next->attempt < 8 ? 250 : 2000), std::memory_order_relaxed);
    current_state.store(next, std::memory_order_release);
    if (s) {
        if (const auto log = retry_log.load(std::memory_order_acquire)) log_state(*next, log);
    }
    return *next;
}

}  // namespace

std::uintptr_t translate(const std::uintptr_t reference_rva) noexcept {
    try {
        const auto& s = state();
        if (s.reference) return reference_rva;
        const auto it = std::lower_bound(s.by_ref.begin(), s.by_ref.end(), reference_rva,
            [](std::uint32_t i, std::uintptr_t v) { return rva_recipes[i].ref < v; });
        if (it != s.by_ref.end() && rva_recipes[*it].ref == reference_rva) return s.resolved[*it];
        return 0;
    } catch (...) {
        return 0;
    }
}

bool complete() noexcept {
    try {
        const auto& s = state();
        return s.reference || (s.valid_image && s.unresolved_used == 0);
    } catch (...) {
        return false;
    }
}

void report(const LogFn log) noexcept {
    if (!log) return;
    retry_log.store(log, std::memory_order_release);
    try {
        log_state(state(), log);
    } catch (...) {
    }
}

namespace {
void log_state(const State& s, const LogFn log) noexcept {
    try {
        char line[512];
        std::snprintf(line, sizeof(line),
            "FH6 address map: image timestamp=0x%08X size=0x%zX (reference 0x%08X/0x%X): %s; %zu entries, "
            "%zu unresolved (%zu auxiliary), %zu unreadable pages, attempt %u, %.0f ms",
            s.timestamp, s.size, reference_timestamp, reference_image_size,
            s.reference ? "reference build, identity" : s.valid_image ? "located by signature" : "not the game image",
            std::size(rva_recipes), s.unresolved_used, s.unresolved_aux, s.unreadable_pages, s.attempt, s.milliseconds);
        log(line);
        if (s.reference || !s.valid_image) return;
        std::string missing;
        for (std::size_t i{}; i < std::size(rva_recipes); ++i) {
            if (s.resolved[i] || rva_recipes[i].auxiliary) continue;
            char item[24];
            std::snprintf(item, sizeof(item), " 0x%X", rva_recipes[i].ref);
            missing += item;
            if (missing.size() > 400) {
                log(("FH6 address map unresolved:" + missing).c_str());
                missing.clear();
            }
        }
        if (!missing.empty()) log(("FH6 address map unresolved:" + missing).c_str());
    } catch (...) {
    }
}

}  // namespace

}  // namespace xrfb::fh6::rva_map

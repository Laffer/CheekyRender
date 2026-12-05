#pragma once
#include "fh6_optional_history_scan.hpp"
#include "fh6_optional_history_profile.hpp"
#include "dlss_nr_interop.hpp"
#include "fh6_view_history.hpp"
#include <cstdio>
#include <atomic>

namespace xrfb::fh6::optional_history_bindings {
using namespace optional_history_scan;
using optional_history_profile::Location;
// Instruction contracts captured read-only from the working native ABI.
// RIP-relative operands and relative calls are decoded, never fixed to a build.
inline const Pattern world_pattern{"8b 41 78 4c 8b d9 4d 0f bf d0 49 c1 e2 06 4c 8d 04 40 4a 8b 84 c1 a0 00 00 00 42 0f 10 04 10 f3 0f 11 02 42 0f 10 4c 10 10 f3 0f 11 4a 04 42 0f 10 44 10 20 f3 0f 11 42 08 42 0f 10 4c 10 30 f3"};
inline const Pattern bone_pattern{"48 83 ec 38 41 8b c1 44 8b 49 1c 45 85 c9 74 11 44 0f af c8 c7 44 24 20 00 00 00 00 e8 ?? ?? ?? ?? 48 83 c4 38 c3"};
inline const Pattern visit_pattern{"48 89 5c 24 08 57 48 83 ec 20 49 8b f8 48 8b da 44 0f b6 41 08 48 8b cf e8 ?? ?? ?? ?? 48 8b 4f 38 48 8b d3 48 8b 5c 24 30 48 83 c4 20 5f e9 ?? ?? ?? ??"};
inline const Pattern masked_pattern{"48 89 5c 24 08 57 48 83 ec 20 49 8b 40 28 49 8b d8 48 8b fa 66 44 85 48 1c 74 19 44 0f b6 41 08 48 8b cb e8 ?? ?? ?? ?? 48 8b 4b 38 48 8b d7 e8 ?? ?? ?? ?? 48 8b 5c 24 30 48 83 c4 20 5f c3"};
inline const Pattern sync_pattern{"48 89 5c 24 08 57 48 83 ec 30 48 8b 05 ?? ?? ?? ?? 48 8b d9 41 0f 10 00 48 8b fa 4c 8d 44 24 20 48 8b d3 48 8b 48 18 0f 29 44 24 20 48 8b 01 ff 50 18 48 8b 43 10 48 8b 5c 24 40 48 89 07 48 8b c7 48 83 c4 30 5f c3"};
inline const Pattern async_pattern{"48 89 5c 24 08 57 48 83 ec 30 48 8b 05 ?? ?? ?? ?? 48 8b d9 41 0f 10 00 48 8b fa 4c 8d 44 24 20 48 8b d3 48 8b 48 18 0f 29 44 24 20 48 8b 01 ff 50 10 48 8b 43 10 48 8b 5c 24 40 48 89 07 48 8b c7 48 83 c4 30 5f c3"};
inline const Pattern indirect_async_pattern{"48 83 ec 38 41 0f 10 00 48 8b 01 4c 8d 44 24 20 48 8b 52 08 0f 29 44 24 20 ff 50 38 48 83 c4 38 c3"};
inline const Pattern indirect_sync_pattern{"48 83 ec 38 41 0f 10 00 48 8b 01 4c 8d 44 24 20 48 8b 52 08 0f 29 44 24 20 ff 50 40 48 83 c4 38 c3"};
inline const Pattern direct_async_pattern{"48 83 ec 38 41 0f 10 00 45 33 c9 4c 8d 44 24 20 0f 29 44 24 20 e8 ?? ?? ?? ?? 48 83 c4 38 c3"};
inline const Pattern direct_sync_pattern{"48 83 ec 38 41 0f 10 00 41 b1 01 4c 8d 44 24 20 0f 29 44 24 20 e8 ?? ?? ?? ?? 48 83 c4 38 c3"};
inline const Pattern producer_pattern{"48 89 5c 24 10 48 89 6c 24 18 56 57 41 56 48 81 ec f0 01 00 00 45 0f b6 f1 49 0f bf e8 48 8b f1 48 8d 3c ad 00 00 00 00 48 03 fd 48 c1 e7 04 48 03 b9 00 01 00 00 8b 41 10 39 07 0f 84 c1 00 00"};
inline const Pattern direct_producer_pattern{"48 8d 45 a0 48 89 44 24 70 48 c7 44 24 78 90 01 00 00 33 c0 48 89 45 80 48 8d 44 24 70 48 89 44 24 50 b8 01 00 00 00 48 89 44 24 58 4c 8d 44 24 50 48 8d 55 90 48 8b 0e e8 ?? ?? ?? ?? 49 8b 0e"};
inline const Pattern velocity_pattern{"4c 89 44 24 18 55 53 56 57 41 54 41 55 41 56 41 57 48 8d ac 24 18 fd ff ff 48 81 ec e8 03 00 00 0f 29 b4 24 d0 03 00 00 49 8b f0 4c 8b ea 4c 8b f9 45 33 f6 44 89 75 88 48 8b 49 08 48 8b 01 ff"};
inline const Pattern lease_pattern{"48 89 5c 24 10 48 89 6c 24 18 48 89 74 24 20 48 89 4c 24 08 57 48 83 ec 20 41 0f b6 e8 48 8b f2 48 8b d9 48 8d 05 ?? ?? ?? ?? 48 89 01 48 c7 41 08 00 00 00 00 48 c7 41 10 00 00 00 00 48 8b ca ff 15 ?? ?? ?? ?? 48 8b 7e 08 48 85 ff 74 09 48 8b 07 48 8b cf ff 50 10 48 8b ce ff 15 ?? ?? ?? ?? 48 8b 4b 08 48 89 7b 08 48 85 c9 74 06 48 8b 01 ff 50 18 48 8b 4b 08 48 85 c9 74 35 40 0f b6 d5 e8 ?? ?? ?? ?? 84 c0 74 10 48 8b 43 08 48 05 28 01 00 00 48 89 43 10 eb 18 48 8b 4b 08 48 c7 43 08 00 00 00 00 48 85 c9 74 07 48 8b 01 ff 50 18 90 48 8b c3 48 8b 5c 24 38 48 8b 6c 24 40 48 8b 74 24 48 48 83 c4 20 5f c3"};
inline const Pattern registry_pattern{"81 e2 ff ff 0f 00 48 8b 05 ?? ?? ?? ?? 48 8b 0c d0 48 8b 01 48 8d 55 e7 ff 50 50"};
inline const Pattern vector_pattern{"48 8b 1d ?? ?? ?? ?? 48 8b cb 48 8b 15 ?? ?? ?? ?? 48 2b ca 48 c1 f9 04 48 83 f9 10 76 30 48 8d b2 00 01 00 00 48 8b fe 48 3b f3 74 18 48 8b 4f 08 48 85 c9 74 06 48 8b 01 ff 50 18 48 83 c7 10 48 3b fb 75 e8 48 89 35 ?? ?? ?? ?? eb 48 73 46 48 8b 05 ?? ?? ?? ?? 48 2b c2 48 c1 f8 04 ba 10 00 00 00 48 3b c2 73 15 4c 8d 85 d0 00 00 00 48 8d 0d ?? ?? ?? ?? e8 ?? ?? ?? ?? eb 19 48 2b d1 4c 8d 05 ?? ?? ?? ?? 48 8b cb e8 ?? ?? ?? ?? 48 89 05 ?? ?? ?? ??"};


inline void message(dlss::LogSink log, const char* group, const char* text) {
    if (log) { const auto line = std::string(group) + ": " + text; log(line.c_str()); }
}
inline void location_log(dlss::LogSink log, const char* group, const std::string_view name,
                         const std::uintptr_t address, const Image& img) {
    if (!log) return;
    char line[256]{};
    sprintf_s(line, "%s: %.*s RVA=0x%llX", group, static_cast<int>(name.size()), name.data(),
              static_cast<unsigned long long>(address - img.base));
    log(line);
}
template<std::size_t N>
inline auto scan_patterns(const Image& img, const std::array<const Pattern*, N>& patterns,
                         const std::array<std::string_view, N>& names, dlss::LogSink log, const char* group) {
    std::array<unsigned, N> counts{};
    const auto found = unique_many(img, patterns, counts);
    if (!found && log) for (std::size_t i{}; i < N; ++i) if (counts[i] != 1) {
        const auto text = std::string(names[i]) + (counts[i] ? " ambiguous (2 or more matches)" : " not found");
        message(log, group, text.c_str());
    }
    return found;
}
inline bool points(const std::uintptr_t slot, const std::uintptr_t target) noexcept {
    return history_scan::get<std::uintptr_t>(slot) == target;
}
inline bool call_to(const Image& img, const std::uintptr_t at, const std::uintptr_t target) noexcept {
    return history_scan::get<std::uint8_t>(at) == 0xe8 && relative(img, at, 1, 5) == target;
}
inline bool writable(const Image& img, const std::uintptr_t at, const std::size_t size = 8) noexcept {
    for (const auto& s : img.sections)
        if (!s.executable && s.writable && s.size >= size && at >= s.begin && at - s.begin <= s.size - size)
            return true;
    return false;
}

namespace object {
enum Index : std::size_t { world, bone, visit, masked, sync, async, indirect_async, indirect_sync,
    direct_async, direct_sync, producer, direct_producer, lock_acquire, lock_release, service,
    visit_slot, masked_slot, upload_slots, count = upload_slots + 8 };
using Addresses = std::array<std::uintptr_t, count>;
inline constexpr std::array<Location, count> locations{{
    {"world_packer",64},{"bone_uploader",38},{"visitor",51},{"masked_visitor",63},
    {"sync_upload",64},{"async_upload",64},{"indirect_async",33},{"indirect_sync",33},
    {"direct_async",31},{"direct_sync",31},{"cached_producer",64},{"direct_producer",64},
    {"lock_acquire_slot",0},{"lock_release_slot",0},{"allocator_service",0},
    {"visitor_slot",0},{"masked_visitor_slot",0},
    {"allocator_slot_1",0},{"allocator_slot_2",0},{"allocator_slot_3",0},{"allocator_slot_4",0},
    {"allocator_slot_5",0},{"allocator_slot_6",0},{"allocator_slot_7",0},{"allocator_slot_8",0}}};
inline const std::array<const Pattern*, 12> patterns{&world_pattern,&bone_pattern,&visit_pattern,&masked_pattern,
    &sync_pattern,&async_pattern,&indirect_async_pattern,&indirect_sync_pattern,&direct_async_pattern,
    &direct_sync_pattern,&producer_pattern,&direct_producer_pattern};
inline constexpr std::array<std::string_view, 12> names{"world packer","bone uploader","visitor","masked visitor",
    "sync upload","async upload","indirect async","indirect sync","direct async","direct sync",
    "cached producer","direct producer"};
inline constexpr std::array<unsigned, 8> upload_targets{
    indirect_async,indirect_sync,indirect_async,indirect_sync,indirect_async,indirect_sync,direct_async,direct_sync};

inline bool validate(const Image& img, const Addresses& a) {
    for (std::size_t i{}; i < patterns.size(); ++i)
        if (!executable(img,a[i],patterns[i]->bytes.size()) || !patterns[i]->at(a[i])) return false;
    // These offsets are instruction/packet ABI contracts within discovered
    // routines, not locations in an executable image.
    if (relative(img,a[sync]+0xa,3,7) != a[service] ||
        relative(img,a[async]+0xa,3,7) != a[service] || !writable(img,a[service]) ||
        relative(img,a[producer]+0x61,2,6) != a[lock_acquire] ||
        relative(img,a[producer]+0xfc,2,6) != a[lock_release] ||
        !storage(img,a[lock_acquire]) || !storage(img,a[lock_release]) ||
        !history_scan::get<std::uintptr_t>(a[lock_acquire]).value_or(0) ||
        !history_scan::get<std::uintptr_t>(a[lock_release]).value_or(0) ||
        !call_to(img,a[producer]+0x9b,a[world]) ||
        !call_to(img,a[producer]+0xe2,a[async]) || !call_to(img,a[producer]+0xe9,a[sync]) ||
        !call_to(img,a[direct_producer]-5,a[world]) ||
        !call_to(img,a[direct_producer]+0x38,a[sync]) ||
        !Pattern{"ff 50 18"}.at(a[sync]+0x2f) || !Pattern{"ff 50 10"}.at(a[async]+0x2f) ||
        !Pattern{"48 83 3b 00 74 0a 48 8b cb ff 15 ?? ?? ?? ??"}.at(a[producer]+0x58) ||
        !Pattern{"48 83 3b 00 74 09 48 8b cb ff 15 ?? ?? ?? ??"}.at(a[producer]+0xf3)) return false;
    // Both direct adapters must call the same copy routine, with only the
    // synchronous flag differing. Visitor paths must call the same object ABI.
    if (relative(img,a[direct_async]+0x15,1,5) != relative(img,a[direct_sync]+0x15,1,5) ||
        relative(img,a[visit]+0x18,1,5) != relative(img,a[masked]+0x23,1,5) ||
        relative(img,a[visit]+0x2e,1,5) != relative(img,a[masked]+0x2f,1,5)) return false;
    if (a[masked_slot] != a[visit_slot]+8 || !storage(img,a[visit_slot],16) ||
        !points(a[visit_slot],a[visit]) || !points(a[masked_slot],a[masked])) return false;
    for (std::size_t i{}; i < 8; ++i) {
        if (!storage(img,a[upload_slots+i]) || (a[upload_slots+i] & 7U) ||
            !points(a[upload_slots+i],a[upload_targets[i]])) return false;
        if ((i & 1U) && a[upload_slots+i] != a[upload_slots+i-1]+8) return false;
        for (std::size_t j{}; j < i; ++j) if (a[upload_slots+i] == a[upload_slots+j]) return false;
    }
    return true;
}
inline std::optional<Addresses> discover(const Image& img, dlss::LogSink log) {
    const auto code = scan_patterns(img,patterns,names,log,"Object history discovery");
    if (!code) return std::nullopt;
    Addresses a{};
    std::copy(code->begin(),code->end(),a.begin());
    a[lock_acquire] = relative(img,a[producer]+0x61,2,6).value_or(0);
    a[lock_release] = relative(img,a[producer]+0xfc,2,6).value_or(0);
    a[service] = relative(img,a[sync]+0xa,3,7).value_or(0);
    std::vector<std::uintptr_t> visitors, indirect, direct;
    history_scan::scan(img,false,16,[&](const history_scan::Section&,std::uintptr_t at,const std::uint8_t* bytes,std::size_t) {
        if (at & 7U) return true;
        std::uintptr_t first{}, second{};
        std::memcpy(&first,bytes,8); std::memcpy(&second,bytes+8,8);
        if (first==a[visit] && second==a[masked]) visitors.push_back(at);
        if (first==a[indirect_async] && second==a[indirect_sync]) indirect.push_back(at);
        if (first==a[direct_async] && second==a[direct_sync]) direct.push_back(at);
        return true;
    });
    if (visitors.size()!=1 || indirect.size()!=3 || direct.size()!=1) {
        message(log,"Object history discovery","visitor/allocator table groups missing or ambiguous");
        return std::nullopt;
    }
    a[visit_slot]=visitors[0]; a[masked_slot]=visitors[0]+8;
    for (std::size_t i{};i<3;++i) {a[upload_slots+i*2]=indirect[i];a[upload_slots+i*2+1]=indirect[i]+8;}
    a[upload_slots+6]=direct[0];a[upload_slots+7]=direct[0]+8;
    if (!validate(img,a)) {
        message(log,"Object history discovery","native call/lock/service/table ABI validation failed");
        return std::nullopt;
    }
    return a;
}
} // namespace object

namespace motion {
enum Index : std::size_t { velocity,lease,registry_lookup,vector_builder,reader_release,
    vector_begin,vector_end,registry,sampler,velocity_slot,constructor_anchor,resource_binding,count };
using Addresses = std::array<std::uintptr_t,count>;
inline constexpr std::array<Location,count> locations{{
    {"velocity_producer",64},{"texture_lease",64},{"resource_lookup",27},{"resource_vector_builder",64},
    {"reader_release",5},{"resource_vector_begin",0},{"resource_vector_end",0},{"resource_registry",0},
    {"temporal_sampler",0},{"velocity_slot",0},{"presentation_constructor",12},{"presentation_resource_binding",54}}};
inline const Pattern constructor_pattern{"c6 87 52 44 00 00 01 b9 b0 db 01 00"};
// This is the separate resource-binding method at presentation slot +0x138.
// The velocity producer at +0x280 releases a lease but does not acquire it.
inline const Pattern resource_binding_pattern{"44 88 4c 24 20 55 53 56 57 41 54 41 55 41 56 41 57 48 8d 6c 24 c8 48 81 ec 38 01 00 00 45 0f b6 f9 49 8b f8 4c 8b e2 4c 8b e9 45 0f b6 90 8d 04 00 00 41 c0 e2 07"};
inline const Pattern release_pattern{"f0 ff 49 40 c3"};
inline const std::array<const Pattern*,5> patterns{&velocity_pattern,&lease_pattern,&registry_pattern,&vector_pattern,&release_pattern};
inline constexpr std::array<std::string_view,5> names{"velocity producer","texture lease","resource lookup","resource vector","reader release"};
inline bool validate(const Image& img,const Addresses& a,dlss::LogSink log = nullptr) {
    const auto fail = [&](const char* reason) {
        message(log,"Packed motion validation",reason);
        return false;
    };
    for (std::size_t i{};i<patterns.size();++i)
        if (!executable(img,a[i],patterns[i]->bytes.size()) || !patterns[i]->at(a[i])) {
            const auto reason=std::string(names[i])+" instruction contract failed";
            return fail(reason.c_str());
        }
    if (relative(img,a[registry_lookup]+6,3,7)!=a[registry] || !writable(img,a[registry]))
        return fail("resource registry reference/storage failed");
    if (relative(img,a[vector_builder],3,7)!=a[vector_end] ||
        relative(img,a[vector_builder]+0xa,3,7)!=a[vector_begin] ||
        a[vector_end]!=a[vector_begin]+8 || !writable(img,a[vector_begin],24) ||
        relative(img,a[vector_builder]+0x6f,3,7)!=a[vector_begin])
        return fail("resource vector begin/end references or storage failed");
    if (!writable(img,a[sampler],0x848)) return fail("validated temporal sampler unavailable");
    if (const auto known=view_history::validated_sampler_address(); known && known!=a[sampler])
        return fail("temporal sampler differs from the validated view-history sampler");
    if (!storage(img,a[velocity_slot]) || !points(a[velocity_slot],a[velocity]))
        return fail("velocity hook slot changed or is outside image storage");
    const auto table=view_history_scan::presentation_table(img,a[constructor_anchor]);
    if (!table || *table+0x280!=a[velocity_slot])
        return fail("presentation constructor/velocity table relationship failed");
    if (!points(*table+0x138,a[resource_binding]) ||
        !executable(img,a[resource_binding],resource_binding_pattern.bytes.size()) ||
        !resource_binding_pattern.at(a[resource_binding]))
        return fail("presentation resource-binding method/table contract failed");
    const auto calls = [&](const std::uintptr_t method) -> std::optional<std::array<unsigned,2>> {
        const auto fn=history_scan::function_containing(img,method);
        if (!fn || img.base+fn->BeginAddress!=method || fn->EndAddress-fn->BeginAddress>0x10000)
            return std::nullopt;
        std::vector<std::uint8_t> bytes(fn->EndAddress-fn->BeginAddress);
        if (!history_scan::read(method,bytes.data(),bytes.size())) return std::nullopt;
        std::array<unsigned,2> counts{};
        for (std::size_t i{};i+5<=bytes.size();++i) if (bytes[i]==0xe8) {
            if (call_to(img,method+i,a[lease])) ++counts[0];
            if (call_to(img,method+i,a[reader_release])) ++counts[1];
        }
        return counts;
    };
    // Bound each check to its actual x64 unwind function. The three texture
    // acquisitions/releases belong to the resource-binding method, while the
    // hooked velocity producer independently uses the same reader release.
    const auto producer_calls=calls(a[velocity]);
    if (!producer_calls || !(*producer_calls)[1])
        return fail("velocity method bounds or reader-release relationship failed");
    const auto binding_calls=calls(a[resource_binding]);
    if (!binding_calls) return fail("resource-binding method unwind bounds/read failed");
    if ((*binding_calls)[0]!=3 || (*binding_calls)[1]!=3) {
        char reason[128]{};
        sprintf_s(reason,"resource-binding lease calls differ: acquire=%u release=%u expected=3/3",
            (*binding_calls)[0],(*binding_calls)[1]);
        return fail(reason);
    }
    return true;
}
inline std::optional<Addresses> discover(const Image& img,dlss::LogSink log) {
    const std::array<const Pattern*,6> discovery_patterns{patterns[0],patterns[1],patterns[2],patterns[3],patterns[4],&constructor_pattern};
    const std::array<std::string_view,6> discovery_names{names[0],names[1],names[2],names[3],names[4],"presentation constructor"};
    const auto code=scan_patterns(img,discovery_patterns,discovery_names,log,"Packed motion discovery");
    if (!code) return std::nullopt;
    Addresses a{}; std::copy_n(code->begin(),5,a.begin()); a[constructor_anchor]=(*code)[5];
    a[vector_end]=relative(img,a[vector_builder],3,7).value_or(0);
    a[vector_begin]=relative(img,a[vector_builder]+0xa,3,7).value_or(0);
    a[registry]=relative(img,a[registry_lookup]+6,3,7).value_or(0);
    const auto table=view_history_scan::presentation_table(img,a[constructor_anchor]);
    if (table) {
        a[velocity_slot]=*table+0x280;
        a[resource_binding]=history_scan::get<std::uintptr_t>(*table+0x138).value_or(0);
    }
    // Reuse the independently verified view sampler cache when available. It
    // need not contain live matrices until render-time shader validation.
    a[sampler]=view_history::validated_sampler_address();
    if (!a[sampler]) {
        const auto identity=history_profile::executable_identity(reinterpret_cast<HMODULE>(img.base));
        if (identity) if (const auto view=history_profile::load(reinterpret_cast<HMODULE>(img.base),*identity)) a[sampler]=view->sampler;
    }
    if (!a[sampler]) a[sampler]=history_scan::temporal_sampler(img).value_or(0);
    if (!validate(img,a,log)) return std::nullopt;
    return a;
}
} // namespace motion

// Only a cache validated during the initial start may authorize interception.
// A fresh complete discovery is persisted and explicitly requests a restart.
template<std::size_t N,class Validate,class Discover>
std::optional<std::array<std::uintptr_t,N>> resolve(const wchar_t* filename,const char* group,
    const std::array<Location,N>& locations,Validate validate,Discover discover,
    dlss::LogSink log,std::atomic<bool>& restart,const bool startup=true) {
    const auto module=GetModuleHandleW(nullptr);
    const auto identity=history_profile::executable_identity(module);
    const auto img=history_scan::image(module);
    if (!identity || !img) {message(log,group,"executable identity unavailable");return std::nullopt;}
    if (startup) if (auto cached=optional_history_profile::load(module,*identity,filename,locations)) {
        if (validate(*img,*cached)) {
            message(log,group,"saved profile validated at startup; live scanning skipped");
            for (std::size_t i{};i<N;++i) location_log(log,group,locations[i].name,(*cached)[i],*img);
            return cached;
        }
        message(log,group,"saved profile failed native ABI validation; rediscovering");
    }
    message(log,group,"scanning executable for native bindings");
    const auto found=discover(*img,log);
    if (!found) return std::nullopt;
    for (std::size_t i{};i<N;++i) location_log(log,group,locations[i].name,(*found)[i],*img);
    if (optional_history_profile::save(module,*identity,filename,locations,*found)) {
        restart.store(true,std::memory_order_release);
        message(log,group,"addresses saved; restart FH6 to enable this history group");
    } else message(log,group,"discovery succeeded but saving the profile failed; hooks remain disabled");
    return std::nullopt;
}
} // namespace xrfb::fh6::optional_history_bindings

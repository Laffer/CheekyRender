#include "pipeline_capture.hpp"
#include "native_shadow_capture.hpp"
#include "fh6_object_history.hpp"
#include "fh6_view_history.hpp"
#include "fh6_object_history_trace.hpp"
#include "fh6_optional_history_bindings.hpp"
#include "afw_quality_capture.hpp"
#include <intrin.h>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <algorithm>
#include <memory>
#include <mutex>
#include <new>
#include <string_view>

namespace xrfb::fh6::object_history {
namespace {
using Context = view_history::GuideOwnership;
using Matrix = std::array<float, 16>;
using Origin = std::array<float, 3>;
using RepairReason = object_trace::RepairReason;
using SelectionReason = object_trace::SelectionReason;
void observe(const bool world, const std::uintptr_t object, const Context owner,
             const RepairReason reason, const std::uint32_t instance = 0,
             const std::uint32_t count = 0, const std::uint32_t limit = 0,
             const std::uint32_t selection = 0xFFFFFFFFU,
             const unsigned char* native = nullptr, const unsigned char* submitted = nullptr) noexcept {
#if XRFB_OBJECT_HISTORY_TRACE
    object_trace::repair(world, object, owner, reason, instance, count, limit, selection, native, submitted);
#endif
}
using WorldFn = void (__fastcall*)(void*, void*, std::uint16_t, bool);
std::atomic<bool> world_upload_installed{};
using BoneFn = void (__fastcall*)(void*, void*, const void*, std::uint32_t);
struct Transform { Matrix matrix{}; Origin origin{}; friend bool operator==(const Transform&, const Transform&) = default; };
struct Entry {
    std::uintptr_t payload{}, parent{};
    std::uint32_t instance{}, count{};
    Context owner{};
    Transform current{}, native_previous{}, selected{};
    bool repaired{}, adjacent_verified{};
};
struct RenderedWorld {
    Context owner{};
    Transform current{}, native_previous{}, selected{}, adjacent_previous{};
    bool valid{}, repaired{}, adjacent_verified{};
};
struct WorldEntry : Entry {
    // Keep the tagged upload inputs even after the next camera is applied.
    // Wheel producers can interpolate their native previous rotation; that
    // value cannot substitute for the actual pose rendered by this eye.
    std::array<RenderedWorld,3> frames{};
};
// Keep recent histories resident when different primitives hash to one bucket.
// This is bounded CPU storage; it does not allocate additional GPU resources.
using HistoryBucket = std::array<Entry, 8>;
using HistoryCache = std::array<HistoryBucket, 4096>;
using WorldCache = std::array<std::array<WorldEntry,8>,4096>;
WorldCache worlds{};
HistoryCache bones{};
struct WorldFrameIndex {
    Context owner{};
    std::vector<WorldEntry*> entries;
    bool complete{};
};
std::array<WorldFrameIndex,3> world_frames{};
std::mutex cache_mutex;
// Bone buckets are independent of the world-frame index. Keep collisions
// under one lock without serializing unrelated uploader jobs or world queries.
struct alignas(64) BoneCacheLock { std::mutex mutex; };
std::array<BoneCacheLock,64> bone_cache_locks{};
std::atomic<bool> enabled{};
std::uintptr_t base{};
namespace binding = optional_history_bindings::object;
binding::Addresses bindings{};
std::atomic<bool> profile_restart_required{};
bool attempted{};
constexpr std::size_t bone_stride = 0xC0, bone_limit = 512;
struct BoneScratch {
    std::atomic_flag busy = ATOMIC_FLAG_INIT;
    std::array<unsigned char, bone_stride * bone_limit> bytes{};
};
std::array<BoneScratch, 4> bone_scratch{};
struct ScratchLease {
    BoneScratch* slot{};
    ScratchLease() noexcept = default;
    bool acquire() noexcept {
        if (slot) return true;
        // Allocate only for workers that actually repair a changed packet.
        // A lease lasts through the native upload; recursive uploads use the
        // bounded shared fallback instead of overwriting the outer packet.
        thread_local std::unique_ptr<BoneScratch> local;
        if (!local) local.reset(new (std::nothrow) BoneScratch);
        if (local && !local->busy.test_and_set(std::memory_order_acquire)) {
            slot = local.get(); return true;
        }
        for (auto& candidate : bone_scratch) {
            if (!candidate.busy.test_and_set(std::memory_order_acquire)) {
                slot = &candidate; return true;
            }
        }
        return false;
    }
    ~ScratchLease() { if (slot) slot->busy.clear(std::memory_order_release); }
    ScratchLease(const ScratchLease&) = delete;
    ScratchLease& operator=(const ScratchLease&) = delete;
};

bool read(const std::uintptr_t address, void* destination, const std::size_t size) noexcept {
    if (!address) return false;
    __try { std::memcpy(destination, reinterpret_cast<const void*>(address), size); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
template<class T> T value(const std::uintptr_t address) noexcept {
    T result{}; static_cast<void>(read(address, &result, sizeof(result))); return result;
}
bool usable(const Context& owner) noexcept {
    return owner.camera.found && owner.camera.token.valid && owner.generation &&
        owner.interval == view_history::MotionInterval::same_eye;
}
bool same(const Context& a, const Context& b) noexcept {
    return usable(a) && usable(b) && a.generation == b.generation &&
        a.camera.token.pointer == b.camera.token.pointer && a.camera.token.index == b.camera.token.index &&
        a.camera.camera_sequence == b.camera.camera_sequence && a.camera.render_id == b.camera.render_id &&
        a.camera.eye == b.camera.eye;
}
bool finite(const Transform& t) noexcept {
    for (const auto f : t.matrix) if (!std::isfinite(f)) return false;
    for (const auto f : t.origin) if (!std::isfinite(f)) return false;
    return true;
}
bool nearby(const Transform& a, const Transform& b) noexcept {
    // Packed matrices are transposed: translation is at 3/7/11. Reject a
    // discontinuity rather than extending a teleport or a recycled primitive.
    double distance{};
    for (std::size_t i{}; i < 3; ++i) {
        const auto delta = static_cast<double>(a.matrix[i * 4 + 3]) + a.origin[i] -
                           static_cast<double>(b.matrix[i * 4 + 3]) - b.origin[i];
        distance += delta * delta;
    }
    return distance < 10000.;
}
std::uint64_t mix(std::uint64_t key) noexcept {
    key ^= key >> 30; key *= 0xBF58476D1CE4E5B9ULL;
    key ^= key >> 27; key *= 0x94D049BB133111EBULL;
    return key ^ (key >> 31);
}
std::uint64_t history_hash(const std::uintptr_t payload, const std::uintptr_t parent,
                           const std::uint32_t instance) noexcept {
    return mix(payload) ^ mix(parent + 0x9E3779B97F4A7C15ULL) ^ mix(instance + 0xD1B54A32D192ED03ULL);
}
void remember_world_frame(WorldEntry& entry, const Context& owner) noexcept {
    // Called with cache_mutex held. Cache entries have stable addresses, but
    // snapshots still qualify each retained sample against the exact owner.
    auto& index = world_frames[owner.camera.render_id % world_frames.size()];
    if (!same(index.owner, owner)) {
        if (index.owner.generation == owner.generation &&
            index.owner.camera.render_id > owner.camera.render_id) return;
        index.entries.clear(); index.owner = owner; index.complete = true;
    }
    if (!index.complete) return;
    try { index.entries.push_back(&entry); }
    catch (...) { index.entries.clear(); index.complete = false; }
}
template<class Cache>
bool select(Cache& table, const std::uintptr_t payload,
            const std::uintptr_t parent, const std::uint32_t instance, const std::uint32_t count,
            const Context& owner, const Transform& current, const Transform& previous,
            Transform& output, std::uint32_t* reason = nullptr,
            const std::uint64_t* prepared_hash = nullptr) noexcept {
    const auto explain = [reason](const SelectionReason why) { if (reason) *reason = static_cast<std::uint32_t>(why); };
    if (!usable(owner) || !finite(current) || !finite(previous) || !nearby(current, previous)) {
        explain(SelectionReason::invalid_transform); return false;
    }
    // Mix the complete addresses instead of only their low page/offset bits.
    // Resolve an exact primitive first; retain N/N-1/N-2 entries on collisions.
    const auto hash = prepared_hash ? *prepared_hash : history_hash(payload, parent, instance);
    auto& bucket = table[hash % table.size()];
    typename Cache::value_type::value_type* slot{};
    for (auto& candidate : bucket) {
        if (candidate.payload == payload && candidate.parent == parent && candidate.instance == instance) {
            slot = &candidate; break;
        }
        const auto expired = !candidate.payload || candidate.owner.generation != owner.generation;
        const auto old = owner.camera.render_id > candidate.owner.camera.render_id &&
            owner.camera.render_id - candidate.owner.camera.render_id > 2;
        if (expired) {
            if (!slot || (slot->payload && slot->owner.generation == owner.generation)) slot = &candidate;
        } else if (old && (!slot || (slot->payload && slot->owner.generation == owner.generation &&
                                    candidate.owner.camera.render_id < slot->owner.camera.render_id))) slot = &candidate;
    }
    if (!slot) {
        // A full live bucket falls back without destroying another eye's
        // recent history. It must never borrow a different primitive's bytes.
        explain(SelectionReason::cache_full); return false;
    }
    auto& entry = *slot;
    const auto match = entry.payload == payload && entry.parent == parent && entry.instance == instance &&
        entry.count == count && entry.owner.generation == owner.generation;
    if constexpr (requires { entry.frames; }) {
        if (!match) {
            entry = {}; entry.payload = payload; entry.parent = parent;
            entry.instance = instance; entry.count = count; entry.owner = owner;
        }
        auto& frame = entry.frames[owner.camera.render_id % entry.frames.size()];
        if (same(frame.owner, owner)) {
            if (frame.valid && frame.current == current && frame.native_previous == previous && !owner.reset) {
                if (frame.repaired) { explain(SelectionReason::selected); output = frame.selected; }
                else explain(SelectionReason::frame_gap);
                return frame.repaired;
            }
            frame.valid = false;
            explain(owner.reset ? SelectionReason::reset : SelectionReason::repeated_changed);
            return false;
        }
        // A deferred upload must not overwrite a newer owner occupying this
        // bounded ring. Exact render/token intervals qualify both references.
        if (frame.owner.generation == owner.generation &&
            frame.owner.camera.render_id > owner.camera.render_id) {
            explain(SelectionReason::frame_gap); return false;
        }
        const RenderedWorld* adjacent{};
        const RenderedWorld* same_eye{};
        if (!owner.reset) for (const auto& saved : entry.frames) {
            if (!saved.valid || saved.owner.reset || saved.owner.generation != owner.generation ||
                owner.camera.render_id <= saved.owner.camera.render_id ||
                owner.camera.token.index <= saved.owner.camera.token.index || !nearby(current, saved.current)) continue;
            const auto render_delta = owner.camera.render_id - saved.owner.camera.render_id;
            const auto token_delta = owner.camera.token.index - saved.owner.camera.token.index;
            if (render_delta == 1 && token_delta == 1 && saved.owner.camera.eye != owner.camera.eye) adjacent = &saved;
            if (render_delta == 2 && token_delta == 2 && saved.owner.camera.eye == owner.camera.eye) same_eye = &saved;
        }
        RenderedWorld next{};
        next.owner = owner; next.current = current; next.native_previous = previous;
        next.selected = previous; next.valid = !owner.reset;
        if (same_eye) {
            next.selected = same_eye->current; next.repaired = true;
        } else if (adjacent && previous == adjacent->current) {
            // Preserve the validated native bootstrap while the observed N-2
            // sample is warming up. Subsequent selections use actual N-2.
            next.selected = adjacent->native_previous; next.repaired = true;
        }
        if (adjacent && next.repaired) {
            next.adjacent_previous = adjacent->current; next.adjacent_verified = true;
        }
        frame = next;
        if (next.valid && next.repaired && next.adjacent_verified) remember_world_frame(entry, owner);
        if (owner.camera.render_id >= entry.owner.camera.render_id) {
            entry.owner = owner; entry.current = current; entry.native_previous = previous;
            entry.selected = next.selected; entry.repaired = next.repaired;
            entry.adjacent_verified = next.adjacent_verified;
        }
        explain(next.repaired ? SelectionReason::selected : owner.reset ? SelectionReason::reset :
                adjacent ? SelectionReason::previous_not_adjacent : SelectionReason::frame_gap);
        if (next.repaired) output = next.selected;
        return next.repaired;
    }
    if (match && same(entry.owner, owner)) {
        if (entry.current == current && entry.native_previous == previous && entry.repaired && !owner.reset) {
            explain(SelectionReason::selected); output = entry.selected; return true;
        }
        explain(owner.reset ? SelectionReason::reset : SelectionReason::repeated_changed);
        return false; // A repeated token cannot advance or replace the cache.
    }
    bool repaired{}, adjacent_verified{};
    auto selected = previous;
    explain(!match ? SelectionReason::key_changed : owner.reset || entry.owner.reset ?
            SelectionReason::reset : previous != entry.current ? SelectionReason::previous_not_adjacent :
            SelectionReason::frame_gap);
    if (match && !owner.reset && !entry.owner.reset && previous == entry.current) {
        const auto delta = owner.camera.token.index - entry.owner.camera.token.index;
        const auto render_delta = owner.camera.render_id - entry.owner.camera.render_id;
        if (delta == 1 && render_delta == 1 && owner.camera.eye != entry.owner.camera.eye) {
            selected = entry.native_previous; repaired = adjacent_verified = true;
        } else if (delta == 2 && render_delta == 2 && owner.camera.eye == entry.owner.camera.eye) {
            // A skipped regeneration can leave an unchanged primitive already
            // equal to the desired N-2 state. Do not extend it to N-3.
            selected = entry.current; repaired = true;
        }
    }
    static_cast<Entry&>(entry) = {payload, parent, instance, count, owner, current, previous, selected, repaired, adjacent_verified};
    if (repaired) { explain(SelectionReason::selected); output = selected; }
    return repaired;
}
using VisitFn = void (__fastcall*)(void*, void*, void*);
using MaskedVisitFn = void (__fastcall*)(void*, void*, void*, std::uint16_t);
using LockFn = void (__fastcall*)(void*);
struct Range { const void* bytes{}; std::uint64_t size{}, reserved{}; };
struct Ranges { const Range* data{}; std::uint64_t count{}; };
using UploadFn = void* (__fastcall*)(void*, void*, const Ranges*);

struct NativeLock {
    void* address{};
    __declspec(guard(nocf)) explicit NativeLock(const std::uintptr_t candidate) noexcept {
        // Same optional per-object/per-upload lock used by 708E00/709370.
        if (value<std::uintptr_t>(candidate)) {
            address = reinterpret_cast<void*>(candidate);
            reinterpret_cast<LockFn>(value<std::uintptr_t>(bindings[binding::lock_acquire]))(address);
        }
    }
    __declspec(guard(nocf)) ~NativeLock() {
        if (address) reinterpret_cast<LockFn>(value<std::uintptr_t>(bindings[binding::lock_release]))(address);
    }
    NativeLock(const NativeLock&) = delete;
    NativeLock& operator=(const NativeLock&) = delete;
};
struct Capture {
    Context owner{};
    std::uintptr_t world{}, bone{};
    std::uint32_t world_uploaded{}, bone_uploaded{};
    bool forced{}, alternate{};
};
Capture capture(const void* task, const std::uintptr_t object) noexcept {
    Capture result{};
    if (!enabled.load(std::memory_order_acquire)) return result;
#if XRFB_OBJECT_HISTORY_TRACE
    if (object_trace::sampled_instance(object) != 0xFFFFFFFFU) {
        view_history::UploadDiagnostic diagnostic{};
        result.owner = view_history::upload_history(&diagnostic);
        object_trace::gate(object, diagnostic);
    } else result.owner = view_history::upload_history();
#else
    result.owner = view_history::upload_history();
#endif
    if (!usable(result.owner)) return result;
    result.world = value<std::uintptr_t>(object + 0x38);
    result.bone = value<std::uintptr_t>(object + 0x48);
    result.world_uploaded = value<std::uint32_t>(result.world + 0x14);
    result.bone_uploaded = value<std::uint32_t>(object + 0x90);
    result.forced = value<unsigned char>(reinterpret_cast<std::uintptr_t>(task) + 8) != 0;
    result.alternate = value<std::uintptr_t>(object + 0x98) != 0;
    return result;
}
std::uint32_t vector_count(const std::uintptr_t vector, const std::uint32_t stride) noexcept {
    const auto begin = value<std::uintptr_t>(vector), end = value<std::uintptr_t>(vector + 8);
    if (!begin || end < begin || (end - begin) % stride || (end - begin) / stride > bone_limit) return 0;
    return static_cast<std::uint32_t>((end - begin) / stride);
}
bool select_packet(const std::uintptr_t payload, const std::uint32_t instance,
                   const std::uint32_t count, const Context& owner,
                   std::array<unsigned char, 0x190>& packet, std::uint32_t* reason = nullptr) noexcept {
    Transform current{}, previous{}, selected{};
    std::memcpy(current.matrix.data(), packet.data() + 0xC0, 64);
    std::memcpy(current.origin.data(), packet.data() + 0x100, 12);
    std::memcpy(previous.matrix.data(), packet.data() + 0x120, 64);
    std::memcpy(previous.origin.data(), packet.data() + 0x160, 12);
    std::lock_guard guard{cache_mutex};
    if (!select(worlds, payload, value<std::uintptr_t>(payload + 0x18), instance,
                count, owner, current, previous, selected, reason) || selected == previous) return false;
    std::memcpy(packet.data() + 0x120, selected.matrix.data(), 64);
    std::memcpy(packet.data() + 0x160, selected.origin.data(), 12);
    return true;
}
using AllocatorUploadFn = void (__fastcall*)(void*, void*, const Ranges*);
std::uintptr_t allocator_target(const void* self, const bool asynchronous) noexcept {
    const auto table = value<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(self));
    const auto slot = table + (asynchronous ? 0x10 : 0x18);
    for (std::size_t i{}; i < 8; ++i)
        if (bindings[binding::upload_slots+i] == slot)
            return bindings[binding::upload_targets[i]];
    return 0; // Only the validated allocator tables may reach our adapter.
}
__declspec(guard(nocf)) void upload_world(void* self, void* destination, const Ranges* incoming,
                                        const bool asynchronous, const std::uintptr_t caller,
                                        const std::uintptr_t producer) {
    const auto original = reinterpret_cast<AllocatorUploadFn>(allocator_target(self, asynchronous));
    if (!original) return;
    // Identify the packet from verified native call paths, never from byte size
    // alone. Other allocators/material/geometry uploads use these vtables too.
    const bool path = asynchronous ? caller == (bindings[binding::async] + 0x32) && producer == (bindings[binding::producer] + 0xe7) :
        caller == (bindings[binding::sync] + 0x32) && (producer == (bindings[binding::producer] + 0xee) || producer == (bindings[binding::direct_producer] + 0x3d));
    const auto service = value<std::uintptr_t>(bindings[binding::service]);
    if (!path || !enabled.load(std::memory_order_acquire) ||
        value<std::uintptr_t>(service + 0x18) != reinterpret_cast<std::uintptr_t>(self)) {
        original(self, destination, incoming); return;
    }
    const auto before = view_history::upload_history();
    const auto owned = usable(before);
    if (!owned && !afw::quality_capture::recording_packets()) {
        original(self, destination, incoming); return;
    }
    Ranges ranges{}; Range range{};
    std::array<unsigned char, 0x190> native{}, selected{};
    if (!read(reinterpret_cast<std::uintptr_t>(incoming), &ranges, sizeof(ranges)) || ranges.count != 1 ||
        !read(reinterpret_cast<std::uintptr_t>(ranges.data), &range, sizeof(range)) ||
        range.size != native.size() || range.reserved != 0 ||
        !read(reinterpret_cast<std::uintptr_t>(range.bytes), native.data(), native.size())) {
        original(self, destination, incoming); return;
    }
    const auto buffer = reinterpret_cast<std::uintptr_t>(destination);
    const auto allocation_identity = value<std::uint64_t>(buffer + 0x10);
    selected = native;
    std::uint32_t reason = static_cast<std::uint32_t>(SelectionReason::invalid_transform);
    bool changed{};
    if (owned && allocation_identity && same(before, view_history::upload_history())) {
        Transform current{}, previous{}, chosen{};
        std::memcpy(current.matrix.data(), native.data() + 0xC0, 64);
        std::memcpy(current.origin.data(), native.data() + 0x100, 12);
        std::memcpy(previous.matrix.data(), native.data() + 0x120, 64);
        std::memcpy(previous.origin.data(), native.data() + 0x160, 12);
        std::lock_guard guard{cache_mutex};
        // This buffer/allocation pair is the native destination, not a guessed
        // transform owner. Retained rendered poses have exact eye/frame tags;
        // reset, reuse, gaps and repeated changes still reject selection.
        if (select(worlds, buffer, allocation_identity, 0, 1, before, current, previous, chosen, &reason) && chosen != previous) {
            std::memcpy(selected.data() + 0x120, chosen.matrix.data(), 64);
            std::memcpy(selected.data() + 0x160, chosen.origin.data(), 12);
            changed = true;
        }
    }
    const auto stable = owned && same(before, view_history::upload_history());
    if (owned && !stable && allocation_identity) {
        std::lock_guard guard{cache_mutex};
        const auto hash = mix(buffer) ^ mix(allocation_identity + 0x9E3779B97F4A7C15ULL) ^ mix(0xD1B54A32D192ED03ULL);
        for (auto& entry : worlds[hash % worlds.size()])
            if (entry.payload == buffer && entry.parent == allocation_identity)
                for (auto& frame : entry.frames) if (same(frame.owner, before)) frame.valid = false;
    }
    const bool repaired = changed && stable;
    if (repaired) {
        const Range private_range{selected.data(), selected.size(), 0};
        const Ranges private_ranges{&private_range, 1};
        // Both native paths copy this stack span before returning (709370
        // itself uses a stack packet for synchronous and queued uploads).
        original(self, destination, &private_ranges);
    } else original(self, destination, incoming);
    afw::pipeline_capture::packet(before.camera.render_id,"world-uploader",buffer,native.data(),repaired?selected.data():nullptr,native.size());
    afw::quality_capture::world_packet(buffer, 0, 1, producer - base, before, reason,
        producer == (bindings[binding::direct_producer] + 0x3d), repaired, stable, native.data(),
        repaired ? selected.data() : native.data());
}
__declspec(noinline) __declspec(guard(nocf)) void __fastcall upload_sync(void* self, void* destination, const Ranges* ranges) {
    const auto caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
    std::uintptr_t producer{};
    // Verified 108C600 saves one register and allocates 0x30 stack bytes.
    // Only read its caller slot when our immediate return address matches it.
    if (caller == (bindings[binding::sync] + 0x32))
        static_cast<void>(read(reinterpret_cast<std::uintptr_t>(_AddressOfReturnAddress()) + 0x40, &producer, sizeof(producer)));
    upload_world(self, destination, ranges, false, caller, producer);
}
__declspec(noinline) __declspec(guard(nocf)) void __fastcall upload_async(void* self, void* destination, const Ranges* ranges) {
    const auto caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
    std::uintptr_t producer{};
    if (caller == (bindings[binding::async] + 0x32))
        static_cast<void>(read(reinterpret_cast<std::uintptr_t>(_AddressOfReturnAddress()) + 0x40, &producer, sizeof(producer)));
    upload_world(self, destination, ranges, true, caller, producer);
}

__declspec(guard(nocf)) void repair_world(const std::uintptr_t object, const Capture& before) {
    // The native allocator intercepts the actual cached/direct world upload.
    // Keep the visitor fallback when upload slots are unavailable; never apply
    // a second world repair or issue a redundant upload on covered paths.
    if (world_upload_installed.load(std::memory_order_acquire)) return;
    const auto payload = before.world;
    if (!payload || value<std::uintptr_t>(object + 0x38) != payload) {
        observe(true, object, before.owner, RepairReason::payload_changed); return;
    }
    if (value<std::uint32_t>(payload + 0x14) != value<std::uint32_t>(payload + 0x10)) {
        observe(true, object, before.owner, RepairReason::revision_mismatch); return;
    }
    if (before.world_uploaded == value<std::uint32_t>(payload + 0x14)) {
        observe(true, object, before.owner, RepairReason::not_regenerated); return;
    }
    const auto index = value<std::uint32_t>(payload + 0x78);
    if (index > 1) { observe(true, object, before.owner, RepairReason::invalid_vectors); return; }
    const auto count = vector_count(payload + 0xA0 + index * 24, 64);
    const auto cache_count = vector_count(payload + 0x100, 0x50);
    if (!count) { observe(true, object, before.owner, RepairReason::invalid_vectors); return; }
    if (cache_count < count) {
        observe(true, object, before.owner, RepairReason::cache_short, 0, count, cache_count); return;
    }
    if (
        vector_count(payload + 0xD0 + index * 24, 64) < count ||
        vector_count(payload + 0xD0 + (index ^ 1U) * 24, 64) < count ||
        !value<std::uintptr_t>(payload + 0x60)) {
        observe(true, object, before.owner, RepairReason::invalid_vectors, 0, count, cache_count); return;
    }
    const auto entries = value<std::uintptr_t>(payload + 0x100);
    for (std::uint32_t instance{}; instance < count; ++instance) {
        const auto entry = entries + instance * 0x50;
        NativeLock lock{entry + 0x28};
        const auto revision = value<std::uint32_t>(payload + 0x10);
        const auto destination = value<std::uintptr_t>(entry + 8);
        if (!destination || !value<std::uintptr_t>(entry + 0x18)) {
            observe(true, object, before.owner, RepairReason::missing_destination, instance, count, cache_count); continue;
        }
        if (value<std::uint32_t>(entry) != revision) {
            observe(true, object, before.owner, RepairReason::revision_mismatch, instance, count, cache_count); continue;
        }
        if (!same(before.owner, view_history::upload_history())) {
            observe(true, object, before.owner, RepairReason::context_changed, instance, count, cache_count); continue;
        }
        std::array<unsigned char, 0x190> packet{};
        reinterpret_cast<WorldFn>(bindings[binding::world])(reinterpret_cast<void*>(payload), packet.data(),
                                                static_cast<std::uint16_t>(instance), false);
#if XRFB_OBJECT_HISTORY_TRACE
        const auto tracing = instance == 0 && object_trace::sampled_instance(object) != 0xFFFFFFFFU;
        std::array<unsigned char, 0x190> native_packet{};
        if (tracing) native_packet = packet;
        std::uint32_t selection = 0xFFFFFFFFU;
        const auto changed = select_packet(payload, instance, count, before.owner, packet, tracing ? &selection : nullptr);
        const auto report = [&](const RepairReason reason, const unsigned char* submitted = nullptr) {
            if (tracing) observe(true, object, before.owner, reason, instance, count, cache_count, selection, native_packet.data(), submitted);
        };
#else
        const auto changed = select_packet(payload, instance, count, before.owner, packet);
        const auto report = [](RepairReason, const unsigned char* = nullptr) {};
#endif
        if (!changed) {
#if XRFB_OBJECT_HISTORY_TRACE
            report(selection == static_cast<std::uint32_t>(SelectionReason::selected) ? RepairReason::unchanged : RepairReason::selection_failed);
#endif
            continue;
        }
        if (value<std::uint32_t>(payload + 0x10) != revision) { report(RepairReason::revision_mismatch); continue; }
        if (!same(before.owner, view_history::upload_history())) { report(RepairReason::context_changed); continue; }
        // Publish the corrected packet while the visitor still owns this
        // object's upload phase. This is the same stack-span upload as 709370;
        // the native uploader copies the bytes before returning.
        const Range range{packet.data(), packet.size(), 0};
        const Ranges ranges{&range, 1};
        std::uintptr_t result{};
        reinterpret_cast<UploadFn>(bindings[binding::sync])(reinterpret_cast<void*>(destination), &result, &ranges);
        report(RepairReason::submitted, packet.data());
    }
}
__declspec(guard(nocf)) void repair_bones(const std::uintptr_t object, const Capture& before) {
    if (!before.bone || value<std::uintptr_t>(object + 0x48) != before.bone) {
        observe(false, object, before.owner, RepairReason::payload_changed); return;
    }
    if (before.alternate || value<std::uintptr_t>(object + 0x98)) {
        observe(false, object, before.owner, RepairReason::alternate_pose); return;
    }
    if (!value<std::uint32_t>(object + 0x188) || !value<std::uintptr_t>(object + 0xE0)) {
        observe(false, object, before.owner, RepairReason::inactive_geometry); return;
    }
    NativeLock lock{object + 0xA8};
    const auto descriptor = object + 0x170, parent = value<std::uintptr_t>(object + 0x28);
    if (!parent || value<std::uint32_t>(descriptor + 0x1C) != bone_stride ||
        value<unsigned char>(descriptor + 0x30) != 1) {
        observe(false, object, before.owner, RepairReason::unsupported_descriptor); return;
    }
    if (value<std::uint32_t>(object + 0x90) != value<std::uint32_t>(before.bone + 0x10)) {
        observe(false, object, before.owner, RepairReason::revision_mismatch); return;
    }
    if (!before.forced && before.bone_uploaded == value<std::uint32_t>(object + 0x90)) {
        observe(false, object, before.owner, RepairReason::not_regenerated); return;
    }
    if (!same(before.owner, view_history::upload_history())) {
        observe(false, object, before.owner, RepairReason::context_changed); return;
    }
    const auto count = vector_count(object + 0x1D8, bone_stride);
    const auto metadata_count = vector_count(parent + 0x90, 0x28);
    if (!count || !metadata_count) {
        observe(false, object, before.owner, !count ? RepairReason::invalid_vectors : RepairReason::metadata_invalid, 0, count, metadata_count); return;
    }
    const auto upload_count = (std::min)(count, metadata_count);
    ScratchLease scratch;
    const auto native_begin = value<std::uintptr_t>(object + 0x1D8);
    bool changed{};
#if XRFB_OBJECT_HISTORY_TRACE
    std::array<std::uint32_t, bone_limit> selections{};
    const auto sampled = object_trace::sampled_instance(object);
#endif
    {
        for (std::uint32_t instance{}; instance < upload_count; ++instance) {
            std::array<unsigned char, bone_stride> native_packet{};
            if (!read(native_begin + instance * bone_stride, native_packet.data(), native_packet.size())) {
                observe(false, object, before.owner, RepairReason::scratch_read_failed, 0, count, upload_count); return;
            }
            Transform current{}, previous{}, selected{};
            std::memcpy(current.matrix.data(), native_packet.data(), 64);
            std::memcpy(previous.matrix.data(), native_packet.data() + 0x80, 64);
#if XRFB_OBJECT_HISTORY_TRACE
            auto* selection = sampled != 0xFFFFFFFFU && (instance == 0 || instance == sampled) ? &selections[instance] : nullptr;
#else
            std::uint32_t* selection = nullptr;
#endif
            const auto hash = history_hash(before.bone, parent, instance);
            bool repaired{};
            {
                std::lock_guard guard{bone_cache_locks[(hash % bones.size()) % bone_cache_locks.size()].mutex};
                repaired = select(bones, before.bone, parent, instance, upload_count, before.owner,
                                  current, previous, selected, selection, &hash);
            }
            if (repaired && selected != previous) {
                // Static packets still advance their verified observation, but
                // do not occupy a private buffer while waiting for cache work.
                if (!scratch.slot) {
                    if (!scratch.acquire()) {
                        observe(false, object, before.owner, RepairReason::scratch_busy, 0, count, upload_count); return;
                    }
                    if (!read(native_begin, scratch.slot->bytes.data(), upload_count * bone_stride)) {
                        observe(false, object, before.owner, RepairReason::scratch_read_failed, 0, count, upload_count); return;
                    }
                }
                std::memcpy(scratch.slot->bytes.data() + instance * bone_stride + 0x80, selected.matrix.data(), 64); changed = true;
            }
        }
    }
    const auto context_stable = !changed || same(before.owner, view_history::upload_history());
    if(afw::pipeline_capture::matches(before.owner.camera.render_id))for(std::uint32_t instance=0;instance<upload_count;++instance)
        afw::pipeline_capture::packet(before.owner.camera.render_id,"bone-uploader",before.bone+instance*bone_stride,
            reinterpret_cast<const void*>(native_begin+instance*bone_stride),changed && context_stable?scratch.slot->bytes.data()+instance*bone_stride:nullptr,bone_stride);
    if (changed && context_stable)
        reinterpret_cast<BoneFn>(bindings[binding::bone])(reinterpret_cast<void*>(descriptor), nullptr,
                                                 scratch.slot->bytes.data(), upload_count);
#if XRFB_OBJECT_HISTORY_TRACE
    if (sampled != 0xFFFFFFFFU) for (const auto instance : std::array<std::uint32_t, 2>{0, sampled}) {
        if (instance >= upload_count || (instance == 0 && sampled == 0)) continue;
        const auto reason = changed && context_stable ? RepairReason::submitted : changed ? RepairReason::context_changed :
            selections[instance] == static_cast<std::uint32_t>(SelectionReason::selected) ? RepairReason::unchanged : RepairReason::selection_failed;
        observe(false, object, before.owner, reason, instance, count, upload_count, selections[instance],
                reinterpret_cast<const unsigned char*>(native_begin + instance * bone_stride),
                changed && context_stable ? scratch.slot->bytes.data() + instance * bone_stride : nullptr);
    }
    // When the fixed sample is root, emit it once rather than twice.
    if (sampled == 0) {
        const auto reason = changed && context_stable ? RepairReason::submitted : changed ? RepairReason::context_changed :
            selections[0] == static_cast<std::uint32_t>(SelectionReason::selected) ? RepairReason::unchanged : RepairReason::selection_failed;
        observe(false, object, before.owner, reason, 0, count, upload_count, selections[0],
                reinterpret_cast<const unsigned char*>(native_begin), changed && context_stable ? scratch.slot->bytes.data() : nullptr);
    }
#endif
}
void repair(const std::uintptr_t object, const Capture& before) {
    if (!usable(before.owner) || !same(before.owner, view_history::upload_history())) {
        const auto reason = usable(before.owner) ? RepairReason::context_changed : RepairReason::no_owner;
        observe(true, object, before.owner, reason); observe(false, object, before.owner, reason); return;
    }
    repair_bones(object, before);
    repair_world(object, before);
}
__declspec(guard(nocf)) void __fastcall visit(void* task, void* context, void* object) {
    const auto address = reinterpret_cast<std::uintptr_t>(object);
    const auto before = capture(task, address);
    reinterpret_cast<VisitFn>(bindings[binding::visit])(task, context, object);
    repair(address, before);
}
__declspec(guard(nocf)) void __fastcall masked_visit(void* task, void* context, void* object, std::uint16_t mask) {
    const auto address = reinterpret_cast<std::uintptr_t>(object);
    const auto selected = (value<std::uint16_t>(value<std::uintptr_t>(address + 0x28) + 0x1C) & mask) != 0;
    const auto before = selected ? capture(task, address) : Capture{};
    reinterpret_cast<MaskedVisitFn>(bindings[binding::masked])(task, context, object, mask);
    if (selected) repair(address, before);
}
struct Hook { std::uintptr_t slot{}, target{}; void* replacement{}; bool installed{}; };
std::array<Hook, 2> hooks{};
std::array<Hook, 8> upload_hooks{};
bool same_pose(const Transform& a, const Transform& b) noexcept {
    // Native position/motion reads three affine rows, not the fourth packet
    // row. Origin rebasing and unused-row changes do not move a surface.
    for (unsigned row{}; row < 3; ++row) {
        for (unsigned col{}; col < 3; ++col) {
            const auto i = row * 4 + col;
            if (std::abs(a.matrix[i] - b.matrix[i]) > 1e-6F) return false;
        }
        const auto translation = double(a.matrix[row * 4 + 3]) + a.origin[row] -
                                 double(b.matrix[row * 4 + 3]) - b.origin[row];
        if (std::abs(translation) > 1e-4) return false;
    }
    return true;
}
bool upload_abi() noexcept {
    for (const auto& hook : upload_hooks)
        if (value<std::uintptr_t>(base+hook.slot) != base+hook.target) return false;
    return true;
}
bool exchange(Hook& hook, const bool install) noexcept {
    auto* slot = reinterpret_cast<void**>(base + hook.slot);
    DWORD old{};
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
    auto* expected = install ? reinterpret_cast<void*>(base + hook.target) : hook.replacement;
    auto* replacement = install ? hook.replacement : reinterpret_cast<void*>(base + hook.target);
    const auto previous = InterlockedCompareExchangePointer(slot, replacement, expected);
    DWORD ignored{}; static_cast<void>(VirtualProtect(slot, sizeof(void*), old, &ignored));
    if (previous != expected) return false;
    hook.installed = install; return true;
}
bool supported(const dlss::LogSink log) {
    const auto found = optional_history_bindings::resolve(
        L"fh6-object-history-profile.ini", "Object history", binding::locations,
        binding::validate, binding::discover, log, profile_restart_required);
    if (!found) return false;
    bindings = *found;
    base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    hooks = {{{bindings[binding::visit_slot]-base,bindings[binding::visit]-base,reinterpret_cast<void*>(&visit)},
              {bindings[binding::masked_slot]-base,bindings[binding::masked]-base,reinterpret_cast<void*>(&masked_visit)}}};
    for (std::size_t i{}; i < upload_hooks.size(); ++i)
        upload_hooks[i] = {bindings[binding::upload_slots+i]-base,
            bindings[binding::upload_targets[i]]-base,
            (i & 1U) ? reinterpret_cast<void*>(&upload_sync) : reinterpret_cast<void*>(&upload_async)};
    return true;
}

} // namespace
void snapshot(const Context owner, RigidSnapshot& output) noexcept {
    output.count = 0; output.complete = false; output.owner = {}; output.guides.clear();
    if (!enabled.load(std::memory_order_acquire) || !usable(owner) || owner.reset ||
        !same(owner, view_history::guides(owner.camera))) return;
    output.owner = owner;
    try {
        std::lock_guard guard{cache_mutex};
        const auto& index = world_frames[owner.camera.render_id % world_frames.size()];
        if (!index.complete || !same(index.owner, owner)) return;
        output.guides.reserve(index.entries.size());
        for (const auto* saved : index.entries) {
            const auto& entry = *saved;
            const auto& frame = entry.frames[owner.camera.render_id % entry.frames.size()];
            if (!frame.valid || !frame.repaired || !frame.adjacent_verified || !same(frame.owner, owner) ||
                !entry.payload || !entry.parent || !finite(frame.current) || !finite(frame.adjacent_previous) ||
                !finite(frame.selected) || !nearby(frame.current, frame.adjacent_previous) ||
                !nearby(frame.current, frame.selected)) continue;
            if (same_pose(frame.current, frame.adjacent_previous) && same_pose(frame.current, frame.selected)) continue;
            output.guides.push_back({entry.payload, entry.parent, entry.instance,
                {frame.current.matrix, frame.current.origin},
                {frame.adjacent_previous.matrix, frame.adjacent_previous.origin},
                {frame.selected.matrix, frame.selected.origin}});
        }
    } catch (...) {
        output.guides.clear(); return;
    }
    // DLSS consumes a previously committed owner, not whichever camera happens
    // to be live now. Retain/reset by that owner's generation and exact tags.
    if (same(owner, view_history::guides(owner.camera))) {
        output.count = static_cast<std::uint32_t>(output.guides.size()); output.complete = true;
    } else { output.guides.clear(); output.owner = {}; }
}
bool active() noexcept { return enabled.load(std::memory_order_acquire); }
bool restart_required() noexcept { return profile_restart_required.load(std::memory_order_acquire); }
void start(const dlss::LogSink log) noexcept {
    if (attempted) return;
    attempted = true;
    try {
        if (!supported(log)) {
            if (log && !restart_required()) log("AFW object output repair unavailable: native binding discovery incomplete; VR remains enabled");
            return;
        }
    } catch (...) {
        if (log) log("Object history discovery failed; native hooks remain disabled");
        return;
    }
    afw::shadow_capture::start_temporal_experiment(log);
    for (auto& hook : hooks) {
        if (!exchange(hook, true)) {
            for (auto& installed : hooks) if (installed.installed) static_cast<void>(exchange(installed, false));
            if (log) log("AFW object output repair unavailable: native visitor slot changed"); return;
        }
    }
    bool uploaded = upload_abi();
    if (uploaded) for (auto& hook : upload_hooks) {
        if (!exchange(hook, true)) { uploaded = false; break; }
    }
    if (!uploaded) for (auto& hook : upload_hooks)
        if (hook.installed) static_cast<void>(exchange(hook, false));
    world_upload_installed.store(uploaded, std::memory_order_release);
    enabled.store(true, std::memory_order_release);
    if (log) log(uploaded ?
        "AFW same-eye world output repair installed through native upload vtable slots; cached/direct buffer uploads; game instructions unchanged" :
        "AFW same-eye object GPU output repair installed through native visitors; upload slots unavailable, using visitor fallback");
}
#if XRFB_OBJECT_HISTORY_TRACE
void* installed_visitor_hook(const std::uintptr_t slot) noexcept {
    if (!enabled.load(std::memory_order_acquire)) return nullptr;
    for (const auto& hook : hooks) if (hook.installed && hook.slot == slot) return hook.replacement;
    return nullptr;
}
#endif
} // namespace xrfb::fh6::object_history

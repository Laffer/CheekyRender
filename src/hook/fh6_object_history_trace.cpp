#include "fh6_object_history_trace.hpp"
#include "fh6_object_history.hpp"

#if XRFB_OBJECT_HISTORY_TRACE
#include "fh6_profile_discovery.hpp"
#include "xrfb/frame_transport_protocol.hpp"
#include <appmodel.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string_view>

namespace xrfb::fh6::object_trace {
namespace {
using Identity = view_history::Identity;
using Matrix = std::array<unsigned char, 64>;
using VisitFn = void (__fastcall*)(void*, void*, void*);
using MaskedVisitFn = void (__fastcall*)(void*, void*, void*, std::uint16_t);
struct Event {
    Identity before{}, after{};
    std::uint64_t sequence{}, qpc{}, object{}, context{}, payload{}, count{}, frame_before{}, frame_after{};
    std::uint32_t thread{}, revision_before{}, revision_after{}, uploaded_before{}, uploaded_after{}, index{}, instance{}, reads{};
    std::uint32_t kind{}, source_override{}, forced{}, stable{};
    std::uint64_t world_payload{}, world_count{};
    std::uint32_t world_index{}, world_revision_before{}, world_revision_after{}, world_uploaded_before{}, world_uploaded_after{}, world_gpu_revision{}, world_gpu_bound{};
    // Object: source current/previous, packed current/previous, two origins.
    // Constants: native current/previous view and projection, SL reprojection.
    std::array<Matrix, 8> matrices{};
    std::array<unsigned char, 32> origins{};
    std::array<unsigned char, 32> world_origins{};
    std::array<unsigned char, 8> jitter{};
    std::uint32_t repair_reason{}, selection_reason{}, repair_limit{}, constants_seen{}, constants_committed{}, previous_mismatch{0xFFFFFFFFU}, packet_size{};
    std::uint64_t history_generation{}, camera_record{}, repair_parent{};
    std::array<unsigned char, 0x190> native_packet{}, submitted_packet{};
};
struct Owner {
    std::uintptr_t object{}, payload{}; std::uint64_t frame{}; std::uint32_t instance{}; bool dynamic{};
    Identity diagnostic_camera{}; std::uint32_t diagnostic_mask{};
    std::uint64_t last_motion{}; std::uint32_t motion_samples{};
};
struct Hook { std::uintptr_t slot{}, target{}; void* replacement{}; };
std::array<Event, 1024> events{};
std::array<Owner, 16> owners{};
SRWLOCK queue_lock = SRWLOCK_INIT;
std::uint64_t read_cursor{}, write_cursor{}, frequency{};
std::atomic<std::uint64_t> sequence{}, dropped{}, begin_ticks{};
std::atomic<bool> ready{}, finished{}, afw_active{};
std::uintptr_t base{};
view_history::RequestReader requested{};
dlss::LogSink log_sink{};
HANDLE file{INVALID_HANDLE_VALUE};
bool started{}, footer_written{};
constexpr std::uint64_t event_limit = 24000;
constexpr std::uint64_t seconds = 8;
constexpr std::array<Hook, 2> hooks{{
    {0x6F92D78, 0x4A0CEC0, nullptr}, {0x6F92D80, 0x4A0CB90, nullptr}}};
std::array<void*, 2> original_visitors{};

bool read(const std::uintptr_t address, void* output, const std::size_t bytes) noexcept {
    if (!address) return false;
    __try { std::memcpy(output, reinterpret_cast<const void*>(address), bytes); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
template<class T> T value(const std::uintptr_t address) noexcept {
    T result{}; static_cast<void>(read(address, &result, sizeof(result))); return result;
}
std::uint64_t ticks() noexcept {
    LARGE_INTEGER qpc{}; QueryPerformanceCounter(&qpc); return static_cast<std::uint64_t>(qpc.QuadPart);
}
bool same(const Identity& a, const Identity& b) noexcept {
    return a.found && b.found && a.token.valid && b.token.valid &&
        a.token.pointer == b.token.pointer && a.token.index == b.token.index && a.eye == b.eye &&
        a.camera_sequence == b.camera_sequence && a.render_id == b.render_id;
}
bool active() noexcept {
    const auto begin = begin_ticks.load(std::memory_order_acquire);
    if (!ready.load(std::memory_order_acquire) || !begin || finished.load(std::memory_order_acquire)) return false;
    if (ticks() - begin >= frequency * seconds || sequence.load(std::memory_order_relaxed) >= event_limit) {
        finished.store(true, std::memory_order_release); return false;
    }
    return afw_active.load(std::memory_order_acquire);
}
void enqueue_locked(Event& event) noexcept {
    if (write_cursor - read_cursor >= events.size()) { ++dropped; return; }
    event.sequence = sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    events[write_cursor++ % events.size()] = event;
}
void enqueue(Event& event) noexcept {
    if (!TryAcquireSRWLockExclusive(&queue_lock)) { ++dropped; return; }
    enqueue_locked(event); ReleaseSRWLockExclusive(&queue_lock);
}
// Restrict the additional upload records to two persistently moving owners.
// Initialization alone must not occupy the two detailed packet samples.
bool sampled_owner(const Owner& candidate, const std::uint64_t frame) noexcept {
    const auto recent = [frame](const Owner& owner) {
        return owner.object && owner.motion_samples >= 2 && frame >= owner.last_motion && frame - owner.last_motion <= 8;
    };
    if (!recent(candidate)) return false;
    std::uint32_t rank{};
    for (const auto& owner : owners) {
        if (!recent(owner) || &owner == &candidate) continue;
        if (owner.motion_samples > candidate.motion_samples ||
            (owner.motion_samples == candidate.motion_samples && owner.object < candidate.object)) ++rank;
    }
    return rank < 2;
}
// Rejections and
// submissions share one terminal record per sampled slot and camera identity.
bool diagnostic_slot(const std::uintptr_t object, const Identity camera, const std::uint32_t instance,
                     const bool world_packet, const bool gate_event) noexcept {
    if (!active()) return false;
    if (!TryAcquireSRWLockExclusive(&queue_lock)) { ++dropped; return false; }
    bool selected{};
    const auto frame = value<std::uint64_t>(base + 0xA833890 + 0x160);
    for (auto& owner : owners) {
        if (owner.object != object || !sampled_owner(owner, frame) || owner.payload != value<std::uintptr_t>(object + 0x48)) continue;
        if (!gate_event && !world_packet && instance != 0 && instance != owner.instance) break;
        if (!gate_event && world_packet && instance != 0) break;
        const auto bit = gate_event ? 1U : world_packet ? 2U : instance == 0 ? 4U : 8U;
        if (!same(owner.diagnostic_camera, camera)) {
            owner.diagnostic_camera = camera; owner.diagnostic_mask = 0;
        }
        if (!(owner.diagnostic_mask & bit)) { owner.diagnostic_mask |= bit; selected = true; }
        break;
    }
    ReleaseSRWLockExclusive(&queue_lock);
    return selected;
}
void packed(Event& event, const std::uintptr_t object, const std::uint32_t instance) noexcept {
    const auto begin = value<std::uintptr_t>(object + 0x1D8), end = value<std::uintptr_t>(object + 0x1E0);
    const auto offset = static_cast<std::uintptr_t>(instance) * 0xC0;
    if (begin && end >= begin && end - begin <= 0xC0 * 65536ULL && end - begin >= offset + 0xC0 &&
        read(begin + offset, event.matrices[2].data(), 64) &&
        read(begin + offset + 0x80, event.matrices[3].data(), 64)) event.reads |= 2;
}
bool sources(Event& event, const std::uintptr_t object, const std::uint32_t instance) noexcept {
    const auto payload = value<std::uintptr_t>(object + 0x48);
    event.payload = payload;
    event.source_override |= value<std::uintptr_t>(object + 0x98) ? 1U : 0U;
    if (!payload || !read(payload + 0x78, &event.index, 4) || event.index > 1) return false;
    const auto current = value<std::uintptr_t>(payload + 0xA0 + event.index * 24);
    const auto current_end = value<std::uintptr_t>(payload + 0xA8 + event.index * 24);
    const auto previous_index = (event.index - 1U) & 1U;
    const auto previous = value<std::uintptr_t>(payload + 0xA0 + previous_index * 24);
    const auto previous_end = value<std::uintptr_t>(payload + 0xA8 + previous_index * 24);
    if (!current || !previous || current_end < current || previous_end < previous ||
        (current_end - current) % 64 || (previous_end - previous) % 64 ||
        current_end - current > 64 * 65536ULL || previous_end - previous > 64 * 65536ULL) return false;
    event.count = (current_end - current) / 64;
    const auto offset = static_cast<std::uintptr_t>(instance) * 64;
    if (instance >= event.count || previous_end - previous < offset + 64 ||
        !read(current + offset, event.matrices[0].data(), 64) ||
        !read(previous + offset, event.matrices[1].data(), 64)) return false;
    if (read(payload + 0x80 + event.index * 16, event.origins.data(), 16) &&
        read(payload + 0x80 + previous_index * 16, event.origins.data() + 16, 16)) event.reads |= 4;
    event.reads |= 1;
    return true;
}
bool world(Event& event) noexcept {
    const auto payload = value<std::uintptr_t>(event.object + 0x38);
    if (!payload || payload != event.world_payload || !read(payload + 0x78, &event.world_index, 4) || event.world_index > 1) return false;
    const auto previous = (event.world_index - 1U) & 1U;
    const std::array<std::uintptr_t, 4> arrays{
        0xA0 + event.world_index * 24, 0xA0 + previous * 24,
        0xD0 + event.world_index * 24, 0xD0 + previous * 24};
    for (std::size_t i{}; i < arrays.size(); ++i) {
        const auto begin = value<std::uintptr_t>(payload + arrays[i]);
        const auto end = value<std::uintptr_t>(payload + arrays[i] + 8);
        if (!begin || end < begin || end - begin < 64 || (end - begin) % 64 || end - begin > 64 * 65536ULL ||
            !read(begin, event.matrices[4 + i].data(), 64)) return false;
        if (i == 0) event.world_count = (end - begin) / 64;
    }
    if (read(payload + 0x80 + event.world_index * 16, event.world_origins.data(), 16) &&
        read(payload + 0x80 + previous * 16, event.world_origins.data() + 16, 16)) event.reads |= 16;
    event.world_revision_after = value<std::uint32_t>(payload + 0x10);
    event.world_uploaded_after = value<std::uint32_t>(payload + 0x14);
    const auto records = value<std::uintptr_t>(payload + 0x100), end = value<std::uintptr_t>(payload + 0x108);
    if (records && end >= records && end - records >= 0x50 && end - records <= 0x50 * 65536ULL) {
        event.world_gpu_revision = value<std::uint32_t>(records);
        event.world_gpu_bound = value<std::uintptr_t>(records + 0x18) ? 1U : 0U;
    }
    event.reads |= 8;
    return true;
}
bool meaningful(const Matrix& matrix) noexcept {
    std::array<float, 16> floats{};
    std::memcpy(floats.data(), matrix.data(), 64);
    bool nonzero{}, nonidentity{};
    for (std::size_t i{}; i < floats.size(); ++i) {
        if (!std::isfinite(floats[i])) return false;
        nonzero |= std::abs(floats[i]) > 1.e-6F;
        nonidentity |= std::abs(floats[i] - (i % 5 == 0 ? 1.F : 0.F)) > 1.e-6F;
    }
    return nonzero && nonidentity;
}
std::uint32_t active_instance(Event event) noexcept {
    // Only select a slot once per owner. Keep its identity fixed across frames
    // so changing sample indices cannot masquerade as changing temporal history.
    std::uint32_t first = 0xFFFFFFFFU;
    const auto count = (std::min)(event.count, std::uint64_t{256});
    for (std::uint32_t i{}; i < count; ++i) {
        if (!sources(event, event.object, i)) continue;
        if (meaningful(event.matrices[0])) {
            if (first == 0xFFFFFFFFU) first = i;
            if (event.matrices[0] != event.matrices[1]) return i;
        }
    }
    return first == 0xFFFFFFFFU ? 0U : first;
}
Event before(const void* task, const void* context, const void* object) noexcept {
    Event event{};
    event.object = reinterpret_cast<std::uintptr_t>(object);
    event.context = reinterpret_cast<std::uintptr_t>(context);
    event.thread = GetCurrentThreadId();
    event.before = view_history::observed_camera();
    event.frame_before = value<std::uint64_t>(base + 0xA833890 + 0x160);
    event.payload = value<std::uintptr_t>(event.object + 0x48);
    event.revision_before = value<std::uint32_t>(event.payload + 0x10);
    event.uploaded_before = value<std::uint32_t>(event.object + 0x90);
    event.source_override = value<std::uintptr_t>(event.object + 0x98) ? 1U : 0U;
    event.world_payload = value<std::uintptr_t>(event.object + 0x38);
    event.world_revision_before = value<std::uint32_t>(event.world_payload + 0x10);
    event.world_uploaded_before = value<std::uint32_t>(event.world_payload + 0x14);
    event.forced = value<unsigned char>(reinterpret_cast<std::uintptr_t>(task) + 8);
    return event;
}
void after(Event event) noexcept {
    if (!active()) return;
    if (value<std::uintptr_t>(event.object + 0x48) != event.payload) return;
    event.qpc = ticks();
    event.after = view_history::observed_camera();
    event.frame_after = value<std::uint64_t>(base + 0xA833890 + 0x160);
    event.stable = same(event.before, event.after) && event.frame_before == event.frame_after;
    // A stable applied-camera observation is deliberately not called an object
    // eye tag: a deferred worker can still be uploading another frame's data.
    event.revision_after = value<std::uint32_t>(event.payload + 0x10);
    event.uploaded_after = value<std::uint32_t>(event.object + 0x90);
    if (!sources(event, event.object, 0)) return;
    const auto world_read = world(event);
    const auto dynamic = event.matrices[0] != event.matrices[1] ||
        (world_read && event.matrices[4] != event.matrices[5]);
    if (!TryAcquireSRWLockExclusive(&queue_lock)) { ++dropped; return; }
    Owner* selected{};
    std::size_t class_count{};
    for (auto& owner : owners) {
        if (owner.object && owner.dynamic == dynamic) ++class_count;
        if (owner.object == event.object && owner.payload == event.payload) selected = &owner;
    }
    const auto unseen = selected == nullptr;
    if (!selected && class_count < 8) {
        for (auto& owner : owners) if (!owner.object) {
            owner = {event.object, event.payload, ~std::uint64_t{}, 0, dynamic}; selected = &owner; break;
        }
    }
    if (!selected && dynamic) {
        // Allow later moving geometry to replace initialization-only samples.
        // A repeatedly moving owner retains its fixed sampled instance.
        Owner* victim{};
        for (auto& owner : owners) if (owner.object && owner.dynamic && owner.motion_samples <= 3 &&
            event.frame_after > owner.last_motion && event.frame_after - owner.last_motion > 8 &&
            (!victim || owner.motion_samples < victim->motion_samples)) victim = &owner;
        if (victim && victim->motion_samples <= 3) {
            *victim = {event.object, event.payload, ~std::uint64_t{}, 0, true}; selected = victim;
        }
    }
    if (!selected || selected->frame == event.frame_after) { ReleaseSRWLockExclusive(&queue_lock); return; }
    selected->frame = event.frame_after;
    if (dynamic) { ++selected->motion_samples; selected->last_motion = event.frame_after; }
    auto instance = selected->instance;
    ReleaseSRWLockExclusive(&queue_lock);
    if (unseen) {
        instance = active_instance(event);
        if (TryAcquireSRWLockExclusive(&queue_lock)) {
            if (selected->object == event.object && selected->payload == event.payload) selected->instance = instance;
            ReleaseSRWLockExclusive(&queue_lock);
        } else {
            // Keep the recorded index fixed if the selection could not be
            // published. A subsequent frame must not silently pick a new slot.
            instance = 0;
            ++dropped;
        }
    }
    packed(event, event.object, 0);
    enqueue(event);
    // A fixed meaningful slot replaces the old last-slot identity placeholder.
    if (instance != 0) {
        event.instance = instance;
        for (std::size_t i{}; i < 4; ++i) event.matrices[i] = {};
        event.reads &= ~7U;
        if (sources(event, event.object, event.instance)) {
            packed(event, event.object, event.instance); enqueue(event);
        }
    }
}
__declspec(guard(nocf)) void __fastcall visit(void* task, void* context, void* object) {
    const auto observing = active();
    Event event{}; if (observing) event = before(task, context, object);
    reinterpret_cast<VisitFn>(original_visitors[0])(task, context, object);
    if (observing) after(event);
}
__declspec(guard(nocf)) void __fastcall masked_visit(void* task, void* context, void* object, std::uint16_t mask) {
    const auto observing = active() && (value<std::uint16_t>(
        value<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(object) + 0x28) + 0x1C) & mask);
    Event event{}; if (observing) event = before(task, context, object);
    reinterpret_cast<MaskedVisitFn>(original_visitors[1])(task, context, object, mask);
    if (observing) after(event);
}
bool install(const Hook& hook, void* replacement) noexcept {
    auto* slot = reinterpret_cast<void**>(base + hook.slot);
    DWORD old{};
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
    const auto expected = original_visitors[hook.slot == hooks[0].slot ? 0U : 1U];
    const auto previous = InterlockedCompareExchangePointer(slot, replacement, expected);
    DWORD ignored{}; static_cast<void>(VirtualProtect(slot, sizeof(void*), old, &ignored));
    return previous == expected;
}
bool supported() noexcept {
    wchar_t package[512]{}; UINT32 length = static_cast<UINT32>(std::size(package));
    if (GetCurrentPackageFullName(&length, package) != ERROR_SUCCESS ||
        !std::wstring_view(package).starts_with(L"Microsoft.ForteBaseGame_3.461.691.0_x64__")) return false;
    const auto module = GetModuleHandleW(nullptr);
    if (fh6_module_image_size(module) != 0xB3AD000) return false;
    base = reinterpret_cast<std::uintptr_t>(module);
    constexpr std::array<unsigned char, 16> visit_bytes{
        0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20,0x49,0x8B,0xF8,0x48,0x8B,0xDA};
    constexpr std::array<unsigned char, 16> masked_bytes{
        0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20,0x49,0x8B,0x40,0x28,0x49,0x8B};
    // Verify both visitor ABIs, their only geometry upload call, and its GPU
    // pack/upload boundary. These are FH6 offsets, never ACR offsets.
    constexpr std::array<unsigned char, 5> upload_call{0xE8,0x9C,0x01,0x00,0x00};
    constexpr std::array<unsigned char, 5> gpu_call{0xE8,0x57,0x33,0x8C,0x00};
    std::array<unsigned char, 16> bytes{}; std::array<unsigned char, 5> call{};
    if (!read(base + hooks[0].target, bytes.data(), 16) || bytes != visit_bytes ||
        !read(base + hooks[1].target, bytes.data(), 16) || bytes != masked_bytes ||
        !read(base + 0x708C5F, call.data(), 5) || call != upload_call ||
        !read(base + 0x7092A4, call.data(), 5) || call != gpu_call) return false;
    for (std::size_t i{}; i < hooks.size(); ++i) {
        const auto& hook = hooks[i];
        auto* original = object_history::installed_visitor_hook(hook.slot);
        if (!original) original = reinterpret_cast<void*>(base + hook.target);
        if (value<std::uintptr_t>(base + hook.slot) != reinterpret_cast<std::uintptr_t>(original)) return false;
        original_visitors[i] = original;
    }
    return true;
}
void write(const char* text, const std::size_t bytes) noexcept {
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written{};
    if (!WriteFile(file, text, static_cast<DWORD>(bytes), &written, nullptr) || written != bytes)
        finished.store(true, std::memory_order_release);
}
template<std::size_t N> void hex(const std::array<unsigned char, N>& input, char (&output)[N * 2 + 1]) noexcept {
    constexpr char digits[] = "0123456789abcdef";
    for (std::size_t i{}; i < N; ++i) { output[i * 2] = digits[input[i] >> 4]; output[i * 2 + 1] = digits[input[i] & 15]; }
    output[N * 2] = 0;
}
void write_event(const Event& event) noexcept {
    char matrices[8][129]{}, origins[65]{}, world_origins[65]{}, jitter[17]{}, native_packet[801]{}, submitted_packet[801]{};
    for (std::size_t i{}; i < 8; ++i) hex(event.matrices[i], matrices[i]);
    hex(event.origins, origins); hex(event.jitter, jitter);
    hex(event.world_origins, world_origins);
    hex(event.native_packet, native_packet); hex(event.submitted_packet, submitted_packet);
    native_packet[event.packet_size * 2] = 0; submitted_packet[event.packet_size * 2] = 0;
    constexpr const char* stages[]{"object_upload", "sl_constants", "native_world_submit", "native_bone_submit", "repair_gate", "world_repair_check", "bone_repair_check"};
    char line[8192]{};
    const auto& a = event.before; const auto& b = event.after;
    const auto bytes = std::snprintf(line, sizeof(line),
        "%llu,%llu,%s,%u,%llX,%llX,%llX,%llu,%llu,%llu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,"
        "%llX,%u,%u,%llu,%llu,%u,%llX,%u,%u,%llu,%llu,%u,%s,%s,%s,%s,%s,%s,%s,"
        "%s,%s,%s,%llX,%llu,%u,%u,%u,%u,%u,%u,%u,%s,"
        "%u,%u,%u,%llu,%llX,%u,%u,%u,%llX,%u,%s,%s\n",
        event.sequence, event.qpc, stages[event.kind], event.thread,
        event.object, event.context, event.payload, event.count, event.frame_before, event.frame_after,
        event.revision_before, event.revision_after, event.uploaded_before, event.uploaded_after,
        event.index, event.instance, event.reads, event.source_override, event.forced, event.stable,
        a.token.pointer, a.token.index, a.eye, a.render_id, a.camera_sequence, a.found ? 1U : 0U,
        b.token.pointer, b.token.index, b.eye, b.render_id, b.camera_sequence, b.found ? 1U : 0U,
        matrices[0], matrices[1], matrices[2], matrices[3], matrices[4], origins, jitter,
        matrices[5], matrices[6], matrices[7], event.world_payload, event.world_count, event.world_index,
        event.world_revision_before, event.world_revision_after, event.world_uploaded_before, event.world_uploaded_after,
        event.world_gpu_revision, event.world_gpu_bound, world_origins,
        event.repair_reason, event.selection_reason, event.repair_limit, event.history_generation,
        event.camera_record, event.constants_seen, event.constants_committed, event.previous_mismatch,
        event.repair_parent, event.packet_size, native_packet, submitted_packet);
    if (bytes > 0 && static_cast<std::size_t>(bytes) < sizeof(line)) write(line, static_cast<std::size_t>(bytes));
}
} // namespace
std::uint32_t sampled_instance(const std::uintptr_t object) noexcept {
    if (!active()) return 0xFFFFFFFFU;
    if (!TryAcquireSRWLockExclusive(&queue_lock)) { ++dropped; return 0xFFFFFFFFU; }
    std::uint32_t result = 0xFFFFFFFFU;
    const auto frame = value<std::uint64_t>(base + 0xA833890 + 0x160);
    for (const auto& owner : owners) {
        if (owner.object == object && sampled_owner(owner, frame) && owner.payload == value<std::uintptr_t>(object + 0x48)) {
            result = owner.instance; break;
        }
    }
    ReleaseSRWLockExclusive(&queue_lock);
    return result;
}
void gate(const std::uintptr_t object, const view_history::UploadDiagnostic& diagnostic) noexcept {
    if (!active()) return;
    const auto camera = diagnostic.camera.found ? diagnostic.camera : view_history::observed_camera();
    if (!diagnostic_slot(object, camera, 0, false, true)) return;
    Event event{}; event.kind = 4; event.object = object;
    event.before = camera;
    event.after = event.before;
    event.qpc = ticks(); event.thread = GetCurrentThreadId();
    event.frame_before = event.frame_after = value<std::uint64_t>(base + 0xA833890 + 0x160);
    event.repair_reason = diagnostic.reason; event.selection_reason = 0xFFFFFFFFU;
    event.history_generation = diagnostic.generation; event.camera_record = diagnostic.record;
    event.constants_seen = diagnostic.constants_seen; event.constants_committed = diagnostic.committed;
    event.previous_mismatch = diagnostic.previous_mismatch;
    std::memcpy(event.matrices[0].data(), diagnostic.previous.data(), 64);
    std::memcpy(event.matrices[1].data(), diagnostic.previous.data() + 64, 32);
    std::memcpy(event.matrices[2].data(), diagnostic.selected_previous.data(), 64);
    std::memcpy(event.matrices[3].data(), diagnostic.selected_previous.data() + 64, 32);
    enqueue(event);
}
void repair(const bool world_packet, const std::uintptr_t object, const view_history::GuideOwnership owner,
            const RepairReason reason, const std::uint32_t instance, const std::uint32_t count,
            const std::uint32_t limit, const std::uint32_t selection,
            const unsigned char* native, const unsigned char* submitted) noexcept {
    if (!active()) return;
    const auto camera = owner.camera.found ? owner.camera : view_history::observed_camera();
    if (!diagnostic_slot(object, camera, instance, world_packet, false)) return;
    Event event{}; event.object = object; event.instance = instance;
    event.before = camera;
    event.after = event.before;
    event.kind = reason == RepairReason::submitted ? (world_packet ? 2U : 3U) : (world_packet ? 5U : 6U);
    event.qpc = ticks(); event.thread = GetCurrentThreadId();
    event.frame_before = event.frame_after = value<std::uint64_t>(base + 0xA833890 + 0x160);
    event.count = count; event.repair_limit = limit; event.repair_reason = static_cast<std::uint32_t>(reason);
    event.selection_reason = selection; event.history_generation = owner.generation;
    event.repair_parent = value<std::uintptr_t>(object + 0x28);
    event.payload = value<std::uintptr_t>(object + (world_packet ? 0x38 : 0x48));
    event.revision_after = value<std::uint32_t>(event.payload + 0x10);
    event.uploaded_after = value<std::uint32_t>(world_packet ? event.payload + 0x14 : object + 0x90);
    if (native) {
        event.packet_size = world_packet ? 0x190U : 0xC0U;
        const auto current_offset = world_packet ? 0xC0U : 0U;
        const auto previous_offset = world_packet ? 0x120U : 0x80U;
        if (read(reinterpret_cast<std::uintptr_t>(native), event.native_packet.data(), event.packet_size)) {
            event.reads |= 1;
            std::memcpy(event.matrices[0].data(), event.native_packet.data() + current_offset, 64);
            std::memcpy(event.matrices[1].data(), event.native_packet.data() + previous_offset, 64);
            if (world_packet) {
                std::memcpy(event.origins.data(), event.native_packet.data() + 0x100, 12);
                std::memcpy(event.origins.data() + 16, event.native_packet.data() + 0x160, 12);
            }
        }
        if (submitted && read(reinterpret_cast<std::uintptr_t>(submitted), event.submitted_packet.data(), event.packet_size)) {
            event.reads |= 2;
            std::memcpy(event.matrices[2].data(), event.submitted_packet.data() + current_offset, 64);
            std::memcpy(event.matrices[3].data(), event.submitted_packet.data() + previous_offset, 64);
            if (world_packet) {
                std::memcpy(event.world_origins.data(), event.submitted_packet.data() + 0x100, 12);
                std::memcpy(event.world_origins.data() + 16, event.submitted_packet.data() + 0x160, 12);
            }
        }
    }
    enqueue(event);
}
void start(const view_history::RequestReader reader, const dlss::LogSink log) noexcept {
    if (started) return;
    started = true; log_sink = log; requested = reader;
    if (!reader || !supported()) { if (log) log("Object-history trace skipped: exact native ABI validation failed"); return; }
    wchar_t root[32768]{}, path[32768]{};
    const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", root, static_cast<DWORD>(std::size(root)));
    if (!length || length >= std::size(root)) return;
    if (swprintf_s(path, L"%s\\CheekyRender\\Logs\\fh6-%lu-object-history.csv", root, GetCurrentProcessId()) < 0) return;
    file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) { if (log) log("Object-history trace skipped: log could not be opened"); return; }
    LARGE_INTEGER hz{}; QueryPerformanceFrequency(&hz); frequency = static_cast<std::uint64_t>(hz.QuadPart);
    char header[8192]{};
    const auto bytes = std::snprintf(header, sizeof(header),
        "# object-history v5 package=3.461.691.0 pid=%lu qpcFrequency=%llu seconds=%llu eventLimit=%llu\n"
        "# Read-only: repair enabled, old camera trace disabled, no timed hook removal. Same two native visitors; other paths unobserved. Up to 8 world-root-changed and 8 unchanged owners, root plus one fixed meaningful bone/instance (first 256 searched once), once per sampler frame. Object revisions are mutation counters, NOT frame IDs. Object observed_camera is a candidate; camera_stable does NOT prove upload ownership. SL identity is exact. Object reads:1=bone sources 2=bone packed 4=bone origins 8=world root sources 16=world origins; constants:4=view/projection 8=SL reprojection. source_override marks alternate-pose packing. Object matrices0..7:bone_current,bone_previous,packed_bone_current,packed_bone_previous,world_current,world_previous,world_relative_current,world_relative_previous. Constants0..4:current_view,previous_view,current_projection,previous_projection,SL_clip_to_previous. World +38 is separate from bone payload +48. World GPU cache revision/bound refer to root entry only; CPU sources are not GPU readback. Origins current then previous.\n"
        "# v5 retains v4 gate/check/submission columns for 2 persistently moving owners (>=2 moving samples, latest within 8 sampler frames; ranked by moving sample count), world root and bone root/fixed instance. Initialization-only owner slots may be replaced. AFW cache has 4096 buckets x 8 ways, preserving live N..N-2 entries. Upload eligibility reads a versioned snapshot without history_mutex; actual camera transitions remain rejected. Bone scratch is leased only for changed private packets. native_*_submit means native uploader returned after copying the private CPU packet; NOT proof of GPU draw consumption. Packet hex is complete 0x190 world or 0xC0 bone input; matrix0/1=native current/previous, matrix2/3=submitted current/previous. Gate matrices0/1=actual previous camera 0x60 bytes, matrices2/3=selected previous camera 0x60 bytes (tail padded). Gate reasons:0 eligible,1 inactive,2 reserved old lock-busy,3 unowned,4 request changed,5 current mismatch,6 previous mismatch,7 sampler mismatch,8 constants failed,9 snapshot changed/application active. Repair reasons and selection reasons are enums in fh6_object_history_trace.hpp (selection 7=live cache bucket full). Selection 4294967295 means not attempted.\n"
        "sequence,qpc,stage,thread,object,context,payload,instance_count,sampler_before,sampler_after,revision_before,revision_after,uploaded_before,uploaded_after,buffer_index,instance,reads,source_override,forced,camera_stable,observed_token_before,observed_index_before,observed_eye_before,observed_render_before,observed_camera_sequence_before,observed_found_before,observed_token_after,observed_index_after,observed_eye_after,observed_render_after,observed_camera_sequence_after,observed_found_after,matrix0_hex,matrix1_hex,matrix2_hex,matrix3_hex,matrix4_hex,origins_hex,jitter_hex,matrix5_hex,matrix6_hex,matrix7_hex,world_payload,world_instance_count,world_buffer_index,world_revision_before,world_revision_after,world_uploaded_before,world_uploaded_after,world_gpu_revision,world_gpu_bound,world_origins_hex,repair_reason,selection_reason,repair_limit,history_generation,camera_record,constants_seen,constants_committed,previous_mismatch_byte,repair_parent,packet_size,native_packet_hex,submitted_packet_hex\n",
        GetCurrentProcessId(), frequency, seconds, event_limit);
    if (bytes > 0 && static_cast<std::size_t>(bytes) < sizeof(header)) write(header, static_cast<std::size_t>(bytes));
    if (finished.load() || !install(hooks[0], reinterpret_cast<void*>(&visit)) ||
        !install(hooks[1], reinterpret_cast<void*>(&masked_visit))) {
        // Any already-installed observer stays an inactive native forwarder;
        // do not race game workers to remove pointers or executable code.
        finished.store(true); if (log) log("Object-history trace skipped: native visitor slot changed"); return;
    }
    ready.store(true, std::memory_order_release);
    if (log) log("Object-history trace armed: 8 seconds from AFW driving; fh6-<PID>-object-history.csv");
}
void constants(const Identity identity, const std::uint32_t viewport, const float* clip,
               const float* jitter, const bool reset) noexcept {
    if (!ready.load(std::memory_order_acquire) || viewport != 0 || !requested) return;
    const auto afw = requested().enabled;
    afw_active.store(afw, std::memory_order_release);
    if (!afw || !identity.found || !identity.token.valid || !identity.camera_sequence ||
        (identity.flags & 3U) != 3U ||
        (identity.eye != static_cast<std::uint32_t>(FrameEye::left) &&
         identity.eye != static_cast<std::uint32_t>(FrameEye::right))) return;
    std::uint64_t empty{};
    static_cast<void>(begin_ticks.compare_exchange_strong(empty, ticks(), std::memory_order_acq_rel));
    if (!active()) return;
    Event event{}; event.kind = 1; event.before = event.after = identity;
    event.qpc = ticks(); event.thread = GetCurrentThreadId(); event.forced = reset ? 1U : 0U;
    event.frame_before = event.frame_after = value<std::uint64_t>(base + 0xA833890 + 0x160);
    const std::array<std::uintptr_t, 4> offsets{0x260,0x2A0,0x2E0,0x320};
    bool readable = true;
    for (std::size_t i{}; i < 4; ++i) readable &= read(base + 0xA833890 + offsets[i], event.matrices[i].data(), 64);
    if (readable) event.reads |= 4;
    if (read(reinterpret_cast<std::uintptr_t>(clip), event.matrices[4].data(), 64)) event.reads |= 8;
    static_cast<void>(read(reinterpret_cast<std::uintptr_t>(jitter), event.jitter.data(), 8));
    enqueue(event);
}
void drain(const bool stopping) noexcept {
    if (file == INVALID_HANDLE_VALUE) return;
    static_cast<void>(active());
    if (stopping) { finished.store(true, std::memory_order_release); ready.store(false, std::memory_order_release); }
    std::array<Event, 16> batch{};
    for (;;) {
        std::size_t count{};
        AcquireSRWLockExclusive(&queue_lock);
        while (read_cursor < write_cursor && count < batch.size()) batch[count++] = events[read_cursor++ % events.size()];
        ReleaseSRWLockExclusive(&queue_lock);
        if (!count) break;
        for (std::size_t i{}; i < count; ++i) write_event(batch[i]);
    }
    if (finished.load(std::memory_order_acquire) && !footer_written) {
        footer_written = true;
        char footer[256]{};
        const auto bytes = std::snprintf(footer, sizeof(footer), "# stopped events=%llu dropped=%llu; observers remain inactive native forwarders\n", sequence.load(), dropped.load());
        if (bytes > 0) write(footer, static_cast<std::size_t>(bytes));
        FlushFileBuffers(file);
        if (log_sink) log_sink("Object-history trace complete; image pipeline unchanged; observers remain inactive native forwarders");
    }
    if (stopping) { CloseHandle(file); file = INVALID_HANDLE_VALUE; }
}
} // namespace xrfb::fh6::object_trace
#else
namespace xrfb::fh6::object_trace {
void start(view_history::RequestReader, dlss::LogSink) noexcept {}
void drain(bool) noexcept {}
void constants(view_history::Identity, std::uint32_t, const float*, const float*, bool) noexcept {}
}
#endif

#include "pipeline_capture.hpp"
#include "native_shadow_capture.hpp"
#include "fh6_view_history.hpp"
#include "fh6_profile_discovery.hpp"
#include "fh6_view_history_scan.hpp"
#include "fh6_history_profile.hpp"
#include "fh6_packed_motion.hpp"
#if XRFB_NATIVE_HISTORY_TRACE
#include "fh6_native_history_trace.hpp"
#endif
#include "xrfb/frame_transport_protocol.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string_view>

namespace xrfb::fh6::view_history {
namespace {
using NumericCamera = std::array<unsigned char, 0x60>;
struct alignas(16) OwnedCamera { std::array<unsigned char, 0x70> bytes{}; };
struct Matrices { std::array<float, 16> view{}, projection{}, combined{}; };
struct TemporalState { Matrices current{}, previous{}; };
// CPresentationView's geometry history is separate from the temporal sampler.
// Its native PostRender cache is origin (double4), view and projection, in this order.
struct GeometryCamera {
    std::array<double, 4> origin{};
    std::array<float, 16> view{}, projection{};
    friend bool operator==(const GeometryCamera&, const GeometryCamera&) = default;
};
static_assert(sizeof(GeometryCamera) == 0xA0);
struct GeometryEye {
    GeometryCamera camera{};
    Identity identity{};
    std::uintptr_t presentation{};
    std::uint64_t generation{};
    bool valid{};
};
struct NativePreviousCamera {
    OwnedCamera camera{};
    NumericCamera current{}, selected{};
    std::uintptr_t record{};
    bool valid{}, selected_valid{};
};
using CameraFn = void (__fastcall*)(void*, void*, std::uint32_t);
using AssignFn = void (__fastcall*)(void*, const void*);
using RenderFn = void (__fastcall*)(void*, void*);
using SetupFn = void (__fastcall*)(void*, void*, void*, void*, bool);
using PostRenderFn = void (__fastcall*)(void*);
using JitterFn = float* (__fastcall*)(void*, float*, std::uint32_t, std::uint32_t, std::uint32_t);

struct Publication {
    NumericCamera camera{};
    Identity identity{};
    Request request{};
    std::uintptr_t receiver{};
    std::uint64_t serial{};
};
struct EyeState {
    OwnedCamera camera{};
    TemporalState temporal{};
    Identity identity{};
    Identity jitter_identity{};
    std::uint32_t jitter_phase{};
    bool camera_valid{}, temporal_valid{}, jitter_valid{};
};
struct AppliedFrame {
    Identity identity{};
    NumericCamera numeric{};
    OwnedCamera previous{};
    Matrices expected_previous{};
    std::uintptr_t record{};
    GeometryCamera geometry_previous{};
    std::uintptr_t presentation{}, geometry_camera{};
    bool geometry_selected{}, geometry_ready{};
#if XRFB_NATIVE_HISTORY_TRACE
    Identity geometry_source{};
    std::uint64_t geometry_source_generation{};
#endif
    bool patched{}, jitter_owned{}, reset{}, committed{}, temporal_expected{}, constants_seen{};
};
struct RenderScope {
    Identity identity{};
    std::uintptr_t presentation{};
    std::uint64_t generation{};
};
thread_local RenderScope render_scope{};
#if XRFB_NATIVE_HISTORY_TRACE
thread_local std::uintptr_t geometry_trace_presentation{};
#endif
struct ScopedRender {
    RenderScope before{render_scope};
#if XRFB_NATIVE_HISTORY_TRACE
    std::uintptr_t before_trace{geometry_trace_presentation};
#endif
    ~ScopedRender() {
        render_scope = before;
#if XRFB_NATIVE_HISTORY_TRACE
        geometry_trace_presentation = before_trace;
#endif
    }
};
struct UploadSnapshot {
    Identity camera{};
    GuideOwnership owner{};
    Request request{};
    NumericCamera current{}, previous{};
    std::uintptr_t record{};
    std::uint64_t epoch{}, generation{};
    bool patched{}, jitter_owned{}, constants_seen{}, committed{};
};
SRWLOCK upload_snapshot_lock = SRWLOCK_INIT;
UploadSnapshot upload_snapshot{};
std::atomic<std::uint64_t> upload_epoch{};
std::atomic<std::uint32_t> camera_applications{};

SRWLOCK publication_lock = SRWLOCK_INIT;
std::array<Publication, 512> publications{};
std::size_t publication_cursor{};
std::uint64_t publication_serial{};
std::recursive_mutex history_mutex;
std::array<EyeState, 2> eyes{};
std::array<GeometryEye, 2> geometry_eyes{};
AppliedFrame applied{};
struct CaptureApplication {
    Identity identity{};
    NumericCamera numeric{};
    std::uintptr_t record{}, presentation{};
};
CaptureApplication capture_application{};
NativePreviousCamera native_previous{};
std::array<GuideOwnership, 512> ownership{};
std::uint64_t generation{1};
Request active_request{};
std::uintptr_t active_record{}, base{}, sampler_address{};
DWORD render_thread{};
std::atomic<bool> installed{}, stopped{};
std::atomic<std::uint64_t> queue_epoch{};
std::uint64_t active_queue_epoch{};
IdentityLookup lookup{};
RequestReader request_reader{};
CameraFn original_publish{}, original_apply{};
AssignFn assign_camera{};
RenderFn original_render{};
SetupFn original_setup{};
PostRenderFn original_post_render{};
JitterFn sample_jitter{};
bool installation_attempted{};
view_history_scan::Addresses discovered_addresses{};
std::atomic<std::uint64_t> discovered_location_status{};
std::atomic<bool> profile_restart_required{};
bool saved_profile_checked{};

bool read(const std::uintptr_t address, void* out, const std::size_t size) noexcept {
    if (!address) return false;
    __try { std::memcpy(out, reinterpret_cast<const void*>(address), size); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool write(const std::uintptr_t address, const void* data, const std::size_t size) noexcept {
    if (!address) return false;
    __try { std::memcpy(reinterpret_cast<void*>(address), data, size); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
std::uintptr_t pointer(const std::uintptr_t address) noexcept {
    std::uintptr_t value{};
    static_cast<void>(read(address, &value, sizeof(value)));
    return value;
}
bool numeric(const std::uintptr_t address, NumericCamera& out) noexcept {
    out = {};
    return read(address, out.data(), 8) && read(address + 0x10, out.data() + 0x10, 0x47) &&
        read(address + 0x58, out.data() + 0x58, 4);
}
bool same(const Identity& a, const Identity& b) noexcept {
    return a.found && b.found && a.token.valid && b.token.valid &&
        a.token.pointer == b.token.pointer && a.token.index == b.token.index &&
        a.render_id == b.render_id && a.camera_sequence == b.camera_sequence && a.eye == b.eye;
}
bool valid(const Identity& identity) noexcept {
    constexpr auto required = static_cast<std::uint32_t>(FrameCameraFlags::pose_valid) |
                              static_cast<std::uint32_t>(FrameCameraFlags::stereo);
    return identity.found && identity.token.valid && identity.camera_sequence &&
        (identity.flags & required) == required &&
        (identity.eye == static_cast<std::uint32_t>(FrameEye::left) ||
         identity.eye == static_cast<std::uint32_t>(FrameEye::right));
}
bool same_request(const Request a, const Request b) noexcept {
    return a.enabled == b.enabled && a.stereo_jitter == b.stereo_jitter &&
        a.settings_generation == b.settings_generation &&
        a.adapter_generation == b.adapter_generation;
}
std::uintptr_t record_for(const std::uintptr_t receiver) noexcept {
    const auto graphics = pointer(receiver + 0x30);
    if (!graphics) return 0;
    const auto begin = pointer(graphics + 0x1E8), end = pointer(graphics + 0x1F0);
    return begin && end >= begin && end - begin >= 0x990 ? begin : 0;
}
bool finite(const Matrices& m) noexcept {
    for (const auto* matrix : {&m.view, &m.projection, &m.combined})
        for (const auto value : *matrix) if (!std::isfinite(value)) return false;
    return std::abs(m.projection[0]) > 1.e-6F && std::abs(m.projection[5]) > 1.e-6F;
}
bool matrix_state(TemporalState& out) noexcept {
    const auto sampler = sampler_address;
    return read(sampler + 0x260, out.current.view.data(), 64) &&
        read(sampler + 0x2E0, out.current.projection.data(), 64) &&
        read(sampler + 0x360, out.current.combined.data(), 64) &&
        read(sampler + 0x2A0, out.previous.view.data(), 64) &&
        read(sampler + 0x320, out.previous.projection.data(), 64) &&
        read(sampler + 0x3A0, out.previous.combined.data(), 64) && finite(out.current);
}
bool select_temporal(const TemporalState& selected) noexcept {
    const auto sampler = sampler_address;
    return write(sampler + 0x260, selected.current.view.data(), 64) &&
        write(sampler + 0x2E0, selected.current.projection.data(), 64) &&
        write(sampler + 0x360, selected.current.combined.data(), 64) &&
        write(sampler + 0x2A0, selected.previous.view.data(), 64) &&
        write(sampler + 0x320, selected.previous.projection.data(), 64) &&
        write(sampler + 0x3A0, selected.previous.combined.data(), 64);
}
bool equal(const Matrices& a, const Matrices& b) noexcept {
    return a.view == b.view && a.projection == b.projection && a.combined == b.combined;
}
bool finite(const GeometryCamera& camera) noexcept {
    for (const auto value : camera.origin) if (!std::isfinite(value)) return false;
    for (const auto* matrix : {&camera.view, &camera.projection})
        for (const auto value : *matrix) if (!std::isfinite(value)) return false;
    return std::abs(camera.projection[0]) > 1.e-6F && std::abs(camera.projection[5]) > 1.e-6F;
}
bool geometry_parameters(const std::uintptr_t parameters, GeometryCamera& out, const bool previous) noexcept {
    // Current view/origin have already undergone the game's floating-origin
    // adjustment. Keep each matrix paired with its own double-precision origin.
    unsigned char flags{};
    if (!previous && !read(parameters + 0x49B, &flags, 1)) return false;
    const auto projection = previous ? 0x140U : ((flags & 1U) ? 0xC0U : 0x80U);
    return read(parameters + (previous ? 0x1E0 : 0x1C0), out.origin.data(), 32) &&
        read(parameters + (previous ? 0x100 : 0x40), out.view.data(), 64) &&
        read(parameters + projection, out.projection.data(), 64) && (previous || finite(out));
}
bool select_geometry(const std::uintptr_t parameters, const GeometryCamera& selected) noexcept {
    return write(parameters + 0x100, selected.view.data(), 64) &&
        write(parameters + 0x140, selected.projection.data(), 64) &&
        write(parameters + 0x1E0, selected.origin.data(), 32);
}
void clear_applied_geometry() noexcept {
    applied.geometry_previous = {};
    applied.presentation = applied.geometry_camera = 0;
    applied.geometry_selected = applied.geometry_ready = false;
#if XRFB_NATIVE_HISTORY_TRACE
    applied.geometry_source = {}; applied.geometry_source_generation = 0;
#endif
}
bool owns_presentation(const std::uintptr_t presentation, const Identity& identity) noexcept {
    if (render_thread != GetCurrentThreadId() || !valid(identity) || !same(identity, applied.identity) ||
        !applied.patched || !applied.record || !active_request.enabled ||
        !same_request(request_reader(), active_request)) return false;
    const auto native = pointer(presentation + 8);
    const auto context = native ? pointer(native + 0x4738) : 0;
    const auto graphics = context ? pointer(context + 0x348) : 0;
    NumericCamera current{};
    std::uint64_t frame{};
    return graphics && pointer(graphics + 0x1E8) == applied.record &&
        numeric(applied.record + 0x700, current) && current == applied.numeric &&
        read(sampler_address + 0x160, &frame, 8) && frame == identity.token.index;
}
bool repair_shared_geometry(const std::uintptr_t presentation, const std::uintptr_t output) noexcept {
    // Type-3 setups can use a different current camera while deliberately
    // inheriting this presentation's main previous camera (45976F0). Replace
    // that exact inherited source, not the secondary camera's current pose.
    // This is separate from main setup readiness and never advances a cache.
    if (applied.reset) return false;
    const auto index = applied.identity.eye == static_cast<std::uint32_t>(FrameEye::right) ? 1U : 0U;
    const auto& previous = geometry_eyes[index];
    const auto& adjacent = geometry_eyes[index ^ 1U];
    if (!previous.valid || !adjacent.valid || previous.generation != generation ||
        adjacent.generation != generation || previous.presentation != presentation ||
        adjacent.presentation != presentation || !valid(previous.identity) || !valid(adjacent.identity) ||
        previous.identity.eye != applied.identity.eye || adjacent.identity.eye == applied.identity.eye ||
        previous.identity.token.index + 2U != applied.identity.token.index ||
        previous.identity.render_id + 2U != applied.identity.render_id ||
        adjacent.identity.token.index + 1U != applied.identity.token.index ||
        adjacent.identity.render_id + 1U != applied.identity.render_id) return false;
    GeometryCamera before{}, native{};
    if (!geometry_parameters(output, before, true) ||
        !read(presentation + 0x11380, &native, sizeof(native)) ||
        before != adjacent.camera || native != adjacent.camera ||
        (applied.geometry_selected && (applied.presentation != presentation ||
                                      applied.geometry_previous != previous.camera))) return false;
    if (select_geometry(output, previous.camera)) {
        afw::pipeline_capture::bytes(applied.identity.render_id,"shared-geometry-native-previous",&before,sizeof(before));
        afw::pipeline_capture::bytes(applied.identity.render_id,"shared-geometry-selected-previous",&previous.camera,sizeof(previous.camera));
        return true;
    }
    static_cast<void>(select_geometry(output, before));
    return false;
}
#if XRFB_NATIVE_HISTORY_TRACE
void observe_geometry(const std::uint32_t stage, const std::uint32_t reason,
                      const std::uintptr_t presentation, const std::uintptr_t parameters = 0,
                      const Identity boundary = {}, const std::uint32_t extra_flags = 0) noexcept {
    if (!native_trace::geometry_recording()) return;
    native_trace::GeometryObservation value{};
    value.stage = stage; value.reason = reason;
    value.presentation = presentation; value.parameters = parameters; value.boundary = boundary;
    std::unique_lock guard{history_mutex, std::try_to_lock};
    if (!guard.owns_lock()) {
        value.reason = 14; native_trace::geometry({}, value); return;
    }
    value.scope = render_scope.identity; value.scope_presentation = render_scope.presentation;
    value.generation = generation; value.scope_generation = render_scope.generation;
    value.record = applied.record; value.render_thread = render_thread;
    const auto native = pointer(presentation + 8);
    const auto context = native ? pointer(native + 0x4738) : 0;
    const auto graphics = context ? pointer(context + 0x348) : 0;
    value.view_record = graphics ? pointer(graphics + 0x1E8) : 0;
    const auto table = pointer(presentation);
    if (table >= base && table - base < 0xB3AD000) value.vtable_rva = table - base;
    value.camera = presentation ? pointer(presentation + 0x38) : 0;
    value.parameter_camera = parameters ? pointer(parameters + 0x10) : 0;
    unsigned char view_type{};
    if (parameters && read(parameters + 0x450, &view_type, 1)) value.view_type = view_type;
    const auto sampler_read = read(sampler_address + 0x160, &value.sampler_frame, 8);
    if (sampler_read) value.reads |= 8;
    const auto request = request_reader();
    NumericCamera current{};
    const std::array<bool, 16> checks{
        render_thread == GetCurrentThreadId(), valid(applied.identity), applied.patched, applied.record != 0,
        request.enabled && same_request(request, active_request),
        value.view_record && value.view_record == applied.record,
        applied.record && numeric(applied.record + 0x700, current) && current == applied.numeric,
        sampler_read && value.sampler_frame == applied.identity.token.index,
        presentation && render_scope.presentation == presentation, render_scope.generation == generation,
        value.view_type == 3, parameters && pointer(parameters + 0x30) == native,
        value.camera && value.parameter_camera == value.camera,
        presentation && applied.presentation == presentation,
        value.camera && applied.geometry_camera == value.camera, same(boundary, applied.identity)};
    for (std::uint32_t i{}; i < checks.size(); ++i) if (checks[i]) value.checks |= 1U << i;
    value.flags = extra_flags | (applied.reset ? 1U : 0U) | (applied.patched ? 2U : 0U) |
        (applied.geometry_selected ? 4U : 0U) | (applied.geometry_ready ? 8U : 0U) |
        (applied.committed ? 16U : 0U) | (applied.constants_seen ? 32U : 0U) |
        (request.enabled ? 64U : 0U) | (applied.temporal_expected ? 256U : 0U);
    if (valid(applied.identity)) {
        const auto& eye = geometry_eyes[applied.identity.eye == static_cast<std::uint32_t>(FrameEye::right) ? 1U : 0U];
        value.cached = eye.identity; value.cached_generation = eye.generation;
        if (eye.valid) value.flags |= 128U;
    }
    value.selected = applied.geometry_source; value.selected_generation = applied.geometry_source_generation;
    if (value.selected.found) value.flags |= 4096U;
    if (applied.geometry_selected) {
        std::memcpy(value.selected_camera.data(), &applied.geometry_previous, sizeof(GeometryCamera));
        value.reads |= 1;
    }
    GeometryCamera output{};
    if (parameters && geometry_parameters(parameters, output, true)) {
        std::memcpy(value.output_previous.data(), &output, sizeof(output)); value.reads |= 2;
    }
    if (presentation && read(presentation + 0x11380, value.native_cache.data(), value.native_cache.size())) value.reads |= 4;
    if (stage == 4) {
        TemporalState temporal{};
        if (matrix_state(temporal)) {
            value.flags |= 512U;
            if (equal(temporal.previous, applied.expected_previous)) value.flags |= 1024U;
        }
    }
    native_trace::geometry(applied.identity, value);
}
#endif
__declspec(guard(nocf)) void assign(OwnedCamera& destination, const void* source) noexcept {
    // The verified native assignment retains/releases +60/+68 correctly.
    // Neither raw memcpy nor a fake reference-counted camera is used.
    assign_camera(destination.bytes.data(), source);
}
__declspec(guard(nocf)) void restore_previous(std::uintptr_t record, const OwnedCamera& selected) noexcept {
    assign_camera(reinterpret_cast<void*>(record + 0x770), selected.bytes.data());
    if (native_previous.valid && native_previous.record == record) {
        native_previous.selected_valid = numeric(
            reinterpret_cast<std::uintptr_t>(selected.bytes.data()), native_previous.selected);
    }
}
__declspec(guard(nocf)) void restore_native_previous(const std::uintptr_t receiver) noexcept {
    std::lock_guard guard{history_mutex};
    const auto record = record_for(receiver);
    NumericCamera current{}, previous{};
    if (render_thread != GetCurrentThreadId() || !native_previous.valid ||
        !native_previous.selected_valid || record != native_previous.record ||
        !numeric(record + 0x700, current) || current != native_previous.current ||
        !numeric(record + 0x770, previous) || previous != native_previous.selected) return;
    // 29D6190 compares the preceding and current position deltas to detect a
    // camera cut. Let it see its original adjacent history, not AFW's N-2
    // selection (or the current-camera seed used during warm-up).
    restore_previous(record, native_previous.camera);
    native_previous.selected_valid = false;
}
void invalidate_upload_snapshot() noexcept { upload_epoch.fetch_add(1, std::memory_order_acq_rel); }
// Called while history_mutex protects the mutable per-eye state. Upload workers
// read only this short-lived shared lock, never contend for history_mutex.
void publish_upload_snapshot() noexcept {
    UploadSnapshot next{};
    next.camera = applied.identity; next.record = applied.record; next.request = active_request;
    next.current = applied.numeric; next.generation = generation;
    static_cast<void>(numeric(reinterpret_cast<std::uintptr_t>(applied.previous.bytes.data()), next.previous));
    next.patched = applied.patched; next.jitter_owned = applied.jitter_owned;
    next.constants_seen = applied.constants_seen; next.committed = applied.committed;
    next.owner = {applied.identity, generation, MotionInterval::unavailable, true};
    if (valid(applied.identity) && applied.patched && applied.jitter_owned && active_request.enabled) {
        if (!applied.constants_seen) next.owner = {applied.identity, generation, MotionInterval::same_eye, applied.reset};
        else {
            const auto& saved = ownership[applied.identity.token.index % ownership.size()];
            if (applied.committed && same(saved.camera, applied.identity) && saved.generation == generation &&
                saved.interval == MotionInterval::same_eye) next.owner = saved;
        }
    }
    next.epoch = upload_epoch.load(std::memory_order_acquire);
    AcquireSRWLockExclusive(&upload_snapshot_lock);
    upload_snapshot = next;
    ReleaseSRWLockExclusive(&upload_snapshot_lock);
}
struct UploadPublication {
    ~UploadPublication() { publish_upload_snapshot(); }
};
struct CameraApplication {
    CameraApplication() {
        camera_applications.fetch_add(1, std::memory_order_acq_rel);
        invalidate_upload_snapshot();
    }
    ~CameraApplication() { camera_applications.fetch_sub(1, std::memory_order_acq_rel); }
};
void clear_history() noexcept {
    invalidate_upload_snapshot();
    const OwnedCamera empty{};
    for (auto& eye : eyes) {
        assign(eye.camera, empty.bytes.data());
        eye.identity = {}; eye.temporal = {}; eye.camera_valid = eye.temporal_valid = false;
        eye.jitter_identity = {}; eye.jitter_phase = 0; eye.jitter_valid = false;
    }
    assign(applied.previous, empty.bytes.data());
    applied.identity = {}; applied.patched = applied.jitter_owned = applied.committed = applied.temporal_expected = false;
    applied.constants_seen = false;
    clear_applied_geometry(); geometry_eyes = {};
    ownership = {};
    ++generation;
}
void remember(const Identity identity, const MotionInterval interval, const bool reset) noexcept {
    if (!identity.token.valid) return;
    ownership[identity.token.index % ownership.size()] = {identity, generation, interval, reset};
}
void cut(const std::uintptr_t record) noexcept {
    const unsigned char value = 1;
    static_cast<void>(write(record + 0x8F0, &value, 1));
}

__declspec(guard(nocf)) void prepare_jitter() noexcept {
    // Native setup chooses one Halton phase per game frame. Alternating eyes
    // otherwise see only even/odd samples (opposite halves of horizontal jitter).
    // Use the native sampler with each eye's own phase, without changing native
    // frame ordinals or SL tokens. Both fields feed native raster/SL consumers.
    const auto request = request_reader();
    if (!request.stereo_jitter || !same_request(request, active_request) ||
        !applied.jitter_owned || !valid(applied.identity)) return;
    const auto sampler = sampler_address;
    std::uint64_t frame{};
    std::uint32_t mode{}, pattern{}, count{}, width{}, height{};
    float scale{};
    if (!read(sampler + 0x160, &frame, 8) || frame != applied.identity.token.index ||
        !read(sampler + 0x1A4, &mode, 4) || mode != 5 ||
        !read(sampler + 0x83C, &pattern, 4) || pattern != 4 ||
        !read(sampler + 0x840, &count, 4) || count < 2 || count > 4096 ||
        !read(sampler + 0x844, &scale, 4) || !std::isfinite(scale) || scale <= 0 || scale > 4 ||
        !read(sampler + 0x1B8, &width, 4) || !width || width > 65536 ||
        !read(sampler + 0x1BC, &height, 4) || !height || height > 65536) return;
    auto* context = reinterpret_cast<void*>(sampler);
    std::array<float, 2> sample{};
    const auto phase = eyes[applied.identity.eye == static_cast<std::uint32_t>(FrameEye::right) ? 1U : 0U].jitter_phase;
    sample_jitter(&context, sample.data(), pattern, phase % count, count);
    if (!std::isfinite(sample[0]) || !std::isfinite(sample[1])) return;
    const std::array<float, 4> pixel{sample[0] * 0.5F, sample[1] * -0.5F, 0, 0};
    const std::array<float, 4> projection{sample[0] * scale / static_cast<float>(width),
        sample[1] * scale / static_cast<float>(height), 0, 0};
    std::array<float, 8> before{};
    if (!read(sampler + 0x180, before.data(), sizeof(before))) return;
    if (!write(sampler + 0x180, pixel.data(), sizeof(pixel)) ||
        !write(sampler + 0x190, projection.data(), sizeof(projection)))
        static_cast<void>(write(sampler + 0x180, before.data(), sizeof(before)));
}

__declspec(guard(nocf)) void __fastcall render_hook(void* self, void* context) {
    const ScopedRender scope{};
    render_scope = {};
    Identity capture_owner{};
    UINT capture_qualification{};
    {
        std::lock_guard guard{history_mutex};
        NumericCamera current{};
        std::uint64_t ordinal{};
        const auto readable = capture_application.record && numeric(capture_application.record + 0x700, current);
        const auto ordinal_readable = read(sampler_address + 0x160, &ordinal, 8);
        capture_qualification = (render_thread != GetCurrentThreadId() ? 1U : 0U) |
            (capture_application.presentation != reinterpret_cast<std::uintptr_t>(self) ? 2U : 0U) |
            (!capture_application.record ? 4U : 0U) | (!readable ? 8U : 0U) |
            (readable && current != capture_application.numeric ? 16U : 0U) |
            (!ordinal_readable ? 32U : 0U) |
            (ordinal_readable && ordinal != capture_application.identity.token.index ? 64U : 0U) |
            (!capture_application.identity.found ? 128U : 0U) |
            (!capture_application.identity.token.valid ? 256U : 0U);
        if (capture_qualification == 0U)
            capture_owner = capture_application.identity;
    }
    // A nested Render starts with no identity unless its own main setup matches.
    const afw::shadow_capture::Scope capture_scope{capture_owner,reinterpret_cast<std::uintptr_t>(self),capture_qualification};
#if XRFB_NATIVE_HISTORY_TRACE
    geometry_trace_presentation = reinterpret_cast<std::uintptr_t>(self);
#endif
    if (installed.load(std::memory_order_acquire) && !stopped.load(std::memory_order_acquire)) {
        std::lock_guard guard{history_mutex};
        const auto native = pointer(reinterpret_cast<std::uintptr_t>(self) + 8);
        const auto render_context = native ? pointer(native + 0x4738) : 0;
        const auto graphics = render_context ? pointer(render_context + 0x348) : 0;
        NumericCamera current{};
        if (render_thread == GetCurrentThreadId() && applied.record &&
            graphics && pointer(graphics + 0x1E8) == applied.record &&
            numeric(applied.record + 0x700, current) && current == applied.numeric) {
            prepare_jitter();
            if (owns_presentation(reinterpret_cast<std::uintptr_t>(self), applied.identity))
                render_scope = {applied.identity, reinterpret_cast<std::uintptr_t>(self), generation};
        }
    }
#if XRFB_NATIVE_HISTORY_TRACE
    observe_geometry(0, render_scope.presentation ? 0U : 1U, reinterpret_cast<std::uintptr_t>(self));
#endif
    original_render(self, context);
}

__declspec(guard(nocf)) void __fastcall setup_hook(void* self, void* context, void* parameters, void* data, bool flag) {
    original_setup(self, context, parameters, data, flag);
    if (!installed.load(std::memory_order_acquire) || stopped.load(std::memory_order_acquire)) {
#if XRFB_NATIVE_HISTORY_TRACE
        observe_geometry(1, 2, reinterpret_cast<std::uintptr_t>(self), reinterpret_cast<std::uintptr_t>(parameters));
#endif
        return;
    }
    std::lock_guard guard{history_mutex};
    const auto presentation = reinterpret_cast<std::uintptr_t>(self);
    const auto output = reinterpret_cast<std::uintptr_t>(parameters);
    unsigned char view_type{};
    const auto camera = pointer(presentation + 0x38);
    {
        const auto native = pointer(presentation + 8);
        const auto context_ptr = native ? pointer(native + 0x4738) : 0;
        const auto graphics = context_ptr ? pointer(context_ptr + 0x348) : 0;
        NumericCamera current{};
        std::uint64_t ordinal{};
        if (render_thread == GetCurrentThreadId() && capture_application.identity.found &&
            capture_application.identity.token.valid && graphics && capture_application.record &&
            pointer(graphics + 0x1E8) == capture_application.record &&
            numeric(capture_application.record + 0x700, current) && current == capture_application.numeric &&
            read(sampler_address + 0x160, &ordinal, 8) && ordinal == capture_application.identity.token.index &&
            output && read(output + 0x450, &view_type, 1) && view_type == 3 &&
            pointer(output + 0x30) == native && camera && pointer(output + 0x10) == camera)
            capture_application.presentation = presentation;
    }
    // Main geometry preparation precedes Render(+0x80) and native SL constants.
    // Qualify it by the exact applied camera/token, not by Render's TLS scope.
    // The main record, numeric camera, native ordinal and parameter pointers
    // must all match; auxiliary views and AFR remain ineligible.
    if (!owns_presentation(presentation, applied.identity) ||
        !output || !read(output + 0x450, &view_type, 1) || view_type != 3 ||
        pointer(output + 0x30) != pointer(presentation + 8) ||
        !camera || !pointer(output + 0x10)) {
#if XRFB_NATIVE_HISTORY_TRACE
        observe_geometry(1, 3, presentation, output);
#endif
        return;
    }
    if (pointer(output + 0x10) != camera) {
        const auto repaired = repair_shared_geometry(presentation, output);
#if XRFB_NATIVE_HISTORY_TRACE
        observe_geometry(1, repaired ? 0U : 3U, presentation, output);
#else
        static_cast<void>(repaired);
#endif
        return;
    }
    invalidate_upload_snapshot();
    const UploadPublication upload_publication{};
    const auto reject = [] {
        applied.geometry_ready = false;
        remember(applied.identity, MotionInterval::unavailable, true);
    };
    // Selection belongs to the exact applied token, not this call's order.
    // Repeated setup calls must retain N-2 even after PostRender captures N.
    if (!applied.geometry_selected) {
        const auto& previous = geometry_eyes[applied.identity.eye == static_cast<std::uint32_t>(FrameEye::right) ? 1U : 0U];
        const auto continuous = !applied.reset && previous.valid && previous.generation == generation &&
            previous.presentation == presentation && previous.identity.eye == applied.identity.eye &&
            applied.identity.token.index == previous.identity.token.index + 2U &&
            applied.identity.render_id == previous.identity.render_id + 2U;
        if (continuous) {
            applied.geometry_previous = previous.camera;
#if XRFB_NATIVE_HISTORY_TRACE
            applied.geometry_source = previous.identity; applied.geometry_source_generation = previous.generation;
#endif
        }
        else {
            // Warm-up/cut: seed a coherent current camera, then capture the
            // game's raw camera cache at PostRender for the next same-eye frame.
            if (!geometry_parameters(output, applied.geometry_previous, false)) {
                reject();
#if XRFB_NATIVE_HISTORY_TRACE
                observe_geometry(1, 4, presentation, output);
#endif
                return;
            }
            applied.reset = true; cut(applied.record);
        }
        applied.presentation = presentation; applied.geometry_camera = camera;
        applied.geometry_selected = true;
    }
    GeometryCamera before{};
    if (applied.presentation != presentation || applied.geometry_camera != camera ||
        !geometry_parameters(output, before, true)) {
        reject();
#if XRFB_NATIVE_HISTORY_TRACE
        observe_geometry(1, 5, presentation, output);
#endif
        return;
    }
    if (!select_geometry(output, applied.geometry_previous)) {
        static_cast<void>(select_geometry(output, before));
        reject();
#if XRFB_NATIVE_HISTORY_TRACE
        observe_geometry(1, 6, presentation, output);
#endif
        return;
    }
    afw::pipeline_capture::bytes(applied.identity.render_id,"geometry-native-previous-camera",&before,sizeof(before));
    afw::pipeline_capture::bytes(applied.identity.render_id,"geometry-selected-previous-camera",&applied.geometry_previous,sizeof(applied.geometry_previous));
    GeometryCamera captured_current{};
    if(geometry_parameters(output,captured_current,false))
        afw::pipeline_capture::bytes(applied.identity.render_id,"geometry-current-camera",&captured_current,sizeof(captured_current));
    applied.geometry_ready = true;
#if XRFB_NATIVE_HISTORY_TRACE
    observe_geometry(1, 0, presentation, output);
#endif
}

__declspec(guard(nocf)) void __fastcall post_render_hook(void* self) {
    const auto presentation = reinterpret_cast<std::uintptr_t>(self);
    Identity identity{};
    std::uint64_t captured_generation{};
    std::uintptr_t camera{};
    if (installed.load(std::memory_order_acquire) && !stopped.load(std::memory_order_acquire)) {
        std::lock_guard guard{history_mutex};
        if (applied.geometry_ready && applied.presentation == presentation &&
            owns_presentation(presentation, applied.identity) &&
            pointer(presentation + 0x38) == applied.geometry_camera) {
            identity = applied.identity; captured_generation = generation; camera = applied.geometry_camera;
        }
    }
#if XRFB_NATIVE_HISTORY_TRACE
    observe_geometry(2, identity.found ? 0U : 7U, presentation, 0, identity);
#endif
    // Native PostRender writes the raw view/projection/origin of the camera
    // actually used. It is a separate lifecycle call, not part of Render().
    original_post_render(self);
    if (!identity.found || stopped.load(std::memory_order_acquire)) {
#if XRFB_NATIVE_HISTORY_TRACE
        observe_geometry(3, 8, presentation, 0, identity);
#endif
        return;
    }
    std::lock_guard guard{history_mutex};
    GeometryCamera current{};
    if (captured_generation != generation || !owns_presentation(presentation, identity) ||
        !applied.geometry_ready || applied.presentation != presentation ||
        pointer(presentation + 0x38) != camera ||
        !read(presentation + 0x11380, &current, sizeof(current)) || !finite(current)) {
#if XRFB_NATIVE_HISTORY_TRACE
        observe_geometry(3, 9, presentation, 0, identity);
#endif
        return;
    }
    auto& eye = geometry_eyes[identity.eye == static_cast<std::uint32_t>(FrameEye::right) ? 1U : 0U];
    if (eye.valid && same(eye.identity, identity)) {
#if XRFB_NATIVE_HISTORY_TRACE
        observe_geometry(3, 10, presentation, 0, identity);
#endif
        return;
    }
    eye = {current, identity, presentation, generation, true};
#if XRFB_NATIVE_HISTORY_TRACE
    observe_geometry(3, 0, presentation, 0, identity);
#endif
}

__declspec(guard(nocf)) void __fastcall publish_hook(void* self, void* input, std::uint32_t view) {
    if (view == 0 && installed.load(std::memory_order_acquire) && !stopped.load(std::memory_order_acquire)) {
        Publication value{};
        value.identity = lookup(dlss::current_simulation_frame_token());
        value.request = request_reader();
        value.receiver = pointer(reinterpret_cast<std::uintptr_t>(self) + 8);
        // Disabled/unowned updates also enter the ledger: an identical camera
        // cannot accidentally borrow a pending stereo frame's ownership.
        if (value.receiver && numeric(reinterpret_cast<std::uintptr_t>(input), value.camera)) {
            AcquireSRWLockExclusive(&publication_lock);
            value.serial = ++publication_serial;
            auto& destination = publications[publication_cursor++ % publications.size()];
            if (destination.serial) ++queue_epoch;
            destination = value;
            ReleaseSRWLockExclusive(&publication_lock);
        } else ++queue_epoch;
    }
    original_publish(self, input, view);
}

__declspec(guard(nocf)) void __fastcall apply_hook(void* self, void* input, std::uint32_t view) {
    if (view != 0 || !installed.load(std::memory_order_acquire) || stopped.load(std::memory_order_acquire)) {
        original_apply(self, input, view); return;
    }
    // Invalidate before native camera writes. Numeric/frame checks alone can
    // otherwise momentarily accept the prior snapshot during an application.
    const CameraApplication application{};
    NumericCamera incoming{};
    const auto readable = numeric(reinterpret_cast<std::uintptr_t>(input), incoming);
    Publication source{};
    std::uint32_t matches{};
    AcquireSRWLockExclusive(&publication_lock);
    Publication* selected{};
    for (auto& candidate : publications) {
        if (candidate.serial && candidate.receiver == reinterpret_cast<std::uintptr_t>(self) &&
            readable && candidate.camera == incoming) {
            ++matches;
            if (!selected || candidate.serial < selected->serial) selected = &candidate;
        }
    }
    if (selected) {
        source = *selected;
        if (matches != 1) {
            source.identity = {};
            for (auto& candidate : publications)
                if (candidate.serial && candidate.receiver == selected->receiver && candidate.camera == incoming)
                    candidate.identity = {};
        }
        *selected = {};
    }
    ReleaseSRWLockExclusive(&publication_lock);

    restore_native_previous(reinterpret_cast<std::uintptr_t>(self));
    // The original consumes the owning input. Never inspect it afterwards.
    original_apply(self, input, view);
    const auto request = request_reader();
    const auto record = record_for(reinterpret_cast<std::uintptr_t>(self));
    NumericCamera current{};
    unsigned char native_cut{};
    const auto usable = record && numeric(record + 0x700, current) && current == incoming &&
        read(record + 0x8F0, &native_cut, 1);
    std::lock_guard guard{history_mutex};
    const UploadPublication upload_publication{};
    if (render_thread && render_thread != GetCurrentThreadId()) {
        remember(source.identity, MotionInterval::unavailable, true); return;
    }
    render_thread = GetCurrentThreadId();
    // Save the engine's own previous camera before any AFW selection. Retain
    // this separately across clear_history(): its cut detector must recover
    // while moving even when the stereo histories are still warming up.
    NumericCamera previous{};
    native_previous.valid = usable && numeric(record + 0x770, previous);
    native_previous.selected_valid = false;
    if (native_previous.valid) {
        assign(native_previous.camera, reinterpret_cast<void*>(record + 0x770));
        native_previous.record = record;
        native_previous.current = current;
    }
    const auto epoch = queue_epoch.load(std::memory_order_acquire);
    if (!same_request(request, active_request) || active_record != record || epoch != active_queue_epoch) {
        clear_history(); active_request = request; active_record = record; active_queue_epoch = epoch;
    }
    // Capture ownership is independent of native same-eye history repair.
    // Mono and AFR v1 must be observable without enabling that repair.
    capture_application = {};
    if (usable && matches == 1 && same_request(source.request, request)) {
        capture_application = {source.identity, current, record, 0};
        afw::pipeline_capture::frame(source.identity, true);
        afw::pipeline_capture::bytes(source.identity.render_id,"camera-identity",&source.identity,sizeof(source.identity));
        afw::pipeline_capture::bytes(source.identity.render_id,"native-current-camera",&current,sizeof(current));
        afw::pipeline_capture::bytes(source.identity.render_id,"native-previous-camera",native_previous.camera.bytes.data(),native_previous.camera.bytes.size());
    }
    if (!request.stereo_jitter) {
        if (applied.identity.found) clear_history();
        return;
    }
    if (!usable || !same_request(source.request, request) ||
        matches != 1 || !valid(source.identity)) {
        clear_history();
        remember(source.identity, MotionInterval::adjacent, true); return;
    }
    if (same(applied.identity, source.identity) && applied.numeric == current && applied.jitter_owned) {
        if (applied.patched) {
            restore_previous(record, applied.previous);
            if (applied.reset) cut(record);
        }
        prepare_jitter();
        return; // Repeated consumer: selected history stays unchanged.
    }
    const auto sequential = !applied.identity.found ||
        (source.identity.token.index == applied.identity.token.index + 1U &&
         source.identity.render_id == applied.identity.render_id + 1U &&
         source.identity.eye != applied.identity.eye);
    if (native_cut || !sequential) clear_history();
    auto& eye = eyes[source.identity.eye == static_cast<std::uint32_t>(FrameEye::right) ? 1U : 0U];
    if (!request.enabled) {
        clear_applied_geometry();
        // AFR keeps native adjacent-frame camera/matrix history. Its private
        // DLSS path composes that motion to the same eye. Merely having AFW's
        // native repair disabled is not a temporal discontinuity: resetting
        // here on every AFR frame prevents reconstruction from accumulating.
        const auto continuous_jitter = eye.jitter_valid &&
            source.identity.token.index == eye.jitter_identity.token.index + 2U &&
            source.identity.render_id == eye.jitter_identity.render_id + 2U;
        eye.jitter_phase = continuous_jitter ? eye.jitter_phase + 1U : 0U;
        eye.jitter_identity = source.identity; eye.jitter_valid = true;
        applied.identity = source.identity; applied.numeric = current; applied.record = record;
        applied.patched = applied.committed = applied.temporal_expected = false;
        applied.constants_seen = false;
        applied.jitter_owned = true; applied.reset = native_cut || !sequential;
        remember(source.identity, MotionInterval::adjacent, applied.reset);
        prepare_jitter();
        return;
    }
    const auto continuous = eye.camera_valid && eye.temporal_valid &&
        source.identity.token.index == eye.identity.token.index + 2U &&
        source.identity.render_id == eye.identity.render_id + 2U;
    TemporalState before{};
    const auto temporal_readable = matrix_state(before);
    if(temporal_readable)afw::pipeline_capture::bytes(source.identity.render_id,"native-temporal-before-repair",&before,sizeof(before));
    const auto reset = native_cut || !continuous || !temporal_readable;
    // Advance only once for an exactly owned new same-eye application.
    eye.jitter_phase = continuous ? (eye.jitter_phase + 1U) : 0U;
    eye.jitter_identity = source.identity; eye.jitter_valid = true;
    // Current pose is untouched. Restore only the engine's previous camera.
    assign(applied.previous, continuous ? eye.camera.bytes.data() : reinterpret_cast<void*>(record + 0x700));
    restore_previous(record, applied.previous);
    applied.expected_previous = eye.temporal.current;
    applied.temporal_expected = continuous && temporal_readable;
    if (applied.temporal_expected && !select_temporal(eye.temporal)) {
        // Roll back partial matrix writes. The frame remains reset/unavailable
        // instead of feeding mixed-interval guides to the compositor.
        static_cast<void>(select_temporal(before));
        applied.temporal_expected = false;
    }
    afw::pipeline_capture::bytes(source.identity.render_id,"selected-previous-camera",applied.previous.bytes.data(),applied.previous.bytes.size());
    TemporalState after{};
    if(matrix_state(after))afw::pipeline_capture::bytes(source.identity.render_id,"native-temporal-after-repair",&after,sizeof(after));
    applied.identity = source.identity; applied.numeric = current; applied.record = record;
    clear_applied_geometry();
    applied.patched = applied.jitter_owned = true;
    applied.reset = reset || (continuous && !applied.temporal_expected);
    applied.committed = false;
    applied.constants_seen = false;
    if (applied.reset) cut(record);
    assign(eye.camera, reinterpret_cast<void*>(record + 0x700));
    eye.camera_valid = true; eye.temporal_valid = false; eye.identity = source.identity;
    remember(source.identity, MotionInterval::unavailable, true); // Commit at native constants boundary.
    prepare_jitter();
}

struct Hook { std::uintptr_t slot{}, target{}; void* replacement{}; bool installed{}; };
std::array<Hook, 7> hooks{};
bool exchange(Hook& hook, const bool install) noexcept {
    auto* slot = reinterpret_cast<void**>(base + hook.slot);
    DWORD old{};
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
    const auto expected = install ? reinterpret_cast<void*>(base + hook.target) : hook.replacement;
    const auto replacement = install ? hook.replacement : reinterpret_cast<void*>(base + hook.target);
    const auto previous = InterlockedCompareExchangePointer(slot, replacement, expected);
    DWORD ignored{}; static_cast<void>(VirtualProtect(slot, sizeof(void*), old, &ignored));
    if (previous != expected) return false;
    hook.installed = install; return true;
}
bool supported(const dlss::LogSink log, const bool allow_saved_profile) noexcept {
    // A saved profile may install only on the initial startup attempt.
    // Newly discovered locations are saved, never hot-installed during loading.
    const auto module = GetModuleHandleW(nullptr);
    std::optional<std::wstring> identity;
    std::optional<view_history_scan::Addresses> found;
    const char* failure = "unsupported package or unavailable module";
    view_history_scan::Report report{};
    bool from_saved_profile{};
    try {
        identity = history_profile::executable_identity(module);
        if (!identity) {
            if (log) log("Native history discovery unavailable: FH6 package/executable identity could not be validated");
            return false;
        }
        if (log && std::wstring_view(*identity).starts_with(L"unpackaged:"))
            log("Native history using unpackaged FH6 executable identity (Steam); renderer signatures and saved-profile validation remain required");
        if (allow_saved_profile) {
            found = history_profile::load(module, *identity);
            from_saved_profile = found.has_value();
        }
        if (from_saved_profile) {
            report.found = report.checked = 0xFFFFFU;
            if (log) log("Native history saved profile validated at startup; live scanning skipped");
        } else {
            if (log) log("Native history signature scan starting (discovery only; restart required before installation)");
            found = view_history_scan::discover(module, &failure, &report);
        }
    } catch (...) { failure = "exception during optional address discovery"; }
    discovered_location_status.store(report.found |
        (static_cast<std::uint64_t>(report.checked) << 20U), std::memory_order_release);
    if (!found) {
        if (log && failure) log(failure);
        return false;
    }
    base = reinterpret_cast<std::uintptr_t>(module);
    discovered_addresses = *found;
    sampler_address = found->sampler;
    if (log) {
        constexpr std::array names{
            "publication", "application", "render", "jitter_sampler_function",
            "setup", "post_render", "assignment", "geometry_reader", "temporal_advance",
            "geometry_writer", "jitter_call", "jitter_store", "live_sampler",
            "publication_slot", "application_slot_1", "application_slot_2", "application_slot_3",
            "render_slot", "setup_slot", "post_render_slot"};
        const std::array addresses{
            found->publish, found->apply, found->render, found->jitter,
            found->setup, found->post, found->assign, found->geometry_read, found->advance,
            found->geometry_writer, found->jitter_call, found->jitter_store, found->sampler,
            found->slots[0], found->slots[1], found->slots[2], found->slots[3],
            found->slots[4], found->slots[5], found->slots[6]};
        for (std::size_t i{}; i < addresses.size(); ++i) {
            char message[160]{};
            std::snprintf(message, sizeof(message), "Native history resolved %s rva=0x%llX",
                names[i], static_cast<unsigned long long>(addresses[i] - base));
            log(message);
        }
    }
    if (!from_saved_profile) {
        bool saved{};
        try { saved = history_profile::save(module, *identity, *found); }
        catch (...) { /* Persistence failures leave all new hooks uninstalled. */ }
        profile_restart_required.store(saved, std::memory_order_release);
        if (log) log(saved
            ? "Native history profile saved to CheekyRender/fh6-history-profile.ini; restart FH6 to install; no discovered history hooks installed this session"
            : "Native history addresses found but profile could not be saved; no discovered history hooks installed");
        return false;
    }
    const std::array targets{
        found->publish, found->apply, found->apply, found->apply,
        found->render, found->setup, found->post};
    const std::array<void*, 7> replacements{
        reinterpret_cast<void*>(&publish_hook),
        reinterpret_cast<void*>(&apply_hook),
        reinterpret_cast<void*>(&apply_hook),
        reinterpret_cast<void*>(&apply_hook),
        reinterpret_cast<void*>(&render_hook),
        reinterpret_cast<void*>(&setup_hook),
        reinterpret_cast<void*>(&post_render_hook)};
    for (std::size_t i{}; i < hooks.size(); ++i) {
        const auto slot = found->slots[i];
        if (!slot || pointer(slot) != targets[i]) return false;
        hooks[i] = {slot - base, targets[i] - base, replacements[i]};
    }
    return true;
}
}  // namespace

void start(const IdentityLookup identity, const RequestReader request, const dlss::LogSink log) noexcept {
    if (installation_attempted) return;
    installation_attempted = true;
    // Consume the startup opportunity even if package/module validation fails.
    // A later retry must never become a live hook-installation opportunity.
    const bool allow_saved_profile = !saved_profile_checked;
    saved_profile_checked = true;
    if (!identity || !request || !supported(log, allow_saved_profile)) {
        if (profile_restart_required.load(std::memory_order_acquire)) return;
        if (log) log("AFW native per-eye history unavailable: optional signature/sampler discovery missing or ambiguous; VR stays enabled");
        if (log) log("AFR DLSS-FG requires native same-eye history: FG guides are unavailable until history discovery succeeds");
        return;
    }
    lookup = identity; request_reader = request;
    original_publish = reinterpret_cast<CameraFn>(discovered_addresses.publish);
    original_apply = reinterpret_cast<CameraFn>(discovered_addresses.apply);
    assign_camera = reinterpret_cast<AssignFn>(discovered_addresses.assign);
    original_render = reinterpret_cast<RenderFn>(discovered_addresses.render);
    original_setup = reinterpret_cast<SetupFn>(discovered_addresses.setup);
    original_post_render = reinterpret_cast<PostRenderFn>(discovered_addresses.post);
    sample_jitter = reinterpret_cast<JitterFn>(discovered_addresses.jitter);
    for (auto& hook : hooks) {
        if (!exchange(hook, true)) {
            for (auto& installed_hook : hooks) if (installed_hook.installed) static_cast<void>(exchange(installed_hook, false));
            if (log) log("AFW native per-eye history unavailable: native slot changed during installation");
            return;
        }
    }
    installed.store(true, std::memory_order_release);
    if (log) {
        log("Native stereo per-eye history installed at startup from validated saved profile");
        log("Native stereo per-eye jitter enabled for AFR/AFW/AFR v2/AFR DLSS-FG; history repair requires exact queue ownership");
    }
}
bool active() noexcept {
    return installed.load(std::memory_order_acquire) &&
           !stopped.load(std::memory_order_acquire);
}
std::uint64_t discovery_locations() noexcept {
    return discovered_location_status.load(std::memory_order_acquire);
}
std::uintptr_t validated_sampler_address() noexcept {
    if (stopped.load(std::memory_order_acquire)) return 0;
    return installed.load(std::memory_order_acquire) ||
        profile_restart_required.load(std::memory_order_acquire) ? sampler_address : 0;
}
bool restart_required() noexcept {
    return profile_restart_required.load(std::memory_order_acquire);
}
void retry(const IdentityLookup identity, const RequestReader request,
           const dlss::LogSink log) noexcept {
    if (active() || restart_required() || stopped.load(std::memory_order_acquire)) return;
    installation_attempted = false;
    start(identity, request, log);
}
void stop() noexcept {
    // Never release native owning references on the interop worker thread.
    // Module/camera caches live through process teardown like the GPU caches.
    stopped.store(true, std::memory_order_release);
    invalidate_upload_snapshot();
}
#if XRFB_NATIVE_HISTORY_TRACE
void* installed_camera_hook(const std::uintptr_t slot_rva) noexcept {
    if (slot_rva == 0x6EA9638) return packed_motion::installed_velocity_hook();
    if (!installed.load(std::memory_order_acquire) || stopped.load(std::memory_order_acquire)) return nullptr;
    for (const auto& hook : hooks)
        if (hook.installed && hook.slot == slot_rva) return hook.replacement;
    return nullptr;
}
#endif
#if XRFB_OBJECT_HISTORY_TRACE
Identity observed_camera() noexcept {
    if (!installed.load(std::memory_order_acquire) || stopped.load(std::memory_order_acquire)) return {};
    std::unique_lock guard{history_mutex, std::try_to_lock};
    NumericCamera current{};
    std::uint64_t frame{};
    if (!guard.owns_lock() || !valid(applied.identity) || !applied.jitter_owned ||
        !applied.record || !numeric(applied.record + 0x700, current) || current != applied.numeric ||
        !read(sampler_address + 0x160, &frame, 8) || frame != applied.identity.token.index) return {};
    return applied.identity;
}
#endif
void commit_constants(const Identity identity, const std::uint32_t viewport, const bool reset) noexcept {
    if (viewport != 0 || !installed.load(std::memory_order_acquire) || stopped.load(std::memory_order_acquire)) return;
    std::lock_guard guard{history_mutex};
    if (render_thread != GetCurrentThreadId() || !same(identity, applied.identity) || !applied.patched) {
#if XRFB_NATIVE_HISTORY_TRACE
        observe_geometry(4, 11, geometry_trace_presentation, 0, identity, reset ? 2048U : 0U);
#endif
        return;
    }
    invalidate_upload_snapshot();
    const UploadPublication upload_publication{};
    applied.constants_seen = true;
    const auto request = request_reader();
    TemporalState state{};
    if (!request.enabled || !same_request(request, active_request) || !applied.geometry_ready || !matrix_state(state) ||
        (applied.temporal_expected && !applied.reset && !reset &&
         !equal(state.previous, applied.expected_previous))) {
        remember(identity, MotionInterval::unavailable, true);
#if XRFB_NATIVE_HISTORY_TRACE
        observe_geometry(4, 12, geometry_trace_presentation, 0, identity, reset ? 2048U : 0U);
#endif
        return;
    }
    if (applied.committed) {
#if XRFB_NATIVE_HISTORY_TRACE
        observe_geometry(4, 13, geometry_trace_presentation, 0, identity, reset ? 2048U : 0U);
#endif
        return; // Private constants and repeated consumers cannot advance the cache.
    }
    if (reset && !applied.reset) {
        // A native temporal discontinuity can occur independently of the camera
        // record's cut flag. Invalidate both eyes while retaining owning caches.
        for (auto& cached : eyes) cached.camera_valid = cached.temporal_valid = false;
        geometry_eyes = {};
        ownership = {}; ++generation; applied.reset = true;
    }
    auto& eye = eyes[identity.eye == static_cast<std::uint32_t>(FrameEye::right) ? 1U : 0U];
    eye.temporal = state; eye.temporal_valid = true;
    applied.committed = true;
    remember(identity, MotionInterval::same_eye, applied.reset || reset);
#if XRFB_NATIVE_HISTORY_TRACE
    observe_geometry(4, 0, geometry_trace_presentation, 0, identity, reset ? 2048U : 0U);
#endif
}
GuideOwnership guides(const Identity identity) noexcept {
    GuideOwnership result{}; result.camera = identity;
    if (!installed.load(std::memory_order_acquire) || stopped.load(std::memory_order_acquire)) return result;
    std::lock_guard guard{history_mutex};
    result.generation = generation;
    if (!identity.token.valid) { result.interval = MotionInterval::unavailable; result.reset = true; return result; }
    const auto& saved = ownership[identity.token.index % ownership.size()];
    if (same(saved.camera, identity) && saved.generation == generation) return saved;
    const auto request = request_reader();
    if (request.enabled) { result.interval = MotionInterval::unavailable; result.reset = true; }
    return result;
}
GuideOwnership upload_history(UploadDiagnostic* diagnostic) noexcept {
    GuideOwnership result{}; result.interval = MotionInterval::unavailable; result.reset = true;
    if (diagnostic) *diagnostic = {};
    const auto reject = [&](const std::uint32_t reason) {
        if (diagnostic) diagnostic->reason = reason;
        return result;
    };
    if (!installed.load(std::memory_order_acquire) || stopped.load(std::memory_order_acquire)) return reject(1);
    UploadSnapshot snapshot{};
    AcquireSRWLockShared(&upload_snapshot_lock);
    snapshot = upload_snapshot;
    ReleaseSRWLockShared(&upload_snapshot_lock);
    NumericCamera current{}, previous{}; std::uint64_t frame{};
    if (diagnostic) {
        diagnostic->camera = snapshot.camera; diagnostic->record = snapshot.record;
        diagnostic->generation = snapshot.generation; diagnostic->constants_seen = snapshot.constants_seen;
        diagnostic->committed = snapshot.committed;
    }
    if (camera_applications.load(std::memory_order_acquire) ||
        snapshot.epoch != upload_epoch.load(std::memory_order_acquire)) return reject(9);
    if (!valid(snapshot.camera) || !snapshot.patched || !snapshot.jitter_owned) return reject(3);
    const auto request = request_reader();
    if (!request.enabled || !same_request(request, snapshot.request)) return reject(4);
    if (!snapshot.record || !numeric(snapshot.record + 0x700, current) || current != snapshot.current) return reject(5);
    const auto previous_read = numeric(snapshot.record + 0x770, previous);
    if (diagnostic) {
        diagnostic->previous = previous; diagnostic->selected_previous = snapshot.previous;
        for (std::uint32_t i{}; i < previous.size(); ++i)
            if (previous[i] != snapshot.previous[i]) { diagnostic->previous_mismatch = i; break; }
    }
    if (!previous_read || previous != snapshot.previous) return reject(6);
    if (!read(sampler_address + 0x160, &frame, 8) || frame != snapshot.camera.token.index) return reject(7);
    if (camera_applications.load(std::memory_order_acquire) ||
        snapshot.epoch != upload_epoch.load(std::memory_order_acquire)) return reject(9);
    // Geometry uploads precede SL constants for almost every observed frame.
    // At this phase the tagged current/selected previous camera is already
    // applied, but DLSS's later native-matrix validation has not run. Do not
    // require that later commit to select this frame's object history.
    if (!snapshot.constants_seen) {
        if (diagnostic) diagnostic->reason = 0;
        return snapshot.owner;
    }
    // Once constants have been checked, a failed commit must remain rejected.
    const auto& owner = snapshot.owner;
    if (snapshot.committed && same(owner.camera, snapshot.camera) && owner.generation == snapshot.generation && owner.interval == MotionInterval::same_eye) {
        if (diagnostic) diagnostic->reason = 0;
        return owner;
    }
    return reject(8);
}
GuideOwnership presentation_history(const std::uintptr_t presentation) noexcept {
    auto result = upload_history();
    if (!result.camera.found || result.interval != MotionInterval::same_eye) return result;
    std::lock_guard guard{history_mutex};
    if (!owns_presentation(presentation, result.camera) || !applied.geometry_ready ||
        applied.presentation != presentation || generation != result.generation) {
        result.interval = MotionInterval::unavailable; result.reset = true;
    }
    return result;
}
}  // namespace xrfb::fh6::view_history

#include "fh6_native_history_trace.hpp"

#if XRFB_NATIVE_HISTORY_TRACE

#include "fh6_profile_discovery.hpp"
#include "xrfb/frame_transport_protocol.hpp"
#include <appmodel.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string_view>

namespace xrfb::fh6::native_trace {
namespace {

using Camera = std::array<unsigned char, 0x60>;
using Matrix = std::array<unsigned char, 0x40>;
using CameraFn = void (__fastcall*)(void*, void*, std::uint32_t);
using RenderFn = void (__fastcall*)(void*, void*);
using VelocityFn = void (__fastcall*)(void*, void*, void*);

enum class Stage { publish, apply_before, apply_after, render_begin, render_end,
                   constants, resource, evaluation, velocity_begin, velocity_end, geometry };
struct Event {
    std::uint64_t sequence{}, qpc{}, object{}, record{}, publication{}, application{}, scope{};
    std::uint64_t native_key{}, texture{}, command{};
    Identity identity{};
    Camera incoming{}, current{}, previous{};
    Matrix motion{}, sl_motion{};
    std::array<Matrix, 6> temporal{};
    std::array<Matrix, 2> shader_camera{};
    std::array<unsigned char, 16> jitter{};
    std::uint64_t processor{}, sampler_frame{}, velocity_sequence{};
    std::array<unsigned char, 8> sl_jitter{};
    std::uint32_t sl_motion_jittered{0xFFFFFFFFU};
    std::uint32_t sampler_reset{}, sampler_mode{}, sampler_velocity{};
    std::uint32_t thread{}, view{}, matches{}, reads{}, reset{}, sl_reset{}, cut{};
    std::uint32_t viewport{0xFFFFFFFFU}, type{0xFFFFFFFFU};
    bool explicit_frame{};
    Stage stage{};
    GeometryObservation geometry{};
};
struct Pending {
    std::uint64_t receiver{}, publication{};
    std::uint32_t view{};
    Camera camera{};
    Identity identity{};
};
struct Applied {
    std::uint64_t record{}, application{}, publication{};
    std::uint32_t matches{};
    Camera camera{};
    Identity identity{};
};
struct RenderScope {
    std::uint64_t object{}, record{}, id{};
    Identity token_identity{};
    std::uint32_t token_viewport{0xFFFFFFFFU};
};
thread_local RenderScope render_scope{};
// This is an observed generation call with exact camera ownership, not an
// assumed latest frame. SetConstants validates its camera snapshot again.

constexpr std::size_t event_capacity = 4096;
constexpr std::uint64_t event_limit = 60000;
std::array<Event, event_capacity> events{};
std::array<Pending, 512> pending{};
std::array<Applied, 128> applied{};
// Velocity dispatch runs on a worker pool, while SL constants run on the
// submission thread. Immutable ownership, rather than thread locality, joins
// those observations. The ring is guarded by the same optional trace lock.
std::array<Event, 128> velocities{};
std::size_t velocity_cursor{};
SRWLOCK lock = SRWLOCK_INIT;
std::size_t pending_cursor{}, applied_cursor{};
std::uint64_t read_cursor{}, write_cursor{};
std::atomic<std::uint64_t> sequence{}, dropped{}, unmatched{}, ambiguous{}, overwritten{};
std::atomic<std::uint64_t> start_qpc{};
std::atomic<bool> enabled{}, finished{};
std::atomic<std::uint32_t> in_flight{};
struct HookScope {
    HookScope() noexcept { in_flight.fetch_add(1, std::memory_order_acq_rel); }
    ~HookScope() { in_flight.fetch_sub(1, std::memory_order_acq_rel); }
};
std::uint64_t frequency{}, deadline_ticks{};
std::uintptr_t base{};
IdentityLookup identity_lookup{};
CaptureRequested capture_requested{};
dlss::LogSink log_sink{};
HANDLE file{INVALID_HANDLE_VALUE};
HANDLE geometry_file{INVALID_HANDLE_VALUE};
bool started{}, announced{}, footer_written{};
CameraFn original_publish{}, original_apply{};
RenderFn original_render{};
VelocityFn original_velocity{};

struct Hook { std::uintptr_t slot{}, target{}; void* replacement{}; bool installed{}; void* forwarding{}; };
std::array<Hook, 6> hooks{};

bool read_bytes(const std::uintptr_t address, void* output, const std::size_t size) noexcept {
    if (address == 0) return false;
    __try { std::memcpy(output, reinterpret_cast<const void*>(address), size); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
std::uintptr_t pointer(const std::uintptr_t address) noexcept {
    std::uintptr_t result{};
    static_cast<void>(read_bytes(address, &result, sizeof(result)));
    return result;
}
bool camera(const std::uintptr_t address, Camera& result) noexcept {
    // Only fields actually assigned by 981F60. Padding is not initialized and
    // reference-counted +60/+68 ownership fields must never be copied/touched.
    result = {};
    return read_bytes(address, result.data(), 8) &&
        read_bytes(address + 0x10, result.data() + 0x10, 0x47) &&
        read_bytes(address + 0x58, result.data() + 0x58, 4);
}
std::uint64_t hash(const void* bytes, const std::size_t size) noexcept {
    const auto* data = static_cast<const unsigned char*>(bytes);
    std::uint64_t result = 14695981039346656037ULL;
    for (std::size_t i{}; i < size; ++i) result = (result ^ data[i]) * 1099511628211ULL;
    return result;
}
std::uint64_t qpc() noexcept {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return static_cast<std::uint64_t>(value.QuadPart);
}
bool active() noexcept {
    if (!enabled.load(std::memory_order_acquire)) return false;
    const auto begin = start_qpc.load(std::memory_order_acquire);
    if (begin == 0) return false;
    if (qpc() - begin >= deadline_ticks || sequence.load(std::memory_order_relaxed) >= event_limit) {
        finished.store(true, std::memory_order_release);
        enabled.store(false, std::memory_order_release);
        return false;
    }
    return true;
}
void arm(const Identity identity) noexcept {
    if (start_qpc.load(std::memory_order_acquire) ||
        !enabled.load(std::memory_order_acquire) || !identity.found ||
        !identity.token.valid ||
        (identity.flags & 3U) != 3U ||
        (identity.eye != static_cast<std::uint32_t>(FrameEye::left) &&
         identity.eye != static_cast<std::uint32_t>(FrameEye::right)) ||
        !capture_requested || !capture_requested()) return;
    std::uint64_t empty{};
    static_cast<void>(start_qpc.compare_exchange_strong(empty, qpc(), std::memory_order_acq_rel));
}
Event event(const Stage stage, const void* object, const std::uint32_t view = 0) noexcept {
    Event result{};
    result.sequence = sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    result.qpc = qpc();
    result.thread = GetCurrentThreadId();
    result.stage = stage;
    result.object = reinterpret_cast<std::uintptr_t>(object);
    result.view = view;
    result.scope = render_scope.id;
    return result;
}
void enqueue_locked(const Event& value) noexcept {
    if (write_cursor - read_cursor >= events.size()) { ++dropped; return; }
    events[write_cursor++ % events.size()] = value;
}
void enqueue(const Event& value) noexcept {
    if (!TryAcquireSRWLockExclusive(&lock)) { ++dropped; return; }
    enqueue_locked(value);
    ReleaseSRWLockExclusive(&lock);
}
std::uintptr_t camera_record(const std::uintptr_t graphics, const std::uint32_t index) noexcept {
    if (index > 31) return 0;
    const auto begin = pointer(graphics + 0x1E8);
    const auto end = pointer(graphics + 0x1F0);
    const auto offset = static_cast<std::uintptr_t>(index) * 0x990;
    if (begin == 0 || end < begin || end - begin < offset + 0x990) return 0;
    return begin + offset;
}
std::uintptr_t render_record(const std::uintptr_t presentation, const std::uint32_t view = 0) noexcept {
    if (!presentation) return 0;
    const auto native = pointer(presentation + 8);
    if (!native) return 0;
    const auto context = pointer(native + 0x4738);
    if (!context) return 0;
    const auto graphics = pointer(context + 0x348);
    return graphics ? camera_record(graphics, view) : 0;
}
void snapshot(Event& value) noexcept {
    if (value.record) {
        if (camera(value.record + 0x700, value.current)) value.reads |= 2;
        if (camera(value.record + 0x770, value.previous)) value.reads |= 4;
        value.cut = 0;
        if (read_bytes(value.record + 0x8F0, &value.cut, 1)) value.reads |= 32;
    }
    // Main view's ImageProcessor[0], not a guessed GPU resource or eye.
    if (value.processor || render_scope.object) {
        const auto processor = value.processor ? value.processor : pointer(render_scope.object + 0x40);
        const auto constants_block = processor ? pointer(processor + 0x2C0) : 0;
        if (constants_block && read_bytes(constants_block + 0x200, value.motion.data(), value.motion.size()))
            value.reads |= 8;
        if (constants_block) static_cast<void>(read_bytes(constants_block + 0x338, &value.reset, 4));
    }
    static_cast<void>(read_bytes(base + 0xA829098, &value.native_key, 8));
}
void velocity_snapshot(Event& value, const std::uint32_t view) noexcept {
    value.view = view;
    // +468 selects a render-operation ImageProcessor (velocity uses slot 4),
    // not a camera record. 4598A20 obtains the main camera via graphics +448.
    // Check the shader's view against native main-view state before assigning it
    // the main camera's exact application identity.
    value.record = render_record(value.object);
    value.processor = value.object && view <= 31 ? pointer(value.object + 0x40 + view * 8) : 0;
    snapshot(value);
    const auto shader = value.processor ? pointer(value.processor + 0x2C0) : 0;
    if (shader) {
        if (read_bytes(shader + 0x200, value.motion.data(), 64)) value.reads |= 8;
        static_cast<void>(read_bytes(shader + 0x338, &value.reset, 4));
        if (read_bytes(shader + 0x140, value.shader_camera[0].data(), 64) &&
            read_bytes(shader + 0x180, value.shader_camera[1].data(), 64)) value.reads |= 128;
    }
    constexpr std::array<std::uintptr_t, 6> offsets{0x260, 0x2A0, 0x2E0, 0x320, 0x360, 0x3A0};
    bool readable = true;
    for (std::size_t i{}; i < offsets.size(); ++i)
        readable &= read_bytes(base + 0xA833890 + offsets[i], value.temporal[i].data(), 64);
    if (readable) value.reads |= 64;
    const auto sampler = base + 0xA833890;
    unsigned char reset{}, velocity{}, aa{}, taa{};
    static_cast<void>(read_bytes(sampler + 0x15C, &reset, 1));
    value.sampler_reset = reset;
    static_cast<void>(read_bytes(sampler + 0x1A4, &value.sampler_mode, 4));
    static_cast<void>(read_bytes(sampler + 0xD9, &velocity, 1));
    static_cast<void>(read_bytes(sampler + 0x154, &aa, 1));
    static_cast<void>(read_bytes(sampler + 0x1A8, &taa, 1));
    value.sampler_velocity = velocity | (static_cast<std::uint32_t>(aa) << 8) |
        (static_cast<std::uint32_t>(taa) << 16);
    static_cast<void>(read_bytes(sampler + 0x160, &value.sampler_frame, 8));
    static_cast<void>(read_bytes(sampler + 0x190, value.jitter.data(), value.jitter.size()));
}
bool velocity_matches_main(const Event& value) noexcept {
    if ((value.reads & (2U | 64U | 128U)) != (2U | 64U | 128U)) return false;
    std::array<float, 16> shader{}, view{};
    std::memcpy(shader.data(), value.shader_camera[0].data(), 64);
    std::memcpy(view.data(), value.temporal[0].data(), 64);
    for (std::size_t row{}; row < 4; ++row)
        for (std::size_t col{}; col < 4; ++col) {
            const auto a = shader[row * 4 + col], b = view[col * 4 + row];
            const auto tolerance = col == 3 && row < 3 ? 0.001F : 0.000001F;
            if (!std::isfinite(a) || !std::isfinite(b) || std::abs(a - b) > tolerance) return false;
        }
    return true;
}
void find_applied_locked(Event& value) noexcept {
    for (const auto& candidate : applied) {
        if (candidate.record && candidate.record == value.record &&
            (value.reads & 2) && candidate.camera == value.current) {
            value.application = candidate.application;
            value.publication = candidate.publication;
            value.matches = candidate.matches;
            value.identity = candidate.identity;
            return;
        }
    }
}

__declspec(guard(nocf)) void __fastcall publish_hook(void* self, void* input, std::uint32_t view) {
    const HookScope call{};
    // Publication runs in the simulation marker scope; queue application need
    // not run on that thread. Carry the exact token through the side lookup.
    Identity identity{};
    if (enabled.load(std::memory_order_acquire) && identity_lookup) {
        identity = identity_lookup(dlss::current_simulation_frame_token());
        if (view == 0) arm(identity);
    }
    if (active()) {
        auto value = event(Stage::publish, self, view);
        value.identity = identity;
        value.publication = value.sequence;
        if (camera(reinterpret_cast<std::uintptr_t>(input), value.incoming)) value.reads |= 1;
        const auto receiver = pointer(reinterpret_cast<std::uintptr_t>(self) + 8);
        if (TryAcquireSRWLockExclusive(&lock)) {
            if (receiver && (value.reads & 1)) {
                auto& slot = pending[pending_cursor++ % pending.size()];
                if (slot.publication) ++overwritten;
                slot = {receiver, value.publication, view, value.incoming, identity};
            }
            enqueue_locked(value);
            ReleaseSRWLockExclusive(&lock);
        } else ++dropped;
    }
    original_publish(self, input, view);
}

__declspec(guard(nocf)) void __fastcall apply_hook(void* self, void* input, std::uint32_t view) {
    const HookScope call{};
    const auto observing = active();
    Event value{};
    if (observing) {
        value = event(Stage::apply_before, self, view);
        value.application = value.sequence;
        const auto graphics = pointer(reinterpret_cast<std::uintptr_t>(self) + 0x30);
        value.record = graphics ? camera_record(graphics, view) : 0;
        if (camera(reinterpret_cast<std::uintptr_t>(input), value.incoming)) value.reads |= 1;
        snapshot(value);
        if (TryAcquireSRWLockExclusive(&lock)) {
            Pending* selected{};
            for (auto& candidate : pending) {
                if (candidate.publication && candidate.receiver == value.object &&
                    candidate.view == view && (value.reads & 1) && candidate.camera == value.incoming) {
                    ++value.matches;
                    if (!selected || candidate.publication < selected->publication) selected = &candidate;
                }
            }
            if (selected) {
                value.publication = selected->publication;
                // Identical snapshots do not prove queue order. Preserve the
                // ambiguity instead of assigning a guessed eye/token.
                if (value.matches == 1) value.identity = selected->identity;
                else {
                    ++ambiguous;
                    // Dequeuing the oldest identical candidate is bookkeeping,
                    // not proof of order. Invalidate every identical candidate
                    // so a later singleton cannot inherit a falsely exact eye.
                    for (auto& candidate : pending)
                        if (candidate.publication && candidate.receiver == value.object &&
                            candidate.view == view && candidate.camera == value.incoming)
                            candidate.identity = {};
                }
                *selected = {};
            } else ++unmatched;
            for (auto& candidate : applied)
                if (candidate.record == value.record) candidate = {};
            enqueue_locked(value);
            ReleaseSRWLockExclusive(&lock);
        } else ++dropped;
    }
    original_apply(self, input, view);
    if (observing) {
        value.stage = Stage::apply_after;
        value.sequence = sequence.fetch_add(1, std::memory_order_relaxed) + 1;
        value.qpc = qpc();
        value.reads &= 1;
        snapshot(value);
        if (TryAcquireSRWLockExclusive(&lock)) {
            if (value.record && (value.reads & 2)) {
                Applied* destination{};
                for (auto& candidate : applied)
                    if (candidate.record == value.record) { destination = &candidate; break; }
                if (!destination) destination = &applied[applied_cursor++ % applied.size()];
                *destination = {value.record, value.application, value.publication,
                                value.matches, value.current, value.identity};
            }
            enqueue_locked(value);
            ReleaseSRWLockExclusive(&lock);
        } else ++dropped;
    }
}

__declspec(guard(nocf)) void __fastcall render_hook(void* self, void* context) {
    const HookScope call{};
    const auto saved = render_scope;
    const auto observing = active();
    if (observing) {
        auto value = event(Stage::render_begin, self);
        render_scope = {value.object, render_record(value.object), value.sequence, {}};
        value.scope = render_scope.id;
        value.record = render_scope.record;
        snapshot(value);
        if (TryAcquireSRWLockExclusive(&lock)) {
            find_applied_locked(value);
            enqueue_locked(value);
            ReleaseSRWLockExclusive(&lock);
        } else ++dropped;
    } else render_scope = {};
    original_render(self, context);
    if (observing) {
        auto value = event(Stage::render_end, self);
        value.record = render_scope.record;
        snapshot(value);
        if (TryAcquireSRWLockExclusive(&lock)) {
            find_applied_locked(value);
            // This row's identity is the actual Streamline token observed
            // within this render scope, not the latest simulation camera.
            value.identity = render_scope.token_identity;
            enqueue_locked(value);
            ReleaseSRWLockExclusive(&lock);
        } else ++dropped;
    }
    render_scope = saved;
}

__declspec(guard(nocf)) void __fastcall velocity_hook(void* self, void* context, void* view_data) {
    const HookScope call{};
    const auto observing = active();
    std::uint32_t view = 0xFFFFFFFFU;
    if (observing && view_data)
        static_cast<void>(read_bytes(reinterpret_cast<std::uintptr_t>(view_data) + 0x468, &view, 4));
    if (observing) {
        auto value = event(Stage::velocity_begin, self);
        velocity_snapshot(value, view);
        if (TryAcquireSRWLockExclusive(&lock)) {
            find_applied_locked(value);
            if (!velocity_matches_main(value)) value.identity = {};
            enqueue_locked(value);
            ReleaseSRWLockExclusive(&lock);
        } else ++dropped;
    }
    original_velocity(self, context, view_data);
    if (observing) {
        auto value = event(Stage::velocity_end, self);
        velocity_snapshot(value, view);
        if (TryAcquireSRWLockExclusive(&lock)) {
            find_applied_locked(value);
            if (!velocity_matches_main(value)) value.identity = {};
            if (value.identity.found)
                velocities[velocity_cursor++ % velocities.size()] = value;
            enqueue_locked(value);
            ReleaseSRWLockExclusive(&lock);
        } else ++dropped;
    }
}

bool exchange_slot(Hook& hook, const bool install) noexcept {
    auto* slot = reinterpret_cast<void**>(base + hook.slot);
    DWORD old{};
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
    const auto previous = InterlockedCompareExchangePointer(
        slot, install ? hook.replacement : hook.forwarding,
        install ? hook.forwarding : hook.replacement);
    DWORD ignored{};
    static_cast<void>(VirtualProtect(slot, sizeof(void*), old, &ignored));
    const auto success = previous == (install ? hook.forwarding : hook.replacement);
    if (success) hook.installed = install;
    return success;
}
void detach() noexcept {
    enabled.store(false, std::memory_order_release);
    for (auto& hook : hooks) if (hook.installed) static_cast<void>(exchange_slot(hook, false));
}
void write_to(const HANDLE destination, const char* data, const std::size_t bytes) noexcept {
    if (destination == INVALID_HANDLE_VALUE) return;
    DWORD written{};
    if (!WriteFile(destination, data, static_cast<DWORD>(bytes), &written, nullptr) || written != bytes) {
        detach();
        finished.store(true, std::memory_order_release);
        if (log_sink) log_sink("Native-history trace stopped: log write failed");
    }
}
void write(const char* data, const std::size_t bytes) noexcept { write_to(file, data, bytes); }
template<std::size_t N> void hex(const std::array<unsigned char, N>& bytes, char (&text)[N * 2 + 1]) noexcept {
    constexpr char digits[] = "0123456789abcdef";
    for (std::size_t i{}; i < N; ++i) {
        text[i * 2] = digits[bytes[i] >> 4]; text[i * 2 + 1] = digits[bytes[i] & 15];
    }
    text[N * 2] = 0;
}
void write_event(const Event& value) noexcept {
    if (value.stage == Stage::geometry) {
        const auto& g = value.geometry;
        constexpr const char* stages[]{"render", "setup", "post_begin", "post_end", "constants"};
        char selected[321]{}, output[321]{}, cache[321]{};
        hex(g.selected_camera, selected); hex(g.output_previous, output); hex(g.native_cache, cache);
        char line[2560]{};
        const auto count = std::snprintf(line, sizeof(line),
            "%llu,%llu,%s,%u,%u,%u,%u,%u,%u,%llX,%llX,%llX,%llX,%llX,%llX,%llX,%llX,%u,%llu,%llu,%llu,%llu,%llu,%llX,%u,%llu,%llu,%u,%u,%u,%llX,%u,%llu,%llu,%u,%u,%u,%llX,%u,%llu,%llu,%u,%u,%u,%llX,%u,%llu,%llu,%u,%u,%u,%llX,%u,%llu,%llu,%u,%u,%u,%s,%s,%s\n",
            value.sequence, value.qpc, stages[g.stage], g.reason, g.checks, g.flags, g.reads,
            value.thread, g.render_thread, g.presentation, g.vtable_rva, g.parameters,
            g.record, g.view_record, g.camera, g.parameter_camera, g.scope_presentation,
            g.view_type, g.generation, g.scope_generation, g.cached_generation, g.selected_generation, g.sampler_frame,
            value.identity.token.pointer, value.identity.token.index, value.identity.render_id, value.identity.camera_sequence,
            value.identity.eye, value.identity.found ? 1U : 0U, value.identity.token.valid ? 1U : 0U,
            g.boundary.token.pointer, g.boundary.token.index, g.boundary.render_id, g.boundary.camera_sequence,
            g.boundary.eye, g.boundary.found ? 1U : 0U, g.boundary.token.valid ? 1U : 0U,
            g.scope.token.pointer, g.scope.token.index, g.scope.render_id, g.scope.camera_sequence,
            g.scope.eye, g.scope.found ? 1U : 0U, g.scope.token.valid ? 1U : 0U,
            g.cached.token.pointer, g.cached.token.index, g.cached.render_id, g.cached.camera_sequence,
            g.cached.eye, g.cached.found ? 1U : 0U, g.cached.token.valid ? 1U : 0U,
            g.selected.token.pointer, g.selected.token.index, g.selected.render_id, g.selected.camera_sequence,
            g.selected.eye, g.selected.found ? 1U : 0U, g.selected.token.valid ? 1U : 0U,
            selected, output, cache);
        if (count > 0 && static_cast<std::size_t>(count) < sizeof(line))
            write_to(geometry_file, line, static_cast<std::size_t>(count));
        else ++dropped;
        return;
    }
    constexpr const char* stages[] = {"publish", "apply_before", "apply_after", "render_begin", "render_end", "sl_constants", "sl_resource", "sl_evaluate", "velocity_begin", "velocity_end"};
    char incoming[193]{}, current[193]{}, previous[193]{}, motion[129]{}, sl_motion[129]{};
    hex(value.incoming, incoming); hex(value.current, current); hex(value.previous, previous);
    hex(value.motion, motion); hex(value.sl_motion, sl_motion);
    char temporal[6][129]{}, shader[2][129]{}, jitter[33]{}, sl_jitter[17]{};
    for (std::size_t i{}; i < value.temporal.size(); ++i) hex(value.temporal[i], temporal[i]);
    for (std::size_t i{}; i < value.shader_camera.size(); ++i) hex(value.shader_camera[i], shader[i]);
    hex(value.jitter, jitter);
    hex(value.sl_jitter, sl_jitter);
    char line[4096]{};
    const auto count = std::snprintf(line, sizeof(line),
        "%llu,%llu,%s,%u,%llX,%llX,%u,%llu,%llu,%llu,%llX,%u,%u,%u,%u,%llu,%llu,%u,%u,%u,%u,%u,%u,%llX,%llX,%llX,%llX,%llX,%llX,%llX,%u,%u,%u,%s,%s,%s,%s,%s,%llX,%llu,%u,%u,%u,%s,%s,%s,%s,%s,%s,%s,%s,%s,%llu,%s,%u\n",
        value.sequence, value.qpc, stages[static_cast<std::size_t>(value.stage)], value.thread,
        value.object, value.record, value.view, value.publication, value.application, value.scope,
        value.identity.token.pointer, value.identity.token.index, value.identity.token.valid ? 1U : 0U,
        value.identity.found ? 1U : 0U, value.identity.eye, value.identity.render_id,
        value.identity.camera_sequence, value.identity.flags, value.matches, value.reads,
        value.reset, value.sl_reset, value.cut, value.native_key,
        hash(value.incoming.data(), value.incoming.size()), hash(value.current.data(), value.current.size()),
        hash(value.previous.data(), value.previous.size()), hash(value.motion.data(), value.motion.size()),
        value.texture, value.command, value.type, value.viewport, value.explicit_frame ? 1U : 0U,
        incoming, current, previous, motion, sl_motion,
        value.processor, value.sampler_frame, value.sampler_reset, value.sampler_mode, value.sampler_velocity,
        temporal[0], temporal[1], temporal[2], temporal[3], temporal[4], temporal[5], shader[0], shader[1], jitter,
        value.velocity_sequence, sl_jitter, value.sl_motion_jittered);
    if (count > 0 && static_cast<std::size_t>(count) < sizeof(line)) write(line, static_cast<std::size_t>(count));
    else ++dropped;
}
bool supported() noexcept {
    wchar_t package[512]{};
    UINT32 length = static_cast<UINT32>(std::size(package));
    if (GetCurrentPackageFullName(&length, package) != ERROR_SUCCESS ||
        !std::wstring_view(package).starts_with(L"Microsoft.ForteBaseGame_3.461.691.0_x64__")) return false;
    const auto module = GetModuleHandleW(nullptr);
    if (fh6_module_image_size(module) != 0xB3AD000) return false;
    base = reinterpret_cast<std::uintptr_t>(module);
    constexpr std::array<unsigned char, 16> publish_bytes{
        0x48,0x89,0x5c,0x24,0x18,0x48,0x89,0x6c,0x24,0x20,0x48,0x89,0x54,0x24,0x10,0x56};
    constexpr std::array<unsigned char, 16> apply_bytes{
        0x48,0x89,0x5c,0x24,0x08,0x48,0x89,0x74,0x24,0x18,0x48,0x89,0x54,0x24,0x10,0x57};
    constexpr std::array<unsigned char, 16> render_bytes{
        0x48,0x8b,0xc4,0x55,0x53,0x56,0x57,0x41,0x54,0x41,0x55,0x41,0x56,0x41,0x57,0x48};
    constexpr std::array<unsigned char, 16> velocity_bytes{
        0x4c,0x89,0x44,0x24,0x18,0x55,0x53,0x56,0x57,0x41,0x54,0x41,0x55,0x41,0x56,0x41};
    std::array<unsigned char, 16> bytes{};
    if (!read_bytes(base + 0x29D6350, bytes.data(), bytes.size()) || bytes != publish_bytes ||
        !read_bytes(base + 0x29D6190, bytes.data(), bytes.size()) || bytes != apply_bytes ||
        !read_bytes(base + 0x4573B10, bytes.data(), bytes.size()) || bytes != render_bytes ||
        !read_bytes(base + 0x457AB70, bytes.data(), bytes.size()) || bytes != velocity_bytes) return false;
    // Verified native three-pointer procedure: +280 calls camera constants
    // generation (4598A20) and then GenerateVelocity (1263940).
    constexpr std::array<unsigned char, 5> camera_call{0xE8,0x68,0xD9,0x01,0x00};
    constexpr std::array<unsigned char, 5> velocity_call{0xE8,0x6C,0x83,0xCE,0xFC};
    std::array<unsigned char, 5> call{};
    if (!read_bytes(base + 0x457B0B3, call.data(), 5) || call != camera_call ||
        !read_bytes(base + 0x457B5CF, call.data(), 5) || call != velocity_call) return false;
    // The third argument is render-view data. The original resolves its
    // +468 view index into self's ImageProcessor array; it is not a processor.
    constexpr std::array<unsigned char, 12> select_bytes{
        0x48,0x63,0x9E,0x68,0x04,0x00,0x00,0x49,0x8B,0x74,0xDF,0x40};
    std::array<unsigned char, 12> select{};
    if (!read_bytes(base + 0x457AD0A, select.data(), select.size()) || select != select_bytes) return false;
    hooks = {{{0x6B7CCE0, 0x29D6350, reinterpret_cast<void*>(&publish_hook)},
              {0x64B65F8, 0x29D6190, reinterpret_cast<void*>(&apply_hook)},
              {0x6B6FE10, 0x29D6190, reinterpret_cast<void*>(&apply_hook)},
              {0x6B7C498, 0x29D6190, reinterpret_cast<void*>(&apply_hook)},
              {0x6EA9438, 0x4573B10, reinterpret_cast<void*>(&render_hook)},
              {0x6EA9638, 0x457AB70, reinterpret_cast<void*>(&velocity_hook)}}};
    for (auto& hook : hooks) {
        const auto production = view_history::installed_camera_hook(hook.slot);
        hook.forwarding = production ? production : reinterpret_cast<void*>(base + hook.target);
        if (pointer(base + hook.slot) != reinterpret_cast<std::uintptr_t>(hook.forwarding)) return false;
    }
    for (std::size_t i{2}; i < 4; ++i)
        if (hooks[i].forwarding != hooks[1].forwarding) return false;
    return true;
}
}  // namespace

void start(const IdentityLookup lookup, const CaptureRequested requested, const dlss::LogSink log) noexcept {
    if (started) return;
    started = true;
    log_sink = log;
    if (!lookup || !requested || !supported()) {
        if (log) log("Native-history trace skipped: exact package/native ABI validation failed");
        return;
    }
    wchar_t root[32768]{};
    const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", root, static_cast<DWORD>(std::size(root)));
    wchar_t path[32768]{};
    if (!length || length >= std::size(root) ||
        swprintf_s(path, L"%s\\CheekyRender", root) < 0) return;
    CreateDirectoryW(path, nullptr);
    if (swprintf_s(path, L"%s\\CheekyRender\\Logs", root) < 0) return;
    CreateDirectoryW(path, nullptr);
    if (swprintf_s(path, L"%s\\CheekyRender\\Logs\\fh6-%lu-native-history.csv", root, GetCurrentProcessId()) < 0) return;
    file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (log) log("Native-history trace skipped: could not open log file");
        return;
    }
    if (swprintf_s(path, L"%s\\CheekyRender\\Logs\\fh6-%lu-geometry-history.csv", root, GetCurrentProcessId()) >= 0)
        geometry_file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (geometry_file == INVALID_HANDLE_VALUE) {
        CloseHandle(file); file = INVALID_HANDLE_VALUE;
        if (log) log("Native-history trace skipped: could not open geometry-history log file");
        return;
    }
    LARGE_INTEGER hz{};
    QueryPerformanceFrequency(&hz);
    frequency = static_cast<std::uint64_t>(hz.QuadPart);
    deadline_ticks = frequency * 12;
    identity_lookup = lookup;
    capture_requested = requested;
    original_publish = reinterpret_cast<CameraFn>(hooks[0].forwarding);
    original_apply = reinterpret_cast<CameraFn>(hooks[1].forwarding);
    original_render = reinterpret_cast<RenderFn>(hooks[4].forwarding);
    original_velocity = reinterpret_cast<VelocityFn>(hooks[5].forwarding);
    char header[4096]{};
    const auto bytes = std::snprintf(header, sizeof(header),
        "# native-history v4 active-repair package=3.461.691.0 pid=%lu qpcFrequency=%llu seconds=12 eventLimit=%llu\n"
        "# Observers wrap/restore production hooks. Camera padding zero; +60/+68 omitted. reads:1=input 2=current 4=previous 8=shader motion 16=SL motion 32=cut 64=temporal matrices 128=shader view/projection 256=SL jitter. temporal_clip is reprojection, not view-projection. sampler_velocity bytes: D9/154/1A8. sampler_frame is native diagnostic metadata, not an eye tag. Velocity identity uses matched application; constants revalidate its current camera.\n"
        "sequence,qpc,stage,thread,object,record,native_view,publication,application,render_scope,token_pointer,token_index,token_valid,identity_found,eye,render_id,camera_sequence,flags,matches,reads,native_reset,sl_reset,native_cut,native_key,incoming_hash,current_hash,previous_hash,motion_hash,resource,command_list,tag_type,viewport,explicit_frame,incoming_hex,current_hex,previous_hex,motion_hex,sl_motion_hex,processor,sampler_frame,sampler_reset,sampler_mode,sampler_velocity,temporal_view_hex,temporal_previous_view_hex,temporal_projection_hex,temporal_previous_projection_hex,temporal_clip_hex,temporal_previous_clip_hex,shader_view_hex,shader_projection_hex,jitter_hex,velocity_sequence,sl_jitter_hex,sl_motion_jittered\n",
        GetCurrentProcessId(), frequency, event_limit);
    if (bytes > 0) write(header, static_cast<std::size_t>(bytes));
    constexpr char geometry_header[] =
        "# geometry-history v1; first 8 seconds of approved active-repair native-history window; numeric data only; no new native hooks or image changes\n"
        "# reasons: 0=success 1=render-ineligible 2=setup-scope 3=setup-owner/view/camera 4=seed-read 5=rollback-read/owner 6=select-write 7=post-ineligible 8=post-no-owner 9=post-owner/cache-read 10=post-repeat 11=constants-scope/identity 12=constants-validation 13=constants-repeat 14=history-lock-busy\n"
        "# checks bits: 0=render-thread 1=valid-applied 2=patched 3=record-present 4=AFW-request-matches 5=view-record-matches 6=numeric-camera-matches 7=sampler-token-matches 8=render-scope-self 9=scope-generation 10=view-type3 11=parameters-native-matches 12=parameters-camera-matches 13=selected-self 14=selected-camera 15=boundary-identity-matches\n"
        "# flags bits: 0=reset 1=patched 2=selected 3=geometry-ready 4=committed 5=constants-seen 6=AFW-request 7=cached-valid 8=temporal-expected 9=temporal-readable 10=temporal-previous-matches 11=SL-reset 12=selected-from-cache; reads bits: 0=selected 1=output-previous 2=native-cache 3=sampler; camera hex layout=double4 origin,float4x4 view,float4x4 projection\n"
        "sequence,qpc,stage,reason,checks,flags,reads,thread,render_thread,presentation,vtable_rva,parameters,record,view_record,camera,parameter_camera,scope_presentation,view_type,generation,scope_generation,cached_generation,selected_generation,sampler_frame,applied_token_pointer,applied_token,applied_render,applied_camera_sequence,applied_eye,applied_found,applied_token_valid,boundary_token_pointer,boundary_token,boundary_render,boundary_camera_sequence,boundary_eye,boundary_found,boundary_token_valid,scope_token_pointer,scope_token,scope_render,scope_camera_sequence,scope_eye,scope_found,scope_token_valid,cached_token_pointer,cached_token,cached_render,cached_camera_sequence,cached_eye,cached_found,cached_token_valid,selected_token_pointer,selected_token,selected_render,selected_camera_sequence,selected_eye,selected_found,selected_token_valid,selected_camera_hex,output_previous_hex,native_cache_hex\n";
    write_to(geometry_file, geometry_header, sizeof(geometry_header) - 1);
    if (finished.load()) return;
    for (auto& hook : hooks) {
        if (!exchange_slot(hook, true)) {
            detach();
            finished.store(true);
            if (log) log("Native-history trace skipped: vtable slot changed during installation");
            return;
        }
    }
    enabled.store(true, std::memory_order_release);
    if (log) log("Native-history trace armed: 12 seconds from first token-owned AFW driving camera; native-history.csv in CheekyRender Logs");
    if (log) log("Geometry-history trace armed: first 8 seconds of active repair, including rejected setup/cache/constants ownership; geometry-history.csv in CheekyRender Logs");
}

void drain(const bool stopping) noexcept {
    if (file == INVALID_HANDLE_VALUE) return;
    if (start_qpc.load() && !announced) {
        announced = true;
        if (log_sink) log_sink("Native-history trace capturing AFW camera/render/Streamline ownership for 12 seconds");
    }
    static_cast<void>(active());
    if (stopping) finished.store(true);
    if (finished.load(std::memory_order_acquire)) detach();
    // Never perform file I/O on simulation/render threads or while holding the
    // side-table lock. Drops and incomplete observations are explicitly logged.
    std::array<Event, 32> batch{};
    for (;;) {
        std::size_t count{};
        AcquireSRWLockExclusive(&lock);
        while (read_cursor < write_cursor && count < batch.size())
            batch[count++] = events[read_cursor++ % events.size()];
        ReleaseSRWLockExclusive(&lock);
        if (!count) break;
        for (std::size_t i{}; i < count; ++i) write_event(batch[i]);
    }
    if (finished.load(std::memory_order_acquire) && (stopping || in_flight.load(std::memory_order_acquire) == 0)) {
        if (!footer_written) {
            footer_written = true;
            char footer[256]{};
            const auto bytes = std::snprintf(footer, sizeof(footer),
                "# stopped dropped=%llu unmatched_apply=%llu ambiguous_apply=%llu overwritten_pending=%llu in_flight=%u\n",
                dropped.load(), unmatched.load(), ambiguous.load(), overwritten.load(), in_flight.load());
            if (bytes > 0) write(footer, static_cast<std::size_t>(bytes));
            if (bytes > 0) write_to(geometry_file, footer, static_cast<std::size_t>(bytes));
            FlushFileBuffers(file);
            FlushFileBuffers(geometry_file);
            bool attached{};
            for (const auto& hook : hooks) attached |= hook.installed;
            if (log_sink) log_sink(attached
                ? "Native-history trace complete; a slot could not be restored (inactive forwarding only); see native-history.csv"
                : "Native-history trace complete; observers detached; native repair remains active; see fh6-<PID>-native-history.csv");
        }
        // An original call already in flight can still append its final row.
        // Leave the handle open and drain those rows on subsequent worker ticks.
        if (stopping) {
            CloseHandle(file); file = INVALID_HANDLE_VALUE;
            CloseHandle(geometry_file); geometry_file = INVALID_HANDLE_VALUE;
        }
    }
}
bool recording() noexcept { return active(); }
void geometry(const Identity identity, const GeometryObservation& observed) noexcept {
    if (!geometry_recording() || observed.stage > 4) return;
    auto value = event(Stage::geometry, reinterpret_cast<void*>(observed.presentation));
    value.identity = identity; value.geometry = observed;
    enqueue(value);
}
bool geometry_recording() noexcept {
    return active() && qpc() - start_qpc.load(std::memory_order_acquire) < frequency * 8;
}
void constants(const Identity identity, const std::uint32_t viewport,
               const float* matrix, const std::uint32_t reset,
               const float* jitter, const std::uint32_t motion_jittered) noexcept {
    if (!active()) return;
    auto value = event(Stage::constants, reinterpret_cast<void*>(render_scope.object));
    value.identity = identity; value.viewport = viewport; value.record = render_scope.record;
    value.sl_reset = reset;
    // Native SL constants precede velocity generation; private SL evaluation
    // follows it on another thread. Correlate a completed observation only
    // when its exact immutable identity and current native camera still match.
    Camera current{};
    Event observed{};
    if (identity.found && TryAcquireSRWLockExclusive(&lock)) {
        for (const auto& candidate : velocities) {
            const auto& owner = candidate.identity;
            if (owner.found && owner.token.valid && identity.token.valid &&
                owner.token.pointer == identity.token.pointer && owner.token.index == identity.token.index &&
                owner.render_id == identity.render_id && owner.camera_sequence == identity.camera_sequence &&
                owner.eye == identity.eye && candidate.sequence > observed.sequence) observed = candidate;
        }
        ReleaseSRWLockExclusive(&lock);
    }
    const auto& owner = observed.identity;
    if (identity.found && owner.found && identity.token.valid && owner.token.valid &&
        identity.token.pointer == owner.token.pointer && identity.token.index == owner.token.index &&
        identity.render_id == owner.render_id && identity.camera_sequence == owner.camera_sequence &&
        identity.eye == owner.eye && camera(observed.record + 0x700, current) && current == observed.current) {
        value.object = observed.object;
        velocity_snapshot(value, observed.view);
        value.velocity_sequence = observed.sequence;
    } else velocity_snapshot(value, 0xFFFFFFFFU); // Sampler remains readable; no inferred velocity owner.
    if (read_bytes(reinterpret_cast<std::uintptr_t>(jitter), value.sl_jitter.data(), 8)) value.reads |= 256;
    value.sl_motion_jittered = motion_jittered;
    if (read_bytes(reinterpret_cast<std::uintptr_t>(matrix), value.sl_motion.data(), value.sl_motion.size())) value.reads |= 16;
    render_scope.token_identity = identity;
    render_scope.token_viewport = viewport;
    if (TryAcquireSRWLockExclusive(&lock)) {
        find_applied_locked(value);
        value.identity = identity;
        enqueue_locked(value);
        ReleaseSRWLockExclusive(&lock);
    } else ++dropped;
}
void resource(Identity identity, const bool explicit_frame, const std::uint32_t viewport,
              const std::uint32_t type, const void* texture, const void* command) noexcept {
    if (!active()) return;
    auto value = event(Stage::resource, reinterpret_cast<void*>(render_scope.object));
    // slSetTag has no frame argument: only use constants from this same render
    // scope, never a global latest token. A tag before constants is unowned.
    if (!explicit_frame) identity = render_scope.id && render_scope.token_viewport == viewport
        ? render_scope.token_identity : Identity{};
    value.identity = identity; value.viewport = viewport; value.type = type;
    value.explicit_frame = explicit_frame; value.record = render_scope.record;
    value.texture = reinterpret_cast<std::uintptr_t>(texture);
    value.command = reinterpret_cast<std::uintptr_t>(command);
    enqueue(value);
}
void evaluation(const Identity identity, const std::uint32_t viewport,
                const std::uint32_t feature, const void* command) noexcept {
    if (!active()) return;
    auto value = event(Stage::evaluation, reinterpret_cast<void*>(render_scope.object));
    value.identity = identity; value.viewport = viewport; value.type = feature;
    value.explicit_frame = true; value.record = render_scope.record;
    value.command = reinterpret_cast<std::uintptr_t>(command);
    enqueue(value);
}
}  // namespace xrfb::fh6::native_trace

#else
namespace xrfb::fh6::native_trace {
void start(IdentityLookup, CaptureRequested, dlss::LogSink) noexcept {}
void drain(bool) noexcept {}
bool recording() noexcept { return false; }
void constants(Identity, std::uint32_t, const float*, std::uint32_t, const float*, std::uint32_t) noexcept {}
void resource(Identity, bool, std::uint32_t, std::uint32_t, const void*, const void*) noexcept {}
void evaluation(Identity, std::uint32_t, std::uint32_t, const void*) noexcept {}
}
#endif

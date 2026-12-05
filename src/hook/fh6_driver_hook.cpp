#include "fh6_driver_hook.hpp"
#include "fh6_profile_discovery.hpp"
#include "dlss_nr_interop.hpp"

#include "xrfb/fh6_discovered_profile.hpp"
#include "xrfb/fh6_driver_profile.hpp"
#include "xrfb/runtime_settings.hpp"

#include <Windows.h>
#include <appmodel.h>
#include <winver.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <intrin.h>
#include <optional>
#include <string>
#include <vector>

namespace xrfb::fh6 {

namespace {

constexpr std::size_t cloned_vtable_bytes = 0x1000U;
constexpr std::size_t driver_label_offset = 0x610U;
constexpr std::size_t driver_object_minimum_bytes = 0x650U;
constexpr std::size_t follow_transform_float_count = 16U;
constexpr std::size_t maximum_follow_cameras = 2U;
constexpr std::size_t far_chase_camera_index = 1U;
constexpr std::size_t follow_world_position_offset = 0x560U;
constexpr std::size_t follow_forward_offset = 0x580U;
constexpr std::size_t follow_up_offset = 0x6D0U;
constexpr std::size_t follow_telemetry_bytes = 0x700U;
constexpr std::size_t follow_telemetry_dwords =
    follow_telemetry_bytes / sizeof(std::uint32_t);
constexpr std::uint32_t follow_telemetry_sample_target = 120U;
constexpr std::size_t camera_update_vtable_slot = 12U;
constexpr std::size_t camera_effect_update_vtable_slot = 6U;
constexpr std::size_t follow_fov_vtable_slot = 21U;
constexpr std::size_t maximum_driver_candidates = 2U;
constexpr std::size_t maximum_scanned_allocations = 3U;
constexpr std::size_t scan_chunk_bytes = 8U * 1024U * 1024U;
constexpr std::size_t scan_overlap_bytes = 0x700U;

using DriverUpdateFn = void* (__fastcall*)(void* driver, void* context);
using DriverEffectUpdateFn = void (__fastcall*)(void* driver, float elapsed_seconds);
using FollowFovFn = float (__fastcall*)(void* camera);

// Record callback boundaries independently of the latest published identity.
class CameraUpdateTrace final {
public:
    CameraUpdateTrace(void* camera, void* context, void* caller, SupportedCameraKind kind) noexcept
        : enabled_(dlss::frame_correlation_active()), camera_(camera), context_(context),
          caller_(caller), kind_(static_cast<std::uint32_t>(kind)) {
        if (enabled_) {
            static std::atomic<std::uint64_t> next{};
            invocation_ = next.fetch_add(1U, std::memory_order_relaxed) + 1U;
            emit(0);
        }
    }
    ~CameraUpdateTrace() { if (enabled_) emit(2); }
    void selected(const CameraPoseDelta& pose, const CameraPoseSource& source) noexcept {
        if (!enabled_) return;
        pose_ = pose;
        source_ = source;
        emit(1);
    }
    void applied() noexcept { applied_ = true; }
private:
    void emit(std::uint32_t stage) noexcept {
        dlss::note_camera_update(stage, invocation_, camera_, context_, caller_, kind_,
            static_cast<std::uint32_t>(source_.eye), source_.render_id, applied_,
            pose_.position_xyz.data(), pose_.eye_offset_m);
    }
    bool enabled_{}, applied_{};
    void* camera_{};
    void* context_{};
    void* caller_{};
    std::uint32_t kind_{};
    std::uint64_t invocation_{};
    CameraPoseDelta pose_{};
    CameraPoseSource source_{};
};

std::atomic<PoseReader> active_pose_reader{};
std::atomic<VerticalFovReader> active_fov_reader{};
std::atomic<FarChaseFovOffsetReader> active_far_chase_fov_offset_reader{};
std::atomic<CameraMotionReader> active_camera_motion_reader{};
std::atomic<PoseAppliedObserver> active_pose_applied_observer{};
std::atomic<LogSink> active_log_sink{};
std::atomic<ProfileDiscoveryObserver> active_profile_discovery_observer{};
std::atomic<bool> camera_writer_telemetry_enabled{};
std::atomic<const Fh6DriverProfile*> active_profile{};
std::atomic<DriverUpdateFn> original_camera_update{};
std::atomic<DriverEffectUpdateFn> original_camera_effect_update{};
std::atomic<DriverUpdateFn> original_driver_position{};
std::atomic<void*> driver_position_consumer_return{};
struct DriverPositionForAssembly {
    void* driver{};
    std::array<double, 3> position{};
    bool pending{};
};
thread_local DriverPositionForAssembly driver_position_for_assembly{};
std::atomic<DriverUpdateFn> original_follow_camera_update{};
std::atomic<FollowFovFn> original_follow_camera_fov{};
std::atomic<void*> hooked_driver{};
std::atomic<void**> cloned_vtable{};
void** original_vtable{};
std::atomic<HANDLE> stop_event{};
std::atomic<bool> worker_started{};
std::atomic<std::uint64_t> hook_call_count{};
std::atomic<std::uint64_t> pose_apply_count{};
std::atomic<std::uint64_t> fov_apply_count{};
std::atomic<std::uint64_t> last_camera_update_ms{};
std::atomic<SupportedCameraKind> current_camera_kind{
    SupportedCameraKind::unknown
};
std::atomic<const std::uint8_t*> race_active_flag{};
std::atomic<int> race_candidate{-1};
std::atomic<std::uint32_t> race_candidate_count{};
std::atomic<int> stabilized_race_state{-1};
SRWLOCK position_binding_lock = SRWLOCK_INIT;
Fh6CameraPositionBinding position_binding{};
SRWLOCK driver_world_position_lock = SRWLOCK_INIT;
SRWLOCK fov_binding_lock = SRWLOCK_INIT;
Fh6CameraFovBinding fov_binding{};
void* bound_fov_object{};

struct FollowHookState {
    void* object{};
    void** original_vtable{};
    void** cloned_vtable{};
};

SRWLOCK follow_hook_lock = SRWLOCK_INIT;
SRWLOCK follow_position_lock = SRWLOCK_INIT;
std::array<FollowHookState, maximum_follow_cameras> follow_hooks{};
std::array<std::atomic<void*>, maximum_follow_cameras> follow_hook_objects{};

struct FollowTelemetryState {
    std::uint32_t samples{};
    std::array<std::uint32_t, follow_telemetry_dwords> write_counts{};
    std::array<std::uint32_t, follow_telemetry_dwords> context_write_counts{};
    void* last_context{};
    void* last_result{};
    void* caller{};
};

struct FollowTelemetrySample {
    std::array<std::uint32_t, follow_telemetry_dwords> before_camera{};
    std::array<std::uint32_t, follow_telemetry_dwords> before_context{};
};

SRWLOCK follow_telemetry_lock = SRWLOCK_INIT;
std::array<FollowTelemetryState, maximum_follow_cameras> follow_telemetry{};
std::array<std::atomic<bool>, maximum_follow_cameras>
    follow_telemetry_complete{};

void emit(const char* const format, ...) noexcept {
    const auto sink = active_log_sink.load(std::memory_order_acquire);
    if (sink == nullptr) {
        return;
    }
    std::array<char, 768> message{};
    va_list arguments;
    va_start(arguments, format);
    _vsnprintf_s(
        message.data(),
        message.size(),
        _TRUNCATE,
        format,
        arguments
    );
    va_end(arguments);
    sink(message.data());
}

[[nodiscard]] bool readable_range(
    const void* const address,
    const std::size_t bytes
) noexcept {
    MEMORY_BASIC_INFORMATION region{};
    if (address == nullptr || bytes == 0U ||
        VirtualQuery(address, &region, sizeof(region)) != sizeof(region) ||
        region.State != MEM_COMMIT ||
        (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0U) {
        return false;
    }
    const auto begin = reinterpret_cast<std::uintptr_t>(address);
    const auto region_begin = reinterpret_cast<std::uintptr_t>(
        region.BaseAddress
    );
    return begin >= region_begin &&
        bytes <= region.RegionSize - (begin - region_begin);
}

[[nodiscard]] bool writable_range(
    const void* const address,
    const std::size_t bytes
) noexcept {
    MEMORY_BASIC_INFORMATION region{};
    if (address == nullptr || bytes == 0U ||
        VirtualQuery(address, &region, sizeof(region)) != sizeof(region) ||
        region.State != MEM_COMMIT ||
        (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0U) {
        return false;
    }
    const auto protection = region.Protect & 0xFFU;
    if (protection != PAGE_READWRITE &&
        protection != PAGE_WRITECOPY &&
        protection != PAGE_EXECUTE_READWRITE &&
        protection != PAGE_EXECUTE_WRITECOPY) {
        return false;
    }
    const auto begin = reinterpret_cast<std::uintptr_t>(address);
    const auto region_begin = reinterpret_cast<std::uintptr_t>(
        region.BaseAddress
    );
    return begin >= region_begin &&
        bytes <= region.RegionSize - (begin - region_begin);
}

[[nodiscard]] bool writable_private_region(
    const MEMORY_BASIC_INFORMATION& region
) noexcept {
    if (region.State != MEM_COMMIT || region.Type != MEM_PRIVATE ||
        (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0U) {
        return false;
    }
    const auto protection = region.Protect & 0xFFU;
    return protection == PAGE_READWRITE ||
        protection == PAGE_EXECUTE_READWRITE;
}

[[nodiscard]] bool executable_address(const void* const address) noexcept {
    MEMORY_BASIC_INFORMATION region{};
    if (address == nullptr ||
        VirtualQuery(address, &region, sizeof(region)) != sizeof(region) ||
        region.State != MEM_COMMIT ||
        (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0U) {
        return false;
    }
    switch (region.Protect & 0xFFU) {
    case PAGE_EXECUTE:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

// FH6 3.498.592.0 DriverCam slot 6 updates the CameraPhysics at driver +0x60.
// The game's parser stores Enabled, InputType, Param, and OutputType in each layer.
constexpr std::uintptr_t driver_effect_update_rva = 0x1567710U;
constexpr std::size_t driver_effect_list_offset = 0x60U;
constexpr std::size_t driver_effects_updated_offset = 0x366U;
constexpr std::size_t camera_layer_size = 0x190U;
constexpr std::size_t camera_layer_enabled_offset = 0x30U;
constexpr std::size_t camera_layer_input_offset = 0x38U;
constexpr std::size_t camera_layer_parameters_offset = 0xE0U;
constexpr std::size_t camera_layer_output_offset = 0xF0U;
constexpr std::size_t maximum_camera_layers = 128U;
SRWLOCK driver_effect_lock = SRWLOCK_INIT;

struct CameraLayerList {
    std::uintptr_t begin;
    std::uintptr_t end;
    std::uintptr_t capacity;
};

[[nodiscard]] float camera_layer_strength(
    const std::uint32_t input,
    const Fh6CameraMotionStrength& strengths
) noexcept {
    switch (input) {
    case 0x15: case 0x16: case 0x17: case 0x18:  // SurfaceBumpOffset per wheel
    case 0x3A: case 0x3B: case 0x3C:  // VerticalAcceleration, off-road and on-road
    case 0x5A: case 0x5B: case 0x5C: case 0x5D:  // WheelVertVelocity per wheel
    case 0x60:  // SmoothVertG
        return strengths.road_bounce;
    case 0x02: case 0x03:  // Gs_Lateral, Gs_Longitudinal
    case 0x0A: case 0x0B: case 0x0C:  // Slip
    case 0x0D: case 0x0E:  // Speed, SpeedMPH
    case 0x11: case 0x12: case 0x13: case 0x14:  // Suspension bias and angle bias
    case 0x19: case 0x1A: case 0x1B:  // Road camber, road pitch, car pitch
    case 0x2B: case 0x39:  // SuspensionLoad, DirectSuspensionLoad
    case 0x36:  // WaterDrag
    case 0x3D: case 0x47: case 0x48:  // Wind
    case 0x49: case 0x4A: case 0x52: case 0x63:  // Speed boost and boost velocity
        return strengths.body_motion;
    case 0x04: case 0x05: case 0x06:  // WorldCollision
    case 0x07: case 0x08: case 0x09:  // CarCollision
    case 0x2C: case 0x2E:  // RecentLandingScore, VerticalAccelLanding
    case 0x46:  // ObjectCollision
        return strengths.impact_motion;
    default:
        return 1.0F;
    }
}

void update_driver_effects(
    const DriverEffectUpdateFn original,
    void* const driver,
    const float elapsed_seconds,
    const Fh6CameraMotionStrength& strengths
) noexcept {
    const auto* const camera = static_cast<const std::byte*>(driver);
    CameraLayerList layers{};
    std::memcpy(&layers, camera + driver_effect_list_offset, sizeof(layers));
    if (layers.begin == 0U || layers.begin >= layers.end || layers.end > layers.capacity ||
        layers.begin % 16U != 0U) {
        original(driver, elapsed_seconds);
        return;
    }
    const auto bytes = layers.end - layers.begin;
    if (bytes % camera_layer_size != 0U || bytes / camera_layer_size > maximum_camera_layers ||
        !writable_range(reinterpret_cast<void*>(layers.begin), bytes)) {
        original(driver, elapsed_seconds);
        return;
    }

    struct SavedLayer {
        std::byte* layer;
        std::array<float, 4> parameters;
        bool disabled;
    };
    std::array<SavedLayer, maximum_camera_layers> saved;
    std::size_t changed{};
    for (auto address = layers.begin; address < layers.end; address += camera_layer_size) {
        auto* const layer = reinterpret_cast<std::byte*>(address);
        if (layer[camera_layer_enabled_offset] != std::byte{1}) {
            continue;
        }
        std::uint32_t input{}, output{};
        std::memcpy(&input, layer + camera_layer_input_offset, sizeof(input));
        std::memcpy(&output, layer + camera_layer_output_offset, sizeof(output));
        // Only translation and rotation offsets and impulses. These IDs exclude
        // the steering-wheel animations even when driven by the same inputs.
        if (output < 1U || output > 8U) {
            continue;
        }
        const auto strength = camera_layer_strength(input, strengths);
        if (!std::isfinite(strength) || strength < 0.0F || strength >= 1.0F) {
            continue;
        }
        std::array<float, 4> parameters{};
        auto* const destination = layer + camera_layer_parameters_offset;
        std::memcpy(parameters.data(), destination, sizeof(parameters));
        if (!std::all_of(parameters.begin(), parameters.end(),
                [](float value) { return std::isfinite(value); })) {
            continue;
        }
        const bool disabled = strength == 0.0F;
        saved[changed++] = {layer, parameters, disabled};
        for (auto& value : parameters) {
            value *= strength;
        }
        std::memcpy(destination, parameters.data(), sizeof(parameters));
        if (disabled) {
            layer[camera_layer_enabled_offset] = std::byte{0};
        }
    }

    original(driver, elapsed_seconds);

    CameraLayerList current{};
    std::memcpy(&current, camera + driver_effect_list_offset, sizeof(current));
    if (current.begin != layers.begin || current.end != layers.end ||
        current.capacity != layers.capacity) {
        return;
    }
    for (std::size_t i = 0; i < changed; ++i) {
        const auto& entry = saved[i];
        std::memcpy(entry.layer + camera_layer_parameters_offset,
            entry.parameters.data(), sizeof(entry.parameters));
        if (entry.disabled) {
            entry.layer[camera_layer_enabled_offset] = std::byte{1};
        }
    }
}

__declspec(guard(nocf)) void __fastcall driver_effect_update_hook(
    void* const driver,
    const float elapsed_seconds
) noexcept {
    const auto original = original_camera_effect_update.load(std::memory_order_acquire);
    const auto reader = active_camera_motion_reader.load(std::memory_order_acquire);
    thread_local bool updating{};
    if (updating) {
        original(driver, elapsed_seconds);
        return;
    }
    updating = true;
    AcquireSRWLockExclusive(&driver_effect_lock);
    Fh6CameraMotionStrength strengths{};
    if (reader != nullptr && reader(strengths) &&
        (strengths.road_bounce < 1.0F || strengths.body_motion < 1.0F || strengths.impact_motion < 1.0F) &&
        readable_range(driver, driver_effects_updated_offset + 1U) &&
        static_cast<const std::byte*>(driver)[driver_effects_updated_offset] == std::byte{0}) {
        update_driver_effects(original, driver, elapsed_seconds, strengths);
    } else {
        original(driver, elapsed_seconds);
    }
    ReleaseSRWLockExclusive(&driver_effect_lock);
    updating = false;
}

[[nodiscard]] std::wstring current_package_full_name() {
    UINT32 length{};
    auto result = GetCurrentPackageFullName(&length, nullptr);
    if (result != ERROR_INSUFFICIENT_BUFFER || length == 0U) {
        return {};
    }
    std::vector<wchar_t> buffer(length);
    result = GetCurrentPackageFullName(&length, buffer.data());
    return result == ERROR_SUCCESS ? std::wstring{buffer.data()} :
        std::wstring{};
}

[[nodiscard]] std::optional<std::wstring> package_version_from_full_name(
    const std::wstring_view package
) {
    std::size_t begin{};
    while (begin < package.size()) {
        begin = package.find(L'_', begin);
        if (begin == std::wstring_view::npos) {
            return std::nullopt;
        }
        ++begin;
        const auto end = package.find(L'_', begin);
        if (end == std::wstring_view::npos) {
            return std::nullopt;
        }
        const auto candidate = package.substr(begin, end - begin);
        std::size_t dots{};
        bool valid = !candidate.empty();
        for (const auto character : candidate) {
            if (character == L'.') {
                ++dots;
            } else if (character < L'0' || character > L'9') {
                valid = false;
                break;
            }
        }
        if (valid && dots == 3U) {
            return std::wstring{candidate};
        }
        begin = end;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::wstring> module_file_version(
    const HMODULE module
) {
    std::array<wchar_t, 32768> path{};
    const auto path_length = GetModuleFileNameW(
        module,
        path.data(),
        static_cast<DWORD>(path.size())
    );
    if (path_length == 0U || path_length >= path.size()) {
        return std::nullopt;
    }

    DWORD ignored{};
    const auto info_size = GetFileVersionInfoSizeW(path.data(), &ignored);
    if (info_size == 0U) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> info(info_size);
    if (GetFileVersionInfoW(
            path.data(),
            0U,
            info_size,
            info.data()
        ) == FALSE) {
        return std::nullopt;
    }

    void* value{};
    UINT value_size{};
    if (VerQueryValueW(info.data(), L"\\", &value, &value_size) == FALSE ||
        value == nullptr || value_size < sizeof(VS_FIXEDFILEINFO)) {
        return std::nullopt;
    }
    const auto* const fixed = static_cast<const VS_FIXEDFILEINFO*>(value);
    if (fixed->dwSignature != VS_FFI_SIGNATURE) {
        return std::nullopt;
    }

    wchar_t version[48]{};
    const auto length = _snwprintf_s(
        version,
        _countof(version),
        _TRUNCATE,
        L"%u.%u.%u.%u",
        static_cast<unsigned>(HIWORD(fixed->dwFileVersionMS)),
        static_cast<unsigned>(LOWORD(fixed->dwFileVersionMS)),
        static_cast<unsigned>(HIWORD(fixed->dwFileVersionLS)),
        static_cast<unsigned>(LOWORD(fixed->dwFileVersionLS))
    );
    return length > 0 ? std::optional<std::wstring>{version} : std::nullopt;
}

void publish_profile_discovery(
    const Fh6ProfileDiscoveryState state,
    const std::uint32_t progress = 0U,
    const Fh6ProfileDiscoveryError error = Fh6ProfileDiscoveryError::none
) noexcept {
    const auto observer = active_profile_discovery_observer.load(
        std::memory_order_acquire
    );
    if (observer != nullptr) {
        observer(state, progress, error);
    }
}

[[nodiscard]] bool valid_expected_vtable(void** const vtable) noexcept {
    if (vtable == nullptr ||
        !readable_range(
            vtable - 1,
            cloned_vtable_bytes + sizeof(void*)
        )) {
        return false;
    }
    return executable_address(vtable[4U]) &&
        executable_address(vtable[camera_update_vtable_slot]);
}

[[nodiscard]] void** clone_vtable_address_point(
    void** const expected_vtable,
    void*** const allocation_out
) noexcept {
    if (allocation_out == nullptr ||
        !valid_expected_vtable(expected_vtable)) {
        return nullptr;
    }
    *allocation_out = nullptr;
    auto* const allocation = static_cast<void**>(VirtualAlloc(
        nullptr,
        cloned_vtable_bytes + sizeof(void*),
        MEM_RESERVE | MEM_COMMIT,
        PAGE_READWRITE
    ));
    if (allocation == nullptr) {
        return nullptr;
    }
    // MSVC objects point one entry past their Complete Object Locator. Keep
    // that negative RTTI slot valid in the clone, then return the same address
    // point shape expected by the object.
    std::memcpy(
        allocation,
        expected_vtable - 1,
        cloned_vtable_bytes + sizeof(void*)
    );
    *allocation_out = allocation;
    return allocation + 1;
}

struct AllocationScore {
    void* allocation_base{};
    std::size_t committed_writable_regions{};
};

[[nodiscard]] std::vector<void*> select_scan_allocations() {
    SYSTEM_INFO information{};
    GetSystemInfo(&information);
    auto address = reinterpret_cast<std::uintptr_t>(
        information.lpMinimumApplicationAddress
    );
    const auto maximum = reinterpret_cast<std::uintptr_t>(
        information.lpMaximumApplicationAddress
    );
    std::vector<AllocationScore> scores;
    MEMORY_BASIC_INFORMATION region{};
    while (address < maximum &&
           VirtualQuery(
               reinterpret_cast<const void*>(address),
               &region,
               sizeof(region)
           ) == sizeof(region)) {
        if (writable_private_region(region)) {
            const auto existing = std::find_if(
                scores.begin(),
                scores.end(),
                [&](const AllocationScore& score) {
                    return score.allocation_base == region.AllocationBase;
                }
            );
            if (existing == scores.end()) {
                scores.push_back({region.AllocationBase, 1U});
            } else {
                ++existing->committed_writable_regions;
            }
        }
        const auto region_begin = reinterpret_cast<std::uintptr_t>(
            region.BaseAddress
        );
        if (region.RegionSize == 0U ||
            region_begin > maximum - region.RegionSize) {
            break;
        }
        address = region_begin + region.RegionSize;
    }

    std::sort(
        scores.begin(),
        scores.end(),
        [](const AllocationScore& left, const AllocationScore& right) {
            return left.committed_writable_regions >
                right.committed_writable_regions;
        }
    );
    std::vector<void*> selected;
    for (const auto& score : scores) {
        if (selected.size() == maximum_scanned_allocations) {
            break;
        }
        if (score.committed_writable_regions >= 10U) {
            selected.push_back(score.allocation_base);
        }
    }
    return selected;
}

[[nodiscard]] std::vector<void*> scan_driver_candidates(
    void** const expected_vtable
) {
    const auto allocations = select_scan_allocations();
    std::vector<void*> candidates;
    if (allocations.empty()) {
        return candidates;
    }

    std::vector<std::byte> buffer(scan_chunk_bytes);
    SYSTEM_INFO information{};
    GetSystemInfo(&information);
    auto address = reinterpret_cast<std::uintptr_t>(
        information.lpMinimumApplicationAddress
    );
    const auto maximum = reinterpret_cast<std::uintptr_t>(
        information.lpMaximumApplicationAddress
    );
    MEMORY_BASIC_INFORMATION region{};
    while (address < maximum && candidates.size() < maximum_driver_candidates &&
           VirtualQuery(
               reinterpret_cast<const void*>(address),
               &region,
               sizeof(region)
           ) == sizeof(region)) {
        const auto selected = writable_private_region(region) &&
            std::find(
                allocations.begin(),
                allocations.end(),
                region.AllocationBase
            ) != allocations.end();
        if (selected && region.RegionSize >= driver_object_minimum_bytes) {
            const auto region_begin = reinterpret_cast<std::uintptr_t>(
                region.BaseAddress
            );
            std::size_t region_offset{};
            while (region_offset < region.RegionSize &&
                   candidates.size() < maximum_driver_candidates) {
                const auto remaining = region.RegionSize - region_offset;
                const auto requested = std::min(
                    remaining,
                    scan_chunk_bytes
                );
                SIZE_T received{};
                if (ReadProcessMemory(
                        GetCurrentProcess(),
                        reinterpret_cast<const void*>(
                            region_begin + region_offset
                        ),
                        buffer.data(),
                        requested,
                        &received
                    ) != FALSE &&
                    received >= driver_object_minimum_bytes) {
                    const auto scan_limit = static_cast<std::size_t>(
                        received
                    ) - driver_object_minimum_bytes;
                    for (std::size_t offset{};
                         offset <= scan_limit &&
                         candidates.size() < maximum_driver_candidates;
                         offset += 16U) {
                        void** candidate_vtable{};
                        std::memcpy(
                            &candidate_vtable,
                            buffer.data() + offset,
                            sizeof(candidate_vtable)
                        );
                        if (candidate_vtable != expected_vtable ||
                            std::memcmp(
                                buffer.data() + offset + driver_label_offset,
                                "Driver",
                                7U
                            ) != 0) {
                            continue;
                        }
                        auto* const candidate = reinterpret_cast<void*>(
                            region_begin + region_offset + offset
                        );
                        if (std::find(
                                candidates.begin(),
                                candidates.end(),
                                candidate
                            ) == candidates.end()) {
                            candidates.push_back(candidate);
                        }
                    }
                }
                if (remaining <= requested) {
                    break;
                }
                region_offset += requested - scan_overlap_bytes;
            }
        }
        const auto region_begin = reinterpret_cast<std::uintptr_t>(
            region.BaseAddress
        );
        if (region.RegionSize == 0U ||
            region_begin > maximum - region.RegionSize) {
            break;
        }
        address = region_begin + region.RegionSize;
    }
    return candidates;
}

[[nodiscard]] bool valid_follow_transform(
    const std::array<float, follow_transform_float_count>& transform
) noexcept {
    if (!std::all_of(transform.begin(), transform.end(), [](const float value) {
            return std::isfinite(value);
        }) || std::abs(transform[3U] - 1.0F) > 0.05F ||
        std::abs(transform[7U]) > 0.05F ||
        std::abs(transform[11U]) > 0.05F ||
        std::abs(transform[15U]) > 0.05F) {
        return false;
    }
    const auto dot = [&](const std::size_t left, const std::size_t right) {
        float value{};
        for (std::size_t component{}; component < 3U; ++component) {
            value += transform[left + component] *
                transform[right + component];
        }
        return value;
    };
    return std::abs(dot(4U, 4U) - 1.0F) < 0.03F &&
        std::abs(dot(8U, 8U) - 1.0F) < 0.03F &&
        std::abs(dot(12U, 12U) - 1.0F) < 0.03F &&
        std::abs(dot(4U, 8U)) < 0.03F &&
        std::abs(dot(4U, 12U)) < 0.03F &&
        std::abs(dot(8U, 12U)) < 0.03F;
}

[[nodiscard]] std::optional<std::size_t> follow_camera_index(
    const void* const camera
) noexcept {
    for (std::size_t index{}; index < follow_hook_objects.size(); ++index) {
        if (follow_hook_objects[index].load(std::memory_order_acquire) ==
            camera) {
            return index;
        }
    }
    return std::nullopt;
}

void log_follow_transform_candidates(
    const std::size_t index,
    const char* const label,
    const void* const address
) noexcept {
    if (!readable_range(address, follow_telemetry_bytes)) {
        emit(
            "fh6 follow telemetry index=%zu %s=%p unreadable",
            index,
            label,
            address
        );
        return;
    }
    std::array<std::byte, follow_telemetry_bytes> bytes{};
    std::memcpy(bytes.data(), address, bytes.size());
    std::size_t matches{};
    for (std::size_t offset{};
         offset + sizeof(float) * follow_transform_float_count <= bytes.size();
         offset += 16U) {
        std::array<float, follow_transform_float_count> transform{};
        std::memcpy(
            transform.data(),
            bytes.data() + offset,
            sizeof(transform)
        );
        if (valid_follow_transform(transform)) {
            emit(
                "fh6 follow telemetry index=%zu %s=%p paddedTransform=+0x%zX position=(%.3f,%.3f,%.3f)",
                index,
                label,
                address,
                offset,
                static_cast<double>(transform[0U]),
                static_cast<double>(transform[1U]),
                static_cast<double>(transform[2U])
            );
            ++matches;
        }
    }
    if (matches == 0U) {
        emit(
            "fh6 follow telemetry index=%zu %s=%p paddedTransform=none",
            index,
            label,
            address
        );
    }
}

void observe_follow_update(
    const std::size_t index,
    const std::array<std::uint32_t, follow_telemetry_dwords>& before_camera,
    const std::array<std::uint32_t, follow_telemetry_dwords>& before_context,
    const bool context_captured,
    void* const camera,
    void* const context,
    void* const result,
    void* const caller
) noexcept {
    if (index >= follow_telemetry.size() ||
        follow_telemetry_complete[index].load(std::memory_order_acquire) ||
        !readable_range(camera, follow_telemetry_bytes)) {
        return;
    }
    std::array<std::uint32_t, follow_telemetry_dwords> after_camera{};
    std::array<std::uint32_t, follow_telemetry_dwords> after_context{};
    std::memcpy(after_camera.data(), camera, follow_telemetry_bytes);
    const auto context_valid = context_captured &&
        readable_range(context, follow_telemetry_bytes);
    if (context_valid) {
        std::memcpy(after_context.data(), context, follow_telemetry_bytes);
    }
    std::array<std::uint32_t, follow_telemetry_dwords> camera_counts{};
    std::array<std::uint32_t, follow_telemetry_dwords> context_counts{};
    bool complete{};
    AcquireSRWLockExclusive(&follow_telemetry_lock);
    auto& telemetry = follow_telemetry[index];
    if (telemetry.samples < follow_telemetry_sample_target) {
        for (std::size_t dword{}; dword < after_camera.size(); ++dword) {
            if (before_camera[dword] != after_camera[dword]) {
                ++telemetry.write_counts[dword];
            }
            if (context_valid &&
                before_context[dword] != after_context[dword]) {
                ++telemetry.context_write_counts[dword];
            }
        }
        telemetry.last_context = context;
        telemetry.last_result = result;
        telemetry.caller = caller;
        ++telemetry.samples;
        if (telemetry.samples == follow_telemetry_sample_target) {
            camera_counts = telemetry.write_counts;
            context_counts = telemetry.context_write_counts;
            complete = true;
            follow_telemetry_complete[index].store(
                true,
                std::memory_order_release
            );
        }
    }
    ReleaseSRWLockExclusive(&follow_telemetry_lock);
    if (!complete) {
        return;
    }

    const auto log_ranked = [&](
        const char* const label,
        const std::array<std::uint32_t, follow_telemetry_dwords>& counts
    ) {
        std::vector<std::pair<std::uint32_t, std::size_t>> ranked;
        ranked.reserve(counts.size());
        for (std::size_t dword{}; dword < counts.size(); ++dword) {
            if (counts[dword] != 0U) {
                ranked.emplace_back(
                    counts[dword],
                    dword * sizeof(std::uint32_t)
                );
            }
        }
        std::sort(
            ranked.begin(),
            ranked.end(),
            [](const auto& left, const auto& right) {
                return left.first > right.first;
            }
        );
        emit(
            "fh6 follow telemetry index=%zu %s changedDwords=%zu",
            index,
            label,
            ranked.size()
        );
        const auto printed = std::min<std::size_t>(ranked.size(), 32U);
        for (std::size_t rank{}; rank < printed; ++rank) {
            emit(
                "fh6 follow writer index=%zu source=%s rank=%zu offset=+0x%zX writes=%u/%u",
                index,
                label,
                rank,
                ranked[rank].second,
                ranked[rank].first,
                follow_telemetry_sample_target
            );
        }
    };
    emit(
        "fh6 follow telemetry index=%zu object=%p context=%p result=%p caller=%p samples=%u contextEqualsResult=%u",
        index,
        camera,
        context,
        result,
        caller,
        follow_telemetry_sample_target,
        static_cast<unsigned>(context == result)
    );
    log_ranked("object", camera_counts);
    log_ranked("context", context_counts);
    log_follow_transform_candidates(index, "object", camera);
    if (context != nullptr && context != camera) {
        log_follow_transform_candidates(index, "context", context);
    }
    if (result != nullptr && result != camera && result != context) {
        log_follow_transform_candidates(index, "result", result);
    }
}

[[nodiscard]] std::array<void*, maximum_follow_cameras>
scan_follow_candidates(
    const std::array<void**, maximum_follow_cameras>& expected_vtables,
    const std::size_t transform_offset
) {
    const auto allocations = select_scan_allocations();
    std::array<void*, maximum_follow_cameras> candidates{};
    if (allocations.empty()) {
        return candidates;
    }

    const auto minimum_bytes = transform_offset +
        sizeof(float) * follow_transform_float_count;
    std::vector<std::byte> buffer(scan_chunk_bytes);
    SYSTEM_INFO information{};
    GetSystemInfo(&information);
    auto address = reinterpret_cast<std::uintptr_t>(
        information.lpMinimumApplicationAddress
    );
    const auto maximum = reinterpret_cast<std::uintptr_t>(
        information.lpMaximumApplicationAddress
    );
    MEMORY_BASIC_INFORMATION region{};
    const auto complete = [&] {
        return candidates[far_chase_camera_index] != nullptr;
    };
    while (address < maximum && !complete() &&
           VirtualQuery(
               reinterpret_cast<const void*>(address),
               &region,
               sizeof(region)
           ) == sizeof(region)) {
        const auto selected = writable_private_region(region) &&
            std::find(
                allocations.begin(),
                allocations.end(),
                region.AllocationBase
            ) != allocations.end();
        if (selected && region.RegionSize >= minimum_bytes) {
            const auto region_begin = reinterpret_cast<std::uintptr_t>(
                region.BaseAddress
            );
            std::size_t region_offset{};
            while (region_offset < region.RegionSize && !complete()) {
                const auto remaining = region.RegionSize - region_offset;
                const auto requested = std::min(remaining, scan_chunk_bytes);
                SIZE_T received{};
                if (ReadProcessMemory(
                        GetCurrentProcess(),
                        reinterpret_cast<const void*>(
                            region_begin + region_offset
                        ),
                        buffer.data(),
                        requested,
                        &received
                    ) != FALSE && received >= minimum_bytes) {
                    const auto scan_limit = static_cast<std::size_t>(received) -
                        minimum_bytes;
                    for (std::size_t offset{}; offset <= scan_limit;
                         offset += 16U) {
                        void** candidate_vtable{};
                        std::memcpy(
                            &candidate_vtable,
                            buffer.data() + offset,
                            sizeof(candidate_vtable)
                        );
                        if (candidate_vtable !=
                            expected_vtables[far_chase_camera_index]) {
                            continue;
                        }
                        constexpr auto index = far_chase_camera_index;
                        if (candidates[index] != nullptr) {
                            continue;
                        }
                        std::array<float, follow_transform_float_count>
                            transform{};
                        std::memcpy(
                            transform.data(),
                            buffer.data() + offset + transform_offset,
                            sizeof(transform)
                        );
                        if (valid_follow_transform(transform)) {
                            candidates[index] = reinterpret_cast<void*>(
                                region_begin + region_offset + offset
                            );
                        }
                    }
                }
                if (remaining <= requested) {
                    break;
                }
                region_offset += requested - scan_overlap_bytes;
            }
        }
        const auto region_begin = reinterpret_cast<std::uintptr_t>(
            region.BaseAddress
        );
        if (region.RegionSize == 0U ||
            region_begin > maximum - region.RegionSize) {
            break;
        }
        address = region_begin + region.RegionSize;
    }
    return candidates;
}

[[nodiscard]] bool read_byte(
    const void* const address,
    std::uint8_t& value
) noexcept {
    SIZE_T received{};
    return ReadProcessMemory(
        GetCurrentProcess(),
        address,
        &value,
        sizeof(value),
        &received
    ) != FALSE && received == sizeof(value);
}

void observe_race_state() noexcept {
    const auto* const flag = race_active_flag.load(std::memory_order_acquire);
    std::uint8_t value{};
    if (flag == nullptr || !read_byte(flag, value)) {
        stabilized_race_state.store(-1, std::memory_order_release);
        race_candidate.store(-1, std::memory_order_relaxed);
        race_candidate_count.store(0U, std::memory_order_relaxed);
        return;
    }
    const auto observed = value == 0U ? 0 : 1;
    const auto prior = race_candidate.exchange(
        observed,
        std::memory_order_acq_rel
    );
    const auto count = prior == observed
        ? race_candidate_count.fetch_add(1U, std::memory_order_acq_rel) + 1U
        : 1U;
    if (prior != observed) {
        race_candidate_count.store(1U, std::memory_order_release);
    }
    if (count >= 3U) {
        stabilized_race_state.store(observed, std::memory_order_release);
    }
}

[[nodiscard]] void* select_driver_candidate(
    const std::vector<void*>& candidates,
    const Fh6DriverProfile& profile
) noexcept {
    if (candidates.empty()) {
        return nullptr;
    }
    if (candidates.size() == 1U || profile.camera_select_flag_offset == 0U) {
        return candidates.front();
    }
    for (const auto candidate : candidates) {
        std::uint8_t selection_flag{};
        const auto address = static_cast<const std::byte*>(candidate) +
            profile.camera_select_flag_offset;
        if (read_byte(address, selection_flag) && selection_flag == 0U) {
            return candidate;
        }
    }
    return candidates.front();
}

[[nodiscard]] bool finite_camera_field(const float value) noexcept {
    return std::isfinite(value) && std::abs(value) < 10000000.0F;
}

[[nodiscard]] std::array<float, 3> read_position(
    const float* const x,
    const float* const y,
    const float* const z
) noexcept {
    return {*x, *y, *z};
}

void write_position(
    float* const x,
    float* const y,
    float* const z,
    const std::array<float, 3>& value
) noexcept {
    *x = value[0];
    *y = value[1];
    *z = value[2];
}

void release_bound_position(
    float* const x,
    float* const y,
    float* const z
) noexcept {
    AcquireSRWLockExclusive(&position_binding_lock);
    const auto restore = release_fh6_camera_position(
        position_binding,
        read_position(x, y, z)
    );
    if (restore.has_value()) {
        write_position(x, y, z, *restore);
    }
    ReleaseSRWLockExclusive(&position_binding_lock);
}

[[nodiscard]] bool fov_fields(
    void* const object,
    const Fh6DriverProfile& profile,
    float*& vertical,
    float*& minimum,
    float*& maximum
) noexcept {
    if (object == nullptr) {
        return false;
    }
    auto* const bytes = static_cast<std::byte*>(object);
    vertical = reinterpret_cast<float*>(bytes + profile.fov_degrees_offset);
    minimum = reinterpret_cast<float*>(bytes + profile.fov_min_offset);
    maximum = reinterpret_cast<float*>(bytes + profile.fov_max_offset);
    return writable_range(vertical, sizeof(float)) &&
        writable_range(minimum, sizeof(float)) &&
        writable_range(maximum, sizeof(float));
}

[[nodiscard]] Fh6CameraFov read_fov(
    const float* const vertical,
    const float* const minimum,
    const float* const maximum
) noexcept {
    return {*vertical, *minimum, *maximum};
}

void write_fov(
    float* const vertical,
    float* const minimum,
    float* const maximum,
    const Fh6CameraFov& value
) noexcept {
    *vertical = value.vertical_degrees;
    *minimum = value.minimum_degrees;
    *maximum = value.maximum_degrees;
}

void release_bound_fov_locked(const Fh6DriverProfile& profile) noexcept {
    float* vertical{};
    float* minimum{};
    float* maximum{};
    if (fov_fields(
            bound_fov_object,
            profile,
            vertical,
            minimum,
            maximum
        )) {
        const auto restore = release_fh6_camera_fov(
            fov_binding,
            read_fov(vertical, minimum, maximum)
        );
        if (restore.has_value()) {
            write_fov(vertical, minimum, maximum, *restore);
        }
    } else {
        fov_binding = {};
    }
    bound_fov_object = nullptr;
}

void update_bound_fov(
    void* const driver,
    const Fh6DriverProfile& profile
) noexcept {
    void* object{};
    const auto* const slot = static_cast<const std::byte*>(driver) +
        profile.fov_object_pointer_offset;
    if (profile.fov_object_pointer_offset != 0U &&
        readable_range(slot, sizeof(object))) {
        std::memcpy(&object, slot, sizeof(object));
    }

    float target{};
    const auto reader = active_fov_reader.load(std::memory_order_acquire);
    const auto has_target = reader != nullptr && reader(target);

    AcquireSRWLockExclusive(&fov_binding_lock);
    if (bound_fov_object != object) {
        release_bound_fov_locked(profile);
        bound_fov_object = object;
    }
    float* vertical{};
    float* minimum{};
    float* maximum{};
    if (!has_target ||
        !fov_fields(object, profile, vertical, minimum, maximum)) {
        release_bound_fov_locked(profile);
        ReleaseSRWLockExclusive(&fov_binding_lock);
        return;
    }
    const auto applied = bind_fh6_camera_fov(
        fov_binding,
        read_fov(vertical, minimum, maximum),
        target
    );
    if (applied.has_value()) {
        write_fov(vertical, minimum, maximum, *applied);
        ++fov_apply_count;
    }
    ReleaseSRWLockExclusive(&fov_binding_lock);
}

[[nodiscard]] bool read_inner_up_vector(
    void* const driver,
    const Fh6DriverProfile& profile,
    float*& up_vector
) noexcept {
    const auto inner_slot = static_cast<std::byte*>(driver) +
        profile.inner_object_offset;
    if (!readable_range(inner_slot, sizeof(void*))) {
        return false;
    }
    void* inner{};
    std::memcpy(&inner, inner_slot, sizeof(inner));
    if (inner == nullptr) {
        return false;
    }
    const auto direction_slot = static_cast<std::byte*>(inner) +
        profile.inner_direction_pointer_offset;
    if (!readable_range(direction_slot, sizeof(void*))) {
        return false;
    }
    std::byte* inner_direction{};
    std::memcpy(&inner_direction, direction_slot, sizeof(inner_direction));
    if (inner_direction == nullptr ||
        reinterpret_cast<std::uintptr_t>(inner_direction) <
            profile.inner_up_back_offset) {
        return false;
    }
    up_vector = reinterpret_cast<float*>(
        inner_direction - profile.inner_up_back_offset
    );
    return readable_range(up_vector, sizeof(float) * 4U);
}

__declspec(guard(nocf)) void* __fastcall driver_position_hook(
    void* const driver,
    void* const output
) noexcept {
    const auto original = original_driver_position.load(std::memory_order_acquire);
    if (original == nullptr) {
        return nullptr;
    }
    void* const result = original(driver, output);
    // The verified assembly caller invokes slot 56 after slot 12 on the
    // same thread. Carry that exact eye position across the two calls;
    // never sample a newer tracking pose or leave world memory modified.
    if (_ReturnAddress() == driver_position_consumer_return.load(std::memory_order_acquire) &&
        driver_position_for_assembly.pending &&
        driver_position_for_assembly.driver == driver) {
        driver_position_for_assembly.pending = false;
        if (result == output && writable_range(output,
                sizeof(driver_position_for_assembly.position))) {
            std::array<double, 3> center{};
            std::memcpy(center.data(), output, sizeof(center));
            std::memcpy(output, driver_position_for_assembly.position.data(),
                        sizeof(driver_position_for_assembly.position));
            static std::atomic_uint position_traces{};
            if (performance_diagnostics_enabled() &&
                position_traces.fetch_add(1U, std::memory_order_relaxed) < 8U) {
                const auto& eye = driver_position_for_assembly.position;
                emit("fh6 final camera position stereo delta=(%.6f,%.6f,%.6f)",
                     eye[0] - center[0], eye[1] - center[1], eye[2] - center[2]);
            }
        }
    }
    return result;
}

__declspec(guard(nocf)) void* __fastcall camera_update_hook(
    void* const driver,
    void* const context
) noexcept {
    CameraUpdateTrace trace{driver, context, _ReturnAddress(), SupportedCameraKind::driver};
    hook_call_count.fetch_add(1U, std::memory_order_relaxed);
    const auto camera_update_ms = GetTickCount64();
    last_camera_update_ms.store(camera_update_ms, std::memory_order_release);
    current_camera_kind.store(
        SupportedCameraKind::driver,
        std::memory_order_release
    );
    observe_race_state();
    const auto original = original_camera_update.load(
        std::memory_order_acquire
    );
    const auto* const profile = active_profile.load(
        std::memory_order_acquire
    );
    const auto pose_reader = active_pose_reader.load(
        std::memory_order_acquire
    );
    if (original == nullptr || profile == nullptr || driver == nullptr) {
        return original == nullptr ? nullptr : original(driver, context);
    }

    auto* const bytes = static_cast<std::byte*>(driver);
    auto* const position_x = reinterpret_cast<float*>(
        bytes + profile->position_x_offset
    );
    auto* const position_y = reinterpret_cast<float*>(
        bytes + profile->position_y_offset
    );
    auto* const position_z = reinterpret_cast<float*>(
        bytes + profile->position_z_offset
    );
    auto* const direction = reinterpret_cast<float*>(
        bytes + profile->direction_offset
    );
    const auto fields_valid = readable_range(position_x, sizeof(float)) &&
        readable_range(position_y, sizeof(float)) &&
        readable_range(position_z, sizeof(float)) &&
        readable_range(direction, sizeof(float) * 4U);
    if (!fields_valid) {
        return original(driver, context);
    }

    driver_position_for_assembly.pending = false;
    update_bound_fov(driver, *profile);

    CameraPoseDelta pose{};
    CameraPoseSource pose_source{};
    if (pose_reader == nullptr || !pose_reader(pose, pose_source)) {
        release_bound_position(position_x, position_y, position_z);
        return original(driver, context);
    }

    const auto immediate_stereo =
        profile->driver_position_getter_rva != 0U &&
        profile->driver_position_consumer_return_rva != 0U &&
        profile->driver_world_position_offset != 0U;
    if (immediate_stereo) {
        AcquireSRWLockExclusive(&driver_world_position_lock);
    }
    trace.selected(pose, pose_source);
    const auto observed_position = read_position(
        position_x,
        position_y,
        position_z
    );
    std::array<float, 4> original_direction{};
    std::memcpy(
        original_direction.data(),
        direction,
        sizeof(original_direction)
    );
    float* up_vector{};
    std::array<float, 4> original_up{};
    const auto has_inner_up = read_inner_up_vector(
        driver,
        *profile,
        up_vector
    );
    if (has_inner_up) {
        std::memcpy(original_up.data(), up_vector, sizeof(original_up));
    }

    const std::array<float, 3> forward{
        original_direction[0],
        original_direction[1],
        original_direction[2],
    };
    const std::array<float, 3> up = has_inner_up
        ? std::array<float, 3>{original_up[0], original_up[1], original_up[2]}
        : std::array<float, 3>{0.0F, 1.0F, 0.0F};
    const auto basis = make_fh6_camera_basis(forward, up);
    // The validated slot 12 consumes the profile's double world position,
    // not the persistent local offsets. Leaving an AFR
    // eye offset in the local fields makes a later camera update consume it
    // under the next eye's identity. Keep persistent translation head-only
    // and apply the current eye directly to this invocation's world input.
    // Discovery validates both position reads and their assembly caller.
    auto head_pose = pose;
    if (immediate_stereo) {
        head_pose.eye_offset_m = 0.0F;
    }
    const auto transformed_position = transform_fh6_camera_position(head_pose);
    const auto transformed_basis = basis.has_value()
        ? rotate_fh6_camera_basis(*basis, pose)
        : std::nullopt;
    const auto can_apply = basis.has_value() &&
        transformed_position.has_value() && transformed_basis.has_value() &&
        std::all_of(
            observed_position.begin(),
            observed_position.end(),
            finite_camera_field
        );
    if (!can_apply) {
        release_bound_position(position_x, position_y, position_z);
        if (immediate_stereo) {
            ReleaseSRWLockExclusive(&driver_world_position_lock);
        }
        return original(driver, context);
    }

    auto* const world_position = reinterpret_cast<double*>(bytes + profile->driver_world_position_offset);
    std::array<double, 3> original_world_position{};
    std::array<double, 3> eye_world_position{};
    if (immediate_stereo) {
        if (!writable_range(world_position, sizeof(original_world_position))) {
            release_bound_position(position_x, position_y, position_z);
            ReleaseSRWLockExclusive(&driver_world_position_lock);
            return original(driver, context);
        }
        std::memcpy(original_world_position.data(), world_position,
                    sizeof(original_world_position));
        auto valid_position = true;
        for (std::size_t axis{}; axis < eye_world_position.size(); ++axis) {
            eye_world_position[axis] = original_world_position[axis] +
                static_cast<double>(transformed_basis->right[axis]) *
                    pose.eye_offset_m * pose.world_units_per_meter;
            valid_position = valid_position &&
                std::isfinite(eye_world_position[axis]) &&
                std::abs(eye_world_position[axis]) < 10000000.0;
        }
        if (!valid_position) {
            ReleaseSRWLockExclusive(&driver_world_position_lock);
            release_bound_position(position_x, position_y, position_z);
            return original(driver, context);
        }
    }

    AcquireSRWLockExclusive(&position_binding_lock);
    const auto applied_position = bind_fh6_camera_position(
        position_binding,
        observed_position,
        *transformed_position
    );
    if (applied_position.has_value()) {
        write_position(
            position_x,
            position_y,
            position_z,
            *applied_position
        );
    }
    ReleaseSRWLockExclusive(&position_binding_lock);
    if (!applied_position.has_value()) {
        if (immediate_stereo) {
            ReleaseSRWLockExclusive(&driver_world_position_lock);
        }
        return original(driver, context);
    }
    std::copy(
        transformed_basis->forward.begin(),
        transformed_basis->forward.end(),
        direction
    );
    if (has_inner_up) {
        std::copy(
            transformed_basis->up.begin(),
            transformed_basis->up.end(),
            up_vector
        );
    }
    if (immediate_stereo) {
        std::memcpy(world_position, eye_world_position.data(),
                    sizeof(eye_world_position));
    }
    void* const result = original(driver, context);
    if (immediate_stereo) {
        std::memcpy(world_position, original_world_position.data(),
                    sizeof(original_world_position));
    }

    std::memcpy(direction, original_direction.data(), sizeof(original_direction));
    if (has_inner_up && readable_range(up_vector, sizeof(original_up))) {
        std::memcpy(up_vector, original_up.data(), sizeof(original_up));
    }
    if (immediate_stereo) {
        ReleaseSRWLockExclusive(&driver_world_position_lock);
        driver_position_for_assembly = {driver, eye_world_position, true};
    }
    // Publish only after the engine has constructed the view from the
    // temporary camera transform, using this invocation's original identity.
    trace.applied();
    const auto pose_applied_observer = active_pose_applied_observer.load(
        std::memory_order_acquire
    );
    if (pose_applied_observer != nullptr) {
        pose_applied_observer(pose, pose_source);
    }
    pose_apply_count.fetch_add(1U, std::memory_order_relaxed);
    return result;
}

__declspec(guard(nocf)) void* __fastcall follow_camera_update_hook(
    void* const camera,
    void* const context
) noexcept {
    CameraUpdateTrace trace{camera, context, _ReturnAddress(), SupportedCameraKind::far_chase};
    const auto original = original_follow_camera_update.load(
        std::memory_order_acquire
    );
    if (original == nullptr) {
        return nullptr;
    }

    const auto index = follow_camera_index(camera);
    thread_local FollowTelemetrySample telemetry_sample{};
    const auto capture_telemetry =
        camera_writer_telemetry_enabled.load(std::memory_order_acquire) &&
        index.has_value() &&
        !follow_telemetry_complete[*index].load(std::memory_order_acquire) &&
        readable_range(camera, follow_telemetry_bytes);
    const auto capture_context = capture_telemetry &&
        readable_range(context, follow_telemetry_bytes);
    void* const caller = capture_telemetry ? _ReturnAddress() : nullptr;
    if (capture_telemetry) {
        std::memcpy(
            telemetry_sample.before_camera.data(),
            camera,
            follow_telemetry_bytes
        );
        if (capture_context) {
            std::memcpy(
                telemetry_sample.before_context.data(),
                context,
                follow_telemetry_bytes
            );
        }
    }
    CameraPoseDelta pose{};
    CameraPoseSource pose_source{};
    const auto pose_reader = active_pose_reader.load(
        std::memory_order_acquire
    );
    const auto has_pose = pose_reader != nullptr &&
        pose_reader(pose, pose_source);
    if (has_pose) trace.selected(pose, pose_source);

    std::array<double, 3> original_world_position{};
    auto input_position_applied = false;
    if (has_pose && index == far_chase_camera_index && camera != nullptr) {
        auto* const bytes = static_cast<std::byte*>(camera);
        auto* const world_position = reinterpret_cast<double*>(
            bytes + follow_world_position_offset
        );
        auto* const forward = reinterpret_cast<float*>(
            bytes + follow_forward_offset
        );
        auto* const up = reinterpret_cast<float*>(
            bytes + follow_up_offset
        );
        if (writable_range(world_position, sizeof(original_world_position)) &&
            readable_range(forward, sizeof(float) * 3U) &&
            readable_range(up, sizeof(float) * 3U)) {
            const auto basis = make_fh6_camera_basis(
                {forward[0U], forward[1U], forward[2U]},
                {up[0U], up[1U], up[2U]}
            );
            if (basis.has_value()) {
                AcquireSRWLockExclusive(&follow_position_lock);
                std::memcpy(
                    original_world_position.data(),
                    world_position,
                    sizeof(original_world_position)
                );
                const auto translated = translate_fh6_follow_world_position(
                    original_world_position,
                    *basis,
                    pose
                );
                if (translated.has_value()) {
                    std::memcpy(
                        world_position,
                        translated->data(),
                        sizeof(*translated)
                    );
                    input_position_applied = true;
                } else {
                    ReleaseSRWLockExclusive(&follow_position_lock);
                }
            }
        }
    }

    void* const result = original(camera, context);
    if (input_position_applied) {
        auto* const world_position = reinterpret_cast<double*>(
            static_cast<std::byte*>(camera) + follow_world_position_offset
        );
        std::memcpy(
            world_position,
            original_world_position.data(),
            sizeof(original_world_position)
        );
        ReleaseSRWLockExclusive(&follow_position_lock);
    }
    if (capture_telemetry) {
        observe_follow_update(
            *index,
            telemetry_sample.before_camera,
            telemetry_sample.before_context,
            capture_context,
            camera,
            context,
            result,
            caller
        );
    }
    hook_call_count.fetch_add(1U, std::memory_order_relaxed);
    const auto camera_update_ms = GetTickCount64();
    last_camera_update_ms.store(camera_update_ms, std::memory_order_release);
    current_camera_kind.store(
        SupportedCameraKind::far_chase,
        std::memory_order_release
    );
    observe_race_state();

    if (!has_pose) {
        return result;
    }
    if (!index.has_value() || context == nullptr || result != context ||
        !writable_range(
            context,
            sizeof(float) * follow_transform_float_count
        )) {
        return result;
    }
    std::array<float, follow_transform_float_count> world_to_view{};
    std::memcpy(world_to_view.data(), context, sizeof(world_to_view));
    auto output_pose = pose;
    if (input_position_applied) {
        output_pose.position_xyz = {};
        output_pose.eye_offset_m = 0.0F;
    }
    const auto transformed = apply_fh6_follow_camera_pose(
        world_to_view,
        output_pose
    );
    if (!transformed.has_value()) {
        return result;
    }
    std::memcpy(context, transformed->data(), sizeof(*transformed));
    trace.applied();
    const auto pose_applied_observer = active_pose_applied_observer.load(
        std::memory_order_acquire
    );
    if (pose_applied_observer != nullptr) {
        pose_applied_observer(pose, pose_source);
    }
    pose_apply_count.fetch_add(1U, std::memory_order_relaxed);
    return result;
}

__declspec(guard(nocf)) float __fastcall follow_camera_fov_hook(
    void* const camera
) noexcept {
    const auto original = original_follow_camera_fov.load(
        std::memory_order_acquire
    );
    if (original == nullptr) {
        return 1.0471975512F;
    }
    const auto native_fov_radians = original(camera);
    float offset_degrees{};
    const auto reader = active_far_chase_fov_offset_reader.load(
        std::memory_order_acquire
    );
    if (reader == nullptr || !reader(offset_degrees) ||
        !std::isfinite(native_fov_radians) ||
        !std::isfinite(offset_degrees)) {
        return native_fov_radians;
    }
    constexpr float degrees_to_radians = 0.01745329251994329577F;
    constexpr float minimum_fov_radians = 1.0F * degrees_to_radians;
    constexpr float maximum_fov_radians = 179.0F * degrees_to_radians;
    fov_apply_count.fetch_add(1U, std::memory_order_relaxed);
    return std::clamp(
        native_fov_radians + offset_degrees * degrees_to_radians,
        minimum_fov_radians,
        maximum_fov_radians
    );
}

[[nodiscard]] bool install_follow_hook(
    const std::size_t index,
    void* const camera,
    void** const expected_vtable
) noexcept {
    if (index >= follow_hooks.size() || camera == nullptr ||
        !readable_range(camera, sizeof(void*)) ||
        !valid_expected_vtable(expected_vtable)) {
        return false;
    }
    void* current_vtable{};
    std::memcpy(&current_vtable, camera, sizeof(current_vtable));
    if (current_vtable != expected_vtable) {
        return false;
    }
    void** clone_allocation{};
    auto* const clone = clone_vtable_address_point(
        expected_vtable,
        &clone_allocation
    );
    if (clone == nullptr) {
        return false;
    }
    const auto original = reinterpret_cast<DriverUpdateFn>(
        expected_vtable[camera_update_vtable_slot]
    );
    const auto original_fov = reinterpret_cast<FollowFovFn>(
        expected_vtable[follow_fov_vtable_slot]
    );
    if (!executable_address(reinterpret_cast<void*>(original_fov))) {
        VirtualFree(clone_allocation, 0U, MEM_RELEASE);
        return false;
    }
    const auto installed_original = original_follow_camera_update.load(
        std::memory_order_acquire
    );
    if (installed_original != nullptr && installed_original != original) {
        VirtualFree(clone_allocation, 0U, MEM_RELEASE);
        return false;
    }
    const auto installed_original_fov = original_follow_camera_fov.load(
        std::memory_order_acquire
    );
    if (installed_original_fov != nullptr &&
        installed_original_fov != original_fov) {
        VirtualFree(clone_allocation, 0U, MEM_RELEASE);
        return false;
    }
    clone[camera_update_vtable_slot] = reinterpret_cast<void*>(
        &follow_camera_update_hook
    );
    clone[follow_fov_vtable_slot] = reinterpret_cast<void*>(
        &follow_camera_fov_hook
    );
    AcquireSRWLockExclusive(&follow_telemetry_lock);
    follow_telemetry[index] = {};
    follow_telemetry_complete[index].store(false, std::memory_order_release);
    follow_hook_objects[index].store(camera, std::memory_order_release);
    ReleaseSRWLockExclusive(&follow_telemetry_lock);
    if (installed_original == nullptr) {
        original_follow_camera_update.store(original, std::memory_order_release);
    }
    if (installed_original_fov == nullptr) {
        original_follow_camera_fov.store(
            original_fov,
            std::memory_order_release
        );
    }
    const auto previous = InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID volatile*>(camera),
        clone,
        expected_vtable
    );
    if (previous != expected_vtable) {
        follow_hook_objects[index].store(nullptr, std::memory_order_release);
        if (installed_original == nullptr) {
            original_follow_camera_update.store(
                nullptr,
                std::memory_order_release
            );
        }
        if (installed_original_fov == nullptr) {
            original_follow_camera_fov.store(nullptr, std::memory_order_release);
        }
        VirtualFree(clone_allocation, 0U, MEM_RELEASE);
        return false;
    }

    AcquireSRWLockExclusive(&follow_hook_lock);
    follow_hooks[index] = {camera, expected_vtable, clone};
    ReleaseSRWLockExclusive(&follow_hook_lock);
    return true;
}

void restore_follow_vtables() noexcept {
    AcquireSRWLockExclusive(&follow_hook_lock);
    for (std::size_t index{}; index < follow_hooks.size(); ++index) {
        auto& hook = follow_hooks[index];
        if (hook.object != nullptr && hook.cloned_vtable != nullptr &&
            hook.original_vtable != nullptr &&
            readable_range(hook.object, sizeof(void*))) {
            static_cast<void>(InterlockedCompareExchangePointer(
                reinterpret_cast<PVOID volatile*>(hook.object),
                hook.original_vtable,
                hook.cloned_vtable
            ));
        }
        hook = {};
        follow_hook_objects[index].store(nullptr, std::memory_order_release);
    }
    original_follow_camera_update.store(nullptr, std::memory_order_release);
    original_follow_camera_fov.store(nullptr, std::memory_order_release);
    ReleaseSRWLockExclusive(&follow_hook_lock);
}

[[nodiscard]] bool install_driver_hook(
    void* const driver,
    void** const expected_vtable,
    const Fh6DriverProfile& profile
) noexcept {
    if (driver == nullptr || !readable_range(driver, sizeof(void*)) ||
        !valid_expected_vtable(expected_vtable)) {
        return false;
    }
    void* current_vtable{};
    std::memcpy(&current_vtable, driver, sizeof(current_vtable));
    if (current_vtable != expected_vtable) {
        return false;
    }

    void** clone_allocation{};
    auto* const clone = clone_vtable_address_point(
        expected_vtable,
        &clone_allocation
    );
    if (clone == nullptr) {
        return false;
    }
    const auto original = reinterpret_cast<DriverUpdateFn>(
        expected_vtable[camera_update_vtable_slot]
    );
    clone[camera_update_vtable_slot] = reinterpret_cast<void*>(
        &camera_update_hook
    );

    if (profile.driver_position_getter_rva != 0U) {
        constexpr std::size_t position_slot = 0x1C0U / sizeof(void*);
        const auto module_base = reinterpret_cast<std::uintptr_t>(expected_vtable) -
            profile.driver_vtable_rva;
        // The loaded profile's instruction layout was validated by the worker.
        // Check that the vtable still points to that getter before patching it.
        if (reinterpret_cast<std::uintptr_t>(expected_vtable[position_slot]) !=
                module_base + profile.driver_position_getter_rva) {
            VirtualFree(clone_allocation, 0U, MEM_RELEASE);
            return false;
        }
        original_driver_position.store(reinterpret_cast<DriverUpdateFn>(
            expected_vtable[position_slot]), std::memory_order_release);
        driver_position_consumer_return.store(
            reinterpret_cast<void*>(module_base + profile.driver_position_consumer_return_rva), std::memory_order_release);
        clone[position_slot] = reinterpret_cast<void*>(&driver_position_hook);
    }

    if (profile.package_version == L"3.498.592.0") {
        const auto module_base = reinterpret_cast<std::uintptr_t>(expected_vtable) -
            profile.driver_vtable_rva;
        auto* const effect_update = expected_vtable[camera_effect_update_vtable_slot];
        if (reinterpret_cast<std::uintptr_t>(effect_update) == module_base + driver_effect_update_rva &&
            executable_address(effect_update)) {
            original_camera_effect_update.store(
                reinterpret_cast<DriverEffectUpdateFn>(effect_update), std::memory_order_release
            );
            clone[camera_effect_update_vtable_slot] = reinterpret_cast<void*>(&driver_effect_update_hook);
        } else {
            emit("fh6 cockpit motion unavailable: unexpected effect update callback");
        }
    }

    original_vtable = expected_vtable;
    original_camera_update.store(original, std::memory_order_release);
    active_profile.store(&profile, std::memory_order_release);
    cloned_vtable.store(clone, std::memory_order_release);
    const auto previous = InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID volatile*>(driver),
        clone,
        expected_vtable
    );
    if (previous != expected_vtable) {
        cloned_vtable.store(nullptr, std::memory_order_release);
        active_profile.store(nullptr, std::memory_order_release);
        original_camera_update.store(nullptr, std::memory_order_release);
        original_driver_position.store(nullptr, std::memory_order_release);
        driver_position_consumer_return.store(nullptr, std::memory_order_release);
        original_vtable = nullptr;
        VirtualFree(clone_allocation, 0U, MEM_RELEASE);
        return false;
    }
    hooked_driver.store(driver, std::memory_order_release);
    return true;
}

void restore_driver_vtable() noexcept {
    auto* const driver = hooked_driver.exchange(
        nullptr,
        std::memory_order_acq_rel
    );
    auto* const clone = cloned_vtable.exchange(
        nullptr,
        std::memory_order_acq_rel
    );
    const auto* const profile = active_profile.load(std::memory_order_acquire);
    if (driver != nullptr && profile != nullptr) {
        auto* const bytes = static_cast<std::byte*>(driver);
        auto* const x = reinterpret_cast<float*>(
            bytes + profile->position_x_offset
        );
        auto* const y = reinterpret_cast<float*>(
            bytes + profile->position_y_offset
        );
        auto* const z = reinterpret_cast<float*>(
            bytes + profile->position_z_offset
        );
        if (readable_range(x, sizeof(float)) &&
            readable_range(y, sizeof(float)) &&
            readable_range(z, sizeof(float))) {
            release_bound_position(x, y, z);
        }
        AcquireSRWLockExclusive(&fov_binding_lock);
        release_bound_fov_locked(*profile);
        ReleaseSRWLockExclusive(&fov_binding_lock);
    }
    if (driver != nullptr && clone != nullptr && original_vtable != nullptr &&
        readable_range(driver, sizeof(void*))) {
        static_cast<void>(InterlockedCompareExchangePointer(
            reinterpret_cast<PVOID volatile*>(driver),
            original_vtable,
            clone
        ));
    }
    active_profile.store(nullptr, std::memory_order_release);
    original_camera_update.store(nullptr, std::memory_order_release);
    original_driver_position.store(nullptr, std::memory_order_release);
    driver_position_consumer_return.store(nullptr, std::memory_order_release);
    original_vtable = nullptr;
}

DWORD WINAPI driver_worker(void* const parameter) noexcept {
    const auto game_module = static_cast<HMODULE>(parameter);
    const auto worker_stop_event = stop_event.load(std::memory_order_acquire);
    if (worker_stop_event == nullptr) {
        worker_started.store(false, std::memory_order_release);
        return 0U;
    }
    struct WorkerCleanup {
        ~WorkerCleanup() {
            restore_follow_vtables();
            restore_driver_vtable();
            emit("fh6 camera vtables restored");
            active_pose_reader.store(nullptr, std::memory_order_release);
            active_fov_reader.store(nullptr, std::memory_order_release);
            active_far_chase_fov_offset_reader.store(
                nullptr,
                std::memory_order_release
            );
            active_camera_motion_reader.store(nullptr, std::memory_order_release);
            active_pose_applied_observer.store(
                nullptr,
                std::memory_order_release
            );
            race_active_flag.store(nullptr, std::memory_order_release);
            stabilized_race_state.store(-1, std::memory_order_release);
            current_camera_kind.store(
                SupportedCameraKind::unknown,
                std::memory_order_release
            );
            camera_writer_telemetry_enabled.store(
                false,
                std::memory_order_release
            );
            active_log_sink.store(nullptr, std::memory_order_release);
            active_profile_discovery_observer.store(
                nullptr,
                std::memory_order_release
            );
            const auto owned_stop_event = stop_event.exchange(
                nullptr,
                std::memory_order_acq_rel
            );
            if (owned_stop_event != nullptr) {
                CloseHandle(owned_stop_event);
            }
            worker_started.store(false, std::memory_order_release);
        }
    } cleanup;
    try {
        const auto package = current_package_full_name();
        auto game_version = package_version_from_full_name(package);
        const auto version_from_package = game_version.has_value();
        if (!game_version.has_value()) {
            game_version = module_file_version(game_module);
        }
        if (!game_version.has_value()) {
            emit(
                "fh6 profile discovery disabled: package and file versions unavailable"
            );
            publish_profile_discovery(
                Fh6ProfileDiscoveryState::faulted,
                0U,
                Fh6ProfileDiscoveryError::package_version
            );
            return 0U;
        }
        emit(
            "fh6 game version=%ls source=%s",
            game_version->c_str(),
            version_from_package ? "package" : "file"
        );
        const auto compiled_profile = fh6_driver_profile_for_package(
            *game_version
        );
        static Fh6DriverProfile selected_profile{};
        static std::wstring generated_package_version;
        bool generated_profile{};
        if (compiled_profile.has_value()) {
            selected_profile = *compiled_profile;
            publish_profile_discovery(
                Fh6ProfileDiscoveryState::compiled_profile
            );
        } else {
            const auto& layout_template = latest_fh6_driver_profile();
            const auto profile_path = default_fh6_discovered_profile_path();
            const auto discovered = load_fh6_discovered_profile(profile_path);
            const auto module_size = fh6_module_image_size(game_module);
            if (discovered.has_value() &&
                discovered->package_version == *game_version &&
                discovered->template_version ==
                    layout_template.package_version &&
                discovered->module_size == module_size) {
                // The proxy starts before the game has finished initializing
                // its image. A failed live check is not a missing saved profile.
                const auto validation_deadline = GetTickCount64() + 300000ULL;
                bool waiting_for_image{};
                while (!generated_fh6_profile_matches_image(
                    game_module, *discovered,
                    active_log_sink.load(std::memory_order_acquire))) {
                    if (!waiting_for_image) {
                        emit("fh6 saved profile found path=%ls; waiting for game image validation",
                            profile_path.c_str());
                        publish_profile_discovery(Fh6ProfileDiscoveryState::scanning_registry);
                        waiting_for_image = true;
                    }
                    if (GetTickCount64() >= validation_deadline) {
                        emit("fh6 saved profile validation timed out; profile retained, automatic setup skipped");
                        publish_profile_discovery(Fh6ProfileDiscoveryState::faulted, 0U,
                            Fh6ProfileDiscoveryError::generated_profile);
                        return 0U;
                    }
                    if (WaitForSingleObject(worker_stop_event, 5000U) != WAIT_TIMEOUT) {
                        return 0U;
                    }
                }
                generated_package_version = discovered->package_version;
                selected_profile = layout_template;
                selected_profile.package_version = generated_package_version;
                selected_profile.driver_vtable_rva =
                    discovered->driver_vtable_rva;
                selected_profile.follow_camera_vtable_rvas = {
                    discovered->follow_vtable_rva,
                    discovered->follow2_vtable_rva,
                };
                selected_profile.race_active_rva =
                    discovered->race_active_rva;
                selected_profile.driver_position_getter_rva = discovered->driver_position_getter_rva;
                selected_profile.driver_position_consumer_return_rva = discovered->driver_position_consumer_return_rva;
                selected_profile.driver_world_position_offset = discovered->driver_world_position_offset;
                generated_profile = true;
                emit(
                    "fh6 generated profile accepted version=%ls template=%ls",
                    generated_package_version.c_str(),
                    layout_template.package_version.data()
                );
                publish_profile_discovery(
                    Fh6ProfileDiscoveryState::generated_profile
                );
            } else {
                emit("fh6 saved profile unavailable or incompatible path=%ls loaded=%u moduleSize=0x%llX",
                    profile_path.c_str(), static_cast<unsigned>(discovered.has_value()),
                    static_cast<unsigned long long>(module_size));
                emit(
                    "fh6 unsupported game version=%ls; entering passive profile discovery",
                    game_version->c_str()
                );
                const auto result = discover_fh6_profile(
                    game_module,
                    *game_version,
                    layout_template,
                    worker_stop_event,
                    active_log_sink.load(std::memory_order_acquire),
                    active_profile_discovery_observer.load(
                        std::memory_order_acquire
                    )
                );
                if (!result.profile.has_value()) {
                    return 0U;
                }
                try {
                    save_fh6_discovered_profile(
                        profile_path,
                        *result.profile
                    );
                    emit(
                        "fh6 generated profile saved path=%ls; restart FH6 to activate",
                        profile_path.c_str()
                    );
                    publish_profile_discovery(
                        Fh6ProfileDiscoveryState::restart_required,
                        5U
                    );
                } catch (...) {
                    emit("fh6 generated profile persistence failed");
                    publish_profile_discovery(
                        Fh6ProfileDiscoveryState::faulted,
                        0U,
                        Fh6ProfileDiscoveryError::persistence
                    );
                }
                return 0U;
            }
        }
        if (!generated_profile && selected_profile.driver_position_getter_rva != 0U) {
            const auto stereo = discover_fh6_stereo_layout(game_module, selected_profile.driver_vtable_rva);
            if (!stereo || stereo->getter_rva != selected_profile.driver_position_getter_rva ||
                stereo->consumer_return_rva != selected_profile.driver_position_consumer_return_rva ||
                stereo->world_position_offset != selected_profile.driver_world_position_offset) {
                emit("fh6 compiled stereo layout failed validation; camera hooks disabled");
                publish_profile_discovery(Fh6ProfileDiscoveryState::faulted, 0U,
                    Fh6ProfileDiscoveryError::camera_layout);
                return 0U;
            }
        }
        auto* const expected_vtable = reinterpret_cast<void**>(
            reinterpret_cast<std::uintptr_t>(game_module) +
            selected_profile.driver_vtable_rva
        );
        std::array<void**, maximum_follow_cameras> expected_follow_vtables{};
        for (std::size_t index{}; index < expected_follow_vtables.size();
             ++index) {
            expected_follow_vtables[index] = reinterpret_cast<void**>(
                reinterpret_cast<std::uintptr_t>(game_module) +
                selected_profile.follow_camera_vtable_rvas[index]
            );
        }
        emit(
            "fh6 driver profile version=%ls vtable=%p",
            selected_profile.package_version.data(),
            static_cast<void*>(expected_vtable)
        );
        if (!valid_expected_vtable(expected_vtable)) {
            emit(
                "fh6 driver hook disabled: expected vtable failed validation"
            );
            if (generated_profile) {
                publish_profile_discovery(
                    Fh6ProfileDiscoveryState::faulted,
                    0U,
                    Fh6ProfileDiscoveryError::generated_profile
                );
            }
            return 0U;
        }
        const auto follow0_valid = valid_expected_vtable(
            expected_follow_vtables[0U]
        );
        const auto follow_vtables_valid = follow0_valid &&
            valid_expected_vtable(
                expected_follow_vtables[far_chase_camera_index]
            ) && expected_follow_vtables[0U][camera_update_vtable_slot] ==
                expected_follow_vtables[far_chase_camera_index]
                    [camera_update_vtable_slot];
        emit(
            "fh6 follow camera vtables=%p,%p valid=%u",
            static_cast<void*>(expected_follow_vtables[0U]),
            static_cast<void*>(expected_follow_vtables[1U]),
            static_cast<unsigned>(follow_vtables_valid)
        );
        if (generated_profile && !follow_vtables_valid) {
            emit(
                "fh6 generated profile rejected: follow vtables failed validation"
            );
            publish_profile_discovery(
                Fh6ProfileDiscoveryState::faulted,
                0U,
                Fh6ProfileDiscoveryError::generated_profile
            );
            return 0U;
        }
        const auto* const race_flag = reinterpret_cast<const std::uint8_t*>(
            reinterpret_cast<std::uintptr_t>(game_module) +
            selected_profile.race_active_rva
        );
        std::uint8_t initial_race{};
        if (selected_profile.race_active_rva == 0U ||
            !read_byte(race_flag, initial_race)) {
            emit(
                "fh6 driver hook disabled: race-active binding failed validation"
            );
            if (generated_profile) {
                publish_profile_discovery(
                    Fh6ProfileDiscoveryState::faulted,
                    0U,
                    Fh6ProfileDiscoveryError::generated_profile
                );
            }
            return 0U;
        }
        race_active_flag.store(race_flag, std::memory_order_release);
        emit(
            "fh6 race-active binding=%p initial=%u",
            static_cast<const void*>(race_flag),
            static_cast<unsigned>(initial_race)
        );

        if (WaitForSingleObject(worker_stop_event, 30000U) != WAIT_TIMEOUT) {
            return 0U;
        }
        std::uint64_t previous_calls{};
        std::uint64_t previous_applies{};
        std::uint64_t previous_fov_applies{};
        while (WaitForSingleObject(worker_stop_event, 0U) == WAIT_TIMEOUT) {
            auto* const current = hooked_driver.load(
                std::memory_order_acquire
            );
            if (current == nullptr) {
                const auto candidates = scan_driver_candidates(
                    expected_vtable
                );
                auto* const selected = select_driver_candidate(
                    candidates,
                    selected_profile
                );
                if (selected != nullptr) {
                    emit(
                        "fh6 driver scan found=%zu selected=%p",
                        candidates.size(),
                        selected
                    );
                    if (install_driver_hook(
                            selected,
                            expected_vtable,
                            selected_profile
                        )) {
                        emit(
                            "fh6 driver vtable hook installed object=%p slot=%zu",
                            selected,
                            camera_update_vtable_slot
                        );
                    } else {
                        emit("fh6 driver vtable swap failed; retrying");
                    }
                }
            } else if (selected_profile.camera_select_flag_offset != 0U) {
                std::uint8_t selection_flag{};
                const auto flag_address = static_cast<const std::byte*>(
                    current
                ) + selected_profile.camera_select_flag_offset;
                if (!read_byte(flag_address, selection_flag) ||
                    selection_flag != 0U) {
                    emit(
                        "fh6 driver object replaced/inactive object=%p flag=%u; restoring and rescanning",
                        current,
                        static_cast<unsigned>(selection_flag)
                    );
                    restore_driver_vtable();
                }
            }

            if (follow_vtables_valid) {
                bool needs_follow_scan{};
                AcquireSRWLockShared(&follow_hook_lock);
                needs_follow_scan =
                    follow_hooks[far_chase_camera_index].object == nullptr;
                ReleaseSRWLockShared(&follow_hook_lock);
                if (needs_follow_scan) {
                    const auto candidates = scan_follow_candidates(
                        expected_follow_vtables,
                        selected_profile.follow_camera_transform_offset
                    );
                    for (std::size_t index = far_chase_camera_index;
                         index <= far_chase_camera_index; ++index) {
                        bool already_installed{};
                        AcquireSRWLockShared(&follow_hook_lock);
                        already_installed =
                            follow_hooks[index].object != nullptr;
                        ReleaseSRWLockShared(&follow_hook_lock);
                        if (!already_installed && candidates[index] != nullptr) {
                            if (install_follow_hook(
                                    index,
                                    candidates[index],
                                    expected_follow_vtables[index]
                                )) {
                                emit(
                                    "fh6 follow camera hook installed index=%zu object=%p slot=%zu",
                                    index,
                                    candidates[index],
                                    camera_update_vtable_slot
                                );
                            } else {
                                emit(
                                    "fh6 follow camera vtable swap failed index=%zu",
                                    index
                                );
                            }
                        }
                    }
                }
            }

            const auto calls = hook_call_count.load(std::memory_order_relaxed);
            const auto applies = pose_apply_count.load(
                std::memory_order_relaxed
            );
            const auto fov_applies = fov_apply_count.load(
                std::memory_order_relaxed
            );
            if (calls != previous_calls || applies != previous_applies ||
                fov_applies != previous_fov_applies) {
                emit(
                    "fh6 camera hook activity calls=%llu poseApplied=%llu fovApplied=%llu",
                    static_cast<unsigned long long>(calls),
                    static_cast<unsigned long long>(applies),
                    static_cast<unsigned long long>(fov_applies)
                );
                previous_calls = calls;
                previous_applies = applies;
                previous_fov_applies = fov_applies;
            }
            if (WaitForSingleObject(worker_stop_event, 2000U) !=
                WAIT_TIMEOUT) {
                break;
            }
        }
    } catch (...) {
        emit("fh6 driver worker faulted; hook not installed");
    }
    return 0U;
}

}  // namespace

bool start_driver_hook(
    const HMODULE game_module,
    const PoseReader pose_reader,
    const VerticalFovReader fov_reader,
    const FarChaseFovOffsetReader far_chase_fov_offset_reader,
    const CameraMotionReader camera_motion_reader,
    const PoseAppliedObserver pose_applied_observer,
    const LogSink log_sink,
    const ProfileDiscoveryObserver profile_discovery_observer,
    const bool camera_writer_telemetry
) noexcept {
    if (game_module == nullptr || pose_reader == nullptr || fov_reader == nullptr ||
        far_chase_fov_offset_reader == nullptr || camera_motion_reader == nullptr ||
        pose_applied_observer == nullptr || log_sink == nullptr ||
        profile_discovery_observer == nullptr ||
        worker_started.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }
    last_camera_update_ms.store(0U, std::memory_order_release);
    current_camera_kind.store(
        SupportedCameraKind::unknown,
        std::memory_order_release
    );
    active_pose_reader.store(pose_reader, std::memory_order_release);
    active_fov_reader.store(fov_reader, std::memory_order_release);
    active_far_chase_fov_offset_reader.store(
        far_chase_fov_offset_reader,
        std::memory_order_release
    );
    active_camera_motion_reader.store(camera_motion_reader, std::memory_order_release);
    active_pose_applied_observer.store(
        pose_applied_observer,
        std::memory_order_release
    );
    active_log_sink.store(log_sink, std::memory_order_release);
    active_profile_discovery_observer.store(
        profile_discovery_observer,
        std::memory_order_release
    );
    camera_writer_telemetry_enabled.store(
        camera_writer_telemetry,
        std::memory_order_release
    );
    emit(
        "fh6 camera writer telemetry %s",
        camera_writer_telemetry ? "enabled" : "disabled"
    );
    const auto created_stop_event = CreateEventW(
        nullptr,
        TRUE,
        FALSE,
        nullptr
    );
    if (created_stop_event == nullptr) {
        active_camera_motion_reader.store(nullptr, std::memory_order_release);
        active_pose_reader.store(nullptr, std::memory_order_release);
        active_fov_reader.store(nullptr, std::memory_order_release);
        active_far_chase_fov_offset_reader.store(
            nullptr,
            std::memory_order_release
        );
        active_pose_applied_observer.store(
            nullptr,
            std::memory_order_release
        );
        active_log_sink.store(nullptr, std::memory_order_release);
        active_profile_discovery_observer.store(
            nullptr,
            std::memory_order_release
        );
        camera_writer_telemetry_enabled.store(false, std::memory_order_release);
        worker_started.store(false, std::memory_order_release);
        return false;
    }
    stop_event.store(created_stop_event, std::memory_order_release);
    const auto created_worker = CreateThread(
        nullptr,
        0U,
        &driver_worker,
        game_module,
        0U,
        nullptr
    );
    if (created_worker == nullptr) {
        active_camera_motion_reader.store(nullptr, std::memory_order_release);
        stop_event.store(nullptr, std::memory_order_release);
        CloseHandle(created_stop_event);
        active_pose_reader.store(nullptr, std::memory_order_release);
        active_fov_reader.store(nullptr, std::memory_order_release);
        active_far_chase_fov_offset_reader.store(
            nullptr,
            std::memory_order_release
        );
        active_pose_applied_observer.store(
            nullptr,
            std::memory_order_release
        );
        active_log_sink.store(nullptr, std::memory_order_release);
        active_profile_discovery_observer.store(
            nullptr,
            std::memory_order_release
        );
        camera_writer_telemetry_enabled.store(false, std::memory_order_release);
        worker_started.store(false, std::memory_order_release);
        return false;
    }
    CloseHandle(created_worker);
    return true;
}

void stop_driver_hook() noexcept {
    const auto event = stop_event.load(std::memory_order_acquire);
    if (event != nullptr) {
        SetEvent(event);
    }
    restore_follow_vtables();
    restore_driver_vtable();
}

std::uint64_t last_camera_update_milliseconds() noexcept {
    return last_camera_update_ms.load(std::memory_order_acquire);
}

SupportedCameraKind active_camera_kind() noexcept {
    return current_camera_kind.load(std::memory_order_acquire);
}

bool race_state_known() noexcept {
    return stabilized_race_state.load(std::memory_order_acquire) >= 0;
}

bool race_active() noexcept {
    return stabilized_race_state.load(std::memory_order_acquire) > 0;
}

}  // namespace xrfb::fh6

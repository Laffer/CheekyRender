#include "xrfb/camera_transform.hpp"
#include "xrfb/control_protocol.hpp"
#include "xrfb/fh6_driver_profile.hpp"
#include "xrfb/frame_transport_protocol.hpp"
#include "xrfb/matrix_telemetry.hpp"
#include "xrfb/packed_camera.hpp"
#include "xrfb/reprojection.hpp"
#include "xrfb/runtime_settings.hpp"

#include "fh6_driver_hook.hpp"
#include "fh6_car_lod.hpp"
#include "fh6_time_control.hpp"
#include "fh6_weather_probe.hpp"
#include "dlss_nr_interop.hpp"
#include "afw_bridge.hpp"
#include "afr_fg_guides.hpp"
#include "afr_dlss_fg.hpp"
#include "foveated_output.hpp"
#include "hud_layer.hpp"
#include "gpu_crash_diagnostics.hpp"
#include "native_shadow_capture.hpp"
#include "fh6_packed_motion.hpp"
#include "afw_history.hpp"
#include "d3d12_command_owner.hpp"

#include <Windows.h>
#include <intrin.h>
#include <appmodel.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

extern "C" {

extern FARPROC g_real_ApplyCompatResolutionQuirking;
extern FARPROC g_real_CompatString;
extern FARPROC g_real_CompatValue;
extern FARPROC g_real_DXGID3D10CreateDevice;
extern FARPROC g_real_DXGID3D10CreateLayeredDevice;
extern FARPROC g_real_DXGID3D10GetLayeredDeviceSize;
extern FARPROC g_real_DXGID3D10RegisterLayers;
extern FARPROC g_real_DXGIDeclareAdapterRemovalSupport;
extern FARPROC g_real_DXGIDisableVBlankVirtualization;
extern FARPROC g_real_DXGIDumpJournal;
extern FARPROC g_real_DXGIGetDebugInterface1;
extern FARPROC g_real_DXGIReportAdapterConfiguration;
extern FARPROC g_real_PIXBeginCapture;
extern FARPROC g_real_PIXEndCapture;
extern FARPROC g_real_PIXGetCaptureState;
extern FARPROC g_real_SetAppCompatStringPointer;
extern FARPROC g_real_UpdateHMDEmulationStatus;

}

namespace {

HMODULE proxy_module{};
HMODULE real_dxgi{};
HMODULE reshade_module{};
INIT_ONCE real_dxgi_once = INIT_ONCE_STATIC_INIT;
SRWLOCK log_lock = SRWLOCK_INIT;
std::atomic<std::uint64_t> next_swapchain_id{1U};
std::atomic<std::uint64_t> d3d12_submission_count{};
// FG queue diagnostics only. The submission probe also observes CheekyRender
// command lists, so the sample is labelled "non-FG" rather than "game-only".
std::atomic<ID3D12CommandQueue*> fg_diag_tracked_queue{};
std::atomic<std::uint64_t> fg_diag_nonfg_submissions{};
std::atomic<std::uint64_t> fg_diag_last_nonfg_qpc{};
thread_local bool fg_diag_submitting_fg{};
SRWLOCK d3d12_probe_lock = SRWLOCK_INIT;
SRWLOCK upload_mapping_write_lock = SRWLOCK_INIT;
std::atomic<SIZE_T> deferred_appcompat_value{};
std::atomic<const char*> deferred_appcompat_string{};
std::atomic<bool> deferred_appcompat_pending{};

#if XRFB_DIAGNOSTIC_SKIP_D3D12_IAT_PROBE
// Keep the startup diagnostic limited to Kernel32 operations and fixed
// buffers so it can also record checkpoints while the loader lock is held.
void write_startup_diagnostic_marker(const char* const marker) noexcept {
    std::array<wchar_t, 32768> path{};
    const auto length = GetModuleFileNameW(
        proxy_module,
        path.data(),
        static_cast<DWORD>(path.size())
    );
    if (length == 0U || length >= path.size()) {
        return;
    }
    auto separator = length;
    while (separator != 0U &&
           path[separator - 1U] != L'\\' &&
           path[separator - 1U] != L'/') {
        --separator;
    }
    constexpr wchar_t filename[] =
        L"cheekyrender-dllmain-diagnostic.log";
    if (separator + std::size(filename) > path.size()) {
        return;
    }
    std::copy(
        std::begin(filename),
        std::end(filename),
        path.begin() + separator
    );
    const auto file = CreateFileW(
        path.data(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    std::array<char, 1792> line{};
    std::size_t used{};
    const auto append_text = [&line, &used](const char* text) noexcept {
        while (*text != '\0' && used + 1U < line.size()) {
            line[used++] = *text++;
        }
    };
    const auto append_unsigned = [&line, &used](DWORD value) noexcept {
        std::array<char, 16> digits{};
        std::size_t count{};
        do {
            digits[count++] = static_cast<char>('0' + value % 10U);
            value /= 10U;
        } while (value != 0U && count < digits.size());
        while (count != 0U && used + 1U < line.size()) {
            line[used++] = digits[--count];
        }
    };
    append_text("[pid=");
    append_unsigned(GetCurrentProcessId());
    append_text(" tid=");
    append_unsigned(GetCurrentThreadId());
    append_text("] ");
    append_text(marker);
    if (used + 2U <= line.size()) {
        line[used++] = '\r';
        line[used++] = '\n';
    }
    DWORD written{};
    WriteFile(file, line.data(), static_cast<DWORD>(used), &written, nullptr);
    CloseHandle(file);
}
#else
void write_startup_diagnostic_marker(const char*) noexcept {}
#endif

struct UploadMapping {
    std::byte* cpu{};
    D3D12_GPU_VIRTUAL_ADDRESS gpu{};
    std::uint64_t bytes{};
};

constexpr std::size_t maximum_upload_mappings = 2048U;
std::array<UploadMapping, maximum_upload_mappings> upload_mappings{};
std::atomic<std::size_t> upload_mapping_count{};
std::atomic<std::uint64_t> root_cbv_count{};
std::atomic<std::uint64_t> projection_cbv_count{};
std::atomic<std::uint64_t> camera_redirect_count{};
std::atomic<std::uint32_t> active_render_width{};
std::atomic<std::uint32_t> active_render_height{};

[[nodiscard]] constexpr DXGI_FORMAT transport_resource_format(
    const DXGI_FORMAT source_format
) noexcept {
    switch (source_format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    default:
        return source_format;
    }
}

SRWLOCK tracking_mapping_lock = SRWLOCK_INIT;
std::atomic<xrfb::ControlBlockV1*> tracking_control_block{};
HANDLE tracking_mapping{};
std::atomic<std::uint64_t> tracking_open_attempt_ms{};
std::atomic<std::uint64_t> tracking_heartbeat{};
std::atomic<std::uint64_t> tracking_heartbeat_ms{};
std::atomic<bool> vr_runtime_active{};
std::atomic<bool> camera_transform_active{};
std::atomic<bool> camera_state_classified{};
std::atomic<std::uint64_t> host_signal_check_ms{};
std::atomic<bool> game_ever_driven{};
std::atomic<bool> game_was_driving{};
std::atomic<std::uint64_t> nondriving_started_ms{};

constexpr std::uint64_t camera_shadow_bytes = 64ULL * 1024ULL * 1024ULL;
constexpr std::uint64_t camera_shadow_slot_bytes = 512ULL;
constexpr std::size_t packed_camera_from_projection = 0x158U;
SRWLOCK camera_shadow_lock = SRWLOCK_INIT;
std::atomic<std::byte*> camera_shadow_cpu{};
std::atomic<D3D12_GPU_VIRTUAL_ADDRESS> camera_shadow_gpu{};
std::atomic<std::uint64_t> camera_shadow_next_offset{};
ID3D12Resource* camera_shadow_resource{};
bool camera_shadow_failed{};
std::atomic<std::uint64_t> camera_tracking_refresh_count{};
std::atomic<std::uint64_t> camera_binding_clear_count{};
std::atomic<std::uint64_t> camera_refresh_qpc_ticks{};
std::atomic<std::uint64_t> camera_profile_samples{};
std::atomic<std::uint64_t> camera_profile_interval_samples{};
std::atomic<std::uint64_t> camera_profile_total_ticks{};
std::atomic<std::uint64_t> camera_profile_input_ticks{};
std::atomic<std::uint64_t> camera_profile_lock_wait_ticks{};
std::atomic<std::uint64_t> camera_profile_copy_ticks{};
std::atomic<std::uint64_t> camera_profile_validate_ticks{};
std::atomic<std::uint64_t> camera_profile_transform_ticks{};
std::atomic<std::uint64_t> camera_profile_bindings{};
std::atomic<std::uint64_t> camera_profile_transformed{};
std::atomic<std::uint32_t> fh6_profile_discovery_state{};
std::atomic<std::uint32_t> fh6_profile_discovery_progress{};
std::atomic<std::uint32_t> fh6_profile_discovery_error{};
std::atomic<std::uint64_t> camera_identity_sequence{};
std::atomic<std::uint32_t> camera_identity_eye{
    static_cast<std::uint32_t>(xrfb::FrameEye::mono)
};
std::atomic<float> camera_identity_eye_offset_m{};
std::atomic<std::uint64_t> camera_identity_render_id{};
std::atomic<std::uint64_t> camera_identity_refresh_qpc{};
std::atomic<std::uint32_t> camera_identity_transformed_bindings{};
std::atomic<std::uint32_t> camera_identity_flags{};
std::atomic<std::uint64_t> driver_camera_identity_sequence{};
std::atomic<std::uint32_t> driver_camera_identity_eye{
    static_cast<std::uint32_t>(xrfb::FrameEye::mono)
};
std::atomic<float> driver_camera_identity_eye_offset_m{};
std::atomic<std::uint64_t> driver_camera_identity_render_id{};
std::atomic<std::uint64_t> driver_camera_identity_refresh_qpc{};
std::atomic<std::uint32_t> driver_camera_identity_flags{};
std::array<std::atomic<float>, 4>
    driver_camera_identity_render_orientation{};
std::array<std::atomic<float>, 4>
    driver_camera_identity_full_reprojection_orientation{};
SRWLOCK driver_reprojection_history_lock = SRWLOCK_INIT;
xrfb::ReprojectionPoseHistory driver_reprojection_history{};

using CameraPoseSource = xrfb::fh6::CameraPoseSource;

struct CameraIdentitySnapshot {
    std::uint64_t sequence{};
    xrfb::FrameEye eye{xrfb::FrameEye::mono};
    float eye_offset_m{};
    std::uint64_t render_id{};
    std::uint64_t refresh_qpc{};
    std::uint32_t transformed_bindings{};
    std::uint32_t flags{};
    std::array<float, 4> render_orientation_xyzw{0.0F, 0.0F, 0.0F, 1.0F};
    std::array<float, 4> full_reprojection_orientation_xyzw{
        0.0F, 0.0F, 0.0F, 1.0F
    };
};

// One latched camera per simulation token, retained until its image reaches
// Present. This ring stores metadata only; it does not queue display frames.
// Once token ownership is active, a missing record must not use the latest
// camera: that camera may already belong to a later simulation frame.
struct SimulationCameraRecord {
    bool present{};
    CameraPoseSource source{};
    xrfb::CameraPoseDelta pose{};
    CameraIdentitySnapshot applied_identity{};
};

SRWLOCK simulation_camera_lock = SRWLOCK_INIT;
std::array<SimulationCameraRecord, 128> simulation_cameras{};
std::atomic<bool> simulation_camera_authority_active{};
std::uint32_t newest_camera_token{};
std::uint64_t newest_camera_render_id{};

std::atomic<std::uint64_t> minimize_attempt_ms{};
std::atomic<std::uint64_t> limiter_host_heartbeat{};
std::atomic<std::uint64_t> limiter_heartbeat_ms{};
SRWLOCK direct_camera_test_lock = SRWLOCK_INIT;
std::uintptr_t direct_camera_test_address{};
std::array<float, 12> direct_camera_test_original{};
std::array<float, 12> direct_camera_test_last{};
std::optional<xrfb::PackedCameraRecord> direct_camera_test_baseline;
bool direct_camera_test_written{};
std::atomic<std::uint64_t> direct_camera_test_write_count{};

struct CameraShadowBinding {
    const std::byte* original_cpu{};
    std::byte* shadow_cpu{};
    D3D12_GPU_VIRTUAL_ADDRESS original_gpu{};
    D3D12_GPU_VIRTUAL_ADDRESS shadow_gpu{};
    std::size_t available{};
    std::size_t projection_offset{};
};

struct CommandListCameraState {
    ID3D12CommandList* command_list{};
    std::vector<CameraShadowBinding> bindings;
    bool submitted{};
};

constexpr std::size_t maximum_camera_command_lists = 256U;
SRWLOCK camera_binding_lock = SRWLOCK_INIT;
std::array<
    CommandListCameraState,
    maximum_camera_command_lists
> camera_command_lists{};
std::size_t camera_command_list_count{};
// Command-list identities never change after their state slot is published.
// Keep a lock-free snapshot of those identities so the ExecuteCommandLists
// hook can reject the overwhelmingly common non-camera submission without
// reading tracking state or taking camera_binding_lock.
std::array<
    std::atomic<ID3D12CommandList*>,
    maximum_camera_command_lists
> camera_command_list_keys{};
std::atomic<std::size_t> camera_command_list_key_count{};

using ExecuteCommandListsFn = void(STDMETHODCALLTYPE*)(
    ID3D12CommandQueue*,
    UINT,
    ID3D12CommandList* const*
);

ExecuteCommandListsFn real_execute_command_lists{};
void** probed_command_queue_vtable{};

using SetGraphicsRootConstantBufferViewFn = void(STDMETHODCALLTYPE*)(
    ID3D12GraphicsCommandList*,
    UINT,
    D3D12_GPU_VIRTUAL_ADDRESS
);
using DrawInstancedFn = void(STDMETHODCALLTYPE*)(
    ID3D12GraphicsCommandList*,
    UINT,
    UINT,
    UINT,
    UINT
);
using DrawIndexedInstancedFn = void(STDMETHODCALLTYPE*)(
    ID3D12GraphicsCommandList*,
    UINT,
    UINT,
    UINT,
    INT,
    UINT
);
using OmSetRenderTargetsFn = void(STDMETHODCALLTYPE*)(
    ID3D12GraphicsCommandList*,
    UINT,
    const D3D12_CPU_DESCRIPTOR_HANDLE*,
    BOOL,
    const D3D12_CPU_DESCRIPTOR_HANDLE*
);
using ExecuteIndirectFn = void(STDMETHODCALLTYPE*)(
    ID3D12GraphicsCommandList*,
    ID3D12CommandSignature*,
    UINT,
    ID3D12Resource*,
    UINT64,
    ID3D12Resource*,
    UINT64
);
using DiagnosticResetFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
using RsSetViewportsFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*);
struct GraphicsCommandListProbe {
    void** vtable{};
    SetGraphicsRootConstantBufferViewFn original_root_cbv{};
    DrawInstancedFn original_draw_instanced{};
    DrawIndexedInstancedFn original_draw_indexed_instanced{};
    OmSetRenderTargetsFn original_om_set_render_targets{};
    ExecuteIndirectFn original_execute_indirect{};
    RsSetViewportsFn original_viewports{};
    DiagnosticResetFn original_diagnostic_reset{};
    std::array<void*,81> shadow_originals{}; // Extra slots, owned by this installer
};

// NVIDIA can replace the shared table with one embedded in each command list.
// Retain immutable forwarding records for those tables as well as the shared
// runtime tables; published records must never be edited under a reader.
constexpr std::size_t maximum_graphics_command_list_probes = 2048U;
std::array<
    GraphicsCommandListProbe,
    maximum_graphics_command_list_probes
> graphics_command_list_probes{};
std::atomic<std::size_t> graphics_command_list_probe_count{};
constexpr std::size_t command_probe_bucket_count=8192U;
std::array<std::atomic<std::size_t>,command_probe_bucket_count> command_probe_buckets{};
SetGraphicsRootConstantBufferViewFn fallback_root_cbv{};
DrawInstancedFn fallback_draw_instanced{};
DrawIndexedInstancedFn fallback_draw_indexed_instanced{};
OmSetRenderTargetsFn fallback_om_set_render_targets{};
ExecuteIndirectFn fallback_execute_indirect{};
RsSetViewportsFn fallback_viewports{};
DiagnosticResetFn fallback_diagnostic_reset{};
std::array<void*,81> shadow_fallback_originals{};

enum class VrsDecision : unsigned { accepted, missing_targets, unknown_descriptors, samples, flags, size, no_om, count };
struct VrsDiagnosticSample {
    UINT color_width{}, color_height{}, depth_width{}, depth_height{}, color_samples{}, depth_samples{};
    UINT viewport_count{};
    D3D12_VIEWPORT viewport{};
};
constexpr auto vrs_decision_count = static_cast<unsigned>(VrsDecision::count);
std::array<std::atomic<std::uint64_t>, vrs_decision_count> vrs_pass_counts{}, vrs_draw_counts{};
std::atomic<std::uint64_t> vrs_masked_direct{}, vrs_masked_indirect{}, vrs_missing_mask{}, vrs_untracked_draws{}, vrs_registry_overflows{};
SRWLOCK vrs_diagnostic_lock = SRWLOCK_INIT;
std::array<VrsDiagnosticSample, vrs_decision_count> vrs_diagnostic_samples{};
std::array<std::atomic<bool>, vrs_decision_count> vrs_sample_ready{};
std::atomic<std::uint64_t> vrs_summary_ms{};

struct VrsCommandListEntry {
    std::atomic<ID3D12GraphicsCommandList*> command_list{};
    ID3D12GraphicsCommandList5* command_list5{};
    std::atomic<const GraphicsCommandListProbe*> forwarding_probe{};
    // Written only by the thread recording this command list.
    VrsDecision diagnostic_decision{VrsDecision::no_om};
    VrsDiagnosticSample diagnostic{};
    std::atomic<ID3D12Resource*> bound_mask{};
    std::atomic<bool> recorded_vrs{};
    std::atomic<bool> pass_eligible{};
    std::atomic<std::uint32_t> target_width{};
    std::atomic<std::uint32_t> target_height{};
};

constexpr std::size_t maximum_vrs_command_lists = 1024U;
SRWLOCK vrs_command_list_lock = SRWLOCK_INIT;
std::array<VrsCommandListEntry, maximum_vrs_command_lists>
    vrs_command_lists{};
constexpr std::size_t vrs_lookup_capacity=4096U;
std::array<std::atomic<std::size_t>,vrs_lookup_capacity> vrs_command_list_lookup{};
std::atomic<std::size_t> vrs_command_list_count{};
std::atomic<std::uint64_t> vrs_last_submission_ms{};

struct RtvRecord {
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t sample_count{};
    D3D12_RESOURCE_FLAGS flags{};
    ID3D12Resource* resource{};  // identity only; never dereferenced
};

SRWLOCK rtv_record_lock = SRWLOCK_INIT;
std::unordered_map<SIZE_T, RtvRecord> rtv_records;
SRWLOCK dsv_record_lock = SRWLOCK_INIT;
std::unordered_map<SIZE_T, RtvRecord> dsv_records;

struct GameVrsMask {
    std::uint32_t target_width{};
    std::uint32_t target_height{};
    std::uint32_t image_width{};
    std::uint32_t image_height{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    std::uint64_t upload_bytes{};
    Microsoft::WRL::ComPtr<ID3D12Resource> image;
    Microsoft::WRL::ComPtr<ID3D12Resource> upload;
    bool ready{};
};

struct GameVrsShape {
    float width{0.40F}, height{0.40F}, roundness{1.0F}, middle_offset{};
    float height_offset{};
    bool operator==(const GameVrsShape&) const = default;
};

struct GameVrsRuntime {
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> command_list;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    HANDLE completion_event{};
    std::array<GameVrsMask, 8> masks{};
    std::size_t mask_count{};
    std::uint64_t fence_value{};
    std::uint32_t tile_size{};
    bool additional_rates{};
    bool initialized{};
    bool supported{};
    bool applied_enabled{};
    GameVrsShape applied_shape{};
};

SRWLOCK game_vrs_lock = SRWLOCK_INIT;
GameVrsRuntime game_vrs;
std::atomic<bool> game_vrs_runtime_enabled{};
std::atomic<std::uint32_t> game_vrs_tier{};

using CreateCommandListFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device*,
    UINT,
    D3D12_COMMAND_LIST_TYPE,
    ID3D12CommandAllocator*,
    ID3D12PipelineState*,
    REFIID,
    void**
);
using CreateCommandList1Fn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device4*,
    UINT,
    D3D12_COMMAND_LIST_TYPE,
    D3D12_COMMAND_LIST_FLAGS,
    REFIID,
    void**
);

CreateCommandListFn real_create_command_list{};
CreateCommandList1Fn real_create_command_list1{};

using CreateCommittedResourceFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device*,
    const D3D12_HEAP_PROPERTIES*,
    D3D12_HEAP_FLAGS,
    const D3D12_RESOURCE_DESC*,
    D3D12_RESOURCE_STATES,
    const D3D12_CLEAR_VALUE*,
    REFIID,
    void**
);
using CreatePlacedResourceFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device*,
    ID3D12Heap*,
    UINT64,
    const D3D12_RESOURCE_DESC*,
    D3D12_RESOURCE_STATES,
    const D3D12_CLEAR_VALUE*,
    REFIID,
    void**
);

CreateCommittedResourceFn real_create_committed_resource{};
CreatePlacedResourceFn real_create_placed_resource{};
using CreateRenderTargetViewFn = void(STDMETHODCALLTYPE*)(
    ID3D12Device*,
    ID3D12Resource*,
    const D3D12_RENDER_TARGET_VIEW_DESC*,
    D3D12_CPU_DESCRIPTOR_HANDLE
);
CreateRenderTargetViewFn real_create_render_target_view{};
using CopyDescriptorsFn = void(STDMETHODCALLTYPE*)(
    ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*,
    UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE);
using CopyDescriptorsSimpleFn = void(STDMETHODCALLTYPE*)(
    ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
    D3D12_DESCRIPTOR_HEAP_TYPE);
CopyDescriptorsFn real_copy_descriptors{};
CopyDescriptorsSimpleFn real_copy_descriptors_simple{};
using CreateDepthStencilViewFn = void(STDMETHODCALLTYPE*)(
    ID3D12Device*,
    ID3D12Resource*,
    const D3D12_DEPTH_STENCIL_VIEW_DESC*,
    D3D12_CPU_DESCRIPTOR_HANDLE
);
CreateDepthStencilViewFn real_create_depth_stencil_view{};
void** probed_device_vtable{};

using CreateCommittedResource1Fn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device4*,
    const D3D12_HEAP_PROPERTIES*,
    D3D12_HEAP_FLAGS,
    const D3D12_RESOURCE_DESC*,
    D3D12_RESOURCE_STATES,
    const D3D12_CLEAR_VALUE*,
    ID3D12ProtectedResourceSession*,
    REFIID,
    void**
);
using CreateCommittedResource2Fn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device8*,
    const D3D12_HEAP_PROPERTIES*,
    D3D12_HEAP_FLAGS,
    const D3D12_RESOURCE_DESC1*,
    D3D12_RESOURCE_STATES,
    const D3D12_CLEAR_VALUE*,
    ID3D12ProtectedResourceSession*,
    REFIID,
    void**
);
using CreatePlacedResource1Fn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device8*,
    ID3D12Heap*,
    UINT64,
    const D3D12_RESOURCE_DESC1*,
    D3D12_RESOURCE_STATES,
    const D3D12_CLEAR_VALUE*,
    REFIID,
    void**
);
using CreateCommittedResource3Fn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device10*,
    const D3D12_HEAP_PROPERTIES*,
    D3D12_HEAP_FLAGS,
    const D3D12_RESOURCE_DESC1*,
    D3D12_BARRIER_LAYOUT,
    const D3D12_CLEAR_VALUE*,
    ID3D12ProtectedResourceSession*,
    UINT32,
    const DXGI_FORMAT*,
    REFIID,
    void**
);
using CreatePlacedResource2Fn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device10*,
    ID3D12Heap*,
    UINT64,
    const D3D12_RESOURCE_DESC1*,
    D3D12_BARRIER_LAYOUT,
    const D3D12_CLEAR_VALUE*,
    UINT32,
    const DXGI_FORMAT*,
    REFIID,
    void**
);

CreateCommittedResource1Fn real_create_committed_resource1{};
CreateCommittedResource2Fn real_create_committed_resource2{};
CreatePlacedResource1Fn real_create_placed_resource1{};
CreateCommittedResource3Fn real_create_committed_resource3{};
CreatePlacedResource2Fn real_create_placed_resource2{};
void** probed_device10_vtable{};

using D3D12CreateDeviceFn = HRESULT(WINAPI*)(
    IUnknown*,
    D3D_FEATURE_LEVEL,
    REFIID,
    void**
);

D3D12CreateDeviceFn real_d3d12_create_device{};
bool d3d12_create_device_iat_installed{};
void log_message(const char* format, ...) noexcept;
void log_essential_message(const char* format, ...) noexcept;

void install_d3d12_resource_probe(ID3D12Device* device) noexcept;
void install_d3d12_graphics_command_list_probe(
    ID3D12GraphicsCommandList* command_list,
    const GraphicsCommandListProbe* inherited = nullptr
) noexcept;
void refresh_d3d12_graphics_command_list_probe(ID3D12GraphicsCommandList*,const GraphicsCommandListProbe*) noexcept;

HRESULT WINAPI probe_d3d12_create_device(
    IUnknown* const adapter,
    const D3D_FEATURE_LEVEL minimum_feature_level,
    REFIID interface_id,
    void** const device
) {
    const auto create = real_d3d12_create_device;
    if (create == nullptr) {
        return E_UNEXPECTED;
    }
    xrfb::gpu_crash::prepare([](const char* message) { log_message("%s",message); });
    const auto result = create(
        adapter,
        minimum_feature_level,
        interface_id,
        device
    );
    if (SUCCEEDED(result) && device != nullptr && *device != nullptr) {
        auto* const unknown = static_cast<IUnknown*>(*device);
        ID3D12Device* base_device{};
        if (SUCCEEDED(unknown->QueryInterface(
                __uuidof(ID3D12Device),
                reinterpret_cast<void**>(&base_device)
            ))) {
            install_d3d12_resource_probe(base_device);
            base_device->Release();
        }
    }
    return result;
}

[[nodiscard]] bool install_d3d12_create_device_iat_probe() noexcept {
    auto* const image = reinterpret_cast<std::byte*>(
        GetModuleHandleW(nullptr)
    );
    if (image == nullptr) {
        return false;
    }
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
        return false;
    }
    const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
        image + dos->e_lfanew
    );
    if (headers->Signature != IMAGE_NT_SIGNATURE ||
        headers->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return false;
    }
    const auto& imports = headers->OptionalHeader.DataDirectory[
        IMAGE_DIRECTORY_ENTRY_IMPORT
    ];
    if (imports.VirtualAddress == 0U || imports.Size == 0U) {
        return false;
    }

    auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(
        image + imports.VirtualAddress
    );
    for (; descriptor->Name != 0U; ++descriptor) {
        const auto* const module_name = reinterpret_cast<const char*>(
            image + descriptor->Name
        );
        if (_stricmp(module_name, "d3d12.dll") != 0) {
            continue;
        }
        if (descriptor->OriginalFirstThunk == 0U ||
            descriptor->FirstThunk == 0U) {
            return false;
        }
        auto* original = reinterpret_cast<IMAGE_THUNK_DATA64*>(
            image + descriptor->OriginalFirstThunk
        );
        auto* resolved = reinterpret_cast<IMAGE_THUNK_DATA64*>(
            image + descriptor->FirstThunk
        );
        for (; original->u1.AddressOfData != 0U;
             ++original, ++resolved) {
            constexpr WORD d3d12_create_device_ordinal = 101U;
            bool is_create_device{};
            if (IMAGE_SNAP_BY_ORDINAL64(original->u1.Ordinal)) {
                is_create_device =
                    IMAGE_ORDINAL64(original->u1.Ordinal) ==
                    d3d12_create_device_ordinal;
            } else {
                const auto* const import =
                    reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                        image + original->u1.AddressOfData
                    );
                is_create_device = std::strcmp(
                    reinterpret_cast<const char*>(import->Name),
                    "D3D12CreateDevice"
                ) == 0;
            }
            if (!is_create_device) {
                continue;
            }

            auto* const slot = reinterpret_cast<void**>(
                &resolved->u1.Function
            );
            DWORD previous_protection{};
            if (VirtualProtect(
                    slot,
                    sizeof(*slot),
                    PAGE_READWRITE,
                    &previous_protection
                ) == FALSE) {
                return false;
            }
            real_d3d12_create_device =
                reinterpret_cast<D3D12CreateDeviceFn>(*slot);
            InterlockedExchangePointer(
                reinterpret_cast<PVOID volatile*>(slot),
                reinterpret_cast<PVOID>(&probe_d3d12_create_device)
            );
            DWORD ignored{};
            VirtualProtect(
                slot,
                sizeof(*slot),
                previous_protection,
                &ignored
            );
            d3d12_create_device_iat_installed = true;
            return true;
        }
    }
    return false;
}

using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);

[[nodiscard]] bool query_local_video_memory(
    LUID adapter_luid,
    xrfb::dlss::LocalVideoMemorySnapshot& snapshot
) noexcept;
using CreateFactory2Fn = HRESULT(WINAPI*)(UINT, REFIID, void**);

FARPROC real_create_factory{};
FARPROC real_create_factory1{};
FARPROC real_create_factory2{};

[[nodiscard]] std::wstring process_image_path() {
    std::array<wchar_t, 32768> path{};
    const auto length = GetModuleFileNameW(
        nullptr,
        path.data(),
        static_cast<DWORD>(path.size())
    );
    if (length == 0U || length >= path.size()) {
        return {};
    }
    return std::wstring{path.data(), length};
}

[[nodiscard]] bool is_fh6_process() {
    const auto image = process_image_path();
    const auto separator = image.find_last_of(L"\\/");
    const auto name = separator == std::wstring::npos
        ? image
        : image.substr(separator + 1U);
    return _wcsicmp(name.c_str(), L"forzahorizon6.exe") == 0;
}

[[nodiscard]] bool engine_camera_owns_view() {
    // Choose the writer for the whole process lifetime, including loading
    // screens. Switching on callback freshness could leave reused command
    // lists pointing at shadow buffers after the engine hook takes over.
    static const bool owns_view = is_fh6_process();
    return owns_view;
}

[[nodiscard]] std::wstring log_path() {
    if (is_fh6_process()) {
        std::array<wchar_t, 32768> local_app_data{};
        const auto length = GetEnvironmentVariableW(
            L"LOCALAPPDATA",
            local_app_data.data(),
            static_cast<DWORD>(local_app_data.size())
        );
        if (length != 0U && length < local_app_data.size()) {
            std::wstring root{local_app_data.data(), length};
            root += L"\\CheekyRender";
            CreateDirectoryW(root.c_str(), nullptr);
            root += L"\\Logs";
            CreateDirectoryW(root.c_str(), nullptr);
            root += L"\\fh6-";
            root += std::to_wstring(GetCurrentProcessId());
            root += L".log";
            return root;
        }
    }

    std::array<wchar_t, 32768> path{};
    const auto length = GetModuleFileNameW(
        proxy_module,
        path.data(),
        static_cast<DWORD>(path.size())
    );
    if (length == 0U || length >= path.size()) {
        return L"cheekyrender-dxgi.log";
    }

    std::wstring result{path.data(), length};
    const auto separator = result.find_last_of(L"\\/");
    if (separator == std::wstring::npos) {
        return L"cheekyrender-dxgi.log";
    }
    result.resize(separator + 1U);
    result += L"cheekyrender-dxgi.log";
    return result;
}

[[nodiscard]] std::wstring correlation_trace_path() {
    auto result = log_path();
    constexpr std::wstring_view log_extension{L".log"};
    if (result.size() >= log_extension.size() &&
        result.compare(
            result.size() - log_extension.size(),
            log_extension.size(),
            log_extension
        ) == 0) {
        result.resize(result.size() - log_extension.size());
    }
    result += L"-frame-correlation.csv";
    return result;
}

[[nodiscard]] std::string utf8(const std::wstring_view text) {
    if (text.empty()) {
        return {};
    }
    const auto required = WideCharToMultiByte(
        CP_UTF8,
        0,
        text.data(),
        static_cast<int>(text.size()),
        nullptr,
        0,
        nullptr,
        nullptr
    );
    if (required <= 0) {
        return {};
    }
    std::string result(static_cast<std::size_t>(required), '\0');
    WideCharToMultiByte(
        CP_UTF8,
        0,
        text.data(),
        static_cast<int>(text.size()),
        result.data(),
        required,
        nullptr,
        nullptr
    );
    return result;
}

void write_log_message(const char* format, va_list arguments) noexcept {
    std::array<char, 1536> message{};
    _vsnprintf_s(
        message.data(),
        message.size(),
        _TRUNCATE,
        format,
        arguments
    );

    SYSTEMTIME time{};
    GetLocalTime(&time);
    std::array<char, 1792> line{};
    _snprintf_s(
        line.data(),
        line.size(),
        _TRUNCATE,
        "[%02u:%02u:%02u.%03u] [pid=%lu tid=%lu] %s\r\n",
        time.wHour,
        time.wMinute,
        time.wSecond,
        time.wMilliseconds,
        GetCurrentProcessId(),
        GetCurrentThreadId(),
        message.data()
    );

    AcquireSRWLockExclusive(&log_lock);
    const auto path = log_path();
    const auto file = CreateFileW(
        path.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (file != INVALID_HANDLE_VALUE) {
        DWORD written{};
        WriteFile(
            file,
            line.data(),
            static_cast<DWORD>(std::strlen(line.data())),
            &written,
            nullptr
        );
        CloseHandle(file);
    }
    ReleaseSRWLockExclusive(&log_lock);
}

void log_message(const char* format, ...) noexcept {
    if (!xrfb::performance_diagnostics_enabled()) return;
    va_list arguments;
    va_start(arguments, format);
    write_log_message(format, arguments);
    va_end(arguments);
}

void log_essential_message(const char* format, ...) noexcept {
    va_list arguments;
    va_start(arguments, format);
    write_log_message(format, arguments);
    va_end(arguments);
}

void append_frame_correlation_trace(
    const char* const data,
    const std::size_t bytes
) noexcept {
    if (!xrfb::performance_diagnostics_enabled()) return;
    if (data == nullptr || bytes == 0U) {
        return;
    }
    AcquireSRWLockExclusive(&log_lock);
    const auto path = correlation_trace_path();
    const auto file = CreateFileW(
        path.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (file != INVALID_HANDLE_VALUE) {
        std::size_t offset{};
        while (offset < bytes) {
            const auto remaining = bytes - offset;
            const auto chunk = static_cast<DWORD>((std::min)(
                remaining,
                static_cast<std::size_t>(MAXDWORD)
            ));
            DWORD written{};
            if (!WriteFile(file, data + offset, chunk, &written, nullptr) ||
                written == 0U) {
                break;
            }
            offset += written;
        }
        CloseHandle(file);
    }
    ReleaseSRWLockExclusive(&log_lock);
}

[[nodiscard]] bool weather_probe_requested() noexcept {
    std::array<wchar_t, 32768> path{};
    const auto length = GetModuleFileNameW(
        proxy_module,
        path.data(),
        static_cast<DWORD>(path.size())
    );
    if (length == 0U || length >= path.size()) {
        return false;
    }
    std::wstring marker{path.data(), length};
    const auto separator = marker.find_last_of(L"\\/");
    if (separator == std::wstring::npos) {
        return false;
    }
    marker.resize(separator + 1U);
    marker += L"xrfb-weather-probe.enabled";
    const auto attributes = GetFileAttributesW(marker.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0U;
}

void register_upload_mapping(
    void* const cpu,
    const D3D12_GPU_VIRTUAL_ADDRESS gpu,
    const std::uint64_t bytes
) noexcept {
    if (cpu == nullptr || gpu == 0U || bytes == 0U) {
        return;
    }

    AcquireSRWLockExclusive(&upload_mapping_write_lock);
    const auto count = upload_mapping_count.load(
        std::memory_order_relaxed
    );
    if (count < upload_mappings.size()) {
        upload_mappings[count] = UploadMapping{
            static_cast<std::byte*>(cpu),
            gpu,
            bytes,
        };
        upload_mapping_count.store(count + 1U, std::memory_order_release);
    } else if (count == upload_mappings.size()) {
        log_message(
            "d3d12 upload mapping registry full capacity=%zu",
            upload_mappings.size()
        );
        upload_mapping_count.store(count + 1U, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&upload_mapping_write_lock);
}

[[nodiscard]] const UploadMapping* find_upload_mapping(
    const D3D12_GPU_VIRTUAL_ADDRESS address
) noexcept {
    const auto published = upload_mapping_count.load(
        std::memory_order_acquire
    );
    const auto count = std::min(published, upload_mappings.size());
    for (auto index = count; index != 0U; --index) {
        const auto& mapping = upload_mappings[index - 1U];
        if (address >= mapping.gpu &&
            address - mapping.gpu < mapping.bytes) {
            return &mapping;
        }
    }
    return nullptr;
}

[[nodiscard]] VrsCommandListEntry* find_vrs_command_list(
    ID3D12GraphicsCommandList* const command_list
) noexcept {
    if(!command_list)return nullptr;
    const auto key=reinterpret_cast<std::uintptr_t>(command_list);
    auto bucket=((key>>4U)^(key>>12U))&(vrs_lookup_capacity-1U);
    for(std::size_t i=0;i<vrs_lookup_capacity;++i,bucket=(bucket+1U)&(vrs_lookup_capacity-1U)) {
        const auto index=vrs_command_list_lookup[bucket].load(std::memory_order_acquire);
        if(!index)return nullptr;
        auto& entry=vrs_command_lists[index-1U];
        if(entry.command_list.load(std::memory_order_acquire)==command_list)return &entry;
    }
    return nullptr;
}

void register_vrs_command_list(
    ID3D12GraphicsCommandList* const command_list
) noexcept {
    if (command_list == nullptr || find_vrs_command_list(command_list) != nullptr) {
        return;
    }

    ID3D12GraphicsCommandList5* command_list5{};
    if (FAILED(command_list->QueryInterface(
            __uuidof(ID3D12GraphicsCommandList5),
            reinterpret_cast<void**>(&command_list5)
        ))) {
        return;
    }

    AcquireSRWLockExclusive(&vrs_command_list_lock);
    if (find_vrs_command_list(command_list) != nullptr) {
        ReleaseSRWLockExclusive(&vrs_command_list_lock);
        command_list5->Release();
        return;
    }
    const auto count = vrs_command_list_count.load(std::memory_order_relaxed);
    if (count >= vrs_command_lists.size()) {
        ReleaseSRWLockExclusive(&vrs_command_list_lock);
        command_list5->Release();
        if (xrfb::performance_diagnostics_enabled())
            vrs_registry_overflows.fetch_add(1U, std::memory_order_relaxed);
        return;
    }

    auto& entry = vrs_command_lists[count];
    entry.command_list5 = command_list5;
    entry.bound_mask.store(nullptr, std::memory_order_relaxed);
    entry.recorded_vrs.store(false, std::memory_order_relaxed);
    entry.pass_eligible.store(false, std::memory_order_relaxed);
    entry.target_width.store(0U, std::memory_order_relaxed);
    entry.target_height.store(0U, std::memory_order_relaxed);
    entry.command_list.store(command_list, std::memory_order_release);
    vrs_command_list_count.store(count + 1U, std::memory_order_release);
    const auto key=reinterpret_cast<std::uintptr_t>(command_list);
    auto bucket=((key>>4U)^(key>>12U))&(vrs_lookup_capacity-1U);
    for(std::size_t i=0;i<vrs_lookup_capacity;++i,bucket=(bucket+1U)&(vrs_lookup_capacity-1U)) {
        if(!vrs_command_list_lookup[bucket].load(std::memory_order_relaxed)) {
            vrs_command_list_lookup[bucket].store(count+1U,std::memory_order_release);break;
        }
    }
    ReleaseSRWLockExclusive(&vrs_command_list_lock);
}

void remember_depth_stencil_view(
    ID3D12Resource* const resource,
    const D3D12_CPU_DESCRIPTOR_HANDLE descriptor
) noexcept {
    if (descriptor.ptr == 0U) {
        return;
    }

    AcquireSRWLockExclusive(&dsv_record_lock);
    try {
        if (resource == nullptr) {
            dsv_records.erase(descriptor.ptr);
        } else {
            const auto description = resource->GetDesc();
            dsv_records[descriptor.ptr] = RtvRecord{
                static_cast<std::uint32_t>(std::min<std::uint64_t>(
                    description.Width,
                    UINT32_MAX
                )),
                description.Height,
                description.SampleDesc.Count,
                description.Flags,
            };
        }
    } catch (...) {
        // Descriptor discovery must never interfere with the game's DSV call.
    }
    ReleaseSRWLockExclusive(&dsv_record_lock);
}

void remember_render_target_view(
    ID3D12Resource* const resource,
    const D3D12_CPU_DESCRIPTOR_HANDLE descriptor
) noexcept {
    if (descriptor.ptr == 0U) {
        return;
    }

    AcquireSRWLockExclusive(&rtv_record_lock);
    try {
        if (resource == nullptr) {
            rtv_records.erase(descriptor.ptr);
        } else {
            const auto description = resource->GetDesc();
            rtv_records[descriptor.ptr] = RtvRecord{
                static_cast<std::uint32_t>(std::min<std::uint64_t>(
                    description.Width,
                    UINT32_MAX
                )),
                description.Height,
                description.SampleDesc.Count,
                description.Flags,
                resource,
            };
        }
    } catch (...) {
        // Descriptor discovery is an optional performance feature. Never let
        // allocation failure interfere with the game's CreateRenderTargetView.
    }
    ReleaseSRWLockExclusive(&rtv_record_lock);
}

// FH6 draws its UI through a per-frame copy of the swap chain buffer's view.
void remember_copied_render_target_views(
    ID3D12Device* const device,
    const UINT destination_ranges, const D3D12_CPU_DESCRIPTOR_HANDLE* const destinations,
    const UINT* const destination_sizes,
    const UINT source_ranges, const D3D12_CPU_DESCRIPTOR_HANDLE* const sources,
    const UINT* const source_sizes
) noexcept {
    if (!destinations || !sources) return;
    const SIZE_T increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const auto size = [](const UINT* const sizes, const UINT range) { return sizes ? sizes[range] : 1U; };
    AcquireSRWLockExclusive(&rtv_record_lock);
    try {
        UINT source_range{}, source_index{};
        for (UINT range{}; range < destination_ranges; ++range) {
            for (UINT index{}; index < size(destination_sizes, range); ++index, ++source_index) {
                while (source_range < source_ranges && source_index >= size(source_sizes, source_range)) {
                    ++source_range;
                    source_index = 0U;
                }
                if (source_range >= source_ranges) break;
                const auto destination = destinations[range].ptr + index * increment;
                const auto found = rtv_records.find(sources[source_range].ptr + source_index * increment);
                if (found == rtv_records.end()) {
                    rtv_records.erase(destination);
                } else {
                    const auto record = found->second;
                    rtv_records[destination] = record;
                }
            }
        }
    } catch (...) {
        // Never let allocation failure interfere with the game's copy.
    }
    ReleaseSRWLockExclusive(&rtv_record_lock);
}

[[nodiscard]] std::optional<RtvRecord> find_render_target_view(
    const D3D12_CPU_DESCRIPTOR_HANDLE descriptor
) noexcept {
    std::optional<RtvRecord> result;
    AcquireSRWLockShared(&rtv_record_lock);
    const auto found = rtv_records.find(descriptor.ptr);
    if (found != rtv_records.end()) {
        result = found->second;
    }
    ReleaseSRWLockShared(&rtv_record_lock);
    return result;
}

[[nodiscard]] std::optional<RtvRecord> find_depth_stencil_view(
    const D3D12_CPU_DESCRIPTOR_HANDLE descriptor
) noexcept {
    std::optional<RtvRecord> result;
    AcquireSRWLockShared(&dsv_record_lock);
    const auto found = dsv_records.find(descriptor.ptr);
    if (found != dsv_records.end()) {
        result = found->second;
    }
    ReleaseSRWLockShared(&dsv_record_lock);
    return result;
}

[[nodiscard]] bool readable_range(
    const void* const address,
    const std::size_t bytes
) noexcept {
    MEMORY_BASIC_INFORMATION region{};
    if (VirtualQuery(address, &region, sizeof(region)) != sizeof(region) ||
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

[[nodiscard]] xrfb::ControlBlockV1*
open_tracking_control_block() noexcept {
    auto* block = tracking_control_block.load(std::memory_order_acquire);
    if (block != nullptr) {
        return block;
    }

    const auto now = GetTickCount64();
    auto expected_attempt = tracking_open_attempt_ms.load(
        std::memory_order_relaxed
    );
    if (now - expected_attempt < 1000U ||
        !tracking_open_attempt_ms.compare_exchange_strong(
            expected_attempt,
            now,
            std::memory_order_acq_rel,
            std::memory_order_relaxed
        )) {
        return nullptr;
    }

    AcquireSRWLockExclusive(&tracking_mapping_lock);
    block = tracking_control_block.load(std::memory_order_relaxed);
    if (block == nullptr) {
        std::array<wchar_t, 256> configured_mapping_name{};
        const auto configured_length = GetEnvironmentVariableW(
            L"XRFB_CONTROL_MAPPING",
            configured_mapping_name.data(),
            static_cast<DWORD>(configured_mapping_name.size())
        );
        const auto* const mapping_name =
            configured_length != 0U &&
                configured_length < configured_mapping_name.size()
            ? configured_mapping_name.data()
            : xrfb::default_control_mapping_name;
        const auto mapping = OpenFileMappingW(
            FILE_MAP_ALL_ACCESS,
            FALSE,
            mapping_name
        );
        if (mapping != nullptr) {
            auto* const mapped = static_cast<xrfb::ControlBlockV1*>(
                MapViewOfFile(
                    mapping,
                    FILE_MAP_ALL_ACCESS,
                    0,
                    0,
                    sizeof(xrfb::ControlBlockV1)
                )
            );
            if (mapped != nullptr && xrfb::validate_control_block(*mapped)) {
                tracking_mapping = mapping;
                tracking_control_block.store(
                    mapped,
                    std::memory_order_release
                );
                block = mapped;
                log_message("camera control mapping connected");
            } else {
                if (mapped != nullptr) {
                    UnmapViewOfFile(mapped);
                }
                CloseHandle(mapping);
            }
        }
    }
    ReleaseSRWLockExclusive(&tracking_mapping_lock);
    return block;
}

[[nodiscard]] bool camera_writer_telemetry_requested() noexcept {
    if (!xrfb::performance_diagnostics_enabled()) return false;
    const auto* const control = open_tracking_control_block();
    if (control == nullptr) {
        return false;
    }
    xrfb::ControlBlockV1 snapshot{};
    return xrfb::try_read_control_snapshot(*control, snapshot) &&
        (snapshot.runtime_setting_flags & static_cast<std::uint32_t>(
            xrfb::RuntimeSettingFlags::camera_writer_telemetry
        )) != 0U;
}

[[nodiscard]] bool host_active_signal() noexcept {
    const auto now = GetTickCount64();
    auto previous = host_signal_check_ms.load(std::memory_order_acquire);
    if (now - previous < 100U ||
        !host_signal_check_ms.compare_exchange_strong(
            previous,
            now,
            std::memory_order_acq_rel,
            std::memory_order_acquire
        )) {
        return vr_runtime_active.load(std::memory_order_acquire);
    }

    const auto event = OpenEventW(
        SYNCHRONIZE,
        FALSE,
        xrfb::default_host_active_event_name
    );
    const auto active = event != nullptr &&
        WaitForSingleObject(event, 0U) == WAIT_OBJECT_0;
    if (event != nullptr) {
        CloseHandle(event);
    }
    vr_runtime_active.store(active, std::memory_order_release);
    if (!active) {
        camera_transform_active.store(false, std::memory_order_release);
        camera_state_classified.store(false, std::memory_order_release);
    }
    return active;
}

[[nodiscard]] bool wait_for_game_vrs_queue_locked() noexcept {
    if (game_vrs.queue == nullptr || game_vrs.fence == nullptr ||
        game_vrs.completion_event == nullptr) {
        return false;
    }
    const auto value = ++game_vrs.fence_value;
    if (FAILED(game_vrs.queue->Signal(game_vrs.fence.Get(), value))) {
        return false;
    }
    if (game_vrs.fence->GetCompletedValue() >= value) {
        return true;
    }
    if (FAILED(game_vrs.fence->SetEventOnCompletion(
            value,
            game_vrs.completion_event
        ))) {
        return false;
    }
    return WaitForSingleObject(game_vrs.completion_event, 5000U) ==
        WAIT_OBJECT_0;
}

void initialize_game_vrs_runtime(
    ID3D12CommandQueue* const queue
) noexcept {
    if (queue == nullptr || queue->GetDesc().Type !=
            D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return;
    }

    AcquireSRWLockExclusive(&game_vrs_lock);
    if (game_vrs.initialized) {
        ReleaseSRWLockExclusive(&game_vrs_lock);
        return;
    }
    game_vrs.initialized = true;

    Microsoft::WRL::ComPtr<ID3D12Device> device;
    D3D12_FEATURE_DATA_D3D12_OPTIONS6 options{};
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) ||
        FAILED(device->CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS6,
            &options,
            sizeof(options)
        )) ||
        options.VariableShadingRateTier <
            D3D12_VARIABLE_SHADING_RATE_TIER_2 ||
        options.ShadingRateImageTileSize == 0U) {
        game_vrs_tier.store(0U, std::memory_order_release);
        log_essential_message("game VRS unavailable: D3D12 Tier 2 is not supported");
        ReleaseSRWLockExclusive(&game_vrs_lock);
        return;
    }
    game_vrs_tier.store(2U, std::memory_order_release);

    game_vrs.device = device;
    game_vrs.queue = queue;
    game_vrs.tile_size = options.ShadingRateImageTileSize;
    game_vrs.additional_rates = options.AdditionalShadingRatesSupported != FALSE;
    auto result = device->CreateCommandAllocator(
        D3D12_COMMAND_LIST_TYPE_DIRECT,
        IID_PPV_ARGS(&game_vrs.allocator)
    );
    if (SUCCEEDED(result)) {
        result = device->CreateCommandList(
            queue->GetDesc().NodeMask,
            D3D12_COMMAND_LIST_TYPE_DIRECT,
            game_vrs.allocator.Get(),
            nullptr,
            IID_PPV_ARGS(&game_vrs.command_list)
        );
    }
    if (SUCCEEDED(result)) {
        result = game_vrs.command_list->Close();
    }
    if (SUCCEEDED(result)) {
        result = device->CreateFence(
            0U,
            D3D12_FENCE_FLAG_NONE,
            IID_PPV_ARGS(&game_vrs.fence)
        );
    }
    if (SUCCEEDED(result)) {
        game_vrs.completion_event = CreateEventW(
            nullptr,
            FALSE,
            FALSE,
            nullptr
        );
        if (game_vrs.completion_event == nullptr) {
            result = HRESULT_FROM_WIN32(GetLastError());
        }
    }
    if (FAILED(result)) {
        log_essential_message(
            "game VRS initialization failed result=0x%08X",
            static_cast<unsigned>(result)
        );
        ReleaseSRWLockExclusive(&game_vrs_lock);
        return;
    }

    game_vrs.supported = true;
    log_essential_message(
        "game VRS initialized tier=2 tile=%u additionalRates=%u",
        game_vrs.tile_size,
        game_vrs.additional_rates ? 1U : 0U
    );
    ReleaseSRWLockExclusive(&game_vrs_lock);
}

[[nodiscard]] bool create_game_vrs_mask_locked(
    const std::uint32_t target_width,
    const std::uint32_t target_height
) noexcept {
    if (game_vrs.mask_count >= game_vrs.masks.size() ||
        target_width == 0U || target_height == 0U) {
        return false;
    }
    for (std::size_t index{}; index < game_vrs.mask_count; ++index) {
        const auto& existing = game_vrs.masks[index];
        if (existing.target_width == target_width &&
            existing.target_height == target_height) {
            return false;
        }
    }

    GameVrsMask mask{};
    mask.target_width = target_width;
    mask.target_height = target_height;
    mask.image_width = (target_width + game_vrs.tile_size - 1U) /
        game_vrs.tile_size;
    mask.image_height = (target_height + game_vrs.tile_size - 1U) /
        game_vrs.tile_size;

    D3D12_RESOURCE_DESC image_description{};
    image_description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    image_description.Width = mask.image_width;
    image_description.Height = mask.image_height;
    image_description.DepthOrArraySize = 1U;
    image_description.MipLevels = 1U;
    image_description.Format = DXGI_FORMAT_R8_UINT;
    image_description.SampleDesc = DXGI_SAMPLE_DESC{1U, 0U};
    image_description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    image_description.Flags = D3D12_RESOURCE_FLAG_NONE;

    const auto node_mask = game_vrs.queue->GetDesc().NodeMask == 0U
        ? 1U
        : game_vrs.queue->GetDesc().NodeMask;
    const D3D12_HEAP_PROPERTIES default_heap{
        D3D12_HEAP_TYPE_DEFAULT,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN,
        node_mask,
        node_mask,
    };
    auto result = game_vrs.device->CreateCommittedResource(
        &default_heap,
        D3D12_HEAP_FLAG_NONE,
        &image_description,
        D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr,
        IID_PPV_ARGS(&mask.image)
    );
    if (FAILED(result)) {
        return false;
    }

    game_vrs.device->GetCopyableFootprints(
        &image_description,
        0U,
        1U,
        0U,
        &mask.footprint,
        nullptr,
        nullptr,
        &mask.upload_bytes
    );
    D3D12_RESOURCE_DESC upload_description{};
    upload_description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    upload_description.Width = mask.upload_bytes;
    upload_description.Height = 1U;
    upload_description.DepthOrArraySize = 1U;
    upload_description.MipLevels = 1U;
    upload_description.Format = DXGI_FORMAT_UNKNOWN;
    upload_description.SampleDesc = DXGI_SAMPLE_DESC{1U, 0U};
    upload_description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_HEAP_PROPERTIES upload_heap{
        D3D12_HEAP_TYPE_UPLOAD,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN,
        node_mask,
        node_mask,
    };
    result = game_vrs.device->CreateCommittedResource(
        &upload_heap,
        D3D12_HEAP_FLAG_NONE,
        &upload_description,
        D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr,
        IID_PPV_ARGS(&mask.upload)
    );
    if (FAILED(result)) {
        return false;
    }

    game_vrs.masks[game_vrs.mask_count++] = std::move(mask);
    log_message(
        "game VRS mask created target=%ux%u image=%ux%u",
        target_width,
        target_height,
        game_vrs.masks[game_vrs.mask_count - 1U].image_width,
        game_vrs.masks[game_vrs.mask_count - 1U].image_height
    );
    return true;
}

[[nodiscard]] bool fill_game_vrs_upload(
    GameVrsMask& mask,
    const bool enabled,
    const GameVrsShape& shape
) noexcept {
    std::byte* mapped{};
    const D3D12_RANGE read_range{0U, 0U};
    if (FAILED(mask.upload->Map(
            0U,
            &read_range,
            reinterpret_cast<void**>(&mapped)
        ))) {
        return false;
    }
    std::memset(mapped, 0, static_cast<std::size_t>(mask.upload_bytes));
    for (std::uint32_t y{}; y < mask.image_height; ++y) {
        auto* const row = mapped + mask.footprint.Offset +
            static_cast<std::size_t>(y) * mask.footprint.Footprint.RowPitch;
        for (std::uint32_t x{}; x < mask.image_width; ++x) {
            auto rate = D3D12_SHADING_RATE_1X1;
            if (enabled) {
                const auto pixel_x = std::min(
                    (static_cast<float>(x) + 0.5F) * game_vrs.tile_size,
                    static_cast<float>(mask.target_width)
                );
                const auto pixel_y = std::min(
                    (static_cast<float>(y) + 0.5F) * game_vrs.tile_size,
                    static_cast<float>(mask.target_height)
                );
                const auto normalized_x = pixel_x * 2.0F /
                    static_cast<float>(mask.target_width) - 1.0F;
                const auto normalized_y = pixel_y * 2.0F /
                    static_cast<float>(mask.target_height) - 1.0F;
                const auto distance = [&](float width, float height) {
                    const auto dx = std::abs(normalized_x) / width;
                    const auto dy = std::abs(normalized_y +
                        shape.height_offset * (1.0F - shape.height)) / height;
                    const auto rectangle = std::max(dx, dy);
                    const auto ellipse = std::sqrt(dx * dx + dy * dy);
                    return rectangle + (ellipse - rectangle) * shape.roundness;
                };
                const auto center = distance(shape.width, shape.height);
                const auto middle = distance(
                    std::min(1.5F, shape.width + shape.middle_offset),
                    std::min(1.5F, shape.height + shape.middle_offset));
                if (middle > 1.0F) {
                    rate = game_vrs.additional_rates
                        ? D3D12_SHADING_RATE_4X4
                        : D3D12_SHADING_RATE_2X2;
                } else if (center > 1.0F) {
                    rate = D3D12_SHADING_RATE_2X2;
                }
            }
            row[x] = static_cast<std::byte>(
                static_cast<std::uint8_t>(rate)
            );
        }
    }
    const D3D12_RANGE written_range{
        0U,
        static_cast<SIZE_T>(mask.upload_bytes),
    };
    mask.upload->Unmap(0U, &written_range);
    return true;
}

[[nodiscard]] bool update_game_vrs_masks_locked(
    const bool enabled,
    const GameVrsShape& shape,
    const bool update_all
) noexcept {
    bool has_ready_mask{};
    for (std::size_t index{}; index < game_vrs.mask_count; ++index) {
        has_ready_mask = has_ready_mask || game_vrs.masks[index].ready;
    }
    if (has_ready_mask && !wait_for_game_vrs_queue_locked()) {
        return false;
    }
    if (FAILED(game_vrs.allocator->Reset()) ||
        FAILED(game_vrs.command_list->Reset(
            game_vrs.allocator.Get(),
            nullptr
        ))) {
        return false;
    }

    std::array<bool, 8> updated{};
    std::size_t update_count{};
    for (std::size_t index{}; index < game_vrs.mask_count; ++index) {
        auto& mask = game_vrs.masks[index];
        if (!update_all && mask.ready) {
            continue;
        }
        if (!fill_game_vrs_upload(
                mask,
                enabled,
                shape
            )) {
            static_cast<void>(game_vrs.command_list->Close());
            return false;
        }
        if (mask.ready) {
            const D3D12_RESOURCE_BARRIER to_copy{
                D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                D3D12_RESOURCE_BARRIER_FLAG_NONE,
                {mask.image.Get(),
                 D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                 D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE,
                 D3D12_RESOURCE_STATE_COPY_DEST},
            };
            game_vrs.command_list->ResourceBarrier(1U, &to_copy);
        }

        const D3D12_TEXTURE_COPY_LOCATION destination{
            mask.image.Get(),
            D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
            {0U},
        };
        const D3D12_TEXTURE_COPY_LOCATION source{
            mask.upload.Get(),
            D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
            {mask.footprint},
        };
        game_vrs.command_list->CopyTextureRegion(
            &destination,
            0U,
            0U,
            0U,
            &source,
            nullptr
        );
        const D3D12_RESOURCE_BARRIER to_shading_rate{
            D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            D3D12_RESOURCE_BARRIER_FLAG_NONE,
            {mask.image.Get(),
             D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
             D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE},
        };
        game_vrs.command_list->ResourceBarrier(1U, &to_shading_rate);
        updated[index] = true;
        ++update_count;
    }

    if (FAILED(game_vrs.command_list->Close())) {
        return false;
    }
    if (update_count == 0U) {
        return true;
    }
    ID3D12CommandList* lists[] = {game_vrs.command_list.Get()};
    game_vrs.queue->ExecuteCommandLists(1U, lists);
    if (!wait_for_game_vrs_queue_locked()) {
        return false;
    }
    for (std::size_t index{}; index < game_vrs.mask_count; ++index) {
        if (updated[index]) {
            game_vrs.masks[index].ready = true;
        }
    }
    return true;
}

void refresh_game_vrs(
    const xrfb::ControlBlockV1& requested,
    const xrfb::GameState state
) noexcept {
    static_cast<void>(state);
    const auto desired = vr_runtime_active.load(std::memory_order_acquire) &&
        requested.vrs_mode == static_cast<std::uint32_t>(
            xrfb::VrsMode::tier2_foveated
        );
    const auto finite_clamp = [](float value, float fallback, float low, float high) {
        return std::clamp(std::isfinite(value) ? value : fallback, low, high);
    };
    GameVrsShape shape{};
    if (requested.abi_minor >= 62U) {
        const auto matched = requested.abi_minor >= 63U && requested.dlss_sr_match_foveated != 0U;
        shape.width = finite_clamp(requested.vrs_center_width,
            0.40F, 0.05F, 1.0F);
        shape.height = finite_clamp(requested.vrs_center_height,
            0.40F, 0.05F, 1.0F);
        shape.height_offset = requested.abi_minor >= 67U
            ? xrfb::foveated_height_offset(requested.vrs_height_offset) : 0.0F;
        shape.roundness = matched ? 0.0F : finite_clamp(requested.vrs_roundness, 1.0F, 0.0F, 1.0F);
        shape.middle_offset = finite_clamp(requested.vrs_middle_offset, 0.0F, 0.0F, 1.0F);
    } else {
        const auto inner = requested.abi_minor >= 8U
            ? finite_clamp(requested.vrs_inner_radius, 0.40F, 0.05F, 0.95F) : 0.40F;
        const auto outer = requested.abi_minor >= 8U
            ? finite_clamp(requested.vrs_outer_radius, 0.75F, inner + 0.05F, 1.5F) : 0.75F;
        shape.width = shape.height = inner;
        shape.middle_offset = outer - inner;
    }
    if (!desired) {
        game_vrs_runtime_enabled.store(false, std::memory_order_release);
    }

    AcquireSRWLockExclusive(&game_vrs_lock);
    if (!game_vrs.supported) {
        game_vrs_runtime_enabled.store(false, std::memory_order_release);
        ReleaseSRWLockExclusive(&game_vrs_lock);
        return;
    }
    const auto shape_changed = !(game_vrs.applied_shape == shape);
    const auto config_changed = game_vrs.applied_enabled != desired ||
        (desired && shape_changed);
    if (!config_changed) {
        game_vrs.applied_shape = shape;
        game_vrs_runtime_enabled.store(desired, std::memory_order_release);
        ReleaseSRWLockExclusive(&game_vrs_lock);
        return;
    }

    if (!update_game_vrs_masks_locked(
            desired,
            shape,
            config_changed
        )) {
        game_vrs_runtime_enabled.store(false, std::memory_order_release);
        log_essential_message("game VRS mask upload failed");
        ReleaseSRWLockExclusive(&game_vrs_lock);
        return;
    }
    game_vrs.applied_enabled = desired;
    game_vrs.applied_shape = shape;
    game_vrs_runtime_enabled.store(desired, std::memory_order_release);
    log_message(
        "game VRS %s masks=%zu center=%.2fx%.2f roundness=%.2f middleOffset=%.2f",
        desired ? "enabled" : "disabled",
        game_vrs.mask_count,
        shape.width, shape.height, shape.roundness, shape.middle_offset
    );
    ReleaseSRWLockExclusive(&game_vrs_lock);
}

[[nodiscard]] ID3D12Resource* ensure_game_vrs_mask_for_target(
    const std::uint32_t target_width,
    const std::uint32_t target_height
) noexcept {
    if (!game_vrs_runtime_enabled.load(std::memory_order_acquire)) {
        return nullptr;
    }

    ID3D12Resource* result{};
    bool target_exists{};
    AcquireSRWLockExclusive(&game_vrs_lock);
    if (!game_vrs.supported || !game_vrs.applied_enabled) {
        ReleaseSRWLockExclusive(&game_vrs_lock);
        return nullptr;
    }
    for (std::size_t index{}; index < game_vrs.mask_count; ++index) {
        const auto& mask = game_vrs.masks[index];
        if (mask.target_width == target_width &&
            mask.target_height == target_height) {
            target_exists = true;
            if (mask.ready) {
                result = mask.image.Get();
            }
            break;
        }
    }
    if (result == nullptr) {
        if (!target_exists && !create_game_vrs_mask_locked(
                target_width,
                target_height
            )) {
            ReleaseSRWLockExclusive(&game_vrs_lock);
            return nullptr;
        }
        if (!update_game_vrs_masks_locked(
                true,
                game_vrs.applied_shape,
                false
            )) {
            log_essential_message(
                "game VRS on-demand mask upload failed target=%ux%u",
                target_width,
                target_height
            );
        } else {
            for (std::size_t index{}; index < game_vrs.mask_count; ++index) {
                const auto& mask = game_vrs.masks[index];
                if (mask.ready && mask.target_width == target_width &&
                    mask.target_height == target_height) {
                    result = mask.image.Get();
                    break;
                }
            }
        }
    }
    ReleaseSRWLockExclusive(&game_vrs_lock);
    return result;
}

// Counters describe intercepted recording calls, not GPU executions. Indirect
// calls may contain multiple draws (or dispatches), so keep them separate.
void publish_vrs_diagnostics() noexcept {
    if (!xrfb::performance_diagnostics_enabled()) return;
    const auto now = GetTickCount64();
    auto previous = vrs_summary_ms.load(std::memory_order_relaxed);
    if (now - previous < 5000U || !vrs_summary_ms.compare_exchange_strong(previous, now)) return;
    constexpr const char* names[]{"accepted", "missing-targets", "unknown-descriptors", "sample-mismatch", "resource-flags", "below-720x720", "no-observed-OM"};
    std::array<VrsDiagnosticSample, vrs_decision_count> snapshots{};
    std::array<bool, vrs_decision_count> ready{};
    AcquireSRWLockExclusive(&vrs_diagnostic_lock);
    for (unsigned i{}; i < vrs_decision_count; ++i) {
        ready[i] = vrs_sample_ready[i].load(std::memory_order_relaxed);
        snapshots[i] = vrs_diagnostic_samples[i];
        vrs_sample_ready[i].store(false, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&vrs_diagnostic_lock);
    const auto direct = vrs_masked_direct.exchange(0);
    const auto indirect = vrs_masked_indirect.exchange(0);
    const auto missing = vrs_missing_mask.exchange(0);
    const auto untracked = vrs_untracked_draws.exchange(0);
    const auto overflow = vrs_registry_overflows.exchange(0);
    if (game_vrs_runtime_enabled.load() || direct || indirect || untracked || overflow) {
        log_essential_message("VRS summary intervalMs=%llu enabled=%u maskedDirectCalls=%llu maskedIndirectCalls=%llu maskUnavailable=%llu untrackedCalls=%llu registryRejected=%llu registered=%zu/256 (recording counts, not GPU timings)",
            now - previous, game_vrs_runtime_enabled.load() ? 1U : 0U, direct, indirect, missing, untracked, overflow, vrs_command_list_count.load());
    }
    for (unsigned i{}; i < vrs_decision_count; ++i) {
        const auto passes = vrs_pass_counts[i].exchange(0);
        const auto draws = vrs_draw_counts[i].exchange(0);
        if (!passes && !draws) continue;
        const auto& d = snapshots[i];
        log_message("VRS decision=%s omBindings=%llu drawOrIndirectCalls=%llu sampleValid=%u color=%ux%u/ms%u depth=%ux%u/ms%u viewportCount=%u firstViewport=%.1f,%.1f+%.1fx%.1f",
            names[i], passes, draws, ready[i] ? 1U : 0U, d.color_width, d.color_height, d.color_samples, d.depth_width, d.depth_height, d.depth_samples,
            d.viewport_count, d.viewport.TopLeftX, d.viewport.TopLeftY, d.viewport.Width, d.viewport.Height);
    }
}

void publish_hook_state() noexcept {
    publish_vrs_diagnostics();
    (void)host_active_signal();
    auto* const control = open_tracking_control_block();
    if (control == nullptr) {
        camera_transform_active.store(false, std::memory_order_release);
        return;
    }
    const auto now = GetTickCount64();
    const auto last_camera_update =
        xrfb::fh6::last_camera_update_milliseconds();
    const auto camera_fresh = last_camera_update != 0U &&
        now - last_camera_update <= 500U;
    const auto race_state_known = xrfb::fh6::race_state_known();
    const auto race_active = race_state_known && xrfb::fh6::race_active();
    if (race_state_known) {
        // A race can remain active during cutscenes, replays, and external
        // cameras. Only a freshly updating supported camera callback is an
        // immersive VR view; every other camera uses flat-screen presentation.
        if (race_active && camera_fresh) {
            game_ever_driven.store(true, std::memory_order_release);
            game_was_driving.store(true, std::memory_order_release);
            nondriving_started_ms.store(0U, std::memory_order_release);
        } else {
            if (game_was_driving.exchange(false, std::memory_order_acq_rel)) {
                nondriving_started_ms.store(now, std::memory_order_release);
            }
        }
    }
    const auto transition = nondriving_started_ms.load(
        std::memory_order_acquire
    );
    const auto state = xrfb::classify_fh6_presentation_state(
        race_state_known,
        race_active,
        camera_fresh,
        game_was_driving.load(std::memory_order_acquire),
        game_ever_driven.load(std::memory_order_acquire),
        transition != 0U && now - transition <= 30'000U
    );
    camera_transform_active.store(
        vr_runtime_active.load(std::memory_order_acquire) &&
            state == xrfb::GameState::driving,
        std::memory_order_release
    );
    camera_state_classified.store(true, std::memory_order_release);
    xrfb::ControlBlockV1 requested{};
    if (xrfb::try_read_control_snapshot(*control, requested)) {
        refresh_game_vrs(requested, state);
    }
    const auto vrs_recently_submitted =
        game_vrs_runtime_enabled.load(std::memory_order_acquire) &&
        vrs_last_submission_ms.load(std::memory_order_acquire) != 0U &&
        now - vrs_last_submission_ms.load(std::memory_order_acquire) <= 1000U;
    xrfb::ControlWriteGuard update{*control};
    ++control->hook_heartbeat;
    control->flags |= static_cast<std::uint32_t>(xrfb::ControlFlags::hook_diagnostics_reported);
    const auto diagnostics_flag = static_cast<std::uint32_t>(xrfb::ControlFlags::hook_diagnostics_enabled);
    control->flags = xrfb::performance_diagnostics_enabled()
        ? control->flags | diagnostics_flag : control->flags & ~diagnostics_flag;
    control->game_state = static_cast<std::uint32_t>(state);
    control->supported_camera_kind = static_cast<std::uint32_t>(
        camera_fresh
            ? xrfb::fh6::active_camera_kind()
            : xrfb::SupportedCameraKind::unknown
    );
    control->fh6_profile_discovery_state =
        fh6_profile_discovery_state.load(std::memory_order_acquire);
    control->fh6_profile_discovery_progress =
        fh6_profile_discovery_progress.load(std::memory_order_acquire);
    control->fh6_profile_discovery_error =
        fh6_profile_discovery_error.load(std::memory_order_acquire);
    control->vrs_tier = game_vrs_tier.load(std::memory_order_acquire);
    control->effective_vrs_mode = vrs_recently_submitted
        ? static_cast<std::uint32_t>(xrfb::VrsMode::tier2_foveated)
        : static_cast<std::uint32_t>(xrfb::VrsMode::off);
}

void observe_fh6_profile_discovery(
    const xrfb::Fh6ProfileDiscoveryState state,
    const std::uint32_t progress,
    const xrfb::Fh6ProfileDiscoveryError error
) noexcept {
    fh6_profile_discovery_state.store(
        static_cast<std::uint32_t>(state),
        std::memory_order_release
    );
    fh6_profile_discovery_progress.store(progress, std::memory_order_release);
    fh6_profile_discovery_error.store(
        static_cast<std::uint32_t>(error),
        std::memory_order_release
    );
    auto* const control = open_tracking_control_block();
    if (control == nullptr) {
        return;
    }
    xrfb::ControlWriteGuard update{*control};
    control->fh6_profile_discovery_state = static_cast<std::uint32_t>(state);
    control->fh6_profile_discovery_progress = progress;
    control->fh6_profile_discovery_error = static_cast<std::uint32_t>(error);
}

void publish_proxy_fault(
    const char* const operation,
    const HRESULT result
) noexcept {
    auto* const control = open_tracking_control_block();
    if (control == nullptr) {
        return;
    }
    xrfb::ControlWriteGuard update{*control};
    control->runtime_state = static_cast<std::uint32_t>(
        xrfb::RuntimeState::faulted
    );
    std::snprintf(
        control->fault_status,
        sizeof(control->fault_status),
        "%s failed (0x%08X)",
        operation != nullptr ? operation : "DXGI capture",
        static_cast<unsigned>(result)
    );
}

void maintain_window_state(IDXGISwapChain4* const swapchain) noexcept {
    auto* const control = open_tracking_control_block();
    if (control == nullptr || swapchain == nullptr) {
        return;
    }
    xrfb::ControlBlockV1 snapshot{};
    if (!xrfb::try_read_control_snapshot(*control, snapshot) ||
        (snapshot.runtime_setting_flags & static_cast<std::uint32_t>(
            xrfb::RuntimeSettingFlags::force_minimize
        )) == 0U) {
        return;
    }
    HWND window{};
    if (FAILED(swapchain->GetHwnd(&window)) || window == nullptr ||
        IsIconic(window) != FALSE) {
        return;
    }
    const auto now = GetTickCount64();
    auto previous = minimize_attempt_ms.load(std::memory_order_relaxed);
    if (now - previous < 1000U ||
        !minimize_attempt_ms.compare_exchange_strong(
            previous,
            now,
            std::memory_order_acq_rel,
            std::memory_order_relaxed
        )) {
        return;
    }
    PostMessageW(window, WM_SYSCOMMAND, SC_MINIMIZE, 0);
}

[[nodiscard]] std::optional<std::uint32_t>
read_live_frame_target_millihz() noexcept {
    auto* const control = open_tracking_control_block();
    if (control == nullptr) {
        return std::nullopt;
    }
    xrfb::ControlBlockV1 snapshot{};
    if (!xrfb::try_read_control_snapshot(*control, snapshot)) {
        return std::nullopt;
    }
    const auto now = GetTickCount64();
    const auto prior = limiter_host_heartbeat.exchange(
        snapshot.host_heartbeat,
        std::memory_order_acq_rel
    );
    if (prior != snapshot.host_heartbeat) {
        limiter_heartbeat_ms.store(now, std::memory_order_release);
    }
    const auto last_update = limiter_heartbeat_ms.load(
        std::memory_order_acquire
    );
    const auto sync_enabled =
        (snapshot.runtime_setting_flags & static_cast<std::uint32_t>(
            xrfb::RuntimeSettingFlags::sync_fps
        )) != 0U;
    auto sync_state = xrfb::SyncState::active;
    if (!sync_enabled) {
        sync_state = xrfb::SyncState::disabled;
    } else if (snapshot.host_heartbeat == 0U) {
        sync_state = xrfb::SyncState::waiting_for_host;
    } else if (now - last_update > 500U) {
        sync_state = xrfb::SyncState::stale;
    }
    if (snapshot.sync_state != static_cast<std::uint32_t>(sync_state)) {
        xrfb::ControlWriteGuard update{*control};
        control->sync_state = static_cast<std::uint32_t>(sync_state);
    }
    if (sync_state != xrfb::SyncState::active ||
        snapshot.target_app_fps_millihz < 10'000U ||
        snapshot.target_app_fps_millihz > 1'000'000U) {
        return std::nullopt;
    }
    return snapshot.target_app_fps_millihz;
}

// Losing a best-effort telemetry read is harmless. Losing the camera/schedule
// read is not: the camera hook restores the unmodified camera on failure, and
// capture previously interpreted that failure as mono. Use the writer lock as
// a rare fallback so these decisions always consume one coherent snapshot.
// Do not reuse an older snapshot: its eye may belong to the previous render.
// Call only outside an existing ControlWriteGuard on this block.
[[nodiscard]] bool read_frame_camera_control_snapshot(
    xrfb::ControlBlockV1& shared,
    xrfb::ControlBlockV1& snapshot
) noexcept {
    if (xrfb::try_read_control_snapshot(shared, snapshot)) {
        return true;
    }
    {
        xrfb::ControlWriteGuard snapshot_guard{shared};
        std::memcpy(&snapshot, &shared, sizeof(snapshot));
    }
    return xrfb::validate_control_block(snapshot);
}

[[nodiscard]] std::optional<xrfb::CameraPoseDelta>
read_live_camera_pose(
    std::uint64_t* const candidate_address = nullptr,
    CameraPoseSource* const source = nullptr,
    const xrfb::dlss::FrameTokenIdentity simulation_token = {}
) noexcept {
    auto* const shared = open_tracking_control_block();
    if (shared == nullptr) {
        return std::nullopt;
    }

    xrfb::ControlBlockV1 snapshot{};
    if (!read_frame_camera_control_snapshot(*shared, snapshot)) {
        return std::nullopt;
    }
    if (candidate_address != nullptr) {
        *candidate_address = xrfb::camera_test_candidate(snapshot);
    }
    const auto now = GetTickCount64();
    const auto previous_heartbeat = tracking_heartbeat.exchange(
        snapshot.host_heartbeat,
        std::memory_order_acq_rel
    );
    if (snapshot.host_heartbeat != previous_heartbeat) {
        tracking_heartbeat_ms.store(now, std::memory_order_release);
    }
    const auto last_update = tracking_heartbeat_ms.load(
        std::memory_order_acquire
    );
    if (snapshot.runtime_state != static_cast<std::uint32_t>(
            xrfb::RuntimeState::rendering
        ) || snapshot.host_heartbeat == 0U || now - last_update > 250U) {
        return std::nullopt;
    }

    const xrfb::TrackedPose openxr_pose{
        {
            snapshot.pose_orientation_xyzw[0],
            snapshot.pose_orientation_xyzw[1],
            snapshot.pose_orientation_xyzw[2],
            snapshot.pose_orientation_xyzw[3],
        },
        {
            snapshot.pose_position_xyz[0],
            snapshot.pose_position_xyz[1],
            snapshot.pose_position_xyz[2],
        },
    };
    float eye_offset_m{};
    auto frame_eye = xrfb::FrameEye::mono;
    const auto stereo =
        xrfb::is_alternating_stereo(snapshot.render_mode) &&
        snapshot.game_state == static_cast<std::uint32_t>(
            xrfb::GameState::driving
        );
    if (stereo) {
        const auto half_ipd = std::clamp(
            snapshot.effective_ipd_m * 0.5F,
            0.0F,
            0.1F
        );
        const auto right = simulation_token.valid
            ? (simulation_token.index & 1U) != 0U
            : snapshot.next_eye == static_cast<std::uint32_t>(xrfb::Eye::right);
        eye_offset_m = right ? half_ipd : -half_ipd;
        frame_eye = right ? xrfb::FrameEye::right : xrfb::FrameEye::left;
    }
    if (source != nullptr) {
        source->eye = frame_eye;
        source->render_id = snapshot.produced_render_id;
        source->stereo = stereo;
    }
    auto camera_pose = xrfb::openxr_pose_to_left_handed_camera(
        openxr_pose,
        snapshot.world_scale,
        eye_offset_m
    );
    if (camera_pose.has_value()) {
        camera_pose->tracking_generation = snapshot.host_heartbeat;
    }
    return camera_pose;
}

void publish_driver_camera_identity(
    const CameraPoseSource& source,
    const xrfb::CameraPoseDelta& pose
) noexcept {
    LARGE_INTEGER refresh{};
    QueryPerformanceCounter(&refresh);
    // CameraPoseDelta is left-handed for FH6. Convert its orientation back to
    // the OpenXR convention used by the compositor's late rewarp.
    const xrfb::QuaternionXyzw render_orientation{
        -pose.orientation_xyzw[0],
        -pose.orientation_xyzw[1],
        pose.orientation_xyzw[2],
        pose.orientation_xyzw[3],
    };
    auto full_orientation = render_orientation;
    auto full_pose_valid = false;
    AcquireSRWLockExclusive(&driver_reprojection_history_lock);
    if (xrfb::observe_reprojection_pose(
            driver_reprojection_history,
            pose.tracking_generation,
            render_orientation
        )) {
        full_orientation = xrfb::full_reprojection_render_orientation(
            driver_reprojection_history,
            render_orientation,
            full_pose_valid
        );
    }
    // Serialize writers through the entire odd/even sequence publication.
    // Otherwise two camera threads can make the sequence appear even while
    // either is still changing the identity fields.
    driver_camera_identity_sequence.fetch_add(
        1U,
        std::memory_order_acq_rel
    );
    driver_camera_identity_eye.store(
        static_cast<std::uint32_t>(source.eye),
        std::memory_order_relaxed
    );
    driver_camera_identity_eye_offset_m.store(
        pose.eye_offset_m,
        std::memory_order_relaxed
    );
    driver_camera_identity_render_id.store(
        source.render_id,
        std::memory_order_relaxed
    );
    driver_camera_identity_refresh_qpc.store(
        static_cast<std::uint64_t>(refresh.QuadPart),
        std::memory_order_relaxed
    );
    for (std::size_t component{}; component < render_orientation.size();
         ++component) {
        driver_camera_identity_render_orientation[component].store(
            render_orientation[component],
            std::memory_order_relaxed
        );
        driver_camera_identity_full_reprojection_orientation[component].store(
            full_orientation[component],
            std::memory_order_relaxed
        );
    }
    auto flags = static_cast<std::uint32_t>(
        xrfb::FrameCameraFlags::pose_valid
    );
    if (source.stereo) {
        flags |= static_cast<std::uint32_t>(
            xrfb::FrameCameraFlags::stereo
        );
    }
    if (full_pose_valid) {
        flags |= static_cast<std::uint32_t>(
            xrfb::FrameCameraFlags::full_reprojection_pose_valid
        );
    }
    driver_camera_identity_flags.store(flags, std::memory_order_relaxed);
    const auto published_sequence = driver_camera_identity_sequence.fetch_add(
        1U,
        std::memory_order_release
    ) + 1U;
    ReleaseSRWLockExclusive(&driver_reprojection_history_lock);
    if (source.simulation_token_valid) {
        AcquireSRWLockExclusive(&simulation_camera_lock);
        auto& record = simulation_cameras[
            source.simulation_token_index % simulation_cameras.size()
        ];
        if (record.present && record.source.simulation_token_index ==
                source.simulation_token_index &&
            record.source.render_id == source.render_id) {
            auto& identity = record.applied_identity;
            identity.sequence = published_sequence;
            identity.eye = source.eye;
            identity.eye_offset_m = pose.eye_offset_m;
            identity.render_id = source.render_id;
            identity.refresh_qpc = static_cast<std::uint64_t>(refresh.QuadPart);
            identity.flags = flags;
            identity.render_orientation_xyzw = render_orientation;
            identity.full_reprojection_orientation_xyzw = full_orientation;
        }
        ReleaseSRWLockExclusive(&simulation_camera_lock);
    }
    const auto applied_head_view = xrfb::make_row_vector_view_delta(pose);
    xrfb::dlss::publish_camera_identity(
        true,
        static_cast<std::uint32_t>(source.eye),
        source.render_id,
        published_sequence,
        static_cast<std::uint64_t>(refresh.QuadPart),
        0U,
        flags,
        {source.simulation_token_pointer, source.simulation_token_index,
         source.simulation_token_valid},
        applied_head_view ? &*applied_head_view : nullptr
    );
}

[[nodiscard]] CameraIdentitySnapshot
read_driver_camera_identity() noexcept {
    CameraIdentitySnapshot result{};
    for (std::uint32_t attempt{}; attempt < 8U; ++attempt) {
        const auto before = driver_camera_identity_sequence.load(
            std::memory_order_acquire
        );
        if ((before & 1U) != 0U) {
            continue;
        }
        result.eye = static_cast<xrfb::FrameEye>(
            driver_camera_identity_eye.load(std::memory_order_relaxed)
        );
        result.eye_offset_m = driver_camera_identity_eye_offset_m.load(
            std::memory_order_relaxed
        );
        result.render_id = driver_camera_identity_render_id.load(
            std::memory_order_relaxed
        );
        result.refresh_qpc = driver_camera_identity_refresh_qpc.load(
            std::memory_order_relaxed
        );
        result.flags = driver_camera_identity_flags.load(
            std::memory_order_relaxed
        );
        for (std::size_t component{};
             component < result.render_orientation_xyzw.size();
             ++component) {
            result.render_orientation_xyzw[component] =
                driver_camera_identity_render_orientation[component].load(
                    std::memory_order_relaxed
                );
            result.full_reprojection_orientation_xyzw[component] =
                driver_camera_identity_full_reprojection_orientation[component]
                    .load(std::memory_order_relaxed);
        }
        const auto after = driver_camera_identity_sequence.load(
            std::memory_order_acquire
        );
        if (before == after && (after & 1U) == 0U) {
            result.sequence = after;
            return result;
        }
    }
    return {};
}

[[nodiscard]] bool read_fh6_driver_pose(
    xrfb::CameraPoseDelta& pose,
    CameraPoseSource& source
) noexcept {
    const auto token = xrfb::dlss::current_simulation_frame_token();
    if (token.valid) {
        // Present can run between the two callbacks for this simulation frame.
        // Latch its eye and tracked pose once, independently of Present timing.
        AcquireSRWLockExclusive(&simulation_camera_lock);
        auto& record = simulation_cameras[token.index % simulation_cameras.size()];
        if (record.present && record.source.simulation_token_index == token.index) {
            pose = record.pose;
            source = record.source;
            ReleaseSRWLockExclusive(&simulation_camera_lock);
            return true;
        }
        const auto current = read_live_camera_pose(nullptr, &source, token);
        if (!current.has_value()) {
            ReleaseSRWLockExclusive(&simulation_camera_lock);
            return false;
        }
        const auto active = simulation_camera_authority_active.load(
            std::memory_order_relaxed
        );
        const auto token_delta = static_cast<std::uint32_t>(
            token.index - newest_camera_token
        );
        if (active && (token_delta == 0U || token_delta >= 0x80000000U)) {
            // An expired/out-of-order token cannot borrow a newer camera.
            ReleaseSRWLockExclusive(&simulation_camera_lock);
            return false;
        }
        source.render_id = (std::max)(
            source.render_id,
            active ? newest_camera_render_id + token_delta : std::uint64_t{1U}
        );
        newest_camera_token = token.index;
        newest_camera_render_id = source.render_id;
        source.simulation_token_pointer = token.pointer;
        source.simulation_token_index = token.index;
        source.simulation_token_valid = true;
        pose = *current;
        record = {};
        record.present = true;
        record.source = source;
        record.pose = pose;
        simulation_camera_authority_active.store(true, std::memory_order_release);
        ReleaseSRWLockExclusive(&simulation_camera_lock);
        return true;
    }
    if (simulation_camera_authority_active.load(std::memory_order_acquire)) {
        return false;
    }
    const auto current = read_live_camera_pose(nullptr, &source);
    if (!current.has_value()) {
        return false;
    }
    pose = *current;
    return true;
}

[[nodiscard]] CameraIdentitySnapshot read_present_camera_identity(
    const xrfb::dlss::FrameTokenIdentity token
) noexcept {
    CameraIdentitySnapshot result{};
    if (!token.valid) {
        return result;
    }
    AcquireSRWLockShared(&simulation_camera_lock);
    const auto& record = simulation_cameras[token.index % simulation_cameras.size()];
    if (record.present && record.source.simulation_token_index == token.index) {
        result = record.applied_identity;
    }
    ReleaseSRWLockShared(&simulation_camera_lock);
    return result;
}

void observe_fh6_driver_pose_applied(
    const xrfb::CameraPoseDelta& pose,
    const CameraPoseSource& source
) noexcept {
    publish_driver_camera_identity(source, pose);
}

[[nodiscard]] bool read_fh6_vertical_fov_degrees(
    float& vertical_fov_degrees
) noexcept {
    const auto* const shared = open_tracking_control_block();
    if (shared == nullptr) {
        return false;
    }
    xrfb::ControlBlockV1 snapshot{};
    if (!xrfb::try_read_control_snapshot(*shared, snapshot) ||
        snapshot.runtime_state != static_cast<std::uint32_t>(
            xrfb::RuntimeState::rendering
        ) || snapshot.host_heartbeat == 0U ||
        GetTickCount64() - tracking_heartbeat_ms.load(
            std::memory_order_acquire
        ) > 250U) {
        return false;
    }
    constexpr float radians_to_degrees = 57.29577951308232F;
    const auto raw_vertical =
        (snapshot.fov_left_right_up_down[2] -
         snapshot.fov_left_right_up_down[3]) * radians_to_degrees;
    const auto target = raw_vertical + std::clamp(
        snapshot.fov_offset_degrees,
        -50.0F,
        20.0F
    );
    if (!std::isfinite(target) || target <= 1.0F || target >= 179.0F) {
        return false;
    }
    vertical_fov_degrees = target;
    return true;
}

[[nodiscard]] float read_live_fov_offset_degrees() noexcept {
    const auto* const shared = open_tracking_control_block();
    if (shared == nullptr) {
        return 0.0F;
    }
    xrfb::ControlBlockV1 snapshot{};
    if (!xrfb::try_read_control_snapshot(*shared, snapshot) ||
        snapshot.runtime_state != static_cast<std::uint32_t>(
            xrfb::RuntimeState::rendering
        ) ||
        GetTickCount64() - tracking_heartbeat_ms.load(
            std::memory_order_acquire
        ) > 250U) {
        return 0.0F;
    }
    const auto chase_active = snapshot.supported_camera_kind ==
        static_cast<std::uint32_t>(xrfb::SupportedCameraKind::far_chase);
    // FollowCam projection buffers are not consistently present in the
    // rewrite candidates. Chase FOV is applied at the FollowCam vtable getter
    // instead of partially rewriting downstream render consumers.
    return chase_active
        ? 0.0F
        : std::clamp(snapshot.fov_offset_degrees, -50.0F, 20.0F);
}

[[nodiscard]] bool read_fh6_far_chase_fov_offset(
    float& offset_degrees
) noexcept {
    const auto* const shared = open_tracking_control_block();
    if (shared == nullptr) {
        return false;
    }
    xrfb::ControlBlockV1 snapshot{};
    if (!xrfb::try_read_control_snapshot(*shared, snapshot) ||
        snapshot.runtime_state != static_cast<std::uint32_t>(
            xrfb::RuntimeState::rendering
        ) || snapshot.supported_camera_kind != static_cast<std::uint32_t>(
            xrfb::SupportedCameraKind::far_chase
        )) {
        return false;
    }
    offset_degrees = std::clamp(
        snapshot.far_chase_fov_offset_degrees,
        0.0F,
        50.0F
    );
    return std::isfinite(offset_degrees);
}

[[nodiscard]] bool read_fh6_camera_motion(
    xrfb::Fh6CameraMotionStrength& strengths
) noexcept {
    const auto* const shared = open_tracking_control_block();
    xrfb::ControlBlockV1 snapshot{};
    if (shared == nullptr || !xrfb::try_read_control_snapshot(*shared, snapshot) ||
        snapshot.abi_minor < xrfb::fh6_camera_motion_abi_minor ||
        snapshot.runtime_state != static_cast<std::uint32_t>(xrfb::RuntimeState::rendering)) {
        return false;
    }
    strengths = snapshot.fh6_camera_motion;
    return true;
}

[[nodiscard]] float read_live_convergence_m() noexcept {
    const auto* const shared = open_tracking_control_block();
    if (shared == nullptr) {
        return 0.0F;
    }
    xrfb::ControlBlockV1 snapshot{};
    if (!xrfb::try_read_control_snapshot(*shared, snapshot) ||
        snapshot.runtime_state != static_cast<std::uint32_t>(
            xrfb::RuntimeState::rendering
        ) ||
        GetTickCount64() - tracking_heartbeat_ms.load(
            std::memory_order_acquire
        ) > 250U) {
        return 0.0F;
    }
    return std::clamp(snapshot.convergence_m, -0.5F, 0.5F);
}

void log_fh6_driver_message(const char* const message) noexcept {
    // Producers distinguish periodic diagnostics from essential events.
    log_essential_message("%s", message);
}

void restore_direct_camera_test_locked() noexcept {
    if (!direct_camera_test_written || direct_camera_test_address == 0U) {
        direct_camera_test_address = 0U;
        direct_camera_test_baseline.reset();
        direct_camera_test_written = false;
        return;
    }
    std::array<float, 12> current{};
    SIZE_T received{};
    if (ReadProcessMemory(
            GetCurrentProcess(),
            reinterpret_cast<const void*>(direct_camera_test_address),
            current.data(),
            sizeof(current),
            &received
        ) != FALSE && received == sizeof(current) &&
        current == direct_camera_test_last) {
        SIZE_T written{};
        (void)WriteProcessMemory(
            GetCurrentProcess(),
            reinterpret_cast<void*>(direct_camera_test_address),
            direct_camera_test_original.data(),
            sizeof(direct_camera_test_original),
            &written
        );
    }
    direct_camera_test_address = 0U;
    direct_camera_test_baseline.reset();
    direct_camera_test_written = false;
}

void apply_direct_camera_test(
    const std::uint64_t requested_address,
    const std::optional<xrfb::CameraPoseDelta>& pose
) noexcept {
    AcquireSRWLockExclusive(&direct_camera_test_lock);
    if (!pose.has_value() || requested_address == 0U) {
        restore_direct_camera_test_locked();
        ReleaseSRWLockExclusive(&direct_camera_test_lock);
        return;
    }

    const auto address = static_cast<std::uintptr_t>(requested_address);
    if (direct_camera_test_address != address) {
        restore_direct_camera_test_locked();
    }

    std::array<float, 16> values{};
    SIZE_T received{};
    if (ReadProcessMemory(
            GetCurrentProcess(),
            reinterpret_cast<const void*>(address),
            values.data(),
            sizeof(values),
            &received
        ) == FALSE || received != sizeof(values)) {
        ReleaseSRWLockExclusive(&direct_camera_test_lock);
        return;
    }

    std::array<float, 12> current{};
    std::copy_n(values.begin(), current.size(), current.begin());
    if (direct_camera_test_address == 0U ||
        !direct_camera_test_written || current != direct_camera_test_last) {
        const auto camera = xrfb::detect_packed_camera_record(values);
        if (!camera.has_value()) {
            ReleaseSRWLockExclusive(&direct_camera_test_lock);
            return;
        }
        direct_camera_test_address = address;
        direct_camera_test_original = current;
        direct_camera_test_baseline = *camera;
    }

    const auto adjusted = xrfb::apply_packed_camera_pose(
        *direct_camera_test_baseline,
        *pose
    );
    if (!adjusted.has_value()) {
        ReleaseSRWLockExclusive(&direct_camera_test_lock);
        return;
    }
    SIZE_T written{};
    if (WriteProcessMemory(
            GetCurrentProcess(),
            reinterpret_cast<void*>(address),
            adjusted->data(),
            sizeof(*adjusted),
            &written
        ) != FALSE && written == sizeof(*adjusted)) {
        direct_camera_test_last = *adjusted;
        direct_camera_test_written = true;
        const auto count = direct_camera_test_write_count.fetch_add(
            1U,
            std::memory_order_relaxed
        ) + 1U;
        if (count <= 16U || (count % 600U) == 0U) {
            log_message(
                "direct packed camera test write count=%llu address=0x%llX",
                static_cast<unsigned long long>(count),
                static_cast<unsigned long long>(requested_address)
            );
        }
    }
    ReleaseSRWLockExclusive(&direct_camera_test_lock);
}

[[nodiscard]] bool ensure_camera_shadow_buffer(
    ID3D12GraphicsCommandList* const command_list
) noexcept {
    if (camera_shadow_cpu.load(std::memory_order_acquire) != nullptr) {
        return true;
    }

    AcquireSRWLockExclusive(&camera_shadow_lock);
    if (camera_shadow_cpu.load(std::memory_order_relaxed) != nullptr) {
        ReleaseSRWLockExclusive(&camera_shadow_lock);
        return true;
    }
    if (camera_shadow_failed) {
        ReleaseSRWLockExclusive(&camera_shadow_lock);
        return false;
    }

    ID3D12Device* device{};
    auto result = command_list->GetDevice(
        __uuidof(ID3D12Device),
        reinterpret_cast<void**>(&device)
    );
    if (FAILED(result) || device == nullptr) {
        camera_shadow_failed = true;
        log_essential_message(
            "camera shadow buffer unavailable: GetDevice hr=0x%08X",
            static_cast<unsigned>(result)
        );
        ReleaseSRWLockExclusive(&camera_shadow_lock);
        return false;
    }

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    heap.CreationNodeMask = 1U;
    heap.VisibleNodeMask = 1U;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Width = camera_shadow_bytes;
    description.Height = 1U;
    description.DepthOrArraySize = 1U;
    description.MipLevels = 1U;
    description.SampleDesc.Count = 1U;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    result = device->CreateCommittedResource(
        &heap,
        D3D12_HEAP_FLAG_NONE,
        &description,
        D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr,
        IID_PPV_ARGS(&camera_shadow_resource)
    );
    device->Release();
    if (FAILED(result) || camera_shadow_resource == nullptr) {
        camera_shadow_failed = true;
        log_essential_message(
            "camera shadow buffer unavailable: CreateCommittedResource hr=0x%08X",
            static_cast<unsigned>(result)
        );
        ReleaseSRWLockExclusive(&camera_shadow_lock);
        return false;
    }

    void* mapped{};
    result = camera_shadow_resource->Map(0U, nullptr, &mapped);
    if (FAILED(result) || mapped == nullptr) {
        camera_shadow_failed = true;
        log_essential_message(
            "camera shadow buffer unavailable: Map hr=0x%08X",
            static_cast<unsigned>(result)
        );
        ReleaseSRWLockExclusive(&camera_shadow_lock);
        return false;
    }
    camera_shadow_resource->SetName(L"CheekyRender camera CBV ring");
    camera_shadow_gpu.store(
        camera_shadow_resource->GetGPUVirtualAddress(),
        std::memory_order_relaxed
    );
    camera_shadow_cpu.store(
        static_cast<std::byte*>(mapped),
        std::memory_order_release
    );
    log_message(
        "camera shadow buffer ready cpu=%p gpu=0x%llX bytes=%llu",
        mapped,
        static_cast<unsigned long long>(
            camera_shadow_gpu.load(std::memory_order_relaxed)
        ),
        static_cast<unsigned long long>(camera_shadow_bytes)
    );
    ReleaseSRWLockExclusive(&camera_shadow_lock);
    return true;
}

[[nodiscard]] bool camera_aspect_matches(
    const xrfb::PerspectiveMatrixMatch& projection
) noexcept {
    const auto width = active_render_width.load(std::memory_order_acquire);
    const auto height = active_render_height.load(std::memory_order_acquire);
    return width != 0U && height != 0U &&
        std::abs(
            projection.aspect_ratio -
            static_cast<float>(width) / static_cast<float>(height)
        ) <= 0.01F;
}

struct CameraShadowRefresh {
    bool transformed{};
    bool packed_camera{};
};

struct CameraBindingProfile {
    std::uint64_t copy_ticks{};
    std::uint64_t validate_ticks{};
    std::uint64_t transform_ticks{};
};

[[nodiscard]] std::uint64_t query_qpc_ticks() noexcept {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return counter.QuadPart >= 0
        ? static_cast<std::uint64_t>(counter.QuadPart)
        : 0U;
}

void publish_camera_identity(
    const CameraPoseSource& source,
    const xrfb::CameraPoseDelta& pose,
    const std::uint32_t transformed_bindings
) noexcept {
    camera_identity_sequence.fetch_add(1U, std::memory_order_acq_rel);
    camera_identity_eye.store(
        static_cast<std::uint32_t>(source.eye),
        std::memory_order_relaxed
    );
    camera_identity_eye_offset_m.store(
        pose.eye_offset_m,
        std::memory_order_relaxed
    );
    camera_identity_render_id.store(
        source.render_id,
        std::memory_order_relaxed
    );
    camera_identity_refresh_qpc.store(
        query_qpc_ticks(),
        std::memory_order_relaxed
    );
    camera_identity_transformed_bindings.store(
        transformed_bindings,
        std::memory_order_relaxed
    );
    auto flags = static_cast<std::uint32_t>(
        xrfb::FrameCameraFlags::pose_valid
    );
    if (source.stereo) {
        flags |= static_cast<std::uint32_t>(
            xrfb::FrameCameraFlags::stereo
        );
    }
    if (transformed_bindings != 0U) {
        flags |= static_cast<std::uint32_t>(
            xrfb::FrameCameraFlags::transformed_binding_present
        );
    }
    camera_identity_flags.store(flags, std::memory_order_relaxed);
    const auto published_sequence = camera_identity_sequence.fetch_add(
        1U,
        std::memory_order_release
    ) + 1U;
    xrfb::dlss::publish_camera_identity(
        false,
        static_cast<std::uint32_t>(source.eye),
        source.render_id,
        published_sequence,
        camera_identity_refresh_qpc.load(std::memory_order_relaxed),
        transformed_bindings,
        flags
    );
}

[[nodiscard]] CameraIdentitySnapshot read_camera_identity() noexcept {
    CameraIdentitySnapshot result{};
    for (std::uint32_t attempt{}; attempt < 8U; ++attempt) {
        const auto before = camera_identity_sequence.load(
            std::memory_order_acquire
        );
        if ((before & 1U) != 0U) {
            continue;
        }
        result.eye = static_cast<xrfb::FrameEye>(
            camera_identity_eye.load(std::memory_order_relaxed)
        );
        result.eye_offset_m = camera_identity_eye_offset_m.load(
            std::memory_order_relaxed
        );
        result.render_id = camera_identity_render_id.load(
            std::memory_order_relaxed
        );
        result.refresh_qpc = camera_identity_refresh_qpc.load(
            std::memory_order_relaxed
        );
        result.transformed_bindings =
            camera_identity_transformed_bindings.load(
                std::memory_order_relaxed
            );
        result.flags = camera_identity_flags.load(
            std::memory_order_relaxed
        );
        const auto after = camera_identity_sequence.load(
            std::memory_order_acquire
        );
        if (before == after && (after & 1U) == 0U) {
            result.sequence = after;
            return result;
        }
    }
    return {};
}

[[nodiscard]] CameraShadowRefresh refresh_camera_shadow_binding(
    const CameraShadowBinding& binding,
    const std::optional<xrfb::CameraPoseDelta>& pose,
    const float fov_offset_degrees,
    const float convergence_m,
    CameraBindingProfile* const profile = nullptr
) noexcept {
    if (binding.available < camera_shadow_slot_bytes) {
        return {};
    }
    auto stage_started = profile != nullptr ? query_qpc_ticks() : 0U;
    std::memcpy(
        binding.shadow_cpu,
        binding.original_cpu,
        camera_shadow_slot_bytes
    );
    if (profile != nullptr) {
        const auto finished = query_qpc_ticks();
        profile->copy_ticks += finished - stage_started;
    }
    if (!pose.has_value()) {
        return {};
    }

    stage_started = profile != nullptr ? query_qpc_ticks() : 0U;
    xrfb::Matrix4x4 world_view_projection{};
    xrfb::Matrix4x4 projection{};
    std::memcpy(
        world_view_projection.data(),
        binding.original_cpu,
        sizeof(world_view_projection)
    );
    std::memcpy(
        projection.data(),
        binding.original_cpu + binding.projection_offset,
        sizeof(projection)
    );
    const auto projection_match = xrfb::detect_perspective_matrix(
        projection
    );
    if (!projection_match.has_value() ||
        projection_match->convention !=
            xrfb::MatrixConvention::row_vector ||
        !camera_aspect_matches(*projection_match)) {
        if (profile != nullptr) {
            const auto finished = query_qpc_ticks();
            profile->validate_ticks += finished - stage_started;
        }
        return {};
    }
    if (profile != nullptr) {
        const auto finished = query_qpc_ticks();
        profile->validate_ticks += finished - stage_started;
        stage_started = finished;
    }
    const auto view_delta = xrfb::make_row_vector_view_delta(*pose);
    if (!view_delta.has_value()) {
        if (profile != nullptr) {
            const auto finished = query_qpc_ticks();
            profile->transform_ticks += finished - stage_started;
        }
        return {};
    }
    const auto fov_projection = xrfb::adjust_row_vector_vertical_fov(
        projection,
        fov_offset_degrees
    );
    const auto adjusted_projection = fov_projection.has_value()
        ? xrfb::adjust_row_vector_stereo_projection(
            *fov_projection,
            pose->eye_offset_m,
            convergence_m
        )
        : std::nullopt;
    const auto& eye_projection = adjusted_projection.has_value()
        ? *adjusted_projection
        : projection;
    const auto transformed = xrfb::apply_row_vector_camera_delta(
        world_view_projection,
        projection,
        *view_delta,
        eye_projection
    );
    bool changed{};
    bool packed_changed{};
    if (transformed.has_value()) {
        std::memcpy(
            binding.shadow_cpu,
            transformed->data(),
            sizeof(*transformed)
        );
        changed = true;
    }
    if (adjusted_projection.has_value()) {
        std::memcpy(
            binding.shadow_cpu + binding.projection_offset,
            adjusted_projection->data(),
            sizeof(*adjusted_projection)
        );
        changed = true;
    }

    const auto packed_offset =
        binding.projection_offset + packed_camera_from_projection;
    if (packed_offset + sizeof(float) * 16U <= binding.available) {
        std::array<float, 16> packed_values{};
        std::memcpy(
            packed_values.data(),
            binding.original_cpu + packed_offset,
            sizeof(packed_values)
        );
        const auto packed_camera = xrfb::detect_packed_camera_record(
            packed_values
        );
        if (packed_camera.has_value() &&
            std::abs(
                packed_camera->aspect_ratio -
                projection_match->aspect_ratio
            ) <= 0.01F) {
            const auto adjusted = xrfb::apply_packed_camera_pose(
                *packed_camera,
                *pose
            );
            if (adjusted.has_value()) {
                auto adjusted_values = *adjusted;
                if (adjusted_projection.has_value()) {
                    adjusted_values[14U] = 2.0F * std::atan(
                        1.0F / std::abs((*adjusted_projection)[5])
                    );
                }
                std::memcpy(
                    binding.shadow_cpu + packed_offset,
                    adjusted_values.data(),
                    sizeof(adjusted_values)
                );
                changed = true;
                packed_changed = true;
            }
        }
    }
    if (profile != nullptr) {
        const auto finished = query_qpc_ticks();
        profile->transform_ticks += finished - stage_started;
    }
    return {changed, packed_changed};
}

[[nodiscard]] bool begin_camera_command_list_recording(
    ID3D12GraphicsCommandList* const command_list
) noexcept {
    std::size_t cleared{};
    bool restarted{};
    AcquireSRWLockExclusive(&camera_binding_lock);
    for (std::size_t index{}; index < camera_command_list_count; ++index) {
        auto& state = camera_command_lists[index];
        if (state.command_list == command_list && state.submitted) {
            restarted = true;
            cleared = state.bindings.size();
            state.bindings.clear();
            state.submitted = false;
            break;
        }
    }
    ReleaseSRWLockExclusive(&camera_binding_lock);
    if (cleared != 0U) {
        const auto generation = camera_binding_clear_count.fetch_add(
            1U,
            std::memory_order_relaxed
        ) + 1U;
        if (generation <= 16U || (generation % 4096U) == 0U) {
            log_message(
                "camera bindings cleared generation=%llu commandList=%p bindings=%zu",
                static_cast<unsigned long long>(generation),
                static_cast<void*>(command_list),
                cleared
            );
        }
    }
    if (restarted) {
        if (auto* const entry = find_vrs_command_list(command_list);
            entry != nullptr) {
            entry->bound_mask.store(nullptr, std::memory_order_release);
            entry->recorded_vrs.store(false, std::memory_order_release);
            entry->pass_eligible.store(false, std::memory_order_release);
            entry->target_width.store(0U, std::memory_order_release);
            entry->target_height.store(0U, std::memory_order_release);
        }
    }
    return restarted;
}

[[nodiscard]] bool register_camera_shadow_binding(
    ID3D12GraphicsCommandList* const command_list,
    const CameraShadowBinding& binding
) noexcept {
    bool registered{};
    std::size_t cleared{};
    AcquireSRWLockExclusive(&camera_binding_lock);
    CommandListCameraState* state{};
    for (std::size_t index{}; index < camera_command_list_count; ++index) {
        if (camera_command_lists[index].command_list == command_list) {
            state = &camera_command_lists[index];
            break;
        }
    }
    if (state == nullptr &&
        camera_command_list_count < camera_command_lists.size()) {
        const auto state_index = camera_command_list_count++;
        state = &camera_command_lists[state_index];
        state->command_list = command_list;
        camera_command_list_keys[state_index].store(
            command_list,
            std::memory_order_release
        );
        camera_command_list_key_count.store(
            camera_command_list_count,
            std::memory_order_release
        );
    }
    if (state != nullptr) {
        if (state->submitted) {
            cleared = state->bindings.size();
            state->bindings.clear();
            state->submitted = false;
        }
        try {
            state->bindings.push_back(binding);
            registered = true;
        } catch (...) {
            log_essential_message(
                "camera binding registration failed commandList=%p",
                static_cast<void*>(command_list)
            );
        }
    }
    ReleaseSRWLockExclusive(&camera_binding_lock);
    if (cleared != 0U) {
        const auto generation = camera_binding_clear_count.fetch_add(
            1U,
            std::memory_order_relaxed
        ) + 1U;
        if (generation <= 16U || (generation % 4096U) == 0U) {
            log_message(
                "camera bindings cleared generation=%llu commandList=%p bindings=%zu",
                static_cast<unsigned long long>(generation),
                static_cast<void*>(command_list),
                cleared
            );
        }
    }
    return registered;
}

[[nodiscard]] bool submission_contains_camera_command_list(
    const UINT command_list_count,
    ID3D12CommandList* const* const command_lists
) noexcept {
    if (command_list_count == 0U || command_lists == nullptr) {
        return false;
    }
    const auto tracked_count = camera_command_list_key_count.load(
        std::memory_order_acquire
    );
    for (UINT submitted{}; submitted < command_list_count; ++submitted) {
        const auto* const command_list = command_lists[submitted];
        for (std::size_t tracked{}; tracked < tracked_count; ++tracked) {
            if (camera_command_list_keys[tracked].load(
                    std::memory_order_relaxed
                ) == command_list) {
                return true;
            }
        }
    }
    return false;
}

void refresh_submitted_camera_bindings(
    const UINT command_list_count,
    ID3D12CommandList* const* const command_lists
) noexcept {
    if (engine_camera_owns_view()) {
        // FH6's supported camera hook already applies pose and eye offset.
        // Do not apply a second live pose when its GPU work is submitted.
        return;
    }
    if (!submission_contains_camera_command_list(
            command_list_count,
            command_lists
        )) {
        return;
    }
    const auto refresh_started = (xrfb::performance_diagnostics_enabled() ? query_qpc_ticks() : 0U);
    auto input_started = refresh_started;
    std::uint64_t direct_candidate{};
    CameraPoseSource pose_source{};
    const auto runtime_active = camera_transform_active.load(
            std::memory_order_acquire
        ) ||
        (!camera_state_classified.load(std::memory_order_acquire) &&
         host_active_signal());
    const auto pose = runtime_active
        ? read_live_camera_pose(&direct_candidate, &pose_source)
        : std::optional<xrfb::CameraPoseDelta>{};
    const auto fov_offset_degrees = runtime_active
        ? read_live_fov_offset_degrees()
        : 0.0F;
    const auto convergence_m = runtime_active
        ? read_live_convergence_m()
        : 0.0F;
    apply_direct_camera_test(direct_candidate, pose);
    const auto input_finished = (xrfb::performance_diagnostics_enabled() ? query_qpc_ticks() : 0U);
    const auto input_ticks = input_finished - input_started;
    std::uint64_t inspected{};
    std::uint64_t transformed{};
    std::uint64_t packed_transformed{};
    CameraBindingProfile binding_profile{};
    const auto lock_wait_started = (xrfb::performance_diagnostics_enabled() ? query_qpc_ticks() : 0U);
    AcquireSRWLockExclusive(&camera_binding_lock);
    const auto lock_acquired = (xrfb::performance_diagnostics_enabled() ? query_qpc_ticks() : 0U);
    for (UINT submitted{}; submitted < command_list_count; ++submitted) {
        for (std::size_t state_index{};
             state_index < camera_command_list_count;
             ++state_index) {
            auto& state = camera_command_lists[state_index];
            if (state.command_list != command_lists[submitted]) {
                continue;
            }
            for (const auto& binding : state.bindings) {
                const auto result = refresh_camera_shadow_binding(
                    binding,
                    pose,
                    fov_offset_degrees,
                    convergence_m,
                    xrfb::performance_diagnostics_enabled() ? &binding_profile : nullptr
                );
                if (result.transformed) {
                    ++transformed;
                }
                if (result.packed_camera) {
                    ++packed_transformed;
                }
                ++inspected;
            }
            state.submitted = true;
            break;
        }
    }
    ReleaseSRWLockExclusive(&camera_binding_lock);
    const auto refresh_finished = (xrfb::performance_diagnostics_enabled() ? query_qpc_ticks() : 0U);
    const auto lock_wait_ticks = lock_acquired - lock_wait_started;
    const auto total_ticks = refresh_finished - refresh_started;

    if (pose.has_value()) {
        publish_camera_identity(
            pose_source,
            *pose,
            static_cast<std::uint32_t>(std::min<std::uint64_t>(
                transformed,
                std::numeric_limits<std::uint32_t>::max()
            ))
        );
    }

    if (!xrfb::performance_diagnostics_enabled()) return;

    camera_profile_total_ticks.fetch_add(
        total_ticks,
        std::memory_order_relaxed
    );
    camera_profile_input_ticks.fetch_add(
        input_ticks,
        std::memory_order_relaxed
    );
    camera_profile_lock_wait_ticks.fetch_add(
        lock_wait_ticks,
        std::memory_order_relaxed
    );
    camera_profile_copy_ticks.fetch_add(
        binding_profile.copy_ticks,
        std::memory_order_relaxed
    );
    camera_profile_validate_ticks.fetch_add(
        binding_profile.validate_ticks,
        std::memory_order_relaxed
    );
    camera_profile_transform_ticks.fetch_add(
        binding_profile.transform_ticks,
        std::memory_order_relaxed
    );
    camera_profile_bindings.fetch_add(
        inspected,
        std::memory_order_relaxed
    );
    camera_profile_transformed.fetch_add(
        transformed,
        std::memory_order_relaxed
    );
    camera_profile_samples.fetch_add(1U, std::memory_order_relaxed);
    const auto interval_sample = camera_profile_interval_samples.fetch_add(
        1U,
        std::memory_order_relaxed
    ) + 1U;

    if (pose.has_value() && inspected != 0U) {
        const auto refresh = camera_tracking_refresh_count.fetch_add(
            1U,
            std::memory_order_relaxed
        ) + 1U;
        if (refresh <= 16U || (refresh % 600U) == 0U) {
            log_message(
                "camera bindings refreshed count=%llu bindings=%llu transformed=%llu packed=%llu tracking=live",
                static_cast<unsigned long long>(refresh),
                static_cast<unsigned long long>(inspected),
                static_cast<unsigned long long>(transformed),
                static_cast<unsigned long long>(packed_transformed)
            );
        }
    }
    camera_refresh_qpc_ticks.fetch_add(
        total_ticks,
        std::memory_order_relaxed
    );
    if ((interval_sample % 600U) == 0U) {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        const auto samples = camera_profile_interval_samples.exchange(
            0U,
            std::memory_order_relaxed
        );
        const auto interval_total = camera_profile_total_ticks.exchange(
            0U,
            std::memory_order_relaxed
        );
        const auto interval_input = camera_profile_input_ticks.exchange(
            0U,
            std::memory_order_relaxed
        );
        const auto interval_lock = camera_profile_lock_wait_ticks.exchange(
            0U,
            std::memory_order_relaxed
        );
        const auto interval_copy = camera_profile_copy_ticks.exchange(
            0U,
            std::memory_order_relaxed
        );
        const auto interval_validate =
            camera_profile_validate_ticks.exchange(
                0U,
                std::memory_order_relaxed
            );
        const auto interval_transform =
            camera_profile_transform_ticks.exchange(
                0U,
                std::memory_order_relaxed
            );
        const auto interval_bindings = camera_profile_bindings.exchange(
            0U,
            std::memory_order_relaxed
        );
        const auto interval_transformed =
            camera_profile_transformed.exchange(
                0U,
                std::memory_order_relaxed
            );
        const auto measured = interval_input + interval_lock +
            interval_copy + interval_validate + interval_transform;
        const auto interval_other = interval_total > measured
            ? interval_total - measured
            : 0U;
        const auto tick_to_us = frequency.QuadPart > 0
            ? 1'000'000.0 / static_cast<double>(frequency.QuadPart)
            : 0.0;
        const auto divisor = samples != 0U
            ? static_cast<double>(samples)
            : 1.0;
        log_message(
            "camera profile samples=%llu avg_us total=%.3f input=%.3f lock=%.3f copy=%.3f validate=%.3f transform=%.3f other=%.3f bindings=%.2f transformed=%.2f",
            static_cast<unsigned long long>(samples),
            static_cast<double>(interval_total) * tick_to_us / divisor,
            static_cast<double>(interval_input) * tick_to_us / divisor,
            static_cast<double>(interval_lock) * tick_to_us / divisor,
            static_cast<double>(interval_copy) * tick_to_us / divisor,
            static_cast<double>(interval_validate) * tick_to_us / divisor,
            static_cast<double>(interval_transform) * tick_to_us / divisor,
            static_cast<double>(interval_other) * tick_to_us / divisor,
            static_cast<double>(interval_bindings) / divisor,
            static_cast<double>(interval_transformed) / divisor
        );
    }
}

[[nodiscard]] D3D12_GPU_VIRTUAL_ADDRESS redirect_camera_cbv(
    ID3D12GraphicsCommandList* const command_list,
    const UINT root_parameter,
    const D3D12_GPU_VIRTUAL_ADDRESS original_address,
    const std::byte* const original_cpu,
    const std::size_t available,
    const std::size_t projection_offset,
    const xrfb::PerspectiveMatrixMatch& projection_match
) noexcept {
    if (root_parameter != 0U || projection_offset != 0x40U ||
        projection_match.convention != xrfb::MatrixConvention::row_vector ||
        available < camera_shadow_slot_bytes ||
        !camera_aspect_matches(projection_match) ||
        !ensure_camera_shadow_buffer(command_list)) {
        return original_address;
    }

    const auto allocation = camera_shadow_next_offset.fetch_add(
        camera_shadow_slot_bytes,
        std::memory_order_relaxed
    );
    const auto offset = allocation & (camera_shadow_bytes - 1U);
    CameraShadowBinding binding{
        original_cpu,
        camera_shadow_cpu.load(std::memory_order_acquire) + offset,
        original_address,
        camera_shadow_gpu.load(std::memory_order_relaxed) + offset,
        available,
        projection_offset,
    };
    const auto transform_now = camera_transform_active.load(
        std::memory_order_acquire
    );
    (void)refresh_camera_shadow_binding(
        binding,
        transform_now
            ? read_live_camera_pose()
            : std::optional<xrfb::CameraPoseDelta>{},
        transform_now ? read_live_fov_offset_degrees() : 0.0F,
        transform_now ? read_live_convergence_m() : 0.0F
    );
    if (!register_camera_shadow_binding(command_list, binding)) {
        return original_address;
    }

    const auto registered = camera_redirect_count.fetch_add(
        1U,
        std::memory_order_relaxed
    ) + 1U;
    if (registered <= 16U || (registered % 4096U) == 0U) {
        log_message(
            "camera CBV registered count=%llu commandList=%p original=0x%llX shadow=0x%llX aspect=%.6f",
            static_cast<unsigned long long>(registered),
            static_cast<void*>(command_list),
            static_cast<unsigned long long>(binding.original_gpu),
            static_cast<unsigned long long>(binding.shadow_gpu),
            projection_match.aspect_ratio
        );
    }
    return binding.shadow_gpu;
}

[[nodiscard]] D3D12_GPU_VIRTUAL_ADDRESS observe_root_constant_buffer(
    ID3D12GraphicsCommandList* const command_list,
    const UINT root_parameter,
    const D3D12_GPU_VIRTUAL_ADDRESS address
) noexcept {
    if (engine_camera_owns_view()) {
        // Preserve the engine's camera buffers and their own GPU lifetime.
        // Matching a perspective matrix does not establish that this is the
        // main view, nor which camera update produced its pixels.
        return address;
    }
    // FH6 records and later reuses camera command lists while it is still on
    // title/loading screens.  Discover the exact validated binding whenever
    // a host exists, but keep pose/FOV transforms gated to driving in the
    // submission refresh path.  Waiting for GameState::driving here makes a
    // cold launch miss those reusable lists until the host is restarted.
    if (!host_active_signal() || root_parameter != 0U) {
        return address;
    }
    // A submitted camera list only needs clearing when root slot zero is next
    // recorded. Avoid taking camera_binding_lock for every unrelated root-CBV
    // write in every command list.
    (void)begin_camera_command_list_recording(command_list);
    const auto binding = root_cbv_count.fetch_add(
        1U,
        std::memory_order_relaxed
    ) + 1U;
    const auto* const mapping = find_upload_mapping(address);
    if (mapping == nullptr) {
        return address;
    }

    const auto resource_offset = address - mapping->gpu;
    const auto available = static_cast<std::size_t>(std::min<std::uint64_t>(
        camera_shadow_slot_bytes,
        mapping->bytes - resource_offset
    ));
    constexpr std::size_t projection_offset = 0x40U;
    if (available < camera_shadow_slot_bytes) {
        return address;
    }
    const auto* const cpu = mapping->cpu + resource_offset;
    if (!readable_range(cpu, available)) {
        return address;
    }

    std::array<float, 16> matrix{};
    std::memcpy(
        matrix.data(),
        cpu + projection_offset,
        sizeof(matrix)
    );
    const auto projection = xrfb::detect_perspective_matrix(matrix);
    if (!projection.has_value()) {
        return address;
    }

    const auto match = projection_cbv_count.fetch_add(
        1U,
        std::memory_order_relaxed
    ) + 1U;
    if (match <= 256U || (match % 4096U) == 0U) {
        log_message(
            "d3d12 root-cbv projection match=%llu binding=%llu commandList=%p root=%u cbvGpu=0x%llX resourceGpu=0x%llX resourceOffset=0x%llX matrixOffset=0x%zX cpu=%p aspect=%.6f convention=%s",
            static_cast<unsigned long long>(match),
            static_cast<unsigned long long>(binding),
            static_cast<void*>(command_list),
            root_parameter,
            static_cast<unsigned long long>(address),
            static_cast<unsigned long long>(mapping->gpu),
            static_cast<unsigned long long>(resource_offset),
            projection_offset,
            static_cast<const void*>(cpu + projection_offset),
            projection->aspect_ratio,
            projection->convention == xrfb::MatrixConvention::row_vector
                ? "row"
                : "column"
        );
    }
    const auto forwarded_address = redirect_camera_cbv(
        command_list,
        root_parameter,
        address,
        cpu,
        available,
        projection_offset,
        *projection
    );
    return forwarded_address;
}

[[nodiscard]] const GraphicsCommandListProbe*
find_graphics_command_list_probe(
    ID3D12GraphicsCommandList* const command_list
) noexcept {
    if (command_list == nullptr) {
        return nullptr;
    }
    auto** const vtable = *reinterpret_cast<void***>(command_list);
    const auto key=reinterpret_cast<std::uintptr_t>(vtable);
    auto bucket=((key>>4U)^(key>>12U))&(command_probe_bucket_count-1U);
    for(std::size_t i=0;i<command_probe_bucket_count;++i) {
        const auto index=command_probe_buckets[bucket].load(std::memory_order_acquire);
        if(!index)break;
        const auto* probe=&graphics_command_list_probes[index-1U];
        if(probe->vtable==vtable)return probe;
        bucket=(bucket+1U)&(command_probe_bucket_count-1U);
    }
    // Reset may have installed a new per-object table whose unchanged slots
    // still point at our hooks. Preserve this object's prior forwarding chain
    // until the new table has been registered, instead of guessing its variant.
    if(auto* entry=find_vrs_command_list(command_list))
        return entry->forwarding_probe.load(std::memory_order_acquire);
    return nullptr;
}

// Shadow-only additional slots use this same per-vtable original registry.
// The slot is patched only once and only after a non-null original is published.
template<class Fn,UINT Slot> Fn shadow_original(ID3D12GraphicsCommandList* list) noexcept {
    const auto* probe=find_graphics_command_list_probe(list);
    void* raw=probe ? probe->shadow_originals[Slot] : nullptr;
    if(!raw)raw=shadow_fallback_originals[Slot];
    return reinterpret_cast<Fn>(raw);
}

__declspec(guard(nocf)) void STDMETHODCALLTYPE probe_shadow_slot_11(ID3D12GraphicsCommandList* l,ID3D12PipelineState* p) {
    using Fn=void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,ID3D12PipelineState*);
    const auto original=shadow_original<Fn,11U>(l);
    if(!original || original==&probe_shadow_slot_11) {
        log_essential_message("shadow command forwarding unavailable slot=11");return;
    }
    original(l,p);
    refresh_d3d12_graphics_command_list_probe(l,find_graphics_command_list_probe(l));
    xrfb::afw::shadow_capture::on_clear(l,p);
}

__declspec(guard(nocf)) void STDMETHODCALLTYPE probe_shadow_slot_25(ID3D12GraphicsCommandList* l,ID3D12PipelineState* p) {
    using Fn=void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,ID3D12PipelineState*);
    const auto original=shadow_original<Fn,25U>(l);
    if(!original || original==&probe_shadow_slot_25) {
        log_essential_message("shadow command forwarding unavailable slot=25");return;
    }
    const auto* inherited=find_graphics_command_list_probe(l);
    auto* selected=xrfb::afw::history::select_pipeline(l,p);
    original(l,selected);
    refresh_d3d12_graphics_command_list_probe(l,inherited);
    xrfb::afw::shadow_capture::on_pipeline(l,selected);
}

__declspec(guard(nocf)) void STDMETHODCALLTYPE probe_shadow_slot_26(ID3D12GraphicsCommandList* l,UINT n,const D3D12_RESOURCE_BARRIER* b) {
    using Fn=void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,UINT,const D3D12_RESOURCE_BARRIER*);
    const auto original=shadow_original<Fn,26U>(l);
    if(!original || original==&probe_shadow_slot_26) {
        log_essential_message("shadow command forwarding unavailable slot=26");return;
    }
    original(l,n,b);
    xrfb::fh6::packed_motion::on_barriers(l,n,b);
    xrfb::afw::shadow_capture::on_barriers(l,n,b);
    xrfb::afw::pipeline_capture::on_barriers(l,n,b,_ReturnAddress());
}

__declspec(guard(nocf)) void STDMETHODCALLTYPE probe_shadow_slot_28(ID3D12GraphicsCommandList* l,UINT n,ID3D12DescriptorHeap* const* h) {
    using Fn=void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,UINT,ID3D12DescriptorHeap* const*);
    const auto original=shadow_original<Fn,28U>(l);
    if(!original || original==&probe_shadow_slot_28) {
        log_essential_message("shadow command forwarding unavailable slot=28");return;
    }
    original(l,n,h);
    xrfb::afw::shadow_capture::on_heaps(l,n,h);
}

__declspec(guard(nocf)) void STDMETHODCALLTYPE probe_shadow_slot_29(ID3D12GraphicsCommandList* l,ID3D12RootSignature* r) {
    using Fn=void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,ID3D12RootSignature*);
    const auto original=shadow_original<Fn,29U>(l);
    if(!original || original==&probe_shadow_slot_29) {
        log_essential_message("shadow command forwarding unavailable slot=29");return;
    }
    const auto* inherited=find_graphics_command_list_probe(l);
    original(l,r);
    refresh_d3d12_graphics_command_list_probe(l,inherited);
    xrfb::afw::shadow_capture::on_signature(l,false,r);
    xrfb::afw::pipeline_capture::on_signature(l,r);
}

__declspec(guard(nocf)) void STDMETHODCALLTYPE probe_shadow_slot_30(ID3D12GraphicsCommandList* l,ID3D12RootSignature* r) {
    using Fn=void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,ID3D12RootSignature*);
    const auto original=shadow_original<Fn,30U>(l);
    if(!original || original==&probe_shadow_slot_30) {
        log_essential_message("shadow command forwarding unavailable slot=30");return;
    }
    const auto* inherited=find_graphics_command_list_probe(l);
    original(l,r);
    refresh_d3d12_graphics_command_list_probe(l,inherited);
    xrfb::afw::shadow_capture::on_signature(l,true,r);
}

__declspec(guard(nocf)) void STDMETHODCALLTYPE probe_shadow_slot_31(ID3D12GraphicsCommandList* l,UINT p,D3D12_GPU_DESCRIPTOR_HANDLE h) {
    using Fn=void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,UINT,D3D12_GPU_DESCRIPTOR_HANDLE);
    const auto original=shadow_original<Fn,31U>(l);
    if(!original || original==&probe_shadow_slot_31) {
        log_essential_message("shadow command forwarding unavailable slot=31");return;
    }
    original(l,p,h);
    xrfb::afw::shadow_capture::on_table(l,false,p,h);
    xrfb::afw::pipeline_capture::on_table(l,p,h);
}

__declspec(guard(nocf)) void STDMETHODCALLTYPE probe_shadow_slot_32(ID3D12GraphicsCommandList* l,UINT p,D3D12_GPU_DESCRIPTOR_HANDLE h) {
    using Fn=void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,UINT,D3D12_GPU_DESCRIPTOR_HANDLE);
    const auto original=shadow_original<Fn,32U>(l);
    if(!original || original==&probe_shadow_slot_32) {
        log_essential_message("shadow command forwarding unavailable slot=32");return;
    }
    original(l,p,h);
    xrfb::afw::shadow_capture::on_table(l,true,p,h);
}

__declspec(guard(nocf)) void STDMETHODCALLTYPE probe_shadow_slot_33(ID3D12GraphicsCommandList* l,UINT p,UINT v,UINT o) {
    using Fn=void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,UINT,UINT,UINT);
    const auto original=shadow_original<Fn,33U>(l);
    if(!original || original==&probe_shadow_slot_33) {
        log_essential_message("shadow command forwarding unavailable slot=33");return;
    }
    original(l,p,v,o);
    xrfb::afw::shadow_capture::on_constants(l,false,p,1,&v,o);
}

__declspec(guard(nocf)) void STDMETHODCALLTYPE probe_shadow_slot_34(ID3D12GraphicsCommandList* l,UINT p,UINT v,UINT o) {
    using Fn=void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,UINT,UINT,UINT);
    const auto original=shadow_original<Fn,34U>(l);
    if(!original || original==&probe_shadow_slot_34) {
        log_essential_message("shadow command forwarding unavailable slot=34");return;
    }
    original(l,p,v,o);
    xrfb::afw::shadow_capture::on_constants(l,true,p,1,&v,o);
}

__declspec(guard(nocf)) void STDMETHODCALLTYPE probe_shadow_slot_35(ID3D12GraphicsCommandList* l,UINT p,UINT n,const void* v,UINT o) {
    using Fn=void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,UINT,UINT,const void*,UINT);
    const auto original=shadow_original<Fn,35U>(l);
    if(!original || original==&probe_shadow_slot_35) {
        log_essential_message("shadow command forwarding unavailable slot=35");return;
    }
    original(l,p,n,v,o);
    xrfb::afw::shadow_capture::on_constants(l,false,p,n,v,o);
}

__declspec(guard(nocf)) void STDMETHODCALLTYPE probe_shadow_slot_36(ID3D12GraphicsCommandList* l,UINT p,UINT n,const void* v,UINT o) {
    using Fn=void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,UINT,UINT,const void*,UINT);
    const auto original=shadow_original<Fn,36U>(l);
    if(!original || original==&probe_shadow_slot_36) {
        log_essential_message("shadow command forwarding unavailable slot=36");return;
    }
    original(l,p,n,v,o);
    xrfb::afw::shadow_capture::on_constants(l,true,p,n,v,o);
}

__declspec(guard(nocf)) void STDMETHODCALLTYPE probe_shadow_slot_37(ID3D12GraphicsCommandList* l,UINT p,D3D12_GPU_VIRTUAL_ADDRESS a) {
    using Fn=void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,UINT,D3D12_GPU_VIRTUAL_ADDRESS);
    const auto original=shadow_original<Fn,37U>(l);
    if(!original || original==&probe_shadow_slot_37) {
        log_essential_message("shadow command forwarding unavailable slot=37");return;
    }
    original(l,p,a);
    xrfb::afw::shadow_capture::on_cbv(l,false,p,a);
}

__declspec(guard(nocf)) void STDMETHODCALLTYPE probe_shadow_slot_14(ID3D12GraphicsCommandList* l,UINT x,UINT y,UINT z) {
    using Fn=void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,UINT,UINT,UINT);
    const auto original=shadow_original<Fn,14U>(l);
    if(!original || original==&probe_shadow_slot_14) {
        log_essential_message("shadow command forwarding unavailable slot=14");return;
    }
    xrfb::afw::history::before_dispatch(l,x,y,z);
    if(xrfb::afw::shadow_capture::command_hook_mask() & 8U) xrfb::afw::shadow_capture::on_before(l,true);
    original(l,x,y,z);
    if(xrfb::afw::shadow_capture::command_hook_mask() & 8U) xrfb::afw::shadow_capture::on_after(l);
    xrfb::afw::history::after_dispatch(l);
}

__declspec(guard(nocf)) void STDMETHODCALLTYPE probe_shadow_slot_80(ID3D12GraphicsCommandList7* l,UINT n,const D3D12_BARRIER_GROUP* groups) {
    using Fn=void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList7*,UINT,const D3D12_BARRIER_GROUP*);
    auto* base=static_cast<ID3D12GraphicsCommandList*>(l);
    const auto original=shadow_original<Fn,80U>(base);
    if(!original || original==&probe_shadow_slot_80) {
        log_essential_message("shadow command forwarding unavailable slot=80");return;
    }
    original(l,n,groups);
    xrfb::afw::shadow_capture::on_enhanced(base,n,groups);
}

void clear_game_vrs_binding(VrsCommandListEntry& entry) noexcept {
    // Most draws have no mask to clear. Recording is owned by this command
    // list's thread, so avoid a locked exchange on the already-empty path.
    if (entry.bound_mask.load(std::memory_order_acquire) == nullptr) {
        return;
    }
    if (entry.bound_mask.exchange(nullptr, std::memory_order_acq_rel) ==
            nullptr ||
        entry.command_list5 == nullptr) {
        return;
    }
    entry.command_list5->RSSetShadingRate(
        D3D12_SHADING_RATE_1X1,
        nullptr
    );
    entry.command_list5->RSSetShadingRateImage(nullptr);
}

void apply_game_vrs_before_draw(
    ID3D12GraphicsCommandList* const command_list, const bool indirect = false
) noexcept {
    const bool diagnostic_enabled = xrfb::performance_diagnostics_enabled() &&
        game_vrs_runtime_enabled.load(std::memory_order_relaxed);
    auto* const entry = find_vrs_command_list(command_list);
    if (entry == nullptr || entry->command_list5 == nullptr) {
        if (diagnostic_enabled) vrs_untracked_draws.fetch_add(1U, std::memory_order_relaxed);
        return;
    }
    if (diagnostic_enabled) {
        const auto index = static_cast<unsigned>(entry->diagnostic_decision);
        vrs_draw_counts[index].fetch_add(1U, std::memory_order_relaxed);
        if (!vrs_sample_ready[index].load(std::memory_order_relaxed) && TryAcquireSRWLockExclusive(&vrs_diagnostic_lock)) {
            if (!vrs_sample_ready[index].load(std::memory_order_relaxed)) {
                vrs_diagnostic_samples[index] = entry->diagnostic;
                vrs_sample_ready[index].store(true, std::memory_order_relaxed);
            }
            ReleaseSRWLockExclusive(&vrs_diagnostic_lock);
        }
    }
    if (!game_vrs_runtime_enabled.load(std::memory_order_acquire) ||
        !entry->pass_eligible.load(std::memory_order_acquire)) {
        clear_game_vrs_binding(*entry);
        return;
    }

    const auto width = entry->target_width.load(std::memory_order_acquire);
    const auto height = entry->target_height.load(std::memory_order_acquire);
    auto* mask = entry->bound_mask.load(std::memory_order_acquire);
    if (mask == nullptr) {
        mask = ensure_game_vrs_mask_for_target(width, height);
    }
    if (mask == nullptr) {
        if (diagnostic_enabled) vrs_missing_mask.fetch_add(1U, std::memory_order_relaxed);
        clear_game_vrs_binding(*entry);
        return;
    }

    const D3D12_SHADING_RATE_COMBINER combiners[]{
        D3D12_SHADING_RATE_COMBINER_PASSTHROUGH,
        D3D12_SHADING_RATE_COMBINER_MAX,
    };
    // Reassert immediately before every draw. FH6 can set its own shading-rate
    // state between draws, so binding only from OMSetRenderTargets is unsafe.
    entry->command_list5->RSSetShadingRate(
        D3D12_SHADING_RATE_1X1,
        combiners
    );
    entry->command_list5->RSSetShadingRateImage(mask);
    entry->bound_mask.store(mask, std::memory_order_release);
    entry->recorded_vrs.store(true, std::memory_order_release);
    if (diagnostic_enabled)
        (indirect ? vrs_masked_indirect : vrs_masked_direct).fetch_add(1U, std::memory_order_relaxed);
}

[[nodiscard]] const void* resolve_upload_constants(const D3D12_GPU_VIRTUAL_ADDRESS address) noexcept {
    const auto* const mapping = find_upload_mapping(address);
    return mapping && mapping->bytes - (address - mapping->gpu) >= 64U
        ? mapping->cpu + (address - mapping->gpu) : nullptr;
}

void STDMETHODCALLTYPE probe_draw_instanced(
    ID3D12GraphicsCommandList* const command_list,
    const UINT vertex_count_per_instance,
    const UINT instance_count,
    const UINT start_vertex_location,
    const UINT start_instance_location
) {
    if(xrfb::afw::shadow_capture::command_hook_mask() & 8U)
        xrfb::afw::shadow_capture::on_before(command_list,false);
    apply_game_vrs_before_draw(command_list);
    const auto* const probe = find_graphics_command_list_probe(command_list);
    const auto draw = probe != nullptr && probe->original_draw_instanced != nullptr
        ? probe->original_draw_instanced
        : fallback_draw_instanced;
    if (draw != nullptr && draw != &probe_draw_instanced) {
        if (xrfb::hud_layer::observing())
            xrfb::hud_layer::before_draw(command_list, &resolve_upload_constants);
        draw(
            command_list,
            vertex_count_per_instance,
            instance_count,
            start_vertex_location,
            start_instance_location
        );
        if (xrfb::hud_layer::observing())
            xrfb::hud_layer::after_draw(command_list, vertex_count_per_instance, instance_count);
    }
    if(xrfb::afw::shadow_capture::command_hook_mask() & 8U)
        xrfb::afw::shadow_capture::on_after(command_list);
}

void STDMETHODCALLTYPE probe_draw_indexed_instanced(
    ID3D12GraphicsCommandList* const command_list,
    const UINT index_count_per_instance,
    const UINT instance_count,
    const UINT start_index_location,
    const INT base_vertex_location,
    const UINT start_instance_location
) {
    if(xrfb::afw::shadow_capture::command_hook_mask() & 8U)
        xrfb::afw::shadow_capture::on_before(command_list,false);
    apply_game_vrs_before_draw(command_list);
    const auto* const probe = find_graphics_command_list_probe(command_list);
    const auto draw = probe != nullptr &&
            probe->original_draw_indexed_instanced != nullptr
        ? probe->original_draw_indexed_instanced
        : fallback_draw_indexed_instanced;
    if (draw != nullptr && draw != &probe_draw_indexed_instanced) {
        if (xrfb::hud_layer::observing())
            xrfb::hud_layer::before_draw(command_list, &resolve_upload_constants);
        draw(
            command_list,
            index_count_per_instance,
            instance_count,
            start_index_location,
            base_vertex_location,
            start_instance_location
        );
    }
    if(xrfb::afw::shadow_capture::command_hook_mask() & 8U)
        xrfb::afw::shadow_capture::on_after(command_list);
}

void STDMETHODCALLTYPE probe_execute_indirect(
    ID3D12GraphicsCommandList* const command_list,
    ID3D12CommandSignature* const command_signature,
    const UINT maximum_command_count,
    ID3D12Resource* const argument_buffer,
    const UINT64 argument_buffer_offset,
    ID3D12Resource* const count_buffer,
    const UINT64 count_buffer_offset
) {
    apply_game_vrs_before_draw(command_list, true);
    const auto* const probe = find_graphics_command_list_probe(command_list);
    const auto execute = probe != nullptr &&
            probe->original_execute_indirect != nullptr
        ? probe->original_execute_indirect
        : fallback_execute_indirect;
    if (execute != nullptr && execute != &probe_execute_indirect) {
        if(xrfb::afw::shadow_capture::command_hook_mask() & 8U)
            xrfb::afw::shadow_capture::on_indirect(command_list,command_signature);
        execute(
            command_list,
            command_signature,
            maximum_command_count,
            argument_buffer,
            argument_buffer_offset,
            count_buffer,
            count_buffer_offset
        );
        if(xrfb::afw::shadow_capture::command_hook_mask() & 8U)
            xrfb::afw::shadow_capture::on_after(command_list);
    }
}

HRESULT STDMETHODCALLTYPE probe_diagnostic_reset(ID3D12GraphicsCommandList* command_list, ID3D12CommandAllocator* allocator, ID3D12PipelineState* state) {
    const auto* probe = find_graphics_command_list_probe(command_list);
    const auto original = probe && probe->original_diagnostic_reset ? probe->original_diagnostic_reset : fallback_diagnostic_reset;
    if (!original || original == &probe_diagnostic_reset) return E_UNEXPECTED;
    const auto result = original(command_list, allocator, state);
    if (SUCCEEDED(result)) {
        refresh_d3d12_graphics_command_list_probe(command_list,probe);
        if(xrfb::afw::shadow_capture::command_hook_mask() & 1U)
            xrfb::afw::shadow_capture::on_reset(command_list,state);
        if (auto* entry = xrfb::performance_diagnostics_enabled() ? find_vrs_command_list(command_list) : nullptr) {
            // Reset diagnostics only; do not change existing VRS selection behavior.
            entry->diagnostic = {};
            entry->diagnostic_decision = VrsDecision::no_om;
        }
    }
    return result;
}

void STDMETHODCALLTYPE probe_rs_set_viewports(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_VIEWPORT* viewports) {
    const auto* probe = find_graphics_command_list_probe(command_list);
    const auto original = probe && probe->original_viewports ? probe->original_viewports : fallback_viewports;
    if (original && original != &probe_rs_set_viewports) original(command_list, count, viewports);
    if (auto* entry = xrfb::performance_diagnostics_enabled() ? find_vrs_command_list(command_list) : nullptr) {
        entry->diagnostic.viewport_count = count;
        entry->diagnostic.viewport = count && viewports ? viewports[0] : D3D12_VIEWPORT{};
    }
}

void STDMETHODCALLTYPE probe_om_set_render_targets(
    ID3D12GraphicsCommandList* const command_list,
    const UINT render_target_count,
    const D3D12_CPU_DESCRIPTOR_HANDLE* const render_targets,
    const BOOL single_descriptor_range,
    const D3D12_CPU_DESCRIPTOR_HANDLE* const depth_stencil
) {
    const auto* const probe = find_graphics_command_list_probe(command_list);
    const auto set_render_targets = probe != nullptr &&
            probe->original_om_set_render_targets != nullptr
        ? probe->original_om_set_render_targets
        : fallback_om_set_render_targets;
    if (set_render_targets == nullptr ||
        set_render_targets == &probe_om_set_render_targets) {
        return;
    }

    // Always let the game establish OM state first.
    set_render_targets(
        command_list,
        render_target_count,
        render_targets,
        single_descriptor_range,
        depth_stencil
    );
    if(xrfb::afw::shadow_capture::command_hook_mask() & 2U)
        xrfb::afw::shadow_capture::on_targets(command_list,render_target_count,render_targets,single_descriptor_range);
    if (xrfb::hud_layer::observing()) {
        const auto target = render_target_count == 1U && render_targets
            ? find_render_target_view(render_targets[0]) : std::nullopt;
        xrfb::hud_layer::on_render_targets(command_list, render_target_count, target ? target->resource : nullptr);
    }

    auto* const entry = find_vrs_command_list(command_list);
    if (entry == nullptr) {
        return;
    }

    bool eligible{};
    std::uint32_t width{}, height{};
    const auto rtv = render_target_count && render_targets && render_targets[0].ptr
        ? find_render_target_view(render_targets[0]) : std::nullopt;
    const auto dsv = depth_stencil && depth_stencil->ptr
        ? find_depth_stencil_view(*depth_stencil) : std::nullopt;
    auto& d = entry->diagnostic;
    if (xrfb::performance_diagnostics_enabled()) {
        d.color_width = rtv ? rtv->width : 0U; d.color_height = rtv ? rtv->height : 0U;
        d.depth_width = dsv ? dsv->width : 0U; d.depth_height = dsv ? dsv->height : 0U;
        d.color_samples = rtv ? rtv->sample_count : 0U; d.depth_samples = dsv ? dsv->sample_count : 0U;
    }
    auto reason = VrsDecision::accepted;
    if (!render_target_count || !render_targets || !render_targets[0].ptr || !depth_stencil || !depth_stencil->ptr) reason = VrsDecision::missing_targets;
    else if (!rtv || !dsv) reason = VrsDecision::unknown_descriptors;
    else if (rtv->sample_count != dsv->sample_count) reason = VrsDecision::samples;
    else if (!(rtv->flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) || !(dsv->flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) reason = VrsDecision::flags;
    else {
        // DLSS can use a full-output-sized color allocation with a smaller
        // depth target. Use their common top-left extent for the mask instead
        // of rejecting that pairing or centering on unused color pixels.
        // This remains a heuristic for origin-zero views, not viewport inference.
        const auto common_width = std::min(rtv->width, dsv->width);
        const auto common_height = std::min(rtv->height, dsv->height);
        if (common_width < 720U || common_height < 720U) {
            reason = VrsDecision::size;
        } else {
            eligible = true;
            width = common_width;
            height = common_height;
        }
    }
    if (xrfb::performance_diagnostics_enabled()) {
        entry->diagnostic_decision = reason;
        if (game_vrs_runtime_enabled.load(std::memory_order_relaxed))
            vrs_pass_counts[static_cast<unsigned>(reason)].fetch_add(1U, std::memory_order_relaxed);
    }

    const auto previous_width = entry->target_width.load(
        std::memory_order_acquire
    );
    const auto previous_height = entry->target_height.load(
        std::memory_order_acquire
    );
    if (!eligible || previous_width != width || previous_height != height) {
        clear_game_vrs_binding(*entry);
    }
    entry->target_width.store(width, std::memory_order_release);
    entry->target_height.store(height, std::memory_order_release);
    entry->pass_eligible.store(eligible, std::memory_order_release);
}

void STDMETHODCALLTYPE probe_set_graphics_root_constant_buffer_view(
    ID3D12GraphicsCommandList* const command_list,
    const UINT root_parameter,
    const D3D12_GPU_VIRTUAL_ADDRESS address
) {
    const auto forwarded_address = observe_root_constant_buffer(
        command_list,
        root_parameter,
        address
    );
    if (xrfb::hud_layer::observing()) xrfb::hud_layer::on_constants(command_list, root_parameter, forwarded_address);
    const auto* const probe = find_graphics_command_list_probe(command_list);
    const auto set_root_cbv = probe != nullptr && probe->original_root_cbv != nullptr
        ? probe->original_root_cbv
        : fallback_root_cbv;
    if (set_root_cbv != nullptr &&
        set_root_cbv != &probe_set_graphics_root_constant_buffer_view) {
        set_root_cbv(
            command_list,
            root_parameter,
            forwarded_address
        );
        if(xrfb::afw::shadow_capture::command_hook_mask() & 2U)
            xrfb::afw::shadow_capture::on_cbv(command_list,true,root_parameter,forwarded_address);
    }
}

void STDMETHODCALLTYPE probe_execute_command_lists(
    ID3D12CommandQueue* const queue,
    const UINT command_list_count,
    ID3D12CommandList* const* const command_lists
) {
    const auto submission = d3d12_submission_count.fetch_add(
        1U,
        std::memory_order_relaxed
    ) + 1U;
    if (submission == 1U || (submission % 600U) == 0U) {
        log_message(
            "d3d12 submission #%llu queue=%p commandLists=%u",
            static_cast<unsigned long long>(submission),
            static_cast<void*>(queue),
            command_list_count
        );
    }

    if (!fg_diag_submitting_fg &&
        queue == fg_diag_tracked_queue.load(std::memory_order_relaxed)) {
        LARGE_INTEGER timestamp{};
        QueryPerformanceCounter(&timestamp);
        fg_diag_last_nonfg_qpc.store(
            static_cast<std::uint64_t>(timestamp.QuadPart), std::memory_order_relaxed);
        fg_diag_nonfg_submissions.fetch_add(1U, std::memory_order_relaxed);
    }

    refresh_submitted_camera_bindings(
        command_list_count,
        command_lists
    );

    bool submits_vrs{};
    if (game_vrs_runtime_enabled.load(std::memory_order_acquire)) {
        for (UINT list_index{};
             list_index < command_list_count && !submits_vrs;
             ++list_index) {
            const auto* entry=find_vrs_command_list(reinterpret_cast<ID3D12GraphicsCommandList*>(command_lists[list_index]));
            submits_vrs=entry && entry->recorded_vrs.load(std::memory_order_acquire);
        }
    }

    const auto execute = real_execute_command_lists;
    if (execute != nullptr) {
        xrfb::dlss::prepare_command_list_submission(
            queue, command_list_count, command_lists);
        xrfb::afw::shadow_capture::prepare_submission(queue,command_list_count,command_lists);
        execute(queue, command_list_count, command_lists);
        xrfb::afw::shadow_capture::submitted(queue,command_list_count,command_lists);
        xrfb::dlss::notify_submitted_command_lists(
            queue,
            command_list_count,
            command_lists,
            submission
        );
        if (submits_vrs) {
            vrs_last_submission_ms.store(
                GetTickCount64(),
                std::memory_order_release
            );
        }
    }
}

void install_d3d12_graphics_command_list_probe(
    ID3D12GraphicsCommandList* const command_list,
    const GraphicsCommandListProbe* inherited
) noexcept {
    if (command_list == nullptr) {
        return;
    }

    register_vrs_command_list(command_list);

    constexpr std::size_t draw_instanced_vtable_index = 12U;
    constexpr std::size_t draw_indexed_instanced_vtable_index = 13U;
    constexpr std::size_t set_graphics_root_cbv_vtable_index = 38U;
    constexpr std::size_t om_set_render_targets_vtable_index = 46U;
    constexpr std::size_t execute_indirect_vtable_index = 59U;
    auto** const vtable = *reinterpret_cast<void***>(command_list);
    if (vtable == nullptr) {
        return;
    }

    AcquireSRWLockExclusive(&d3d12_probe_lock);
    const auto count = graphics_command_list_probe_count.load(
        std::memory_order_relaxed
    );
    const auto* previous=find_graphics_command_list_probe(command_list);
    const auto* existing=previous && previous->vtable==vtable?previous:nullptr;
    const auto* source=existing?existing:inherited?inherited:previous;

    const auto vrs_capable = find_vrs_command_list(command_list) != nullptr;
    struct SlotPatch {
        void** slot;
        void* replacement;
        DWORD protection{};
        void* original{};
    };
    std::array<SlotPatch, 24U> patches{{
        {
            &vtable[draw_instanced_vtable_index],
            reinterpret_cast<void*>(&probe_draw_instanced),
        },
        {
            &vtable[draw_indexed_instanced_vtable_index],
            reinterpret_cast<void*>(&probe_draw_indexed_instanced),
        },
        {
            &vtable[set_graphics_root_cbv_vtable_index],
            reinterpret_cast<void*>(
                &probe_set_graphics_root_constant_buffer_view
            ),
        },
        {
            &vtable[om_set_render_targets_vtable_index],
            reinterpret_cast<void*>(&probe_om_set_render_targets),
        },
        {
            &vtable[execute_indirect_vtable_index],
            reinterpret_cast<void*>(&probe_execute_indirect),
        },
        { &vtable[21U], reinterpret_cast<void*>(&probe_rs_set_viewports) },
        { &vtable[10U], reinterpret_cast<void*>(&probe_diagnostic_reset) },
    }};
    // One interception owner: never have native_shadow_capture replace a
    // vtable entry that this probe already owns (notably 10,12,13,38,46).
    const unsigned shadow_mask=xrfb::afw::shadow_capture::command_hook_mask();
    std::size_t patch_count=7U;
    const auto add_shadow_slot=[&](UINT slot,void* replacement) noexcept {
        if(patch_count>=patches.size() || !vtable[slot]) {
            log_message("shadow command slot skipped slot=%u original=%p hook=%p",slot,vtable[slot],replacement);
            return;
        }
        patches[patch_count++]={&vtable[slot],replacement};
    };
    if(shadow_mask & 1U) {
        add_shadow_slot(11U,reinterpret_cast<void*>(&probe_shadow_slot_11));
    }
    // AFW selection/dispatch and both capture paths are consumers of this
    // owner. None may install a second hook around these command-list slots.
    add_shadow_slot(25U,reinterpret_cast<void*>(&probe_shadow_slot_25));
    if(shadow_mask & 2U) {
        // Diagnostic submask for the ten extra root/descriptor hooks.
        // Bit 0 selects slot 28, bit 9 selects slot 37. Unset defaults
        // to all ten slots to preserve existing behavior.
        static const unsigned binding_slot_mask=[]() noexcept {
            wchar_t value[16]{};
            const DWORD length=GetEnvironmentVariableW(
                L"XRFB_SHADOW_BINDING_SLOT_MASK",value,16);
            if(!length || length>=16)return 1023U;
            unsigned result{};
            for(DWORD i=0;i<length;++i) {
                if(value[i]<L'0' || value[i]>L'9')return 1023U;
                result=result*10U+static_cast<unsigned>(value[i]-L'0');
                if(result>1023U)return 1023U;
            }
            return result;
        }();
        if(!existing)log_message(
            "F5 native shadow binding submask=%u slotRange=28-37 (bit0=28,bit9=37)",
            binding_slot_mask);
        const auto add_binding_slot=[&](UINT slot,void* replacement) noexcept {
            if(binding_slot_mask & (1U << (slot-28U)))
                add_shadow_slot(slot,replacement);
        };
        // Avoid slot 28 (SetDescriptorHeaps): the isolated passthrough hook
        // corrupts command-list recording on FH6 before any F5 capture.
        // Heap identity is inferred from shader-visible heap creation and
        // Set*RootDescriptorTable GPU addresses instead.
        if (!existing && (binding_slot_mask & 1U)) {
            log_message("F5 native shadow slot=28 skipped: use inferred descriptor heap (unsafe hook)");
        }
        add_binding_slot(29U,reinterpret_cast<void*>(&probe_shadow_slot_29));
        add_binding_slot(30U,reinterpret_cast<void*>(&probe_shadow_slot_30));
        add_binding_slot(31U,reinterpret_cast<void*>(&probe_shadow_slot_31));
        add_binding_slot(32U,reinterpret_cast<void*>(&probe_shadow_slot_32));
        add_binding_slot(33U,reinterpret_cast<void*>(&probe_shadow_slot_33));
        add_binding_slot(34U,reinterpret_cast<void*>(&probe_shadow_slot_34));
        add_binding_slot(35U,reinterpret_cast<void*>(&probe_shadow_slot_35));
        add_binding_slot(36U,reinterpret_cast<void*>(&probe_shadow_slot_36));
        add_binding_slot(37U,reinterpret_cast<void*>(&probe_shadow_slot_37));
    }
    // The packed-motion guide also needs these transitions when the shadow
    // observer is disabled. Both trackers share this one forwarding owner.
    add_shadow_slot(26U,reinterpret_cast<void*>(&probe_shadow_slot_26));
    add_shadow_slot(14U,reinterpret_cast<void*>(&probe_shadow_slot_14));
    // ID3D12GraphicsCommandList7::Barrier, only if its interface uses exactly
    // this vtable: COM QueryInterface is not guaranteed to return same pointer.
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList7> list7;
    if((shadow_mask & 4U) && SUCCEEDED(command_list->QueryInterface(IID_PPV_ARGS(&list7))) &&
        *reinterpret_cast<void***>(list7.Get())==vtable)
        add_shadow_slot(80U,reinterpret_cast<void*>(&probe_shadow_slot_80));

    // Driver-created tables inherit some hooks and replace others. Use this
    // object's prior forwarding record for inherited slots, never the hook.
    const auto prior_original=[&](UINT slot) -> void* {
        if(!source)return nullptr;
        switch(slot) {
        case 10:return reinterpret_cast<void*>(source->original_diagnostic_reset);
        case 12:return reinterpret_cast<void*>(source->original_draw_instanced);
        case 13:return reinterpret_cast<void*>(source->original_draw_indexed_instanced);
        case 21:return reinterpret_cast<void*>(source->original_viewports);
        case 38:return reinterpret_cast<void*>(source->original_root_cbv);
        case 46:return reinterpret_cast<void*>(source->original_om_set_render_targets);
        case 59:return reinterpret_cast<void*>(source->original_execute_indirect);
        default:return source->shadow_originals[slot];
        }
    };
    bool changed{},new_forwarding=!existing;
    for(std::size_t i=0;i<patch_count;++i) {
        auto& patch=patches[i];const auto slot=static_cast<UINT>(patch.slot-vtable);
        const auto current=*patch.slot;
        patch.original=current==patch.replacement?prior_original(slot):current;
        if(!patch.original || patch.original==patch.replacement) {
            log_essential_message("command-list hook refresh rejected: no inherited original slot=%u vtable=%p",slot,vtable);
            ReleaseSRWLockExclusive(&d3d12_probe_lock);return;
        }
        changed=changed || current!=patch.replacement;
        new_forwarding=new_forwarding || patch.original!=prior_original(slot);
    }
    if(!changed){ReleaseSRWLockExclusive(&d3d12_probe_lock);return;}
    if(new_forwarding && count>=graphics_command_list_probes.size()) {
        log_message("command-list forwarding capacity reached capacity=%zu vtable=%p",graphics_command_list_probes.size(),vtable);
        ReleaseSRWLockExclusive(&d3d12_probe_lock);return;
    }

    std::size_t protected_count{};
    for (; protected_count < patch_count; ++protected_count) {
        auto& patch = patches[protected_count];
        if(*patch.slot==patch.replacement)continue;
        if (VirtualProtect(
                patch.slot,
                sizeof(*patch.slot),
                PAGE_READWRITE,
                &patch.protection
            ) == FALSE) {
            break;
        }
    }
    if (protected_count != patch_count) {
        const auto error = GetLastError();
        DWORD ignored{};
        for (std::size_t index{}; index < protected_count; ++index) {
            if(!patches[index].protection)continue;
            VirtualProtect(
                patches[index].slot,
                sizeof(*patches[index].slot),
                patches[index].protection,
                &ignored
            );
        }
        log_essential_message(
            "d3d12 command-list probe unavailable: VirtualProtect error=%lu",
            error
        );
        ReleaseSRWLockExclusive(&d3d12_probe_lock);
        return;
    }

    auto original_draw_instanced =
        reinterpret_cast<DrawInstancedFn>(patches[0U].original);
    auto original_draw_indexed_instanced =
        reinterpret_cast<DrawIndexedInstancedFn>(patches[1U].original);
    auto original_root_cbv =
        reinterpret_cast<SetGraphicsRootConstantBufferViewFn>(
            patches[2U].original
        );
    auto original_om_set_render_targets =
        reinterpret_cast<OmSetRenderTargetsFn>(patches[3U].original);
    auto original_execute_indirect =
        reinterpret_cast<ExecuteIndirectFn>(patches[4U].original);

    if (original_draw_instanced == &probe_draw_instanced) {
        original_draw_instanced = fallback_draw_instanced;
    } else if (fallback_draw_instanced == nullptr) {
        fallback_draw_instanced = original_draw_instanced;
    }
    if (original_draw_indexed_instanced == &probe_draw_indexed_instanced) {
        original_draw_indexed_instanced = fallback_draw_indexed_instanced;
    } else if (fallback_draw_indexed_instanced == nullptr) {
        fallback_draw_indexed_instanced = original_draw_indexed_instanced;
    }
    if (original_root_cbv ==
        &probe_set_graphics_root_constant_buffer_view) {
        original_root_cbv = fallback_root_cbv;
    } else if (fallback_root_cbv == nullptr) {
        fallback_root_cbv = original_root_cbv;
    }
    if (original_om_set_render_targets == &probe_om_set_render_targets) {
        original_om_set_render_targets = fallback_om_set_render_targets;
    } else if (fallback_om_set_render_targets == nullptr) {
        fallback_om_set_render_targets = original_om_set_render_targets;
    }
    if (original_execute_indirect == &probe_execute_indirect) {
        original_execute_indirect = fallback_execute_indirect;
    } else if (fallback_execute_indirect == nullptr) {
        fallback_execute_indirect = original_execute_indirect;
    }

    auto original_viewports = reinterpret_cast<RsSetViewportsFn>(patches[5U].original);
    if (original_viewports == &probe_rs_set_viewports) original_viewports = fallback_viewports;
    else if (!fallback_viewports) fallback_viewports = original_viewports;

    auto original_diagnostic_reset = reinterpret_cast<DiagnosticResetFn>(patches[6U].original);
    if (original_diagnostic_reset == &probe_diagnostic_reset) original_diagnostic_reset = fallback_diagnostic_reset;
    else if (!fallback_diagnostic_reset) fallback_diagnostic_reset = original_diagnostic_reset;

    std::array<void*,81> shadow_originals{};
    for(std::size_t i=7U;i<patch_count;++i) {
        const auto slot=static_cast<UINT>(patches[i].slot-vtable);
        shadow_originals[slot]=patches[i].original;
        if(!shadow_fallback_originals[slot])shadow_fallback_originals[slot]=shadow_originals[slot];
        if(count==0U) log_message("F5 native shadow slot=%u original=%p hook=%p",
            slot,shadow_originals[slot],patches[i].replacement);
    }

    const auto record_index=new_forwarding?count:static_cast<std::size_t>(existing-graphics_command_list_probes.data());
    if(new_forwarding)graphics_command_list_probes[record_index] = GraphicsCommandListProbe{
        vtable,
        original_root_cbv,
        original_draw_instanced,
        original_draw_indexed_instanced,
        original_om_set_render_targets,
        original_execute_indirect,
        original_viewports,
        original_diagnostic_reset,
        shadow_originals,
    };
    // Publish the forwarding functions before any shared vtable slot points at
    // our probes. Other command lists can use the same runtime vtable on other
    // threads while this installation is in progress.
    if(new_forwarding) {
        graphics_command_list_probe_count.store(count+1U,std::memory_order_release);
        const auto key=reinterpret_cast<std::uintptr_t>(vtable);
        auto bucket=((key>>4U)^(key>>12U))&(command_probe_bucket_count-1U);
        for(std::size_t i=0;i<command_probe_bucket_count;++i) {
            const auto index=command_probe_buckets[bucket].load(std::memory_order_relaxed);
            if(!index || graphics_command_list_probes[index-1U].vtable==vtable) {
                command_probe_buckets[bucket].store(record_index+1U,std::memory_order_release);break;
            }
            bucket=(bucket+1U)&(command_probe_bucket_count-1U);
        }
    }
    if(auto* entry=find_vrs_command_list(command_list))
        entry->forwarding_probe.store(&graphics_command_list_probes[record_index],std::memory_order_release);
    for (std::size_t i=0;i<patch_count;++i) {
        auto& patch=patches[i];
        if(!patch.protection)continue;
        InterlockedExchangePointer(
            reinterpret_cast<PVOID volatile*>(patch.slot),
            patch.replacement
        );
    }
    DWORD ignored{};
    for (std::size_t i=0;i<patch_count;++i) {
        auto& patch=patches[i];
        if(!patch.protection)continue;
        VirtualProtect(
            patch.slot,
            sizeof(*patch.slot),
            patch.protection,
            &ignored
        );
        FlushInstructionCache(
            GetCurrentProcess(),
            patch.slot,
            sizeof(*patch.slot)
        );
    }
    if(new_forwarding)log_message(
        "d3d12 command-list root-cbv probe installed commandList=%p vtable=%p probe=%zu vrs=%u lifecycle=draw,om,indirect",
        static_cast<void*>(command_list),
        static_cast<void*>(vtable),
        record_index + 1U,
        vrs_capable ? 1U : 0U
    );
    if(new_forwarding && shadow_mask) log_message(
        "F5 native shadow command owner=dxgi-proxy groupMask=%u extraSlots=%zu vtable=%p",
        shadow_mask,patch_count-7U,static_cast<void*>(vtable));
    ReleaseSRWLockExclusive(&d3d12_probe_lock);
}

void refresh_d3d12_graphics_command_list_probe(ID3D12GraphicsCommandList* list,const GraphicsCommandListProbe* inherited) noexcept {
    if(!list)return;auto** table=*reinterpret_cast<void***>(list);if(!table)return;
    const auto mask=xrfb::afw::shadow_capture::command_hook_mask();
    const bool base_changed=table[10]!=reinterpret_cast<void*>(&probe_diagnostic_reset) ||
        table[12]!=reinterpret_cast<void*>(&probe_draw_instanced) || table[13]!=reinterpret_cast<void*>(&probe_draw_indexed_instanced) ||
        table[26]!=reinterpret_cast<void*>(&probe_shadow_slot_26) ||
        table[25]!=reinterpret_cast<void*>(&probe_shadow_slot_25) || table[14]!=reinterpret_cast<void*>(&probe_shadow_slot_14) ||
        table[38]!=reinterpret_cast<void*>(&probe_set_graphics_root_constant_buffer_view) ||
        table[46]!=reinterpret_cast<void*>(&probe_om_set_render_targets) || table[59]!=reinterpret_cast<void*>(&probe_execute_indirect) ||
        table[21]!=reinterpret_cast<void*>(&probe_rs_set_viewports);
    const bool shadow_changed=((mask&1U) && table[11]!=reinterpret_cast<void*>(&probe_shadow_slot_11)) ||
        ((mask&2U) && (table[29]!=reinterpret_cast<void*>(&probe_shadow_slot_29) || table[30]!=reinterpret_cast<void*>(&probe_shadow_slot_30) ||
          table[31]!=reinterpret_cast<void*>(&probe_shadow_slot_31) || table[32]!=reinterpret_cast<void*>(&probe_shadow_slot_32) ||
          table[33]!=reinterpret_cast<void*>(&probe_shadow_slot_33) || table[34]!=reinterpret_cast<void*>(&probe_shadow_slot_34) ||
          table[35]!=reinterpret_cast<void*>(&probe_shadow_slot_35) || table[36]!=reinterpret_cast<void*>(&probe_shadow_slot_36) ||
          table[37]!=reinterpret_cast<void*>(&probe_shadow_slot_37)));
    if(base_changed || shadow_changed || !inherited || inherited->vtable!=table)
        install_d3d12_graphics_command_list_probe(list,inherited);
}

void observe_created_d3d12_command_list(void* const output,ID3D12PipelineState* initial_state = nullptr) noexcept {
    if (output == nullptr) {
        return;
    }
    auto* const unknown = static_cast<IUnknown*>(output);
    ID3D12GraphicsCommandList* command_list{};
    if (SUCCEEDED(unknown->QueryInterface(
            __uuidof(ID3D12GraphicsCommandList),
            reinterpret_cast<void**>(&command_list)
        ))) {
        install_d3d12_graphics_command_list_probe(command_list);
        const auto* inherited=find_graphics_command_list_probe(command_list);
        xrfb::afw::shadow_capture::register_command(command_list);
        refresh_d3d12_graphics_command_list_probe(command_list,inherited);
        xrfb::afw::shadow_capture::on_reset(command_list,initial_state);
        command_list->Release();
    }
}

HRESULT STDMETHODCALLTYPE probe_create_command_list(
    ID3D12Device* const device,
    const UINT node_mask,
    const D3D12_COMMAND_LIST_TYPE type,
    ID3D12CommandAllocator* const allocator,
    ID3D12PipelineState* const initial_state,
    REFIID interface_id,
    void** const command_list
) {
    const auto create = real_create_command_list;
    if (create == nullptr) {
        return E_UNEXPECTED;
    }
    const auto result = create(
        device,
        node_mask,
        type,
        allocator,
        initial_state,
        interface_id,
        command_list
    );
    if (SUCCEEDED(result) && command_list != nullptr) {
        observe_created_d3d12_command_list(*command_list,initial_state);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE probe_create_command_list1(
    ID3D12Device4* const device,
    const UINT node_mask,
    const D3D12_COMMAND_LIST_TYPE type,
    const D3D12_COMMAND_LIST_FLAGS flags,
    REFIID interface_id,
    void** const command_list
) {
    const auto create = real_create_command_list1;
    if (create == nullptr) {
        return E_UNEXPECTED;
    }
    const auto result = create(
        device,
        node_mask,
        type,
        flags,
        interface_id,
        command_list
    );
    if (SUCCEEDED(result) && command_list != nullptr) {
        observe_created_d3d12_command_list(*command_list);
    }
    return result;
}

void install_d3d12_submission_probe(
    ID3D12CommandQueue* const queue
) noexcept {
    if (queue == nullptr) {
        return;
    }

    constexpr std::size_t execute_command_lists_vtable_index = 10U;
    auto** const vtable = *reinterpret_cast<void***>(queue);
    if (vtable == nullptr) {
        return;
    }

    AcquireSRWLockExclusive(&d3d12_probe_lock);
    if (probed_command_queue_vtable == vtable) {
        ReleaseSRWLockExclusive(&d3d12_probe_lock);
        return;
    }
    if (probed_command_queue_vtable != nullptr) {
        log_message(
            "d3d12 submission probe skipped: a different command queue vtable is already active"
        );
        ReleaseSRWLockExclusive(&d3d12_probe_lock);
        return;
    }

    auto* const slot = &vtable[execute_command_lists_vtable_index];
    DWORD previous_protection{};
    if (VirtualProtect(
            slot,
            sizeof(*slot),
            PAGE_READWRITE,
            &previous_protection
        ) == FALSE) {
        log_essential_message(
            "d3d12 submission probe unavailable: VirtualProtect error=%lu",
            GetLastError()
        );
        ReleaseSRWLockExclusive(&d3d12_probe_lock);
        return;
    }

    real_execute_command_lists =
        reinterpret_cast<ExecuteCommandListsFn>(*slot);
    InterlockedExchangePointer(
        reinterpret_cast<PVOID volatile*>(slot),
        reinterpret_cast<PVOID>(&probe_execute_command_lists)
    );
    DWORD ignored{};
    VirtualProtect(slot, sizeof(*slot), previous_protection, &ignored);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(*slot));
    probed_command_queue_vtable = vtable;
    log_message(
        "d3d12 submission probe installed queue=%p vtable=%p",
        static_cast<void*>(queue),
        static_cast<void*>(vtable)
    );
    ReleaseSRWLockExclusive(&d3d12_probe_lock);
}

void observe_created_d3d12_resource(
    const char* const kind,
    void* const output
) noexcept {
    if (output == nullptr) {
        return;
    }
    auto* const unknown = static_cast<IUnknown*>(output);
    ID3D12Resource* resource{};
    if (FAILED(unknown->QueryInterface(
            __uuidof(ID3D12Resource),
            reinterpret_cast<void**>(&resource)
        ))) {
        return;
    }

    D3D12_HEAP_PROPERTIES heap{};
    D3D12_HEAP_FLAGS heap_flags{};
    const auto heap_result = resource->GetHeapProperties(
        &heap,
        &heap_flags
    );
    const auto description = resource->GetDesc();
    xrfb::afw::shadow_capture::resource(resource);
    if (SUCCEEDED(heap_result) &&
        heap.Type == D3D12_HEAP_TYPE_UPLOAD &&
        description.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
        description.Width != 0U) {
        void* mapped{};
        const auto map_result = resource->Map(0U, nullptr, &mapped);
        const auto gpu_address = resource->GetGPUVirtualAddress();
        if (SUCCEEDED(map_result) && mapped != nullptr) {
            register_upload_mapping(
                mapped,
                gpu_address,
                description.Width
            );
        }
        log_message(
            "d3d12 upload resource kind=%s resource=%p cpu=%p gpu=0x%llX bytes=%llu heapFlags=0x%X resourceFlags=0x%X mapHr=0x%08X",
            kind,
            static_cast<void*>(resource),
            mapped,
            static_cast<unsigned long long>(gpu_address),
            static_cast<unsigned long long>(description.Width),
            static_cast<unsigned>(heap_flags),
            static_cast<unsigned>(description.Flags),
            static_cast<unsigned>(map_result)
        );
    }
    resource->Release();
}

HRESULT STDMETHODCALLTYPE probe_create_committed_resource(
    ID3D12Device* const device,
    const D3D12_HEAP_PROPERTIES* const heap_properties,
    const D3D12_HEAP_FLAGS heap_flags,
    const D3D12_RESOURCE_DESC* const description,
    const D3D12_RESOURCE_STATES initial_state,
    const D3D12_CLEAR_VALUE* const clear_value,
    REFIID interface_id,
    void** const resource
) {
    const auto create = real_create_committed_resource;
    if (create == nullptr) {
        return E_UNEXPECTED;
    }
    const auto result = create(
        device,
        heap_properties,
        heap_flags,
        description,
        initial_state,
        clear_value,
        interface_id,
        resource
    );
    if (SUCCEEDED(result) && resource != nullptr) {
        observe_created_d3d12_resource("committed", *resource);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE probe_create_placed_resource(
    ID3D12Device* const device,
    ID3D12Heap* const heap,
    const UINT64 heap_offset,
    const D3D12_RESOURCE_DESC* const description,
    const D3D12_RESOURCE_STATES initial_state,
    const D3D12_CLEAR_VALUE* const clear_value,
    REFIID interface_id,
    void** const resource
) {
    const auto create = real_create_placed_resource;
    if (create == nullptr) {
        return E_UNEXPECTED;
    }
    const auto result = create(
        device,
        heap,
        heap_offset,
        description,
        initial_state,
        clear_value,
        interface_id,
        resource
    );
    if (SUCCEEDED(result) && resource != nullptr) {
        observe_created_d3d12_resource("placed", *resource);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE probe_create_committed_resource1(
    ID3D12Device4* const device,
    const D3D12_HEAP_PROPERTIES* const heap_properties,
    const D3D12_HEAP_FLAGS heap_flags,
    const D3D12_RESOURCE_DESC* const description,
    const D3D12_RESOURCE_STATES initial_state,
    const D3D12_CLEAR_VALUE* const clear_value,
    ID3D12ProtectedResourceSession* const protected_session,
    REFIID interface_id,
    void** const resource
) {
    const auto create = real_create_committed_resource1;
    if (create == nullptr) {
        return E_UNEXPECTED;
    }
    const auto result = create(
        device,
        heap_properties,
        heap_flags,
        description,
        initial_state,
        clear_value,
        protected_session,
        interface_id,
        resource
    );
    if (SUCCEEDED(result) && resource != nullptr) {
        observe_created_d3d12_resource("committed1", *resource);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE probe_create_committed_resource2(
    ID3D12Device8* const device,
    const D3D12_HEAP_PROPERTIES* const heap_properties,
    const D3D12_HEAP_FLAGS heap_flags,
    const D3D12_RESOURCE_DESC1* const description,
    const D3D12_RESOURCE_STATES initial_state,
    const D3D12_CLEAR_VALUE* const clear_value,
    ID3D12ProtectedResourceSession* const protected_session,
    REFIID interface_id,
    void** const resource
) {
    const auto create = real_create_committed_resource2;
    if (create == nullptr) {
        return E_UNEXPECTED;
    }
    const auto result = create(
        device,
        heap_properties,
        heap_flags,
        description,
        initial_state,
        clear_value,
        protected_session,
        interface_id,
        resource
    );
    if (SUCCEEDED(result) && resource != nullptr) {
        observe_created_d3d12_resource("committed2", *resource);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE probe_create_placed_resource1(
    ID3D12Device8* const device,
    ID3D12Heap* const heap,
    const UINT64 heap_offset,
    const D3D12_RESOURCE_DESC1* const description,
    const D3D12_RESOURCE_STATES initial_state,
    const D3D12_CLEAR_VALUE* const clear_value,
    REFIID interface_id,
    void** const resource
) {
    const auto create = real_create_placed_resource1;
    if (create == nullptr) {
        return E_UNEXPECTED;
    }
    const auto result = create(
        device,
        heap,
        heap_offset,
        description,
        initial_state,
        clear_value,
        interface_id,
        resource
    );
    if (SUCCEEDED(result) && resource != nullptr) {
        observe_created_d3d12_resource("placed1", *resource);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE probe_create_committed_resource3(
    ID3D12Device10* const device,
    const D3D12_HEAP_PROPERTIES* const heap_properties,
    const D3D12_HEAP_FLAGS heap_flags,
    const D3D12_RESOURCE_DESC1* const description,
    const D3D12_BARRIER_LAYOUT initial_layout,
    const D3D12_CLEAR_VALUE* const clear_value,
    ID3D12ProtectedResourceSession* const protected_session,
    const UINT32 castable_format_count,
    const DXGI_FORMAT* const castable_formats,
    REFIID interface_id,
    void** const resource
) {
    const auto create = real_create_committed_resource3;
    if (create == nullptr) {
        return E_UNEXPECTED;
    }
    const auto result = create(
        device,
        heap_properties,
        heap_flags,
        description,
        initial_layout,
        clear_value,
        protected_session,
        castable_format_count,
        castable_formats,
        interface_id,
        resource
    );
    if (SUCCEEDED(result) && resource != nullptr) {
        observe_created_d3d12_resource("committed3", *resource);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE probe_create_placed_resource2(
    ID3D12Device10* const device,
    ID3D12Heap* const heap,
    const UINT64 heap_offset,
    const D3D12_RESOURCE_DESC1* const description,
    const D3D12_BARRIER_LAYOUT initial_layout,
    const D3D12_CLEAR_VALUE* const clear_value,
    const UINT32 castable_format_count,
    const DXGI_FORMAT* const castable_formats,
    REFIID interface_id,
    void** const resource
) {
    const auto create = real_create_placed_resource2;
    if (create == nullptr) {
        return E_UNEXPECTED;
    }
    const auto result = create(
        device,
        heap,
        heap_offset,
        description,
        initial_layout,
        clear_value,
        castable_format_count,
        castable_formats,
        interface_id,
        resource
    );
    if (SUCCEEDED(result) && resource != nullptr) {
        observe_created_d3d12_resource("placed2", *resource);
    }
    return result;
}

void STDMETHODCALLTYPE probe_create_render_target_view(
    ID3D12Device* const device,
    ID3D12Resource* const resource,
    const D3D12_RENDER_TARGET_VIEW_DESC* const description,
    const D3D12_CPU_DESCRIPTOR_HANDLE destination
) {
    const auto create = real_create_render_target_view;
    if (create != nullptr) {
        create(device, resource, description, destination);
    }
    remember_render_target_view(resource, destination);
}

void STDMETHODCALLTYPE probe_copy_descriptors(
    ID3D12Device* const device,
    const UINT destination_ranges, const D3D12_CPU_DESCRIPTOR_HANDLE* const destinations,
    const UINT* const destination_sizes,
    const UINT source_ranges, const D3D12_CPU_DESCRIPTOR_HANDLE* const sources,
    const UINT* const source_sizes, const D3D12_DESCRIPTOR_HEAP_TYPE type
) {
    real_copy_descriptors(device, destination_ranges, destinations, destination_sizes,
                          source_ranges, sources, source_sizes, type);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
        remember_copied_render_target_views(device, destination_ranges, destinations, destination_sizes,
                                            source_ranges, sources, source_sizes);
}

void STDMETHODCALLTYPE probe_copy_descriptors_simple(
    ID3D12Device* const device, const UINT count,
    const D3D12_CPU_DESCRIPTOR_HANDLE destination, const D3D12_CPU_DESCRIPTOR_HANDLE source,
    const D3D12_DESCRIPTOR_HEAP_TYPE type
) {
    real_copy_descriptors_simple(device, count, destination, source, type);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
        remember_copied_render_target_views(device, 1U, &destination, &count, 1U, &source, &count);
}

void STDMETHODCALLTYPE probe_create_depth_stencil_view(
    ID3D12Device* const device,
    ID3D12Resource* const resource,
    const D3D12_DEPTH_STENCIL_VIEW_DESC* const description,
    const D3D12_CPU_DESCRIPTOR_HANDLE destination
) {
    const auto create = real_create_depth_stencil_view;
    if (create != nullptr) {
        create(device, resource, description, destination);
    }
    remember_depth_stencil_view(resource, destination);
}

void install_d3d12_resource_probe(
    ID3D12Device* const device
) noexcept {
    if (device == nullptr) {
        return;
    }

    xrfb::gpu_crash::attach(device);
    xrfb::afw::shadow_capture::initialize(device, &log_fh6_driver_message);
    constexpr std::size_t create_command_list_vtable_index = 12U;
    constexpr std::size_t create_render_target_view_vtable_index = 20U;
    constexpr std::size_t create_depth_stencil_view_vtable_index = 21U;
    constexpr std::size_t create_committed_resource_vtable_index = 27U;
    constexpr std::size_t create_placed_resource_vtable_index = 29U;
    auto** const vtable = *reinterpret_cast<void***>(device);
    if (vtable == nullptr) {
        return;
    }

    AcquireSRWLockExclusive(&d3d12_probe_lock);
    if (probed_device_vtable == vtable) {
        ReleaseSRWLockExclusive(&d3d12_probe_lock);
        return;
    }
    if (probed_device_vtable != nullptr) {
        log_message(
            "d3d12 resource probe skipped: a different device vtable is already active"
        );
        ReleaseSRWLockExclusive(&d3d12_probe_lock);
        return;
    }

    auto* const command_list_slot =
        &vtable[create_command_list_vtable_index];
    auto* const render_target_view_slot =
        &vtable[create_render_target_view_vtable_index];
    auto* const depth_stencil_view_slot =
        &vtable[create_depth_stencil_view_vtable_index];
    auto* const committed_slot =
        &vtable[create_committed_resource_vtable_index];
    auto* const placed_slot = &vtable[create_placed_resource_vtable_index];
    DWORD command_list_protection{};
    DWORD render_target_view_protection{};
    DWORD depth_stencil_view_protection{};
    DWORD committed_protection{};
    DWORD placed_protection{};
    if (VirtualProtect(
            command_list_slot,
            sizeof(*command_list_slot),
            PAGE_READWRITE,
            &command_list_protection
        ) == FALSE ||
        VirtualProtect(
            render_target_view_slot,
            sizeof(*render_target_view_slot),
            PAGE_READWRITE,
            &render_target_view_protection
        ) == FALSE ||
        VirtualProtect(
            depth_stencil_view_slot,
            sizeof(*depth_stencil_view_slot),
            PAGE_READWRITE,
            &depth_stencil_view_protection
        ) == FALSE ||
        VirtualProtect(
            committed_slot,
            sizeof(*committed_slot),
            PAGE_READWRITE,
            &committed_protection
        ) == FALSE ||
        VirtualProtect(
            placed_slot,
            sizeof(*placed_slot),
            PAGE_READWRITE,
            &placed_protection
        ) == FALSE) {
        DWORD ignored{};
        if (command_list_protection != 0U) {
            VirtualProtect(
                command_list_slot,
                sizeof(*command_list_slot),
                command_list_protection,
                &ignored
            );
        }
        if (committed_protection != 0U) {
            VirtualProtect(
                committed_slot,
                sizeof(*committed_slot),
                committed_protection,
                &ignored
            );
        }
        if (render_target_view_protection != 0U) {
            VirtualProtect(
                render_target_view_slot,
                sizeof(*render_target_view_slot),
                render_target_view_protection,
                &ignored
            );
        }
        if (depth_stencil_view_protection != 0U) {
            VirtualProtect(
                depth_stencil_view_slot,
                sizeof(*depth_stencil_view_slot),
                depth_stencil_view_protection,
                &ignored
            );
        }
        if (placed_protection != 0U) {
            VirtualProtect(
                placed_slot,
                sizeof(*placed_slot),
                placed_protection,
                &ignored
            );
        }
        log_essential_message(
            "d3d12 resource probe unavailable: VirtualProtect error=%lu",
            GetLastError()
        );
        ReleaseSRWLockExclusive(&d3d12_probe_lock);
        return;
    }

    // ID3D12Device::CopyDescriptors and CopyDescriptorsSimple.
    if (DWORD copy_protection{}; VirtualProtect(&vtable[23], 2U * sizeof(vtable[23]), PAGE_READWRITE, &copy_protection)) {
        real_copy_descriptors = reinterpret_cast<CopyDescriptorsFn>(vtable[23]);
        real_copy_descriptors_simple = reinterpret_cast<CopyDescriptorsSimpleFn>(vtable[24]);
        InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(&vtable[23]),
                                   reinterpret_cast<PVOID>(&probe_copy_descriptors));
        InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(&vtable[24]),
                                   reinterpret_cast<PVOID>(&probe_copy_descriptors_simple));
        DWORD unused{};
        VirtualProtect(&vtable[23], 2U * sizeof(vtable[23]), copy_protection, &unused);
    } else {
        log_essential_message("d3d12 descriptor copy probe unavailable: VirtualProtect error=%lu", GetLastError());
    }

    real_create_command_list =
        reinterpret_cast<CreateCommandListFn>(*command_list_slot);
    real_create_render_target_view =
        reinterpret_cast<CreateRenderTargetViewFn>(*render_target_view_slot);
    real_create_depth_stencil_view =
        reinterpret_cast<CreateDepthStencilViewFn>(*depth_stencil_view_slot);
    real_create_committed_resource =
        reinterpret_cast<CreateCommittedResourceFn>(*committed_slot);
    real_create_placed_resource =
        reinterpret_cast<CreatePlacedResourceFn>(*placed_slot);
    InterlockedExchangePointer(
        reinterpret_cast<PVOID volatile*>(command_list_slot),
        reinterpret_cast<PVOID>(&probe_create_command_list)
    );
    InterlockedExchangePointer(
        reinterpret_cast<PVOID volatile*>(render_target_view_slot),
        reinterpret_cast<PVOID>(&probe_create_render_target_view)
    );
    InterlockedExchangePointer(
        reinterpret_cast<PVOID volatile*>(depth_stencil_view_slot),
        reinterpret_cast<PVOID>(&probe_create_depth_stencil_view)
    );
    InterlockedExchangePointer(
        reinterpret_cast<PVOID volatile*>(committed_slot),
        reinterpret_cast<PVOID>(&probe_create_committed_resource)
    );
    InterlockedExchangePointer(
        reinterpret_cast<PVOID volatile*>(placed_slot),
        reinterpret_cast<PVOID>(&probe_create_placed_resource)
    );
    DWORD ignored{};
    VirtualProtect(
        command_list_slot,
        sizeof(*command_list_slot),
        command_list_protection,
        &ignored
    );
    VirtualProtect(
        render_target_view_slot,
        sizeof(*render_target_view_slot),
        render_target_view_protection,
        &ignored
    );
    VirtualProtect(
        depth_stencil_view_slot,
        sizeof(*depth_stencil_view_slot),
        depth_stencil_view_protection,
        &ignored
    );
    VirtualProtect(
        committed_slot,
        sizeof(*committed_slot),
        committed_protection,
        &ignored
    );
    VirtualProtect(
        placed_slot,
        sizeof(*placed_slot),
        placed_protection,
        &ignored
    );
    FlushInstructionCache(
        GetCurrentProcess(),
        command_list_slot,
        sizeof(*command_list_slot)
    );
    FlushInstructionCache(
        GetCurrentProcess(),
        render_target_view_slot,
        sizeof(*render_target_view_slot)
    );
    FlushInstructionCache(
        GetCurrentProcess(),
        depth_stencil_view_slot,
        sizeof(*depth_stencil_view_slot)
    );
    FlushInstructionCache(
        GetCurrentProcess(),
        committed_slot,
        sizeof(*committed_slot)
    );
    FlushInstructionCache(
        GetCurrentProcess(),
        placed_slot,
        sizeof(*placed_slot)
    );

    ID3D12Device10* device10{};
    if (SUCCEEDED(device->QueryInterface(
            __uuidof(ID3D12Device10),
            reinterpret_cast<void**>(&device10)
        ))) {
        auto** const modern_vtable = *reinterpret_cast<void***>(device10);
        const auto patch_modern_slot = [modern_vtable](
            const std::size_t index,
            void* const replacement
        ) noexcept -> void* {
            auto* const slot = &modern_vtable[index];
            DWORD previous_protection{};
            if (VirtualProtect(
                    slot,
                    sizeof(*slot),
                    PAGE_READWRITE,
                    &previous_protection
                ) == FALSE) {
                return nullptr;
            }
            auto* const original = *slot;
            InterlockedExchangePointer(
                reinterpret_cast<PVOID volatile*>(slot),
                replacement
            );
            DWORD ignored{};
            VirtualProtect(
                slot,
                sizeof(*slot),
                previous_protection,
                &ignored
            );
            FlushInstructionCache(
                GetCurrentProcess(),
                slot,
                sizeof(*slot)
            );
            return original;
        };

        constexpr std::size_t create_command_list1_index = 51U;
        constexpr std::size_t create_committed_resource1_index = 53U;
        constexpr std::size_t create_committed_resource2_index = 69U;
        constexpr std::size_t create_placed_resource1_index = 70U;
        constexpr std::size_t create_committed_resource3_index = 76U;
        constexpr std::size_t create_placed_resource2_index = 77U;
        real_create_command_list1 =
            reinterpret_cast<CreateCommandList1Fn>(
                patch_modern_slot(
                    create_command_list1_index,
                    reinterpret_cast<void*>(
                        &probe_create_command_list1
                    )
                )
            );
        real_create_committed_resource1 =
            reinterpret_cast<CreateCommittedResource1Fn>(
                patch_modern_slot(
                    create_committed_resource1_index,
                    reinterpret_cast<void*>(
                        &probe_create_committed_resource1
                    )
                )
            );
        real_create_committed_resource2 =
            reinterpret_cast<CreateCommittedResource2Fn>(
                patch_modern_slot(
                    create_committed_resource2_index,
                    reinterpret_cast<void*>(
                        &probe_create_committed_resource2
                    )
                )
            );
        real_create_placed_resource1 =
            reinterpret_cast<CreatePlacedResource1Fn>(
                patch_modern_slot(
                    create_placed_resource1_index,
                    reinterpret_cast<void*>(
                        &probe_create_placed_resource1
                    )
                )
            );
        real_create_committed_resource3 =
            reinterpret_cast<CreateCommittedResource3Fn>(
                patch_modern_slot(
                    create_committed_resource3_index,
                    reinterpret_cast<void*>(
                        &probe_create_committed_resource3
                    )
                )
            );
        real_create_placed_resource2 =
            reinterpret_cast<CreatePlacedResource2Fn>(
                patch_modern_slot(
                    create_placed_resource2_index,
                    reinterpret_cast<void*>(
                        &probe_create_placed_resource2
                    )
                )
            );
        if (real_create_command_list1 != nullptr &&
            real_create_committed_resource1 != nullptr &&
            real_create_committed_resource2 != nullptr &&
            real_create_placed_resource1 != nullptr &&
            real_create_committed_resource3 != nullptr &&
            real_create_placed_resource2 != nullptr) {
            probed_device10_vtable = modern_vtable;
            log_message(
                "d3d12 modern resource probe installed device10=%p vtable=%p",
                static_cast<void*>(device10),
                static_cast<void*>(modern_vtable)
            );
        } else {
            log_essential_message(
                "d3d12 modern resource probe incomplete: vtable patch failed"
            );
        }
        device10->Release();
    } else {
        log_essential_message("d3d12 modern resource probe unavailable: device10 QI failed");
    }
    probed_device_vtable = vtable;
    log_message(
        "d3d12 resource probe installed device=%p vtable=%p",
        static_cast<void*>(device),
        static_cast<void*>(vtable)
    );
    ReleaseSRWLockExclusive(&d3d12_probe_lock);
}

void log_process_identity() noexcept {
    try {
        const auto image_path = process_image_path();
        WIN32_FILE_ATTRIBUTE_DATA attributes{};
        const auto has_attributes = GetFileAttributesExW(
            image_path.c_str(),
            GetFileExInfoStandard,
            &attributes
        ) != FALSE;
        const auto image_size = has_attributes
            ? (static_cast<std::uint64_t>(attributes.nFileSizeHigh) << 32U) |
                attributes.nFileSizeLow
            : 0U;
        const auto write_time = has_attributes
            ? (static_cast<std::uint64_t>(
                   attributes.ftLastWriteTime.dwHighDateTime
               ) << 32U) |
                attributes.ftLastWriteTime.dwLowDateTime
            : 0U;

        UINT32 package_length{};
        auto package_result = GetCurrentPackageFullName(
            &package_length,
            nullptr
        );
        std::wstring package;
        if (package_result == ERROR_INSUFFICIENT_BUFFER &&
            package_length != 0U) {
            std::vector<wchar_t> buffer(package_length);
            package_result = GetCurrentPackageFullName(
                &package_length,
                buffer.data()
            );
            if (package_result == ERROR_SUCCESS) {
                package.assign(buffer.data());
            }
        }

        const auto image_utf8 = utf8(image_path);
        const auto package_utf8 = utf8(package);
        log_message(
            "probe=fh6-camera-v1 image=\"%s\" size=%llu writeTime=%llu package=\"%s\" log=\"%s\"",
            image_utf8.c_str(),
            static_cast<unsigned long long>(image_size),
            static_cast<unsigned long long>(write_time),
            package_utf8.empty() ? "unpackaged" : package_utf8.c_str(),
            utf8(log_path()).c_str()
        );
    } catch (...) {
        log_essential_message("probe=fh6-camera-v1 process identity unavailable");
    }
}

[[nodiscard]] FARPROC resolve(const char* name) noexcept {
    return real_dxgi == nullptr ? nullptr : GetProcAddress(real_dxgi, name);
}

void resolve_forwarders() noexcept;

[[nodiscard]] HMODULE load_sibling_reshade(
    bool& reshade_present
) noexcept {
    reshade_present = false;
    std::array<wchar_t, 32768> path{};
    const auto length = GetModuleFileNameW(
        proxy_module,
        path.data(),
        static_cast<DWORD>(path.size())
    );
    if (length == 0U || length >= path.size()) {
        return nullptr;
    }

    std::size_t filename_offset = length;
    while (filename_offset != 0U &&
           path[filename_offset - 1U] != L'\\' &&
           path[filename_offset - 1U] != L'/') {
        --filename_offset;
    }
    constexpr std::wstring_view filename{L"dxgi_reshade.dll"};
    if (filename_offset + filename.size() + 1U > path.size()) {
        return nullptr;
    }
    std::copy(filename.begin(), filename.end(), path.begin() + filename_offset);
    path[filename_offset + filename.size()] = L'\0';

    const auto attributes = GetFileAttributesW(path.data());
    reshade_present = attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0U;
    return reshade_present ? LoadLibraryW(path.data()) : nullptr;
}

BOOL CALLBACK initialize_real_dxgi(
    PINIT_ONCE,
    PVOID,
    PVOID*
) noexcept {
    const auto diagnostics = xrfb::performance_diagnostics_enabled();
    log_essential_message("Performance diagnostics %s (startup setting; restart game and VR host to change)",
        diagnostics ? "enabled" : "disabled");
    write_startup_diagnostic_marker("initialize_real_dxgi entered");
    bool reshade_present{};
    write_startup_diagnostic_marker("checking for sibling dxgi_reshade.dll");
    reshade_module = load_sibling_reshade(reshade_present);
    if (reshade_present && reshade_module == nullptr) {
        write_startup_diagnostic_marker("loading dxgi_reshade.dll failed");
        return FALSE;
    }
    write_startup_diagnostic_marker(
        reshade_present
            ? "sibling dxgi_reshade.dll loaded"
            : "sibling dxgi_reshade.dll absent"
    );

    std::array<wchar_t, 32768> system_directory{};
    write_startup_diagnostic_marker("querying Windows system directory");
    const auto length = GetSystemDirectoryW(
        system_directory.data(),
        static_cast<UINT>(system_directory.size())
    );
    if (length == 0U || length >= system_directory.size()) {
        write_startup_diagnostic_marker("system directory query failed");
        return FALSE;
    }
    write_startup_diagnostic_marker("system directory query completed");

    std::wstring system_dxgi{system_directory.data(), length};
    system_dxgi += L"\\dxgi.dll";
    write_startup_diagnostic_marker("loading system dxgi.dll");
    real_dxgi = LoadLibraryW(system_dxgi.c_str());
    const auto load_error = GetLastError();
    if (real_dxgi == nullptr || real_dxgi == proxy_module) {
        if (real_dxgi == proxy_module) {
            write_startup_diagnostic_marker(
                "loading system dxgi.dll returned the proxy module"
            );
        } else {
            std::array<char, 96> failure{};
            _snprintf_s(
                failure.data(),
                failure.size(),
                _TRUNCATE,
                "loading system dxgi.dll failed; error=%lu",
                load_error
            );
            write_startup_diagnostic_marker(failure.data());
        }
        real_dxgi = nullptr;
        return FALSE;
    }
    write_startup_diagnostic_marker("system dxgi.dll loaded");

    write_startup_diagnostic_marker("resolving system DXGI exports");
    resolve_forwarders();
    write_startup_diagnostic_marker("system DXGI exports resolved");
    if (real_create_factory == nullptr ||
        real_create_factory1 == nullptr ||
        real_create_factory2 == nullptr) {
        write_startup_diagnostic_marker("required DXGI factory export missing");
        FreeLibrary(real_dxgi);
        real_dxgi = nullptr;
        return FALSE;
    }

    if (g_real_SetAppCompatStringPointer != nullptr &&
        deferred_appcompat_pending.exchange(
            false,
            std::memory_order_acq_rel
        )) {
        write_startup_diagnostic_marker(
            "replaying deferred SetAppCompatStringPointer"
        );
        using SetAppCompatStringPointerFn = HRESULT(WINAPI*)(
            SIZE_T,
            const char*
        );
        const auto set_appcompat = reinterpret_cast<
            SetAppCompatStringPointerFn
        >(g_real_SetAppCompatStringPointer);
        static_cast<void>(set_appcompat(
            deferred_appcompat_value.load(std::memory_order_acquire),
            deferred_appcompat_string.load(std::memory_order_acquire)
        ));
        write_startup_diagnostic_marker(
            "deferred SetAppCompatStringPointer replayed"
        );
    }

    write_startup_diagnostic_marker("entering normal CheekyRender logger");
    log_essential_message(
        "loaded %ssystem DXGI and initialized CheekyRender proxy",
        reshade_present ? "ReShade plus " : ""
    );
    write_startup_diagnostic_marker("normal CheekyRender logger completed");
    log_essential_message(
        "d3d12 create-device IAT probe %s",
        d3d12_create_device_iat_installed ? "installed" : "unavailable"
    );
    log_process_identity();
    write_startup_diagnostic_marker("process identity logging completed");
    if (is_fh6_process()) {
        write_startup_diagnostic_marker("starting FH6 DLSS interop worker");
        const auto dlss_started = xrfb::dlss::start_nr_interop(
            &log_fh6_driver_message,
            &append_frame_correlation_trace,
            &open_tracking_control_block,
            &query_local_video_memory
        );
        log_essential_message(
            "fh6 DLSS interop worker %s",
            dlss_started ? "started" : "not started"
        );
        write_startup_diagnostic_marker("FH6 DLSS interop worker returned");
        if (weather_probe_requested()) {
            write_startup_diagnostic_marker("starting FH6 weather worker");
            const auto weather_started = xrfb::fh6::start_weather_probe(
                GetModuleHandleW(nullptr),
                &log_fh6_driver_message
            );
            log_essential_message(
                "fh6 weather probe worker %s",
                weather_started ? "started" : "not started"
            );
            write_startup_diagnostic_marker("FH6 weather worker returned");
        } else {
            log_essential_message("fh6 weather probe disabled: marker absent");
        }
        write_startup_diagnostic_marker("starting FH6 driver hook worker");
        const auto started = xrfb::fh6::start_driver_hook(
            GetModuleHandleW(nullptr),
            &read_fh6_driver_pose,
            &read_fh6_vertical_fov_degrees,
            &read_fh6_far_chase_fov_offset,
            &read_fh6_camera_motion,
            &observe_fh6_driver_pose_applied,
            &log_fh6_driver_message,
            &observe_fh6_profile_discovery,
            camera_writer_telemetry_requested()
        );
        log_essential_message(
            "fh6 driver hook worker %s",
            started ? "started" : "not started"
        );
        write_startup_diagnostic_marker("FH6 driver hook worker returned");
        write_startup_diagnostic_marker("starting FH6 vehicle LOD worker");
        const auto lod_started = xrfb::fh6::start_car_lod_controller(
            GetModuleHandleW(nullptr),
            &open_tracking_control_block,
            &log_fh6_driver_message
        );
        log_essential_message(
            "fh6 vehicle LOD worker %s",
            lod_started ? "started" : "not started"
        );
        write_startup_diagnostic_marker("FH6 vehicle LOD worker returned");
    }
    write_startup_diagnostic_marker("initialize_real_dxgi completed");
    return TRUE;
}

[[nodiscard]] bool ensure_real_dxgi() noexcept {
    return InitOnceExecuteOnce(
        &real_dxgi_once,
        initialize_real_dxgi,
        nullptr,
        nullptr
    ) != FALSE;
}

class SwapChainProxy;

void wrap_swapchain(
    IDXGISwapChain** output,
    IUnknown* device
) noexcept;
void wrap_swapchain1(
    IDXGISwapChain1** output,
    IUnknown* device
) noexcept;

void capture_d3d12_backbuffer_sample(
    IDXGISwapChain4* const swapchain,
    ID3D12CommandQueue* const queue,
    const std::uint64_t swapchain_id
) noexcept {
    using Microsoft::WRL::ComPtr;

    ComPtr<ID3D12Device> device;
    auto result = queue->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(result)) {
        log_message(
            "d3d12 capture skipped: GetDevice hr=0x%08X",
            static_cast<unsigned>(result)
        );
        return;
    }

    ComPtr<ID3D12Resource> backbuffer;
    const auto backbuffer_index = swapchain->GetCurrentBackBufferIndex();
    result = swapchain->GetBuffer(
        backbuffer_index,
        IID_PPV_ARGS(&backbuffer)
    );
    if (FAILED(result)) {
        log_message(
            "d3d12 capture skipped: GetBuffer(%u) hr=0x%08X",
            backbuffer_index,
            static_cast<unsigned>(result)
        );
        return;
    }

    const auto source_description = backbuffer->GetDesc();
    if (source_description.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        source_description.SampleDesc.Count != 1U ||
        source_description.Width == 0U ||
        source_description.Height == 0U) {
        log_message(
            "d3d12 capture skipped: unsupported backbuffer dimension/sample"
        );
        return;
    }

    constexpr UINT sample_limit = 64U;
    const auto sample_width = static_cast<UINT>(
        std::min<std::uint64_t>(source_description.Width, sample_limit)
    );
    const auto sample_height = std::min<UINT>(
        source_description.Height,
        sample_limit
    );

    auto sample_description = source_description;
    sample_description.Width = sample_width;
    sample_description.Height = sample_height;
    sample_description.DepthOrArraySize = 1;
    sample_description.MipLevels = 1;

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT row_count{};
    UINT64 row_size{};
    UINT64 total_size{};
    device->GetCopyableFootprints(
        &sample_description,
        0,
        1,
        0,
        &footprint,
        &row_count,
        &row_size,
        &total_size
    );
    if (total_size == 0U || row_count == 0U || row_size == 0U) {
        log_message("d3d12 capture skipped: empty copy footprint");
        return;
    }

    D3D12_HEAP_PROPERTIES readback_heap{};
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    readback_heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    readback_heap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    readback_heap.CreationNodeMask = 1;
    readback_heap.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC readback_description{};
    readback_description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    readback_description.Alignment = 0;
    readback_description.Width = total_size;
    readback_description.Height = 1;
    readback_description.DepthOrArraySize = 1;
    readback_description.MipLevels = 1;
    readback_description.Format = DXGI_FORMAT_UNKNOWN;
    readback_description.SampleDesc.Count = 1;
    readback_description.SampleDesc.Quality = 0;
    readback_description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    readback_description.Flags = D3D12_RESOURCE_FLAG_NONE;

    ComPtr<ID3D12Resource> readback;
    result = device->CreateCommittedResource(
        &readback_heap,
        D3D12_HEAP_FLAG_NONE,
        &readback_description,
        D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr,
        IID_PPV_ARGS(&readback)
    );
    if (FAILED(result)) {
        log_message(
            "d3d12 capture skipped: CreateCommittedResource hr=0x%08X",
            static_cast<unsigned>(result)
        );
        return;
    }

    ComPtr<ID3D12CommandAllocator> allocator;
    result = device->CreateCommandAllocator(
        D3D12_COMMAND_LIST_TYPE_DIRECT,
        IID_PPV_ARGS(&allocator)
    );
    if (FAILED(result)) {
        log_message(
            "d3d12 capture skipped: CreateCommandAllocator hr=0x%08X",
            static_cast<unsigned>(result)
        );
        return;
    }

    ComPtr<ID3D12GraphicsCommandList> command_list;
    result = device->CreateCommandList(
        0,
        D3D12_COMMAND_LIST_TYPE_DIRECT,
        allocator.Get(),
        nullptr,
        IID_PPV_ARGS(&command_list)
    );
    if (FAILED(result)) {
        log_message(
            "d3d12 capture skipped: CreateCommandList hr=0x%08X",
            static_cast<unsigned>(result)
        );
        return;
    }

    D3D12_RESOURCE_BARRIER to_copy{};
    to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_copy.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    to_copy.Transition.pResource = backbuffer.Get();
    to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    command_list->ResourceBarrier(1, &to_copy);

    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = readback.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = footprint;

    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = backbuffer.Get();
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    source.SubresourceIndex = 0;

    const D3D12_BOX source_box{
        0U,
        0U,
        0U,
        sample_width,
        sample_height,
        1U,
    };
    command_list->CopyTextureRegion(
        &destination,
        0,
        0,
        0,
        &source,
        &source_box
    );

    std::swap(
        to_copy.Transition.StateBefore,
        to_copy.Transition.StateAfter
    );
    command_list->ResourceBarrier(1, &to_copy);

    result = command_list->Close();
    if (FAILED(result)) {
        log_message(
            "d3d12 capture skipped: command list Close hr=0x%08X",
            static_cast<unsigned>(result)
        );
        return;
    }

    ID3D12CommandList* lists[] = {command_list.Get()};
    queue->ExecuteCommandLists(1, lists);

    ComPtr<ID3D12Fence> fence;
    result = device->CreateFence(
        0,
        D3D12_FENCE_FLAG_NONE,
        IID_PPV_ARGS(&fence)
    );
    if (FAILED(result)) {
        log_message(
            "d3d12 capture skipped: CreateFence hr=0x%08X",
            static_cast<unsigned>(result)
        );
        return;
    }

    constexpr UINT64 fence_value = 1;
    result = queue->Signal(fence.Get(), fence_value);
    if (FAILED(result)) {
        log_message(
            "d3d12 capture skipped: queue Signal hr=0x%08X",
            static_cast<unsigned>(result)
        );
        return;
    }

    const auto event_handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (event_handle == nullptr) {
        log_essential_message("d3d12 capture skipped: CreateEventW failed");
        return;
    }

    result = fence->SetEventOnCompletion(fence_value, event_handle);
    if (SUCCEEDED(result)) {
        const auto wait = WaitForSingleObject(event_handle, 5000U);
        if (wait != WAIT_OBJECT_0) {
            result = HRESULT_FROM_WIN32(
                wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError()
            );
        }
    }
    CloseHandle(event_handle);

    if (FAILED(result)) {
        log_message(
            "d3d12 capture skipped: fence wait hr=0x%08X",
            static_cast<unsigned>(result)
        );
        return;
    }

    const D3D12_RANGE read_range{0U, static_cast<SIZE_T>(total_size)};
    const std::uint8_t* mapped{};
    result = readback->Map(
        0,
        &read_range,
        reinterpret_cast<void**>(
            const_cast<std::uint8_t**>(&mapped)
        )
    );
    if (FAILED(result) || mapped == nullptr) {
        log_message(
            "d3d12 capture skipped: readback Map hr=0x%08X",
            static_cast<unsigned>(result)
        );
        return;
    }

    constexpr std::uint64_t fnv_offset = 14695981039346656037ULL;
    constexpr std::uint64_t fnv_prime = 1099511628211ULL;
    auto hash = fnv_offset;
    for (UINT row = 0; row < row_count; ++row) {
        const auto* bytes =
            mapped + footprint.Offset +
            static_cast<std::size_t>(row) * footprint.Footprint.RowPitch;
        for (UINT64 column = 0; column < row_size; ++column) {
            hash ^= bytes[column];
            hash *= fnv_prime;
        }
    }

    const D3D12_RANGE written_range{0U, 0U};
    readback->Unmap(0, &written_range);
    log_message(
        "swapchain=%llu d3d12 capture ok backbuffer=%u sample=%ux%u rows=%u rowBytes=%llu hash=%016llX",
        static_cast<unsigned long long>(swapchain_id),
        backbuffer_index,
        sample_width,
        sample_height,
        row_count,
        static_cast<unsigned long long>(row_size),
        static_cast<unsigned long long>(hash)
    );
}

void log_d3d12_identity(
    const std::uint64_t swapchain_id,
    ID3D12CommandQueue* const queue
) noexcept {
    using Microsoft::WRL::ComPtr;

    if (queue == nullptr) {
        log_message(
            "swapchain=%llu graphics=D3D11-or-unknown",
            static_cast<unsigned long long>(swapchain_id)
        );
        return;
    }

    const auto queue_description = queue->GetDesc();
    ComPtr<ID3D12Device> device;
    const auto device_result = queue->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(device_result)) {
        log_message(
            "swapchain=%llu graphics=D3D12 queueType=%u priority=%d nodeMask=0x%X flags=0x%X GetDeviceHr=0x%08X",
            static_cast<unsigned long long>(swapchain_id),
            static_cast<unsigned>(queue_description.Type),
            queue_description.Priority,
            queue_description.NodeMask,
            static_cast<unsigned>(queue_description.Flags),
            static_cast<unsigned>(device_result)
        );
        return;
    }

    const auto luid = device->GetAdapterLuid();
    log_message(
        "swapchain=%llu graphics=D3D12 queueType=%u priority=%d nodeMask=0x%X flags=0x%X adapterLuid=%08X:%08X",
        static_cast<unsigned long long>(swapchain_id),
        static_cast<unsigned>(queue_description.Type),
        queue_description.Priority,
        queue_description.NodeMask,
        static_cast<unsigned>(queue_description.Flags),
        static_cast<unsigned>(luid.HighPart),
        static_cast<unsigned>(luid.LowPart)
    );

    if (real_create_factory1 == nullptr) {
        return;
    }

    const auto create_factory = reinterpret_cast<CreateFactoryFn>(
        real_create_factory1
    );
    ComPtr<IDXGIFactory4> factory;
    auto result = create_factory(
        __uuidof(IDXGIFactory4),
        reinterpret_cast<void**>(factory.GetAddressOf())
    );
    if (FAILED(result)) {
        return;
    }

    ComPtr<IDXGIAdapter4> adapter;
    result = factory->EnumAdapterByLuid(
        luid,
        IID_PPV_ARGS(&adapter)
    );
    if (FAILED(result)) {
        return;
    }

    DXGI_ADAPTER_DESC3 description{};
    result = adapter->GetDesc3(&description);
    if (FAILED(result)) {
        return;
    }
    log_message(
        "swapchain=%llu adapter=\"%s\" vendor=0x%04X device=0x%04X subsystem=0x%08X revision=0x%X dedicatedVideo=%llu dedicatedSystem=%llu sharedSystem=%llu adapterFlags=0x%X",
        static_cast<unsigned long long>(swapchain_id),
        utf8(description.Description).c_str(),
        description.VendorId,
        description.DeviceId,
        description.SubSysId,
        description.Revision,
        static_cast<unsigned long long>(description.DedicatedVideoMemory),
        static_cast<unsigned long long>(description.DedicatedSystemMemory),
        static_cast<unsigned long long>(description.SharedSystemMemory),
        static_cast<unsigned>(description.Flags)
    );
}

[[nodiscard]] bool query_local_video_memory(
    const LUID adapter_luid,
    xrfb::dlss::LocalVideoMemorySnapshot& snapshot
) noexcept {
    using Microsoft::WRL::ComPtr;

    snapshot = {};
    if (real_create_factory1 == nullptr) {
        return false;
    }
    const auto create_factory = reinterpret_cast<CreateFactoryFn>(
        real_create_factory1
    );
    ComPtr<IDXGIFactory4> factory;
    auto result = create_factory(
        __uuidof(IDXGIFactory4),
        reinterpret_cast<void**>(factory.GetAddressOf())
    );
    if (FAILED(result)) {
        return false;
    }
    ComPtr<IDXGIAdapter4> adapter;
    result = factory->EnumAdapterByLuid(
        adapter_luid,
        IID_PPV_ARGS(&adapter)
    );
    if (FAILED(result)) {
        return false;
    }
    DXGI_ADAPTER_DESC3 description{};
    DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
    if (FAILED(adapter->GetDesc3(&description)) ||
        FAILED(adapter->QueryVideoMemoryInfo(
            0U,
            DXGI_MEMORY_SEGMENT_GROUP_LOCAL,
            &memory
        ))) {
        return false;
    }
    snapshot.dedicated_capacity_bytes = description.DedicatedVideoMemory;
    snapshot.budget_bytes = memory.Budget;
    snapshot.current_usage_bytes = memory.CurrentUsage;
    snapshot.current_reservation_bytes = memory.CurrentReservation;
    snapshot.available_for_reservation_bytes =
        memory.AvailableForReservation;
    return true;
}

class SharedFrameProducer {
public:
    SharedFrameProducer(
        IDXGISwapChain4* const swapchain,
        ID3D12CommandQueue* const queue,
        const std::uint64_t swapchain_id
    )
        : swapchain_(swapchain),
          queue_(queue),
          swapchain_id_(static_cast<std::uint32_t>(swapchain_id)),
          producer_pid_(GetCurrentProcessId()) {
        fg_.set_log_sink([](const char* message) noexcept {log_message("%s",message);});
        const auto mapping_name = xrfb::frame_transport_mapping_name(
            producer_pid_,
            swapchain_id_
        );
        mapping_ = CreateFileMappingW(
            INVALID_HANDLE_VALUE,
            nullptr,
            PAGE_READWRITE,
            0,
            static_cast<DWORD>(sizeof(xrfb::FrameTransportBlockV1)),
            mapping_name.c_str()
        );
        if (mapping_ == nullptr) {
            log_essential_message(
                "swapchain=%llu shared transport unavailable CreateFileMapping error=%lu",
                static_cast<unsigned long long>(swapchain_id),
                GetLastError()
            );
            return;
        }

        block_ = static_cast<xrfb::FrameTransportBlockV1*>(
            MapViewOfFile(
                mapping_,
                FILE_MAP_ALL_ACCESS,
                0,
                0,
                sizeof(xrfb::FrameTransportBlockV1)
            )
        );
        if (block_ == nullptr) {
            log_essential_message(
                "swapchain=%llu shared transport unavailable MapViewOfFile error=%lu",
                static_cast<unsigned long long>(swapchain_id),
                GetLastError()
            );
            CloseHandle(mapping_);
            mapping_ = nullptr;
            return;
        }

        frame_ready_event_ = CreateEventW(
            nullptr, FALSE, FALSE,
            xrfb::frame_transport_ready_event_name(producer_pid_, swapchain_id_).c_str()
        );
        if (!frame_ready_event_) {
            log_essential_message("swapchain=%u push receiver unavailable CreateEvent error=%lu; polling remains",
                swapchain_id_, GetLastError());
        }
        xrfb::initialize_frame_transport_block(*block_);
        {
            xrfb::FrameTransportWriteGuard update{*block_};
            block_->producer_pid = producer_pid_;
            block_->swapchain_id = swapchain_id_;
        }
    }

    ~SharedFrameProducer() {
        stop_fg_publisher();
        std::lock_guard lock{fg_publish_mutex_};
        if (block_ != nullptr) {
            {
                xrfb::FrameTransportWriteGuard update{*block_};
                block_->state = static_cast<std::uint32_t>(
                    xrfb::FrameTransportState::unavailable
                );
            }
            release_resources();
            UnmapViewOfFile(block_);
        }
        if (mapping_ != nullptr) {
            CloseHandle(mapping_);
        }
        close_fg_publisher_events();
        // Only the sampled queue-tail marker uses this mapping. Preserve it
        // across FG resets; unmap after the producer shuts down.
        if (native_tail_probe_.mapped && native_tail_probe_.readback) {
            native_tail_probe_.readback->Unmap(0U, nullptr);
            native_tail_probe_.mapped = nullptr;
        }
        if (frame_ready_event_ != nullptr) {
            CloseHandle(frame_ready_event_);
            frame_ready_event_ = nullptr;
        }
    }

    SharedFrameProducer(const SharedFrameProducer&) = delete;
    SharedFrameProducer& operator=(const SharedFrameProducer&) = delete;

    void reset() noexcept {
        xrfb::hud_layer::forget_buffers();
        std::lock_guard lock{fg_publish_mutex_};
        if (block_ != nullptr) {
            xrfb::FrameTransportWriteGuard update{*block_};
            block_->state = static_cast<std::uint32_t>(
                xrfb::FrameTransportState::configuring
            );
        }
        release_resources();
    }

    void set_color_space(const DXGI_COLOR_SPACE_TYPE color_space) noexcept {
        std::lock_guard lock{fg_publish_mutex_};
        color_space_ = static_cast<std::uint32_t>(color_space);
        if (block_ != nullptr) {
            xrfb::FrameTransportWriteGuard update{*block_};
            block_->color_space = color_space_;
        }
    }

    void capture() noexcept {
        std::lock_guard lock{fg_publish_mutex_};
        if (block_ == nullptr) {
            return;
        }
        struct HudFrame {
            UINT buffer{};
            ~HudFrame() { xrfb::hud_layer::finish_frame(buffer); }
        } const hud_frame{swapchain_->GetCurrentBackBufferIndex()};

        xrfb::ControlBlockV1 control_snapshot{};
        auto* const control = open_tracking_control_block();
        const auto has_control = control != nullptr &&
            read_frame_camera_control_snapshot(*control, control_snapshot);
        if (control != nullptr && !has_control) {
            // A present but invalid control block is not a request to render
            // mono. Leave the existing eye cache and schedule untouched.
            return;
        }
        const auto afw_requested = has_control &&
            control_snapshot.render_mode == static_cast<std::uint32_t>(
                xrfb::RenderMode::alternate_frame_warping);
        if (afw_capture_active_ && !afw_requested) {
            xrfb::afw::invalidate_history();
        }
        afw_capture_active_ = afw_requested;
        auto stereo_driving = has_control &&
            xrfb::is_alternating_stereo(control_snapshot.render_mode) &&
            control_snapshot.game_state == static_cast<std::uint32_t>(
                xrfb::GameState::driving
            );
        const auto frame_id = next_frame_id_;
        auto render_id = has_control
            ? control_snapshot.produced_render_id
            : frame_id - 1U;
        auto frame_eye = xrfb::FrameEye::mono;
        const auto token_authority = simulation_camera_authority_active.load(
            std::memory_order_acquire
        );
        const auto present_token = xrfb::dlss::current_present_frame_token();
        const auto driver_identity = token_authority
            ? read_present_camera_identity(present_token)
            : read_driver_camera_identity();
        if (token_authority && driver_identity.sequence != 0U) {
            render_id = driver_identity.render_id;
        }
        const auto driver_pose_valid =
            (driver_identity.flags & static_cast<std::uint32_t>(
                xrfb::FrameCameraFlags::pose_valid
            )) != 0U;
        if (stereo_driving) {
            const auto expected_eye = control_snapshot.next_eye ==
                    static_cast<std::uint32_t>(xrfb::Eye::right)
                ? xrfb::FrameEye::right
                : xrfb::FrameEye::left;
            const auto current_camera = driver_pose_valid &&
                driver_identity.sequence != 0U &&
                driver_identity.sequence != last_stereo_driver_sequence_ &&
                (driver_identity.eye == xrfb::FrameEye::left ||
                 driver_identity.eye == xrfb::FrameEye::right) &&
                (token_authority || (driver_identity.render_id == render_id &&
                                     driver_identity.eye == expected_eye));
            if (!current_camera) {
                // The OpenXR host needs one transported frame before it can
                // create the compositor and begin publishing tracked poses.
                // A restarted host therefore cannot supply a valid stereo
                // camera identity yet, even if the retained runtime settings
                // already request AFR.  Bootstrap transport as mono until the
                // host reports rendering; otherwise producer and host wait on
                // each other forever.
                const auto bootstrap_transport =
                    control_snapshot.runtime_state !=
                    static_cast<std::uint32_t>(
                        xrfb::RuntimeState::rendering
                    );
                if (bootstrap_transport) {
                    if (!stereo_bootstrap_logged_) {
                        log_message(
                            "swapchain=%u AFR transport bootstrap using mono frame while OpenXR host starts",
                            swapchain_id_
                        );
                        stereo_bootstrap_logged_ = true;
                    }
                    stereo_driving = false;
                    last_stereo_driver_sequence_ = 0U;
                } else {
                    const auto deferred = ++stereo_camera_deferred_count_;
                    if (deferred <= 16U || deferred % 120U == 0U) {
                        log_message(
                            "swapchain=%u AFR capture deferred expected=%s render=%llu driver=%s driverRender=%llu sequence=%llu lastSequence=%llu count=%llu",
                            swapchain_id_,
                            expected_eye == xrfb::FrameEye::right
                                ? "right"
                                : "left",
                            static_cast<unsigned long long>(render_id),
                            driver_identity.eye == xrfb::FrameEye::right
                                ? "right"
                                : driver_identity.eye == xrfb::FrameEye::left
                                    ? "left"
                                    : "mono",
                            static_cast<unsigned long long>(
                                driver_identity.render_id
                            ),
                            static_cast<unsigned long long>(
                                driver_identity.sequence
                            ),
                            static_cast<unsigned long long>(
                                last_stereo_driver_sequence_
                            ),
                            static_cast<unsigned long long>(deferred)
                        );
                    }
                    return;
                }
            } else {
                if (stereo_bootstrap_logged_) {
                    log_message(
                        "swapchain=%u AFR transport bootstrap complete",
                        swapchain_id_
                    );
                    stereo_bootstrap_logged_ = false;
                }
                frame_eye = driver_identity.eye;

                // In token mode simulation owns eye scheduling. Keep shared
                // progress monotonic for telemetry and the legacy fallback;
                // transport backpressure must not change the simulation eye.
                {
                    xrfb::ControlWriteGuard update{*control};
                    control->produced_render_id = (std::max)(
                        control->produced_render_id, render_id + 1U
                    );
                    control->next_eye = frame_eye == xrfb::FrameEye::left
                        ? static_cast<std::uint32_t>(xrfb::Eye::right)
                        : static_cast<std::uint32_t>(xrfb::Eye::left);
                }
                last_stereo_driver_sequence_ = driver_identity.sequence;
            }
        } else {
            last_stereo_driver_sequence_ = 0U;
        }

        using Microsoft::WRL::ComPtr;
        ComPtr<ID3D12Resource> backbuffer;
        const auto backbuffer_index =
            swapchain_->GetCurrentBackBufferIndex();
        auto result = swapchain_->GetBuffer(
            backbuffer_index,
            IID_PPV_ARGS(&backbuffer)
        );
        if (FAILED(result)) {
            return;
        }

        const auto description = backbuffer->GetDesc();
        const bool fg_requested=has_control && stereo_driving &&
            control_snapshot.render_mode==static_cast<std::uint32_t>(xrfb::RenderMode::alternate_stereo_dlss_fg);
        const auto output_layout = xrfb::make_foveated_output_layout(
            static_cast<std::uint32_t>(description.Width), description.Height,
            has_control && (fg_requested ? control_snapshot.dlss_fg_sharp_center != 0U : control_snapshot.foveated_output != 0U) && !afw_requested &&
                (description.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0U,
            fg_requested ? control_snapshot.dlss_fg_center_width : control_snapshot.output_focus_width,
            fg_requested ? control_snapshot.dlss_fg_center_height : control_snapshot.output_focus_height,
            fg_requested ? control_snapshot.dlss_fg_peripheral_percent / 100.0F : control_snapshot.output_peripheral_scale,
            has_control && control_snapshot.abi_minor >= 67U
                ? (fg_requested ? control_snapshot.dlss_fg_height_offset : control_snapshot.output_height_offset) : 0.0F);
        if (!ensure_resources(description, output_layout, has_control ? &control_snapshot : nullptr)) {
            return;
        }

        // Everything below uses the scene without the game's HUD when available.
        if (auto* const scene = xrfb::hud_layer::present(queue_, backbuffer_index, backbuffer.Get(),
                has_control && stereo_driving && control_snapshot.hud_layer != 0U, swapchain_id_, &log_fh6_driver_message))
            backbuffer = scene;
        if(fg_resources_active_ && !fg_requested) release_fg();
        if(fg_requested) {
            publish_completed_fg();
            const bool captured_fg=capture_fg(backbuffer.Get(),control_snapshot,driver_identity,present_token,render_id);
            // MFG needs four free slots for its first complete batch. Ordinary
            // AFR warmup frames are rejected by the FG host and would pin the
            // six-slot ring before that batch can be reserved.
            const bool mfg4=control_snapshot.abi_minor>=68U && control_snapshot.dlss_fg_multiplier==4U;
            if(captured_fg || mfg4 ||
               std::any_of(afw_commands_.begin(),afw_commands_.end(),[](const auto& c) {return c.fg_pending;})) return;
        }

        if (afw_requested && stereo_driving) {
            // Missing guides must not switch the headset to ordinary AFR.
            // Keep displaying its last complete AFW pair until guides resume.
            stereo_pair_open_ = false;
            if (xrfb::afw::inputs_available(present_token, render_id,
                    driver_identity.eye == xrfb::FrameEye::right ? 1U : 0U,
                    driver_identity.sequence)) {
                capture_afw(backbuffer.Get(), control_snapshot, driver_identity,
                             present_token, render_id);
            }
            return;
        }
        if (afw_requested && !stereo_driving) {
            xrfb::afw::invalidate_history();
        }

        const auto slot = static_cast<std::uint32_t>(
            (frame_id - 1U) % transport_slot_count_
        );
        const auto prior_frame = slot_frame_ids_[slot];
        if (prior_frame != 0U &&
            xrfb::consumed_frame_id(*block_) < prior_frame) {
            if (!consumer_pause_logged_) {
                log_message(
                    "swapchain=%u shared capture paused: waiting for consumer acknowledgement after frame=%llu",
                    swapchain_id_,
                    static_cast<unsigned long long>(prior_frame)
                );
                consumer_pause_logged_ = true;
            }
            return;
        }
        if (prior_frame != 0U &&
            fence_->GetCompletedValue() < prior_frame) {
            return;
        }
        consumer_pause_logged_ = false;

        result = allocators_[slot]->Reset();
        if (FAILED(result)) {
            mark_faulted("allocator Reset", result);
            return;
        }
        result = command_lists_[slot]->Reset(
            allocators_[slot].Get(),
            nullptr
        );
        if (FAILED(result)) {
            mark_faulted("command list Reset", result);
            return;
        }

        if (output_layout_.enabled()) {
            output_packer_.record(command_lists_[slot].Get(), backbuffer.Get(),
                D3D12_RESOURCE_STATE_PRESENT, textures_[slot].Get(), slot, output_layout_);
        } else {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = backbuffer.Get();
        barrier.Transition.Subresource =
            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        command_lists_[slot]->ResourceBarrier(1, &barrier);
        command_lists_[slot]->CopyResource(
            textures_[slot].Get(),
            backbuffer.Get()
        );
        std::swap(
            barrier.Transition.StateBefore,
            barrier.Transition.StateAfter
        );
        command_lists_[slot]->ResourceBarrier(1, &barrier);

        }
        result = command_lists_[slot]->Close();
        if (FAILED(result)) {
            mark_faulted("command list Close", result);
            return;
        }
        ID3D12CommandList* lists[] = {
            command_lists_[slot].Get(),
        };
        queue_->ExecuteCommandLists(1, lists);
        result = queue_->Signal(fence_.Get(), frame_id);
        if (FAILED(result)) {
            mark_faulted("queue Signal", result);
            return;
        }

        slot_frame_ids_[slot] = frame_id;
        LARGE_INTEGER heartbeat{};
        QueryPerformanceCounter(&heartbeat);

        std::uint64_t pair_id = render_id + 1U;
        if (stereo_driving) {
            if (!stereo_capture_active_) {
                stereo_capture_active_ = true;
                stereo_pair_open_ = false;
                log_message(
                    "swapchain=%u AFR capture phase started eye=%s",
                    swapchain_id_,
                    frame_eye == xrfb::FrameEye::left ? "left" : "right"
                );
            }
            if (frame_eye == xrfb::FrameEye::left) {
                pair_id = ++stereo_pair_id_;
                stereo_pair_open_ = true;
                stereo_pair_open_render_id_ = render_id;
            } else if (stereo_pair_open_ &&
                       render_id == stereo_pair_open_render_id_ + 1U) {
                pair_id = stereo_pair_id_;
                stereo_pair_open_ = false;
            } else {
                pair_id = ++stereo_pair_id_;
                stereo_pair_open_ = false;
            }
            ++stereo_capture_count_;
        } else {
            if (stereo_capture_active_) {
                log_message(
                    "swapchain=%u AFR capture phase stopped captures=%llu pairs=%llu",
                    swapchain_id_,
                    static_cast<unsigned long long>(stereo_capture_count_),
                    static_cast<unsigned long long>(stereo_pair_id_)
                );
            }
            stereo_capture_active_ = false;
            stereo_pair_open_ = false;
        }
        const auto eye_offset_m = !stereo_driving
            ? 0.0F
            : driver_identity.eye_offset_m;
        const auto shadow_identity = read_camera_identity();
        const auto shadow_eye_matches =
            (shadow_identity.flags & static_cast<std::uint32_t>(
                xrfb::FrameCameraFlags::pose_valid
            )) != 0U &&
            shadow_identity.eye == frame_eye;
        const auto driver_pose_current = driver_pose_valid &&
            driver_identity.render_id == render_id;
        auto camera_flags = driver_pose_current
            ? driver_identity.flags
            : 0U;
        const auto camera_eye_matches = driver_pose_valid &&
            driver_identity.eye == frame_eye;
        if (camera_eye_matches) {
            camera_flags |= static_cast<std::uint32_t>(
                xrfb::FrameCameraFlags::capture_eye_matches_camera
            );
        }
        {
            xrfb::FrameTransportWriteGuard update{*block_};
            block_->producer_heartbeat = static_cast<std::uint64_t>(
                heartbeat.QuadPart
            );
            block_->produced_frame_id = frame_id;
            block_->fence_value = frame_id;
            block_->slot_frame_ids[slot] = frame_id;
            block_->slot_output_regions[slot] = {};
            block_->latest_slot = slot;
            block_->slot_eyes[slot] = static_cast<std::uint32_t>(frame_eye);
            block_->slot_pair_ids[slot] = pair_id;
            block_->slot_capture_qpc[slot] = static_cast<std::uint64_t>(
                heartbeat.QuadPart
            );
            block_->slot_published_qpc[slot] = static_cast<std::uint64_t>(heartbeat.QuadPart);
            block_->slot_color_spaces[slot] = color_space_;
            block_->slot_camera_eyes[slot] = static_cast<std::uint32_t>(
                driver_identity.eye
            );
            block_->slot_camera_eye_offsets_m[slot] =
                driver_identity.eye_offset_m;
            block_->slot_camera_sequences[slot] =
                driver_identity.sequence;
            block_->slot_camera_render_ids[slot] =
                driver_identity.render_id;
            block_->slot_camera_transformed_bindings[slot] =
                shadow_identity.transformed_bindings;
            block_->slot_camera_refresh_qpc[slot] =
                driver_identity.refresh_qpc;
            block_->slot_camera_flags[slot] = camera_flags;
            block_->slot_dlss_guides[slot] = {};
            std::array<float, 4> mid_orientation{0.0F, 0.0F, 0.0F, 1.0F};
            if (has_control) {
                std::copy_n(
                    control_snapshot.pose_orientation_xyzw,
                    4U,
                    mid_orientation.begin()
                );
                std::copy_n(
                    control_snapshot.pose_position_xyz,
                    3U,
                    block_->slot_render_position_xyz[slot]
                );
                block_->slot_render_position_xyz[slot][0] += eye_offset_m;
            }
            auto full_orientation = mid_orientation;
            if (driver_pose_current) {
                mid_orientation = driver_identity.render_orientation_xyzw;
                if ((camera_flags & static_cast<std::uint32_t>(
                        xrfb::FrameCameraFlags::full_reprojection_pose_valid
                    )) != 0U) {
                    full_orientation =
                        driver_identity.full_reprojection_orientation_xyzw;
                } else {
                    full_orientation = mid_orientation;
                }
            }
            std::copy(
                mid_orientation.begin(),
                mid_orientation.end(),
                block_->slot_render_orientation_xyzw[slot]
            );
            std::copy(
                full_orientation.begin(),
                full_orientation.end(),
                block_->slot_full_reprojection_orientation_xyzw[slot]
            );
        }
        if (frame_ready_event_) SetEvent(frame_ready_event_);
        xrfb::dlss::note_frame_capture(
            swapchain_id_,
            frame_id,
            backbuffer_index,
            backbuffer.Get(),
            static_cast<std::uint32_t>(frame_eye),
            render_id,
            driver_identity.sequence,
            camera_flags
        );
        if (stereo_driving && !engine_camera_owns_view()) {
            const auto trace = ++stereo_camera_trace_count_;
            if (!shadow_eye_matches) {
                ++stereo_camera_mismatch_count_;
            }
            const auto report_mismatch = !shadow_eye_matches &&
                (stereo_camera_mismatch_count_ <= 16U ||
                 stereo_camera_mismatch_count_ % 120U == 0U);
            if (report_mismatch || trace <= 8U || trace % 120U == 0U) {
                const auto eye_name = [](const xrfb::FrameEye eye) {
                    return eye == xrfb::FrameEye::left
                        ? "left"
                        : eye == xrfb::FrameEye::right
                            ? "right"
                            : "mono";
                };
                log_message(
                    "swapchain=%u AFR camera trace frame=%llu pair=%llu capture=%s driver=%s captureRender=%llu driverRender=%llu driverSequence=%llu shadow=%s shadowRender=%llu shadowSequence=%llu shadowTransformed=%u shadowMatch=%s mismatchCount=%llu",
                    swapchain_id_,
                    static_cast<unsigned long long>(frame_id),
                    static_cast<unsigned long long>(pair_id),
                    eye_name(frame_eye),
                    eye_name(driver_identity.eye),
                    static_cast<unsigned long long>(render_id),
                    static_cast<unsigned long long>(
                        driver_identity.render_id
                    ),
                    static_cast<unsigned long long>(
                        driver_identity.sequence
                    ),
                    eye_name(shadow_identity.eye),
                    static_cast<unsigned long long>(
                        shadow_identity.render_id
                    ),
                    static_cast<unsigned long long>(
                        shadow_identity.sequence
                    ),
                    shadow_identity.transformed_bindings,
                    shadow_eye_matches ? "yes" : "NO",
                    static_cast<unsigned long long>(
                        stereo_camera_mismatch_count_
                    )
                );
            }
        }
        if (has_control) {
            xrfb::ControlWriteGuard update{*control};
            control->latest_capture_qpc = static_cast<std::uint64_t>(
                heartbeat.QuadPart
            );
            if (!stereo_driving) {
                control->produced_render_id = (std::max)(
                    control->produced_render_id, render_id + 1U
                );
                control->next_eye = static_cast<std::uint32_t>(
                    xrfb::Eye::left
                );
            }
        }
        if (frame_id <= transport_slot_count_ ||
            (stereo_driving && stereo_capture_count_ <= 8U) ||
            frame_id % 120U == 0U) {
            if (stereo_driving) {
                log_message(
                    "swapchain=%u AFR capture frame=%llu slot=%u eye=%s pair=%llu fence=%llu",
                    swapchain_id_,
                    static_cast<unsigned long long>(frame_id),
                    slot,
                    frame_eye == xrfb::FrameEye::left ? "left" : "right",
                    static_cast<unsigned long long>(pair_id),
                    static_cast<unsigned long long>(frame_id)
                );
            } else {
                log_message(
                    "swapchain=%u shared capture frame=%llu slot=%u fence=%llu",
                    swapchain_id_,
                    static_cast<unsigned long long>(frame_id),
                    slot,
                    static_cast<unsigned long long>(frame_id)
                );
            }
        }
        ++next_frame_id_;
    }

private:
    // The SR completion marker is not a final-native-color marker: later
    // post-processing may be submitted before Present. This sampled marker
    // is submitted to the SAME direct queue as FG immediately before the
    // explicit cross-queue guide Wait. It measures all preceding work on
    // that queue (an upper bound on final native-color completion), without
    // needing to identify which post-processing pass wrote the backbuffer.
    // An independent fence/query allocation survives FG history resets.
    struct NativeQueueTailProbe {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> commands;
        Microsoft::WRL::ComPtr<ID3D12QueryHeap> query;
        Microsoft::WRL::ComPtr<ID3D12Resource> readback;
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        std::uint64_t* mapped{};
        std::uint64_t frequency{}, qpc_frequency{}, fence_value{};
        std::uint64_t calibration_gpu{}, calibration_cpu{};
        std::uint64_t render{}, submit_qpc{}, hook_entry_qpc{};
        bool initialized{}, attempted{}, pending{}, calibration_valid{};
    };

    // No CPU fence wait: only inspect GetCompletedValue() on subsequent
    // Present callbacks, after the marker has retired on the GPU.
    void collect_native_queue_tail_probe() noexcept {
        auto& p = native_tail_probe_;
        if (!p.pending || !p.fence || !p.mapped ||
            p.fence->GetCompletedValue() < p.fence_value) return;
        const auto gpu_tick = *p.mapped;
        const auto valid = p.calibration_valid && p.frequency && p.qpc_frequency &&
            gpu_tick && gpu_tick >= p.calibration_gpu;
        const auto gpu_qpc = valid ?
            static_cast<std::uint64_t>(static_cast<double>(p.calibration_cpu) +
                (static_cast<double>(gpu_tick) - static_cast<double>(p.calibration_gpu)) *
                static_cast<double>(p.qpc_frequency) / static_cast<double>(p.frequency)) : 0U;
        log_message("AFR DLSS-FG NATIVE-QUEUE-TAIL-DIAG render=%llu "
            "nativeQueueTailQpc=%llu markerSubmitQpc=%llu hookEntryQpc=%llu "
            "queueTailFromHookEntryMs=%.3f calibrated=%u "
            "scope=all_prior_commands_on_fg_queue_before_guide_wait",
            static_cast<unsigned long long>(p.render),
            static_cast<unsigned long long>(gpu_qpc),
            static_cast<unsigned long long>(p.submit_qpc),
            static_cast<unsigned long long>(p.hook_entry_qpc),
            valid ? (static_cast<double>(gpu_qpc) -
                static_cast<double>(p.hook_entry_qpc)) *
                1000.0 / static_cast<double>(p.qpc_frequency) : -1.0,
            valid ? 1U : 0U);
        p.pending = false;
    }

    void issue_native_queue_tail_probe(const std::uint64_t render) noexcept {
        if (!xrfb::performance_diagnostics_enabled()) return;
        auto& p = native_tail_probe_;
        if ((render % 120U) != 0U || !queue_) return;
        const auto marker_start_qpc = fg_qpc();
        if (!p.attempted) {
            p.attempted = true;
            wchar_t setting[8]{};
            const auto length = GetEnvironmentVariableW(L"XRFB_FG_NATIVE_TAIL_DIAG",
                setting, static_cast<DWORD>(std::size(setting)));
            if (length && setting[0] == L'0') return;
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            auto hr = queue_->GetDevice(IID_PPV_ARGS(&device));
            if (SUCCEEDED(hr)) hr = queue_->GetTimestampFrequency(&p.frequency);
            LARGE_INTEGER frequency{};
            if (SUCCEEDED(hr) && QueryPerformanceFrequency(&frequency) &&
                p.frequency != 0U && frequency.QuadPart > 0) {
                p.qpc_frequency = static_cast<std::uint64_t>(frequency.QuadPart);
            } else hr = E_FAIL;
            if (SUCCEEDED(hr)) hr = device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&p.allocator));
            if (SUCCEEDED(hr)) hr = device->CreateCommandList(0,
                D3D12_COMMAND_LIST_TYPE_DIRECT, p.allocator.Get(), nullptr,
                IID_PPV_ARGS(&p.commands));
            if (SUCCEEDED(hr)) hr = p.commands->Close();
            D3D12_QUERY_HEAP_DESC query_desc{};
            query_desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
            query_desc.Count = 1U;
            if (SUCCEEDED(hr)) hr = device->CreateQueryHeap(&query_desc,
                IID_PPV_ARGS(&p.query));
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC buffer{};
            buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            buffer.Width = sizeof(std::uint64_t);
            buffer.Height = 1U;
            buffer.DepthOrArraySize = 1U;
            buffer.MipLevels = 1U;
            buffer.SampleDesc.Count = 1U;
            buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (SUCCEEDED(hr)) hr = device->CreateCommittedResource(&heap,
                D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, IID_PPV_ARGS(&p.readback));
            const D3D12_RANGE range{0U, sizeof(std::uint64_t)};
            if (SUCCEEDED(hr)) hr = p.readback->Map(0U, &range,
                reinterpret_cast<void**>(&p.mapped));
            if (SUCCEEDED(hr)) hr = device->CreateFence(0U,
                D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&p.fence));
            p.initialized = SUCCEEDED(hr);
            log_message("AFR DLSS-FG native queue tail diagnostic %s hr=0x%08X "
                "(sample every 120 renders; independent queue marker, may perturb sampled frame)",
                p.initialized ? "enabled" : "unavailable", static_cast<unsigned>(hr));
            // First activation may allocate GPU resources and distort timing.
            // Begin recording samples on the NEXT diagnostic interval.
            return;
        }
        if (!p.initialized || p.pending) return;
        // The sampled marker is queued BEFORE acquire() inserts queue->Wait
        // for guide readiness. Its GPU timestamp therefore cannot include
        // the cross-queue guide wait or later FG execution.
        if (FAILED(p.allocator->Reset()) ||
            FAILED(p.commands->Reset(p.allocator.Get(), nullptr))) return;
        p.commands->EndQuery(p.query.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0U);
        p.commands->ResolveQueryData(p.query.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
            0U, 1U, p.readback.Get(), 0U);
        if (FAILED(p.commands->Close())) return;
        p.hook_entry_qpc = marker_start_qpc;
        p.calibration_valid = SUCCEEDED(queue_->GetClockCalibration(
            &p.calibration_gpu, &p.calibration_cpu));
        p.submit_qpc = fg_qpc();
        ID3D12CommandList* lists[]{p.commands.Get()};
        // Don't count our own diagnostic marker as native game work.
        fg_diag_submitting_fg = true;
        queue_->ExecuteCommandLists(1U, lists);
        fg_diag_submitting_fg = false;
        const auto target = p.fence_value + 1U;
        if (FAILED(queue_->Signal(p.fence.Get(), target))) {
            // A failed signal means we cannot safely reset this allocator.
            p.initialized = false;
            return;
        }
        p.fence_value = target;
        p.render = render;
        p.pending = true;
    }

    void close_fg_publisher_events() noexcept {
        for (auto* event : {&fg_publish_stop_, &fg_publish_wake_, &fg_publish_complete_}) {
            if (*event) CloseHandle(*event); *event = nullptr;
        }
    }

    void ensure_fg_publisher() noexcept {
        if (fg_publish_thread_.joinable() || fg_publish_disabled_) return;
        fg_publish_stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        fg_publish_wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fg_publish_complete_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (fg_publish_stop_ && fg_publish_wake_ && fg_publish_complete_) {
            try { fg_publish_thread_ = std::thread{[this] { fg_publisher_worker(); }}; }
            catch (...) { fg_publish_disabled_ = true; }
        } else fg_publish_disabled_ = true;
        if (fg_publish_disabled_) {
            close_fg_publisher_events();
            log_essential_message("AFR DLSS-FG: async publication unavailable; Present polling retained");
        } else log_message("AFR DLSS-FG: publication worker active; publish on FG GPU completion");
    }

    void stop_fg_publisher() noexcept {
        // Join outside fg_publish_mutex_: the worker may need it to finish.
        if (fg_publish_thread_.joinable()) {
            SetEvent(fg_publish_stop_);
            fg_publish_thread_.join();
        }
    }

    void fg_publisher_worker() noexcept {
        SetThreadDescription(GetCurrentThread(), L"CheekyRender FG publication");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        for (;;) {
            if (WaitForSingleObject(fg_publish_stop_, 0) == WAIT_OBJECT_0) return;
            Microsoft::WRL::ComPtr<ID3D12Fence> fence;
            std::uint64_t target{};
            {
                std::lock_guard lock{fg_publish_mutex_};
                publish_completed_fg();
                for (const auto& context : afw_commands_) {
                    if ((context.fg_pending || context.fg_timing_pending) &&
                        (!target || context.retired < target)) target = context.retired;
                }
                if (target) fence = afw_work_fence_;
            }
            if (!fence || !target) {
                const HANDLE events[]{fg_publish_stop_, fg_publish_wake_};
                if (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) return;
                continue;
            }
            const auto completed = fence->GetCompletedValue();
            if (completed == UINT64_MAX) return;
            if (completed >= target) continue;
            const auto result = fence->SetEventOnCompletion(target, fg_publish_complete_);
            if (FAILED(result)) {
                std::lock_guard lock{fg_publish_mutex_}; fg_publish_disabled_ = true;
                log_essential_message("AFR DLSS-FG: publication fence event failed hr=0x%08X; Present polling retained",
                    static_cast<unsigned>(result));
                return;
            }
            const HANDLE events[]{fg_publish_stop_, fg_publish_complete_};
            if (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) return;
        }
    }

    static std::uint64_t fg_qpc() noexcept {
        LARGE_INTEGER value{}; QueryPerformanceCounter(&value);
        return static_cast<std::uint64_t>(value.QuadPart);
    }

    double fg_elapsed_ms(std::uint64_t start, std::uint64_t end) const noexcept {
        return fg_cpu_frequency_ && end >= start ?
            static_cast<double>(end - start) * 1000.0 / fg_cpu_frequency_ : 0.0;
    }

    void ensure_fg_timing(ID3D12Device* device) noexcept {
        if (!xrfb::performance_diagnostics_enabled()) return;
        if (fg_timing_attempted_) return;
        fg_timing_attempted_ = true;
        LARGE_INTEGER frequency{}; QueryPerformanceFrequency(&frequency);
        fg_cpu_frequency_ = static_cast<std::uint64_t>(frequency.QuadPart);
        wchar_t diag_setting[8]{};
        const auto diag_length = GetEnvironmentVariableW(L"XRFB_FG_QUEUE_DIAG",
            diag_setting, static_cast<DWORD>(sizeof(diag_setting) / sizeof(diag_setting[0])));
        fg_queue_diag_enabled_ = diag_length == 0U || diag_setting[0] != L'0';
        if (fg_queue_diag_enabled_) fg_diag_tracked_queue.store(queue_, std::memory_order_release);
        log_message("AFR DLSS-FG queue diagnostic %s; sample every 120 FG submissions; "
            "XRFB_FG_QUEUE_DIAG=0 disables (no pacing/queue changes)",
            fg_queue_diag_enabled_ ? "enabled" : "disabled");
        auto result = queue_->GetTimestampFrequency(&fg_gpu_frequency_);
        if (SUCCEEDED(result) && !fg_gpu_frequency_) result = E_FAIL;
        D3D12_QUERY_HEAP_DESC queries{};
        queries.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        queries.Count = static_cast<UINT>(afw_commands_.size()) * 7U;
        if (SUCCEEDED(result)) result = device->CreateQueryHeap(&queries, IID_PPV_ARGS(&fg_timestamps_));
        D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC buffer{}; buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = queries.Count * sizeof(std::uint64_t); buffer.Height = 1;
        buffer.DepthOrArraySize = 1; buffer.MipLevels = 1; buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (SUCCEEDED(result)) result = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
            &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&fg_timestamp_readback_));
        const D3D12_RANGE range{0, static_cast<SIZE_T>(buffer.Width)};
        if (SUCCEEDED(result)) result = fg_timestamp_readback_->Map(0, &range,
            reinterpret_cast<void**>(&fg_timestamp_data_));
        if (FAILED(result)) {
            fg_timestamps_.Reset(); fg_timestamp_readback_.Reset(); fg_timestamp_data_ = nullptr;
            log_essential_message("AFR DLSS-FG GPU timing unavailable hr=0x%08X", static_cast<unsigned>(result));
        } else log_message("AFR DLSS-FG GPU timing armed queries=%u frequency=%llu",
            queries.Count, static_cast<unsigned long long>(fg_gpu_frequency_));
    }

    void collect_fg_timings(std::uint64_t completed) noexcept {
        if (!fg_timestamp_data_ || !fg_gpu_frequency_) return;
        bool updated{};
        for (std::size_t index = 0; index < afw_commands_.size(); ++index) {
            auto& context = afw_commands_[index];
            if (!context.fg_timing_pending || context.retired > completed) continue;
            context.fg_timing_pending = false;
            const auto* ticks = fg_timestamp_data_ + index * 7U;
            const auto gpu_ms = [&](unsigned start, unsigned end) {
                return ticks[end] >= ticks[start] ?
                    static_cast<double>(ticks[end] - ticks[start]) * 1000.0 / fg_gpu_frequency_ : 0.0;
            };
            const auto total = gpu_ms(0, 6);
            if (context.fg_diag_sampled && fg_cpu_frequency_) {
                const auto to_cpu_qpc = [&](std::uint64_t gpu_tick,
                    std::uint64_t calibration_gpu, std::uint64_t calibration_cpu) {
                    return static_cast<double>(calibration_cpu) +
                        (static_cast<double>(gpu_tick) - static_cast<double>(calibration_gpu)) *
                        static_cast<double>(fg_cpu_frequency_) / fg_gpu_frequency_;
                };
                const double gpu_start_fresh = context.fg_diag_calibration_valid ?
                    to_cpu_qpc(ticks[0], context.fg_diag_calibration_gpu,
                        context.fg_diag_calibration_cpu) : 0.0;
                const double gpu_start_old = context.fg_calibration_valid ?
                    to_cpu_qpc(ticks[0], context.fg_calibration_gpu,
                        context.fg_calibration_cpu) : 0.0;
                const double selected_gpu_start = gpu_start_fresh > 0.0 ? gpu_start_fresh : gpu_start_old;
                const auto gpu_duration_ticks = ticks[6] >= ticks[0] ? ticks[6] - ticks[0] : 0U;
                const auto qpc_ms = [&](double delta) {
                    return delta * 1000.0 / static_cast<double>(fg_cpu_frequency_);
                };
                const auto stamp_ms = [&](std::uint64_t newer, std::uint64_t older) {
                    return newer >= older ? fg_elapsed_ms(older, newer) : -1.0;
                };
                const auto observed_qpc = fg_qpc();
                context.fg_diag_observed_qpc = observed_qpc;
                const auto& g = context.fg_diag_guides;
                log_message("AFR DLSS-FG GUIDE-WAIT-DIAG render=%llu pair=%llu "
                    "sameQueue=%u producerQueueType=%u consumerQueueType=%u "
                    "fencePendingAtEnqueue=%u fenceInvalid=%u "
                    "fencePendingAtFgSubmit=%u readyValue=%llu "
                    "completedAtEnqueue=%llu completedAtFgSubmit=%llu "
                    "signalSubmitToWaitMs=%.3f waitApiCpuMs=%.3f "
                    "waitEnqueueToFgSubmitMs=%.3f "
                    "signalSubmitQpc=%llu waitRequestQpc=%llu waitReturnQpc=%llu",
                    static_cast<unsigned long long>(context.fg_diag_render),
                    static_cast<unsigned long long>(context.fg_pair_id),
                    g.same_queue ? 1U : 0U, g.producer_queue_type, g.consumer_queue_type,
                    g.fence_pending ? 1U : 0U, g.fence_invalid ? 1U : 0U,
                    context.fg_diag_guide_completed_at_submit != UINT64_MAX &&
                        context.fg_diag_guide_completed_at_submit < g.ready_value ? 1U : 0U,
                    static_cast<unsigned long long>(g.ready_value),
                    static_cast<unsigned long long>(g.completed_at_wait),
                    static_cast<unsigned long long>(context.fg_diag_guide_completed_at_submit),
                    g.signal_submit_qpc ? stamp_ms(g.wait_request_qpc,g.signal_submit_qpc) : -1.0,
                    stamp_ms(g.wait_return_qpc,g.wait_request_qpc),
                    stamp_ms(context.fg_submitted_qpc,g.wait_request_qpc),
                    static_cast<unsigned long long>(g.signal_submit_qpc),
                    static_cast<unsigned long long>(g.wait_request_qpc),
                    static_cast<unsigned long long>(g.wait_return_qpc));
                log_essential_message("AFR DLSS-FG QUEUE-DIAG render=%llu pair=%llu generated=%u "
                    "nonFgSubmitsBeforeRecord=%llu lastNonFgToRecordMs=%.3f "
                    "captureToRecordMs=%.3f cpuRecordMs=%.3f "
                    "recordEndToExecuteMs=%.3f executeCallMs=%.3f "
                    "executeReturnToSignalMs=%.3f "
                    "submitToGpuStartFreshMs=%.3f submitToGpuStartOldMs=%.3f "
                    "calibrationDifferenceMs=%.3f gpuSetupMs=%.3f "
                    "gpuEvalMs=%.3f gpuTotalMs=%.3f "
                    "gpuDoneToObservedMs=%.3f cpuCalibrationCallMs=%.3f "
                    "freshCalibration=%u captureQpc=%llu submitQpc=%llu "
                    "gpuStartQpc=%llu gpuEndQpc=%llu observedQpc=%llu "
                    "qpcFrequency=%llu (negative=-unavailable)",
                    static_cast<unsigned long long>(context.fg_diag_render),
                    static_cast<unsigned long long>(context.fg_pair_id),
                    context.fg_evaluated ? 1U : 0U,
                    static_cast<unsigned long long>(context.fg_diag_nonfg_count),
                    context.fg_diag_last_nonfg_qpc ?
                        stamp_ms(context.fg_diag_record_begin, context.fg_diag_last_nonfg_qpc) : -1.0,
                    stamp_ms(context.fg_diag_record_begin, context.fg_diag_capture_qpc),
                    stamp_ms(context.fg_diag_record_end, context.fg_diag_record_begin),
                    stamp_ms(context.fg_submitted_qpc, context.fg_diag_record_end),
                    stamp_ms(context.fg_diag_execute_return, context.fg_submitted_qpc),
                    stamp_ms(context.fg_diag_signal_return, context.fg_diag_execute_return),
                    gpu_start_fresh > 0.0 ? qpc_ms(gpu_start_fresh - context.fg_submitted_qpc) : -1.0,
                    gpu_start_old > 0.0 ? qpc_ms(gpu_start_old - context.fg_submitted_qpc) : -1.0,
                    gpu_start_fresh > 0.0 && gpu_start_old > 0.0 ?
                        qpc_ms(gpu_start_fresh - gpu_start_old) : -1.0,
                    context.fg_evaluated ? gpu_ms(0, 1) : -1.0,
                    context.fg_evaluated ? gpu_ms(1, 2) +
                        (context.fg_center_evaluated ? gpu_ms(3, 4) : 0.0) : 0.0,
                    total,
                    selected_gpu_start > 0.0 ?
                        qpc_ms(static_cast<double>(observed_qpc) -
                            (selected_gpu_start + static_cast<double>(gpu_duration_ticks) *
                                fg_cpu_frequency_ / fg_gpu_frequency_)) : -1.0,
                    context.fg_diag_calibration_cpu_ms,
                    context.fg_diag_calibration_valid ? 1U : 0U,
                    static_cast<unsigned long long>(context.fg_diag_capture_qpc),
                    static_cast<unsigned long long>(context.fg_submitted_qpc),
                    static_cast<unsigned long long>(selected_gpu_start > 0.0 ?
                        static_cast<std::uint64_t>(selected_gpu_start) : 0U),
                    static_cast<unsigned long long>(selected_gpu_start > 0.0 ?
                        static_cast<std::uint64_t>(selected_gpu_start +
                            static_cast<double>(gpu_duration_ticks) *
                            fg_cpu_frequency_ / fg_gpu_frequency_) : 0U),
                    static_cast<unsigned long long>(observed_qpc),
                    static_cast<unsigned long long>(fg_cpu_frequency_));
            }
            fg_timing_stats_[4].add(total);
            fg_timing_stats_[5].add(context.fg_record_cpu_ms);
            if (context.fg_evaluated) {
                const auto peripheral = gpu_ms(1, 2);
                const auto center = context.fg_center_evaluated ? gpu_ms(3, 4) : 0.0;
                const auto evaluation = peripheral + center;
                if(context.fg_center_evaluated) ++fg_center_evaluations_;
                fg_timing_stats_[0].add(evaluation);
                fg_timing_stats_[1].add(gpu_ms(0, 1));
                fg_timing_stats_[2].add((std::max)(0.0,gpu_ms(2, 5)-center));
                ++fg_evaluations_; ++fg_eye_evaluations_[context.fg_timing_eye];
                const auto smooth = [](std::uint32_t previous, double ms) {
                    const auto sample = static_cast<std::uint32_t>((std::min)(ms * 1000.0, static_cast<double>(UINT32_MAX)));
                    return previous ? static_cast<std::uint32_t>((static_cast<std::uint64_t>(previous) * 7U + sample) / 8U) : sample;
                };
                fg_gpu_us_ = smooth(fg_gpu_us_, evaluation);
                fg_peripheral_gpu_us_=smooth(fg_peripheral_gpu_us_,peripheral);
                fg_center_gpu_us_=context.fg_center_evaluated?smooth(fg_center_gpu_us_,center):0;
                fg_total_gpu_us_ = smooth(fg_total_gpu_us_, total);
                updated = true;
            }
            fg_timing_stats_[3].add(gpu_ms(5, 6));
            // Clock calibration estimates queue delay separately from GPU work.
            // Publishing occurs on a later Present; that polling delay is not FG GPU time.
            if (context.fg_calibration_valid && fg_cpu_frequency_) {
                const auto cpu_for_gpu = [&](std::uint64_t value) {
                    return static_cast<double>(context.fg_calibration_cpu) +
                        (static_cast<double>(value) - static_cast<double>(context.fg_calibration_gpu)) *
                        static_cast<double>(fg_cpu_frequency_) / fg_gpu_frequency_;
                };
                fg_timing_stats_[6].add((std::max)(0.0,
                    (cpu_for_gpu(ticks[0]) - static_cast<double>(context.fg_submitted_qpc)) * 1000.0 / fg_cpu_frequency_));
                if (context.fg_pending) fg_timing_stats_[7].add((std::max)(0.0,
                    (static_cast<double>(fg_qpc()) - cpu_for_gpu(ticks[6])) * 1000.0 / fg_cpu_frequency_));
            }
        }
        if (updated) if (auto* control = open_tracking_control_block(); control) {
            xrfb::ControlWriteGuard update{*control};
            control->dlss_fg_gpu_microseconds = fg_gpu_us_;
            control->dlss_fg_total_gpu_microseconds = fg_total_gpu_us_;
            control->dlss_fg_evaluation_count = fg_evaluations_;
            control->dlss_fg_peripheral_gpu_microseconds=fg_peripheral_gpu_us_;
            control->dlss_fg_center_gpu_microseconds=fg_center_gpu_us_;
            control->dlss_fg_center_evaluation_count=fg_center_evaluations_;
        }
    }

    void observe_fg_slots() noexcept {
        if (!xrfb::performance_diagnostics_enabled()) return;
        const auto ack = xrfb::consumed_frame_id(*block_);
        const auto now = fg_qpc();
        for (auto& lifetime : fg_slot_lifetimes_) {
            if (!lifetime.frame || !lifetime.published || lifetime.frame > ack) continue;
            // The producer observes ACK on Present, so these include polling delay.
            if (lifetime.pair_tail) {
                fg_timing_stats_[8].add(fg_elapsed_ms(lifetime.published, now));
                fg_timing_stats_[9].add(fg_elapsed_ms(lifetime.reserved, now));
            }
            lifetime = {};
        }
        const auto wall = GetTickCount64();
        if (wall - fg_last_timing_log_ms_ < 1000U || !fg_timing_stats_[4].count) return;
        fg_last_timing_log_ms_ = wall;
        const auto& t = fg_timing_stats_;
        log_message("AFR DLSS-FG timings ms avg/max NVIDIA=%.3f/%.3f setup=%.3f select=%.3f transportCopy=%.3f totalGPU=%.3f/%.3f CPUrecord=%.3f/%.3f queueWaitEstimate=%.3f/%.3f GPUdoneToPublishEstimate=%.3f/%.3f publishToAckObserved=%.3f/%.3f slotLifetimeObserved=%.3f/%.3f GPUbatches=%llu evaluations=%llu left=%llu right=%llu ackPairs=%llu",
            t[0].mean(), t[0].maximum, t[1].mean(), t[2].mean(), t[3].mean(),
            t[4].mean(), t[4].maximum, t[5].mean(), t[5].maximum,
            t[6].mean(), t[6].maximum, t[7].mean(), t[7].maximum,
            t[8].mean(), t[8].maximum, t[9].mean(), t[9].maximum,
            static_cast<unsigned long long>(t[4].count), static_cast<unsigned long long>(t[0].count),
            static_cast<unsigned long long>(fg_eye_evaluations_[0]), static_cast<unsigned long long>(fg_eye_evaluations_[1]),
            static_cast<unsigned long long>(t[8].count));
        fg_timing_stats_ = {}; fg_eye_evaluations_ = {};
    }

    void log_fg_busy(std::uint64_t render) noexcept {
        if (!xrfb::performance_diagnostics_enabled()) return;
        unsigned writing{}, unpublished{}, awaiting_ack{};
        const auto producer_done = fence_->GetCompletedValue();
        const auto ack = xrfb::consumed_frame_id(*block_);
        const auto now = fg_qpc(); double oldest{};
        for (unsigned slot = 0; slot < slot_frame_ids_.size(); ++slot) {
            const auto frame = slot_frame_ids_[slot];
            if (!frame || frame <= ack) continue;
            writing += frame > producer_done;
            unpublished += frame > block_->slot_frame_ids[slot];
            awaiting_ack += frame <= block_->slot_frame_ids[slot] && frame <= producer_done;
            if (fg_slot_lifetimes_[slot].frame == frame) oldest = (std::max)(oldest,
                fg_elapsed_ms(fg_slot_lifetimes_[slot].reserved, now));
        }
        log_message("AFR DLSS-FG transport busy render=%llu skippedPairs=%llu GPUwritingSlots=%u unpublishedSlots=%u awaitingHostAckSlots=%u oldestReservationMs=%.3f ack=%llu producerDone=%llu action=advance-native-history",
            static_cast<unsigned long long>(render), static_cast<unsigned long long>(fg_transport_skips_),
            writing, unpublished, awaiting_ack, oldest, static_cast<unsigned long long>(ack),
            static_cast<unsigned long long>(producer_done));
    }

    void release_fg() noexcept {
        if(!fg_resources_active_) return;
        // Release NGX features only at a mode/size boundary, after all game
        // queue submissions that reference them have retired.
        if(afw_work_fence_ && afw_work_signal_ && afw_work_fence_->GetCompletedValue()!=UINT64_MAX &&
           afw_work_fence_->GetCompletedValue()<afw_work_signal_) {
            const auto event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
            if(!event) return;
            const auto result=afw_work_fence_->SetEventOnCompletion(afw_work_signal_,event);
            if(SUCCEEDED(result)) WaitForSingleObject(event,INFINITE);
            CloseHandle(event);
            if(FAILED(result)) return;
        }
        fg_.reset();fg_resources_active_=false;fg_presenting_generated_=false;
        if (fg_timestamp_readback_ && fg_timestamp_data_) fg_timestamp_readback_->Unmap(0, nullptr);
        fg_timestamp_data_ = nullptr; fg_timestamp_readback_.Reset(); fg_timestamps_.Reset();
        fg_timing_attempted_ = false; fg_calibration_valid_ = false; fg_calibration_tick_ms_ = 0;
        fg_timing_stats_ = {}; fg_slot_lifetimes_ = {};
        if (fg_diag_tracked_queue.load(std::memory_order_acquire) == queue_)
            fg_diag_tracked_queue.store(nullptr, std::memory_order_release);
        fg_center_evaluations_=0;fg_peripheral_gpu_us_=0;fg_center_gpu_us_=0;
        fg_evaluations_ = 0; fg_eye_evaluations_ = {}; fg_gpu_us_ = 0; fg_total_gpu_us_ = 0;
        if (auto* control = open_tracking_control_block(); control) {
            xrfb::ControlWriteGuard update{*control};
            control->dlss_fg_gpu_microseconds = 0; control->dlss_fg_total_gpu_microseconds = 0;
            control->dlss_fg_evaluation_count = 0;
            control->dlss_fg_input_width=0;control->dlss_fg_input_height=0;
            control->dlss_fg_center_input_width=0;control->dlss_fg_center_input_height=0;
            control->dlss_fg_peripheral_gpu_microseconds=0;control->dlss_fg_center_gpu_microseconds=0;
            control->dlss_fg_center_evaluation_count=0;
            control->dlss_fg_output_path=0;control->dlss_fg_private_output_bytes=0;
            control->dlss_fg_peripheral_history_bytes=0;
        }
        xrfb::FrameTransportWriteGuard update{*block_};
        fg_mfg_history_={};
        for(auto& context:afw_commands_) {
            // Reserved but unpublished pairs must not pin slots on mode exit.
            if(context.fg_pending) {
                const auto count=context.fg_pair_count==2U?4U:2U;
                for(unsigned i=0;i<count;++i) {
                    const auto slot=context.fg_pair_count==2U?context.fg_mfg_slots[i]:context.fg_slots[i];
                    slot_frame_ids_[slot]=0;block_->slot_frame_ids[slot]=0;
                }
            }
            context.fg_pending=false;context.fg_timing_pending=false;context.fg_pair={};
            context.fg_mfg_pairs={};context.fg_pair_count=1U;
            if(context.fg_decision && context.fg_decision_data) context.fg_decision->Unmap(0,nullptr);
            context.fg_decision_data=nullptr;context.fg_decision.Reset();
            context.fg_resize_heap.Reset();
            context.fg_selection_heap.Reset();
            context.fg_peripheral_heap.Reset();
        }
        xrfb::afr_fg::retire_completed();
    }

    void publish_completed_fg() noexcept {
        if (block_->state == static_cast<std::uint32_t>(xrfb::FrameTransportState::configuring)) return;
        if(!afw_work_fence_) return;
        const auto completed=afw_work_fence_->GetCompletedValue();
        if(completed==UINT64_MAX) return;
        collect_fg_timings(completed);
        observe_fg_slots();
        std::array<AfwCommandContext*,8> pending{};
        for(std::size_t i=0;i<pending.size();++i) pending[i]=&afw_commands_[i];
        std::sort(pending.begin(),pending.end(),[](const auto* a,const auto* b) {return a->fg_first<b->fg_first;});
        for(auto* context:pending) {
            if(!context->fg_pending) continue;
            if(context->retired>completed) break;
            if(context->fg_pair_count==2U) {
                // All three outputs must have valid interpolation. The oldest
                // opposite-eye contribution was checked when it was produced.
                // Never publish a mismatched synthetic stereo phase when NGX
                // disables interpolation for this interval.
                if(!context->fg_decision_data || context->fg_decision_data[0]!=0U ||
                    context->fg_decision_data[8]!=0U || context->fg_decision_data[16]!=0U) {
                    log_fg_input_skip("mfg-interpolation-disabled",context->fg_mfg_pairs[1].eyes[context->fg_eye].render);
                    // These reservations were never published, so no host can
                    // acknowledge them. GPU work has retired at this point.
                    {
                        xrfb::FrameTransportWriteGuard update{*block_};
                        for(unsigned i=0;i<4U;++i) {
                            const auto slot=context->fg_mfg_slots[i];
                            slot_frame_ids_[slot]=0;
                            block_->slot_frame_ids[slot]=0;
                            fg_slot_lifetimes_[slot]={};
                        }
                    }
                    context->fg_pending=false;context->fg_pair={};context->fg_mfg_pairs={};
                    context->fg_pair_count=1U;
                    continue;
                }
                const auto published_qpc=fg_qpc();
                {
                    xrfb::FrameTransportWriteGuard update{*block_};
                    for(unsigned phase=0;phase<2;++phase) {
                        const auto& pair=context->fg_mfg_pairs[phase];
                        for(unsigned eye=0;eye<2;++eye) {
                            const auto slot=context->fg_mfg_slots[phase*2+eye];
                            const auto& m=pair.eyes[eye];
                            const bool generated=(phase==0 || eye==context->fg_eye);
                            auto region=pair.output_regions[eye];
                            if(generated && context->fg_decision_data &&
                               context->fg_decision_data[phase*8U]!=0U)
                                region.focus_width=region.focus_height=0U;
                            block_->slot_frame_ids[slot]=context->fg_first+phase*2U+eye;
                            block_->slot_output_regions[slot]=region;
                            if(xrfb::performance_diagnostics_enabled()) fg_slot_lifetimes_[slot].published=published_qpc;
                            const auto view=eye==0?xrfb::FrameEye::left:xrfb::FrameEye::right;
                            block_->slot_eyes[slot]=static_cast<unsigned>(view);
                            block_->slot_camera_eyes[slot]=static_cast<unsigned>(view);
                            block_->slot_pair_ids[slot]=context->fg_mfg_pair_ids[phase];
                            block_->slot_capture_qpc[slot]=m.capture_qpc;
                            block_->slot_published_qpc[slot]=published_qpc;
                            block_->slot_color_spaces[slot]=context->fg_color_space;
                            block_->slot_camera_sequences[slot]=m.sequence;
                            block_->slot_camera_render_ids[slot]=m.render;
                            block_->slot_camera_transformed_bindings[slot]=m.transformed;
                            block_->slot_camera_refresh_qpc[slot]=m.camera_refresh_qpc;
                            block_->slot_camera_eye_offsets_m[slot]=context->fg_ipd*(eye==0?-0.5F:0.5F);
                            block_->slot_camera_flags[slot]=static_cast<unsigned>(xrfb::FrameCameraFlags::pose_valid)|
                                static_cast<unsigned>(xrfb::FrameCameraFlags::stereo)|
                                static_cast<unsigned>(xrfb::FrameCameraFlags::capture_eye_matches_camera)|
                                static_cast<unsigned>(xrfb::FrameCameraFlags::full_reprojection_pose_valid)|
                                static_cast<unsigned>(xrfb::FrameCameraFlags::dlss_fg_pair)|
                                static_cast<unsigned>(xrfb::FrameCameraFlags::dlss_fg_mfg4)|
                                (generated?static_cast<unsigned>(xrfb::FrameCameraFlags::dlss_fg_generated):0U);
                            block_->slot_dlss_guides[slot]={};
                            std::copy(m.orientation.begin(),m.orientation.end(),block_->slot_render_orientation_xyzw[slot]);
                            std::copy(m.full_orientation.begin(),m.full_orientation.end(),block_->slot_full_reprojection_orientation_xyzw[slot]);
                            std::copy_n(context->fg_position,3,block_->slot_render_position_xyz[slot]);
                            block_->slot_render_position_xyz[slot][0]+=block_->slot_camera_eye_offsets_m[slot];
                        }
                    }
                    block_->latest_slot=context->fg_mfg_slots[3];
                    block_->produced_frame_id=context->fg_first+3U;
                    block_->fence_value=context->fg_first+3U;
                    LARGE_INTEGER now{};QueryPerformanceCounter(&now);
                    block_->producer_heartbeat=static_cast<std::uint64_t>(now.QuadPart);
                }
                if(frame_ready_event_) SetEvent(frame_ready_event_);
                const auto count=fg_published_pairs_+=2U;
                if(count<=12U || count%120U==0U) log_message(
                    "AFR DLSS-FG 4x published pairs=%llu,%llu phases=both-generated/generated-native total=%llu",
                    static_cast<unsigned long long>(context->fg_mfg_pair_ids[0]),
                    static_cast<unsigned long long>(context->fg_mfg_pair_ids[1]),
                    static_cast<unsigned long long>(count));
                context->fg_pending=false;context->fg_pair={};context->fg_mfg_pairs={};
                context->fg_pair_count=1U;
                continue;
            }
            const bool generated=context->fg_pair.candidate && context->fg_decision_data &&
                *context->fg_decision_data==0;
            const bool generated_center=generated && context->fg_pair.center_candidate && context->fg_decision_data &&
                context->fg_decision_data[4]==0;
            const auto& eyes=generated ? context->fg_pair.eyes : context->fg_pair.native_eyes;
            {
                xrfb::FrameTransportWriteGuard update{*block_};
                const auto published_qpc = fg_qpc();
                for(unsigned eye=0;eye<2;++eye) {
                    const auto slot=context->fg_slots[eye];const auto& m=eyes[eye];
                    const auto view=eye==0?xrfb::FrameEye::left:xrfb::FrameEye::right;
                    block_->slot_frame_ids[slot]=context->fg_first+eye;
                    auto region = generated ? context->fg_pair.output_regions[eye] : context->fg_pair.native_regions[eye];
                    if (generated && eye == context->fg_eye && !generated_center) region.focus_width = region.focus_height = 0U;
                    block_->slot_output_regions[slot]=region;
                    if (xrfb::performance_diagnostics_enabled())
                        fg_slot_lifetimes_[slot].published = published_qpc;
                    block_->slot_eyes[slot]=static_cast<unsigned>(view);
                    block_->slot_camera_eyes[slot]=static_cast<unsigned>(view);
                    block_->slot_pair_ids[slot]=context->fg_pair_id;
                    block_->slot_capture_qpc[slot]=m.capture_qpc;
                    block_->slot_published_qpc[slot]=published_qpc;
                    block_->slot_color_spaces[slot]=context->fg_color_space;
                    block_->slot_camera_sequences[slot]=m.sequence;
                    block_->slot_camera_render_ids[slot]=m.render;
                    block_->slot_camera_transformed_bindings[slot]=m.transformed;
                    block_->slot_camera_refresh_qpc[slot]=m.camera_refresh_qpc;
                    block_->slot_camera_eye_offsets_m[slot]=context->fg_ipd*(eye==0?-0.5F:0.5F);
                    block_->slot_camera_flags[slot]=static_cast<unsigned>(xrfb::FrameCameraFlags::pose_valid)|
                        static_cast<unsigned>(xrfb::FrameCameraFlags::stereo)|
                        static_cast<unsigned>(xrfb::FrameCameraFlags::capture_eye_matches_camera)|
                        static_cast<unsigned>(xrfb::FrameCameraFlags::full_reprojection_pose_valid)|
                        static_cast<unsigned>(xrfb::FrameCameraFlags::dlss_fg_pair)|
                        (generated && eye==context->fg_eye ? static_cast<unsigned>(xrfb::FrameCameraFlags::dlss_fg_generated):0U);
                    block_->slot_dlss_guides[slot]={};
                    std::copy(m.orientation.begin(),m.orientation.end(),block_->slot_render_orientation_xyzw[slot]);
                    std::copy(m.full_orientation.begin(),m.full_orientation.end(),block_->slot_full_reprojection_orientation_xyzw[slot]);
                    std::copy_n(context->fg_position,3,block_->slot_render_position_xyz[slot]);
                    block_->slot_render_position_xyz[slot][0]+=block_->slot_camera_eye_offsets_m[slot];
                }
                block_->latest_slot=context->fg_slots[1];
                block_->produced_frame_id=context->fg_first+1;
                block_->fence_value=context->fg_first+1;
                LARGE_INTEGER now{};QueryPerformanceCounter(&now);
                block_->producer_heartbeat=static_cast<std::uint64_t>(now.QuadPart);
            }
            if (context->fg_diag_sampled && context->fg_diag_observed_qpc) {
                log_message("AFR DLSS-FG PUBLISH-DIAG render=%llu pair=%llu "
                    "gpuCompletionObservedToPublishedMs=%.3f "
                    "signalReturnToPublishedMs=%.3f "
                    "publishedGenerated=%u publishQpc=%llu",
                    static_cast<unsigned long long>(context->fg_diag_render),
                    static_cast<unsigned long long>(context->fg_pair_id),
                    fg_elapsed_ms(context->fg_diag_observed_qpc, fg_qpc()),
                    fg_elapsed_ms(context->fg_diag_signal_return, fg_qpc()),
                    generated ? 1U : 0U,
                    static_cast<unsigned long long>(block_->slot_published_qpc[context->fg_slots[1]]));
            }
            if (frame_ready_event_) SetEvent(frame_ready_event_);
            if(generated!=fg_presenting_generated_) {
                log_message(generated ? "AFR DLSS-FG: in-game synchronized generation resumed" :
                    "AFR DLSS-FG: in-game native AFR fallback active");
                fg_presenting_generated_=generated;
            }
            if(context->fg_pair.candidate && !generated &&
               (++fg_disabled_count_<=8 || GetTickCount64()-fg_last_disabled_log_ms_>=1000)) {
                fg_last_disabled_log_ms_=GetTickCount64();
                log_message("AFR DLSS-FG: NGX disabled interpolation decision=0x%02X render=%llu",
                    context->fg_decision_data ? *context->fg_decision_data : 255,
                    static_cast<unsigned long long>(eyes[context->fg_eye].render));
            }
            if(generated && context->fg_pair.center_candidate && !generated_center &&
                (++fg_center_disabled_count_<=8 || GetTickCount64()-fg_last_center_disabled_log_ms_>=1000)) {
                fg_last_center_disabled_log_ms_=GetTickCount64();
                log_message("AFR DLSS-FG: center interpolation disabled decision=0x%02X render=%llu action=peripheral-generated-only",
                    context->fg_decision_data?context->fg_decision_data[4]:255,
                    static_cast<unsigned long long>(eyes[context->fg_eye].render));
            }
            const auto count=++fg_published_pairs_;
            if(count<=8 || count%120==0) log_message(
                "AFR DLSS-FG in-game published pair=%llu target=%llu generated=%s centerGenerated=%s total=%llu",
                static_cast<unsigned long long>(context->fg_pair_id),
                static_cast<unsigned long long>(eyes[0].render),
                generated ? (context->fg_eye?"right":"left") : "none", generated_center?"yes":"no",
                static_cast<unsigned long long>(count));
            context->fg_pending=false;context->fg_pair={};
        }
    }

    void log_fg_input_skip(const char* reason,std::uint64_t render) noexcept {
        const auto now=GetTickCount64();
        if(++fg_input_skips_<=8 || now-fg_last_input_log_ms_>=1000) {
            fg_last_input_log_ms_=now;
            log_essential_message("AFR DLSS-FG input unavailable reason=%s render=%llu skippedInputs=%llu action=reset-native-history",
                reason,static_cast<unsigned long long>(render),static_cast<unsigned long long>(fg_input_skips_));
        }
    }

    [[nodiscard]] bool capture_fg(ID3D12Resource* backbuffer,const xrfb::ControlBlockV1& settings,
        const CameraIdentitySnapshot& camera,xrfb::dlss::FrameTokenIdentity token,std::uint64_t render) noexcept {
        if(!ensure_afw_commands()) return false;
        const auto completed=afw_work_fence_->GetCompletedValue();
        if(completed==UINT64_MAX) return true;
        auto context=std::find_if(afw_commands_.begin(),afw_commands_.end(),[completed](const auto& c) {
            return c.retired<=completed && !c.fg_pending && !c.fg_timing_pending;
        });
        if(context==afw_commands_.end()) {
            fg_.invalidate();
            log_fg_input_skip("command-queue-saturated",render);
            return false;
        }
        const unsigned eye=camera.eye==xrfb::FrameEye::right?1U:0U;
        collect_native_queue_tail_probe();
        // This is before acquire() enqueues the guide readiness Wait.
        issue_native_queue_tail_probe(render);
        xrfb::afr_fg::GuideLease guides{};
        if(!xrfb::afr_fg::acquire(queue_,token,render,camera.sequence,eye,guides)) {
            fg_.invalidate();log_fg_input_skip("exact-frame-guides-missing",render);return false;
        }
        const auto desc_for_fg=backbuffer->GetDesc();
        const auto quantize=[](unsigned value) {return std::clamp(((std::min)(value,100U)+12U)/25U*25U,25U,100U);};
        const bool foveated=settings.dlss_fg_sharp_center!=0 && output_layout_.enabled();
        const auto percent=quantize(foveated ? settings.dlss_fg_peripheral_percent : settings.dlss_fg_resolution_percent);
        xrfb::afr_fg::FoveatedFgSettings fg_settings{};fg_settings.percent=percent;
        fg_settings.multiplier=settings.abi_minor>=68U && settings.dlss_fg_multiplier==4U?4U:2U;
        const bool mfg4=fg_settings.multiplier==4U;
        fg_settings.center_percent=quantize(settings.dlss_fg_resolution_percent);
        fg_settings.sharp_center=foveated;
        fg_settings.peripheral_method=foveated && settings.abi_minor>=61U && settings.dlss_fg_peripheral_method<=3U
            ? settings.dlss_fg_peripheral_method : static_cast<UINT>(xrfb::FgPeripheralMethod::dlss);
        const auto finite_clamp=[](float value,float fallback,float low,float high) {
            return std::isfinite(value)?std::clamp(value,low,high):fallback;
        };
        fg_settings.center_width=finite_clamp(settings.dlss_fg_center_width,0.5F,0.2F,1.0F);
        fg_settings.center_height=finite_clamp(settings.dlss_fg_center_height,0.4F,0.2F,1.0F);
        fg_settings.height_offset=settings.abi_minor>=67U
            ? xrfb::foveated_height_offset(settings.dlss_fg_height_offset) : 0.0F;
        fg_settings.transition_width=finite_clamp(settings.dlss_fg_transition_width,0.0F,0.0F,0.3F);
        fg_settings.depth_bits=32U;
        fg_settings.motion_bits=32U;
        if(fg_.needs_reset(static_cast<UINT>(desc_for_fg.Width),desc_for_fg.Height,
            guides.metadata.width,guides.metadata.height,fg_settings)) {
            // Both eyes and all descriptor references must retire before a size/history change.
            release_fg();
            if(fg_resources_active_) {xrfb::afr_fg::cancel(guides);return true;}
        }
        auto* commands=context->commands.Get();
        if(FAILED(context->allocator->Reset()) || FAILED(commands->Reset(context->allocator.Get(),nullptr))) {
            xrfb::afr_fg::cancel(guides);mark_faulted("FG command reset",E_FAIL);return true;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        if(FAILED(queue_->GetDevice(IID_PPV_ARGS(&device)))) {
            xrfb::afr_fg::cancel(guides);static_cast<void>(commands->Close());return false;
        }
        if((percent<100 || foveated || fg_settings.depth_bits==16 || fg_settings.motion_bits==16) && !context->fg_resize_heap) {
            D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,12,
                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
            const auto result=device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&context->fg_resize_heap));
            if(FAILED(result)) {
                xrfb::afr_fg::cancel(guides);static_cast<void>(commands->Close());
                mark_faulted("FG resize descriptors",result);return true;
            }
        }
        if(!context->fg_decision) {
            D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width=24;desc.Height=1;desc.DepthOrArraySize=1;desc.MipLevels=1;
            desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            void* data{};const D3D12_RANGE range{0,24};
            auto result=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,
                D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&context->fg_decision));
            if(SUCCEEDED(result)) result=context->fg_decision->Map(0,&range,&data);
            if(FAILED(result)) {
                context->fg_decision.Reset();xrfb::afr_fg::cancel(guides);
                static_cast<void>(commands->Close());mark_faulted("FG decision allocation",result);return true;
            }
            context->fg_decision_data=static_cast<const unsigned char*>(data);
        }
        // MFG produces two presentation phases per native render: generated /
        // generated at t-1.5 and generated / native at t-1 (game frame units).
        const auto first=next_frame_id_,last=first+(mfg4?3U:1U);
        const std::array<unsigned,2> slots{static_cast<unsigned>((first-1)%transport_slot_count_),
            static_cast<unsigned>(first%transport_slot_count_)};
        std::array<unsigned,4> mfg_slots{};
        for(unsigned i=0;i<4;++i) mfg_slots[i]=static_cast<unsigned>((first+i-1U)%transport_slot_count_);
        bool publish=true;
        for(unsigned i=0;i<(mfg4?4U:2U);++i) {
            const auto slot=mfg4?mfg_slots[i]:slots[i];
            const auto prior=slot_frame_ids_[slot];
            if(prior && (xrfb::consumed_frame_id(*block_)<prior || fence_->GetCompletedValue()<prior)) publish=false;
        }
        if(publish && !context->fg_selection_heap) {
            D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,6,
                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
            const auto result=device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&context->fg_selection_heap));
            if(FAILED(result)) {
                xrfb::afr_fg::cancel(guides);static_cast<void>(commands->Close());
                mark_faulted("FG output descriptors",result);return true;
            }
        }
        if(publish && fg_settings.peripheral_method!=static_cast<UINT>(xrfb::FgPeripheralMethod::dlss) && !context->fg_peripheral_heap) {
            D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,7,
                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
            const auto result=device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&context->fg_peripheral_heap));
            if(FAILED(result)) {
                xrfb::afr_fg::cancel(guides);static_cast<void>(commands->Close());
                mark_faulted("FG periphery descriptors",result);return true;
            }
        }
        if(mfg4) {
            auto make_heap=[&](Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>& target,UINT count) {
                if(target) return true;
                D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,count,
                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
                return SUCCEEDED(device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&target)));
            };
            if(!make_heap(context->fg_selection_heap,6U) ||
                !make_heap(context->fg_selection_extra[0],6U) ||
                !make_heap(context->fg_selection_extra[1],6U) ||
                (fg_settings.peripheral_method != static_cast<UINT>(xrfb::FgPeripheralMethod::dlss) &&
                 (!make_heap(context->fg_peripheral_heap,7U) ||
                  !make_heap(context->fg_peripheral_extra[0],7U) ||
                  !make_heap(context->fg_peripheral_extra[1],7U)))) {
                xrfb::afr_fg::cancel(guides);static_cast<void>(commands->Close());
                mark_faulted("MFG descriptor allocation",E_OUTOFMEMORY);return true;
            }
        }
        // This metadata describes the native input; the generated pose is
        // derived by NGX's fixed midpoint and published only after GPU retire.
        xrfb::FrameTransportBlockV1 input{};const auto desc=backbuffer->GetDesc();
        input.width=static_cast<unsigned>(desc.Width);input.height=desc.Height;input.format=desc.Format;
        input.slot_eyes[0]=static_cast<unsigned>(camera.eye);input.slot_frame_ids[0]=first;
        input.slot_camera_render_ids[0]=render;input.slot_camera_sequences[0]=camera.sequence;
        input.slot_camera_transformed_bindings[0]=camera.transformed_bindings;
        input.slot_camera_refresh_qpc[0]=camera.refresh_qpc;input.slot_dlss_guides[0]=guides.metadata;
        LARGE_INTEGER captured{};QueryPerformanceCounter(&captured);input.slot_capture_qpc[0]=captured.QuadPart;
        std::copy(camera.render_orientation_xyzw.begin(),camera.render_orientation_xyzw.end(),input.slot_render_orientation_xyzw[0]);
        const auto& full=(camera.flags&static_cast<unsigned>(xrfb::FrameCameraFlags::full_reprojection_pose_valid)) ?
            camera.full_reprojection_orientation_xyzw:camera.render_orientation_xyzw;
        std::copy(full.begin(),full.end(),input.slot_full_reprojection_orientation_xyzw[0]);
        fg_resources_active_=true;
        ensure_fg_publisher();
        ensure_fg_timing(device.Get());
        const auto query = static_cast<UINT>(context - afw_commands_.begin()) * 7U;
        const auto record_start = xrfb::performance_diagnostics_enabled() ? fg_qpc() : 0U;
        ++fg_queue_diag_sample_counter_;
        // Align with the native-SR input-ready marker by exact render ID.
        context->fg_diag_sampled = fg_queue_diag_enabled_ && render % 120U == 0U;
        context->fg_diag_observed_qpc = 0U;
        context->fg_pair_id = 0U;
        if (context->fg_diag_sampled) {
            context->fg_diag_render = render;
            context->fg_diag_capture_qpc = static_cast<std::uint64_t>(captured.QuadPart);
            context->fg_diag_record_begin = record_start;
            context->fg_diag_last_nonfg_qpc =
                fg_diag_last_nonfg_qpc.load(std::memory_order_relaxed);
            context->fg_diag_nonfg_count =
                fg_diag_nonfg_submissions.load(std::memory_order_relaxed);
            context->fg_diag_guides = guides.wait_timing;
        }
        if (fg_timestamps_) commands->EndQuery(fg_timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, query);
        xrfb::afr_fg::AfrFgPair pair{};
        std::array<xrfb::afr_fg::AfrFgPair,3> phases{};
        bool mfg_pair_ready=false;
        if(mfg4) {
            for(UINT index=1;index<=3U;++index) {
                auto* selection=index==1?context->fg_selection_heap.Get():context->fg_selection_extra[index-2].Get();
                auto* peripheral=index==1?context->fg_peripheral_heap.Get():context->fg_peripheral_extra[index-2].Get();
                phases[index-1]=fg_.record(device.Get(),commands,backbuffer,
                    guides.depth.Get(),guides.motion.Get(),input,0,context->fg_decision.Get(),
                    settings.dlss_fg_runtime_path,fg_settings,context->fg_resize_heap.Get(),
                    nullptr,output_layout_,selection,peripheral,
                    index==3?fg_timestamps_.Get():nullptr,query,index,(index-1U)*8U);
            }
            pair=phases[1];
            const auto& previous=fg_mfg_history_[1-eye][2];
            mfg_pair_ready=phases[0].ready && phases[0].candidate && phases[1].candidate &&
                previous.candidate && previous.ready;
            if(mfg_pair_ready) {
                // Temporal alignment of both outputs: phase 1 current and
                // phase 3 previous opposite, then phase 2 current and opposite native.
                auto& a=context->fg_mfg_pairs[0];
                auto& b=context->fg_mfg_pairs[1];
                a=phases[0];b=phases[1];
                a.textures[1-eye]=previous.textures[1-eye];
                a.eyes[1-eye]=previous.eyes[1-eye];
                a.output_regions[1-eye]=previous.output_regions[1-eye];
                b.textures[1-eye]=phases[1].native_textures[1-eye];
                b.eyes[1-eye]=phases[1].native_eyes[1-eye];
                b.output_regions[1-eye]=phases[1].native_regions[1-eye];
                // Render IDs are presentation-phase identities in MFG, not native
                // game render IDs; the real native IDs remain in the guide telemetry.
                for(unsigned output=0;output<2;++output) {
                    auto& m=context->fg_mfg_pairs[output];
                    const std::uint64_t phase_id=render*2U-(output==0?3U:2U);
                    for(auto& metadata:m.eyes) metadata.render=phase_id;
                }
            }
            fg_mfg_history_[eye]=phases;
        } else {
            pair=fg_.record(device.Get(),commands,backbuffer,guides.depth.Get(),guides.motion.Get(),input,0,
                publish ? context->fg_decision.Get():nullptr,settings.dlss_fg_runtime_path,fg_settings,context->fg_resize_heap.Get(),
                publish ? textures_[slots[eye]].Get():nullptr,output_layout_,context->fg_selection_heap.Get(),
                context->fg_peripheral_heap.Get(),fg_timestamps_.Get(),query);
        }
        const auto input_width=(std::max)(1U,(input.width*percent+50U)/100U);
        const auto input_height=(std::max)(1U,(input.height*percent+50U)/100U);
        if(auto* control=open_tracking_control_block();control &&
            (control->dlss_fg_input_width!=input_width || control->dlss_fg_input_height!=input_height ||
             control->dlss_fg_center_input_width!=pair.center_width || control->dlss_fg_center_input_height!=pair.center_height)) {
            xrfb::ControlWriteGuard update{*control};
            control->dlss_fg_input_width=input_width;control->dlss_fg_input_height=input_height;
            control->dlss_fg_center_input_width=pair.center_width;control->dlss_fg_center_input_height=pair.center_height;
        }
        if(auto* control=open_tracking_control_block();control) {
            xrfb::ControlWriteGuard update{*control};
            if(publish && pair.evaluated) control->dlss_fg_output_path=pair.custom_peripheral?3U:(pair.direct_output?1U:2U);
            control->dlss_fg_private_output_bytes=fg_.private_output_bytes();
            control->dlss_fg_peripheral_history_bytes=fg_.peripheral_history_bytes();
        }
        if (xrfb::performance_diagnostics_enabled())
            context->fg_record_cpu_ms = fg_elapsed_ms(record_start, fg_qpc());
        if (context->fg_diag_sampled) context->fg_diag_record_end = fg_qpc();
        if (fg_timestamps_) commands->EndQuery(fg_timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, query + 5U);
        if(mfg4 && mfg_pair_ready && publish) {
            for(unsigned phase=0;phase<2;++phase) for(unsigned view=0;view<2;++view) {
                auto* source=context->fg_mfg_pairs[phase].textures[view];
                const auto target_slot=mfg_slots[phase*2+view];
                if(!source) continue;
                const bool native=phase==1 && view!=eye;
                if(native && output_layout_.enabled()) {
                    output_packer_.record(commands,source,D3D12_RESOURCE_STATE_COMMON,
                        textures_[target_slot].Get(),target_slot,output_layout_);
                } else {
                    D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    barrier.Transition={source,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        native?D3D12_RESOURCE_STATE_COMMON:D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_COPY_SOURCE};
                    commands->ResourceBarrier(1,&barrier);
                    commands->CopyResource(textures_[target_slot].Get(),source);
                    std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
                    commands->ResourceBarrier(1,&barrier);
                }
            }
        }
        if(!mfg4 && pair.ready && publish) for(unsigned view=0;view<2;++view) {
            // The evaluated eye was selected directly into its transport slot.
            if(view==eye) continue;
            if (output_layout_.enabled()) {
                output_packer_.record(commands, pair.textures[view], D3D12_RESOURCE_STATE_COMMON,
                    textures_[slots[view]].Get(), slots[view], output_layout_);
            } else {
            D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition={pair.textures[view],D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE};
            commands->ResourceBarrier(1,&barrier);
            commands->CopyResource(textures_[slots[view]].Get(),pair.textures[view]);
            std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);commands->ResourceBarrier(1,&barrier);
            }
        }
        if (fg_timestamps_) {
            commands->EndQuery(fg_timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, query + 6U);
            commands->ResolveQueryData(fg_timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, query, 1,
                fg_timestamp_readback_.Get(), query * sizeof(std::uint64_t));
            if (pair.evaluated) commands->ResolveQueryData(fg_timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, query + 1U, 2,
                fg_timestamp_readback_.Get(), (query + 1U) * sizeof(std::uint64_t));
            if(pair.center_evaluated) commands->ResolveQueryData(fg_timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, query + 3U, 2,
                fg_timestamp_readback_.Get(), (query + 3U) * sizeof(std::uint64_t));
            commands->ResolveQueryData(fg_timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, query + 5U, 2,
                fg_timestamp_readback_.Get(), (query + 5U) * sizeof(std::uint64_t));
        }
        auto result=commands->Close();
        if(FAILED(result)) {xrfb::afr_fg::cancel(guides);mark_faulted("FG command close",result);return true;}
        const auto calibration_wall = GetTickCount64();
        if (fg_timestamps_ && calibration_wall - fg_calibration_tick_ms_ >= 1000U) {
            fg_calibration_tick_ms_ = calibration_wall;
            fg_calibration_valid_ = SUCCEEDED(queue_->GetClockCalibration(&fg_calibration_gpu_, &fg_calibration_cpu_));
        }
        context->fg_calibration_valid = fg_calibration_valid_;
        context->fg_calibration_gpu = fg_calibration_gpu_; context->fg_calibration_cpu = fg_calibration_cpu_;
        context->fg_submitted_qpc = xrfb::performance_diagnostics_enabled() ? fg_qpc() : 0U;
        if (context->fg_diag_sampled) context->fg_diag_guide_completed_at_submit =
            guides.ready_fence ? guides.ready_fence->GetCompletedValue() : UINT64_MAX;
        ID3D12CommandList* lists[]{commands};
        // Only exclude this explicitly marked FG list from the non-FG queue
        // submission counter; do not alter the actual queue scheduling.
        fg_diag_submitting_fg = true;
        queue_->ExecuteCommandLists(1,lists);
        fg_diag_submitting_fg = false;
        if (context->fg_diag_sampled) context->fg_diag_execute_return = fg_qpc();
        context->retired=++afw_work_signal_;
        result=queue_->Signal(afw_work_fence_.Get(),context->retired);
        if (context->fg_diag_sampled) {
            context->fg_diag_signal_return = fg_qpc();
            // Calibrate AFTER submission so the diagnostic call cannot delay
            // FG from entering its queue. This samples the same clock domain.
            const auto calibration_start = fg_qpc();
            context->fg_diag_calibration_valid = SUCCEEDED(queue_->GetClockCalibration(
                &context->fg_diag_calibration_gpu, &context->fg_diag_calibration_cpu));
            context->fg_diag_calibration_cpu_ms = fg_elapsed_ms(calibration_start, fg_qpc());
        }
        xrfb::afr_fg::finish(guides,afw_work_fence_.Get(),context->retired);
        if(FAILED(result)) {mark_faulted("FG work signal",result);return true;}
        context->fg_timing_pending = fg_timestamp_data_ != nullptr;
        context->fg_evaluated = pair.evaluated;context->fg_center_evaluated=pair.center_evaluated; context->fg_timing_eye = eye;
        if(!(mfg4?mfg_pair_ready:pair.ready)) {
            if (fg_publish_wake_) SetEvent(fg_publish_wake_);
            return false;
        }
        if(!publish) {
            if (fg_publish_wake_) SetEvent(fg_publish_wake_);
            ++fg_transport_skips_;const auto now=GetTickCount64();
            if(fg_transport_skips_<=8 || now-fg_last_skip_log_ms_>=1000) {
                fg_last_skip_log_ms_=now;
                log_fg_busy(render);
            }
            return true;
        }
        result=queue_->Signal(fence_.Get(),last);
        if(FAILED(result)) {mark_faulted("FG transport signal",result);return true;}
        context->fg_pair=pair;context->fg_slots=slots;context->fg_first=first;
        context->fg_pair_count=mfg4?2U:1U;
        if(mfg4) {
            context->fg_mfg_slots=mfg_slots;
            context->fg_mfg_pair_ids[0]=++stereo_pair_id_;
            context->fg_mfg_pair_ids[1]=++stereo_pair_id_;
        }
        context->fg_pair_id=mfg4?context->fg_mfg_pair_ids[1]:++stereo_pair_id_;context->fg_eye=eye;context->fg_color_space=color_space_;
        context->fg_ipd=settings.effective_ipd_m;std::copy_n(settings.pose_position_xyz,3,context->fg_position);
        context->fg_pending=true;
        for(unsigned view=0;view<(mfg4?4U:2U);++view) {
            const auto slot=mfg4?mfg_slots[view]:slots[view];
            slot_frame_ids_[slot]=first+view;
            fg_slot_lifetimes_[slot] = {first+view, context->fg_submitted_qpc, 0U, view % 2U == 1U};
        }
        next_frame_id_+=mfg4?4U:2U;
        if (fg_publish_wake_) SetEvent(fg_publish_wake_);
        if(auto* control=open_tracking_control_block();control) {
            xrfb::ControlWriteGuard update{*control};control->latest_capture_qpc=captured.QuadPart;
        }
        return true;
    }

    [[nodiscard]] bool ensure_afw_commands() noexcept {
        if (afw_work_fence_ != nullptr) return true;
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        auto result = queue_->GetDevice(IID_PPV_ARGS(&device));
        if (SUCCEEDED(result)) {
            result = device->CreateFence(0U, D3D12_FENCE_FLAG_NONE,
                                        IID_PPV_ARGS(&afw_work_fence_));
        }
        unsigned diagnostic_index{};
        for (auto& context : afw_commands_) {
            if (FAILED(result)) break;
            result = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(&context.allocator));
            if (SUCCEEDED(result)) {
                result = device->CreateCommandList(0U, D3D12_COMMAND_LIST_TYPE_DIRECT,
                    context.allocator.Get(), nullptr, IID_PPV_ARGS(&context.commands));
            }
            if (SUCCEEDED(result)) {
#if XRFB_GPU_CRASH_DIAGNOSTICS
                wchar_t label[96]{};
                _snwprintf_s(label,std::size(label),_TRUNCATE,L"CheekyRender AFW command context %u",diagnostic_index++);
                xrfb::gpu_crash::name(context.commands.Get(),label);
                xrfb::gpu_crash::name(context.allocator.Get(),label);
#endif
                result = context.commands->Close();
            }
        }
        (void)diagnostic_index;
        if (FAILED(result)) {
            mark_faulted("AFW history command creation", result);
            afw_work_fence_.Reset();
            return false;
        }
        return true;
    }

    void capture_afw(
        ID3D12Resource* backbuffer, const xrfb::ControlBlockV1& settings,
        const CameraIdentitySnapshot& camera,
        const xrfb::dlss::FrameTokenIdentity token,
        const std::uint64_t render_id
    ) noexcept {
        const auto first = next_frame_id_;
        const auto last = first + 1U;
        std::array<std::uint32_t, 2> slots{
            static_cast<std::uint32_t>((first - 1U) % transport_slot_count_),
            static_cast<std::uint32_t>((last - 1U) % transport_slot_count_)};
        bool publish_pair = true;
        for (const auto slot : slots) {
            const auto prior = slot_frame_ids_[slot];
            if (prior != 0U && (xrfb::consumed_frame_id(*block_) < prior ||
                fence_->GetCompletedValue() < prior)) publish_pair = false;
        }
        // AFW's native history advances on game renders, independently of
        // whether the headset has released the next two shared textures.
        if (!ensure_afw_commands()) return;
        const auto completed = afw_work_fence_->GetCompletedValue();
        if (completed == UINT64_MAX) {
            Microsoft::WRL::ComPtr<ID3D12Device> removed_device;
            if(SUCCEEDED(queue_->GetDevice(IID_PPV_ARGS(&removed_device))))
                xrfb::gpu_crash::report_if_removed(removed_device.Get());
            return;
        }
        auto context = std::find_if(afw_commands_.begin(), afw_commands_.end(),
            [completed](const AfwCommandContext& candidate) {
                return candidate.retired <= completed;
            });
        if (context == afw_commands_.end()) return;
        auto* commands = context->commands.Get();
        if (FAILED(context->allocator->Reset()) ||
            FAILED(commands->Reset(context->allocator.Get(), nullptr))) {
            mark_faulted("AFW capture command reset", E_FAIL);
            return;
        }
        const auto rendered_eye = camera.eye == xrfb::FrameEye::right ? 1U : 0U;
        const std::array<ID3D12Resource*, 2> targets = publish_pair
            ? std::array<ID3D12Resource*, 2>{
                textures_[slots[0]].Get(), textures_[slots[1]].Get()}
            : std::array<ID3D12Resource*, 2>{};
        if (!xrfb::afw::warp(queue_, commands, backbuffer,
                            targets, token, render_id, rendered_eye, camera.sequence, settings)) {
            static_cast<void>(commands->Close());
            return;
        }
        auto result = commands->Close();
        if (FAILED(result)) {
            mark_faulted("AFW capture command close", result);
            return;
        }
        ID3D12CommandList* lists[]{commands};
        queue_->ExecuteCommandLists(1U, lists);
        xrfb::afw::finish_submission(queue_);
        context->retired = ++afw_work_signal_;
        result = queue_->Signal(afw_work_fence_.Get(), context->retired);
        if (FAILED(result)) {
            mark_faulted("AFW history command fence signal", result);
            return;
        }
        if (!publish_pair) return;
        result = queue_->Signal(fence_.Get(), last);
        if (FAILED(result)) {
            mark_faulted("AFW capture fence signal", result);
            return;
        }
        LARGE_INTEGER captured{};
        QueryPerformanceCounter(&captured);
        const auto pair_id = ++stereo_pair_id_;
        {
            xrfb::FrameTransportWriteGuard update{*block_};
            for (std::uint32_t eye{}; eye < 2U; ++eye) {
                const auto target = slots[eye];
                const auto frame_id = first + eye;
                slot_frame_ids_[target] = frame_id;
                block_->slot_frame_ids[target] = frame_id;
                const auto view = eye == 0U ? xrfb::FrameEye::left : xrfb::FrameEye::right;
                block_->slot_eyes[target] = static_cast<std::uint32_t>(view);
                block_->slot_camera_eyes[target] = static_cast<std::uint32_t>(view);
                block_->slot_pair_ids[target] = pair_id;
                block_->slot_capture_qpc[target] = static_cast<std::uint64_t>(captured.QuadPart);
                block_->slot_published_qpc[target] = static_cast<std::uint64_t>(captured.QuadPart);
                block_->slot_color_spaces[target] = color_space_;
                block_->slot_camera_sequences[target] = camera.sequence;
                block_->slot_camera_render_ids[target] = render_id;
                block_->slot_camera_transformed_bindings[target] = camera.transformed_bindings;
                block_->slot_camera_refresh_qpc[target] = camera.refresh_qpc;
                block_->slot_camera_eye_offsets_m[target] =
                    settings.effective_ipd_m * (eye == 0U ? -0.5F : 0.5F);
                block_->slot_camera_flags[target] =
                    static_cast<std::uint32_t>(xrfb::FrameCameraFlags::pose_valid) |
                    static_cast<std::uint32_t>(xrfb::FrameCameraFlags::stereo) |
                    static_cast<std::uint32_t>(xrfb::FrameCameraFlags::capture_eye_matches_camera) |
                    static_cast<std::uint32_t>(xrfb::FrameCameraFlags::afw_pair);
                std::copy(camera.render_orientation_xyzw.begin(),
                          camera.render_orientation_xyzw.end(),
                          block_->slot_render_orientation_xyzw[target]);
                std::copy(camera.render_orientation_xyzw.begin(),
                          camera.render_orientation_xyzw.end(),
                          block_->slot_full_reprojection_orientation_xyzw[target]);
                std::copy_n(settings.pose_position_xyz, 3U,
                            block_->slot_render_position_xyz[target]);
                block_->slot_render_position_xyz[target][0] +=
                    block_->slot_camera_eye_offsets_m[target];
            }
            block_->latest_slot = slots[1];
            block_->producer_heartbeat = static_cast<std::uint64_t>(captured.QuadPart);
            block_->produced_frame_id = last;
            block_->fence_value = last;
        }
        if (frame_ready_event_) SetEvent(frame_ready_event_);
        next_frame_id_ += 2U;
        if (auto* control = open_tracking_control_block(); control != nullptr) {
            xrfb::ControlWriteGuard update{*control};
            control->latest_capture_qpc = static_cast<std::uint64_t>(captured.QuadPart);
        }
    }

    [[nodiscard]] bool ensure_resources(
        const D3D12_RESOURCE_DESC& description,
        const xrfb::FoveatedOutputLayout& output_layout,
        const xrfb::ControlBlockV1* control
    ) noexcept {
        const bool mfg4=control && control->abi_minor>=68U && control->dlss_fg_multiplier==4U &&
            control->render_mode==static_cast<std::uint32_t>(xrfb::RenderMode::alternate_stereo_dlss_fg);
        const bool triple=control && (control->runtime_setting_flags & static_cast<std::uint32_t>(
            xrfb::RuntimeSettingFlags::transport_triple_buffering))!=0U;
        const auto requested_slot_count = mfg4 ? xrfb::frame_transport_slot_capacity :
            triple ? xrfb::frame_transport_triple_slot_count : xrfb::frame_transport_slot_count;
        const auto fg_transport = control && control->render_mode == static_cast<std::uint32_t>(xrfb::RenderMode::alternate_stereo_dlss_fg);
        if (fence_ != nullptr &&
            fg_transport == fg_transport_ &&
            requested_slot_count == transport_slot_count_ &&
            description.Width == description_.Width &&
            description.Height == description_.Height &&
            description.Format == description_.Format &&
            description.SampleDesc.Count ==
                description_.SampleDesc.Count && output_layout == output_layout_ &&
            block_->state != static_cast<std::uint32_t>(xrfb::FrameTransportState::configuring)) {
            return true;
        }

        if (fence_ != nullptr) {
            // Publish the handoff request while retaining every named object.
            // The host drains copies/draws and releases its old generation.
            {
                xrfb::FrameTransportWriteGuard update{*block_};
                block_->state = static_cast<std::uint32_t>(xrfb::FrameTransportState::configuring);
            }
            const auto host_active = control != nullptr &&
                control->runtime_state != static_cast<std::uint32_t>(xrfb::RuntimeState::stopped) &&
                control->runtime_state != static_cast<std::uint32_t>(xrfb::RuntimeState::faulted);
            if (host_active && xrfb::retired_resource_generation(*block_) < generation_) return false;
        }
        reset();
        if (description.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            description.Width == 0U ||
            description.Height == 0U ||
            description.SampleDesc.Count != 1U) {
            mark_faulted("unsupported resource description", E_INVALIDARG);
            return false;
        }

        using Microsoft::WRL::ComPtr;
        ComPtr<ID3D12Device> device;
        auto result = queue_->GetDevice(IID_PPV_ARGS(&device));
        if (FAILED(result)) {
            mark_faulted("GetDevice", result);
            return false;
        }

        const auto next_generation = generation_ + 1U;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        const auto queue_description = queue_->GetDesc();
        heap.CreationNodeMask = queue_description.NodeMask;
        heap.VisibleNodeMask = queue_description.NodeMask;

        auto shared_description = description;
        shared_description.Width = output_layout.width;
        shared_description.Height = output_layout.height;
        shared_description.Flags = output_layout.enabled()
            ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
        const auto fg_color = description.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
            description.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || description.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
        if(fg_transport && fg_color) shared_description.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        shared_description.Format = transport_resource_format(
            description.Format
        );
        if(fg_transport && shared_description.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS)
            shared_description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        for (std::uint32_t slot = 0;
             slot < requested_slot_count;
             ++slot) {
            result = device->CreateCommittedResource(
                &heap,
                D3D12_HEAP_FLAG_SHARED,
                &shared_description,
                D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr,
                IID_PPV_ARGS(&textures_[slot])
            );
            if (FAILED(result)) {
                mark_faulted("CreateCommittedResource", result);
                release_resources();
                return false;
            }

            const auto texture_name =
                xrfb::frame_transport_texture_name(
                    producer_pid_,
                    swapchain_id_,
                    next_generation,
                    slot
                );
            result = device->CreateSharedHandle(
                textures_[slot].Get(),
                nullptr,
                GENERIC_ALL,
                texture_name.c_str(),
                &texture_handles_[slot]
            );
            if (FAILED(result)) {
                mark_faulted("CreateSharedHandle(texture)", result);
                release_resources();
                return false;
            }

            result = device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(&allocators_[slot])
            );
            if (FAILED(result)) {
                mark_faulted("CreateCommandAllocator", result);
                release_resources();
                return false;
            }
            result = device->CreateCommandList(
                0,
                D3D12_COMMAND_LIST_TYPE_DIRECT,
                allocators_[slot].Get(),
                nullptr,
                IID_PPV_ARGS(&command_lists_[slot])
            );
            if (SUCCEEDED(result)) {
                result = command_lists_[slot]->Close();
            }
            if (FAILED(result)) {
                mark_faulted("CreateCommandList", result);
                release_resources();
                return false;
            }
        }

        if (output_layout.enabled()) {
            std::array<ID3D12Resource*, xrfb::frame_transport_slot_capacity> targets{};
            for (std::uint32_t slot{}; slot < targets.size(); ++slot) targets[slot] = textures_[slot].Get();
            result = output_packer_.configure(device.Get(), description.Format, targets.data(), requested_slot_count);
            if (FAILED(result)) {
                mark_faulted("foveated output pipeline", result);
                release_resources();
                return false;
            }
        }
        result = device->CreateFence(
            0,
            D3D12_FENCE_FLAG_SHARED,
            IID_PPV_ARGS(&fence_)
        );
        if (FAILED(result)) {
            mark_faulted("CreateFence", result);
            release_resources();
            return false;
        }
        const auto fence_name = xrfb::frame_transport_fence_name(
            producer_pid_,
            swapchain_id_,
            next_generation
        );
        result = device->CreateSharedHandle(
            fence_.Get(),
            nullptr,
            GENERIC_ALL,
            fence_name.c_str(),
            &fence_handle_
        );
        if (FAILED(result)) {
            mark_faulted("CreateSharedHandle(fence)", result);
            release_resources();
            return false;
        }

        generation_ = next_generation;
        description_ = description;
        output_layout_ = output_layout;
        fg_transport_ = fg_transport;
        transport_slot_count_ = requested_slot_count;
        // capture() has already selected this Present's frame ID. Keep the
        // counter monotonic across resource generations so its successor uses
        // the next slot and can release the currently pinned mono frame.
        // Resetting it here can publish frame N and then attempt frame 2 in
        // the same slot, permanently waiting for an acknowledgement of N.
        slot_frame_ids_.fill(0U);

        const auto luid = device->GetAdapterLuid();
        {
            xrfb::FrameTransportWriteGuard update{*block_};
            block_->state = static_cast<std::uint32_t>(
                xrfb::FrameTransportState::ready
            );
            block_->resource_generation = generation_;
            block_->output_layout = output_layout_;
            block_->slot_count = transport_slot_count_;
            block_->produced_frame_id = 0U;
            block_->fence_value = 0U;
            for (std::uint32_t slot{};
                 slot < xrfb::frame_transport_slot_capacity;
                 ++slot) {
                block_->slot_frame_ids[slot] = 0U;
                block_->slot_output_regions[slot] = {};
                block_->slot_eyes[slot] = static_cast<std::uint32_t>(
                    xrfb::FrameEye::mono
                );
                block_->slot_pair_ids[slot] = 0U;
                block_->slot_capture_qpc[slot] = 0U;
                block_->slot_published_qpc[slot] = 0U;
                block_->slot_render_orientation_xyzw[slot][0] = 0.0F;
                block_->slot_render_orientation_xyzw[slot][1] = 0.0F;
                block_->slot_render_orientation_xyzw[slot][2] = 0.0F;
                block_->slot_render_orientation_xyzw[slot][3] = 1.0F;
                block_->slot_full_reprojection_orientation_xyzw[slot][0] =
                    0.0F;
                block_->slot_full_reprojection_orientation_xyzw[slot][1] =
                    0.0F;
                block_->slot_full_reprojection_orientation_xyzw[slot][2] =
                    0.0F;
                block_->slot_full_reprojection_orientation_xyzw[slot][3] =
                    1.0F;
                block_->slot_render_position_xyz[slot][0] = 0.0F;
                block_->slot_render_position_xyz[slot][1] = 0.0F;
                block_->slot_render_position_xyz[slot][2] = 0.0F;
                block_->slot_color_spaces[slot] = color_space_;
                block_->slot_camera_eyes[slot] = static_cast<std::uint32_t>(
                    xrfb::FrameEye::mono
                );
                block_->slot_camera_eye_offsets_m[slot] = 0.0F;
                block_->slot_camera_sequences[slot] = 0U;
                block_->slot_camera_render_ids[slot] = 0U;
                block_->slot_camera_transformed_bindings[slot] = 0U;
                block_->slot_camera_refresh_qpc[slot] = 0U;
                block_->slot_camera_flags[slot] = 0U;
            }
            block_->adapter_luid_high = luid.HighPart;
            block_->adapter_luid_low = luid.LowPart;
            block_->width = static_cast<std::uint32_t>(
                description.Width
            );
            block_->height = description.Height;
            block_->format = static_cast<std::uint32_t>(
                description.Format
            );
            block_->latest_slot = 0U;
        }
        if (frame_ready_event_) SetEvent(frame_ready_event_);
        log_message(
            "swapchain=%u shared transport ready generation=%llu size=%ux%u format=%u slots=%u mapping=\"%s\"",
            swapchain_id_,
            static_cast<unsigned long long>(generation_),
            block_->width,
            block_->height,
            block_->format,
            transport_slot_count_,
            utf8(
                xrfb::frame_transport_mapping_name(
                    producer_pid_,
                    swapchain_id_
                )
            ).c_str()
        );
        return true;
    }

    void mark_faulted(
        const char* const operation,
        const HRESULT result
    ) noexcept {
        if (block_ != nullptr) {
            xrfb::FrameTransportWriteGuard update{*block_};
            block_->state = static_cast<std::uint32_t>(
                xrfb::FrameTransportState::faulted
            );
        }
        publish_proxy_fault(operation, result);
        log_essential_message(
            "swapchain=%u shared transport fault operation=\"%s\" hr=0x%08X",
            swapchain_id_,
            operation,
            static_cast<unsigned>(result)
        );
    }

    void release_resources() noexcept {
        release_fg();
        // Normal capture also uses the shared fence. Retire its GPU reads of
        // slot descriptors/resources before a live resize or toggle destroys them.
        const auto last = *std::max_element(slot_frame_ids_.begin(), slot_frame_ids_.end());
        if (fence_ && last && fence_->GetCompletedValue() != UINT64_MAX &&
            fence_->GetCompletedValue() < last) {
            const auto event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!event) return;
            const auto result = fence_->SetEventOnCompletion(last, event);
            if (SUCCEEDED(result)) WaitForSingleObject(event, INFINITE);
            CloseHandle(event);
            if (FAILED(result)) return;
        }
        output_packer_.reset();
        if (fence_handle_ != nullptr) {
            CloseHandle(fence_handle_);
            fence_handle_ = nullptr;
        }
        for (auto& handle : texture_handles_) {
            if (handle != nullptr) {
                CloseHandle(handle);
                handle = nullptr;
            }
        }
        fence_.Reset();
        for (auto& list : command_lists_) {
            list.Reset();
        }
        for (auto& allocator : allocators_) {
            allocator.Reset();
        }
        for (auto& texture : textures_) {
            texture.Reset();
        }
        description_ = {};
        slot_frame_ids_.fill(0U);
        consumer_pause_logged_ = false;
    }

    // Also serializes reset/resize with asynchronous FG metadata publication.
    // Recursive because ensure_resources() can reset from inside capture().
    std::recursive_mutex fg_publish_mutex_;
    std::thread fg_publish_thread_;
    HANDLE fg_publish_stop_{}, fg_publish_wake_{}, fg_publish_complete_{};
    bool fg_publish_disabled_{};
    IDXGISwapChain4* swapchain_{};
    xrfb::afr_fg::AfrDlssFg fg_;
    // Previous opposite-eye phase 3 must survive the next native eye capture.
    std::array<std::array<xrfb::afr_fg::AfrFgPair,3>,2> fg_mfg_history_{};
    bool fg_resources_active_{}, fg_presenting_generated_{};
    std::uint64_t fg_transport_skips_{},fg_published_pairs_{},fg_last_skip_log_ms_{};
    std::uint64_t fg_input_skips_{},fg_last_input_log_ms_{},fg_disabled_count_{},fg_last_disabled_log_ms_{};
    ID3D12CommandQueue* queue_{};
    std::uint32_t swapchain_id_{};
    std::uint32_t transport_slot_count_{xrfb::frame_transport_slot_count};
    std::uint32_t producer_pid_{};
    HANDLE mapping_{};
    HANDLE frame_ready_event_{};
    xrfb::FrameTransportBlockV1* block_{};
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>,
               xrfb::frame_transport_slot_capacity>
        textures_{};
    std::array<HANDLE, xrfb::frame_transport_slot_capacity>
        texture_handles_{};
    std::array<Microsoft::WRL::ComPtr<ID3D12CommandAllocator>,
               xrfb::frame_transport_slot_capacity>
        allocators_{};
    std::array<Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>,
               xrfb::frame_transport_slot_capacity>
        command_lists_{};
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    struct AfwCommandContext {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> commands;
        std::uint64_t retired{};
        Microsoft::WRL::ComPtr<ID3D12Resource> fg_decision;
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> fg_resize_heap;
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> fg_selection_heap;
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> fg_peripheral_heap;
        const unsigned char* fg_decision_data{};
        xrfb::afr_fg::AfrFgPair fg_pair{};
        std::array<xrfb::afr_fg::AfrFgPair,2> fg_mfg_pairs{};
        std::array<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>,2> fg_selection_extra{};
        std::array<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>,2> fg_peripheral_extra{};
        std::array<std::uint32_t,4> fg_mfg_slots{};
        std::array<std::uint64_t,2> fg_mfg_pair_ids{};
        unsigned fg_pair_count{1};
        std::array<std::uint32_t,2> fg_slots{};
        std::uint64_t fg_first{},fg_pair_id{};
        std::uint32_t fg_eye{},fg_color_space{};
        float fg_ipd{},fg_position[3]{};
        bool fg_pending{}, fg_timing_pending{}, fg_evaluated{}, fg_center_evaluated{}, fg_calibration_valid{};
        unsigned fg_timing_eye{};
        std::uint64_t fg_submitted_qpc{}, fg_calibration_gpu{}, fg_calibration_cpu{};
        // Sampled low-overhead CPU/GPU timeline (diagnostic only).
        bool fg_diag_sampled{}, fg_diag_calibration_valid{};
        xrfb::afr_fg::GuideWaitTiming fg_diag_guides{};
        std::uint64_t fg_diag_guide_completed_at_submit{};
        std::uint64_t fg_diag_render{}, fg_diag_capture_qpc{}, fg_diag_record_begin{},
            fg_diag_record_end{}, fg_diag_last_nonfg_qpc{}, fg_diag_nonfg_count{},
            fg_diag_execute_return{}, fg_diag_signal_return{}, fg_diag_observed_qpc{},
            fg_diag_calibration_gpu{}, fg_diag_calibration_cpu{};
        double fg_record_cpu_ms{}, fg_diag_calibration_cpu_ms{};
    };
    // Keep these across transport reconfiguration; their own fence governs
    // allocator reuse, including AFW evaluations with no shared-texture copy.
    std::array<AfwCommandContext, 8> afw_commands_{};
    NativeQueueTailProbe native_tail_probe_{};
    Microsoft::WRL::ComPtr<ID3D12Fence> afw_work_fence_;
    std::uint64_t afw_work_signal_{};
    struct FgTimingStats {
        double sum{}, maximum{}; std::uint64_t count{};
        void add(double sample) noexcept { sum += sample; maximum = (std::max)(maximum, sample); ++count; }
        double mean() const noexcept { return count ? sum / count : 0.0; }
    };
    struct FgSlotLifetime {
        std::uint64_t frame{}, reserved{}, published{}; bool pair_tail{};
    };
    std::array<FgTimingStats, 10> fg_timing_stats_{};
    std::array<FgSlotLifetime, xrfb::frame_transport_slot_capacity> fg_slot_lifetimes_{};
    std::array<std::uint64_t, 2> fg_eye_evaluations_{};
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> fg_timestamps_;
    Microsoft::WRL::ComPtr<ID3D12Resource> fg_timestamp_readback_;
    std::uint64_t* fg_timestamp_data_{};
    std::uint64_t fg_gpu_frequency_{}, fg_cpu_frequency_{}, fg_evaluations_{}, fg_last_timing_log_ms_{};
    std::uint32_t fg_gpu_us_{}, fg_total_gpu_us_{},fg_peripheral_gpu_us_{},fg_center_gpu_us_{};
    std::uint64_t fg_center_evaluations_{},fg_center_disabled_count_{},fg_last_center_disabled_log_ms_{};
    bool fg_timing_attempted_{}, fg_calibration_valid_{}, fg_queue_diag_enabled_{};
    std::uint64_t fg_queue_diag_sample_counter_{};
    std::uint64_t fg_calibration_tick_ms_{}, fg_calibration_gpu_{}, fg_calibration_cpu_{};
    HANDLE fence_handle_{};
    D3D12_RESOURCE_DESC description_{};
    xrfb::FoveatedOutputLayout output_layout_{};
    bool fg_transport_{};
    xrfb::FoveatedOutputPacker output_packer_;
    std::array<std::uint64_t, xrfb::frame_transport_slot_capacity>
        slot_frame_ids_{};
    std::uint64_t generation_{};
    std::uint64_t next_frame_id_{1U};
    std::uint64_t stereo_pair_id_{};
    std::uint64_t stereo_capture_count_{};
    std::uint64_t stereo_camera_trace_count_{};
    std::uint64_t stereo_camera_mismatch_count_{};
    std::uint64_t stereo_camera_deferred_count_{};
    std::uint64_t last_stereo_driver_sequence_{};
    std::uint64_t stereo_pair_open_render_id_{};
    std::uint32_t color_space_{};
    bool consumer_pause_logged_{};
    bool stereo_capture_active_{};
    bool stereo_pair_open_{};
    bool stereo_bootstrap_logged_{};
    bool afw_capture_active_{};
};

#define XRFB_DELEGATE_HRESULT(method, parameters, arguments) \
    HRESULT STDMETHODCALLTYPE method parameters override {   \
        return real_->method arguments;                      \
    }

class OutputProxy final : public IDXGIOutput6 {
public:
    explicit OutputProxy(IDXGIOutput6* real) noexcept : real_(real) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(
        REFIID interface_id,
        void** output
    ) override {
        if (output == nullptr) {
            return E_POINTER;
        }
        *output = nullptr;
        if (interface_id == __uuidof(IUnknown) ||
            interface_id == __uuidof(IDXGIObject) ||
            interface_id == __uuidof(IDXGIOutput) ||
            interface_id == __uuidof(IDXGIOutput1) ||
            interface_id == __uuidof(IDXGIOutput2) ||
            interface_id == __uuidof(IDXGIOutput3) ||
            interface_id == __uuidof(IDXGIOutput4) ||
            interface_id == __uuidof(IDXGIOutput5) ||
            interface_id == __uuidof(IDXGIOutput6)) {
            *output = static_cast<IDXGIOutput6*>(this);
            AddRef();
            return S_OK;
        }
        return real_->QueryInterface(interface_id, output);
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return references_.fetch_add(1U, std::memory_order_relaxed) + 1U;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining =
            references_.fetch_sub(1U, std::memory_order_acq_rel) - 1U;
        if (remaining == 0U) {
            delete this;
        }
        return remaining;
    }

    XRFB_DELEGATE_HRESULT(SetPrivateData,
        (REFGUID name, UINT size, const void* data), (name, size, data))
    XRFB_DELEGATE_HRESULT(SetPrivateDataInterface,
        (REFGUID name, const IUnknown* unknown), (name, unknown))
    XRFB_DELEGATE_HRESULT(GetPrivateData,
        (REFGUID name, UINT* size, void* data), (name, size, data))
    XRFB_DELEGATE_HRESULT(GetParent,
        (REFIID interface_id, void** parent), (interface_id, parent))
    XRFB_DELEGATE_HRESULT(GetDesc,
        (DXGI_OUTPUT_DESC* description), (description))
    XRFB_DELEGATE_HRESULT(GetDisplayModeList,
        (DXGI_FORMAT format, UINT flags, UINT* count, DXGI_MODE_DESC* modes),
        (format, flags, count, modes))
    XRFB_DELEGATE_HRESULT(FindClosestMatchingMode,
        (const DXGI_MODE_DESC* requested, DXGI_MODE_DESC* closest,
         IUnknown* device), (requested, closest, device))
    XRFB_DELEGATE_HRESULT(WaitForVBlank, (), ())
    XRFB_DELEGATE_HRESULT(TakeOwnership,
        (IUnknown* device, BOOL exclusive), (device, exclusive))

    void STDMETHODCALLTYPE ReleaseOwnership() override {
        real_->ReleaseOwnership();
    }

    XRFB_DELEGATE_HRESULT(GetGammaControlCapabilities,
        (DXGI_GAMMA_CONTROL_CAPABILITIES* capabilities), (capabilities))
    XRFB_DELEGATE_HRESULT(SetGammaControl,
        (const DXGI_GAMMA_CONTROL* gamma), (gamma))
    XRFB_DELEGATE_HRESULT(GetGammaControl,
        (DXGI_GAMMA_CONTROL* gamma), (gamma))
    XRFB_DELEGATE_HRESULT(SetDisplaySurface,
        (IDXGISurface* surface), (surface))
    XRFB_DELEGATE_HRESULT(GetDisplaySurfaceData,
        (IDXGISurface* destination), (destination))
    XRFB_DELEGATE_HRESULT(GetFrameStatistics,
        (DXGI_FRAME_STATISTICS* statistics), (statistics))
    XRFB_DELEGATE_HRESULT(GetDisplayModeList1,
        (DXGI_FORMAT format, UINT flags, UINT* count, DXGI_MODE_DESC1* modes),
        (format, flags, count, modes))
    XRFB_DELEGATE_HRESULT(FindClosestMatchingMode1,
        (const DXGI_MODE_DESC1* requested, DXGI_MODE_DESC1* closest,
         IUnknown* device), (requested, closest, device))
    XRFB_DELEGATE_HRESULT(GetDisplaySurfaceData1,
        (IDXGIResource* destination), (destination))
    XRFB_DELEGATE_HRESULT(DuplicateOutput,
        (IUnknown* device, IDXGIOutputDuplication** duplication),
        (device, duplication))

    BOOL STDMETHODCALLTYPE SupportsOverlays() override {
        return real_->SupportsOverlays();
    }

    XRFB_DELEGATE_HRESULT(CheckOverlaySupport,
        (DXGI_FORMAT format, IUnknown* device, UINT* flags),
        (format, device, flags))
    XRFB_DELEGATE_HRESULT(CheckOverlayColorSpaceSupport,
        (DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE color_space,
         IUnknown* device, UINT* flags),
        (format, color_space, device, flags))
    XRFB_DELEGATE_HRESULT(DuplicateOutput1,
        (IUnknown* device, UINT flags, UINT format_count,
         const DXGI_FORMAT* formats, IDXGIOutputDuplication** duplication),
        (device, flags, format_count, formats, duplication))

    XRFB_DELEGATE_HRESULT(GetDesc1, (DXGI_OUTPUT_DESC1* description),
        (description))

    XRFB_DELEGATE_HRESULT(CheckHardwareCompositionSupport,
        (UINT* flags), (flags))

private:
    ~OutputProxy() {
        real_->Release();
    }

    std::atomic<ULONG> references_{1U};
    IDXGIOutput6* real_{};
};

void wrap_output(REFIID interface_id, void** output) noexcept {
    if (output == nullptr || *output == nullptr) {
        return;
    }
    auto* const original = static_cast<IUnknown*>(*output);
    IDXGIOutput6* latest{};
    if (FAILED(original->QueryInterface(
            __uuidof(IDXGIOutput6),
            reinterpret_cast<void**>(&latest)
        ))) {
        return;
    }
    original->Release();
    auto* const proxy = new (std::nothrow) OutputProxy{latest};
    if (proxy == nullptr) {
        void* replacement{};
        const auto result = latest->QueryInterface(interface_id, &replacement);
        latest->Release();
        *output = SUCCEEDED(result) ? replacement : nullptr;
        return;
    }
    void* replacement{};
    const auto result = proxy->QueryInterface(interface_id, &replacement);
    proxy->Release();
    *output = SUCCEEDED(result) ? replacement : nullptr;
}

void wrap_output(IDXGIOutput** output) noexcept {
    wrap_output(__uuidof(IDXGIOutput), reinterpret_cast<void**>(output));
}

class AdapterProxy final : public IDXGIAdapter4 {
public:
    explicit AdapterProxy(IDXGIAdapter4* real) noexcept : real_(real) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(
        REFIID interface_id,
        void** output
    ) override {
        if (output == nullptr) {
            return E_POINTER;
        }
        *output = nullptr;
        if (interface_id == __uuidof(IUnknown) ||
            interface_id == __uuidof(IDXGIObject) ||
            interface_id == __uuidof(IDXGIAdapter) ||
            interface_id == __uuidof(IDXGIAdapter1) ||
            interface_id == __uuidof(IDXGIAdapter2) ||
            interface_id == __uuidof(IDXGIAdapter3) ||
            interface_id == __uuidof(IDXGIAdapter4)) {
            *output = static_cast<IDXGIAdapter4*>(this);
            AddRef();
            return S_OK;
        }
        return real_->QueryInterface(interface_id, output);
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return references_.fetch_add(1U, std::memory_order_relaxed) + 1U;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining =
            references_.fetch_sub(1U, std::memory_order_acq_rel) - 1U;
        if (remaining == 0U) {
            delete this;
        }
        return remaining;
    }

    XRFB_DELEGATE_HRESULT(SetPrivateData,
        (REFGUID name, UINT size, const void* data), (name, size, data))
    XRFB_DELEGATE_HRESULT(SetPrivateDataInterface,
        (REFGUID name, const IUnknown* unknown), (name, unknown))
    XRFB_DELEGATE_HRESULT(GetPrivateData,
        (REFGUID name, UINT* size, void* data), (name, size, data))
    XRFB_DELEGATE_HRESULT(GetParent,
        (REFIID interface_id, void** parent), (interface_id, parent))

    HRESULT STDMETHODCALLTYPE EnumOutputs(
        const UINT index,
        IDXGIOutput** output
    ) override {
        const auto result = real_->EnumOutputs(index, output);
        if (SUCCEEDED(result)) {
            wrap_output(output);
        }
        return result;
    }

    XRFB_DELEGATE_HRESULT(GetDesc, (DXGI_ADAPTER_DESC* desc), (desc))
    XRFB_DELEGATE_HRESULT(CheckInterfaceSupport,
        (REFGUID interface_name, LARGE_INTEGER* version),
        (interface_name, version))
    XRFB_DELEGATE_HRESULT(GetDesc1, (DXGI_ADAPTER_DESC1* desc), (desc))
    XRFB_DELEGATE_HRESULT(GetDesc2, (DXGI_ADAPTER_DESC2* desc), (desc))
    XRFB_DELEGATE_HRESULT(RegisterHardwareContentProtectionTeardownStatusEvent,
        (HANDLE event_handle, DWORD* cookie), (event_handle, cookie))

    void STDMETHODCALLTYPE
    UnregisterHardwareContentProtectionTeardownStatus(const DWORD cookie)
        override {
        real_->UnregisterHardwareContentProtectionTeardownStatus(cookie);
    }

    XRFB_DELEGATE_HRESULT(QueryVideoMemoryInfo,
        (UINT node_index, DXGI_MEMORY_SEGMENT_GROUP group,
         DXGI_QUERY_VIDEO_MEMORY_INFO* info),
        (node_index, group, info))
    XRFB_DELEGATE_HRESULT(SetVideoMemoryReservation,
        (UINT node_index, DXGI_MEMORY_SEGMENT_GROUP group,
         UINT64 reservation), (node_index, group, reservation))
    XRFB_DELEGATE_HRESULT(RegisterVideoMemoryBudgetChangeNotificationEvent,
        (HANDLE event_handle, DWORD* cookie), (event_handle, cookie))

    void STDMETHODCALLTYPE
    UnregisterVideoMemoryBudgetChangeNotification(const DWORD cookie)
        override {
        real_->UnregisterVideoMemoryBudgetChangeNotification(cookie);
    }

    XRFB_DELEGATE_HRESULT(GetDesc3, (DXGI_ADAPTER_DESC3* desc), (desc))

private:
    ~AdapterProxy() {
        real_->Release();
    }

    std::atomic<ULONG> references_{1U};
    IDXGIAdapter4* real_{};
};

void wrap_adapter(REFIID interface_id, void** adapter) noexcept {
    if (adapter == nullptr || *adapter == nullptr) {
        return;
    }
    auto* const original = static_cast<IUnknown*>(*adapter);
    IDXGIAdapter4* latest{};
    if (FAILED(original->QueryInterface(
            __uuidof(IDXGIAdapter4),
            reinterpret_cast<void**>(&latest)
        ))) {
        return;
    }
    original->Release();
    auto* const proxy = new (std::nothrow) AdapterProxy{latest};
    if (proxy == nullptr) {
        void* replacement{};
        const auto result = latest->QueryInterface(interface_id, &replacement);
        latest->Release();
        *adapter = SUCCEEDED(result) ? replacement : nullptr;
        return;
    }
    void* replacement{};
    const auto result = proxy->QueryInterface(interface_id, &replacement);
    proxy->Release();
    *adapter = SUCCEEDED(result) ? replacement : nullptr;
}

void wrap_adapter(IDXGIAdapter** adapter) noexcept {
    wrap_adapter(__uuidof(IDXGIAdapter), reinterpret_cast<void**>(adapter));
}

void wrap_adapter(IDXGIAdapter1** adapter) noexcept {
    wrap_adapter(__uuidof(IDXGIAdapter1), reinterpret_cast<void**>(adapter));
}

class SwapChainProxy final : public IDXGISwapChain4 {
public:
    SwapChainProxy(
        IDXGISwapChain4* real,
        ID3D12CommandQueue* command_queue
    ) noexcept
        : real_(real),
          command_queue_(command_queue),
          id_(next_swapchain_id.fetch_add(
              1U,
              std::memory_order_relaxed
          )) {
        LARGE_INTEGER now{};
        QueryPerformanceFrequency(&performance_frequency_);
        QueryPerformanceCounter(&now);
        report_start_ticks_.store(
            now.QuadPart,
            std::memory_order_relaxed
        );
        log_swapchain_identity();
        log_d3d12_identity(id_, command_queue_);
        if (command_queue_ != nullptr) {
            try {
                shared_frame_producer_ =
                    std::make_unique<SharedFrameProducer>(
                        real_,
                        command_queue_,
                        id_
                    );
            } catch (...) {
                log_essential_message(
                    "swapchain=%llu shared transport allocation failed",
                    static_cast<unsigned long long>(id_)
                );
            }
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(
        REFIID interface_id,
        void** output
    ) override {
        if (output == nullptr) {
            return E_POINTER;
        }
        *output = nullptr;

        if (interface_id == __uuidof(IUnknown) ||
            interface_id == __uuidof(IDXGIObject) ||
            interface_id == __uuidof(IDXGIDeviceSubObject) ||
            interface_id == __uuidof(IDXGISwapChain) ||
            interface_id == __uuidof(IDXGISwapChain1) ||
            interface_id == __uuidof(IDXGISwapChain2) ||
            interface_id == __uuidof(IDXGISwapChain3) ||
            interface_id == __uuidof(IDXGISwapChain4)) {
            *output = static_cast<IDXGISwapChain4*>(this);
            AddRef();
            return S_OK;
        }

        return real_->QueryInterface(interface_id, output);
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return references_.fetch_add(1U, std::memory_order_relaxed) + 1U;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining =
            references_.fetch_sub(1U, std::memory_order_acq_rel) - 1U;
        if (remaining == 0U) {
            delete this;
        }
        return remaining;
    }

    XRFB_DELEGATE_HRESULT(
        SetPrivateData,
        (REFGUID name, UINT size, const void* data),
        (name, size, data)
    )
    XRFB_DELEGATE_HRESULT(
        SetPrivateDataInterface,
        (REFGUID name, const IUnknown* unknown),
        (name, unknown)
    )
    XRFB_DELEGATE_HRESULT(
        GetPrivateData,
        (REFGUID name, UINT* size, void* data),
        (name, size, data)
    )
    XRFB_DELEGATE_HRESULT(
        GetParent,
        (REFIID interface_id, void** parent),
        (interface_id, parent)
    )
    XRFB_DELEGATE_HRESULT(
        GetDevice,
        (REFIID interface_id, void** device),
        (interface_id, device)
    )

    HRESULT STDMETHODCALLTYPE Present(
        const UINT sync_interval,
        const UINT flags
    ) override {
        const auto correlation_present_count = present_count_.load(
            std::memory_order_relaxed
        ) + 1U;
        xrfb::dlss::note_present(
            true,
            id_,
            correlation_present_count,
            real_->GetCurrentBackBufferIndex(),
            sync_interval,
            flags,
            S_OK
        );
        xrfb::fh6::update_time_control(open_tracking_control_block());
        LARGE_INTEGER hook_started{};
        LARGE_INTEGER stage_started{};
        LARGE_INTEGER stage_finished{};
        if (xrfb::performance_diagnostics_enabled()) QueryPerformanceCounter(&hook_started);
        const auto camera_ticks = xrfb::performance_diagnostics_enabled() ? camera_refresh_qpc_ticks.exchange(
            0U,
            std::memory_order_acq_rel
        ) : 0U;
        capture_once();
        if (xrfb::performance_diagnostics_enabled()) QueryPerformanceCounter(&stage_started);
        // Publish the frame already rendered before waiting for permission
        // to advance the game. Otherwise the host can sample transport while
        // this completed eye is still withheld behind its own pacing token.
        capture_shared_frame();
        if (xrfb::performance_diagnostics_enabled()) QueryPerformanceCounter(&stage_finished);
        const auto capture_ticks = stage_finished.QuadPart -
            stage_started.QuadPart;
        stage_started = stage_finished;
        limit_present_rate();
        if (xrfb::performance_diagnostics_enabled()) QueryPerformanceCounter(&stage_finished);
        const auto pacing_ticks = stage_finished.QuadPart -
            stage_started.QuadPart;
        stage_started = stage_finished;
        const auto result = real_->Present(sync_interval, flags);
        xrfb::dlss::note_present(
            false,
            id_,
            correlation_present_count,
            real_->GetCurrentBackBufferIndex(),
            sync_interval,
            flags,
            result
        );
        if (xrfb::performance_diagnostics_enabled()) QueryPerformanceCounter(&stage_finished);
        record_proxy_timing(
            camera_ticks,
            pacing_ticks,
            capture_ticks,
            stage_finished.QuadPart - stage_started.QuadPart,
            stage_finished.QuadPart - hook_started.QuadPart
        );
        note_present("Present", sync_interval, flags, result);
        return result;
    }

    XRFB_DELEGATE_HRESULT(
        GetBuffer,
        (UINT buffer, REFIID interface_id, void** surface),
        (buffer, interface_id, surface)
    )
    XRFB_DELEGATE_HRESULT(
        SetFullscreenState,
        (BOOL fullscreen, IDXGIOutput* target),
        (fullscreen, target)
    )
    HRESULT STDMETHODCALLTYPE GetFullscreenState(
        BOOL* fullscreen,
        IDXGIOutput** target
    ) override {
        const auto result = real_->GetFullscreenState(fullscreen, target);
        if (SUCCEEDED(result) && target != nullptr && *target != nullptr) {
            wrap_output(target);
        }
        return result;
    }
    XRFB_DELEGATE_HRESULT(
        GetDesc,
        (DXGI_SWAP_CHAIN_DESC* description),
        (description)
    )

    HRESULT STDMETHODCALLTYPE ResizeBuffers(
        const UINT buffer_count,
        const UINT width,
        const UINT height,
        const DXGI_FORMAT format,
        const UINT flags
    ) override {
        const auto result = real_->ResizeBuffers(
            buffer_count,
            width,
            height,
            format,
            flags
        );
        log_message(
            "swapchain=%llu ResizeBuffers count=%u size=%ux%u format=%u flags=0x%X hr=0x%08X",
            static_cast<unsigned long long>(id_),
            buffer_count,
            width,
            height,
            static_cast<unsigned>(format),
            flags,
            static_cast<unsigned>(result)
        );
        if (SUCCEEDED(result)) {
            capture_attempted_.store(false, std::memory_order_release);
            if (shared_frame_producer_ != nullptr) {
                shared_frame_producer_->reset();
            }
            log_swapchain_identity();
        }
        return result;
    }

    XRFB_DELEGATE_HRESULT(
        ResizeTarget,
        (const DXGI_MODE_DESC* target),
        (target)
    )
    HRESULT STDMETHODCALLTYPE GetContainingOutput(
        IDXGIOutput** output
    ) override {
        const auto result = real_->GetContainingOutput(output);
        if (SUCCEEDED(result)) {
            wrap_output(output);
        }
        return result;
    }
    XRFB_DELEGATE_HRESULT(
        GetFrameStatistics,
        (DXGI_FRAME_STATISTICS* statistics),
        (statistics)
    )
    XRFB_DELEGATE_HRESULT(
        GetLastPresentCount,
        (UINT* count),
        (count)
    )
    XRFB_DELEGATE_HRESULT(
        GetDesc1,
        (DXGI_SWAP_CHAIN_DESC1* description),
        (description)
    )
    XRFB_DELEGATE_HRESULT(
        GetFullscreenDesc,
        (DXGI_SWAP_CHAIN_FULLSCREEN_DESC* description),
        (description)
    )
    XRFB_DELEGATE_HRESULT(
        GetHwnd,
        (HWND* window),
        (window)
    )
    XRFB_DELEGATE_HRESULT(
        GetCoreWindow,
        (REFIID interface_id, void** window),
        (interface_id, window)
    )

    HRESULT STDMETHODCALLTYPE Present1(
        const UINT sync_interval,
        const UINT flags,
        const DXGI_PRESENT_PARAMETERS* parameters
    ) override {
        const auto correlation_present_count = present_count_.load(
            std::memory_order_relaxed
        ) + 1U;
        xrfb::dlss::note_present(
            true,
            id_,
            correlation_present_count,
            real_->GetCurrentBackBufferIndex(),
            sync_interval,
            flags,
            S_OK
        );
        xrfb::fh6::update_time_control(open_tracking_control_block());
        LARGE_INTEGER hook_started{};
        LARGE_INTEGER stage_started{};
        LARGE_INTEGER stage_finished{};
        if (xrfb::performance_diagnostics_enabled()) QueryPerformanceCounter(&hook_started);
        const auto camera_ticks = xrfb::performance_diagnostics_enabled() ? camera_refresh_qpc_ticks.exchange(
            0U,
            std::memory_order_acq_rel
        ) : 0U;
        capture_once();
        if (xrfb::performance_diagnostics_enabled()) QueryPerformanceCounter(&stage_started);
        // Match Present: make the completed eye available to OpenXR before
        // blocking the next game frame on the host's pacing token.
        capture_shared_frame();
        if (xrfb::performance_diagnostics_enabled()) QueryPerformanceCounter(&stage_finished);
        const auto capture_ticks = stage_finished.QuadPart -
            stage_started.QuadPart;
        stage_started = stage_finished;
        limit_present_rate();
        if (xrfb::performance_diagnostics_enabled()) QueryPerformanceCounter(&stage_finished);
        const auto pacing_ticks = stage_finished.QuadPart -
            stage_started.QuadPart;
        stage_started = stage_finished;
        const auto result = real_->Present1(
            sync_interval,
            flags,
            parameters
        );
        xrfb::dlss::note_present(
            false,
            id_,
            correlation_present_count,
            real_->GetCurrentBackBufferIndex(),
            sync_interval,
            flags,
            result
        );
        if (xrfb::performance_diagnostics_enabled()) QueryPerformanceCounter(&stage_finished);
        record_proxy_timing(
            camera_ticks,
            pacing_ticks,
            capture_ticks,
            stage_finished.QuadPart - stage_started.QuadPart,
            stage_finished.QuadPart - hook_started.QuadPart
        );
        note_present("Present1", sync_interval, flags, result);
        return result;
    }

    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override {
        return real_->IsTemporaryMonoSupported();
    }

    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(
        IDXGIOutput** output
    ) override {
        const auto result = real_->GetRestrictToOutput(output);
        if (SUCCEEDED(result) && output != nullptr && *output != nullptr) {
            wrap_output(output);
        }
        return result;
    }
    XRFB_DELEGATE_HRESULT(
        SetBackgroundColor,
        (const DXGI_RGBA* color),
        (color)
    )
    XRFB_DELEGATE_HRESULT(
        GetBackgroundColor,
        (DXGI_RGBA* color),
        (color)
    )
    XRFB_DELEGATE_HRESULT(
        SetRotation,
        (DXGI_MODE_ROTATION rotation),
        (rotation)
    )
    XRFB_DELEGATE_HRESULT(
        GetRotation,
        (DXGI_MODE_ROTATION* rotation),
        (rotation)
    )
    XRFB_DELEGATE_HRESULT(
        SetSourceSize,
        (UINT width, UINT height),
        (width, height)
    )
    XRFB_DELEGATE_HRESULT(
        GetSourceSize,
        (UINT* width, UINT* height),
        (width, height)
    )
    XRFB_DELEGATE_HRESULT(
        SetMaximumFrameLatency,
        (UINT latency),
        (latency)
    )
    XRFB_DELEGATE_HRESULT(
        GetMaximumFrameLatency,
        (UINT* latency),
        (latency)
    )

    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override {
        return real_->GetFrameLatencyWaitableObject();
    }

    XRFB_DELEGATE_HRESULT(
        SetMatrixTransform,
        (const DXGI_MATRIX_3X2_F* matrix),
        (matrix)
    )
    XRFB_DELEGATE_HRESULT(
        GetMatrixTransform,
        (DXGI_MATRIX_3X2_F* matrix),
        (matrix)
    )

    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override {
        return real_->GetCurrentBackBufferIndex();
    }

    XRFB_DELEGATE_HRESULT(CheckColorSpaceSupport,
        (DXGI_COLOR_SPACE_TYPE color_space, UINT* support),
        (color_space, support))
    HRESULT STDMETHODCALLTYPE SetColorSpace1(
        const DXGI_COLOR_SPACE_TYPE color_space
    ) override {
        const auto result = real_->SetColorSpace1(color_space);
        if (SUCCEEDED(result)) {
            active_color_space_.store(
                color_space,
                std::memory_order_release
            );
            if (shared_frame_producer_ != nullptr) {
                shared_frame_producer_->set_color_space(color_space);
            }
            log_message(
                "swapchain=%llu colorSpace=%u hr=0x%08X",
                static_cast<unsigned long long>(id_),
                static_cast<unsigned>(color_space),
                static_cast<unsigned>(result)
            );
        }
        return result;
    }

    HRESULT STDMETHODCALLTYPE ResizeBuffers1(
        const UINT buffer_count,
        const UINT width,
        const UINT height,
        const DXGI_FORMAT format,
        const UINT flags,
        const UINT* creation_node_masks,
        IUnknown* const* present_queues
    ) override {
        const auto result = real_->ResizeBuffers1(
            buffer_count,
            width,
            height,
            format,
            flags,
            creation_node_masks,
            present_queues
        );
        log_message(
            "swapchain=%llu ResizeBuffers1 count=%u size=%ux%u format=%u flags=0x%X hr=0x%08X",
            static_cast<unsigned long long>(id_),
            buffer_count,
            width,
            height,
            static_cast<unsigned>(format),
            flags,
            static_cast<unsigned>(result)
        );
        if (SUCCEEDED(result)) {
            capture_attempted_.store(false, std::memory_order_release);
            if (shared_frame_producer_ != nullptr) {
                shared_frame_producer_->reset();
            }
            log_swapchain_identity();
        }
        return result;
    }

    XRFB_DELEGATE_HRESULT(SetHDRMetaData,
        (DXGI_HDR_METADATA_TYPE type, UINT size, void* metadata),
        (type, size, metadata))

private:
    void record_proxy_timing(
        const std::uint64_t camera_ticks,
        const LONGLONG pacing_ticks,
        const LONGLONG capture_ticks,
        const LONGLONG present_ticks,
        const LONGLONG hook_ticks
    ) noexcept {
        if (!xrfb::performance_diagnostics_enabled() || id_ != 1U || performance_frequency_.QuadPart <= 0) {
            return;
        }
        timing_camera_ticks_ += camera_ticks;
        timing_pacing_ticks_ += static_cast<std::uint64_t>(std::max<LONGLONG>(
            pacing_ticks,
            0
        ));
        timing_capture_ticks_ += static_cast<std::uint64_t>(std::max<LONGLONG>(
            capture_ticks,
            0
        ));
        timing_present_ticks_ += static_cast<std::uint64_t>(std::max<LONGLONG>(
            present_ticks,
            0
        ));
        timing_hook_ticks_ += static_cast<std::uint64_t>(std::max<LONGLONG>(
            hook_ticks,
            0
        ));
        if (++timing_samples_ < 120U) {
            return;
        }

        const auto average_microseconds = [&](const std::uint64_t ticks) {
            const auto denominator = static_cast<std::uint64_t>(
                performance_frequency_.QuadPart
            ) * timing_samples_;
            return denominator == 0U
                ? 0U
                : static_cast<std::uint32_t>(std::min<std::uint64_t>(
                    ticks * 1'000'000ULL / denominator,
                    UINT32_MAX
                ));
        };
        const auto camera_microseconds = average_microseconds(
            timing_camera_ticks_
        );
        const auto pacing_microseconds = average_microseconds(
            timing_pacing_ticks_
        );
        const auto capture_microseconds = average_microseconds(
            timing_capture_ticks_
        );
        const auto present_microseconds = average_microseconds(
            timing_present_ticks_
        );
        const auto total_microseconds = average_microseconds(
            timing_camera_ticks_ + timing_hook_ticks_
        );
        timing_samples_ = 0U;
        timing_camera_ticks_ = 0U;
        timing_pacing_ticks_ = 0U;
        timing_capture_ticks_ = 0U;
        timing_present_ticks_ = 0U;
        timing_hook_ticks_ = 0U;

        auto* const control = open_tracking_control_block();
        if (control == nullptr) {
            return;
        }
        xrfb::ControlWriteGuard update{*control};
        control->camera_hook_cpu_microseconds = camera_microseconds;
        control->pacing_wait_microseconds = pacing_microseconds;
        control->capture_submit_microseconds = capture_microseconds;
        control->dxgi_present_cpu_microseconds = present_microseconds;
        control->proxy_frame_cpu_microseconds = total_microseconds;
    }

    void limit_present_rate() noexcept {
        const auto target_millihz = read_live_frame_target_millihz();
        if (!target_millihz.has_value() ||
            performance_frequency_.QuadPart <= 0) {
            next_present_ticks_.store(0, std::memory_order_release);
            limiter_target_millihz_.store(0U, std::memory_order_release);
            return;
        }
        const auto previous_target = limiter_target_millihz_.exchange(
            *target_millihz,
            std::memory_order_acq_rel
        );
        if (previous_target != *target_millihz) {
            next_present_ticks_.store(0, std::memory_order_release);
            log_message(
                "swapchain=%llu frame limiter target=%.3f fps",
                static_cast<unsigned long long>(id_),
                static_cast<double>(*target_millihz) / 1000.0
            );
        }
        if (id_ == 1U && wait_for_frame_token(*target_millihz)) {
            next_present_ticks_.store(0, std::memory_order_release);
            return;
        }
        const auto interval = std::max<LONGLONG>(
            1,
            performance_frequency_.QuadPart * 1000LL /
                static_cast<LONGLONG>(*target_millihz)
        );
        LARGE_INTEGER counter{};
        QueryPerformanceCounter(&counter);
        auto target = next_present_ticks_.load(std::memory_order_acquire);
        if (target == 0 || counter.QuadPart - target > interval * 4) {
            target = counter.QuadPart;
        } else {
            target += interval;
        }
        next_present_ticks_.store(target, std::memory_order_release);
        auto remaining = target - counter.QuadPart;
        if (remaining > 0) {
            const auto remaining_ms = remaining * 1000LL /
                performance_frequency_.QuadPart;
            if (remaining_ms > 1) {
                Sleep(static_cast<DWORD>(remaining_ms - 1));
            }
            do {
                SwitchToThread();
                QueryPerformanceCounter(&counter);
            } while (counter.QuadPart < target);
        }
    }

    [[nodiscard]] bool wait_for_frame_token(
        const std::uint32_t target_millihz
    ) noexcept {
        if (frame_token_ == nullptr) {
            const auto now = GetTickCount64();
            if (now - frame_token_open_attempt_ms_ < 1000U) {
                return false;
            }
            frame_token_open_attempt_ms_ = now;
            frame_token_ = OpenSemaphoreW(
                SYNCHRONIZE,
                FALSE,
                xrfb::default_frame_token_name
            );
            if (frame_token_ == nullptr) {
                return false;
            }
            log_message(
                "swapchain=%llu OpenXR frame token connected",
                static_cast<unsigned long long>(id_)
            );
        }

        const auto timeout_ms = static_cast<DWORD>(std::clamp<std::uint64_t>(
            (3'000'000ULL + target_millihz - 1U) / target_millihz,
            25ULL,
            100ULL
        ));
        const auto result = WaitForSingleObject(frame_token_, timeout_ms);
        if (result == WAIT_OBJECT_0) {
            const auto waits = ++frame_token_waits_;
            if (waits == 1U) {
                log_message(
                    "swapchain=%llu OpenXR frame-token pacing active timeout=%u ms",
                    static_cast<unsigned long long>(id_),
                    timeout_ms
                );
            }
            return true;
        }
        if (result == WAIT_TIMEOUT) {
            const auto timeouts = ++frame_token_timeouts_;
            if (timeouts == 1U || timeouts % 120U == 0U) {
                log_message(
                    "swapchain=%llu frame-token timeout count=%llu; allowing frame",
                    static_cast<unsigned long long>(id_),
                    static_cast<unsigned long long>(timeouts)
                );
            }
            return true;
        }

        log_essential_message(
            "swapchain=%llu frame-token wait failed error=%u; timer fallback",
            static_cast<unsigned long long>(id_),
            GetLastError()
        );
        CloseHandle(frame_token_);
        frame_token_ = nullptr;
        return false;
    }

    void log_swapchain_identity() noexcept {
        DXGI_SWAP_CHAIN_DESC1 description{};
        const auto desc_result = real_->GetDesc1(&description);
        if (SUCCEEDED(desc_result) && id_ == 1U &&
            command_queue_ != nullptr) {
            active_render_width.store(
                description.Width,
                std::memory_order_release
            );
            active_render_height.store(
                description.Height,
                std::memory_order_release
            );
        }
        HWND window{};
        const auto hwnd_result = real_->GetHwnd(&window);
        RECT client{};
        if (window != nullptr) {
            GetClientRect(window, &client);
        }

        std::array<wchar_t, 256> window_class{};
        std::array<wchar_t, 256> window_title{};
        if (window != nullptr) {
            GetClassNameW(
                window,
                window_class.data(),
                static_cast<int>(window_class.size())
            );
            GetWindowTextW(
                window,
                window_title.data(),
                static_cast<int>(window_title.size())
            );
        }

        log_message(
            "swapchain=%llu created size=%ux%u format=%u stereo=%u samples=%u:%u usage=0x%X buffers=%u scaling=%u swapEffect=%u alpha=%u flags=0x%X descHr=0x%08X hwndHr=0x%08X hwnd=%p client=%ldx%ld visible=%u iconic=%u class=\"%s\" title=\"%s\"",
            static_cast<unsigned long long>(id_),
            description.Width,
            description.Height,
            static_cast<unsigned>(description.Format),
            static_cast<unsigned>(description.Stereo),
            description.SampleDesc.Count,
            description.SampleDesc.Quality,
            description.BufferUsage,
            description.BufferCount,
            static_cast<unsigned>(description.Scaling),
            static_cast<unsigned>(description.SwapEffect),
            static_cast<unsigned>(description.AlphaMode),
            description.Flags,
            static_cast<unsigned>(desc_result),
            static_cast<unsigned>(hwnd_result),
            static_cast<void*>(window),
            client.right - client.left,
            client.bottom - client.top,
            window == nullptr ? 0U : static_cast<unsigned>(
                IsWindowVisible(window)
            ),
            window == nullptr ? 0U : static_cast<unsigned>(
                IsIconic(window)
            ),
            utf8(window_class.data()).c_str(),
            utf8(window_title.data()).c_str()
        );

        if (command_queue_ == nullptr) {
            return;
        }

        using Microsoft::WRL::ComPtr;
        ComPtr<ID3D12Resource> backbuffer;
        const auto backbuffer_index = real_->GetCurrentBackBufferIndex();
        const auto buffer_result = real_->GetBuffer(
            backbuffer_index,
            IID_PPV_ARGS(&backbuffer)
        );
        if (FAILED(buffer_result)) {
            log_message(
                "swapchain=%llu backbuffer=%u GetBufferHr=0x%08X",
                static_cast<unsigned long long>(id_),
                backbuffer_index,
                static_cast<unsigned>(buffer_result)
            );
            return;
        }
        const auto resource = backbuffer->GetDesc();
        D3D12_HEAP_PROPERTIES heap{};
        D3D12_HEAP_FLAGS heap_flags{};
        const auto heap_result = backbuffer->GetHeapProperties(
            &heap,
            &heap_flags
        );
        log_message(
            "swapchain=%llu backbuffer=%u resource=%llux%u format=%u dimension=%u alignment=%llu array=%u mips=%u samples=%u:%u layout=%u resourceFlags=0x%X heapType=%u heapFlags=0x%X heapHr=0x%08X",
            static_cast<unsigned long long>(id_),
            backbuffer_index,
            static_cast<unsigned long long>(resource.Width),
            resource.Height,
            static_cast<unsigned>(resource.Format),
            static_cast<unsigned>(resource.Dimension),
            static_cast<unsigned long long>(resource.Alignment),
            resource.DepthOrArraySize,
            resource.MipLevels,
            resource.SampleDesc.Count,
            resource.SampleDesc.Quality,
            static_cast<unsigned>(resource.Layout),
            static_cast<unsigned>(resource.Flags),
            static_cast<unsigned>(heap.Type),
            static_cast<unsigned>(heap_flags),
            static_cast<unsigned>(heap_result)
        );
    }

    void note_present(
        const char* const method,
        const UINT sync_interval,
        const UINT flags,
        const HRESULT result
    ) noexcept {
        const auto number = present_count_.fetch_add(
            1U,
            std::memory_order_relaxed
        ) + 1U;
        DXGI_SWAP_CHAIN_DESC1 description{};
        const auto desc_result = real_->GetDesc1(&description);
        if (SUCCEEDED(desc_result) && id_ == 1U &&
            command_queue_ != nullptr) {
            active_render_width.store(
                description.Width,
                std::memory_order_release
            );
            active_render_height.store(
                description.Height,
                std::memory_order_release
            );
        }
        constexpr std::uint64_t report_interval = 120U;
        if (!xrfb::performance_diagnostics_enabled()) {
            if (FAILED(result)) log_essential_message("%s failed hr=0x%08X", method, static_cast<unsigned>(result));
            return;
        }
        if (number != 1U && number % report_interval != 0U) {
            return;
        }

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const auto previous = report_start_ticks_.exchange(
            now.QuadPart,
            std::memory_order_acq_rel
        );
        double fps{};
        if (number != 1U &&
            performance_frequency_.QuadPart > 0 &&
            now.QuadPart > previous) {
            fps = static_cast<double>(report_interval) *
                static_cast<double>(performance_frequency_.QuadPart) /
                static_cast<double>(now.QuadPart - previous);
        }

        log_message(
            "%s #%llu swapchain=%llu sync=%u flags=0x%X hr=0x%08X size=%ux%u format=%u backbuffer=%u fps120=%.3f descHr=0x%08X",
            method,
            static_cast<unsigned long long>(number),
            static_cast<unsigned long long>(id_),
            sync_interval,
            flags,
            static_cast<unsigned>(result),
            description.Width,
            description.Height,
            static_cast<unsigned>(description.Format),
            real_->GetCurrentBackBufferIndex(),
            fps,
            static_cast<unsigned>(desc_result)
        );
    }

    void capture_once() noexcept {
        if (!xrfb::performance_diagnostics_enabled()) return;
        if (command_queue_ != nullptr &&
            !capture_attempted_.exchange(
                true,
                std::memory_order_acq_rel
            )) {
            capture_d3d12_backbuffer_sample(
                real_,
                command_queue_,
                id_
            );
        }
    }

    void capture_shared_frame() noexcept {
        publish_hook_state();
        if (!vr_runtime_active.load(std::memory_order_acquire)) {
            return;
        }
        maintain_window_state(real_);
        if (shared_frame_producer_ != nullptr) {
            shared_frame_producer_->capture();
        }
    }

    ~SwapChainProxy() {
        log_message(
            "swapchain=%llu destroyed presents=%llu",
            static_cast<unsigned long long>(id_),
            static_cast<unsigned long long>(
                present_count_.load(std::memory_order_relaxed)
            )
        );
        shared_frame_producer_.reset();
        if (frame_token_ != nullptr) {
            CloseHandle(frame_token_);
        }
        if (command_queue_ != nullptr) {
            command_queue_->Release();
        }
        real_->Release();
    }

    std::atomic<ULONG> references_{1U};
    std::atomic<bool> capture_attempted_{false};
    std::atomic<std::uint64_t> present_count_{};
    std::atomic<LONGLONG> report_start_ticks_{};
    std::atomic<LONGLONG> next_present_ticks_{};
    std::atomic<std::uint32_t> limiter_target_millihz_{};
    HANDLE frame_token_{};
    std::uint64_t frame_token_open_attempt_ms_{};
    std::uint64_t frame_token_waits_{};
    std::uint64_t frame_token_timeouts_{};
    std::uint64_t timing_samples_{};
    std::uint64_t timing_camera_ticks_{};
    std::uint64_t timing_pacing_ticks_{};
    std::uint64_t timing_capture_ticks_{};
    std::uint64_t timing_present_ticks_{};
    std::uint64_t timing_hook_ticks_{};
    LARGE_INTEGER performance_frequency_{};
    IDXGISwapChain4* real_{};
    ID3D12CommandQueue* command_queue_{};
    std::uint64_t id_{};
    std::atomic<DXGI_COLOR_SPACE_TYPE> active_color_space_{
        DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709
    };
    std::unique_ptr<SharedFrameProducer> shared_frame_producer_;
};

[[nodiscard]] ID3D12CommandQueue* get_d3d12_queue(
    IUnknown* const device
) noexcept {
    if (device == nullptr) {
        return nullptr;
    }

    ID3D12CommandQueue* queue{};
    const auto result = device->QueryInterface(
        __uuidof(ID3D12CommandQueue),
        reinterpret_cast<void**>(&queue)
    );
    return SUCCEEDED(result) ? queue : nullptr;
}

void install_d3d12_probes(ID3D12CommandQueue* const queue) noexcept {
    install_d3d12_submission_probe(queue);
    if (queue == nullptr) {
        return;
    }
    ID3D12Device* device{};
    if (SUCCEEDED(queue->GetDevice(
            __uuidof(ID3D12Device),
            reinterpret_cast<void**>(&device)
        ))) {
        install_d3d12_resource_probe(device);
        device->Release();
    }
    initialize_game_vrs_runtime(queue);
}

void wrap_swapchain(
    IDXGISwapChain** const output,
    IUnknown* const device
) noexcept {
    if (output == nullptr || *output == nullptr) {
        return;
    }

    IDXGISwapChain4* latest{};
    const auto query_result = (*output)->QueryInterface(
        __uuidof(IDXGISwapChain4),
        reinterpret_cast<void**>(&latest)
    );
    if (FAILED(query_result)) {
        return;
    }

    (*output)->Release();
    auto* const queue = get_d3d12_queue(device);
    install_d3d12_probes(queue);
    auto* const proxy = new (std::nothrow) SwapChainProxy{latest, queue};
    if (proxy == nullptr) {
        if (queue != nullptr) {
            queue->Release();
        }
        *output = static_cast<IDXGISwapChain*>(latest);
        return;
    }
    *output = static_cast<IDXGISwapChain*>(proxy);
}

void wrap_swapchain1(
    IDXGISwapChain1** const output,
    IUnknown* const device
) noexcept {
    if (output == nullptr || *output == nullptr) {
        return;
    }

    IDXGISwapChain4* latest{};
    const auto query_result = (*output)->QueryInterface(
        __uuidof(IDXGISwapChain4),
        reinterpret_cast<void**>(&latest)
    );
    if (FAILED(query_result)) {
        return;
    }

    (*output)->Release();
    auto* const queue = get_d3d12_queue(device);
    install_d3d12_probes(queue);
    auto* const proxy = new (std::nothrow) SwapChainProxy{latest, queue};
    if (proxy == nullptr) {
        if (queue != nullptr) {
            queue->Release();
        }
        *output = static_cast<IDXGISwapChain1*>(latest);
        return;
    }
    *output = static_cast<IDXGISwapChain1*>(proxy);
}

class FactoryProxy final : public IDXGIFactory7 {
public:
    explicit FactoryProxy(IDXGIFactory7* real) noexcept
        : real_(real) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(
        REFIID interface_id,
        void** output
    ) override {
        if (output == nullptr) {
            return E_POINTER;
        }
        *output = nullptr;

        if (interface_id == __uuidof(IUnknown) ||
            interface_id == __uuidof(IDXGIObject) ||
            interface_id == __uuidof(IDXGIFactory) ||
            interface_id == __uuidof(IDXGIFactory1) ||
            interface_id == __uuidof(IDXGIFactory2) ||
            interface_id == __uuidof(IDXGIFactory3) ||
            interface_id == __uuidof(IDXGIFactory4) ||
            interface_id == __uuidof(IDXGIFactory5) ||
            interface_id == __uuidof(IDXGIFactory6) ||
            interface_id == __uuidof(IDXGIFactory7)) {
            *output = static_cast<IDXGIFactory7*>(this);
            AddRef();
            return S_OK;
        }

        return real_->QueryInterface(interface_id, output);
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return references_.fetch_add(1U, std::memory_order_relaxed) + 1U;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining =
            references_.fetch_sub(1U, std::memory_order_acq_rel) - 1U;
        if (remaining == 0U) {
            delete this;
        }
        return remaining;
    }

    XRFB_DELEGATE_HRESULT(
        SetPrivateData,
        (REFGUID name, UINT size, const void* data),
        (name, size, data)
    )
    XRFB_DELEGATE_HRESULT(
        SetPrivateDataInterface,
        (REFGUID name, const IUnknown* unknown),
        (name, unknown)
    )
    XRFB_DELEGATE_HRESULT(
        GetPrivateData,
        (REFGUID name, UINT* size, void* data),
        (name, size, data)
    )
    XRFB_DELEGATE_HRESULT(
        GetParent,
        (REFIID interface_id, void** parent),
        (interface_id, parent)
    )
    HRESULT STDMETHODCALLTYPE EnumAdapters(
        const UINT index,
        IDXGIAdapter** adapter
    ) override {
        const auto result = real_->EnumAdapters(index, adapter);
        if (SUCCEEDED(result)) {
            wrap_adapter(adapter);
        }
        return result;
    }
    XRFB_DELEGATE_HRESULT(
        MakeWindowAssociation,
        (HWND window, UINT flags),
        (window, flags)
    )
    XRFB_DELEGATE_HRESULT(
        GetWindowAssociation,
        (HWND* window),
        (window)
    )

    HRESULT STDMETHODCALLTYPE CreateSwapChain(
        IUnknown* const device,
        DXGI_SWAP_CHAIN_DESC* const description,
        IDXGISwapChain** const swapchain
    ) override {
        const auto result = real_->CreateSwapChain(
            device,
            description,
            swapchain
        );
        log_message(
            "CreateSwapChain hr=0x%08X size=%ux%u refresh=%u/%u format=%u scanline=%u scaling=%u samples=%u:%u usage=0x%X buffers=%u windowed=%u swapEffect=%u flags=0x%X",
            static_cast<unsigned>(result),
            description == nullptr ? 0U : description->BufferDesc.Width,
            description == nullptr ? 0U : description->BufferDesc.Height,
            description == nullptr
                ? 0U
                : description->BufferDesc.RefreshRate.Numerator,
            description == nullptr
                ? 0U
                : description->BufferDesc.RefreshRate.Denominator,
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->BufferDesc.Format),
            description == nullptr
                ? 0U
                : static_cast<unsigned>(
                    description->BufferDesc.ScanlineOrdering
                ),
            description == nullptr
                ? 0U
                : static_cast<unsigned>(
                    description->BufferDesc.Scaling
                ),
            description == nullptr
                ? 0U
                : description->SampleDesc.Count,
            description == nullptr
                ? 0U
                : description->SampleDesc.Quality,
            description == nullptr
                ? 0U
                : description->BufferUsage,
            description == nullptr ? 0U : description->BufferCount,
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->Windowed),
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->SwapEffect),
            description == nullptr ? 0U : description->Flags
        );
        if (SUCCEEDED(result)) {
            wrap_swapchain(swapchain, device);
        }
        return result;
    }

    HRESULT STDMETHODCALLTYPE CreateSoftwareAdapter(
        const HMODULE module,
        IDXGIAdapter** adapter
    ) override {
        const auto result = real_->CreateSoftwareAdapter(module, adapter);
        if (SUCCEEDED(result)) {
            wrap_adapter(adapter);
        }
        return result;
    }

    HRESULT STDMETHODCALLTYPE EnumAdapters1(
        const UINT index,
        IDXGIAdapter1** adapter
    ) override {
        const auto result = real_->EnumAdapters1(index, adapter);
        if (SUCCEEDED(result)) {
            wrap_adapter(adapter);
        }
        return result;
    }

    BOOL STDMETHODCALLTYPE IsCurrent() override {
        return real_->IsCurrent();
    }

    BOOL STDMETHODCALLTYPE IsWindowedStereoEnabled() override {
        return real_->IsWindowedStereoEnabled();
    }

    HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(
        IUnknown* const device,
        const HWND window,
        const DXGI_SWAP_CHAIN_DESC1* const description,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* const fullscreen_description,
        IDXGIOutput* const restrict_to_output,
        IDXGISwapChain1** const swapchain
    ) override {
        const auto result = real_->CreateSwapChainForHwnd(
            device,
            window,
            description,
            fullscreen_description,
            restrict_to_output,
            swapchain
        );
        log_message(
            "CreateSwapChainForHwnd hr=0x%08X hwnd=%p size=%ux%u format=%u stereo=%u samples=%u:%u usage=0x%X buffers=%u scaling=%u swapEffect=%u alpha=%u flags=0x%X fullscreen=%u refresh=%u/%u scanline=%u fsScaling=%u",
            static_cast<unsigned>(result),
            static_cast<void*>(window),
            description == nullptr ? 0U : description->Width,
            description == nullptr ? 0U : description->Height,
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->Format),
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->Stereo),
            description == nullptr
                ? 0U
                : description->SampleDesc.Count,
            description == nullptr
                ? 0U
                : description->SampleDesc.Quality,
            description == nullptr ? 0U : description->BufferUsage,
            description == nullptr ? 0U : description->BufferCount,
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->Scaling),
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->SwapEffect),
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->AlphaMode),
            description == nullptr ? 0U : description->Flags,
            fullscreen_description == nullptr
                ? 0U
                : static_cast<unsigned>(
                    fullscreen_description->Windowed == FALSE
                ),
            fullscreen_description == nullptr
                ? 0U
                : fullscreen_description->RefreshRate.Numerator,
            fullscreen_description == nullptr
                ? 0U
                : fullscreen_description->RefreshRate.Denominator,
            fullscreen_description == nullptr
                ? 0U
                : static_cast<unsigned>(
                    fullscreen_description->ScanlineOrdering
                ),
            fullscreen_description == nullptr
                ? 0U
                : static_cast<unsigned>(
                    fullscreen_description->Scaling
                )
        );
        if (SUCCEEDED(result)) {
            wrap_swapchain1(swapchain, device);
        }
        return result;
    }

    HRESULT STDMETHODCALLTYPE CreateSwapChainForCoreWindow(
        IUnknown* const device,
        IUnknown* const window,
        const DXGI_SWAP_CHAIN_DESC1* const description,
        IDXGIOutput* const restrict_to_output,
        IDXGISwapChain1** const swapchain
    ) override {
        const auto result = real_->CreateSwapChainForCoreWindow(
            device,
            window,
            description,
            restrict_to_output,
            swapchain
        );
        log_message(
            "CreateSwapChainForCoreWindow hr=0x%08X size=%ux%u format=%u stereo=%u samples=%u:%u usage=0x%X buffers=%u scaling=%u swapEffect=%u alpha=%u flags=0x%X",
            static_cast<unsigned>(result),
            description == nullptr ? 0U : description->Width,
            description == nullptr ? 0U : description->Height,
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->Format),
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->Stereo),
            description == nullptr
                ? 0U
                : description->SampleDesc.Count,
            description == nullptr
                ? 0U
                : description->SampleDesc.Quality,
            description == nullptr ? 0U : description->BufferUsage,
            description == nullptr ? 0U : description->BufferCount,
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->Scaling),
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->SwapEffect),
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->AlphaMode),
            description == nullptr ? 0U : description->Flags
        );
        if (SUCCEEDED(result)) {
            wrap_swapchain1(swapchain, device);
        }
        return result;
    }

    XRFB_DELEGATE_HRESULT(
        GetSharedResourceAdapterLuid,
        (HANDLE resource, LUID* luid),
        (resource, luid)
    )
    XRFB_DELEGATE_HRESULT(
        RegisterStereoStatusWindow,
        (HWND window, UINT message, DWORD* cookie),
        (window, message, cookie)
    )
    XRFB_DELEGATE_HRESULT(
        RegisterStereoStatusEvent,
        (HANDLE event_handle, DWORD* cookie),
        (event_handle, cookie)
    )

    void STDMETHODCALLTYPE UnregisterStereoStatus(
        const DWORD cookie
    ) override {
        real_->UnregisterStereoStatus(cookie);
    }

    XRFB_DELEGATE_HRESULT(
        RegisterOcclusionStatusWindow,
        (HWND window, UINT message, DWORD* cookie),
        (window, message, cookie)
    )
    XRFB_DELEGATE_HRESULT(
        RegisterOcclusionStatusEvent,
        (HANDLE event_handle, DWORD* cookie),
        (event_handle, cookie)
    )

    void STDMETHODCALLTYPE UnregisterOcclusionStatus(
        const DWORD cookie
    ) override {
        real_->UnregisterOcclusionStatus(cookie);
    }

    HRESULT STDMETHODCALLTYPE CreateSwapChainForComposition(
        IUnknown* const device,
        const DXGI_SWAP_CHAIN_DESC1* const description,
        IDXGIOutput* const restrict_to_output,
        IDXGISwapChain1** const swapchain
    ) override {
        const auto result = real_->CreateSwapChainForComposition(
            device,
            description,
            restrict_to_output,
            swapchain
        );
        log_message(
            "CreateSwapChainForComposition hr=0x%08X size=%ux%u format=%u stereo=%u samples=%u:%u usage=0x%X buffers=%u scaling=%u swapEffect=%u alpha=%u flags=0x%X",
            static_cast<unsigned>(result),
            description == nullptr ? 0U : description->Width,
            description == nullptr ? 0U : description->Height,
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->Format),
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->Stereo),
            description == nullptr
                ? 0U
                : description->SampleDesc.Count,
            description == nullptr
                ? 0U
                : description->SampleDesc.Quality,
            description == nullptr ? 0U : description->BufferUsage,
            description == nullptr ? 0U : description->BufferCount,
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->Scaling),
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->SwapEffect),
            description == nullptr
                ? 0U
                : static_cast<unsigned>(description->AlphaMode),
            description == nullptr ? 0U : description->Flags
        );
        if (SUCCEEDED(result)) {
            wrap_swapchain1(swapchain, device);
        }
        return result;
    }

    UINT STDMETHODCALLTYPE GetCreationFlags() override {
        return real_->GetCreationFlags();
    }

    HRESULT STDMETHODCALLTYPE EnumAdapterByLuid(
        const LUID luid,
        REFIID interface_id,
        void** adapter
    ) override {
        const auto result = real_->EnumAdapterByLuid(
            luid,
            interface_id,
            adapter
        );
        if (SUCCEEDED(result)) {
            wrap_adapter(interface_id, adapter);
        }
        return result;
    }

    HRESULT STDMETHODCALLTYPE EnumWarpAdapter(
        REFIID interface_id,
        void** adapter
    ) override {
        const auto result = real_->EnumWarpAdapter(interface_id, adapter);
        if (SUCCEEDED(result)) {
            wrap_adapter(interface_id, adapter);
        }
        return result;
    }
    XRFB_DELEGATE_HRESULT(
        CheckFeatureSupport,
        (DXGI_FEATURE feature, void* data, UINT size),
        (feature, data, size)
    )
    HRESULT STDMETHODCALLTYPE EnumAdapterByGpuPreference(
        const UINT index,
        const DXGI_GPU_PREFERENCE preference,
        REFIID interface_id,
        void** adapter
    ) override {
        const auto result = real_->EnumAdapterByGpuPreference(
            index,
            preference,
            interface_id,
            adapter
        );
        if (SUCCEEDED(result)) {
            wrap_adapter(interface_id, adapter);
        }
        return result;
    }
    XRFB_DELEGATE_HRESULT(
        RegisterAdaptersChangedEvent,
        (HANDLE event_handle, DWORD* cookie),
        (event_handle, cookie)
    )
    XRFB_DELEGATE_HRESULT(
        UnregisterAdaptersChangedEvent,
        (DWORD cookie),
        (cookie)
    )

private:
    ~FactoryProxy() {
        real_->Release();
    }

    std::atomic<ULONG> references_{1U};
    IDXGIFactory7* real_{};
};

#undef XRFB_DELEGATE_HRESULT

void wrap_factory(
    REFIID interface_id,
    void** const output
) noexcept {
    if (output == nullptr || *output == nullptr) {
        return;
    }

    auto* const original = static_cast<IUnknown*>(*output);
    IDXGIFactory7* latest{};
    const auto query_result = original->QueryInterface(
        __uuidof(IDXGIFactory7),
        reinterpret_cast<void**>(&latest)
    );
    if (FAILED(query_result)) {
        return;
    }
    original->Release();

    auto* const proxy = new (std::nothrow) FactoryProxy{latest};
    if (proxy == nullptr) {
        void* replacement{};
        const auto replacement_result = latest->QueryInterface(
            interface_id,
            &replacement
        );
        latest->Release();
        *output = SUCCEEDED(replacement_result) ? replacement : nullptr;
        return;
    }

    void* replacement{};
    const auto replacement_result = proxy->QueryInterface(
        interface_id,
        &replacement
    );
    proxy->Release();
    *output = SUCCEEDED(replacement_result) ? replacement : nullptr;
}

HRESULT create_factory(
    FARPROC const procedure,
    const char* const name,
    REFIID interface_id,
    void** const factory
) {
    if (!ensure_real_dxgi() || procedure == nullptr) {
        return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    }

    const auto function = reinterpret_cast<CreateFactoryFn>(procedure);
    const auto result = function(interface_id, factory);
    log_message("%s hr=0x%08X", name, static_cast<unsigned>(result));
    if (SUCCEEDED(result)) {
        wrap_factory(interface_id, factory);
    }
    return result;
}

void resolve_forwarders() noexcept {
    real_create_factory = resolve("CreateDXGIFactory");
    real_create_factory1 = resolve("CreateDXGIFactory1");
    real_create_factory2 = resolve("CreateDXGIFactory2");

    g_real_ApplyCompatResolutionQuirking =
        resolve("ApplyCompatResolutionQuirking");
    g_real_CompatString = resolve("CompatString");
    g_real_CompatValue = resolve("CompatValue");
    g_real_DXGID3D10CreateDevice = resolve("DXGID3D10CreateDevice");
    g_real_DXGID3D10CreateLayeredDevice =
        resolve("DXGID3D10CreateLayeredDevice");
    g_real_DXGID3D10GetLayeredDeviceSize =
        resolve("DXGID3D10GetLayeredDeviceSize");
    g_real_DXGID3D10RegisterLayers =
        resolve("DXGID3D10RegisterLayers");
    g_real_DXGIDeclareAdapterRemovalSupport =
        resolve("DXGIDeclareAdapterRemovalSupport");
    g_real_DXGIDisableVBlankVirtualization =
        resolve("DXGIDisableVBlankVirtualization");
    g_real_DXGIDumpJournal = resolve("DXGIDumpJournal");
    g_real_DXGIGetDebugInterface1 = resolve("DXGIGetDebugInterface1");
    g_real_DXGIReportAdapterConfiguration =
        resolve("DXGIReportAdapterConfiguration");
    g_real_PIXBeginCapture = resolve("PIXBeginCapture");
    g_real_PIXEndCapture = resolve("PIXEndCapture");
    g_real_PIXGetCaptureState = resolve("PIXGetCaptureState");
    g_real_SetAppCompatStringPointer =
        resolve("SetAppCompatStringPointer");
    g_real_UpdateHMDEmulationStatus =
        resolve("UpdateHMDEmulationStatus");
}

}  // namespace

namespace xrfb::d3d12_commands {
bool ready(ID3D12GraphicsCommandList* commands) noexcept {
    if(!commands)return false;
    auto** table=*reinterpret_cast<void***>(commands);
    return table && table[25]==reinterpret_cast<void*>(&probe_shadow_slot_25) &&
        table[14]==reinterpret_cast<void*>(&probe_shadow_slot_14) &&
        table[26]==reinterpret_cast<void*>(&probe_shadow_slot_26) &&
        find_graphics_command_list_probe(commands)!=nullptr;
}
bool ensure(ID3D12GraphicsCommandList* commands) noexcept {
    if(!commands)return false;
    refresh_d3d12_graphics_command_list_probe(commands,find_graphics_command_list_probe(commands));
    return ready(commands);
}
}

extern "C" {

FARPROC g_real_ApplyCompatResolutionQuirking{};
FARPROC g_real_CompatString{};
FARPROC g_real_CompatValue{};
FARPROC g_real_DXGID3D10CreateDevice{};
FARPROC g_real_DXGID3D10CreateLayeredDevice{};
FARPROC g_real_DXGID3D10GetLayeredDeviceSize{};
FARPROC g_real_DXGID3D10RegisterLayers{};
FARPROC g_real_DXGIDeclareAdapterRemovalSupport{};
FARPROC g_real_DXGIDisableVBlankVirtualization{};
FARPROC g_real_DXGIDumpJournal{};
FARPROC g_real_DXGIGetDebugInterface1{};
FARPROC g_real_DXGIReportAdapterConfiguration{};
FARPROC g_real_PIXBeginCapture{};
FARPROC g_real_PIXEndCapture{};
FARPROC g_real_PIXGetCaptureState{};
FARPROC g_real_SetAppCompatStringPointer{};
FARPROC g_real_UpdateHMDEmulationStatus{};

void xrfb_ensure_real_dxgi(const std::uint32_t export_id) {
    constexpr std::array names{
        "unknown forwarded DXGI export",
        "ApplyCompatResolutionQuirking",
        "CompatString",
        "CompatValue",
        "DXGID3D10CreateDevice",
        "DXGID3D10CreateLayeredDevice",
        "DXGID3D10GetLayeredDeviceSize",
        "DXGID3D10RegisterLayers",
        "DXGIDeclareAdapterRemovalSupport",
        "DXGIDisableVBlankVirtualization",
        "DXGIDumpJournal",
        "DXGIGetDebugInterface1",
        "DXGIReportAdapterConfiguration",
        "PIXBeginCapture",
        "PIXEndCapture",
        "PIXGetCaptureState",
        "SetAppCompatStringPointer",
        "UpdateHMDEmulationStatus",
    };
    const auto* const name = export_id < names.size()
        ? names[export_id]
        : names.front();
    write_startup_diagnostic_marker(name);
    static_cast<void>(ensure_real_dxgi());
    write_startup_diagnostic_marker("forwarded DXGI export returned");
}

HRESULT WINAPI xrfb_SetAppCompatStringPointer(
    const SIZE_T value,
    const char* const string
) {
    if (g_real_SetAppCompatStringPointer != nullptr) {
        using SetAppCompatStringPointerFn = HRESULT(WINAPI*)(
            SIZE_T,
            const char*
        );
        return reinterpret_cast<SetAppCompatStringPointerFn>(
            g_real_SetAppCompatStringPointer
        )(value, string);
    }
    deferred_appcompat_value.store(value, std::memory_order_relaxed);
    deferred_appcompat_string.store(string, std::memory_order_relaxed);
    deferred_appcompat_pending.store(true, std::memory_order_release);
    write_startup_diagnostic_marker("SetAppCompatStringPointer deferred");
    return S_OK;
}

HRESULT WINAPI xrfb_CreateDXGIFactory(
    REFIID interface_id,
    void** const factory
) {
    write_startup_diagnostic_marker("CreateDXGIFactory entered");
    if (!ensure_real_dxgi()) {
        return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    }
    return create_factory(
        real_create_factory,
        "CreateDXGIFactory",
        interface_id,
        factory
    );
}

HRESULT WINAPI xrfb_CreateDXGIFactory1(
    REFIID interface_id,
    void** const factory
) {
    write_startup_diagnostic_marker("CreateDXGIFactory1 entered");
    if (!ensure_real_dxgi()) {
        return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    }
    return create_factory(
        real_create_factory1,
        "CreateDXGIFactory1",
        interface_id,
        factory
    );
}

HRESULT WINAPI xrfb_CreateDXGIFactory2(
    const UINT flags,
    REFIID interface_id,
    void** const factory
) {
    write_startup_diagnostic_marker("CreateDXGIFactory2 entered");
    if (!ensure_real_dxgi() || real_create_factory2 == nullptr) {
        return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    }

    const auto function = reinterpret_cast<CreateFactory2Fn>(
        real_create_factory2
    );
    const auto result = function(flags, interface_id, factory);
    log_message(
        "CreateDXGIFactory2 flags=0x%X hr=0x%08X",
        flags,
        static_cast<unsigned>(result)
    );
    if (SUCCEEDED(result)) {
        wrap_factory(interface_id, factory);
    }
    return result;
}

}  // extern "C"

BOOL WINAPI DllMain(
    const HINSTANCE instance,
    const DWORD reason,
    LPVOID
) {
    if (reason == DLL_PROCESS_ATTACH) {
        proxy_module = instance;
#if XRFB_DIAGNOSTIC_SKIP_D3D12_IAT_PROBE
        write_startup_diagnostic_marker(
            "CheekyRender startup diagnostic v5 appcompat replay candidate"
        );
        write_startup_diagnostic_marker(
            "DLL_PROCESS_ATTACH entered; early D3D12 IAT probe disabled"
        );
#endif
        DisableThreadLibraryCalls(instance);
#if XRFB_DIAGNOSTIC_SKIP_D3D12_IAT_PROBE
        write_startup_diagnostic_marker("DLL_PROCESS_ATTACH completed");
#else
        static_cast<void>(install_d3d12_create_device_iat_probe());
#endif
    } else if (reason == DLL_PROCESS_DETACH) {
        xrfb::dlss::stop_nr_interop();
        xrfb::fh6::stop_time_control();
        xrfb::fh6::stop_weather_probe();
        xrfb::fh6::stop_car_lod_controller();
        xrfb::fh6::stop_driver_hook();
    }
    return TRUE;
}

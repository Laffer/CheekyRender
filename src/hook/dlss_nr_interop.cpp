#include "pipeline_capture.hpp"
#include "native_shadow_capture.hpp"
#include "dlss_nr_interop.hpp"
#include "afw_bridge.hpp"
#include "afr_fg_guides.hpp"
#include "fh6_native_history_trace.hpp"
#include "fh6_object_history_trace.hpp"
#include "fh6_object_history.hpp"
#include "fh6_packed_motion.hpp"

#include "xrfb/control_protocol.hpp"
#include "xrfb/dlss_sr_watchdog.hpp"
#include "xrfb/frame_transport_protocol.hpp"
#include "xrfb/runtime_settings.hpp"
#include "xrfb/foveated_region.hpp"

#include <Windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include "stereo_dlss_shader.hpp"
#include "peripheral_dlaa_shader.hpp"
#include <mutex>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <utility>

namespace xrfb::dlss {
namespace {

struct ID3D11Resource;

struct SlStructType {
    std::uint32_t data1{};
    std::uint16_t data2{};
    std::uint16_t data3{};
    std::uint8_t data4[8]{};
};

struct SlBaseStructure {
    SlBaseStructure* next{};
    SlStructType struct_type{};
    std::size_t struct_version{};
};

struct SlExtent {
    std::uint32_t top{};
    std::uint32_t left{};
    std::uint32_t width{};
    std::uint32_t height{};
};

enum class SlResourceType : char {
    texture_2d = 0,
};

struct SlResource : SlBaseStructure {
    SlResourceType type{SlResourceType::texture_2d};
    void* native{};
    void* memory{};
    void* view{};
    std::uint32_t state{0xFFFFFFFFU};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t native_format{};
    std::uint32_t mip_levels{};
    std::uint32_t array_layers{};
    std::uint64_t gpu_virtual_address{};
    std::uint32_t flags{};
    std::uint32_t usage{};
    std::uint32_t reserved{};
};

struct SlResourceTag : SlBaseStructure {
    SlResource* resource{};
    std::uint32_t type{};
    std::uint32_t lifecycle{};
    SlExtent extent{};
};

struct SlFloat2 {
    float x{};
    float y{};
};

struct SlFloat3 {
    float x{};
    float y{};
    float z{};
};

struct SlFloat4x4 {
    float values[16]{};
};

struct SlConstants : SlBaseStructure {
    SlFloat4x4 camera_view_to_clip{};
    SlFloat4x4 clip_to_camera_view{};
    SlFloat4x4 clip_to_lens_clip{};
    SlFloat4x4 clip_to_prev_clip{};
    SlFloat4x4 prev_clip_to_clip{};
    SlFloat2 jitter_offset{};
    SlFloat2 motion_vector_scale{};
    SlFloat2 camera_pinhole_offset{};
    SlFloat3 camera_position{};
    SlFloat3 camera_up{};
    SlFloat3 camera_right{};
    SlFloat3 camera_forward{};
    float camera_near{};
    float camera_far{};
    float camera_fov{};
    float camera_aspect_ratio{};
    float motion_vectors_invalid_value{};
    char depth_inverted{};
    char camera_motion_included{};
    char motion_vectors_3d{};
    char reset{};
    char orthographic_projection{};
    char motion_vectors_dilated{};
    char motion_vectors_jittered{};
    float minimum_relative_linear_depth_object_separation{};
};

struct SlDlssOptions : SlBaseStructure {
    std::uint32_t mode{};
    std::uint32_t output_width{};
    std::uint32_t output_height{};
    float sharpness{};
    float pre_exposure{};
    float exposure_scale{};
    char color_buffers_hdr{};
    char indicator_invert_axis_x{};
    char indicator_invert_axis_y{};
    std::uint32_t dlaa_preset{};
    std::uint32_t quality_preset{};
    std::uint32_t balanced_preset{};
    std::uint32_t performance_preset{};
    std::uint32_t ultra_performance_preset{};
    std::uint32_t ultra_quality_preset{};
    char use_auto_exposure{};
    char alpha_upscaling_enabled{};
};

struct SlViewportHandle : SlBaseStructure {
    std::uint32_t value{0xFFFFFFFFU};
};

// ABI-compatible subset of sl::FrameToken. The public Streamline contract
// exposes the numeric frame index through this virtual conversion operator.
struct SlFrameToken : SlBaseStructure {
    virtual operator std::uint32_t() const = 0;
};

constexpr SlStructType sl_resource_tag_type{
    0x4c6a5aad,
    0xb445,
    0x496c,
    {0x87, 0xff, 0x1a, 0xf3, 0x84, 0x5b, 0xe6, 0x53}
};
constexpr SlStructType sl_viewport_handle_type{
    0x171b6435,
    0x9b3c,
    0x4fc8,
    {0x99, 0x94, 0xfb, 0xe5, 0x25, 0x69, 0xaa, 0xa4}
};

constexpr std::uint32_t sl_tag_depth = 0U;
constexpr std::uint32_t sl_tag_motion_vectors = 1U;
constexpr std::uint32_t sl_tag_scaling_input = 3U;
constexpr std::uint32_t sl_tag_scaling_output = 4U;
constexpr std::uint32_t sl_tag_backbuffer = 53U;
constexpr std::size_t sl_tag_capacity = 73U;

using NgxResult = std::uint32_t;

struct NgxHandle;

// ABI-compatible subset of NVIDIA's NVSDK_NGX_Parameter interface. Keeping
// this declaration local avoids introducing an SDK/link dependency: the game
// owns every parameter object and CheekyRender only reads its public fields.
struct NgxParameters {
    virtual void Set(const char*, unsigned long long) = 0;
    virtual void Set(const char*, float) = 0;
    virtual void Set(const char*, double) = 0;
    virtual void Set(const char*, unsigned int) = 0;
    virtual void Set(const char*, int) = 0;
    virtual void Set(const char*, ID3D11Resource*) = 0;
    virtual void Set(const char*, ID3D12Resource*) = 0;
    virtual void Set(const char*, void*) = 0;
    virtual NgxResult Get(const char*, unsigned long long*) const = 0;
    virtual NgxResult Get(const char*, float*) const = 0;
    virtual NgxResult Get(const char*, double*) const = 0;
    virtual NgxResult Get(const char*, unsigned int*) const = 0;
    virtual NgxResult Get(const char*, int*) const = 0;
    virtual NgxResult Get(const char*, ID3D11Resource**) const = 0;
    virtual NgxResult Get(const char*, ID3D12Resource**) const = 0;
    virtual NgxResult Get(const char*, void**) const = 0;
    virtual void Reset() = 0;
};

using NgxProgressCallback = void (*)(float, bool&);
using NgxProgressCallbackC = void (*)(float, bool*);
using NgxCreateFeatureFn = NgxResult (*)(
    ID3D12GraphicsCommandList*,
    std::uint32_t,
    NgxParameters*,
    NgxHandle**
);
using NgxEvaluateFeatureFn = NgxResult (*)(
    ID3D12GraphicsCommandList*,
    const NgxHandle*,
    const NgxParameters*,
    NgxProgressCallback
);
using NgxEvaluateFeatureCFn = NgxResult (*)(
    ID3D12GraphicsCommandList*,
    const NgxHandle*,
    const NgxParameters*,
    NgxProgressCallbackC
);
using NgxReleaseFeatureFn = NgxResult (*)(NgxHandle*);
using NgxInitExtFn = NgxResult (*)(
    unsigned long long,
    const wchar_t*,
    ID3D12Device*,
    std::uint32_t,
    const NgxParameters*
);
using NgxAllocateParametersFn = NgxResult (*)(NgxParameters**);
using NgxDestroyParametersFn = NgxResult (*)(NgxParameters*);

using SlEvaluateFeatureFn = std::uint32_t (*)(
    std::uint32_t,
    const void*,
    const void* const*,
    std::uint32_t,
    void*
);
using SlSetTagFn = std::uint32_t (*)(
    const void*,
    const void*,
    std::uint32_t,
    void*
);
using SlSetTagForFrameFn = std::uint32_t (*)(
    const void*,
    const void*,
    const void*,
    std::uint32_t,
    void*
);
using SlSetConstantsFn = std::uint32_t (*)(
    const void*,
    const void*,
    const void*
);
using SlGetFeatureFunctionFn = std::uint32_t (*)(
    std::uint32_t,
    const char*,
    void**
);
using SlDlssSetOptionsFn = std::uint32_t (*)(
    const void*,
    const SlDlssOptions*
);
using SlSetD3DDeviceFn = std::uint32_t (*)(void*);
using SlGetNewFrameTokenFn = std::uint32_t (*)(
    void**,
    const std::uint32_t*
);
using SlPclSetMarkerFn = std::uint32_t (*)(std::uint32_t, const void*);

std::atomic<LogSink> active_log_sink{};
std::atomic<TraceSink> active_trace_sink{};
std::atomic<ControlSource> active_control_source{};
std::atomic<LocalVideoMemorySource> active_local_video_memory_source{};
std::atomic<bool> worker_started{};
std::atomic<HANDLE> stop_event{};

using GetProcAddressFn = FARPROC(WINAPI*)(HMODULE, LPCSTR);
std::atomic<GetProcAddressFn> real_get_proc_address{};
std::atomic<NgxCreateFeatureFn> real_ngx_create_feature{};
std::atomic<NgxCreateFeatureFn> real_ngx_core_create_feature{};
std::atomic<NgxEvaluateFeatureFn> real_ngx_evaluate_feature{};
std::atomic<NgxEvaluateFeatureCFn> real_ngx_evaluate_feature_c{};
std::atomic<NgxReleaseFeatureFn> real_ngx_release_feature{};
std::atomic<SlEvaluateFeatureFn> real_sl_evaluate_feature{};
std::atomic<SlSetTagFn> real_sl_set_tag{};
std::atomic<SlSetTagForFrameFn> real_sl_set_tag_for_frame{};
std::atomic<SlSetConstantsFn> real_sl_set_constants{};
std::atomic<SlGetFeatureFunctionFn> real_sl_get_feature_function{};
std::atomic<SlDlssSetOptionsFn> real_sl_dlss_set_options{};
std::atomic<SlSetD3DDeviceFn> real_sl_set_d3d_device{};
std::atomic<SlGetNewFrameTokenFn> real_sl_get_new_frame_token{};
std::atomic<SlPclSetMarkerFn> real_sl_pcl_set_marker{};

enum class CorrelationEventKind : std::uint32_t {
    camera_update_begin,
    camera_update_pose,
    camera_update_end,
    camera_driver,
    camera_shadow,
    token_new,
    sl_constants,
    sl_tag,
    sl_evaluate,
    sl_marker,
    queue_submit,
    frame_capture,
    present_enter,
    present_exit,
};

struct CorrelationEvent {
    std::uint64_t sequence{};
    std::uint64_t qpc{};
    std::uint64_t related_qpc{};
    std::uint64_t token_pointer{};
    std::uint64_t render_id{};
    std::uint64_t camera_sequence{};
    std::uint64_t object0{};
    std::uint64_t object1{};
    std::uint64_t count{};
    std::uint64_t fingerprint{};
    std::uint32_t thread_id{};
    CorrelationEventKind kind{};
    std::uint32_t token_index{};
    std::uint32_t token_valid{};
    std::uint32_t view{};
    std::uint32_t viewport{0xFFFFFFFFU};
    std::uint32_t feature_or_marker{0xFFFFFFFFU};
    std::uint32_t backbuffer_index{0xFFFFFFFFU};
    std::uint32_t flags{};
    std::uint32_t aux0{};
    std::uint32_t aux1{};
    std::uint32_t result{};
    float value0{};
    float value1{};
    float value2{};
    float value3{};
};

struct CorrelationSlot {
    std::atomic<bool> ready{};
    CorrelationEvent event{};
};

constexpr std::size_t correlation_event_capacity = 16384U;
std::array<CorrelationSlot, correlation_event_capacity> correlation_events{};
std::atomic<std::uint64_t> correlation_write_position{};
std::atomic<std::uint64_t> correlation_read_position{};
std::atomic<std::uint64_t> correlation_dropped_events{};
std::atomic<bool> correlation_enabled{};

struct CommandListTokenRecord {
    ID3D12CommandList* command_list{};
    std::uint64_t token_pointer{};
    std::uint32_t token_index{};
    bool token_valid{};
    bool pending_submission{};
};

constexpr std::size_t correlation_command_list_capacity = 512U;
SRWLOCK correlation_command_list_lock = SRWLOCK_INIT;
std::array<CommandListTokenRecord, correlation_command_list_capacity>
    correlation_command_lists{};
std::size_t correlation_command_list_count{};
std::size_t correlation_command_list_replacement{};

struct TokenCameraIdentityRecord {
    std::uint64_t token_pointer{};
    std::uint64_t render_id{};
    std::uint64_t camera_sequence{};
    std::uint32_t token_index{};
    std::uint32_t view{};
    std::uint32_t flags{};
    std::array<float, 16> head_view{};
    bool head_view_valid{};
    bool token_valid{};
    bool present{};
};

constexpr std::size_t token_camera_identity_capacity = 128U;
SRWLOCK token_camera_identity_lock = SRWLOCK_INIT;
TokenCameraIdentityRecord latest_driver_camera_identity{};
std::array<TokenCameraIdentityRecord, token_camera_identity_capacity>
    token_camera_identities{};
std::size_t token_camera_identity_replacement{};
std::atomic<bool> sl_dlss_options_logged{};
SRWLOCK sl_dlss_options_lock = SRWLOCK_INIT;
SlViewportHandle captured_dlss_viewport{};
SlDlssOptions captured_dlss_options{};
bool has_captured_dlss_options{};
std::atomic<std::uint32_t> applied_dlss_sr_preset{~std::uint32_t{0}};
std::atomic<std::uint32_t> applied_dlss_sr_output_width{};
std::atomic<std::uint32_t> applied_dlss_sr_output_height{};
std::atomic<std::uint32_t> captured_dlss_creation_flags{};
std::atomic<bool> captured_dlss_creation_flags_valid{};
std::atomic<bool> dlss_creation_flags_logged{};
std::atomic<bool> dlss_creation_flags_wait_logged{};
std::atomic<HMODULE> nr_runtime_module{};
std::atomic<HMODULE> nr_proxy_module{};
std::atomic<NgxInitExtFn> nr_init_ext{};
std::atomic<NgxAllocateParametersFn> nr_allocate_parameters{};
std::atomic<NgxDestroyParametersFn> nr_destroy_parameters{};
std::atomic<NgxCreateFeatureFn> nr_create_feature{};
std::atomic<NgxEvaluateFeatureFn> nr_evaluate_feature{};
std::atomic<NgxReleaseFeatureFn> nr_release_feature{};
std::atomic<DWORD> nr_runtime_state{};
std::atomic<DWORD> nr_feature_state{};
NgxParameters* nr_feature_parameters{};
NgxHandle* nr_feature_handle{};

struct NeuralGpuResources {
    ID3D12Resource* original_output{};
    ID3D12Resource* color_proxy{};
    ID3D12Resource* neural_output{};
    ID3D12DescriptorHeap* descriptors{};
    ID3D12RootSignature* root_signature{};
    ID3D12PipelineState* encode_pipeline{};
    ID3D12PipelineState* decode_pipeline{};
    ID3D12Resource* game_output{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t descriptor_size{};
};

NeuralGpuResources nr_gpu{};
std::atomic<DWORD> nr_gpu_state{};
std::atomic<DWORD> nr_evaluation_state{};
std::atomic<std::uint64_t> nr_evaluation_count{};
std::atomic<std::uint64_t> nr_candidate_frame_count{};
std::atomic<std::uint64_t> nr_reset_generation{~std::uint64_t{0}};
std::atomic<std::uint64_t> nr_live_settings_signature{~std::uint64_t{0}};
std::atomic<bool> nr_was_enabled{};
std::atomic<std::uint32_t> dlss_gpu_microseconds{};
std::atomic<std::uint32_t> dlss_nr_gpu_microseconds{};
std::atomic<std::uint32_t> dlss_sr_total_gpu_microseconds{};
std::atomic<std::uint32_t> dlss_sr_setup_gpu_microseconds{};
std::atomic<std::uint32_t> dlss_sr_composite_gpu_microseconds{};
std::atomic<std::uint64_t> dlss_sr_gpu_sample_count{}, dlss_sr_gpu_sample_tick_ms{};
std::atomic<std::uint64_t> dlss_sr_gpu_dropped_samples{};

struct FoveatedDlssGpuResources {
    ID3D12Resource* dlss_output{};
    ID3D12DescriptorHeap* descriptors{};
    ID3D12RootSignature* root_signature{};
    ID3D12PipelineState* bilinear_pipeline{};
    ID3D12PipelineState* composite_pipeline{};
    std::uint32_t output_width{};
    std::uint32_t output_height{};
    DXGI_FORMAT output_format{DXGI_FORMAT_UNKNOWN};
    std::uint32_t descriptor_size{};
};

FoveatedDlssGpuResources sr_gpu{};
std::atomic<DWORD> sr_gpu_state{};
constexpr std::uint32_t sr_descriptors_per_set = 3U;
constexpr std::uint32_t sr_descriptor_set_count = 256U;
std::atomic<std::uint32_t> sr_next_descriptor_set{};

struct PeripheralDlaaGpuResources {
    struct Slot {
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 4U> textures;
        Microsoft::WRL::ComPtr<ID3D12Fence> fence, wait_fence;
        std::uint64_t signal{}, ready{}, wait_value{};
        ID3D12CommandList* recorded_on{};
        std::uint32_t width{}, height{};
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    };
    struct History {
        bool valid{};
        std::uint32_t token{};
        std::uint64_t render{}, signature{};
    };
    std::recursive_mutex mutex;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> descriptors;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_signature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    std::array<Slot, 8U> slots;
    std::array<History, 3U> eyes;
    Slot* previous{};
    std::uint32_t descriptor_size{};
    bool fatal{}, failure_logged{}, active_logged{};
};
PeripheralDlaaGpuResources peripheral_dlaa_gpu{};
thread_local bool peripheral_dlaa_evaluating{};
thread_local bool stereo_dlss_evaluating{};
// Streamline already supplies the prepared DLSS tags. Its nested NGX call
// must not crop those resources a second time.
thread_local bool streamline_dlss_evaluating{};
std::atomic<std::uint32_t> last_sr_width_bits{};
std::atomic<std::uint32_t> last_sr_height_bits{};
std::atomic<std::uint32_t> last_sr_roundness_bits{};
std::atomic<bool> last_sr_enabled{};
std::atomic<bool> last_sl_sr_motion_packed{};
std::atomic<bool> sr_active_logged{};
std::atomic<std::uint32_t> sr_input_width{};
std::atomic<std::uint32_t> sr_input_height{};
std::atomic<std::uint32_t> sr_output_width{};
std::atomic<std::uint32_t> sr_output_height{};
std::atomic<std::uint32_t> sr_region_input_width{};
std::atomic<std::uint32_t> sr_region_input_height{};
std::atomic<std::uint32_t> sr_region_output_width{};
std::atomic<std::uint32_t> sr_region_output_height{};
std::atomic<std::uint32_t> sr_covered_percentage_bits{};
std::atomic<bool> sr_tag_submit_failure_logged{};

struct FoveatedDlssEvaluation {
    bool active{};
    ID3D12Resource* original_motion{};
    ID3D12Resource* original_output{};
    ID3D12Resource* composite_color{};
    std::uint32_t render_width{};
    std::uint32_t render_height{};
    std::uint32_t output_width{};
    std::uint32_t output_height{};
    std::uint32_t color_x{};
    std::uint32_t color_y{};
    std::uint32_t composite_color_x{};
    std::uint32_t composite_color_y{};
    std::uint32_t composite_width{};
    std::uint32_t composite_height{};
    std::uint32_t depth_x{};
    std::uint32_t depth_y{};
    std::uint32_t motion_x{};
    std::uint32_t motion_y{};
    std::uint32_t output_x{};
    std::uint32_t output_y{};
    std::uint32_t reset{};
    std::uint32_t input_base_x{};
    std::uint32_t input_base_y{};
    std::uint32_t input_width{};
    std::uint32_t input_height{};
    std::uint32_t output_base_x{};
    std::uint32_t output_base_y{};
    std::uint32_t output_rect_width{};
    std::uint32_t output_rect_height{};
    float width{};
    float height{};
    float height_offset{};
    float roundness{};
    float feather{};
    std::uint64_t descriptor_offset{};
};

struct SlFoveatedDlssEvaluation {
    ID3D12Resource* peripheral_output{};
    bool active{};
    bool constants_overridden{};
    bool shared_viewport_overridden{};
    FoveatedDlssEvaluation gpu{};
    SlConstants original_constants{};
    SlResource output_resource{};
    SlViewportHandle viewport{};
    std::array<SlResource, 4U> resources{};
    std::array<SlResourceTag, 4U> tags{};
    std::array<SlResource, 4U> original_resources{};
    std::array<SlResourceTag, 4U> original_tags{};
};

struct DlssSrTimingContext {
    std::uint32_t input_width{};
    std::uint32_t input_height{};
    std::uint32_t output_width{};
    std::uint32_t output_height{};
    std::uint32_t region_input_width{};
    std::uint32_t region_input_height{};
    std::uint32_t region_output_width{};
    std::uint32_t region_output_height{};
    std::uint32_t preset{};
    std::uint32_t width_bits{};
    std::uint32_t height_bits{};
    std::uint32_t roundness_bits{};
};

constexpr std::uint32_t gpu_timing_slot_count = 64U;
// Existing SR timestamps are [0..5]; [6] is an optional FG guide-conversion
// completion marker, inserted on the SAME native-SR command list.
constexpr std::uint32_t gpu_timestamps_per_slot = 7U;

struct GpuTimingRecord {
    ID3D12CommandList* command_list{};
    std::uint64_t fence_value{};
    std::uint64_t sr_recovery_generation{};
    DlssSrTimingContext sr_context{};
    std::uint8_t state{};  // 0 free, 1 recorded, 2 submitted
    bool foveated_sr{};
    bool nr_evaluated{};
    bool fg_guide_marker{}, fg_input_diag_sampled{}, fg_input_clock_valid{};
    std::uint64_t fg_render_id{}, fg_input_calibration_gpu{}, fg_input_calibration_qpc{};
};

struct GpuTimingRuntime {
    ID3D12QueryHeap* query_heap{};
    ID3D12Resource* readback{};
    ID3D12Fence* fence{};
    std::uint64_t* mapped_timestamps{};
    ID3D12CommandQueue* queue{};
    std::uint64_t timestamp_frequency{};
    std::uint64_t next_fence_value{};
    std::uint32_t next_slot{};
    std::array<GpuTimingRecord, gpu_timing_slot_count> records{};
};

SRWLOCK gpu_timing_lock = SRWLOCK_INIT;
GpuTimingRuntime gpu_timing{};
std::atomic<DWORD> gpu_timing_state{};

struct DlssSrWatchdogTrigger {
    DlssSrWatchdogObservation observation{};
    DlssSrTimingContext context{};
    std::uint32_t recovery_count{};
};

SRWLOCK sr_watchdog_lock = SRWLOCK_INIT;
DlssSrWatchdog sr_watchdog{};
DlssSrWatchdogTrigger sr_watchdog_trigger{};
// 0 idle, 1 force one full-size frame, 2 re-arm the crop on the next frame.
std::atomic<DWORD> sr_watchdog_recovery_phase{};
std::atomic<std::uint32_t> sr_watchdog_recovery_count{};
std::atomic<std::uint64_t> sr_watchdog_last_hit_unix_seconds{};
std::atomic<std::uint32_t> sr_watchdog_crop_attempts{};
std::atomic<std::uint64_t> sr_watchdog_recovery_generation{};
std::atomic<std::uint64_t> sr_watchdog_post_report_generation{};
std::atomic<bool> sr_watchdog_post_report_ready{};
std::atomic<std::uint32_t> sr_watchdog_post_sample_us{};
std::atomic<std::uint32_t> sr_watchdog_post_smoothed_us{};
std::atomic<std::uint32_t> sr_watchdog_post_baseline_us{};

using GetModuleFileNameWFn = DWORD(WINAPI*)(HMODULE, LPWSTR, DWORD);
std::atomic<GetModuleFileNameWFn> real_nr_get_module_file_name{};

std::atomic<std::uint64_t> ngx_evaluation_count{};
std::atomic<std::uint64_t> streamline_evaluation_count{};

struct FeatureRecord {
    const NgxHandle* handle{};
    std::uint32_t feature_id{};
    std::uint32_t creation_flags{};
    bool motion_packed{};
};

constexpr std::size_t maximum_feature_records = 64U;
SRWLOCK feature_lock = SRWLOCK_INIT;
std::array<FeatureRecord, maximum_feature_records> feature_records{};

struct PatchedSlot {
    void** slot{};
    void* original{};
};

constexpr std::size_t maximum_patched_slots = 256U;
SRWLOCK patch_lock = SRWLOCK_INIT;
std::array<PatchedSlot, maximum_patched_slots> patched_slots{};
std::size_t patched_slot_count{};

struct ResourceSnapshot {
    ID3D12Resource* resource{};
    std::uint64_t width{};
    std::uint32_t height{};
    std::uint32_t format{};
};

struct ContractSnapshot {
    std::uint32_t feature_id{};
    std::uint32_t render_width{};
    std::uint32_t render_height{};
    std::uint32_t output_width{};
    std::uint32_t output_height{};
    std::uint32_t subrect_width{};
    std::uint32_t subrect_height{};
    std::uint32_t color_x{};
    std::uint32_t color_y{};
    std::uint32_t depth_x{};
    std::uint32_t depth_y{};
    std::uint32_t motion_x{};
    std::uint32_t motion_y{};
    std::uint32_t output_x{};
    std::uint32_t output_y{};
    ResourceSnapshot color{};
    ResourceSnapshot output{};
    ResourceSnapshot motion{};
    ResourceSnapshot depth{};
};

SRWLOCK contract_lock = SRWLOCK_INIT;
ContractSnapshot last_contract{};
bool has_last_contract{};

struct SlTagSnapshot {
    bool present{};
    ResourceSnapshot resource{};
    std::uint32_t state{};
    SlExtent extent{};
};

struct SlContractSnapshot {
    std::uint32_t feature{};
    SlTagSnapshot color{};
    SlTagSnapshot depth{};
    SlTagSnapshot motion{};
    SlTagSnapshot output{};
};

SRWLOCK sl_tag_lock = SRWLOCK_INIT;
std::array<SlTagSnapshot, sl_tag_capacity> latest_sl_tags{};
SlContractSnapshot last_sl_contract{};
bool has_last_sl_contract{};

struct SlCachedTag {
    bool present{};
    SlResource resource{};
    SlResourceTag tag{};
};

std::array<SlCachedTag, sl_tag_capacity> cached_sl_tags{};
SlViewportHandle cached_sl_viewport{};
bool has_cached_sl_viewport{};

struct SlConstantSnapshot {
    SlFloat2 jitter{};
    SlFloat2 motion_vector_scale{};
    char depth_inverted{};
    char camera_motion_included{};
    char motion_vectors_3d{};
    char motion_vectors_dilated{};
    char motion_vectors_jittered{};
    char reset{};
};

SlConstantSnapshot latest_sl_constants{};
SlConstantSnapshot last_logged_sl_constants{};
SlConstants latest_sl_constants_full{};
bool has_sl_constants{};
bool has_sl_constants_full{};
bool has_logged_sl_constants{};

struct AfwFrameContract {
    FrameTokenIdentity token{};
    fh6::view_history::GuideOwnership ownership{};
    std::uint32_t viewport{};
    SlConstants constants{};
    SlTagSnapshot depth{}, motion{}, color{};
    SlViewportHandle viewport_handle{};
    std::array<SlCachedTag, sl_tag_capacity> tags{};
    bool has_constants{}, has_tags{};
};
SRWLOCK afw_contract_lock = SRWLOCK_INIT;
std::array<AfwFrameContract, 16U> afw_contracts{};

void remember_afw_contract(const void* frame, const void* viewport,
                           const void* constants, const void* tags,
                           std::uint32_t count) noexcept;
void capture_afw_contract(ID3D12GraphicsCommandList* commands,
                          const void* frame, std::uint32_t viewport,
                          int timing_slot) noexcept;
bool read_stereo_dlss_contract(const void* frame, std::uint32_t viewport,
                              AfwFrameContract& contract) noexcept;
bool stereo_dlss_requested() noexcept;
bool evaluate_stereo_dlss(ID3D12GraphicsCommandList* commands, const void* frame,
                         const AfwFrameContract& contract,
                         SlFoveatedDlssEvaluation& foveated,
                         std::uint32_t& result) noexcept;
void invalidate_stereo_dlss_history() noexcept;
void prepare_stereo_dlss_submission(ID3D12CommandQueue* queue, UINT count,
                                   ID3D12CommandList* const* commands) noexcept;
void notify_stereo_dlss_submission(ID3D12CommandQueue* queue, UINT count,
                                  ID3D12CommandList* const* commands) noexcept;
void transition_resource(ID3D12GraphicsCommandList*, ID3D12Resource*,
                         D3D12_RESOURCE_STATES, D3D12_RESOURCE_STATES) noexcept;

void initialize_neural_runtime(
    ID3D12Device* device
) noexcept;
void create_neural_feature(
    ID3D12GraphicsCommandList* command_list
) noexcept;
void evaluate_neural_feature(
    ID3D12GraphicsCommandList* command_list
) noexcept;
void refresh_dlss_options_if_needed() noexcept;
[[nodiscard]] bool begin_sr_watchdog_recovery_if_requested() noexcept;
void finish_sr_watchdog_crop_attempt(bool active) noexcept;
void emit_sr_watchdog_post_recovery_report_if_ready() noexcept;
void clear_foveated_dlss_telemetry(const char* reason) noexcept;
[[nodiscard]] bool prepare_foveated_dlss(
    ID3D12GraphicsCommandList* command_list,
    const NgxHandle* handle,
    const NgxParameters* parameters,
    FoveatedDlssEvaluation& evaluation
) noexcept;
void finish_foveated_dlss(
    ID3D12GraphicsCommandList* command_list,
    const NgxParameters* parameters,
    const FoveatedDlssEvaluation& evaluation,
    NgxResult result
) noexcept;
[[nodiscard]] bool prepare_foveated_dlss_sl(
    ID3D12GraphicsCommandList* command_list,
    const void* frame,
    SlFoveatedDlssEvaluation& evaluation,
    const AfwFrameContract* stereo_contract = nullptr
) noexcept;
void finish_foveated_dlss_sl(
    ID3D12GraphicsCommandList* command_list,
    SlFoveatedDlssEvaluation& evaluation,
    std::uint32_t result
) noexcept;
void restore_foveated_dlss_viewport(
    ID3D12GraphicsCommandList* command_list,
    const void* frame,
    SlFoveatedDlssEvaluation& evaluation
) noexcept;

void emit_message(const char* const format, va_list arguments) noexcept {
    const auto sink = active_log_sink.load(std::memory_order_acquire);
    if (sink == nullptr) {
        return;
    }
    std::array<char, 1024> message{};
    _vsnprintf_s(
        message.data(),
        message.size(),
        _TRUNCATE,
        format,
        arguments
    );
    sink(message.data());
}

void emit(const char* const format, ...) noexcept {
    if (!performance_diagnostics_enabled()) return;
    va_list arguments;
    va_start(arguments, format);
    emit_message(format, arguments);
    va_end(arguments);
}

void emit_essential(const char* const format, ...) noexcept {
    va_list arguments;
    va_start(arguments, format);
    emit_message(format, arguments);
    va_end(arguments);
}

struct ConstantsResultLog {
    // 0: no failure, 1: failure reported, 2: subsequent success reported.
    std::atomic<unsigned> stage{};
};

ConstantsResultLog cropped_constants_log;
ConstantsResultLog restored_constants_log;

// At most two messages per operation for the lifetime of the game process.
// Only an actual successful call can report recovery; skipped calls cannot.
void report_constants_result(
    ConstantsResultLog& state,
    const char* const operation,
    const std::uint32_t result
) noexcept {
    auto expected = result != 0U ? 0U : 1U;
    if (state.stage.load(std::memory_order_relaxed) != expected ||
        !state.stage.compare_exchange_strong(
            expected,
            result != 0U ? 1U : 2U,
            std::memory_order_relaxed
        )) {
        return;
    }
    if (result != 0U) {
        emit_essential(
            "foveated DLSS-SR %s failed result=0x%08X "
            "(further failures suppressed for this game session)",
            operation,
            result
        );
    } else {
        emit(
            "foveated DLSS-SR %s first successful call after failure "
            "(further reports suppressed for this game session)",
            operation
        );
    }
}

[[nodiscard]] ControlBlockV1* control_block() noexcept {
    const auto source = active_control_source.load(std::memory_order_acquire);
    return source == nullptr ? nullptr : source();
}

[[nodiscard]] std::uint64_t correlation_qpc() noexcept {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return value.QuadPart < 0
        ? 0U
        : static_cast<std::uint64_t>(value.QuadPart);
}

struct SlFrameIdentity {
    std::uint64_t pointer{};
    std::uint32_t index{};
    bool valid{};
};

// Numeric values from Streamline's sl_pcl.h PCLMarker enum.
namespace sl_pcl_marker {
constexpr std::uint32_t simulation_start = 0U;
constexpr std::uint32_t simulation_end = 1U;
constexpr std::uint32_t present_start = 4U;
constexpr std::uint32_t present_end = 5U;
}  // namespace sl_pcl_marker

// Rendering ownership, independent of the optional correlation event stream.
thread_local FrameTokenIdentity simulation_frame_token{};
thread_local FrameTokenIdentity present_frame_token{};
std::atomic<bool> token_camera_authority_active{};

[[nodiscard]] SlFrameIdentity frame_identity(const void* const frame) noexcept {
    SlFrameIdentity identity{};
    identity.pointer = static_cast<std::uint64_t>(
        reinterpret_cast<std::uintptr_t>(frame)
    );
    if (frame == nullptr) {
        return identity;
    }
#if defined(_MSC_VER)
    __try {
        identity.index = static_cast<std::uint32_t>(
            *static_cast<const SlFrameToken*>(frame)
        );
        identity.valid = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        identity.valid = false;
    }
#else
    identity.index = static_cast<std::uint32_t>(
        *static_cast<const SlFrameToken*>(frame)
    );
    identity.valid = true;
#endif
    return identity;
}

void update_latest_driver_camera_identity(
    const std::uint32_t view,
    const std::uint64_t render_id,
    const std::uint64_t camera_sequence,
    const std::uint32_t flags
) noexcept {
    AcquireSRWLockExclusive(&token_camera_identity_lock);
    latest_driver_camera_identity.view = view;
    latest_driver_camera_identity.render_id = render_id;
    latest_driver_camera_identity.camera_sequence = camera_sequence;
    latest_driver_camera_identity.flags = flags;
    latest_driver_camera_identity.present = true;
    ReleaseSRWLockExclusive(&token_camera_identity_lock);
}

void remember_token_camera_identity(const void* const frame) noexcept {
    // Once cameras carry simulation tokens, never manufacture an association
    // from the latest camera: simulation may already be one frame ahead.
    if (token_camera_authority_active.load(std::memory_order_acquire)) {
        return;
    }
    const auto token = frame_identity(frame);
    if (!token.valid) {
        return;
    }

    AcquireSRWLockExclusive(&token_camera_identity_lock);
    if (token_camera_authority_active.load(std::memory_order_acquire) ||
        !latest_driver_camera_identity.present) {
        ReleaseSRWLockExclusive(&token_camera_identity_lock);
        return;
    }
    std::size_t destination = token_camera_identities.size();
    for (std::size_t index{}; index < token_camera_identities.size(); ++index) {
        const auto& candidate = token_camera_identities[index];
        if (candidate.present && candidate.token_pointer == token.pointer &&
            candidate.token_index == token.index) {
            destination = index;
            break;
        }
        if (destination == token_camera_identities.size() &&
            !candidate.present) {
            destination = index;
        }
    }
    if (destination == token_camera_identities.size()) {
        destination = token_camera_identity_replacement++ %
            token_camera_identities.size();
    }
    auto record = latest_driver_camera_identity;
    record.token_pointer = token.pointer;
    record.token_index = token.index;
    record.token_valid = true;
    record.present = true;
    token_camera_identities[destination] = record;
    ReleaseSRWLockExclusive(&token_camera_identity_lock);
}

[[nodiscard]] TokenCameraIdentityRecord token_camera_identity(
    const void* const frame
) noexcept {
    TokenCameraIdentityRecord result{};
    const auto token = frame_identity(frame);
    if (!token.valid) {
        return result;
    }
    AcquireSRWLockShared(&token_camera_identity_lock);
    for (const auto& candidate : token_camera_identities) {
        if (candidate.present && candidate.token_valid &&
            candidate.token_pointer == token.pointer &&
            candidate.token_index == token.index) {
            result = candidate;
            break;
        }
    }
    ReleaseSRWLockShared(&token_camera_identity_lock);
    return result;
}

[[nodiscard]] std::uint32_t viewport_value(const void* viewport) noexcept;
[[nodiscard]] fh6::view_history::Identity native_camera_identity(
    const FrameTokenIdentity token
) noexcept {
    fh6::view_history::Identity result{};
    result.token = token;
    if (!token.valid) return result;
    AcquireSRWLockShared(&token_camera_identity_lock);
    for (const auto& candidate : token_camera_identities) {
        if (candidate.present && candidate.token_valid &&
            candidate.token_pointer == token.pointer && candidate.token_index == token.index) {
            result.render_id = candidate.render_id;
            result.camera_sequence = candidate.camera_sequence;
            result.eye = candidate.view;
            result.flags = candidate.flags;
            result.found = true;
            break;
        }
    }
    ReleaseSRWLockShared(&token_camera_identity_lock);
    return result;
}
[[nodiscard]] fh6::view_history::Identity native_camera_frame(const void* frame) noexcept {
    const auto token = frame_identity(frame);
    return native_camera_identity({token.pointer, token.index, token.valid});
}
[[nodiscard]] fh6::view_history::Request native_history_request() noexcept {
    const auto* shared = control_block();
    ControlBlockV1 settings{};
    fh6::view_history::Request request{};
    if (!shared || !try_read_control_snapshot(*shared, settings)) return request;
    request.settings_generation = settings.settings_generation;
    request.adapter_generation = settings.adapter_generation;
    request.stereo_jitter = is_alternating_stereo(settings.render_mode) &&
        settings.runtime_state == static_cast<std::uint32_t>(RuntimeState::rendering) &&
        settings.game_state == static_cast<std::uint32_t>(GameState::driving);
    request.enabled = request.stereo_jitter &&
        (settings.render_mode == static_cast<std::uint32_t>(RenderMode::alternate_frame_warping) ||
         settings.render_mode == static_cast<std::uint32_t>(RenderMode::alternate_stereo_v2) ||
         settings.render_mode == static_cast<std::uint32_t>(RenderMode::alternate_stereo_dlss_fg));
    return request;
}
#if XRFB_NATIVE_HISTORY_TRACE
[[nodiscard]] bool native_trace_requested() noexcept { return native_history_request().enabled; }
void native_trace_tags(const void* frame, bool explicit_frame, const void* viewport,
                       const void* tags, std::uint32_t count, const void* command) noexcept {
    if (!fh6::native_trace::recording()) return;
    const auto identity = explicit_frame ? native_camera_frame(frame) : fh6::native_trace::Identity{};
    const auto* resources = static_cast<const SlResourceTag*>(tags);
    for (std::uint32_t i{}; resources && i < (std::min)(count, static_cast<std::uint32_t>(sl_tag_capacity)); ++i) {
        const auto& tag = resources[i];
        if (tag.type != sl_tag_depth && tag.type != sl_tag_motion_vectors &&
            tag.type != sl_tag_scaling_input && tag.type != sl_tag_scaling_output && tag.type != sl_tag_backbuffer) continue;
        fh6::native_trace::resource(identity, explicit_frame, viewport_value(viewport), tag.type,
            tag.resource ? tag.resource->native : nullptr, command);
    }
}
#endif

struct PeripheralDlaaFrameIdentity {
    std::uint64_t render_id{};
    std::uint32_t eye_index{};
    bool stereo{};
    bool token_correlated{};
};

[[nodiscard]] PeripheralDlaaFrameIdentity peripheral_dlaa_frame_identity(
    const void* const frame
) noexcept {
    PeripheralDlaaFrameIdentity result{};
    const auto camera = token_camera_identity(frame);
    const auto stereo_flag = static_cast<std::uint32_t>(
        FrameCameraFlags::stereo
    );
    if (camera.present && (camera.flags & stereo_flag) != 0U &&
        (camera.view == static_cast<std::uint32_t>(FrameEye::left) ||
         camera.view == static_cast<std::uint32_t>(FrameEye::right))) {
        result.render_id = camera.render_id;
        result.eye_index = camera.view ==
                static_cast<std::uint32_t>(FrameEye::right)
            ? 1U
            : 0U;
        result.stereo = true;
        result.token_correlated = true;
        return result;
    }

    if (token_camera_authority_active.load(std::memory_order_acquire)) {
        result.render_id = camera.render_id;
        result.token_correlated = camera.present;
        return result;
    }

    const auto* const shared = control_block();
    ControlBlockV1 snapshot{};
    if (shared != nullptr && try_read_control_snapshot(*shared, snapshot) &&
        is_alternating_stereo(snapshot.render_mode) &&
        snapshot.game_state == static_cast<std::uint32_t>(
            GameState::driving
        )) {
        result.render_id = snapshot.produced_render_id;
        result.eye_index = snapshot.next_eye == static_cast<std::uint32_t>(
                Eye::right
            )
            ? 1U
            : 0U;
        result.stereo = true;
    }
    return result;
}

void invalidate_peripheral_dlaa_history() noexcept {
    std::lock_guard lock{peripheral_dlaa_gpu.mutex};
    for (auto& eye : peripheral_dlaa_gpu.eyes) eye.valid = false;
}

[[nodiscard]] std::uint32_t viewport_value(
    const void* const viewport
) noexcept {
    return viewport == nullptr
        ? 0xFFFFFFFFU
        : static_cast<const SlViewportHandle*>(viewport)->value;
}

[[nodiscard]] bool same_sl_struct_type(
    const SlStructType& left,
    const SlStructType& right
) noexcept {
    return std::memcmp(&left, &right, sizeof(left)) == 0;
}

[[nodiscard]] std::uint32_t evaluation_viewport(
    const void* const* const inputs,
    const std::uint32_t input_count
) noexcept {
    for (std::uint32_t index{}; inputs != nullptr && index < input_count;
         ++index) {
        const auto* const structure = static_cast<const SlBaseStructure*>(
            inputs[index]
        );
        if (structure != nullptr && same_sl_struct_type(
                structure->struct_type,
                sl_viewport_handle_type
            )) {
            return static_cast<const SlViewportHandle*>(inputs[index])->value;
        }
    }
    return 0xFFFFFFFFU;
}

[[nodiscard]] std::uint64_t fnv1a64(
    const void* const data,
    const std::size_t bytes
) noexcept {
    constexpr std::uint64_t offset = 14695981039346656037ULL;
    constexpr std::uint64_t prime = 1099511628211ULL;
    auto hash = offset;
    const auto* current = static_cast<const unsigned char*>(data);
    for (std::size_t index{}; index < bytes; ++index) {
        hash ^= current[index];
        hash *= prime;
    }
    return hash;
}

void enqueue_correlation_event(CorrelationEvent event) noexcept {
    if (!correlation_enabled.load(std::memory_order_acquire)) {
        return;
    }
    auto write = correlation_write_position.load(std::memory_order_relaxed);
    for (;;) {
        const auto read = correlation_read_position.load(
            std::memory_order_acquire
        );
        if (write - read >= correlation_event_capacity) {
            correlation_dropped_events.fetch_add(1U, std::memory_order_relaxed);
            return;
        }
        if (correlation_write_position.compare_exchange_weak(
                write,
                write + 1U,
                std::memory_order_acq_rel,
                std::memory_order_relaxed
            )) {
            break;
        }
    }
    event.sequence = write + 1U;
    event.qpc = correlation_qpc();
    event.thread_id = GetCurrentThreadId();
    auto& slot = correlation_events[
        static_cast<std::size_t>(write % correlation_event_capacity)
    ];
    slot.event = event;
    slot.ready.store(true, std::memory_order_release);
}

[[nodiscard]] const char* correlation_event_name(
    const CorrelationEventKind kind
) noexcept {
    switch (kind) {
    case CorrelationEventKind::camera_update_begin:
        return "camera_update_begin";
    case CorrelationEventKind::camera_update_pose:
        return "camera_update_pose";
    case CorrelationEventKind::camera_update_end:
        return "camera_update_end";
    case CorrelationEventKind::camera_driver:
        return "camera_driver";
    case CorrelationEventKind::camera_shadow:
        return "camera_shadow";
    case CorrelationEventKind::token_new:
        return "token_new";
    case CorrelationEventKind::sl_constants:
        return "sl_constants";
    case CorrelationEventKind::sl_tag:
        return "sl_tag";
    case CorrelationEventKind::sl_evaluate:
        return "sl_evaluate";
    case CorrelationEventKind::sl_marker:
        return "sl_marker";
    case CorrelationEventKind::queue_submit:
        return "queue_submit";
    case CorrelationEventKind::frame_capture:
        return "frame_capture";
    case CorrelationEventKind::present_enter:
        return "present_enter";
    case CorrelationEventKind::present_exit:
        return "present_exit";
    }
    return "unknown";
}

void write_correlation_preamble() noexcept {
    const auto sink = active_trace_sink.load(std::memory_order_acquire);
    if (sink == nullptr) {
        return;
    }
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    std::array<char, 1024> preamble{};
    const auto length = _snprintf_s(
        preamble.data(),
        preamble.size(),
        _TRUNCATE,
        "# frame-correlation session pid=%lu qpcFrequency=%lld\r\n"
        "sequence,qpc,thread,type,tokenValid,tokenIndex,tokenPointer,"
        "renderId,cameraSequence,view,viewport,featureOrMarker,object0,"
        "object1,count,backbufferIndex,flags,aux0,aux1,result,fingerprint,"
        "relatedQpc,value0,value1,value2,value3\r\n",
        GetCurrentProcessId(),
        static_cast<long long>(frequency.QuadPart)
    );
    if (length > 0) {
        sink(preamble.data(), static_cast<std::size_t>(length));
    }
}

void drain_correlation_events() noexcept {
    const auto sink = active_trace_sink.load(std::memory_order_acquire);
    if (sink == nullptr) {
        return;
    }
    std::array<char, 128U * 1024U> output{};
    std::size_t used{};
    const auto flush = [&]() noexcept {
        if (used != 0U) {
            sink(output.data(), used);
            used = 0U;
        }
    };
    for (;;) {
        const auto read = correlation_read_position.load(
            std::memory_order_relaxed
        );
        if (read >= correlation_write_position.load(std::memory_order_acquire)) {
            break;
        }
        auto& slot = correlation_events[
            static_cast<std::size_t>(read % correlation_event_capacity)
        ];
        if (!slot.ready.load(std::memory_order_acquire)) {
            break;
        }
        const auto event = slot.event;
        std::array<char, 768> line{};
        const auto length = _snprintf_s(
            line.data(),
            line.size(),
            _TRUNCATE,
            "%llu,%llu,%u,%s,%u,%u,0x%llX,%llu,%llu,%u,%u,%u,"
            "0x%llX,0x%llX,%llu,%u,0x%X,%u,%u,0x%08X,0x%llX,%llu,"
            "%.9g,%.9g,%.9g,%.9g\r\n",
            static_cast<unsigned long long>(event.sequence),
            static_cast<unsigned long long>(event.qpc),
            event.thread_id,
            correlation_event_name(event.kind),
            event.token_valid,
            event.token_index,
            static_cast<unsigned long long>(event.token_pointer),
            static_cast<unsigned long long>(event.render_id),
            static_cast<unsigned long long>(event.camera_sequence),
            event.view,
            event.viewport,
            event.feature_or_marker,
            static_cast<unsigned long long>(event.object0),
            static_cast<unsigned long long>(event.object1),
            static_cast<unsigned long long>(event.count),
            event.backbuffer_index,
            event.flags,
            event.aux0,
            event.aux1,
            event.result,
            static_cast<unsigned long long>(event.fingerprint),
            static_cast<unsigned long long>(event.related_qpc),
            static_cast<double>(event.value0),
            static_cast<double>(event.value1),
            static_cast<double>(event.value2),
            static_cast<double>(event.value3)
        );
        if (length > 0) {
            const auto bytes = static_cast<std::size_t>(length);
            if (bytes > output.size() - used) {
                flush();
            }
            std::memcpy(output.data() + used, line.data(), bytes);
            used += bytes;
        }
        slot.ready.store(false, std::memory_order_release);
        correlation_read_position.store(read + 1U, std::memory_order_release);
    }
    flush();
    const auto dropped = correlation_dropped_events.exchange(
        0U,
        std::memory_order_acq_rel
    );
    if (dropped != 0U) {
        emit(
            "frame correlation trace dropped %llu events",
            static_cast<unsigned long long>(dropped)
        );
    }
}

void refresh_correlation_enabled() noexcept {
    if (!performance_diagnostics_enabled()) return;
    // A host-owned event also works when Steam does not inherit the launcher's
    // environment. This enables trace only, not camera-writer memory probes.
    const auto capture_event = OpenEventW(SYNCHRONIZE, FALSE,
        L"Local\\CheekyRender.FlashCapture.Correlation");
    const auto capture_requested = capture_event != nullptr &&
        WaitForSingleObject(capture_event, 0) == WAIT_OBJECT_0;
    if (capture_event != nullptr) CloseHandle(capture_event);
    // Stop even if the host remains alive but stops rendering before it can
    // reset the event. Preserve an explicitly enabled manual trace below.
    static ULONGLONG capture_started{};
    const auto now = GetTickCount64();
    if (!capture_requested) capture_started = 0;
    else if (capture_started == 0) capture_started = now;
    auto requested = capture_requested && now - capture_started < 180'000U;
    const auto* shared = control_block();
    ControlBlockV1 snapshot{};
    if (shared != nullptr && try_read_control_snapshot(*shared, snapshot)) {
        requested = requested || (snapshot.runtime_setting_flags &
            static_cast<std::uint32_t>(
                RuntimeSettingFlags::camera_writer_telemetry
            )) != 0U;
    }
    const auto previous = correlation_enabled.exchange(
        requested,
        std::memory_order_acq_rel
    );
    if (requested && !previous) {
        AcquireSRWLockExclusive(&correlation_command_list_lock);
        correlation_command_list_count = 0U;
        correlation_command_list_replacement = 0U;
        ReleaseSRWLockExclusive(&correlation_command_list_lock);
        write_correlation_preamble();
        emit("frame correlation trace enabled");
    } else if (!requested && previous) {
        drain_correlation_events();
        emit("frame correlation trace disabled");
    }
}

void remember_command_list_token(
    ID3D12CommandList* const command_list,
    const SlFrameIdentity identity
) noexcept {
    if (!correlation_enabled.load(std::memory_order_acquire)) return;
    if (command_list == nullptr) {
        return;
    }
    AcquireSRWLockExclusive(&correlation_command_list_lock);
    std::size_t index{};
    for (; index < correlation_command_list_count; ++index) {
        if (correlation_command_lists[index].command_list == command_list) {
            break;
        }
    }
    if (index == correlation_command_list_count) {
        if (correlation_command_list_count <
            correlation_command_list_capacity) {
            ++correlation_command_list_count;
        } else {
            index = correlation_command_list_replacement++ %
                correlation_command_list_capacity;
        }
    }
    correlation_command_lists[index] = CommandListTokenRecord{
        command_list,
        identity.pointer,
        identity.index,
        identity.valid,
        true,
    };
    ReleaseSRWLockExclusive(&correlation_command_list_lock);
}

[[nodiscard]] CommandListTokenRecord consume_command_list_token(
    ID3D12CommandList* const command_list
) noexcept {
    CommandListTokenRecord result{};
    AcquireSRWLockExclusive(&correlation_command_list_lock);
    for (std::size_t index{}; index < correlation_command_list_count; ++index) {
        if (correlation_command_lists[index].command_list == command_list &&
            correlation_command_lists[index].pending_submission) {
            result = correlation_command_lists[index];
            correlation_command_lists[index].pending_submission = false;
            break;
        }
    }
    ReleaseSRWLockExclusive(&correlation_command_list_lock);
    return result;
}

void emit_local_video_memory_diagnostics(const char* const reason) noexcept {
    if (!performance_diagnostics_enabled()) return;
    const auto source = active_local_video_memory_source.load(
        std::memory_order_acquire
    );
    if (source == nullptr || sr_gpu.dlss_output == nullptr) {
        emit_essential(
            "foveated DLSS-SR local memory reason=%s unavailable=%s",
            reason,
            source == nullptr ? "query-source" : "DLSS-output-resource"
        );
        return;
    }
    ID3D12Device* device{};
    const auto result = sr_gpu.dlss_output->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(result) || device == nullptr) {
        emit_essential(
            "foveated DLSS-SR local memory reason=%s unavailable=GetDevice "
            "hr=0x%08X",
            reason,
            static_cast<unsigned int>(result)
        );
        return;
    }
    LocalVideoMemorySnapshot snapshot{};
    const auto luid = device->GetAdapterLuid();
    const auto queried = source(luid, snapshot);
    device->Release();
    if (!queried) {
        emit_essential(
            "foveated DLSS-SR local memory reason=%s unavailable=query "
            "adapterLuid=%08X:%08X",
            reason,
            static_cast<unsigned int>(luid.HighPart),
            static_cast<unsigned int>(luid.LowPart)
        );
        return;
    }
    const auto headroom = snapshot.budget_bytes > snapshot.current_usage_bytes
        ? snapshot.budget_bytes - snapshot.current_usage_bytes
        : 0U;
    constexpr double bytes_per_mib = 1024.0 * 1024.0;
    emit(
        "foveated DLSS-SR local memory reason=%s physical=%.1fMiB "
        "budget=%.1fMiB usage=%.1fMiB headroom=%.1fMiB "
        "reservation=%.1fMiB availableForReservation=%.1fMiB",
        reason,
        static_cast<double>(snapshot.dedicated_capacity_bytes) / bytes_per_mib,
        static_cast<double>(snapshot.budget_bytes) / bytes_per_mib,
        static_cast<double>(snapshot.current_usage_bytes) / bytes_per_mib,
        static_cast<double>(headroom) / bytes_per_mib,
        static_cast<double>(snapshot.current_reservation_bytes) / bytes_per_mib,
        static_cast<double>(snapshot.available_for_reservation_bytes) /
            bytes_per_mib
    );
}

struct FoveatedDlssSettings {
    bool enabled{};
    bool peripheral_dlaa{};
    bool fix_motion_blur{};
    float width{0.6F};
    float height{0.45F};
    float height_offset{};
    float roundness{};
    float peripheral_dlaa_scale{0.5F};
    float transition_width{0.08F};
    std::uint32_t preset{};
};

[[nodiscard]] FoveatedDlssSettings foveated_dlss_settings() noexcept {
    FoveatedDlssSettings settings{};
    const auto* const shared = control_block();
    ControlBlockV1 snapshot{};
    if (shared == nullptr || !try_read_control_snapshot(*shared, snapshot)) {
        return settings;
    }
    settings.enabled = (snapshot.runtime_setting_flags &
        static_cast<std::uint32_t>(RuntimeSettingFlags::foveated_dlss)) != 0U;
    settings.fix_motion_blur = (snapshot.runtime_setting_flags &
        static_cast<std::uint32_t>(RuntimeSettingFlags::dlss_sr_fix_motion_blur)) != 0U;
    settings.peripheral_dlaa = (snapshot.runtime_setting_flags &
        static_cast<std::uint32_t>(
            RuntimeSettingFlags::dlss_sr_peripheral_dlaa
        )) != 0U;
    settings.width = std::clamp(
        std::isfinite(snapshot.dlss_sr_upscale_width)
            ? snapshot.dlss_sr_upscale_width
            : 0.6F,
        snapshot.abi_minor >= 63U && snapshot.dlss_sr_match_foveated != 0U ? 0.05F : 0.20F,
        1.0F
    );
    settings.height = std::clamp(
        std::isfinite(snapshot.dlss_sr_upscale_height)
            ? snapshot.dlss_sr_upscale_height
            : 0.45F,
        snapshot.abi_minor >= 63U && snapshot.dlss_sr_match_foveated != 0U ? 0.05F : 0.20F,
        1.0F
    );
    settings.roundness = std::clamp(
        std::isfinite(snapshot.dlss_sr_roundness)
            ? snapshot.dlss_sr_roundness
            : 0.0F,
        0.0F,
        1.0F
    );
    settings.height_offset = snapshot.abi_minor >= 67U
        ? foveated_height_offset(snapshot.dlss_sr_height_offset) : 0.0F;
    settings.peripheral_dlaa_scale = std::clamp(
        std::isfinite(snapshot.dlss_sr_peripheral_dlaa_scale)
            ? snapshot.dlss_sr_peripheral_dlaa_scale
            : 0.5F,
        0.20F,
        1.0F
    );
    settings.transition_width = std::clamp(
        std::isfinite(snapshot.dlss_sr_transition_width)
            ? snapshot.dlss_sr_transition_width
            : 0.08F,
        0.0F,
        0.30F
    );
    settings.preset = std::min(snapshot.dlss_sr_preset, 3U);
    return settings;
}

[[nodiscard]] std::uint32_t requested_dlss_sr_preset() noexcept {
    const auto settings = foveated_dlss_settings();
    return settings.enabled ? settings.preset : 0U;
}

void override_dlss_preset(
    SlDlssOptions& options,
    const std::uint32_t selection
) noexcept {
    const std::uint32_t preset = selection == 1U
        ? 11U
        : selection == 2U
            ? 12U
            : selection == 3U ? 13U : 0U;
    if (preset == 0U) {
        return;
    }
    options.dlaa_preset = preset;
    options.quality_preset = preset;
    options.balanced_preset = preset;
    options.performance_preset = preset;
    options.ultra_performance_preset = preset;
    options.ultra_quality_preset = preset;
}

[[nodiscard]] bool neural_rendering_enabled() noexcept {
    const auto* const shared = control_block();
    ControlBlockV1 snapshot{};
    return shared != nullptr && try_read_control_snapshot(*shared, snapshot) &&
        (snapshot.runtime_setting_flags & static_cast<std::uint32_t>(
            RuntimeSettingFlags::dlss_neural_rendering
        )) != 0U;
}

[[nodiscard]] bool neural_runtime_setup_enabled() noexcept {
    const auto* const shared = control_block();
    ControlBlockV1 snapshot{};
    return shared != nullptr && try_read_control_snapshot(*shared, snapshot) &&
        (snapshot.runtime_setting_flags & static_cast<std::uint32_t>(
            RuntimeSettingFlags::dlss_nr_setup
        )) != 0U;
}

struct NeuralSettings {
    bool foveated{};
    float foveation_width{0.56F};
    float foveation_height{0.56F};
    float roundness{};
    float transition_width{0.08F};
    float intensity{1.0F};
    float local_tone_strength{1.0F};
    float local_structure_strength{1.0F};
    float skin_structure_strength{1.0F};
    bool automatic_mask{};
    bool ui_correction{};
    float paper_white_scale{1.0F};
    float hdr_transfer_strength{1.0F};
    float color_strength{1.0F};
    DlssNrDepthConvention depth_convention{
        DlssNrDepthConvention::game_ngx_flags
    };
    float motion_scale_x_multiplier{1.0F};
    float motion_scale_y_multiplier{1.0F};
    float working_scale{0.8F};
    std::uint32_t preset{};
    std::uint64_t reset_generation{};
};

[[nodiscard]] NeuralSettings neural_settings() noexcept {
    NeuralSettings settings{};
    const auto* const shared = control_block();
    ControlBlockV1 snapshot{};
    if (shared == nullptr || !try_read_control_snapshot(*shared, snapshot)) {
        return settings;
    }
    settings.foveated = (snapshot.runtime_setting_flags &
        static_cast<std::uint32_t>(
            RuntimeSettingFlags::foveated_dlss_nr
        )) != 0U;
    settings.foveation_width = std::clamp(
        std::isfinite(snapshot.dlss_nr_foveation_width)
            ? snapshot.dlss_nr_foveation_width
            : 0.56F,
        0.20F,
        1.0F
    );
    settings.foveation_height = std::clamp(
        std::isfinite(snapshot.dlss_nr_foveation_height)
            ? snapshot.dlss_nr_foveation_height
            : 0.56F,
        0.20F,
        1.0F
    );
    settings.roundness = std::clamp(
        std::isfinite(snapshot.dlss_nr_roundness)
            ? snapshot.dlss_nr_roundness
            : 0.0F,
        0.0F,
        1.0F
    );
    settings.transition_width = std::clamp(
        std::isfinite(snapshot.dlss_nr_transition_width)
            ? snapshot.dlss_nr_transition_width
            : 0.08F,
        0.0F,
        0.30F
    );
    settings.intensity = snapshot.dlss_nr_intensity;
    settings.local_tone_strength = snapshot.dlss_nr_local_tone_strength;
    settings.local_structure_strength =
        snapshot.dlss_nr_local_structure_strength;
    settings.skin_structure_strength =
        snapshot.dlss_nr_skin_structure_strength;
    settings.automatic_mask = (snapshot.dlss_nr_setting_flags &
        static_cast<std::uint32_t>(DlssNrSettingFlags::automatic_mask)) != 0U;
    settings.ui_correction = (snapshot.dlss_nr_setting_flags &
        static_cast<std::uint32_t>(DlssNrSettingFlags::ui_correction)) != 0U;
    settings.paper_white_scale = snapshot.dlss_nr_paper_white_scale;
    settings.hdr_transfer_strength = snapshot.dlss_nr_hdr_transfer_strength;
    settings.color_strength = snapshot.dlss_nr_color_strength;
    settings.depth_convention = static_cast<DlssNrDepthConvention>(
        snapshot.dlss_nr_depth_convention
    );
    settings.motion_scale_x_multiplier =
        snapshot.dlss_nr_motion_scale_x_multiplier;
    settings.motion_scale_y_multiplier =
        snapshot.dlss_nr_motion_scale_y_multiplier;
    settings.working_scale = std::clamp(
        std::isfinite(snapshot.dlss_nr_working_scale)
            ? snapshot.dlss_nr_working_scale
            : 0.8F,
        0.5F,
        1.0F
    );
    settings.preset = snapshot.dlss_nr_preset;
    settings.reset_generation = snapshot.dlss_nr_reset_generation;
    return settings;
}

[[nodiscard]] std::uint64_t neural_live_settings_signature(
    const NeuralSettings& settings
) noexcept {
    std::uint64_t signature = 1469598103934665603ULL;
    const auto append = [&signature](const std::uint32_t value) noexcept {
        signature ^= value;
        signature *= 1099511628211ULL;
    };
    append(settings.foveated ? 1U : 0U);
    for (const auto value : {
             settings.foveation_width,
             settings.foveation_height,
             settings.roundness,
             settings.transition_width,
             settings.working_scale,
         }) {
        std::uint32_t bits{};
        std::memcpy(&bits, &value, sizeof(bits));
        append(bits);
    }
    return signature;
}

[[nodiscard]] std::uint32_t scaled_neural_extent(
    const std::uint32_t extent,
    const float scale
) noexcept {
    return (std::max)(
        1U,
        static_cast<std::uint32_t>(
            static_cast<float>(extent) * std::clamp(scale, 0.5F, 1.0F) +
            0.5F
        )
    );
}

[[nodiscard]] std::uint32_t align_down(
    std::uint32_t value,
    std::uint32_t alignment
) noexcept;
[[nodiscard]] std::uint32_t align_up(
    std::uint32_t value,
    std::uint32_t alignment
) noexcept;

struct NeuralFoveationRegion {
    std::uint32_t base_x{};
    std::uint32_t base_y{};
    std::uint32_t width{};
    std::uint32_t height{};
};

[[nodiscard]] NeuralFoveationRegion neural_foveation_region(
    const std::uint32_t width,
    const std::uint32_t height,
    const NeuralSettings& settings
) noexcept {
    if (!settings.foveated) {
        return {0U, 0U, width, height};
    }
    const auto foveation_width = std::clamp(
        settings.foveation_width,
        0.20F,
        1.0F
    );
    const auto foveation_height = std::clamp(
        settings.foveation_height,
        0.20F,
        1.0F
    );
    auto base_x = align_down(static_cast<std::uint32_t>(std::floor(
        0.5F * (1.0F - foveation_width) * static_cast<float>(width)
    )), 8U);
    auto base_y = align_down(static_cast<std::uint32_t>(std::floor(
        0.5F * (1.0F - foveation_height) * static_cast<float>(height)
    )), 8U);
    const auto end_x = std::min(width, align_up(
        static_cast<std::uint32_t>(std::ceil(
            0.5F * (1.0F + foveation_width) * static_cast<float>(width)
        )),
        8U
    ));
    const auto end_y = std::min(height, align_up(
        static_cast<std::uint32_t>(std::ceil(
            0.5F * (1.0F + foveation_height) * static_cast<float>(height)
        )),
        8U
    ));
    base_x = std::min(base_x, end_x);
    base_y = std::min(base_y, end_y);
    return {base_x, base_y, end_x - base_x, end_y - base_y};
}

void reset_neural_feature_if_requested() noexcept {
    const auto settings = neural_settings();
    const auto previous = nr_reset_generation.exchange(
        settings.reset_generation,
        std::memory_order_acq_rel
    );
    if (previous == ~std::uint64_t{0} ||
        previous == settings.reset_generation) {
        return;
    }
    // Never destroy a live NGX feature here. Previously submitted command lists
    // may still reference it, and ReleaseFeature has no queue/fence argument.
    // Refresh the temporal and failure state in place; hard teardown remains a
    // process-lifetime operation.
    if (nr_feature_handle == nullptr &&
        nr_feature_state.load(std::memory_order_acquire) == 2U) {
        nr_feature_state.store(0U, std::memory_order_release);
    }
    nr_evaluation_state.store(0U, std::memory_order_release);
    nr_live_settings_signature.store(
        ~std::uint64_t{0},
        std::memory_order_release
    );
    nr_was_enabled.store(false, std::memory_order_release);
    if (nr_gpu_state.load(std::memory_order_acquire) == 2U) {
        nr_gpu_state.store(0U, std::memory_order_release);
    }
    emit("DLSSNR in-place history/failure reset requested by launcher");
}

void write_dlss_metrics(ControlBlockV1& block) noexcept {
    if (!performance_diagnostics_enabled()) return;
    auto* const control = &block;
    control->dlss_nr_candidate_frame_count =
        nr_candidate_frame_count.load(std::memory_order_relaxed);
    control->dlss_sr_gpu_sample_count = dlss_sr_gpu_sample_count.load(std::memory_order_relaxed);
    control->dlss_sr_gpu_sample_tick_ms = dlss_sr_gpu_sample_tick_ms.load(std::memory_order_relaxed);
    control->dlss_gpu_microseconds =
        dlss_gpu_microseconds.load(std::memory_order_relaxed);
    control->dlss_nr_gpu_microseconds =
        dlss_nr_gpu_microseconds.load(std::memory_order_relaxed);
    control->dlss_sr_total_gpu_microseconds =
        dlss_sr_total_gpu_microseconds.load(std::memory_order_relaxed);
    control->dlss_sr_setup_gpu_microseconds =
        dlss_sr_setup_gpu_microseconds.load(std::memory_order_relaxed);
    control->dlss_sr_composite_gpu_microseconds =
        dlss_sr_composite_gpu_microseconds.load(std::memory_order_relaxed);
    control->dlss_sr_watchdog_recovery_count =
        sr_watchdog_recovery_count.load(std::memory_order_relaxed);
    control->dlss_sr_watchdog_last_hit_unix_seconds =
        sr_watchdog_last_hit_unix_seconds.load(std::memory_order_relaxed);
    control->dlss_sr_input_width =
        sr_input_width.load(std::memory_order_relaxed);
    control->dlss_sr_input_height =
        sr_input_height.load(std::memory_order_relaxed);
    control->dlss_sr_output_width =
        sr_output_width.load(std::memory_order_relaxed);
    control->dlss_sr_output_height =
        sr_output_height.load(std::memory_order_relaxed);
    control->dlss_sr_region_input_width =
        sr_region_input_width.load(std::memory_order_relaxed);
    control->dlss_sr_region_input_height =
        sr_region_input_height.load(std::memory_order_relaxed);
    control->dlss_sr_region_output_width =
        sr_region_output_width.load(std::memory_order_relaxed);
    control->dlss_sr_region_output_height =
        sr_region_output_height.load(std::memory_order_relaxed);
    const auto coverage_bits =
        sr_covered_percentage_bits.load(std::memory_order_relaxed);
    std::memcpy(
        &control->dlss_sr_covered_percentage,
        &coverage_bits,
        sizeof(coverage_bits)
    );
}

void publish_dlss_metrics() noexcept {
    if (!performance_diagnostics_enabled()) return;
    if (auto* const control = control_block(); control != nullptr) {
        ControlWriteGuard update{*control};
        write_dlss_metrics(*control);
    }
}

void publish_neural_status(
    const DlssNrRuntimeState state,
    const NgxResult result = 0U,
    const std::uint32_t width = 0U,
    const std::uint32_t height = 0U,
    const std::uint64_t evaluation_count = 0U
) noexcept {
    auto* const control = control_block();
    if (control == nullptr) {
        return;
    }
    ControlWriteGuard update{*control};
    control->dlss_nr_runtime_state = static_cast<std::uint32_t>(state);
    control->dlss_nr_last_result = result;
    if (evaluation_count != 0U || state == DlssNrRuntimeState::disabled) {
        control->dlss_nr_evaluation_count = evaluation_count;
    }
    write_dlss_metrics(*control);
    if (width != 0U && height != 0U) {
        control->dlss_nr_width = width;
        control->dlss_nr_height = height;
        if (nr_gpu.width != 0U && nr_gpu.height != 0U) {
            control->dlss_nr_intermediate_vram_bytes =
                static_cast<std::uint64_t>(nr_gpu.width) * nr_gpu.height * 24U;
        }
        control->dlss_nr_feature_flags = static_cast<std::uint32_t>(
            DlssNrFeatureFlags::hdr_codec
        ) | (neural_settings().foveated
            ? static_cast<std::uint32_t>(DlssNrFeatureFlags::foveated)
            : 0U);
    }
}

struct GpuTimingToken {
    std::uint32_t slot{};
    bool valid{};
};

[[nodiscard]] bool initialize_gpu_timing(
    ID3D12GraphicsCommandList* const command_list
) noexcept {
    if (gpu_timing_state.load(std::memory_order_acquire) == 1U) {
        return true;
    }
    DWORD expected{};
    if (!gpu_timing_state.compare_exchange_strong(
            expected,
            3U,
            std::memory_order_acq_rel
        )) {
        return false;
    }

    ID3D12Device* device{};
    ID3D12QueryHeap* query_heap{};
    ID3D12Resource* readback{};
    ID3D12Fence* fence{};
    std::uint64_t* mapped{};
    auto result = command_list == nullptr
        ? E_INVALIDARG
        : command_list->GetDevice(IID_PPV_ARGS(&device));
    if (SUCCEEDED(result)) {
        D3D12_QUERY_HEAP_DESC description{};
        description.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        description.Count = gpu_timing_slot_count * gpu_timestamps_per_slot;
        result = device->CreateQueryHeap(&description, IID_PPV_ARGS(&query_heap));
    }
    if (SUCCEEDED(result)) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = static_cast<std::uint64_t>(gpu_timing_slot_count) *
            gpu_timestamps_per_slot * sizeof(std::uint64_t);
        buffer.Height = 1U;
        buffer.DepthOrArraySize = 1U;
        buffer.MipLevels = 1U;
        buffer.SampleDesc.Count = 1U;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        result = device->CreateCommittedResource(
            &heap,
            D3D12_HEAP_FLAG_NONE,
            &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr,
            IID_PPV_ARGS(&readback)
        );
    }
    if (SUCCEEDED(result)) {
        result = device->CreateFence(0U, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    }
    if (SUCCEEDED(result)) {
        D3D12_RANGE no_cpu_reads{0U, 0U};
        result = readback->Map(
            0U,
            &no_cpu_reads,
            reinterpret_cast<void**>(&mapped)
        );
    }
    if (device != nullptr) {
        device->Release();
    }
    if (FAILED(result) || query_heap == nullptr || readback == nullptr ||
        fence == nullptr || mapped == nullptr) {
        if (fence != nullptr) {
            fence->Release();
        }
        if (readback != nullptr) {
            readback->Release();
        }
        if (query_heap != nullptr) {
            query_heap->Release();
        }
        gpu_timing_state.store(2U, std::memory_order_release);
        emit_essential(
            "DLSS GPU timestamp telemetry unavailable hr=0x%08X",
            static_cast<unsigned int>(result)
        );
        return false;
    }

    AcquireSRWLockExclusive(&gpu_timing_lock);
    gpu_timing.query_heap = query_heap;
    gpu_timing.readback = readback;
    gpu_timing.fence = fence;
    gpu_timing.mapped_timestamps = mapped;
    ReleaseSRWLockExclusive(&gpu_timing_lock);
    gpu_timing_state.store(1U, std::memory_order_release);
    emit("DLSS GPU timestamp telemetry armed with %u slots", gpu_timing_slot_count);
    return true;
}

[[nodiscard]] GpuTimingToken begin_gpu_timing(
    ID3D12GraphicsCommandList* const command_list
) noexcept {
    GpuTimingToken token{};
    // SR timing is also a production input to slowdown recovery. Keep only
    // that watchdog's measurements when optional diagnostics are disabled.
    if (!performance_diagnostics_enabled() && !foveated_dlss_settings().enabled)
        return token;
    if (!initialize_gpu_timing(command_list)) {
        return token;
    }
    AcquireSRWLockExclusive(&gpu_timing_lock);
    for (std::uint32_t attempt{}; attempt < gpu_timing_slot_count; ++attempt) {
        const auto slot = (gpu_timing.next_slot + attempt) %
            gpu_timing_slot_count;
        auto& record = gpu_timing.records[slot];
        if (record.state != 0U) {
            continue;
        }
        record.command_list = command_list;
        record.fence_value = 0U;
        record.sr_recovery_generation = 0U;
        record.sr_context = {};
        record.foveated_sr = false;
        record.nr_evaluated = false;
        record.state = 1U;
        gpu_timing.next_slot = (slot + 1U) % gpu_timing_slot_count;
        token = GpuTimingToken{slot, true};
        break;
    }
    ReleaseSRWLockExclusive(&gpu_timing_lock);
    if (!token.valid) dlss_sr_gpu_dropped_samples.fetch_add(1U, std::memory_order_relaxed);
    if (token.valid && performance_diagnostics_enabled()) {
        command_list->EndQuery(
            gpu_timing.query_heap,
            D3D12_QUERY_TYPE_TIMESTAMP,
            token.slot * gpu_timestamps_per_slot
        );
    }
    return token;
}

void mark_original_dlss_begin(
    ID3D12GraphicsCommandList* const command_list,
    const GpuTimingToken token
) noexcept {
    if (!token.valid) {
        return;
    }
    command_list->EndQuery(
        gpu_timing.query_heap,
        D3D12_QUERY_TYPE_TIMESTAMP,
        token.slot * gpu_timestamps_per_slot + 1U
    );
}

void mark_original_dlss_end(
    ID3D12GraphicsCommandList* const command_list,
    const GpuTimingToken token
) noexcept {
    if (!token.valid) {
        return;
    }
    command_list->EndQuery(
        gpu_timing.query_heap,
        D3D12_QUERY_TYPE_TIMESTAMP,
        token.slot * gpu_timestamps_per_slot + 2U
    );
}

void mark_sr_pipeline_end(
    ID3D12GraphicsCommandList* const command_list,
    const GpuTimingToken token,
    const bool foveated_sr
) noexcept {
    if (!token.valid) {
        return;
    }
    if (performance_diagnostics_enabled()) command_list->EndQuery(
        gpu_timing.query_heap, D3D12_QUERY_TYPE_TIMESTAMP,
        token.slot * gpu_timestamps_per_slot + 3U);
    AcquireSRWLockExclusive(&gpu_timing_lock);
    auto& record = gpu_timing.records[token.slot];
    record.foveated_sr = foveated_sr;
    if (foveated_sr) {
        record.sr_recovery_generation =
            sr_watchdog_recovery_generation.load(std::memory_order_acquire);
        record.sr_context = {
            sr_input_width.load(std::memory_order_relaxed),
            sr_input_height.load(std::memory_order_relaxed),
            sr_output_width.load(std::memory_order_relaxed),
            sr_output_height.load(std::memory_order_relaxed),
            sr_region_input_width.load(std::memory_order_relaxed),
            sr_region_input_height.load(std::memory_order_relaxed),
            sr_region_output_width.load(std::memory_order_relaxed),
            sr_region_output_height.load(std::memory_order_relaxed),
            applied_dlss_sr_preset.load(std::memory_order_relaxed),
            last_sr_width_bits.load(std::memory_order_relaxed),
            last_sr_height_bits.load(std::memory_order_relaxed),
            last_sr_roundness_bits.load(std::memory_order_relaxed),
        };
    }
    ReleaseSRWLockExclusive(&gpu_timing_lock);
}

void mark_neural_begin(
    ID3D12GraphicsCommandList* const command_list,
    const GpuTimingToken token
) noexcept {
    if (!token.valid || !performance_diagnostics_enabled()) {
        return;
    }
    command_list->EndQuery(
        gpu_timing.query_heap,
        D3D12_QUERY_TYPE_TIMESTAMP,
        token.slot * gpu_timestamps_per_slot + 4U
    );
}

void finish_gpu_timing(
    ID3D12GraphicsCommandList* const command_list,
    const GpuTimingToken token,
    const bool nr_evaluated
) noexcept {
    if (!token.valid) {
        return;
    }
    const auto query_index = token.slot * gpu_timestamps_per_slot;
    if (!performance_diagnostics_enabled()) {
        command_list->ResolveQueryData(gpu_timing.query_heap,
            D3D12_QUERY_TYPE_TIMESTAMP, query_index + 1U, 2U,
            gpu_timing.readback,
            static_cast<std::uint64_t>(query_index + 1U) * sizeof(std::uint64_t));
        return;
    }
    command_list->EndQuery(
        gpu_timing.query_heap,
        D3D12_QUERY_TYPE_TIMESTAMP,
        query_index + 5U
    );
    command_list->ResolveQueryData(
        gpu_timing.query_heap,
        D3D12_QUERY_TYPE_TIMESTAMP,
        query_index,
        6U,
        gpu_timing.readback,
        static_cast<std::uint64_t>(query_index) * sizeof(std::uint64_t)
    );
    bool has_guide_marker{};
    AcquireSRWLockShared(&gpu_timing_lock);
    has_guide_marker = gpu_timing.records[token.slot].fg_guide_marker;
    ReleaseSRWLockShared(&gpu_timing_lock);
    if (has_guide_marker) command_list->ResolveQueryData(
        gpu_timing.query_heap, D3D12_QUERY_TYPE_TIMESTAMP,
        query_index + 6U, 1U, gpu_timing.readback,
        static_cast<std::uint64_t>(query_index + 6U) * sizeof(std::uint64_t));
    AcquireSRWLockExclusive(&gpu_timing_lock);
    gpu_timing.records[token.slot].nr_evaluated = nr_evaluated;
    ReleaseSRWLockExclusive(&gpu_timing_lock);
}

void update_gpu_average(
    std::atomic<std::uint32_t>& destination,
    const std::uint32_t sample
) noexcept {
    auto previous = destination.load(std::memory_order_relaxed);
    for (;;) {
        const auto next = previous == 0U
            ? sample
            : static_cast<std::uint32_t>(
                (static_cast<std::uint64_t>(previous) * 7U + sample) / 8U
            );
        if (destination.compare_exchange_weak(
                previous,
                next,
                std::memory_order_relaxed
            )) {
            return;
        }
    }
}

[[nodiscard]] std::uint64_t dlss_sr_timing_signature(
    const DlssSrTimingContext& context
) noexcept {
    std::uint64_t hash{1469598103934665603ULL};
    const auto mix = [&hash](const std::uint32_t value) {
        hash ^= value;
        hash *= 1099511628211ULL;
    };
    mix(context.input_width);
    mix(context.input_height);
    mix(context.output_width);
    mix(context.output_height);
    mix(context.region_input_width);
    mix(context.region_input_height);
    mix(context.region_output_width);
    mix(context.region_output_height);
    mix(context.preset);
    mix(context.width_bits);
    mix(context.height_bits);
    mix(context.roundness_bits);
    return hash;
}

[[nodiscard]] std::uint64_t unix_time_seconds_now() noexcept {
    FILETIME file_time{};
    GetSystemTimeAsFileTime(&file_time);
    ULARGE_INTEGER ticks{};
    ticks.LowPart = file_time.dwLowDateTime;
    ticks.HighPart = file_time.dwHighDateTime;
    constexpr std::uint64_t windows_to_unix_epoch_ticks =
        116444736000000000ULL;
    constexpr std::uint64_t ticks_per_second = 10000000ULL;
    if (ticks.QuadPart <= windows_to_unix_epoch_ticks) {
        return 0U;
    }
    return (ticks.QuadPart - windows_to_unix_epoch_ticks) / ticks_per_second;
}

[[nodiscard]] DlssSrWatchdogObservation observe_dlss_sr_timing(
    const GpuTimingRecord& record,
    const std::uint32_t sample_microseconds
) noexcept {
    DlssSrWatchdogObservation observation{};
    AcquireSRWLockExclusive(&sr_watchdog_lock);
    observation = sr_watchdog.observe(
        dlss_sr_timing_signature(record.sr_context),
        sample_microseconds
    );
    if (observation.recovery_requested &&
        sr_watchdog_recovery_phase.load(std::memory_order_acquire) == 0U) {
        const auto count = sr_watchdog_recovery_count.fetch_add(
            1U,
            std::memory_order_relaxed
        ) + 1U;
        sr_watchdog_last_hit_unix_seconds.store(
            unix_time_seconds_now(),
            std::memory_order_relaxed
        );
        sr_watchdog_trigger = {observation, record.sr_context, count};
        sr_watchdog_recovery_phase.store(1U, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&sr_watchdog_lock);
    return observation;
}

void collect_completed_gpu_timings() noexcept {
    if (gpu_timing.fence == nullptr || gpu_timing.mapped_timestamps == nullptr ||
        gpu_timing.timestamp_frequency == 0U) {
        return;
    }
    const auto completed = gpu_timing.fence->GetCompletedValue();
    if (completed == UINT64_MAX) return;
    bool sampled{};
    for (std::uint32_t slot{}; slot < gpu_timing_slot_count; ++slot) {
        auto& record = gpu_timing.records[slot];
        if (record.state != 2U || record.fence_value > completed) {
            continue;
        }
        const auto* const values = gpu_timing.mapped_timestamps +
            slot * gpu_timestamps_per_slot;
        const auto to_microseconds = [&](const std::uint64_t ticks) {
            return static_cast<std::uint32_t>((std::min)(
                ticks * 1000000ULL / gpu_timing.timestamp_frequency,
                static_cast<std::uint64_t>(UINT32_MAX)
            ));
        };
        std::uint32_t dlss_sample_microseconds{};
        if (values[2U] >= values[1U]) {
            dlss_sample_microseconds = to_microseconds(
                values[2U] - values[1U]
            );
            if (performance_diagnostics_enabled()) update_gpu_average(
                dlss_gpu_microseconds,
                dlss_sample_microseconds
            );
        }
        if (performance_diagnostics_enabled() && values[3U] >= values[0U]) {
            update_gpu_average(
                dlss_sr_total_gpu_microseconds,
                to_microseconds(values[3U] - values[0U])
            );
        }
        if (record.foveated_sr && (!performance_diagnostics_enabled() ||
            (values[1U] >= values[0U] && values[3U] >= values[2U]))) {
            if (performance_diagnostics_enabled()) {
                update_gpu_average(
                dlss_sr_setup_gpu_microseconds,
                to_microseconds(values[1U] - values[0U])
                );
                update_gpu_average(
                dlss_sr_composite_gpu_microseconds,
                to_microseconds(values[3U] - values[2U])
                );
            }
            const auto observation = observe_dlss_sr_timing(
                record,
                dlss_sample_microseconds
            );
            auto report_generation =
                sr_watchdog_post_report_generation.load(
                    std::memory_order_acquire
                );
            if (report_generation != 0U &&
                record.sr_recovery_generation == report_generation &&
                sr_watchdog_post_report_generation.compare_exchange_strong(
                    report_generation,
                    0U,
                    std::memory_order_acq_rel
                )) {
                sr_watchdog_post_sample_us.store(
                    dlss_sample_microseconds,
                    std::memory_order_relaxed
                );
                sr_watchdog_post_smoothed_us.store(
                    observation.smoothed_microseconds,
                    std::memory_order_relaxed
                );
                sr_watchdog_post_baseline_us.store(
                    observation.baseline_microseconds,
                    std::memory_order_relaxed
                );
                sr_watchdog_post_report_ready.store(
                    true,
                    std::memory_order_release
                );
            }
        } else if (performance_diagnostics_enabled() && !record.foveated_sr) {
            dlss_sr_setup_gpu_microseconds.store(0U, std::memory_order_relaxed);
            dlss_sr_composite_gpu_microseconds.store(
                0U,
                std::memory_order_relaxed
            );
        }
        if (record.fg_input_diag_sampled && record.fg_guide_marker) {
            LARGE_INTEGER qpc_frequency{};
            QueryPerformanceFrequency(&qpc_frequency);
            const auto qpc_from_gpu = [&](std::uint64_t tick) -> std::uint64_t {
                if (!record.fg_input_clock_valid || !gpu_timing.timestamp_frequency ||
                    qpc_frequency.QuadPart <= 0 || !tick) return 0U;
                const double converted = static_cast<double>(record.fg_input_calibration_qpc) +
                    (static_cast<double>(tick) - static_cast<double>(record.fg_input_calibration_gpu)) *
                    static_cast<double>(qpc_frequency.QuadPart) /
                    static_cast<double>(gpu_timing.timestamp_frequency);
                return converted >= 0.0 ? static_cast<std::uint64_t>(converted) : 0U;
            };
            const bool guide_before_sr = values[3U] >= values[6U] && values[6U] >= values[0U];
            emit("AFR DLSS-FG INPUT-READY-DIAG render=%llu guideEndQpc=%llu "
                 "srPipelineEndQpc=%llu srGpuBeginQpc=%llu "
                 "guideToSrEndGpuMs=%.3f srTotalGpuMs=%.3f "
                 "guideBeforeSrEnd=%u calibrated=%u nativeColorFinal=0 "
                 "gpuFrequency=%llu qpcFrequency=%llu",
                static_cast<unsigned long long>(record.fg_render_id),
                static_cast<unsigned long long>(qpc_from_gpu(values[6U])),
                static_cast<unsigned long long>(qpc_from_gpu(values[3U])),
                static_cast<unsigned long long>(qpc_from_gpu(values[0U])),
                guide_before_sr ? (values[3U] - values[6U]) * 1000.0 / gpu_timing.timestamp_frequency : -1.0,
                values[3U] >= values[0U] ? (values[3U] - values[0U]) * 1000.0 / gpu_timing.timestamp_frequency : -1.0,
                guide_before_sr ? 1U : 0U,record.fg_input_clock_valid ? 1U : 0U,
                static_cast<unsigned long long>(gpu_timing.timestamp_frequency),
                static_cast<unsigned long long>(qpc_frequency.QuadPart));
        }
        if (record.nr_evaluated && values[5U] >= values[4U]) {
            update_gpu_average(
                dlss_nr_gpu_microseconds,
                to_microseconds(values[5U] - values[4U])
            );
        }
        if (performance_diagnostics_enabled()) {
            dlss_sr_gpu_sample_count.fetch_add(1U, std::memory_order_relaxed);
            dlss_sr_gpu_sample_tick_ms.store(GetTickCount64(), std::memory_order_relaxed);
        }
        sampled = true;
        record = {};
    }
    if (sampled) publish_dlss_metrics();
}

void submit_gpu_timings(
    ID3D12CommandQueue* const queue,
    const UINT command_list_count,
    ID3D12CommandList* const* const command_lists
) noexcept {
    if (gpu_timing_state.load(std::memory_order_acquire) != 1U ||
        queue == nullptr || command_lists == nullptr) {
        return;
    }
    AcquireSRWLockExclusive(&gpu_timing_lock);
    if (gpu_timing.queue == queue) {
        collect_completed_gpu_timings();
    }
    static std::uint64_t last_report_ms{};
    const auto now = GetTickCount64();
    if (performance_diagnostics_enabled() && now - last_report_ms >= 1000U) {
        last_report_ms = now;
        unsigned recorded{}, submitted{};
        for (const auto& record : gpu_timing.records) {
            recorded += record.state == 1U;
            submitted += record.state == 2U;
        }
        const auto sample_tick = dlss_sr_gpu_sample_tick_ms.load(std::memory_order_relaxed);
        emit("DLSS SR GPU telemetry samples=%llu ageMs=%llu NVIDIA=%.3f total=%.3f recorded=%u submitted=%u dropped=%llu trackedQueue=%p submittingQueue=%p",
            static_cast<unsigned long long>(dlss_sr_gpu_sample_count.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(sample_tick ? now - sample_tick : 0U),
            dlss_gpu_microseconds.load(std::memory_order_relaxed) / 1000.0,
            dlss_sr_total_gpu_microseconds.load(std::memory_order_relaxed) / 1000.0,
            recorded, submitted,
            static_cast<unsigned long long>(dlss_sr_gpu_dropped_samples.load(std::memory_order_relaxed)),
            static_cast<void*>(gpu_timing.queue), static_cast<void*>(queue));
    }

    bool has_matching_command_list{};
    for (const auto& record : gpu_timing.records) {
        if (record.state != 1U) {
            continue;
        }
        for (UINT index{}; index < command_list_count; ++index) {
            if (record.command_list == command_lists[index]) {
                has_matching_command_list = true;
                break;
            }
        }
        if (has_matching_command_list) {
            break;
        }
    }
    if (!has_matching_command_list) {
        ReleaseSRWLockExclusive(&gpu_timing_lock);
        return;
    }

    if (gpu_timing.queue == nullptr) {
        std::uint64_t frequency{};
        if (FAILED(queue->GetTimestampFrequency(&frequency)) || frequency == 0U) {
            ReleaseSRWLockExclusive(&gpu_timing_lock);
            return;
        }
        gpu_timing.queue = queue;
        gpu_timing.timestamp_frequency = frequency;
    } else if (gpu_timing.queue != queue) {
        ReleaseSRWLockExclusive(&gpu_timing_lock);
        return;
    }

    bool has_timing{};
    const auto fence_value = gpu_timing.next_fence_value + 1U;
    for (auto& record : gpu_timing.records) {
        if (record.state != 1U) {
            continue;
        }
        for (UINT index{}; index < command_list_count; ++index) {
            if (record.command_list == command_lists[index]) {
                record.state = 2U;
                record.fence_value = fence_value;
                has_timing = true;
                break;
            }
        }
    }
    if (has_timing) {
        if (SUCCEEDED(queue->Signal(gpu_timing.fence, fence_value))) {
            gpu_timing.next_fence_value = fence_value;
            // CPU/GPU clock calibration is sampled only for exact tagged
            // renders, AFTER the GPU submission. No CPU waiting on a fence.
            bool sample_calibration{};
            for (const auto& record : gpu_timing.records) {
                if (record.state == 2U && record.fence_value == fence_value &&
                    record.fg_input_diag_sampled) sample_calibration = true;
            }
            if (sample_calibration) {
                std::uint64_t gpu_clock{}, qpc_clock{};
                const bool calibrated = SUCCEEDED(queue->GetClockCalibration(&gpu_clock, &qpc_clock));
                for (auto& record : gpu_timing.records) {
                    if (record.state == 2U && record.fence_value == fence_value &&
                        record.fg_input_diag_sampled) {
                        record.fg_input_clock_valid = calibrated;
                        record.fg_input_calibration_gpu = gpu_clock;
                        record.fg_input_calibration_qpc = qpc_clock;
                    }
                }
            }
        } else {
            for (auto& record : gpu_timing.records) {
                if (record.state == 2U && record.fence_value == fence_value) {
                    record = {};
                }
            }
        }
    }
    ReleaseSRWLockExclusive(&gpu_timing_lock);
}

[[nodiscard]] bool ngx_succeeded(const NgxResult result) noexcept {
    return (result & 0xFFF00000U) != 0xBAD00000U;
}

[[nodiscard]] bool sl_type_equals(
    const SlStructType& left,
    const SlStructType& right
) noexcept {
    return std::memcmp(&left, &right, sizeof(left)) == 0;
}

[[nodiscard]] ResourceSnapshot describe_sl_resource(
    const SlResource* const resource
) noexcept {
    ResourceSnapshot result{};
    if (resource == nullptr || resource->native == nullptr ||
        resource->type != SlResourceType::texture_2d) {
        return result;
    }
    result.resource = static_cast<ID3D12Resource*>(resource->native);
    result.width = resource->width;
    result.height = resource->height;
    result.format = resource->native_format;
    if (result.width == 0U || result.height == 0U || result.format == 0U) {
        const auto description = result.resource->GetDesc();
        result.width = description.Width;
        result.height = description.Height;
        result.format = static_cast<std::uint32_t>(description.Format);
    }
    return result;
}

[[nodiscard]] SlTagSnapshot snapshot_sl_tag(
    const SlResourceTag& tag
) noexcept {
    SlTagSnapshot result{};
    result.present = tag.resource != nullptr && tag.resource->native != nullptr;
    result.resource = describe_sl_resource(tag.resource);
    result.state = tag.resource == nullptr ? 0xFFFFFFFFU : tag.resource->state;
    result.extent = tag.extent;
    return result;
}

void remember_sl_tag(const SlResourceTag& tag) noexcept {
    if (tag.type >= latest_sl_tags.size()) {
        return;
    }
    const auto snapshot = snapshot_sl_tag(tag);
    AcquireSRWLockExclusive(&sl_tag_lock);
    latest_sl_tags[tag.type] = snapshot;
    ReleaseSRWLockExclusive(&sl_tag_lock);
}

void observe_sl_tag_pointer(const void* const pointer) noexcept {
    if (pointer == nullptr) {
        return;
    }
    const auto* const base = static_cast<const SlBaseStructure*>(pointer);
    if (!sl_type_equals(base->struct_type, sl_resource_tag_type)) {
        return;
    }
    remember_sl_tag(*static_cast<const SlResourceTag*>(pointer));
}

void observe_sl_tag_array(
    const void* const tags,
    const std::uint32_t count
) noexcept {
    if (tags == nullptr) {
        return;
    }
    const auto* const typed_tags = static_cast<const SlResourceTag*>(tags);
    for (std::uint32_t index{}; index < count; ++index) {
        remember_sl_tag(typed_tags[index]);
    }
}

void cache_sl_tag_array(
    const void* const viewport,
    const void* const tags,
    const std::uint32_t count
) noexcept {
    if (viewport == nullptr || tags == nullptr) {
        return;
    }
    const auto* const typed_tags = static_cast<const SlResourceTag*>(tags);
    AcquireSRWLockExclusive(&sl_tag_lock);
    cached_sl_viewport = *static_cast<const SlViewportHandle*>(viewport);
    cached_sl_viewport.next = nullptr;
    has_cached_sl_viewport = true;
    for (std::uint32_t index{}; index < count; ++index) {
        const auto& source = typed_tags[index];
        if (source.type >= cached_sl_tags.size() || source.resource == nullptr) {
            continue;
        }
        auto& destination = cached_sl_tags[source.type];
        destination.present = true;
        destination.resource = *source.resource;
        destination.tag = source;
        destination.tag.next = nullptr;
        destination.tag.resource = &destination.resource;
    }
    ReleaseSRWLockExclusive(&sl_tag_lock);
}

[[nodiscard]] bool sl_tag_shape_equal(
    const SlTagSnapshot& left,
    const SlTagSnapshot& right
) noexcept {
    return left.present == right.present &&
        left.resource.width == right.resource.width &&
        left.resource.height == right.resource.height &&
        left.resource.format == right.resource.format &&
        left.state == right.state &&
        std::memcmp(&left.extent, &right.extent, sizeof(left.extent)) == 0;
}

void emit_sl_contract(const std::uint32_t feature) noexcept {
    if (!performance_diagnostics_enabled()) return;
    SlContractSnapshot snapshot{};
    snapshot.feature = feature;
    AcquireSRWLockShared(&sl_tag_lock);
    snapshot.color = latest_sl_tags[sl_tag_scaling_input];
    snapshot.depth = latest_sl_tags[sl_tag_depth];
    snapshot.motion = latest_sl_tags[sl_tag_motion_vectors];
    snapshot.output = latest_sl_tags[sl_tag_scaling_output];
    ReleaseSRWLockShared(&sl_tag_lock);

    bool changed{};
    AcquireSRWLockExclusive(&sl_tag_lock);
    changed = !has_last_sl_contract ||
        snapshot.feature != last_sl_contract.feature ||
        !sl_tag_shape_equal(snapshot.color, last_sl_contract.color) ||
        !sl_tag_shape_equal(snapshot.depth, last_sl_contract.depth) ||
        !sl_tag_shape_equal(snapshot.motion, last_sl_contract.motion) ||
        !sl_tag_shape_equal(snapshot.output, last_sl_contract.output);
    if (changed) {
        last_sl_contract = snapshot;
        has_last_sl_contract = true;
    }
    ReleaseSRWLockExclusive(&sl_tag_lock);
    if (!changed) {
        return;
    }

    const auto log_tag = [](const SlTagSnapshot& tag) {
        struct Result {
            unsigned long long width;
            unsigned int height;
            unsigned int format;
            unsigned int state;
            unsigned int left;
            unsigned int top;
            unsigned int extent_width;
            unsigned int extent_height;
        } result{};
        result.width = static_cast<unsigned long long>(tag.resource.width);
        result.height = tag.resource.height;
        result.format = tag.resource.format;
        result.state = tag.state;
        result.left = tag.extent.left;
        result.top = tag.extent.top;
        result.extent_width = tag.extent.width;
        result.extent_height = tag.extent.height;
        return result;
    };
    const auto color = log_tag(snapshot.color);
    const auto depth = log_tag(snapshot.depth);
    const auto motion = log_tag(snapshot.motion);
    const auto output = log_tag(snapshot.output);
    emit(
        "streamline dlss contract feature=%u "
        "color=%llux%u/f%u/s%u@%u,%u+%ux%u "
        "depth=%llux%u/f%u/s%u@%u,%u+%ux%u "
        "motion=%llux%u/f%u/s%u@%u,%u+%ux%u "
        "output=%llux%u/f%u/s%u@%u,%u+%ux%u",
        snapshot.feature,
        color.width, color.height, color.format, color.state,
        color.left, color.top, color.extent_width, color.extent_height,
        depth.width, depth.height, depth.format, depth.state,
        depth.left, depth.top, depth.extent_width, depth.extent_height,
        motion.width, motion.height, motion.format, motion.state,
        motion.left, motion.top, motion.extent_width, motion.extent_height,
        output.width, output.height, output.format, output.state,
        output.left, output.top, output.extent_width, output.extent_height
    );
}

void observe_sl_constants(const void* const values) noexcept {
    if (values == nullptr) {
        return;
    }
    const auto& constants = *static_cast<const SlConstants*>(values);
    SlConstantSnapshot snapshot{};
    snapshot.jitter = constants.jitter_offset;
    snapshot.motion_vector_scale = constants.motion_vector_scale;
    snapshot.depth_inverted = constants.depth_inverted;
    snapshot.camera_motion_included = constants.camera_motion_included;
    snapshot.motion_vectors_3d = constants.motion_vectors_3d;
    snapshot.motion_vectors_dilated = constants.motion_vectors_dilated;
    snapshot.motion_vectors_jittered = constants.motion_vectors_jittered;
    snapshot.reset = constants.reset;

    bool changed{};
    AcquireSRWLockExclusive(&sl_tag_lock);
    latest_sl_constants = snapshot;
    has_sl_constants = true;
    latest_sl_constants_full = constants;
    latest_sl_constants_full.next = nullptr;
    has_sl_constants_full = true;
    changed = !has_logged_sl_constants ||
        snapshot.motion_vector_scale.x !=
            last_logged_sl_constants.motion_vector_scale.x ||
        snapshot.motion_vector_scale.y !=
            last_logged_sl_constants.motion_vector_scale.y ||
        snapshot.depth_inverted !=
            last_logged_sl_constants.depth_inverted ||
        snapshot.camera_motion_included !=
            last_logged_sl_constants.camera_motion_included ||
        snapshot.motion_vectors_3d !=
            last_logged_sl_constants.motion_vectors_3d ||
        snapshot.motion_vectors_dilated !=
            last_logged_sl_constants.motion_vectors_dilated ||
        snapshot.motion_vectors_jittered !=
            last_logged_sl_constants.motion_vectors_jittered;
    if (changed) {
        last_logged_sl_constants = snapshot;
        has_logged_sl_constants = true;
    }
    ReleaseSRWLockExclusive(&sl_tag_lock);
    if (changed) {
        emit(
            "streamline constants jitter=%.6f,%.6f mvecScale=%.9f,%.9f "
            "depthInverted=%u cameraMotion=%u mvec3d=%u "
            "mvecDilated=%u mvecJittered=%u reset=%u",
            snapshot.jitter.x,
            snapshot.jitter.y,
            snapshot.motion_vector_scale.x,
            snapshot.motion_vector_scale.y,
            static_cast<unsigned int>(
                static_cast<unsigned char>(snapshot.depth_inverted)
            ),
            static_cast<unsigned int>(
                static_cast<unsigned char>(snapshot.camera_motion_included)
            ),
            static_cast<unsigned int>(
                static_cast<unsigned char>(snapshot.motion_vectors_3d)
            ),
            static_cast<unsigned int>(
                static_cast<unsigned char>(snapshot.motion_vectors_dilated)
            ),
            static_cast<unsigned int>(
                static_cast<unsigned char>(snapshot.motion_vectors_jittered)
            ),
            static_cast<unsigned int>(
                static_cast<unsigned char>(snapshot.reset)
            )
        );
    }
}

void remember_afw_contract(const void* frame, const void* viewport,
                           const void* constants, const void* tags,
                           const std::uint32_t count) noexcept {
    const auto* shared = control_block();
    ControlBlockV1 settings{};
    if (!shared || !try_read_control_snapshot(*shared, settings)) return;
    if (!is_alternating_stereo(settings.render_mode)) {
        if (settings.render_mode != static_cast<std::uint32_t>(RenderMode::mono)) return;
    }
    const auto token = frame_identity(frame);
    if (!token.valid || viewport == nullptr) return;
    const auto viewport_id = viewport_value(viewport);
    AcquireSRWLockExclusive(&afw_contract_lock);
    auto& contract = afw_contracts[token.index % afw_contracts.size()];
    if (!contract.token.valid || contract.token.index != token.index ||
        contract.token.pointer != token.pointer || contract.viewport != viewport_id) {
        contract = {};
        contract.token = {token.pointer, token.index, token.valid};
        contract.viewport = viewport_id;
        contract.viewport_handle = *static_cast<const SlViewportHandle*>(viewport);
        contract.viewport_handle.next = nullptr;
    }
    if (constants != nullptr) {
        contract.ownership = fh6::view_history::guides(native_camera_frame(frame));
        contract.constants = *static_cast<const SlConstants*>(constants);
        contract.constants.next = nullptr;
        contract.has_constants = true;
    }
    for (std::uint32_t index{}; tags != nullptr && index < count; ++index) {
        const auto& tag = static_cast<const SlResourceTag*>(tags)[index];
        if (tag.type < contract.tags.size() && tag.resource != nullptr) {
            auto& cached = contract.tags[tag.type];
            cached.present = true;
            cached.resource = *tag.resource;
            cached.resource.next = nullptr;
            cached.tag = tag;
            cached.tag.next = nullptr;
            cached.tag.resource = &cached.resource;
        }
        if (tag.type == sl_tag_depth) contract.depth = snapshot_sl_tag(tag);
        if (tag.type == sl_tag_motion_vectors) contract.motion = snapshot_sl_tag(tag);
        if (tag.type == sl_tag_scaling_input) contract.color = snapshot_sl_tag(tag);
    }
    contract.has_tags = contract.depth.present && contract.motion.present;
    ReleaseSRWLockExclusive(&afw_contract_lock);
}

void capture_pipeline_tag(ID3D12GraphicsCommandList* commands, std::uint64_t render,
                          const SlCachedTag& tag, const char* label) noexcept {
    if (!tag.present || !tag.resource.native || tag.resource.state == 0xFFFFFFFFU) return;
    auto* resource = static_cast<ID3D12Resource*>(tag.resource.native);
    const auto desc = resource->GetDesc();
    const auto& e = tag.tag.extent;
    const D3D12_BOX box{e.left, e.top, 0,
        e.left + (e.width ? e.width : static_cast<UINT>(desc.Width)),
        e.top + (e.height ? e.height : desc.Height), 1};
    afw::pipeline_capture::texture(commands, render, label, resource,
        static_cast<D3D12_RESOURCE_STATES>(tag.resource.state), box);
}

bool capture_pipeline_inputs(ID3D12GraphicsCommandList* commands, const void* frame,
                             std::uint32_t viewport, AfwFrameContract& contract,
                             bool& wait_for_afw) noexcept {
    if (!commands || viewport != 0U) return false;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (SUCCEEDED(commands->GetDevice(IID_PPV_ARGS(&device))))
        afw::pipeline_capture::initialize(device.Get(), active_log_sink.load(std::memory_order_acquire));
    afw::pipeline_capture::drain();
    const auto camera = native_camera_frame(frame);
    ControlBlockV1 settings{};
    const auto* shared = control_block();
    if (!shared || !try_read_control_snapshot(*shared, settings)) return false;
    const bool enabled = settings.game_state == static_cast<std::uint32_t>(GameState::driving) &&
        settings.runtime_state == static_cast<std::uint32_t>(RuntimeState::rendering) &&
        (is_alternating_stereo(settings.render_mode) ||
         settings.render_mode == static_cast<std::uint32_t>(RenderMode::mono));
    wait_for_afw = settings.render_mode == static_cast<std::uint32_t>(RenderMode::alternate_frame_warping);
    // Queue late hotkey presses for the next camera, before native shadow work.
    afw::pipeline_capture::frame(camera, enabled, false);
    if (!afw::pipeline_capture::matches(camera.render_id) || !camera.token.valid) return false;
    AcquireSRWLockShared(&afw_contract_lock);
    contract = afw_contracts[camera.token.index % afw_contracts.size()];
    ReleaseSRWLockShared(&afw_contract_lock);
    if (!contract.has_constants || contract.viewport != viewport ||
        contract.token.pointer != camera.token.pointer || contract.token.index != camera.token.index) return false;
    // Tokenless tags are consumed only at the matching game viewport's evaluation.
    AcquireSRWLockShared(&sl_tag_lock);
    if (has_cached_sl_viewport && cached_sl_viewport.value == viewport) {
        for (std::size_t type{}; type < contract.tags.size(); ++type)
            if (!contract.tags[type].present) contract.tags[type] = cached_sl_tags[type];
    }
    ReleaseSRWLockShared(&sl_tag_lock);
    for (auto& tag : contract.tags) tag.tag.resource = &tag.resource;
    if (contract.tags[sl_tag_scaling_output].present) {
        auto* output = static_cast<ID3D12Resource*>(contract.tags[sl_tag_scaling_output].resource.native);
        if (output) { const auto desc = output->GetDesc();
            afw::pipeline_capture::configure(camera.render_id, static_cast<unsigned>(desc.Width), desc.Height); }
    }
    afw::pipeline_capture::bytes(camera.render_id, "capture-render-mode", &settings.render_mode, sizeof(settings.render_mode));
    afw::pipeline_capture::bytes(camera.render_id, "native-streamline-guides-constants", &contract.constants, sizeof(contract.constants));
    capture_pipeline_tag(commands, camera.render_id, contract.tags[sl_tag_scaling_input], "native-color-before-dlss");
    capture_pipeline_tag(commands, camera.render_id, contract.tags[sl_tag_depth], "native-depth-before-dlss");
    capture_pipeline_tag(commands, camera.render_id, contract.tags[sl_tag_motion_vectors], "native-motion-before-dlss");
    return true;
}

bool stereo_dlss_requested() noexcept {
    const auto* shared = control_block();
    ControlBlockV1 settings{};
    return shared && try_read_control_snapshot(*shared, settings) &&
        is_alternating_stereo(settings.render_mode) &&
        settings.game_state == static_cast<std::uint32_t>(GameState::driving);
}

bool read_stereo_dlss_contract(const void* frame, const std::uint32_t viewport,
                              AfwFrameContract& contract) noexcept {
    if (!stereo_dlss_requested()) return false;
    const auto token = frame_identity(frame);
    const auto camera = token_camera_identity(frame);
    if (!token.valid || !camera.present || camera.camera_sequence == 0U ||
        (camera.flags & static_cast<std::uint32_t>(FrameCameraFlags::pose_valid)) == 0U ||
        (camera.flags & static_cast<std::uint32_t>(FrameCameraFlags::stereo)) == 0U ||
        (camera.view != static_cast<std::uint32_t>(FrameEye::left) &&
         camera.view != static_cast<std::uint32_t>(FrameEye::right))) return false;
    AcquireSRWLockShared(&afw_contract_lock);
    contract = afw_contracts[token.index % afw_contracts.size()];
    ReleaseSRWLockShared(&afw_contract_lock);
    if (!contract.has_constants || !contract.token.valid ||
        contract.ownership.interval == fh6::view_history::MotionInterval::unavailable ||
        !contract.ownership.camera.found ||
        contract.ownership.camera.render_id != camera.render_id ||
        contract.ownership.camera.camera_sequence != camera.camera_sequence ||
        contract.ownership.camera.eye != camera.view ||
        contract.token.pointer != token.pointer || contract.token.index != token.index ||
        contract.viewport != viewport) return false;
    // slSetTag is the legacy, tokenless path. Consume its resource snapshot
    // only at evaluation and only for the same game viewport. Constants and
    // the camera identity must always belong to the exact frame token.
    AcquireSRWLockShared(&sl_tag_lock);
    if (has_cached_sl_viewport && cached_sl_viewport.value == viewport) {
        for (std::size_t type{}; type < contract.tags.size(); ++type)
            if (!contract.tags[type].present) contract.tags[type] = cached_sl_tags[type];
    }
    ReleaseSRWLockShared(&sl_tag_lock);
    for (auto& tag : contract.tags) tag.tag.resource = &tag.resource;
    return contract.tags[sl_tag_scaling_input].present &&
        contract.tags[sl_tag_depth].present && contract.tags[sl_tag_motion_vectors].present &&
        contract.tags[sl_tag_scaling_output].present;
}

void capture_afw_contract(ID3D12GraphicsCommandList* commands,
                          const void* frame, const std::uint32_t viewport,
                          const int timing_slot) noexcept {
    auto* shared = control_block();
    ControlBlockV1 settings{};
    if (!shared || !try_read_control_snapshot(*shared, settings)) return;
    const bool fg_active=settings.render_mode == static_cast<std::uint32_t>(RenderMode::alternate_stereo_dlss_fg) &&
        settings.game_state == static_cast<std::uint32_t>(GameState::driving);
    if(!fg_active) afr_fg::retire_completed();
    if ((!fg_active && settings.render_mode != static_cast<std::uint32_t>(RenderMode::alternate_frame_warping)) ||
        settings.game_state != static_cast<std::uint32_t>(GameState::driving)) return;
    const auto token = frame_identity(frame);
    const auto camera = token_camera_identity(frame);
    if (!token.valid || !camera.present ||
        (camera.flags & static_cast<std::uint32_t>(FrameCameraFlags::stereo)) == 0U ||
        (camera.view != static_cast<std::uint32_t>(FrameEye::left) &&
         camera.view != static_cast<std::uint32_t>(FrameEye::right))) return;
    AfwFrameContract contract{};
    AcquireSRWLockShared(&afw_contract_lock);
    contract = afw_contracts[token.index % afw_contracts.size()];
    ReleaseSRWLockShared(&afw_contract_lock);
    if (!contract.token.valid || contract.token.index != token.index ||
        contract.token.pointer != token.pointer ||
        contract.viewport != viewport || !contract.has_constants) return;
    if (!contract.has_tags) {
        // Legacy slSetTag has no frame token. Its cached resources are valid
        // at this evaluation; constants must still match this exact token.
        AcquireSRWLockShared(&sl_tag_lock);
        if (has_cached_sl_viewport && cached_sl_viewport.value == viewport) {
            contract.depth = latest_sl_tags[sl_tag_depth];
            contract.motion = latest_sl_tags[sl_tag_motion_vectors];
            contract.color = latest_sl_tags[sl_tag_scaling_input];
        }
        ReleaseSRWLockShared(&sl_tag_lock);
    }
    const auto& constants = contract.constants;
    if(auto* output=static_cast<ID3D12Resource*>(contract.tags[sl_tag_scaling_output].resource.native)) {
        const auto desc=output->GetDesc();
        afw::pipeline_capture::configure(camera.render_id,static_cast<unsigned>(desc.Width),desc.Height);
    }
    afw::pipeline_capture::bytes(camera.render_id,"native-guide-ownership",&contract.ownership,sizeof(contract.ownership));
    afw::pipeline_capture::bytes(camera.render_id,"native-streamline-guides-constants",&constants,sizeof(constants));
    if (!contract.depth.present || !contract.motion.present ||
        contract.ownership.interval == fh6::view_history::MotionInterval::unavailable ||
        !contract.ownership.camera.found ||
        contract.ownership.camera.render_id != camera.render_id ||
        contract.ownership.camera.camera_sequence != camera.camera_sequence ||
        contract.ownership.camera.eye != camera.view ||
        contract.depth.state == 0xFFFFFFFFU || contract.motion.state == 0xFFFFFFFFU ||
        constants.motion_vectors_3d != 0 || constants.orthographic_projection != 0 ||
        constants.camera_motion_included > 1 || constants.depth_inverted > 1) return;
    afw::Input input{};
    input.token = {token.pointer, token.index, token.valid};
    input.render_id = camera.render_id;
    input.camera_sequence = camera.camera_sequence;
    input.history_generation = contract.ownership.generation;
    input.head_view = camera.head_view;
    input.head_view_valid = camera.head_view_valid;
    input.same_eye_motion = contract.ownership.interval == fh6::view_history::MotionInterval::same_eye;
    input.eye = camera.view == static_cast<std::uint32_t>(FrameEye::right) ? 1U : 0U;
    input.depth = contract.depth.resource.resource;
    input.motion = contract.motion.resource.resource;
    input.depth_state = static_cast<D3D12_RESOURCE_STATES>(contract.depth.state);
    input.motion_state = static_cast<D3D12_RESOURCE_STATES>(contract.motion.state);
    const auto region = [](const SlTagSnapshot& tag) noexcept {
        const auto width = tag.extent.width != 0U ? tag.extent.width
            : static_cast<std::uint32_t>(tag.resource.width);
        const auto height = tag.extent.height != 0U ? tag.extent.height : tag.resource.height;
        return D3D12_BOX{tag.extent.left, tag.extent.top, 0U,
                         tag.extent.left + width, tag.extent.top + height, 1U};
    };
    input.depth_region = region(contract.depth);
    input.motion_region = region(contract.motion);
    if(settings.render_mode == static_cast<std::uint32_t>(RenderMode::alternate_frame_warping)) {
        fh6::packed_motion::enable_barrier_observation();
        fh6::packed_motion::Capture packed;
        if (input.same_eye_motion && fh6::packed_motion::capture(commands, contract.ownership, packed)) {
            input.packed_motion = std::move(packed.resource);
            input.packed_motion_state = packed.state;
        }
    }
    if (contract.color.present && contract.color.state != 0xFFFFFFFFU) {
        input.color = contract.color.resource.resource;
        input.color_state = static_cast<D3D12_RESOURCE_STATES>(contract.color.state);
        input.color_region = region(contract.color);
    }
    std::copy_n(constants.clip_to_prev_clip.values, 16U, input.clip_to_previous.begin());
    input.invalid_motion = constants.motion_vectors_invalid_value;
    input.motion_jittered = constants.motion_vectors_jittered != 0;
    input.motion_dilated = constants.motion_vectors_dilated != 0;
    std::copy_n(constants.camera_view_to_clip.values, 16U, input.view_to_clip.begin());
    input.position = {constants.camera_position.x, constants.camera_position.y, constants.camera_position.z};
    input.right = {constants.camera_right.x, constants.camera_right.y, constants.camera_right.z};
    input.up = {constants.camera_up.x, constants.camera_up.y, constants.camera_up.z};
    input.forward = {constants.camera_forward.x, constants.camera_forward.y, constants.camera_forward.z};
    input.motion_scale = {constants.motion_vector_scale.x, constants.motion_vector_scale.y};
    input.jitter = {constants.jitter_offset.x, constants.jitter_offset.y};
    input.camera_motion_included = constants.camera_motion_included == 1;
    input.depth_inverted = constants.depth_inverted == 1;
    input.reset = constants.reset != 0 || contract.ownership.reset;
    if(settings.render_mode == static_cast<std::uint32_t>(RenderMode::alternate_stereo_dlss_fg)) {
        afr_fg::Input fg{};fg.guides=input;
        std::copy_n(constants.clip_to_prev_clip.values,16,fg.clip_to_previous.begin());
        fg.camera_near=constants.camera_near;fg.camera_far=constants.camera_far;
        fg.invalid_motion=constants.motion_vectors_invalid_value;
        fg.motion_jittered=constants.motion_vectors_jittered!=0;
        fg.motion_dilated=constants.motion_vectors_dilated!=0;
        // Sample identical render IDs in SR and FG (render % 120) so
        // timelines can be joined without relying on sampling-counter phase.
        // Disabled via XRFB_FG_INPUT_READY_DIAG=0 (no queries/calibration).
        static const bool input_diag_enabled = []() {
            wchar_t setting[8]{};
            const auto count = GetEnvironmentVariableW(L"XRFB_FG_INPUT_READY_DIAG",
                setting, static_cast<DWORD>(std::size(setting)));
            return count == 0U || setting[0] != L'0';
        }();
        const bool diag = performance_diagnostics_enabled() && input_diag_enabled && timing_slot >= 0 &&
            camera.render_id % 120U == 0U;
        ID3D12QueryHeap* timestamp_heap = diag ? gpu_timing.query_heap : nullptr;
        const UINT timestamp_index = diag ?
            static_cast<UINT>(timing_slot) * gpu_timestamps_per_slot + 6U : 0U;
        const bool captured = afr_fg::capture(commands,fg,timestamp_heap,timestamp_index);
        if (timing_slot >= 0 && captured) {
            AcquireSRWLockExclusive(&gpu_timing_lock);
            auto& record = gpu_timing.records[static_cast<std::size_t>(timing_slot)];
            record.fg_render_id = camera.render_id;
            record.fg_guide_marker = diag;
            record.fg_input_diag_sampled = diag;
            ReleaseSRWLockExclusive(&gpu_timing_lock);
        }
    } else afw::capture_inputs(commands, input);
}

[[nodiscard]] bool module_name_equals(
    const HMODULE module,
    const wchar_t* const expected
) noexcept {
    if (module == nullptr || expected == nullptr) {
        return false;
    }
    std::array<wchar_t, 32768> path{};
    const auto length = GetModuleFileNameW(
        module,
        path.data(),
        static_cast<DWORD>(path.size())
    );
    if (length == 0U || length >= path.size()) {
        return false;
    }
    const wchar_t* name = path.data();
    for (DWORD index{}; index < length; ++index) {
        if (path[index] == L'\\' || path[index] == L'/') {
            name = path.data() + index + 1U;
        }
    }
    return _wcsicmp(name, expected) == 0;
}

[[nodiscard]] bool interception_candidate(const HMODULE module) noexcept {
    return module_name_equals(module, L"forzahorizon6.exe") ||
        module_name_equals(module, L"sl.interposer.dll") ||
        module_name_equals(module, L"sl.common.dll") ||
        module_name_equals(module, L"sl.dlss.dll") ||
        module_name_equals(module, L"sl.dlss_d.dll") ||
        module_name_equals(module, L"sl.dlss_nr.dll");
}

[[nodiscard]] std::uint32_t get_ui(
    const NgxParameters* const parameters,
    const char* const name
) noexcept {
    unsigned int value{};
    if (parameters == nullptr ||
        !ngx_succeeded(parameters->Get(name, &value))) {
        return 0U;
    }
    return value;
}

[[nodiscard]] ResourceSnapshot get_resource(
    const NgxParameters* const parameters,
    const char* const name
) noexcept {
    ResourceSnapshot result{};
    if (parameters == nullptr ||
        !ngx_succeeded(parameters->Get(name, &result.resource)) ||
        result.resource == nullptr) {
        result.resource = nullptr;
        return result;
    }
    const auto description = result.resource->GetDesc();
    result.width = description.Width;
    result.height = description.Height;
    result.format = static_cast<std::uint32_t>(description.Format);
    return result;
}

[[nodiscard]] std::uint32_t feature_id_for(
    const NgxHandle* const handle
) noexcept {
    std::uint32_t result{0xFFFFFFFFU};
    AcquireSRWLockShared(&feature_lock);
    for (const auto& record : feature_records) {
        if (record.handle == handle) {
            result = record.feature_id;
            break;
        }
    }
    ReleaseSRWLockShared(&feature_lock);
    return result;
}

void remember_feature(
    const NgxHandle* const handle,
    const std::uint32_t feature_id,
    const std::uint32_t creation_flags
) noexcept {
    if (handle == nullptr) {
        return;
    }
    AcquireSRWLockExclusive(&feature_lock);
    FeatureRecord* empty{};
    for (auto& record : feature_records) {
        if (record.handle == handle) {
            record.feature_id = feature_id;
            record.creation_flags = creation_flags;
            record.motion_packed = false;
            ReleaseSRWLockExclusive(&feature_lock);
            return;
        }
        if (empty == nullptr && record.handle == nullptr) {
            empty = &record;
        }
    }
    if (empty != nullptr) {
        *empty = {handle, feature_id, creation_flags};
    }
    ReleaseSRWLockExclusive(&feature_lock);
}

void forget_feature(const NgxHandle* const handle) noexcept {
    AcquireSRWLockExclusive(&feature_lock);
    for (auto& record : feature_records) {
        if (record.handle == handle) {
            record = {};
            break;
        }
    }
    ReleaseSRWLockExclusive(&feature_lock);
}

std::uint32_t feature_creation_flags(const NgxHandle* handle) noexcept {
    std::uint32_t flags{};
    AcquireSRWLockShared(&feature_lock);
    for (const auto& record : feature_records)
        if (record.handle == handle) { flags = record.creation_flags; break; }
    ReleaseSRWLockShared(&feature_lock);
    return flags;
}

bool update_feature_motion_packing(const NgxHandle* handle, bool packed) noexcept {
    bool changed{};
    AcquireSRWLockExclusive(&feature_lock);
    for (auto& record : feature_records) {
        if (record.handle != handle) continue;
        changed = record.motion_packed != packed;
        record.motion_packed = packed;
        break;
    }
    ReleaseSRWLockExclusive(&feature_lock);
    return changed;
}

void observe_contract(
    const NgxHandle* const handle,
    const NgxParameters* const parameters
) noexcept {
    if (parameters == nullptr) {
        return;
    }
    ContractSnapshot snapshot{};
    snapshot.feature_id = feature_id_for(handle);
    snapshot.render_width = get_ui(parameters, "Width");
    snapshot.render_height = get_ui(parameters, "Height");
    snapshot.output_width = get_ui(parameters, "OutWidth");
    snapshot.output_height = get_ui(parameters, "OutHeight");
    snapshot.subrect_width = get_ui(
        parameters,
        "DLSS.Render.Subrect.Dimensions.Width"
    );
    snapshot.subrect_height = get_ui(
        parameters,
        "DLSS.Render.Subrect.Dimensions.Height"
    );
    snapshot.motion_x = get_ui(parameters, "DLSS.Input.MV.Subrect.Base.X");
    snapshot.motion_y = get_ui(parameters, "DLSS.Input.MV.Subrect.Base.Y");
    snapshot.depth_x = get_ui(parameters, "DLSS.Input.Depth.Subrect.Base.X");
    snapshot.depth_y = get_ui(parameters, "DLSS.Input.Depth.Subrect.Base.Y");
    snapshot.color_x = get_ui(parameters, "DLSS.Input.Color.Subrect.Base.X");
    snapshot.color_y = get_ui(parameters, "DLSS.Input.Color.Subrect.Base.Y");
    snapshot.output_x = get_ui(parameters, "DLSS.Output.Subrect.Base.X");
    snapshot.output_y = get_ui(parameters, "DLSS.Output.Subrect.Base.Y");
    snapshot.color = get_resource(parameters, "Color");
    snapshot.output = get_resource(parameters, "Output");
    snapshot.motion = get_resource(parameters, "MotionVectors");
    snapshot.depth = get_resource(parameters, "Depth");

    bool changed{};
    AcquireSRWLockExclusive(&contract_lock);
    changed = !has_last_contract ||
        std::memcmp(&snapshot, &last_contract, sizeof(snapshot)) != 0;
    if (changed) {
        last_contract = snapshot;
        has_last_contract = true;
    }
    ReleaseSRWLockExclusive(&contract_lock);
    if (!changed) {
        return;
    }

    emit(
        "dlss contract feature=%u render=%ux%u subrect=%ux%u output=%ux%u "
        "color=%llux%u/f%u@%u,%u depth=%llux%u/f%u@%u,%u "
        "motion=%llux%u/f%u@%u,%u target=%llux%u/f%u@%u,%u",
        snapshot.feature_id,
        snapshot.render_width,
        snapshot.render_height,
        snapshot.subrect_width,
        snapshot.subrect_height,
        snapshot.output_width,
        snapshot.output_height,
        static_cast<unsigned long long>(snapshot.color.width),
        snapshot.color.height,
        snapshot.color.format,
        snapshot.color_x,
        snapshot.color_y,
        static_cast<unsigned long long>(snapshot.depth.width),
        snapshot.depth.height,
        snapshot.depth.format,
        snapshot.depth_x,
        snapshot.depth_y,
        static_cast<unsigned long long>(snapshot.motion.width),
        snapshot.motion.height,
        snapshot.motion.format,
        snapshot.motion_x,
        snapshot.motion_y,
        static_cast<unsigned long long>(snapshot.output.width),
        snapshot.output.height,
        snapshot.output.format,
        snapshot.output_x,
        snapshot.output_y
    );
}

NgxResult hook_ngx_create_feature(
    ID3D12GraphicsCommandList* const command_list,
    const std::uint32_t feature_id,
    NgxParameters* const parameters,
    NgxHandle** const output_handle
) {
    const auto original = real_ngx_create_feature.load(
        std::memory_order_acquire
    );
    if (original == nullptr) {
        return 0xBAD00007U;
    }
    if ((feature_id == 1U || feature_id == 13U) && parameters != nullptr) {
        parameters->Set("DLSS.Enable.Output.Subrects", 1);
    }
    if (peripheral_dlaa_evaluating || stereo_dlss_evaluating) {
        return original(command_list, feature_id, parameters, output_handle);
    }
    const auto result = original(
        command_list,
        feature_id,
        parameters,
        output_handle
    );
    if (ngx_succeeded(result) && output_handle != nullptr) {
        remember_feature(*output_handle, feature_id,
            get_ui(parameters, "DLSS.Feature.Create.Flags"));
        if (feature_id == 1U || feature_id == 13U) {
            emit(
                "dlss feature created id=%u render=%ux%u output=%ux%u",
                feature_id,
                get_ui(parameters, "Width"),
                get_ui(parameters, "Height"),
                get_ui(parameters, "OutWidth"),
                get_ui(parameters, "OutHeight")
            );
        }
    }
    return result;
}

NgxResult hook_ngx_core_create_feature(
    ID3D12GraphicsCommandList* const command_list,
    const std::uint32_t feature_id,
    NgxParameters* const parameters,
    NgxHandle** const output_handle
) {
    if ((feature_id == 1U || feature_id == 13U) && parameters != nullptr) {
        parameters->Set("DLSS.Enable.Output.Subrects", 1);
    }
    if (!peripheral_dlaa_evaluating && !stereo_dlss_evaluating &&
        (feature_id == 1U || feature_id == 13U) && parameters != nullptr) {
        unsigned int creation_flags{};
        if (ngx_succeeded(parameters->Get(
                "DLSS.Feature.Create.Flags",
                &creation_flags
            ))) {
            captured_dlss_creation_flags.store(
                creation_flags,
                std::memory_order_release
            );
            captured_dlss_creation_flags_valid.store(
                true,
                std::memory_order_release
            );
            if (!dlss_creation_flags_logged.exchange(
                    true,
                    std::memory_order_acq_rel
                )) {
                emit(
                    "captured original DLSS NGX create id=%u "
                    "render=%ux%u output=%ux%u flags=0x%X quality=%u",
                    feature_id,
                    get_ui(parameters, "Width"),
                    get_ui(parameters, "Height"),
                    get_ui(parameters, "OutWidth"),
                    get_ui(parameters, "OutHeight"),
                    creation_flags,
                    get_ui(parameters, "PerfQualityValue")
                );
            }
        }
    }

    const auto original = real_ngx_core_create_feature.load(
        std::memory_order_acquire
    );
    if (original == nullptr) {
        return 0xBAD00007U;
    }
    return original(command_list, feature_id, parameters, output_handle);
}

NgxResult hook_ngx_evaluate_feature(
    ID3D12GraphicsCommandList* const command_list,
    const NgxHandle* const handle,
    const NgxParameters* const parameters,
    const NgxProgressCallback callback
) {
    const auto original = real_ngx_evaluate_feature.load(
        std::memory_order_acquire
    );
    if (original == nullptr) {
        return 0xBAD00007U;
    }
    if (peripheral_dlaa_evaluating || stereo_dlss_evaluating || streamline_dlss_evaluating) {
        return original(command_list, handle, parameters, callback);
    }
    FoveatedDlssEvaluation evaluation{};
    static_cast<void>(prepare_foveated_dlss(
        command_list,
        handle,
        parameters,
        evaluation
    ));
    const auto result = original(command_list, handle, parameters, callback);
    finish_foveated_dlss(command_list, parameters, evaluation, result);
    ngx_evaluation_count.fetch_add(1U, std::memory_order_relaxed);
    if (ngx_succeeded(result)) {
        observe_contract(handle, parameters);
    }
    return result;
}

NgxResult hook_ngx_evaluate_feature_c(
    ID3D12GraphicsCommandList* const command_list,
    const NgxHandle* const handle,
    const NgxParameters* const parameters,
    const NgxProgressCallbackC callback
) {
    const auto original = real_ngx_evaluate_feature_c.load(
        std::memory_order_acquire
    );
    if (original == nullptr) {
        return 0xBAD00007U;
    }
    if (peripheral_dlaa_evaluating || stereo_dlss_evaluating || streamline_dlss_evaluating) {
        return original(command_list, handle, parameters, callback);
    }
    FoveatedDlssEvaluation evaluation{};
    static_cast<void>(prepare_foveated_dlss(
        command_list,
        handle,
        parameters,
        evaluation
    ));
    const auto result = original(command_list, handle, parameters, callback);
    finish_foveated_dlss(command_list, parameters, evaluation, result);
    ngx_evaluation_count.fetch_add(1U, std::memory_order_relaxed);
    if (ngx_succeeded(result)) {
        observe_contract(handle, parameters);
    }
    return result;
}

NgxResult hook_ngx_release_feature(NgxHandle* const handle) {
    const auto original = real_ngx_release_feature.load(
        std::memory_order_acquire
    );
    if (original == nullptr) {
        return 0xBAD00007U;
    }
    forget_feature(handle);
    return original(handle);
}

std::uint32_t hook_sl_evaluate_feature(
    const std::uint32_t feature,
    const void* const frame,
    const void* const* const inputs,
    const std::uint32_t input_count,
    void* const command_buffer
) {
    const auto original = real_sl_evaluate_feature.load(
        std::memory_order_acquire
    );
    if (original == nullptr) {
        return 0x18U;
    }
    remember_token_camera_identity(frame);
#if XRFB_NATIVE_HISTORY_TRACE
    if (fh6::native_trace::recording()) {
        fh6::native_trace::evaluation(native_camera_frame(frame),
            evaluation_viewport(inputs, input_count), feature, command_buffer);
    }
#endif
    if (correlation_enabled.load(std::memory_order_acquire)) {
        const auto identity = frame_identity(frame);
        if (command_buffer != nullptr) {
            remember_command_list_token(
                static_cast<ID3D12CommandList*>(command_buffer),
                identity
            );
        }
        CorrelationEvent correlation{};
        correlation.kind = CorrelationEventKind::sl_evaluate;
        correlation.token_pointer = identity.pointer;
        correlation.token_index = identity.index;
        correlation.token_valid = identity.valid ? 1U : 0U;
        correlation.viewport = evaluation_viewport(inputs, input_count);
        correlation.feature_or_marker = feature;
        correlation.object0 = static_cast<std::uint64_t>(
            reinterpret_cast<std::uintptr_t>(command_buffer)
        );
        correlation.aux0 = input_count;
        enqueue_correlation_event(correlation);
    }
    for (std::uint32_t index{}; index < input_count; ++index) {
        observe_sl_tag_pointer(inputs == nullptr ? nullptr : inputs[index]);
    }
    emit_sl_contract(feature);
    auto* const timing_command_list = feature == 0U && command_buffer != nullptr
        ? static_cast<ID3D12GraphicsCommandList*>(command_buffer)
        : nullptr;
    const auto timing = timing_command_list == nullptr
        ? GpuTimingToken{}
        : begin_gpu_timing(timing_command_list);
    SlFoveatedDlssEvaluation sr_evaluation{};
    AfwFrameContract stereo_contract{};
    const auto split_history = feature == 0U && read_stereo_dlss_contract(
        frame, evaluation_viewport(inputs, input_count), stereo_contract);
    AfwFrameContract pipeline_contract{};
    bool pipeline_wait_for_afw{};
    const auto pipeline_camera = feature == 0U ? native_camera_frame(frame) : fh6::view_history::Identity{};
    const bool pipeline_active = feature == 0U && capture_pipeline_inputs(
        timing_command_list, frame, evaluation_viewport(inputs, input_count), pipeline_contract, pipeline_wait_for_afw);
    if (feature == 0U && !split_history) invalidate_stereo_dlss_history();
    if (feature == 0U) {
        capture_afw_contract(timing_command_list, frame,
                             evaluation_viewport(inputs, input_count),
                             timing.valid ? static_cast<int>(timing.slot) : -1);
        emit_sr_watchdog_post_recovery_report_if_ready();
        const auto force_full_size_frame =
            begin_sr_watchdog_recovery_if_requested();
        if (split_history || !foveated_dlss_settings().enabled) {
            refresh_dlss_options_if_needed();
        }
        if (!force_full_size_frame) {
            static_cast<void>(prepare_foveated_dlss_sl(
                timing_command_list,
                frame,
                sr_evaluation,
                split_history ? &stereo_contract : nullptr
            ));
            finish_sr_watchdog_crop_attempt(sr_evaluation.active);
        }
    }
    mark_original_dlss_begin(timing_command_list, timing);
    std::uint32_t result{};
    struct StreamlineEvaluationScope {
        bool previous{streamline_dlss_evaluating};
        explicit StreamlineEvaluationScope(bool dlss) noexcept {
            streamline_dlss_evaluating = previous || dlss;
        }
        ~StreamlineEvaluationScope() { streamline_dlss_evaluating = previous; }
    } evaluation_scope{feature == 0U};
    const auto split_evaluated = split_history && evaluate_stereo_dlss(
        timing_command_list, frame, stereo_contract, sr_evaluation, result);
    if (!split_evaluated) {
        if (split_history) {
            // The isolated viewport setup failed. The original viewport is
            // full-sized, so its result must not be composited as a crop.
            sr_evaluation.active = false;
            clear_foveated_dlss_telemetry("stereo-full-size-fallback");
        }
        if (!sr_evaluation.active) {
            restore_foveated_dlss_viewport(timing_command_list, frame, sr_evaluation);
        }
        if (pipeline_active) {
            auto tags = pipeline_contract.tags;
            if (sr_evaluation.active) {
                for (const auto& tag : sr_evaluation.tags) if (tag.resource && tag.type < tags.size())
                    tags[tag.type] = {true, *tag.resource, tag};
            }
            capture_pipeline_tag(timing_command_list, pipeline_camera.render_id,
                tags[sl_tag_scaling_input], "dlss-actual-color-input");
            capture_pipeline_tag(timing_command_list, pipeline_camera.render_id,
                tags[sl_tag_depth], "dlss-actual-depth-input");
            capture_pipeline_tag(timing_command_list, pipeline_camera.render_id,
                tags[sl_tag_motion_vectors], "dlss-actual-motion-input");
        }
        result = original(feature, frame, inputs, input_count, command_buffer);
    }
    mark_original_dlss_end(timing_command_list, timing);
    if (sr_evaluation.constants_overridden) {
        const auto set_constants = real_sl_set_constants.load(
            std::memory_order_acquire
        );
        if (set_constants != nullptr) {
            const auto restore_result = set_constants(
                &sr_evaluation.original_constants,
                frame,
                &sr_evaluation.viewport
            );
            report_constants_result(
                restored_constants_log,
                "constants restore",
                restore_result
            );
        }
    }
    finish_foveated_dlss_sl(
        timing_command_list,
        sr_evaluation,
        result
    );
    if (sr_evaluation.peripheral_output) {
        transition_resource(timing_command_list, sr_evaluation.peripheral_output,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    }
    restore_foveated_dlss_viewport(timing_command_list, frame, sr_evaluation);
    if (pipeline_active) {
        afw::shadow_capture::finish(pipeline_camera.render_id);
        afw::pipeline_capture::bytes(pipeline_camera.render_id, "dlss-evaluation-result", &result, sizeof(result));
        if (result == 0U) capture_pipeline_tag(timing_command_list, pipeline_camera.render_id,
            pipeline_contract.tags[sl_tag_scaling_output], "dlss-final-output");
        if (!pipeline_wait_for_afw)
            afw::pipeline_capture::end_frame(pipeline_camera.render_id);
    }
    mark_sr_pipeline_end(
        timing_command_list,
        timing,
        sr_evaluation.active
    );
    if (feature == 0U && command_buffer != nullptr) {
        auto* const command_list = timing_command_list;
        const auto candidate_count = nr_candidate_frame_count.fetch_add(
            1U,
            std::memory_order_relaxed
        ) + 1U;
        reset_neural_feature_if_requested();
        create_neural_feature(command_list);
        const auto evaluations_before = nr_evaluation_count.load(
            std::memory_order_relaxed
        );
        mark_neural_begin(command_list, timing);
        evaluate_neural_feature(command_list);
        const auto nr_evaluated = nr_evaluation_count.load(
            std::memory_order_relaxed
        ) != evaluations_before;
        finish_gpu_timing(command_list, timing, nr_evaluated);
        if (candidate_count % 60U == 0U &&
            nr_evaluation_state.load(std::memory_order_acquire) == 1U) {
            const auto settings = neural_settings();
            const auto region = neural_foveation_region(
                nr_gpu.width,
                nr_gpu.height,
                settings
            );
            publish_neural_status(
                DlssNrRuntimeState::active,
                0U,
                scaled_neural_extent(region.width, settings.working_scale),
                scaled_neural_extent(region.height, settings.working_scale),
                nr_evaluation_count.load(std::memory_order_relaxed)
            );
        }
    }
    const auto count = streamline_evaluation_count.fetch_add(
        1U,
        std::memory_order_relaxed
    );
    if (count == 0U) {
        emit("streamline evaluation path captured feature=%u", feature);
    }
    return result;
}

std::uint32_t hook_sl_set_tag(
    const void* const viewport,
    const void* const tags,
    const std::uint32_t tag_count,
    void* const command_buffer
) {
    const auto original = real_sl_set_tag.load(std::memory_order_acquire);
#if XRFB_NATIVE_HISTORY_TRACE
    native_trace_tags(nullptr, false, viewport, tags, tag_count, command_buffer);
#endif
    observe_sl_tag_array(tags, tag_count);
    cache_sl_tag_array(viewport, tags, tag_count);
    if (correlation_enabled.load(std::memory_order_acquire)) {
        const auto* const resources = static_cast<const SlResourceTag*>(tags);
        for (std::uint32_t index{};
             resources != nullptr && index < tag_count;
             ++index) {
            const auto& tag = resources[index];
            if (tag.type != sl_tag_scaling_input &&
                tag.type != sl_tag_scaling_output &&
                tag.type != sl_tag_backbuffer) {
                continue;
            }
            CorrelationEvent correlation{};
            correlation.kind = CorrelationEventKind::sl_tag;
            correlation.viewport = viewport_value(viewport);
            correlation.object0 = tag.resource == nullptr
                ? 0U
                : static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(
                    tag.resource->native
                ));
            correlation.object1 = static_cast<std::uint64_t>(
                reinterpret_cast<std::uintptr_t>(command_buffer)
            );
            correlation.aux0 = tag.type;
            correlation.aux1 = tag.lifecycle;
            correlation.value0 = static_cast<float>(tag.extent.left);
            correlation.value1 = static_cast<float>(tag.extent.top);
            correlation.value2 = static_cast<float>(tag.extent.width);
            correlation.value3 = static_cast<float>(tag.extent.height);
            enqueue_correlation_event(correlation);
        }
    }
    return original == nullptr
        ? 0x18U
        : original(viewport, tags, tag_count, command_buffer);
}

std::uint32_t hook_sl_set_tag_for_frame(
    const void* const frame,
    const void* const viewport,
    const void* const tags,
    const std::uint32_t tag_count,
    void* const command_buffer
) {
    const auto original = real_sl_set_tag_for_frame.load(
        std::memory_order_acquire
    );
#if XRFB_NATIVE_HISTORY_TRACE
    native_trace_tags(frame, true, viewport, tags, tag_count, command_buffer);
#endif
    observe_sl_tag_array(tags, tag_count);
    cache_sl_tag_array(viewport, tags, tag_count);
    remember_afw_contract(frame, viewport, nullptr, tags, tag_count);
    if (correlation_enabled.load(std::memory_order_acquire)) {
        const auto identity = frame_identity(frame);
        const auto* const resources = static_cast<const SlResourceTag*>(tags);
        for (std::uint32_t index{};
             resources != nullptr && index < tag_count;
             ++index) {
            const auto& tag = resources[index];
            if (tag.type != sl_tag_scaling_input &&
                tag.type != sl_tag_scaling_output &&
                tag.type != sl_tag_backbuffer) {
                continue;
            }
            CorrelationEvent correlation{};
            correlation.kind = CorrelationEventKind::sl_tag;
            correlation.token_pointer = identity.pointer;
            correlation.token_index = identity.index;
            correlation.token_valid = identity.valid ? 1U : 0U;
            correlation.viewport = viewport_value(viewport);
            correlation.object0 = tag.resource == nullptr
                ? 0U
                : static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(
                    tag.resource->native
                ));
            correlation.object1 = static_cast<std::uint64_t>(
                reinterpret_cast<std::uintptr_t>(command_buffer)
            );
            correlation.aux0 = tag.type;
            correlation.aux1 = tag.lifecycle;
            correlation.value0 = static_cast<float>(tag.extent.left);
            correlation.value1 = static_cast<float>(tag.extent.top);
            correlation.value2 = static_cast<float>(tag.extent.width);
            correlation.value3 = static_cast<float>(tag.extent.height);
            enqueue_correlation_event(correlation);
        }
    }
    return original == nullptr
        ? 0x18U
        : original(frame, viewport, tags, tag_count, command_buffer);
}

std::uint32_t hook_sl_set_constants(
    const void* const values,
    const void* const frame,
    const void* const viewport
) {
    const auto original = real_sl_set_constants.load(
        std::memory_order_acquire
    );
    if (values != nullptr) {
        fh6::view_history::commit_constants(native_camera_frame(frame), viewport_value(viewport),
            static_cast<const SlConstants*>(values)->reset != 0);
    }
#if XRFB_OBJECT_HISTORY_TRACE
    if (values != nullptr) {
        const auto* constants = static_cast<const SlConstants*>(values);
        fh6::object_trace::constants(native_camera_frame(frame), viewport_value(viewport),
            constants->clip_to_prev_clip.values, &constants->jitter_offset.x, constants->reset != 0);
    }
#endif
#if XRFB_NATIVE_HISTORY_TRACE
    if (fh6::native_trace::recording()) {
        const auto* constants = static_cast<const SlConstants*>(values);
        fh6::native_trace::constants(native_camera_frame(frame), viewport_value(viewport),
            constants ? constants->clip_to_prev_clip.values : nullptr,
            constants ? static_cast<unsigned char>(constants->reset) : 0U,
            constants ? &constants->jitter_offset.x : nullptr,
            constants ? static_cast<unsigned char>(constants->motion_vectors_jittered) : 0xFFFFFFFFU);
    }
#endif
    observe_sl_constants(values);
    remember_afw_contract(frame, viewport, values, nullptr, 0U);
    if (correlation_enabled.load(std::memory_order_acquire)) {
        const auto identity = frame_identity(frame);
        CorrelationEvent correlation{};
        correlation.kind = CorrelationEventKind::sl_constants;
        correlation.token_pointer = identity.pointer;
        correlation.token_index = identity.index;
        correlation.token_valid = identity.valid ? 1U : 0U;
        correlation.viewport = viewport_value(viewport);
        if (values != nullptr) {
            const auto& constants = *static_cast<const SlConstants*>(values);
            correlation.flags = static_cast<std::uint32_t>(
                static_cast<unsigned char>(constants.reset)
            );
            std::array<float, 28> camera_fingerprint{};
            std::copy_n(
                constants.camera_view_to_clip.values,
                16U,
                camera_fingerprint.begin()
            );
            const std::array<SlFloat3, 4> camera_vectors{
                constants.camera_position,
                constants.camera_up,
                constants.camera_right,
                constants.camera_forward,
            };
            auto fingerprint_offset = 16U;
            for (const auto& vector : camera_vectors) {
                camera_fingerprint[fingerprint_offset++] = vector.x;
                camera_fingerprint[fingerprint_offset++] = vector.y;
                camera_fingerprint[fingerprint_offset++] = vector.z;
            }
            correlation.fingerprint = fnv1a64(
                camera_fingerprint.data(),
                sizeof(camera_fingerprint)
            );
            correlation.value0 = constants.camera_view_to_clip.values[8U];
            correlation.value1 = constants.jitter_offset.x;
            correlation.value2 = constants.jitter_offset.y;
            correlation.value3 = constants.camera_position.x;
        }
        enqueue_correlation_event(correlation);
    }
    if (original == nullptr) return 0x18U;
    // The game viewport is retained as a fallback, never as alternating-eye
    // history. Also reset it on the first return to Mono/menu. Save the
    // unmodified constants above for AFW and the isolated eye evaluations.
    static std::atomic<bool> was_stereo{};
    const auto stereo = stereo_dlss_requested();
    const auto previous = was_stereo.exchange(stereo, std::memory_order_acq_rel);
    if (values != nullptr && (stereo || previous)) {
        auto fallback = *static_cast<const SlConstants*>(values);
        fallback.reset = 1;
        return original(&fallback, frame, viewport);
    }
    return original(values, frame, viewport);
}

std::uint32_t hook_sl_get_new_frame_token(
    void** const token,
    const std::uint32_t* const requested_index
) {
    const auto original = real_sl_get_new_frame_token.load(
        std::memory_order_acquire
    );
    if (original == nullptr) {
        return 0x18U;
    }
    const auto result = original(token, requested_index);
    if (correlation_enabled.load(std::memory_order_acquire)) {
        const auto identity = frame_identity(
            result == 0U && token != nullptr ? *token : nullptr
        );
        CorrelationEvent correlation{};
        correlation.kind = CorrelationEventKind::token_new;
        correlation.token_pointer = identity.pointer;
        correlation.token_index = identity.index;
        correlation.token_valid = identity.valid ? 1U : 0U;
        correlation.aux0 = requested_index == nullptr ? 0U : 1U;
        correlation.aux1 = requested_index == nullptr ? 0U : *requested_index;
        correlation.result = result;
        enqueue_correlation_event(correlation);
    }
    return result;
}

std::uint32_t hook_sl_pcl_set_marker(
    const std::uint32_t marker,
    const void* const frame
) {
    // Maintain frame ownership before the optional trace branch. Disabling
    // logging must never disable or change simulation/Present association.
    const auto identity = frame_identity(frame);
    if (marker == sl_pcl_marker::simulation_start) {
        simulation_frame_token = {identity.pointer, identity.index, identity.valid};
    } else if (marker == sl_pcl_marker::simulation_end) {
        simulation_frame_token = {};
    } else if (marker == sl_pcl_marker::present_start) {
        present_frame_token = {identity.pointer, identity.index, identity.valid};
    } else if (marker == sl_pcl_marker::present_end) {
        present_frame_token = {};
    }
    if (correlation_enabled.load(std::memory_order_acquire)) {
        CorrelationEvent correlation{};
        correlation.kind = CorrelationEventKind::sl_marker;
        correlation.token_pointer = identity.pointer;
        correlation.token_index = identity.index;
        correlation.token_valid = identity.valid ? 1U : 0U;
        correlation.feature_or_marker = marker;
        enqueue_correlation_event(correlation);
    }
    const auto original = real_sl_pcl_set_marker.load(
        std::memory_order_acquire
    );
    return original == nullptr ? 0x18U : original(marker, frame);
}

std::uint32_t hook_sl_dlss_set_options(
    const void* const viewport,
    const SlDlssOptions* const options
) {
    bool expected{};
    if (options != nullptr &&
        sl_dlss_options_logged.compare_exchange_strong(
            expected,
            true,
            std::memory_order_acq_rel
        )) {
        emit(
            "streamline dlss options version=%llu mode=%u output=%ux%u "
            "preExposure=%.6f exposureScale=%.6f hdr=%u autoExposure=%u "
            "alpha=%u presets=%u/%u/%u/%u/%u/%u",
            static_cast<unsigned long long>(options->struct_version),
            options->mode,
            options->output_width,
            options->output_height,
            options->pre_exposure,
            options->exposure_scale,
            static_cast<unsigned int>(
                static_cast<unsigned char>(options->color_buffers_hdr)
            ),
            static_cast<unsigned int>(
                static_cast<unsigned char>(options->use_auto_exposure)
            ),
            static_cast<unsigned int>(
                static_cast<unsigned char>(options->alpha_upscaling_enabled)
            ),
            options->dlaa_preset,
            options->quality_preset,
            options->balanced_preset,
            options->performance_preset,
            options->ultra_performance_preset,
            options->ultra_quality_preset
        );
    }
    const auto original = real_sl_dlss_set_options.load(
        std::memory_order_acquire
    );
    if (original == nullptr) {
        return 0x18U;
    }
    if (viewport == nullptr || options == nullptr) {
        return original(viewport, options);
    }
    SlDlssOptions overridden = *options;
    const auto settings = foveated_dlss_settings();
    const auto preset = settings.enabled
        ? settings.preset
        : requested_dlss_sr_preset();
    const auto previous_preset = applied_dlss_sr_preset.load(
        std::memory_order_acquire
    );
    const auto previous_width = applied_dlss_sr_output_width.load(
        std::memory_order_acquire
    );
    const auto previous_height = applied_dlss_sr_output_height.load(
        std::memory_order_acquire
    );
    // Preserve the dimensions requested by the game. Crop telemetry belongs
    // to the last evaluation, not the next engine view or optimal-size query.
    // Ordinary crops are applied only around their evaluation; alternating
    // eyes apply them exclusively to their private viewports.
    override_dlss_preset(overridden, preset);
    const auto result = original(viewport, &overridden);
    if (result == 0U) {
        AcquireSRWLockExclusive(&sl_dlss_options_lock);
        captured_dlss_viewport = *static_cast<const SlViewportHandle*>(viewport);
        captured_dlss_options = *options;
        captured_dlss_options.next = nullptr;
        has_captured_dlss_options = true;
        ReleaseSRWLockExclusive(&sl_dlss_options_lock);
        applied_dlss_sr_preset.store(preset, std::memory_order_release);
        applied_dlss_sr_output_width.store(
            overridden.output_width,
            std::memory_order_release
        );
        applied_dlss_sr_output_height.store(
            overridden.output_height,
            std::memory_order_release
        );
        if (previous_preset != preset ||
            previous_width != overridden.output_width ||
            previous_height != overridden.output_height) {
            emit(
                "foveated DLSS-SR applied state changed "
                "source=intercepted-slDLSSSetOptions viewport=%u "
                "requested=%ux%u "
                "previous=%ux%u/p%u applied=%ux%u/p%u",
                static_cast<const SlViewportHandle*>(viewport)->value,
                options->output_width,
                options->output_height,
                previous_width,
                previous_height,
                previous_preset,
                overridden.output_width,
                overridden.output_height,
                preset
            );
        }
    }
    return result;
}

void refresh_dlss_options_if_needed() noexcept {
    const auto requested = requested_dlss_sr_preset();
    const auto original = real_sl_dlss_set_options.load(
        std::memory_order_acquire
    );
    if (original == nullptr) {
        return;
    }
    SlViewportHandle viewport{};
    SlDlssOptions options{};
    bool captured{};
    AcquireSRWLockShared(&sl_dlss_options_lock);
    if (has_captured_dlss_options) {
        viewport = captured_dlss_viewport;
        options = captured_dlss_options;
        captured = true;
    }
    ReleaseSRWLockShared(&sl_dlss_options_lock);
    if (!captured) {
        return;
    }
    if (applied_dlss_sr_preset.load(std::memory_order_acquire) == requested &&
        applied_dlss_sr_output_width.load(std::memory_order_acquire) ==
            options.output_width &&
        applied_dlss_sr_output_height.load(std::memory_order_acquire) ==
            options.output_height) {
        return;
    }
    override_dlss_preset(options, requested);
    const auto result = original(&viewport, &options);
    if (result == 0U) {
        applied_dlss_sr_preset.store(requested, std::memory_order_release);
        applied_dlss_sr_output_width.store(
            options.output_width,
            std::memory_order_release
        );
        applied_dlss_sr_output_height.store(
            options.output_height,
            std::memory_order_release
        );
        emit(
            "foveated DLSS-SR model selection applied preset=%u",
            requested
        );
    } else {
        emit_essential(
            "foveated DLSS-SR model selection failed result=0x%08X",
            result
        );
    }
}

[[nodiscard]] bool apply_foveated_dlss_options(
    const std::uint32_t output_width,
    const std::uint32_t output_height,
    const std::uint32_t preset
) noexcept {
    if (output_width == 0U || output_height == 0U) {
        return false;
    }
    const auto previous_preset = applied_dlss_sr_preset.load(
        std::memory_order_acquire
    );
    const auto previous_width = applied_dlss_sr_output_width.load(
        std::memory_order_acquire
    );
    const auto previous_height = applied_dlss_sr_output_height.load(
        std::memory_order_acquire
    );
    if (previous_preset == preset && previous_width == output_width &&
        previous_height == output_height) {
        return true;
    }
    const auto original = real_sl_dlss_set_options.load(
        std::memory_order_acquire
    );
    if (original == nullptr) {
        return false;
    }
    SlViewportHandle viewport{};
    SlDlssOptions options{};
    bool captured{};
    AcquireSRWLockShared(&sl_dlss_options_lock);
    if (has_captured_dlss_options) {
        viewport = captured_dlss_viewport;
        options = captured_dlss_options;
        captured = true;
    }
    ReleaseSRWLockShared(&sl_dlss_options_lock);
    if (!captured) {
        return false;
    }
    options.output_width = output_width;
    options.output_height = output_height;
    override_dlss_preset(options, preset);
    emit(
        "foveated DLSS-SR region options reapply "
        "reason=applied-state-mismatch viewport=%u "
        "previous=%ux%u/p%u requested=%ux%u/p%u",
        viewport.value,
        previous_width,
        previous_height,
        previous_preset,
        output_width,
        output_height,
        preset
    );
    emit_local_video_memory_diagnostics("region-options-reapply");
    const auto result = original(&viewport, &options);
    if (result != 0U) {
        emit_essential(
            "foveated DLSS-SR region options failed output=%ux%u "
            "preset=%u result=0x%08X",
            output_width,
            output_height,
            preset,
            result
        );
        return false;
    }
    applied_dlss_sr_preset.store(preset, std::memory_order_release);
    applied_dlss_sr_output_width.store(output_width, std::memory_order_release);
    applied_dlss_sr_output_height.store(
        output_height,
        std::memory_order_release
    );
    emit(
        "foveated DLSS-SR region options applied output=%ux%u preset=%u",
        output_width,
        output_height,
        preset
    );
    return true;
}

void emit_sr_watchdog_post_recovery_report_if_ready() noexcept {
    if (!sr_watchdog_post_report_ready.exchange(
            false,
            std::memory_order_acq_rel
        )) {
        return;
    }
    emit(
        "foveated DLSS-SR watchdog post-recovery timing "
        "sample=%.3fms smoothed=%.3fms learnedBaseline=%.3fms",
        static_cast<double>(sr_watchdog_post_sample_us.load(
            std::memory_order_relaxed
        )) / 1000.0,
        static_cast<double>(sr_watchdog_post_smoothed_us.load(
            std::memory_order_relaxed
        )) / 1000.0,
        static_cast<double>(sr_watchdog_post_baseline_us.load(
            std::memory_order_relaxed
        )) / 1000.0
    );
}

[[nodiscard]] bool begin_sr_watchdog_recovery_if_requested() noexcept {
    const auto phase = sr_watchdog_recovery_phase.load(
        std::memory_order_acquire
    );
    if (phase == 0U) {
        return false;
    }
    if (!foveated_dlss_settings().enabled) {
        sr_watchdog_recovery_phase.store(0U, std::memory_order_release);
        sr_watchdog_crop_attempts.store(0U, std::memory_order_relaxed);
        emit(
            "foveated DLSS-SR watchdog recovery cancelled: feature disabled"
        );
        return false;
    }
    if (phase != 1U) {
        return false;
    }

    DlssSrWatchdogTrigger trigger{};
    AcquireSRWLockShared(&sr_watchdog_lock);
    trigger = sr_watchdog_trigger;
    ReleaseSRWLockShared(&sr_watchdog_lock);

    SlViewportHandle viewport{};
    SlDlssOptions options{};
    bool options_available{};
    AcquireSRWLockShared(&sl_dlss_options_lock);
    if (has_captured_dlss_options) {
        viewport = captured_dlss_viewport;
        options = captured_dlss_options;
        options_available = true;
    }
    ReleaseSRWLockShared(&sl_dlss_options_lock);

    SlContractSnapshot contract{};
    SlConstantSnapshot constants{};
    bool constants_available{};
    AcquireSRWLockShared(&sl_tag_lock);
    contract.feature = 0U;
    contract.color = latest_sl_tags[sl_tag_scaling_input];
    contract.depth = latest_sl_tags[sl_tag_depth];
    contract.motion = latest_sl_tags[sl_tag_motion_vectors];
    contract.output = latest_sl_tags[sl_tag_scaling_output];
    constants = latest_sl_constants;
    constants_available = has_sl_constants;
    ReleaseSRWLockShared(&sl_tag_lock);

    float shape_width{};
    float shape_height{};
    float shape_roundness{};
    std::memcpy(
        &shape_width,
        &trigger.context.width_bits,
        sizeof(shape_width)
    );
    std::memcpy(
        &shape_height,
        &trigger.context.height_bits,
        sizeof(shape_height)
    );
    std::memcpy(
        &shape_roundness,
        &trigger.context.roundness_bits,
        sizeof(shape_roundness)
    );
    const auto& observation = trigger.observation;
    const auto& context = trigger.context;
    const auto covered_percentage = context.output_width == 0U ||
            context.output_height == 0U
        ? 0.0
        : 100.0 * static_cast<double>(context.region_output_width) *
            context.region_output_height /
            (static_cast<double>(context.output_width) *
             context.output_height);
    emit(
        "foveated DLSS-SR watchdog detected persistent slowdown "
        "recovery=%u sample=%.3fms smoothed=%.3fms "
        "learnedBaseline=%.3fms threshold=%.3fms persistence=%u "
        "signature=0x%016llX",
        trigger.recovery_count,
        static_cast<double>(observation.sample_microseconds) / 1000.0,
        static_cast<double>(observation.smoothed_microseconds) / 1000.0,
        static_cast<double>(observation.baseline_microseconds) / 1000.0,
        static_cast<double>(observation.threshold_microseconds) / 1000.0,
        observation.sustained_slow_samples,
        static_cast<unsigned long long>(observation.signature)
    );
    emit_local_video_memory_diagnostics("watchdog-persistent-slowdown");
    emit(
        "foveated DLSS-SR watchdog geometry fullInput=%ux%u "
        "fullOutput=%ux%u regionInput=%ux%u regionOutput=%ux%u "
        "coverage=%.1f%% width=%.3f height=%.3f roundness=%.3f preset=%u",
        context.input_width,
        context.input_height,
        context.output_width,
        context.output_height,
        context.region_input_width,
        context.region_input_height,
        context.region_output_width,
        context.region_output_height,
        covered_percentage,
        static_cast<double>(shape_width),
        static_cast<double>(shape_height),
        static_cast<double>(shape_roundness),
        context.preset
    );
    if (options_available) {
        emit(
            "foveated DLSS-SR watchdog options viewport=%u version=%llu "
            "mode=%u originalOutput=%ux%u appliedOutput=%ux%u "
            "preExposure=%.6f exposureScale=%.6f hdr=%u "
            "autoExposure=%u alpha=%u presets=%u/%u/%u/%u/%u/%u",
            viewport.value,
            static_cast<unsigned long long>(options.struct_version),
            options.mode,
            options.output_width,
            options.output_height,
            applied_dlss_sr_output_width.load(std::memory_order_relaxed),
            applied_dlss_sr_output_height.load(std::memory_order_relaxed),
            options.pre_exposure,
            options.exposure_scale,
            static_cast<unsigned int>(
                static_cast<unsigned char>(options.color_buffers_hdr)
            ),
            static_cast<unsigned int>(
                static_cast<unsigned char>(options.use_auto_exposure)
            ),
            static_cast<unsigned int>(
                static_cast<unsigned char>(options.alpha_upscaling_enabled)
            ),
            options.dlaa_preset,
            options.quality_preset,
            options.balanced_preset,
            options.performance_preset,
            options.ultra_performance_preset,
            options.ultra_quality_preset
        );
    } else {
        emit_essential("foveated DLSS-SR watchdog options unavailable");
    }
    emit(
        "foveated DLSS-SR watchdog tags "
        "color=%llux%u/f%u/s%u@%u,%u+%ux%u "
        "depth=%llux%u/f%u/s%u@%u,%u+%ux%u "
        "motion=%llux%u/f%u/s%u@%u,%u+%ux%u "
        "output=%llux%u/f%u/s%u@%u,%u+%ux%u",
        static_cast<unsigned long long>(contract.color.resource.width),
        contract.color.resource.height,
        contract.color.resource.format,
        contract.color.state,
        contract.color.extent.left,
        contract.color.extent.top,
        contract.color.extent.width,
        contract.color.extent.height,
        static_cast<unsigned long long>(contract.depth.resource.width),
        contract.depth.resource.height,
        contract.depth.resource.format,
        contract.depth.state,
        contract.depth.extent.left,
        contract.depth.extent.top,
        contract.depth.extent.width,
        contract.depth.extent.height,
        static_cast<unsigned long long>(contract.motion.resource.width),
        contract.motion.resource.height,
        contract.motion.resource.format,
        contract.motion.state,
        contract.motion.extent.left,
        contract.motion.extent.top,
        contract.motion.extent.width,
        contract.motion.extent.height,
        static_cast<unsigned long long>(contract.output.resource.width),
        contract.output.resource.height,
        contract.output.resource.format,
        contract.output.state,
        contract.output.extent.left,
        contract.output.extent.top,
        contract.output.extent.width,
        contract.output.extent.height
    );
    if (constants_available) {
        emit(
            "foveated DLSS-SR watchdog constants jitter=%.6f,%.6f "
            "mvecScale=%.9f,%.9f depthInverted=%u cameraMotion=%u "
            "mvec3d=%u mvecDilated=%u mvecJittered=%u reset=%u",
            constants.jitter.x,
            constants.jitter.y,
            constants.motion_vector_scale.x,
            constants.motion_vector_scale.y,
            static_cast<unsigned int>(
                static_cast<unsigned char>(constants.depth_inverted)
            ),
            static_cast<unsigned int>(
                static_cast<unsigned char>(constants.camera_motion_included)
            ),
            static_cast<unsigned int>(
                static_cast<unsigned char>(constants.motion_vectors_3d)
            ),
            static_cast<unsigned int>(
                static_cast<unsigned char>(constants.motion_vectors_dilated)
            ),
            static_cast<unsigned int>(
                static_cast<unsigned char>(constants.motion_vectors_jittered)
            ),
            static_cast<unsigned int>(
                static_cast<unsigned char>(constants.reset)
            )
        );
    }

    const auto original = real_sl_dlss_set_options.load(
        std::memory_order_acquire
    );
    if (!options_available || original == nullptr) {
        sr_watchdog_recovery_phase.store(0U, std::memory_order_release);
        emit_essential(
            "foveated DLSS-SR watchdog recovery failed: "
            "captured options or slDLSSSetOptions unavailable"
        );
        return false;
    }

    const auto result = original(&viewport, &options);
    emit(
        "foveated DLSS-SR watchdog full-size options result=0x%08X "
        "output=%ux%u; forcing one diagnostic full-size frame",
        result,
        options.output_width,
        options.output_height
    );
    if (result != 0U) {
        sr_watchdog_recovery_phase.store(0U, std::memory_order_release);
        return false;
    }

    applied_dlss_sr_preset.store(0U, std::memory_order_release);
    applied_dlss_sr_output_width.store(
        options.output_width,
        std::memory_order_release
    );
    applied_dlss_sr_output_height.store(
        options.output_height,
        std::memory_order_release
    );
    last_sr_enabled.store(false, std::memory_order_release);
    invalidate_peripheral_dlaa_history();
    clear_foveated_dlss_telemetry("watchdog-full-size-diagnostic-frame");
    sr_watchdog_crop_attempts.store(0U, std::memory_order_relaxed);
    sr_watchdog_recovery_generation.fetch_add(
        1U,
        std::memory_order_acq_rel
    );
    sr_watchdog_recovery_phase.store(2U, std::memory_order_release);
    return true;
}

void finish_sr_watchdog_crop_attempt(const bool active) noexcept {
    if (sr_watchdog_recovery_phase.load(std::memory_order_acquire) != 2U) {
        return;
    }
    if (!foveated_dlss_settings().enabled) {
        sr_watchdog_recovery_phase.store(0U, std::memory_order_release);
        sr_watchdog_crop_attempts.store(0U, std::memory_order_relaxed);
        emit(
            "foveated DLSS-SR watchdog crop re-arm cancelled: "
            "feature disabled"
        );
        return;
    }
    if (active) {
        const auto generation = sr_watchdog_recovery_generation.load(
            std::memory_order_acquire
        );
        sr_watchdog_post_report_generation.store(
            generation,
            std::memory_order_release
        );
        sr_watchdog_crop_attempts.store(0U, std::memory_order_relaxed);
        sr_watchdog_recovery_phase.store(0U, std::memory_order_release);
        emit(
            "foveated DLSS-SR watchdog cropped options result=0x00000000 "
            "output=%ux%u preset=%u generation=%llu",
            applied_dlss_sr_output_width.load(std::memory_order_relaxed),
            applied_dlss_sr_output_height.load(std::memory_order_relaxed),
            applied_dlss_sr_preset.load(std::memory_order_relaxed),
            static_cast<unsigned long long>(generation)
        );
        return;
    }

    const auto attempts = sr_watchdog_crop_attempts.fetch_add(
        1U,
        std::memory_order_relaxed
    ) + 1U;
    if (attempts >= 60U) {
        sr_watchdog_recovery_phase.store(0U, std::memory_order_release);
        emit(
            "foveated DLSS-SR watchdog crop re-arm abandoned after %u "
            "frames; normal interception will continue",
            attempts
        );
    }
}

std::uint32_t hook_sl_get_feature_function(
    const std::uint32_t feature,
    const char* const name,
    void** const function
) {
    const auto original = real_sl_get_feature_function.load(
        std::memory_order_acquire
    );
    if (original == nullptr) {
        return 0x18U;
    }
    const auto result = original(feature, name, function);
    if (result == 0U && feature == 0U && name != nullptr &&
        function != nullptr && *function != nullptr &&
        std::strcmp(name, "slDLSSSetOptions") == 0) {
        if (*function != reinterpret_cast<void*>(&hook_sl_dlss_set_options)) {
            real_sl_dlss_set_options.store(
                reinterpret_cast<SlDlssSetOptionsFn>(*function),
                std::memory_order_release
            );
        }
        *function = reinterpret_cast<void*>(&hook_sl_dlss_set_options);
        emit("streamline DLSS options capture armed");
    }
    if (result == 0U && name != nullptr && function != nullptr &&
        *function != nullptr && std::strcmp(name, "slPCLSetMarker") == 0) {
        if (*function != reinterpret_cast<void*>(&hook_sl_pcl_set_marker)) {
            real_sl_pcl_set_marker.store(
                reinterpret_cast<SlPclSetMarkerFn>(*function),
                std::memory_order_release
            );
        }
        *function = reinterpret_cast<void*>(&hook_sl_pcl_set_marker);
        emit("streamline PCL marker capture armed feature=%u", feature);
    }
    return result;
}

std::uint32_t hook_sl_set_d3d_device(void* const device) {
    const auto original = real_sl_set_d3d_device.load(
        std::memory_order_acquire
    );
    if (original == nullptr) {
        return 0x18U;
    }
    const auto result = original(device);
    if (result == 0U && device != nullptr) {
        afw::pipeline_capture::initialize(static_cast<ID3D12Device*>(device),
            active_log_sink.load(std::memory_order_acquire));
        initialize_neural_runtime(static_cast<ID3D12Device*>(device));
    }
    return result;
}

[[nodiscard]] FARPROC replacement_for(
    const HMODULE target_module,
    const char* const name,
    const FARPROC original
) noexcept {
    if (target_module == nullptr || name == nullptr || original == nullptr) {
        return original;
    }
    if (module_name_equals(target_module, L"nvngx_dlss.dll")) {
        if (std::strcmp(name, "NVSDK_NGX_D3D12_CreateFeature") == 0) {
            real_ngx_create_feature.store(
                reinterpret_cast<NgxCreateFeatureFn>(original),
                std::memory_order_release
            );
            return reinterpret_cast<FARPROC>(&hook_ngx_create_feature);
        }
        if (std::strcmp(name, "NVSDK_NGX_D3D12_EvaluateFeature") == 0) {
            real_ngx_evaluate_feature.store(
                reinterpret_cast<NgxEvaluateFeatureFn>(original),
                std::memory_order_release
            );
            return reinterpret_cast<FARPROC>(&hook_ngx_evaluate_feature);
        }
        if (std::strcmp(name, "NVSDK_NGX_D3D12_EvaluateFeature_C") == 0) {
            real_ngx_evaluate_feature_c.store(
                reinterpret_cast<NgxEvaluateFeatureCFn>(original),
                std::memory_order_release
            );
            return reinterpret_cast<FARPROC>(&hook_ngx_evaluate_feature_c);
        }
        if (std::strcmp(name, "NVSDK_NGX_D3D12_ReleaseFeature") == 0) {
            real_ngx_release_feature.store(
                reinterpret_cast<NgxReleaseFeatureFn>(original),
                std::memory_order_release
            );
            return reinterpret_cast<FARPROC>(&hook_ngx_release_feature);
        }
    }
    if (module_name_equals(target_module, L"_nvngx.dll") &&
        std::strcmp(name, "NVSDK_NGX_D3D12_CreateFeature") == 0) {
        real_ngx_core_create_feature.store(
            reinterpret_cast<NgxCreateFeatureFn>(original),
            std::memory_order_release
        );
        return reinterpret_cast<FARPROC>(&hook_ngx_core_create_feature);
    }
    if (module_name_equals(target_module, L"sl.interposer.dll")) {
        if (std::strcmp(name, "slGetNewFrameToken") == 0) {
            real_sl_get_new_frame_token.store(
                reinterpret_cast<SlGetNewFrameTokenFn>(original),
                std::memory_order_release
            );
            return reinterpret_cast<FARPROC>(&hook_sl_get_new_frame_token);
        }
        if (std::strcmp(name, "slSetD3DDevice") == 0) {
            real_sl_set_d3d_device.store(
                reinterpret_cast<SlSetD3DDeviceFn>(original),
                std::memory_order_release
            );
            return reinterpret_cast<FARPROC>(&hook_sl_set_d3d_device);
        }
        if (std::strcmp(name, "slGetFeatureFunction") == 0) {
            real_sl_get_feature_function.store(
                reinterpret_cast<SlGetFeatureFunctionFn>(original),
                std::memory_order_release
            );
            return reinterpret_cast<FARPROC>(&hook_sl_get_feature_function);
        }
        if (std::strcmp(name, "slEvaluateFeature") == 0) {
            real_sl_evaluate_feature.store(
                reinterpret_cast<SlEvaluateFeatureFn>(original),
                std::memory_order_release
            );
            return reinterpret_cast<FARPROC>(&hook_sl_evaluate_feature);
        }
        if (std::strcmp(name, "slSetTag") == 0) {
            real_sl_set_tag.store(
                reinterpret_cast<SlSetTagFn>(original),
                std::memory_order_release
            );
            return reinterpret_cast<FARPROC>(&hook_sl_set_tag);
        }
        if (std::strcmp(name, "slSetTagForFrame") == 0) {
            real_sl_set_tag_for_frame.store(
                reinterpret_cast<SlSetTagForFrameFn>(original),
                std::memory_order_release
            );
            return reinterpret_cast<FARPROC>(&hook_sl_set_tag_for_frame);
        }
        if (std::strcmp(name, "slSetConstants") == 0) {
            real_sl_set_constants.store(
                reinterpret_cast<SlSetConstantsFn>(original),
                std::memory_order_release
            );
            return reinterpret_cast<FARPROC>(&hook_sl_set_constants);
        }
    }
    return original;
}

FARPROC WINAPI hook_get_proc_address(
    const HMODULE target_module,
    const LPCSTR name
) {
    const auto original = real_get_proc_address.load(std::memory_order_acquire);
    if (original == nullptr) {
        return nullptr;
    }
    const auto resolved = original(target_module, name);
    if (reinterpret_cast<std::uintptr_t>(name) <= 0xFFFFU) {
        return resolved;
    }
    return replacement_for(target_module, name, resolved);
}

[[nodiscard]] bool remember_patched_slot(
    void** const slot,
    void* const original
) noexcept {
    for (std::size_t index{}; index < patched_slot_count; ++index) {
        if (patched_slots[index].slot == slot) {
            return false;
        }
    }
    if (patched_slot_count >= patched_slots.size()) {
        return false;
    }
    patched_slots[patched_slot_count++] = {slot, original};
    return true;
}

[[nodiscard]] bool patch_slot(
    void** const slot,
    void* const replacement
) noexcept {
    if (slot == nullptr || replacement == nullptr || *slot == replacement) {
        return false;
    }
    AcquireSRWLockExclusive(&patch_lock);
    if (!remember_patched_slot(slot, *slot)) {
        ReleaseSRWLockExclusive(&patch_lock);
        return false;
    }
    DWORD previous_protection{};
    if (!VirtualProtect(
            slot,
            sizeof(*slot),
            PAGE_READWRITE,
            &previous_protection
        )) {
        --patched_slot_count;
        ReleaseSRWLockExclusive(&patch_lock);
        return false;
    }
    InterlockedExchangePointer(
        reinterpret_cast<PVOID volatile*>(slot),
        replacement
    );
    DWORD ignored{};
    VirtualProtect(slot, sizeof(*slot), previous_protection, &ignored);
    ReleaseSRWLockExclusive(&patch_lock);
    return true;
}

DWORD WINAPI hook_nr_get_module_file_name(
    const HMODULE module,
    LPWSTR const output,
    const DWORD capacity
) noexcept {
    // DLSSNR 310.8 obtains its caller from the return address and asks
    // GetModuleFileNameW for that module. The caller is CheekyRender's
    // dxgi.dll, not nvngx_dlssnr.dll itself.
    if (module == nr_proxy_module.load(std::memory_order_acquire) &&
        output != nullptr && capacity != 0U) {
        constexpr wchar_t identity[] = L"nvngx.dll";
        constexpr DWORD identity_length =
            static_cast<DWORD>(std::size(identity) - 1U);
        if (capacity <= identity_length) {
            output[0] = L'\0';
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return capacity;
        }
        std::memcpy(output, identity, sizeof(identity));
        return identity_length;
    }
    const auto original = real_nr_get_module_file_name.load(
        std::memory_order_acquire
    );
    return original == nullptr ? 0U : original(module, output, capacity);
}

[[nodiscard]] bool patch_named_import(
    const HMODULE module,
    const char* const requested_name,
    void* const replacement,
    void** const original_output
) noexcept {
    if (module == nullptr || requested_name == nullptr || replacement == nullptr) {
        return false;
    }
    auto* const image = reinterpret_cast<std::byte*>(module);
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
        return false;
    }
    const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
        image + dos->e_lfanew
    );
    if (headers->Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }
    const auto& imports = headers->OptionalHeader.DataDirectory[
        IMAGE_DIRECTORY_ENTRY_IMPORT
    ];
    if (imports.VirtualAddress == 0U) {
        return false;
    }
    auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(
        image + imports.VirtualAddress
    );
    for (; descriptor->Name != 0U; ++descriptor) {
        if (descriptor->OriginalFirstThunk == 0U ||
            descriptor->FirstThunk == 0U) {
            continue;
        }
        auto* original = reinterpret_cast<IMAGE_THUNK_DATA64*>(
            image + descriptor->OriginalFirstThunk
        );
        auto* resolved = reinterpret_cast<IMAGE_THUNK_DATA64*>(
            image + descriptor->FirstThunk
        );
        for (; original->u1.AddressOfData != 0U; ++original, ++resolved) {
            if (IMAGE_SNAP_BY_ORDINAL64(original->u1.Ordinal)) {
                continue;
            }
            const auto* const import =
                reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                    image + original->u1.AddressOfData
                );
            if (std::strcmp(
                    reinterpret_cast<const char*>(import->Name),
                    requested_name
                ) != 0) {
                continue;
            }
            auto* const slot = reinterpret_cast<void**>(&resolved->u1.Function);
            if (original_output != nullptr) {
                *original_output = *slot;
            }
            return patch_slot(slot, replacement);
        }
    }
    return false;
}

[[nodiscard]] bool proxy_directory(
    std::array<wchar_t, 32768>& output,
    HMODULE& proxy_module
) noexcept {
    HMODULE self{};
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&start_nr_interop),
            &self
        )) {
        return false;
    }
    proxy_module = self;
    const auto length = GetModuleFileNameW(
        self,
        output.data(),
        static_cast<DWORD>(output.size())
    );
    if (length == 0U || length >= output.size()) {
        return false;
    }
    for (DWORD index = length; index > 0U; --index) {
        if (output[index - 1U] == L'\\' || output[index - 1U] == L'/') {
            output[index - 1U] = L'\0';
            return true;
        }
    }
    return false;
}

void initialize_neural_runtime(
    ID3D12Device* const device
) noexcept {
    if (!neural_runtime_setup_enabled()) {
        publish_neural_status(DlssNrRuntimeState::disabled);
        return;
    }
    if (device == nullptr) {
        return;
    }

    DWORD expected{};
    if (!nr_runtime_state.compare_exchange_strong(
            expected,
            3U,
            std::memory_order_acq_rel
        )) {
        return;
    }

    std::array<wchar_t, 32768> directory{};
    HMODULE proxy_module{};
    if (!proxy_directory(directory, proxy_module)) {
        nr_runtime_state.store(2U, std::memory_order_release);
        publish_neural_status(DlssNrRuntimeState::faulted);
        emit_essential("DLSSNR runtime initialization failed: proxy directory unavailable");
        return;
    }
    nr_proxy_module.store(proxy_module, std::memory_order_release);
    std::array<wchar_t, 32768> runtime_path = directory;
    const auto directory_length = std::wcslen(runtime_path.data());
    constexpr wchar_t runtime_name[] = L"\\nvngx_dlssnr.dll";
    if (directory_length + std::size(runtime_name) > runtime_path.size()) {
        nr_runtime_state.store(2U, std::memory_order_release);
        publish_neural_status(DlssNrRuntimeState::faulted);
        emit_essential("DLSSNR runtime initialization failed: path too long");
        return;
    }
    std::memcpy(
        runtime_path.data() + directory_length,
        runtime_name,
        sizeof(runtime_name)
    );

    const auto runtime = LoadLibraryExW(
        runtime_path.data(),
        nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
            LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
    );
    if (runtime == nullptr) {
        nr_runtime_state.store(2U, std::memory_order_release);
        publish_neural_status(DlssNrRuntimeState::faulted, GetLastError());
        emit_essential(
            "DLSSNR runtime initialization failed: load error=%lu",
            GetLastError()
        );
        return;
    }
    nr_runtime_module.store(runtime, std::memory_order_release);
    void* original_get_module_file_name{};
    if (!patch_named_import(
            runtime,
            "GetModuleFileNameW",
            reinterpret_cast<void*>(&hook_nr_get_module_file_name),
            &original_get_module_file_name
        )) {
        nr_runtime_state.store(2U, std::memory_order_release);
        publish_neural_status(DlssNrRuntimeState::faulted);
        emit_essential("DLSSNR runtime initialization failed: identity hook unavailable");
        return;
    }
    real_nr_get_module_file_name.store(
        reinterpret_cast<GetModuleFileNameWFn>(original_get_module_file_name),
        std::memory_order_release
    );

    const auto core = GetModuleHandleW(L"_nvngx.dll");
    const auto signed_initialize = reinterpret_cast<NgxInitExtFn>(GetProcAddress(
        runtime,
        "NVSDK_NGX_D3D12_Init_Ext"
    ));
    const auto signed_allocate = reinterpret_cast<NgxAllocateParametersFn>(
        GetProcAddress(runtime, "NVSDK_NGX_D3D12_AllocateParameters")
    );
    const auto signed_destroy = reinterpret_cast<NgxDestroyParametersFn>(
        GetProcAddress(runtime, "NVSDK_NGX_D3D12_DestroyParameters")
    );
    const auto core_allocate = core == nullptr
        ? nullptr
        : reinterpret_cast<NgxAllocateParametersFn>(GetProcAddress(
            core,
            "NVSDK_NGX_D3D12_AllocateParameters"
        ));
    const auto core_destroy = core == nullptr
        ? nullptr
        : reinterpret_cast<NgxDestroyParametersFn>(GetProcAddress(
            core,
            "NVSDK_NGX_D3D12_DestroyParameters"
        ));
    const bool signed_parameter_api = signed_allocate != nullptr &&
        signed_destroy != nullptr;
    const auto allocate = signed_parameter_api ? signed_allocate : core_allocate;
    const auto destroy = signed_parameter_api ? signed_destroy : core_destroy;
    const auto signed_create = reinterpret_cast<NgxCreateFeatureFn>(GetProcAddress(
        runtime,
        "NVSDK_NGX_D3D12_CreateFeature"
    ));
    const auto signed_evaluate = reinterpret_cast<NgxEvaluateFeatureFn>(
        GetProcAddress(runtime, "NVSDK_NGX_D3D12_EvaluateFeature")
    );
    const auto signed_release = reinterpret_cast<NgxReleaseFeatureFn>(GetProcAddress(
        runtime,
        "NVSDK_NGX_D3D12_ReleaseFeature"
    ));
    if (signed_initialize == nullptr || allocate == nullptr || destroy == nullptr ||
        signed_create == nullptr || signed_evaluate == nullptr ||
        signed_release == nullptr) {
        nr_runtime_state.store(2U, std::memory_order_release);
        publish_neural_status(DlssNrRuntimeState::faulted);
        emit_essential("DLSSNR runtime initialization failed: incomplete NGX export set");
        return;
    }

    constexpr unsigned long long application_id = 0x0876232cULL;
    constexpr std::uint32_t ngx_sdk_version = 0x15U;
    const auto result = signed_initialize(
        application_id,
        directory.data(),
        device,
        ngx_sdk_version,
        nullptr
    );
    if (!ngx_succeeded(result)) {
        nr_runtime_state.store(2U, std::memory_order_release);
        publish_neural_status(DlssNrRuntimeState::faulted, result);
        emit_essential(
            "DLSSNR runtime initialization failed: NGX result=0x%08X",
            result
        );
        return;
    }
    nr_init_ext.store(signed_initialize, std::memory_order_release);
    nr_allocate_parameters.store(allocate, std::memory_order_release);
    nr_destroy_parameters.store(destroy, std::memory_order_release);
    nr_create_feature.store(signed_create, std::memory_order_release);
    nr_evaluate_feature.store(signed_evaluate, std::memory_order_release);
    nr_release_feature.store(signed_release, std::memory_order_release);
    nr_runtime_state.store(1U, std::memory_order_release);
    publish_neural_status(DlssNrRuntimeState::runtime_ready);
    emit_essential(
        "signed DLSSNR 310.8.0 D3D12 runtime initialized directly without "
        "ReShade; parameter allocator=%s",
        signed_parameter_api ? "signed-runtime" : "ngx-core"
    );
}

NgxResult neural_scaling_ratio_callback(
    NgxParameters* const parameters
) noexcept {
    if (parameters == nullptr) {
        return 0xBAD00005U;
    }
    float scale{1.0F};
    if (!ngx_succeeded(parameters->Get("DLSSNR.Scale", &scale))) {
        scale = 1.0F;
    }
    parameters->Set("DLSSNR.ScalingRatio", std::clamp(scale, 0.5F, 1.0F));
    return 1U;
}

void create_neural_feature(
    ID3D12GraphicsCommandList* const command_list
) noexcept {
    if (!neural_rendering_enabled()) {
        nr_was_enabled.store(false, std::memory_order_release);
        publish_neural_status(DlssNrRuntimeState::disabled);
        return;
    }
    if (command_list == nullptr ||
        nr_runtime_state.load(std::memory_order_acquire) != 1U) {
        return;
    }

    SlTagSnapshot color{};
    SlTagSnapshot depth{};
    SlTagSnapshot motion{};
    SlTagSnapshot output{};
    SlConstantSnapshot constants{};
    bool constants_available{};
    AcquireSRWLockShared(&sl_tag_lock);
    color = latest_sl_tags[sl_tag_scaling_input];
    depth = latest_sl_tags[sl_tag_depth];
    motion = latest_sl_tags[sl_tag_motion_vectors];
    output = latest_sl_tags[sl_tag_scaling_output];
    constants = latest_sl_constants;
    constants_available = has_sl_constants;
    ReleaseSRWLockShared(&sl_tag_lock);

    const auto input_width = color.extent.width != 0U
        ? color.extent.width
        : static_cast<std::uint32_t>(color.resource.width);
    const auto input_height = color.extent.height != 0U
        ? color.extent.height
        : color.resource.height;
    const auto output_width = output.extent.width != 0U
        ? output.extent.width
        : static_cast<std::uint32_t>(output.resource.width);
    const auto output_height = output.extent.height != 0U
        ? output.extent.height
        : output.resource.height;
    if (!color.present || !depth.present || !motion.present ||
        !output.present || !constants_available || input_width == 0U ||
        input_height == 0U || output_width == 0U || output_height == 0U) {
        return;
    }

    if (!captured_dlss_creation_flags_valid.load(std::memory_order_acquire)) {
        if (!dlss_creation_flags_wait_logged.exchange(
                true,
                std::memory_order_acq_rel
            )) {
            emit(
                "DLSSNR feature 18 creation deferred until the game's exact "
                "DLSS NGX create flags are captured"
            );
        }
        return;
    }

    DWORD expected{};
    if (!nr_feature_state.compare_exchange_strong(
            expected,
            3U,
            std::memory_order_acq_rel
        )) {
        return;
    }

    const auto allocate = nr_allocate_parameters.load(
        std::memory_order_acquire
    );
    const auto destroy = nr_destroy_parameters.load(
        std::memory_order_acquire
    );
    const auto create = nr_create_feature.load(std::memory_order_acquire);
    if (allocate == nullptr || destroy == nullptr || create == nullptr) {
        nr_feature_state.store(2U, std::memory_order_release);
        publish_neural_status(DlssNrRuntimeState::faulted);
        emit_essential("DLSSNR feature 18 creation failed: NGX APIs unavailable");
        return;
    }

    NgxParameters* parameters{};
    const auto allocation_result = allocate(&parameters);
    if (!ngx_succeeded(allocation_result) || parameters == nullptr) {
        nr_feature_state.store(2U, std::memory_order_release);
        publish_neural_status(
            DlssNrRuntimeState::faulted,
            allocation_result
        );
        emit_essential(
            "DLSSNR feature 18 creation failed: allocate result=0x%08X",
            allocation_result
        );
        return;
    }

    const auto settings = neural_settings();
    const auto scaling_ratio = settings.working_scale;
    const unsigned int upscaling = scaling_ratio < 0.999F ? 1U : 0U;
    const auto region = neural_foveation_region(
        output_width,
        output_height,
        settings
    );
    const auto working_width = scaled_neural_extent(
        region.width,
        scaling_ratio
    );
    const auto working_height = scaled_neural_extent(
        region.height,
        scaling_ratio
    );
    const auto creation_flags = captured_dlss_creation_flags.load(
        std::memory_order_acquire
    );
    parameters->Set("Width", input_width);
    parameters->Set("Height", input_height);
    parameters->Set("OutWidth", output_width);
    parameters->Set("OutHeight", output_height);
    parameters->Set("DLSSNR.Width", output_width);
    parameters->Set("DLSSNR.Height", output_height);
    parameters->Set("DLSSNR.InputWidth", input_width);
    parameters->Set("DLSSNR.InputHeight", input_height);
    parameters->Set("DLSSNR.OutputWidth", output_width);
    parameters->Set("DLSSNR.OutputHeight", output_height);
    parameters->Set("DLSSNR.Output.Width", output_width);
    parameters->Set("DLSSNR.Output.Height", output_height);
    parameters->Set("DLSSNR.ScalingRatio", scaling_ratio);
    parameters->Set("DLSSNR.Scale", scaling_ratio);
    parameters->Set("DLSSNR.Upscaling", upscaling);
    parameters->Set("DLSSNR.Enabled", 1U);
    parameters->Set("DLSSNR.ScalingRatio", settings.working_scale);
    parameters->Set("DLSSNR.Scale", settings.working_scale);
    parameters->Set(
        "DLSSNR.Upscaling",
        settings.working_scale < 0.999F ? 1U : 0U
    );
    parameters->Set(
        "DLSSNR.Hint.Render.Preset",
        settings.preset == 0U ? 1U : settings.preset
    );
    parameters->Set(
        "DLSSNRComputeScalingRatioCallback",
        reinterpret_cast<void*>(
            reinterpret_cast<std::uintptr_t>(&neural_scaling_ratio_callback)
        )
    );
    parameters->Set(
        "DLSSNR.Hint.Render.Preset",
        settings.preset == 0U ? 1U : settings.preset
    );
    parameters->Set("PerfQualityValue", 0U);
    parameters->Set("DLSS.Feature.Create.Flags", creation_flags);
    parameters->Set("CreationNodeMask", 1U);
    parameters->Set("VisibilityNodeMask", 1U);

    NgxHandle* handle{};
    constexpr std::uint32_t neural_feature_id = 18U;
    const auto result = create(
        command_list,
        neural_feature_id,
        parameters,
        &handle
    );
    const auto feature_release = nr_release_feature.load(std::memory_order_acquire);
    if (!ngx_succeeded(result) || handle == nullptr) {
        if (handle != nullptr && feature_release != nullptr) {
            feature_release(handle);
        }
        destroy(parameters);
        nr_feature_state.store(2U, std::memory_order_release);
        publish_neural_status(DlssNrRuntimeState::faulted, result);
        emit_essential(
            "DLSSNR feature 18 creation failed: direct=0x%08X "
            "input=%ux%u output=%ux%u flags=0x%X",
            result,
            input_width,
            input_height,
            output_width,
            output_height,
            creation_flags
        );
        return;
    }

    nr_feature_parameters = parameters;
    nr_feature_handle = handle;
    nr_feature_state.store(1U, std::memory_order_release);
    publish_neural_status(
        DlssNrRuntimeState::feature_ready,
        0U,
        working_width,
        working_height
    );
    emit(
        "DLSSNR feature 18 created path=direct input=%ux%u output=%ux%u "
        "working=%ux%u scale=%.2f flags=0x%X preset=1",
        input_width,
        input_height,
        output_width,
        output_height,
        working_width,
        working_height,
        static_cast<double>(scaling_ratio),
        creation_flags
    );
}

void transition_resource(
    ID3D12GraphicsCommandList* const command_list,
    ID3D12Resource* const resource,
    const D3D12_RESOURCE_STATES before,
    const D3D12_RESOURCE_STATES after
) noexcept {
    if (command_list == nullptr || resource == nullptr || before == after) {
        return;
    }
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    command_list->ResourceBarrier(1U, &barrier);
}

void insert_uav_barrier(
    ID3D12GraphicsCommandList* const command_list,
    ID3D12Resource* const resource
) noexcept {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = resource;
    command_list->ResourceBarrier(1U, &barrier);
}

#include "peripheral_dlaa.inl"
#include "dlss_motion_crop.inl"
#include "stereo_dlss.inl"

[[nodiscard]] bool initialize_foveated_dlss_gpu_resources(
    ID3D12GraphicsCommandList* const command_list,
    ID3D12Resource* const game_output,
    const std::uint32_t output_width,
    const std::uint32_t output_height
) noexcept {
    if (command_list == nullptr || game_output == nullptr ||
        output_width == 0U || output_height == 0U) {
        return false;
    }
    const auto output_description = game_output->GetDesc();
    if (sr_gpu_state.load(std::memory_order_acquire) == 1U) {
        return sr_gpu.output_width == output_width &&
            sr_gpu.output_height == output_height &&
            sr_gpu.output_format == output_description.Format;
    }
    DWORD expected{};
    if (!sr_gpu_state.compare_exchange_strong(
            expected,
            3U,
            std::memory_order_acq_rel
        )) {
        return false;
    }

    ID3D12Device* device{};
    ID3D12Resource* dlss_output{};
    ID3D12DescriptorHeap* descriptors{};
    ID3D12RootSignature* root_signature{};
    ID3D12PipelineState* bilinear_pipeline{};
    ID3D12PipelineState* composite_pipeline{};
    ID3DBlob* bilinear_shader{};
    ID3DBlob* composite_shader{};
    ID3DBlob* shader_errors{};
    ID3DBlob* serialized_signature{};
    ID3DBlob* signature_errors{};
    const auto release_locals = [&]() noexcept {
        if (signature_errors != nullptr) signature_errors->Release();
        if (serialized_signature != nullptr) serialized_signature->Release();
        if (shader_errors != nullptr) shader_errors->Release();
        if (composite_shader != nullptr) composite_shader->Release();
        if (bilinear_shader != nullptr) bilinear_shader->Release();
        if (composite_pipeline != nullptr) composite_pipeline->Release();
        if (bilinear_pipeline != nullptr) bilinear_pipeline->Release();
        if (root_signature != nullptr) root_signature->Release();
        if (descriptors != nullptr) descriptors->Release();
        if (dlss_output != nullptr) dlss_output->Release();
        if (device != nullptr) device->Release();
    };
    const auto fail = [&](const char* const stage, const HRESULT result) noexcept {
        emit_essential(
            "foveated DLSS-SR GPU initialization failed: %s hr=0x%08X",
            stage,
            static_cast<unsigned int>(result)
        );
        release_locals();
        sr_gpu_state.store(2U, std::memory_order_release);
        return false;
    };

    auto result = command_list->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(result) || device == nullptr) {
        return fail("GetDevice", result);
    }
    if (output_description.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        output_description.MipLevels != 1U ||
        output_description.DepthOrArraySize != 1U ||
        output_description.SampleDesc.Count != 1U ||
        output_description.Format == DXGI_FORMAT_UNKNOWN ||
        (output_description.Flags &
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0U) {
        return fail("unsupported game output", E_INVALIDARG);
    }

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1U;
    heap.VisibleNodeMask = 1U;
    auto private_description = output_description;
    private_description.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    result = device->CreateCommittedResource(
        &heap,
        D3D12_HEAP_FLAG_NONE,
        &private_description,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        nullptr,
        IID_PPV_ARGS(&dlss_output)
    );
    if (FAILED(result)) {
        return fail("CreateCommittedResource(DLSS output)", result);
    }
    dlss_output->SetName(L"CheekyRender foveated DLSS-SR output");

    D3D12_DESCRIPTOR_HEAP_DESC descriptor_description{};
    descriptor_description.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    descriptor_description.NumDescriptors =
        sr_descriptors_per_set * sr_descriptor_set_count;
    descriptor_description.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    result = device->CreateDescriptorHeap(
        &descriptor_description,
        IID_PPV_ARGS(&descriptors)
    );
    if (FAILED(result)) {
        return fail("CreateDescriptorHeap", result);
    }

    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 2U;
    ranges[0].BaseShaderRegister = 0U;
    ranges[0].OffsetInDescriptorsFromTableStart = 0U;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1U;
    ranges[1].BaseShaderRegister = 0U;
    ranges[1].OffsetInDescriptorsFromTableStart = 0U;
    D3D12_ROOT_PARAMETER root_parameters[3]{};
    root_parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    root_parameters[0].DescriptorTable.NumDescriptorRanges = 1U;
    root_parameters[0].DescriptorTable.pDescriptorRanges = &ranges[0];
    root_parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    root_parameters[1].DescriptorTable.NumDescriptorRanges = 1U;
    root_parameters[1].DescriptorTable.pDescriptorRanges = &ranges[1];
    root_parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    root_parameters[2].Constants.ShaderRegister = 0U;
    root_parameters[2].Constants.Num32BitValues = 19U;
    D3D12_ROOT_SIGNATURE_DESC root_description{};
    root_description.NumParameters = 3U;
    root_description.pParameters = root_parameters;
    result = D3D12SerializeRootSignature(
        &root_description,
        D3D_ROOT_SIGNATURE_VERSION_1,
        &serialized_signature,
        &signature_errors
    );
    if (FAILED(result)) {
        return fail("D3D12SerializeRootSignature", result);
    }
    result = device->CreateRootSignature(
        0U,
        serialized_signature->GetBufferPointer(),
        serialized_signature->GetBufferSize(),
        IID_PPV_ARGS(&root_signature)
    );
    if (FAILED(result)) {
        return fail("CreateRootSignature", result);
    }

    constexpr char shader_source[] = R"(
Texture2D<float4> LowResolutionColor : register(t0);
Texture2D<float4> DlssColor : register(t1);
RWTexture2D<float4> GameOutput : register(u0);

cbuffer Constants : register(b0) {
    uint2 OutputSize;
    uint2 OutputOrigin;
    uint2 InputBase;
    uint2 InputSize;
    uint2 RectBase;
    uint2 RectSize;
    float ShapeWidth;
    float ShapeHeight;
    float ShapeRoundness;
    float Feather;
    uint2 DlssOrigin;
    float HeightOffset;
};

float ShapeDistance(float2 centered) {
    const float2 shape_size = max(
        float2(ShapeWidth, ShapeHeight),
        float2(0.0001, 0.0001)
    );
    const float2 scaled = abs(centered) / shape_size;
    return lerp(
        max(scaled.x, scaled.y),
        length(scaled),
        saturate(ShapeRoundness)
    );
}

float4 LoadInputBilinear(float2 position) {
    const float2 base = floor(position);
    const float2 fraction = position - base;
    const int2 minimum = int2(InputBase);
    const int2 maximum = minimum + int2(InputSize) - 1;
    const int2 p00 = clamp(int2(base), minimum, maximum);
    const int2 p10 = clamp(p00 + int2(1, 0), minimum, maximum);
    const int2 p01 = clamp(p00 + int2(0, 1), minimum, maximum);
    const int2 p11 = clamp(p00 + int2(1, 1), minimum, maximum);
    return lerp(
        lerp(LowResolutionColor.Load(int3(p00, 0)),
             LowResolutionColor.Load(int3(p10, 0)), fraction.x),
        lerp(LowResolutionColor.Load(int3(p01, 0)),
             LowResolutionColor.Load(int3(p11, 0)), fraction.x),
        fraction.y
    );
}

float2 InputPosition(uint2 local_pixel) {
    return float2(InputBase) +
        (float2(local_pixel) + 0.5) * float2(InputSize) /
        float2(OutputSize) - 0.5;
}

[numthreads(16, 16, 1)]
void BilinearMain(uint3 dispatch_id : SV_DispatchThreadID) {
    if (any(dispatch_id.xy >= OutputSize)) return;
    const uint2 output_pixel = OutputOrigin + dispatch_id.xy;
    GameOutput[output_pixel] = LoadInputBilinear(
        InputPosition(dispatch_id.xy)
    );
}

[numthreads(16, 16, 1)]
void CompositeMain(uint3 dispatch_id : SV_DispatchThreadID) {
    if (any(dispatch_id.xy >= OutputSize)) return;
    const uint2 local_pixel = dispatch_id.xy;
    const uint2 output_pixel = OutputOrigin + local_pixel;
    const float4 bilinear = LoadInputBilinear(InputPosition(local_pixel));
    const float2 centered =
        (float2(local_pixel) + 0.5) / (0.5 * float2(OutputSize)) - 1.0 +
        float2(0.0, HeightOffset * (1.0 - ShapeHeight));
    const float distance_from_center = ShapeDistance(centered);
    const float normalized_feather = Feather /
        max(0.0001, min(ShapeWidth, ShapeHeight));
    const float weight = Feather <= 0.0
        ? (distance_from_center <= 1.0 ? 1.0 : 0.0)
        : 1.0 - smoothstep(
            max(0.0, 1.0 - normalized_feather),
            1.0,
            distance_from_center
        );
    const bool inside_rect = all(output_pixel >= RectBase) &&
        all(output_pixel < RectBase + RectSize);
    if (!inside_rect || weight <= 0.0) {
        GameOutput[output_pixel] = bilinear;
        return;
    }
    const uint2 dlss_pixel = DlssOrigin + (output_pixel - RectBase);
    const float4 dlss = DlssColor.Load(int3(dlss_pixel, 0));
    GameOutput[output_pixel] = lerp(bilinear, dlss, weight);
}
)";
    result = D3DCompile(
        shader_source,
        sizeof(shader_source) - 1U,
        "CheekyRender foveated DLSS-SR",
        nullptr,
        nullptr,
        "BilinearMain",
        "cs_5_1",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0U,
        &bilinear_shader,
        &shader_errors
    );
    if (FAILED(result)) {
        return fail("D3DCompile(bilinear)", result);
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_description{};
    pipeline_description.pRootSignature = root_signature;
    pipeline_description.CS.pShaderBytecode =
        bilinear_shader->GetBufferPointer();
    pipeline_description.CS.BytecodeLength = bilinear_shader->GetBufferSize();
    result = device->CreateComputePipelineState(
        &pipeline_description,
        IID_PPV_ARGS(&bilinear_pipeline)
    );
    if (FAILED(result)) {
        return fail("CreateComputePipelineState(bilinear)", result);
    }
    if (shader_errors != nullptr) {
        shader_errors->Release();
        shader_errors = nullptr;
    }
    result = D3DCompile(
        shader_source,
        sizeof(shader_source) - 1U,
        "CheekyRender foveated DLSS-SR",
        nullptr,
        nullptr,
        "CompositeMain",
        "cs_5_1",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0U,
        &composite_shader,
        &shader_errors
    );
    if (FAILED(result)) {
        return fail("D3DCompile(composite)", result);
    }
    pipeline_description.CS.pShaderBytecode =
        composite_shader->GetBufferPointer();
    pipeline_description.CS.BytecodeLength = composite_shader->GetBufferSize();
    result = device->CreateComputePipelineState(
        &pipeline_description,
        IID_PPV_ARGS(&composite_pipeline)
    );
    if (FAILED(result)) {
        return fail("CreateComputePipelineState(composite)", result);
    }

    sr_gpu.dlss_output = dlss_output;
    sr_gpu.descriptors = descriptors;
    sr_gpu.root_signature = root_signature;
    sr_gpu.bilinear_pipeline = bilinear_pipeline;
    sr_gpu.composite_pipeline = composite_pipeline;
    sr_gpu.output_width = output_width;
    sr_gpu.output_height = output_height;
    sr_gpu.output_format = output_description.Format;
    sr_gpu.descriptor_size = device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
    );
    sr_next_descriptor_set.store(0U, std::memory_order_release);
    dlss_output = nullptr;
    descriptors = nullptr;
    root_signature = nullptr;
    bilinear_pipeline = nullptr;
    composite_pipeline = nullptr;
    release_locals();
    sr_gpu_state.store(1U, std::memory_order_release);
    emit(
        "foveated DLSS-SR GPU resources created output=%ux%u format=%u",
        output_width,
        output_height,
        static_cast<unsigned int>(output_description.Format)
    );
    return true;
}

struct FoveatedDlssConstants {
    std::uint32_t output_size[2];
    std::uint32_t output_origin[2];
    std::uint32_t input_base[2];
    std::uint32_t input_size[2];
    std::uint32_t rect_base[2];
    std::uint32_t rect_size[2];
    float shape_width;
    float shape_height;
    float shape_roundness;
    float feather;
    std::uint32_t dlss_origin[2];
    float height_offset;
};

static_assert(sizeof(FoveatedDlssConstants) == 19U * sizeof(std::uint32_t));

void dispatch_foveated_dlss_pass(
    ID3D12GraphicsCommandList* const command_list,
    ID3D12PipelineState* const pipeline,
    const FoveatedDlssConstants& constants,
    const std::uint32_t width,
    const std::uint32_t height,
    const std::uint64_t descriptor_offset
) noexcept {
    ID3D12DescriptorHeap* heaps[] = {sr_gpu.descriptors};
    command_list->SetDescriptorHeaps(1U, heaps);
    command_list->SetComputeRootSignature(sr_gpu.root_signature);
    command_list->SetPipelineState(pipeline);
    auto gpu = sr_gpu.descriptors->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += descriptor_offset;
    command_list->SetComputeRootDescriptorTable(0U, gpu);
    gpu.ptr += static_cast<std::uint64_t>(2U) * sr_gpu.descriptor_size;
    command_list->SetComputeRootDescriptorTable(1U, gpu);
    command_list->SetComputeRoot32BitConstants(
        2U,
        19U,
        &constants,
        0U
    );
    command_list->Dispatch((width + 15U) / 16U, (height + 15U) / 16U, 1U);
}

[[nodiscard]] std::uint32_t align_down(
    const std::uint32_t value,
    const std::uint32_t alignment
) noexcept {
    return value - value % alignment;
}

[[nodiscard]] std::uint32_t align_up(
    const std::uint32_t value,
    const std::uint32_t alignment
) noexcept {
    return (value + alignment - 1U) / alignment * alignment;
}

[[nodiscard]] bool prepare_foveated_dlss(
    ID3D12GraphicsCommandList* const command_list,
    const NgxHandle* const handle,
    const NgxParameters* const parameters,
    FoveatedDlssEvaluation& evaluation
) noexcept {
    const auto settings = foveated_dlss_settings();
    if (!settings.enabled) {
        last_sr_enabled.store(false, std::memory_order_release);
        return false;
    }
    if (command_list == nullptr || parameters == nullptr) {
        return false;
    }
    const auto feature_id = feature_id_for(handle);
    if (feature_id != 1U && feature_id != 13U) {
        return false;
    }
    auto* const mutable_parameters = const_cast<NgxParameters*>(parameters);
    auto* const color = get_resource(parameters, "Color").resource;
    auto* const output = get_resource(parameters, "Output").resource;
    const auto render_width = get_ui(parameters, "Width");
    const auto render_height = get_ui(parameters, "Height");
    const auto output_width = get_ui(parameters, "OutWidth");
    const auto output_height = get_ui(parameters, "OutHeight");
    if (color == nullptr || output == nullptr || color == output ||
        render_width == 0U ||
        render_height == 0U || output_width == 0U || output_height == 0U ||
        !initialize_foveated_dlss_gpu_resources(
            command_list,
            output,
            output_width,
            output_height
        )) {
        return false;
    }

    evaluation.original_output = output;
    evaluation.composite_color = color;
    evaluation.render_width = get_ui(
        parameters,
        "DLSS.Render.Subrect.Dimensions.Width"
    );
    evaluation.render_height = get_ui(
        parameters,
        "DLSS.Render.Subrect.Dimensions.Height"
    );
    if (evaluation.render_width == 0U) evaluation.render_width = render_width;
    if (evaluation.render_height == 0U) evaluation.render_height = render_height;
    evaluation.output_width = output_width;
    evaluation.output_height = output_height;
    evaluation.color_x = get_ui(parameters, "DLSS.Input.Color.Subrect.Base.X");
    evaluation.color_y = get_ui(parameters, "DLSS.Input.Color.Subrect.Base.Y");
    evaluation.composite_color_x = evaluation.color_x;
    evaluation.composite_color_y = evaluation.color_y;
    evaluation.depth_x = get_ui(parameters, "DLSS.Input.Depth.Subrect.Base.X");
    evaluation.depth_y = get_ui(parameters, "DLSS.Input.Depth.Subrect.Base.Y");
    evaluation.motion_x = get_ui(parameters, "DLSS.Input.MV.Subrect.Base.X");
    evaluation.motion_y = get_ui(parameters, "DLSS.Input.MV.Subrect.Base.Y");
    evaluation.output_x = get_ui(parameters, "DLSS.Output.Subrect.Base.X");
    evaluation.output_y = get_ui(parameters, "DLSS.Output.Subrect.Base.Y");
    evaluation.reset = get_ui(parameters, "Reset");
    evaluation.width = settings.width;
    evaluation.height = settings.height;
    evaluation.height_offset = settings.height_offset;
    evaluation.roundness = settings.roundness;
    evaluation.feather = settings.transition_width;

    const auto bound_x = std::min(1.0F, settings.width);
    const auto bound_y = std::min(1.0F, settings.height);
    auto input_base_x = static_cast<std::uint32_t>(std::floor(
        0.5F * (1.0F - bound_x) * static_cast<float>(render_width)
    ));
    auto input_base_y = static_cast<std::uint32_t>(std::floor(
        foveated_vertical_start(bound_y, settings.height_offset) * static_cast<float>(render_height)
    ));
    auto input_end_x = static_cast<std::uint32_t>(std::ceil(
        0.5F * (1.0F + bound_x) * static_cast<float>(render_width)
    ));
    auto input_end_y = static_cast<std::uint32_t>(std::ceil(
        (foveated_vertical_start(bound_y, settings.height_offset) + bound_y) * static_cast<float>(render_height)
    ));
    input_base_x = align_down(input_base_x, 8U);
    input_base_y = align_down(input_base_y, 8U);
    input_end_x = std::min(render_width, align_up(input_end_x, 8U));
    input_end_y = std::min(render_height, align_up(input_end_y, 8U));
    evaluation.input_base_x = input_base_x;
    evaluation.input_base_y = input_base_y;
    evaluation.input_width = input_end_x - input_base_x;
    evaluation.input_height = input_end_y - input_base_y;
    const auto relative_output_base_x = static_cast<std::uint32_t>(std::floor(
        static_cast<double>(input_base_x) * output_width / render_width
    ));
    const auto relative_output_base_y = static_cast<std::uint32_t>(std::floor(
        static_cast<double>(input_base_y) * output_height / render_height
    ));
    const auto relative_output_end_x = std::min(
        output_width,
        static_cast<std::uint32_t>(std::ceil(
            static_cast<double>(input_end_x) * output_width / render_width
        ))
    );
    const auto relative_output_end_y = std::min(
        output_height,
        static_cast<std::uint32_t>(std::ceil(
            static_cast<double>(input_end_y) * output_height / render_height
        ))
    );
    evaluation.output_base_x = evaluation.output_x + relative_output_base_x;
    evaluation.output_base_y = evaluation.output_y + relative_output_base_y;
    evaluation.output_rect_width =
        relative_output_end_x - relative_output_base_x;
    evaluation.output_rect_height =
        relative_output_end_y - relative_output_base_y;

    ID3D12Resource* packed_motion{};
    // NGX's low-resolution-MV creation flag is bit 1. RR and output-resolution
    // vectors retain their existing path, as in the upstream SR workaround.
    const auto creation_flags = feature_creation_flags(handle);
    if (settings.fix_motion_blur && feature_id == 1U && (creation_flags & 2U) != 0U) {
        auto* motion = get_resource(parameters, "MotionVectors").resource;
        packed_motion = prepare_dlss_motion_crop(command_list, motion,
            evaluation.motion_x + input_base_x, evaluation.motion_y + input_base_y,
            evaluation.input_width, evaluation.input_height,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (!packed_motion) return false;
        evaluation.original_motion = motion;
    }

    ID3D12Device* device{};
    auto result = command_list->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(result) || device == nullptr) {
        return false;
    }
    const auto descriptor_set = sr_next_descriptor_set.fetch_add(
        1U,
        std::memory_order_relaxed
    ) % sr_descriptor_set_count;
    evaluation.descriptor_offset =
        static_cast<std::uint64_t>(descriptor_set) *
        sr_descriptors_per_set * sr_gpu.descriptor_size;
    auto cpu = sr_gpu.descriptors->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += evaluation.descriptor_offset;
    const auto color_description = color->GetDesc();
    D3D12_SHADER_RESOURCE_VIEW_DESC color_srv{};
    color_srv.Format = color_description.Format;
    color_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    color_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    color_srv.Texture2D.MipLevels = 1U;
    device->CreateShaderResourceView(color, &color_srv, cpu);
    cpu.ptr += sr_gpu.descriptor_size;
    D3D12_SHADER_RESOURCE_VIEW_DESC dlss_srv{};
    dlss_srv.Format = sr_gpu.output_format;
    dlss_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    dlss_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    dlss_srv.Texture2D.MipLevels = 1U;
    device->CreateShaderResourceView(sr_gpu.dlss_output, &dlss_srv, cpu);
    cpu.ptr += sr_gpu.descriptor_size;
    D3D12_UNORDERED_ACCESS_VIEW_DESC output_uav{};
    output_uav.Format = sr_gpu.output_format;
    output_uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(output, nullptr, &output_uav, cpu);
    device->Release();

    std::uint32_t width_bits{};
    std::uint32_t height_bits{};
    std::uint32_t roundness_bits{};
    std::memcpy(&width_bits, &settings.width, sizeof(width_bits));
    std::memcpy(&height_bits, &settings.height, sizeof(height_bits));
    std::memcpy(&roundness_bits, &settings.roundness, sizeof(roundness_bits));
    const auto was_enabled = last_sr_enabled.exchange(
        true,
        std::memory_order_acq_rel
    );
    const auto width_changed = last_sr_width_bits.exchange(
        width_bits,
        std::memory_order_acq_rel
    ) != width_bits;
    const auto height_changed = last_sr_height_bits.exchange(
        height_bits,
        std::memory_order_acq_rel
    ) != height_bits;
    const auto roundness_changed = last_sr_roundness_bits.exchange(
        roundness_bits,
        std::memory_order_acq_rel
    ) != roundness_bits;
    const auto motion_packing_changed = update_feature_motion_packing(handle, packed_motion != nullptr);
    const auto reset = !was_enabled || width_changed || height_changed ||
        roundness_changed || motion_packing_changed;
    mutable_parameters->Set("Output", sr_gpu.dlss_output);
    mutable_parameters->Set(
        "DLSS.Render.Subrect.Dimensions.Width",
        evaluation.input_width
    );
    mutable_parameters->Set(
        "DLSS.Render.Subrect.Dimensions.Height",
        evaluation.input_height
    );
    mutable_parameters->Set(
        "DLSS.Input.Color.Subrect.Base.X",
        evaluation.color_x + input_base_x
    );
    mutable_parameters->Set(
        "DLSS.Input.Color.Subrect.Base.Y",
        evaluation.color_y + input_base_y
    );
    mutable_parameters->Set(
        "DLSS.Input.Depth.Subrect.Base.X",
        evaluation.depth_x + input_base_x
    );
    mutable_parameters->Set(
        "DLSS.Input.Depth.Subrect.Base.Y",
        evaluation.depth_y + input_base_y
    );
    mutable_parameters->Set(
        "DLSS.Input.MV.Subrect.Base.X",
        packed_motion ? 0U : evaluation.motion_x + input_base_x
    );
    mutable_parameters->Set(
        "DLSS.Input.MV.Subrect.Base.Y",
        packed_motion ? 0U : evaluation.motion_y + input_base_y
    );
    if (packed_motion) mutable_parameters->Set("MotionVectors", packed_motion);
    mutable_parameters->Set(
        "DLSS.Output.Subrect.Base.X",
        evaluation.output_base_x
    );
    mutable_parameters->Set(
        "DLSS.Output.Subrect.Base.Y",
        evaluation.output_base_y
    );
    if (reset) {
        mutable_parameters->Set("Reset", 1U);
    }
    evaluation.active = true;
    if (!sr_active_logged.exchange(true, std::memory_order_acq_rel)) {
        emit(
            "foveated DLSS-SR active input=%ux%u@%u,%u "
            "output=%ux%u@%u,%u shape=%.2fx%.2f roundness=%.2f",
            evaluation.input_width,
            evaluation.input_height,
            input_base_x,
            input_base_y,
            evaluation.output_rect_width,
            evaluation.output_rect_height,
            evaluation.output_base_x,
            evaluation.output_base_y,
            static_cast<double>(settings.width),
            static_cast<double>(settings.height),
            static_cast<double>(settings.roundness)
        );
    }
    return true;
}

void finish_foveated_dlss(
    ID3D12GraphicsCommandList* const command_list,
    const NgxParameters* const parameters,
    const FoveatedDlssEvaluation& evaluation,
    const NgxResult result
) noexcept {
    if (!evaluation.active || command_list == nullptr || parameters == nullptr) {
        return;
    }
    auto* const mutable_parameters = const_cast<NgxParameters*>(parameters);
    mutable_parameters->Set("Output", evaluation.original_output);
    if (evaluation.original_motion)
        mutable_parameters->Set("MotionVectors", evaluation.original_motion);
    mutable_parameters->Set(
        "DLSS.Render.Subrect.Dimensions.Width",
        evaluation.render_width
    );
    mutable_parameters->Set(
        "DLSS.Render.Subrect.Dimensions.Height",
        evaluation.render_height
    );
    mutable_parameters->Set("DLSS.Input.Color.Subrect.Base.X", evaluation.color_x);
    mutable_parameters->Set("DLSS.Input.Color.Subrect.Base.Y", evaluation.color_y);
    mutable_parameters->Set("DLSS.Input.Depth.Subrect.Base.X", evaluation.depth_x);
    mutable_parameters->Set("DLSS.Input.Depth.Subrect.Base.Y", evaluation.depth_y);
    mutable_parameters->Set("DLSS.Input.MV.Subrect.Base.X", evaluation.motion_x);
    mutable_parameters->Set("DLSS.Input.MV.Subrect.Base.Y", evaluation.motion_y);
    mutable_parameters->Set("DLSS.Output.Subrect.Base.X", evaluation.output_x);
    mutable_parameters->Set("DLSS.Output.Subrect.Base.Y", evaluation.output_y);
    mutable_parameters->Set("Reset", evaluation.reset);
    if (!ngx_succeeded(result)) {
        return;
    }

    insert_uav_barrier(command_list, sr_gpu.dlss_output);
    transition_resource(
        command_list,
        sr_gpu.dlss_output,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
    );
    const FoveatedDlssConstants constants{
        {evaluation.output_width, evaluation.output_height},
        {evaluation.output_x, evaluation.output_y},
        {evaluation.composite_color_x, evaluation.composite_color_y},
        {evaluation.render_width, evaluation.render_height},
        {evaluation.output_base_x, evaluation.output_base_y},
        {evaluation.output_rect_width, evaluation.output_rect_height},
        evaluation.width,
        evaluation.height,
        evaluation.roundness,
        evaluation.feather,
        {evaluation.output_base_x, evaluation.output_base_y},
        evaluation.height_offset,
    };
    dispatch_foveated_dlss_pass(
        command_list,
        sr_gpu.composite_pipeline,
        constants,
        evaluation.output_width,
        evaluation.output_height,
        evaluation.descriptor_offset
    );
    insert_uav_barrier(command_list, evaluation.original_output);
    transition_resource(
        command_list,
        sr_gpu.dlss_output,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS
    );
}

void clear_foveated_dlss_telemetry(const char* const reason) noexcept {
    bool had_telemetry{};
    const auto clear = [&had_telemetry](auto& value) {
        if (value.exchange(0U, std::memory_order_relaxed) != 0U) {
            had_telemetry = true;
        }
    };
    clear(sr_input_width);
    clear(sr_input_height);
    clear(sr_output_width);
    clear(sr_output_height);
    clear(sr_region_input_width);
    clear(sr_region_input_height);
    clear(sr_region_output_width);
    clear(sr_region_output_height);
    clear(sr_covered_percentage_bits);
    if (had_telemetry) {
        emit(
            "foveated DLSS-SR telemetry cleared reason=%s",
            reason == nullptr ? "unspecified" : reason
        );
    }
}

void publish_foveated_dlss_telemetry(
    const FoveatedDlssEvaluation& evaluation
) noexcept {
    const auto covered_percentage =
        evaluation.output_width == 0U || evaluation.output_height == 0U
        ? 0.0F
        : static_cast<float>(
            100.0 * static_cast<double>(evaluation.output_rect_width) *
            static_cast<double>(evaluation.output_rect_height) /
            (static_cast<double>(evaluation.output_width) *
             static_cast<double>(evaluation.output_height))
        );
    std::uint32_t coverage_bits{};
    std::memcpy(
        &coverage_bits,
        &covered_percentage,
        sizeof(coverage_bits)
    );
    sr_input_width.store(evaluation.render_width, std::memory_order_relaxed);
    sr_input_height.store(evaluation.render_height, std::memory_order_relaxed);
    sr_output_width.store(evaluation.output_width, std::memory_order_relaxed);
    sr_output_height.store(evaluation.output_height, std::memory_order_relaxed);
    sr_region_input_width.store(
        evaluation.input_width,
        std::memory_order_relaxed
    );
    sr_region_input_height.store(
        evaluation.input_height,
        std::memory_order_relaxed
    );
    sr_region_output_width.store(
        evaluation.output_rect_width,
        std::memory_order_relaxed
    );
    sr_region_output_height.store(
        evaluation.output_rect_height,
        std::memory_order_relaxed
    );
    sr_covered_percentage_bits.store(coverage_bits, std::memory_order_relaxed);
}

[[nodiscard]] bool prepare_foveated_dlss_sl(
    ID3D12GraphicsCommandList* const command_list,
    const void* const frame,
    SlFoveatedDlssEvaluation& evaluation,
    const AfwFrameContract* const stereo_contract
) noexcept {
    const auto settings = foveated_dlss_settings();
    if (!settings.enabled) {
        last_sr_enabled.store(false, std::memory_order_release);
        invalidate_peripheral_dlaa_history();
        sr_active_logged.store(false, std::memory_order_release);
        clear_foveated_dlss_telemetry("feature-disabled");
        return false;
    }
    if (command_list == nullptr) {
        clear_foveated_dlss_telemetry("missing-command-list");
        return false;
    }

    constexpr std::array<std::uint32_t, 4U> required_tags{
        sl_tag_scaling_input,
        sl_tag_depth,
        sl_tag_motion_vectors,
        sl_tag_scaling_output,
    };
    bool cached{};
    AcquireSRWLockShared(&sl_tag_lock);
    if (stereo_contract != nullptr || has_cached_sl_viewport) {
        cached = true;
        evaluation.viewport = stereo_contract != nullptr
            ? stereo_contract->viewport_handle : cached_sl_viewport;
        for (std::size_t index{}; index < required_tags.size(); ++index) {
            const auto& source = stereo_contract != nullptr
                ? stereo_contract->tags[required_tags[index]]
                : cached_sl_tags[required_tags[index]];
            if (!source.present) {
                cached = false;
                break;
            }
            evaluation.resources[index] = source.resource;
            evaluation.tags[index] = source.tag;
            evaluation.tags[index].resource = &evaluation.resources[index];
        }
    }
    ReleaseSRWLockShared(&sl_tag_lock);
    if (!cached) {
        clear_foveated_dlss_telemetry("missing-cached-viewport-or-tags");
        return false;
    }
    // Keep the original bindings for the ordinary game viewport. Cropped
    // bindings are temporary and must not outlive this evaluation.
    evaluation.original_resources = evaluation.resources;
    evaluation.original_tags = evaluation.tags;
    for (std::size_t index{}; index < evaluation.original_tags.size(); ++index) {
        evaluation.original_tags[index].resource = &evaluation.original_resources[index];
    }

    auto* const color_tag = &evaluation.tags[0U];
    auto* const motion_tag = &evaluation.tags[2U];
    auto* const output_tag = &evaluation.tags[3U];
    const auto color = describe_sl_resource(color_tag->resource);
    const auto motion = describe_sl_resource(motion_tag->resource);
    const auto output = describe_sl_resource(output_tag->resource);
    const auto render_width = color_tag->extent.width != 0U
        ? color_tag->extent.width
        : static_cast<std::uint32_t>(color.width);
    const auto render_height = color_tag->extent.height != 0U
        ? color_tag->extent.height
        : color.height;
    const auto output_width = output_tag->extent.width != 0U
        ? output_tag->extent.width
        : static_cast<std::uint32_t>(output.width);
    const auto output_height = output_tag->extent.height != 0U
        ? output_tag->extent.height
        : output.height;
    if (color.resource == nullptr || output.resource == nullptr ||
        color.resource == output.resource ||
        render_width == 0U || render_height == 0U || output_width == 0U ||
        output_height == 0U ||
        !initialize_foveated_dlss_gpu_resources(
            command_list,
            output.resource,
            output_width,
            output_height
        )) {
        clear_foveated_dlss_telemetry(
            "invalid-resources-or-GPU-resource-initialization-failed"
        );
        return false;
    }

    auto& gpu = evaluation.gpu;
    gpu.original_output = output.resource;
    gpu.composite_color = color.resource;
    gpu.render_width = render_width;
    gpu.render_height = render_height;
    gpu.output_width = output_width;
    gpu.output_height = output_height;
    gpu.color_x = color_tag->extent.left;
    gpu.color_y = color_tag->extent.top;
    gpu.composite_color_x = gpu.color_x;
    gpu.composite_color_y = gpu.color_y;
    gpu.output_x = output_tag->extent.left;
    gpu.output_y = output_tag->extent.top;
    gpu.width = settings.width;
    gpu.height = settings.height;
    gpu.height_offset = settings.height_offset;
    gpu.roundness = settings.roundness;
    gpu.feather = settings.transition_width;

    const auto bound_x = std::min(1.0F, settings.width);
    const auto bound_y = std::min(1.0F, settings.height);
    auto input_base_x = static_cast<std::uint32_t>(std::floor(
        0.5F * (1.0F - bound_x) * static_cast<float>(render_width)
    ));
    auto input_base_y = static_cast<std::uint32_t>(std::floor(
        foveated_vertical_start(bound_y, settings.height_offset) * static_cast<float>(render_height)
    ));
    auto input_end_x = static_cast<std::uint32_t>(std::ceil(
        0.5F * (1.0F + bound_x) * static_cast<float>(render_width)
    ));
    auto input_end_y = static_cast<std::uint32_t>(std::ceil(
        (foveated_vertical_start(bound_y, settings.height_offset) + bound_y) * static_cast<float>(render_height)
    ));
    input_base_x = align_down(input_base_x, 8U);
    input_base_y = align_down(input_base_y, 8U);
    input_end_x = std::min(render_width, align_up(input_end_x, 8U));
    input_end_y = std::min(render_height, align_up(input_end_y, 8U));
    gpu.input_base_x = input_base_x;
    gpu.input_base_y = input_base_y;
    gpu.input_width = input_end_x - input_base_x;
    gpu.input_height = input_end_y - input_base_y;
    const auto relative_output_base_x = static_cast<std::uint32_t>(std::floor(
        static_cast<double>(input_base_x) * output_width / render_width
    ));
    const auto relative_output_base_y = static_cast<std::uint32_t>(std::floor(
        static_cast<double>(input_base_y) * output_height / render_height
    ));
    const auto relative_output_end_x = std::min(
        output_width,
        static_cast<std::uint32_t>(std::ceil(
            static_cast<double>(input_end_x) * output_width / render_width
        ))
    );
    const auto relative_output_end_y = std::min(
        output_height,
        static_cast<std::uint32_t>(std::ceil(
            static_cast<double>(input_end_y) * output_height / render_height
        ))
    );
    gpu.output_base_x = gpu.output_x + relative_output_base_x;
    gpu.output_base_y = gpu.output_y + relative_output_base_y;
    gpu.output_rect_width = relative_output_end_x - relative_output_base_x;
    gpu.output_rect_height = relative_output_end_y - relative_output_base_y;
    if (stereo_contract == nullptr && !apply_foveated_dlss_options(
            gpu.output_rect_width,
            gpu.output_rect_height,
            settings.preset
        )) {
        clear_foveated_dlss_telemetry("region-options-application-failed");
        return false;
    }
    evaluation.shared_viewport_overridden = stereo_contract == nullptr;

    SlConstants original_constants{};
    bool constants_available{};
    AcquireSRWLockShared(&sl_tag_lock);
    if (stereo_contract != nullptr || has_sl_constants_full) {
        original_constants = stereo_contract != nullptr
            ? stereo_contract->constants : latest_sl_constants_full;
        constants_available = true;
    }
    ReleaseSRWLockShared(&sl_tag_lock);
    // Stereo peripheral reconstruction uses the exact same corrected motion
    // and camera history as the center, prepared by evaluate_stereo_dlss.
    if (settings.peripheral_dlaa && constants_available && stereo_contract == nullptr) {
        dispatch_peripheral_dlaa(command_list, frame, evaluation,
            original_constants, settings.peripheral_dlaa_scale);
    } else if (!settings.peripheral_dlaa || !constants_available) {
        invalidate_peripheral_dlaa_history();
    }

    const auto descriptor_set = sr_next_descriptor_set.fetch_add(
        1U,
        std::memory_order_relaxed
    ) % sr_descriptor_set_count;
    gpu.descriptor_offset = static_cast<std::uint64_t>(descriptor_set) *
        sr_descriptors_per_set * sr_gpu.descriptor_size;

    evaluation.output_resource = *output_tag->resource;
    evaluation.output_resource.native = sr_gpu.dlss_output;
    evaluation.output_resource.memory = nullptr;
    evaluation.output_resource.view = nullptr;
    evaluation.output_resource.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    evaluation.output_resource.width = output_width;
    evaluation.output_resource.height = output_height;
    for (std::size_t index{}; index < 3U; ++index) {
        auto& tag = evaluation.tags[index];
        const auto tag_width = tag.extent.width != 0U
            ? tag.extent.width
            : tag.resource == nullptr ? 0U : tag.resource->width;
        const auto tag_height = tag.extent.height != 0U
            ? tag.extent.height
            : tag.resource == nullptr ? 0U : tag.resource->height;
        if (tag_width == 0U || tag_height == 0U) {
            clear_foveated_dlss_telemetry("invalid-cropped-tag-dimensions");
            return false;
        }
        const auto crop_left = static_cast<std::uint32_t>(
            static_cast<std::uint64_t>(input_base_x) * tag_width /
            render_width
        );
        const auto crop_top = static_cast<std::uint32_t>(
            static_cast<std::uint64_t>(input_base_y) * tag_height /
            render_height
        );
        const auto crop_right = static_cast<std::uint32_t>(
            static_cast<std::uint64_t>(input_end_x) * tag_width /
            render_width
        );
        const auto crop_bottom = static_cast<std::uint32_t>(
            static_cast<std::uint64_t>(input_end_y) * tag_height /
            render_height
        );
        tag.extent.left += crop_left;
        tag.extent.top += crop_top;
        tag.extent.width = crop_right - crop_left;
        tag.extent.height = crop_bottom - crop_top;
    }
    bool packed_motion_active{};
    if (settings.fix_motion_blur && stereo_contract == nullptr &&
        constants_available && original_constants.motion_vectors_dilated == 0 &&
        motion_tag->extent.width == gpu.input_width &&
        motion_tag->extent.height == gpu.input_height) {
        auto* packed = prepare_dlss_motion_crop(command_list, motion.resource,
            motion_tag->extent.left, motion_tag->extent.top,
            gpu.input_width, gpu.input_height,
            static_cast<D3D12_RESOURCE_STATES>(motion_tag->resource->state));
        if (!packed) {
            clear_foveated_dlss_telemetry("motion-blur-fix-copy-unavailable");
            return false;
        }
        auto& resource = evaluation.resources[2U];
        resource.native = packed;
        resource.memory = resource.view = nullptr;
        resource.width = gpu.input_width; resource.height = gpu.input_height;
        resource.mip_levels = resource.array_layers = 1U;
        resource.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        motion_tag->extent.left = motion_tag->extent.top = 0U;
        packed_motion_active = true;
    }
    output_tag->resource = &evaluation.output_resource;
    output_tag->extent.left = 0U;
    output_tag->extent.top = 0U;
    output_tag->extent.width = gpu.output_rect_width;
    output_tag->extent.height = gpu.output_rect_height;

    // Eye-specific evaluation submits these tags to its own viewport. Never
    // overwrite the game's shared viewport with an AFW eye's crop.
    std::uint32_t tag_result{stereo_contract != nullptr ? 0U : 0x18U};
    const auto set_for_frame = real_sl_set_tag_for_frame.load(
        std::memory_order_acquire
    );
    const auto set_tag = real_sl_set_tag.load(std::memory_order_acquire);
    if (stereo_contract == nullptr && set_for_frame != nullptr && frame != nullptr) {
        tag_result = set_for_frame(
            frame,
            &evaluation.viewport,
            evaluation.tags.data(),
            static_cast<std::uint32_t>(evaluation.tags.size()),
            command_list
        );
    } else if (stereo_contract == nullptr && set_tag != nullptr) {
        tag_result = set_tag(
            &evaluation.viewport,
            evaluation.tags.data(),
            static_cast<std::uint32_t>(evaluation.tags.size()),
            command_list
        );
    }
    if (tag_result != 0U) {
        clear_foveated_dlss_telemetry("cropped-tag-submission-failed");
        if (!sr_tag_submit_failure_logged.exchange(
                true,
                std::memory_order_acq_rel
            )) {
            emit_essential(
                "foveated DLSS-SR cropped Streamline tag submission failed "
                "result=0x%08X frame=%s",
                tag_result,
                frame == nullptr ? "none" : "available"
            );
        }
        return false;
    }

    const auto set_constants = real_sl_set_constants.load(
        std::memory_order_acquire
    );
    if (stereo_contract == nullptr && set_constants != nullptr &&
        frame != nullptr && constants_available) {
        auto cropped_constants = original_constants;
        const auto packing_changed = last_sl_sr_motion_packed.exchange(
            packed_motion_active, std::memory_order_acq_rel) != packed_motion_active;
        if (packing_changed) cropped_constants.reset = 1;
        cropped_constants.motion_vector_scale.x *=
            static_cast<float>(render_width) /
            static_cast<float>(gpu.input_width);
        cropped_constants.motion_vector_scale.y *=
            static_cast<float>(render_height) /
            static_cast<float>(gpu.input_height);
        const auto constants_result = set_constants(
            &cropped_constants,
            frame,
            &evaluation.viewport
        );
        report_constants_result(
            cropped_constants_log,
            "cropped constants",
            constants_result
        );
        if (constants_result == 0U) {
            evaluation.original_constants = original_constants;
            evaluation.constants_overridden = true;
        }
    }

    std::uint32_t width_bits{};
    std::uint32_t height_bits{};
    std::uint32_t roundness_bits{};
    std::memcpy(&width_bits, &settings.width, sizeof(width_bits));
    std::memcpy(&height_bits, &settings.height, sizeof(height_bits));
    std::memcpy(&roundness_bits, &settings.roundness, sizeof(roundness_bits));
    last_sr_enabled.store(true, std::memory_order_release);
    last_sr_width_bits.store(width_bits, std::memory_order_release);
    last_sr_height_bits.store(height_bits, std::memory_order_release);
    last_sr_roundness_bits.store(roundness_bits, std::memory_order_release);
    gpu.active = true;
    evaluation.active = true;
    publish_foveated_dlss_telemetry(gpu);
    if (!sr_active_logged.exchange(true, std::memory_order_acq_rel)) {
        emit(
            "foveated DLSS-SR active via Streamline input=%ux%u@%u,%u "
            "output=%ux%u@%u,%u shape=%.2fx%.2f roundness=%.2f "
            "coverage=%.1f%%",
            gpu.input_width,
            gpu.input_height,
            gpu.color_x + input_base_x,
            gpu.color_y + input_base_y,
            gpu.output_rect_width,
            gpu.output_rect_height,
            gpu.output_base_x,
            gpu.output_base_y,
            static_cast<double>(settings.width),
            static_cast<double>(settings.height),
            static_cast<double>(settings.roundness),
            static_cast<double>(
                100.0 * static_cast<double>(gpu.output_rect_width) *
                static_cast<double>(gpu.output_rect_height) /
                (static_cast<double>(output_width) * output_height)
            )
        );
    }
    return true;
}

void restore_foveated_dlss_viewport(
    ID3D12GraphicsCommandList* const command_list,
    const void* const frame,
    SlFoveatedDlssEvaluation& evaluation
) noexcept {
    if (!evaluation.shared_viewport_overridden) return;
    evaluation.shared_viewport_overridden = false;
    const auto set_for_frame = real_sl_set_tag_for_frame.load(std::memory_order_acquire);
    const auto set_tag = real_sl_set_tag.load(std::memory_order_acquire);
    std::uint32_t result{0x18U};
    if (set_for_frame != nullptr && frame != nullptr) {
        result = set_for_frame(frame, &evaluation.viewport, evaluation.original_tags.data(),
            static_cast<std::uint32_t>(evaluation.original_tags.size()), command_list);
    } else if (set_tag != nullptr) {
        result = set_tag(&evaluation.viewport, evaluation.original_tags.data(),
            static_cast<std::uint32_t>(evaluation.original_tags.size()), command_list);
    }
    static std::atomic<bool> failure_logged{};
    if (result != 0U && !failure_logged.exchange(true, std::memory_order_relaxed)) {
        emit_essential("foveated DLSS-SR original viewport tag restore failed result=0x%08X", result);
    }
    // Restore options too: leaving cropped dimensions here can affect the
    // game's next view setup, including when exiting or re-entering VR.
    refresh_dlss_options_if_needed();
}

void finish_foveated_dlss_sl(
    ID3D12GraphicsCommandList* const command_list,
    SlFoveatedDlssEvaluation& evaluation,
    const std::uint32_t result
) noexcept {
    if (!evaluation.active || command_list == nullptr) {
        return;
    }
    if (result != 0U) {
        clear_foveated_dlss_telemetry("Streamline-DLSS-evaluation-failed");
        return;
    }
    auto& gpu = evaluation.gpu;
    insert_uav_barrier(command_list, sr_gpu.dlss_output);
    transition_resource(
        command_list,
        sr_gpu.dlss_output,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
    );
    ID3D12Device* device{};
    const auto device_result = command_list->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(device_result) || device == nullptr) {
        clear_foveated_dlss_telemetry("command-list-GetDevice-failed");
        return;
    }
    auto cpu = sr_gpu.descriptors->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += gpu.descriptor_offset;
    const auto color_description = gpu.composite_color->GetDesc();
    D3D12_SHADER_RESOURCE_VIEW_DESC color_srv{};
    color_srv.Format = color_description.Format;
    color_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    color_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    color_srv.Texture2D.MipLevels = 1U;
    device->CreateShaderResourceView(gpu.composite_color, &color_srv, cpu);
    cpu.ptr += sr_gpu.descriptor_size;
    D3D12_SHADER_RESOURCE_VIEW_DESC dlss_srv{};
    dlss_srv.Format = sr_gpu.output_format;
    dlss_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    dlss_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    dlss_srv.Texture2D.MipLevels = 1U;
    device->CreateShaderResourceView(sr_gpu.dlss_output, &dlss_srv, cpu);
    cpu.ptr += sr_gpu.descriptor_size;
    D3D12_UNORDERED_ACCESS_VIEW_DESC output_uav{};
    output_uav.Format = sr_gpu.output_format;
    output_uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(
        gpu.original_output,
        nullptr,
        &output_uav,
        cpu
    );
    device->Release();

    const FoveatedDlssConstants constants{
        {gpu.output_width, gpu.output_height},
        {gpu.output_x, gpu.output_y},
        {gpu.composite_color_x, gpu.composite_color_y},
        {gpu.composite_width != 0U ? gpu.composite_width : gpu.render_width,
         gpu.composite_height != 0U ? gpu.composite_height : gpu.render_height},
        {gpu.output_base_x, gpu.output_base_y},
        {gpu.output_rect_width, gpu.output_rect_height},
        gpu.width,
        gpu.height,
        gpu.roundness,
        gpu.feather,
        {},
        gpu.height_offset,
    };
    dispatch_foveated_dlss_pass(
        command_list,
        sr_gpu.composite_pipeline,
        constants,
        gpu.output_width,
        gpu.output_height,
        gpu.descriptor_offset
    );
    insert_uav_barrier(command_list, gpu.original_output);
    transition_resource(
        command_list,
        sr_gpu.dlss_output,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS
    );
}

[[nodiscard]] bool initialize_neural_gpu_resources(
    ID3D12GraphicsCommandList* const command_list,
    ID3D12Resource* const game_output,
    const std::uint32_t width,
    const std::uint32_t height
) noexcept {
    if (command_list == nullptr || game_output == nullptr || width == 0U ||
        height == 0U) {
        return false;
    }
    if (nr_gpu_state.load(std::memory_order_acquire) == 1U) {
        return nr_gpu.game_output == game_output && nr_gpu.width == width &&
            nr_gpu.height == height;
    }

    DWORD expected{};
    if (!nr_gpu_state.compare_exchange_strong(
            expected,
            3U,
            std::memory_order_acq_rel
        )) {
        return false;
    }

    ID3D12Device* device{};
    ID3D12Resource* original_output{};
    ID3D12Resource* color_proxy{};
    ID3D12Resource* neural_output{};
    ID3D12DescriptorHeap* descriptors{};
    ID3D12RootSignature* root_signature{};
    ID3D12PipelineState* encode_pipeline{};
    ID3D12PipelineState* decode_pipeline{};
    ID3DBlob* encode_shader{};
    ID3DBlob* decode_shader{};
    ID3DBlob* shader_errors{};
    ID3DBlob* serialized_signature{};
    ID3DBlob* signature_errors{};

    const auto release_locals = [&]() noexcept {
        if (signature_errors != nullptr) {
            signature_errors->Release();
        }
        if (serialized_signature != nullptr) {
            serialized_signature->Release();
        }
        if (shader_errors != nullptr) {
            shader_errors->Release();
        }
        if (decode_shader != nullptr) {
            decode_shader->Release();
        }
        if (encode_shader != nullptr) {
            encode_shader->Release();
        }
        if (decode_pipeline != nullptr) {
            decode_pipeline->Release();
        }
        if (encode_pipeline != nullptr) {
            encode_pipeline->Release();
        }
        if (root_signature != nullptr) {
            root_signature->Release();
        }
        if (descriptors != nullptr) {
            descriptors->Release();
        }
        if (neural_output != nullptr) {
            neural_output->Release();
        }
        if (color_proxy != nullptr) {
            color_proxy->Release();
        }
        if (original_output != nullptr) {
            original_output->Release();
        }
        if (device != nullptr) {
            device->Release();
        }
    };
    const auto fail = [&](const char* const stage, const HRESULT result) noexcept {
        emit_essential(
            "DLSSNR GPU interop initialization failed: %s hr=0x%08X",
            stage,
            static_cast<unsigned int>(result)
        );
        release_locals();
        nr_gpu_state.store(2U, std::memory_order_release);
        publish_neural_status(
            DlssNrRuntimeState::faulted,
            static_cast<NgxResult>(result)
        );
        return false;
    };

    auto result = command_list->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(result) || device == nullptr) {
        return fail("GetDevice", result);
    }

    const auto game_description = game_output->GetDesc();
    if (game_description.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        game_description.MipLevels != 1U ||
        game_description.DepthOrArraySize != 1U ||
        game_description.SampleDesc.Count != 1U ||
        (game_description.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ==
            0U) {
        return fail("unsupported game output", E_INVALIDARG);
    }

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1U;
    heap.VisibleNodeMask = 1U;
    D3D12_RESOURCE_DESC texture{};
    texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width = width;
    texture.Height = height;
    texture.DepthOrArraySize = 1U;
    texture.MipLevels = 1U;
    texture.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    texture.SampleDesc.Count = 1U;
    texture.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    result = device->CreateCommittedResource(
        &heap,
        D3D12_HEAP_FLAG_NONE,
        &texture,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        nullptr,
        IID_PPV_ARGS(&original_output)
    );
    if (FAILED(result)) {
        return fail("CreateCommittedResource(original output)", result);
    }
    result = device->CreateCommittedResource(
        &heap,
        D3D12_HEAP_FLAG_NONE,
        &texture,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        nullptr,
        IID_PPV_ARGS(&color_proxy)
    );
    if (FAILED(result)) {
        return fail("CreateCommittedResource(color proxy)", result);
    }
    result = device->CreateCommittedResource(
        &heap,
        D3D12_HEAP_FLAG_NONE,
        &texture,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        nullptr,
        IID_PPV_ARGS(&neural_output)
    );
    if (FAILED(result)) {
        return fail("CreateCommittedResource(neural output)", result);
    }
    original_output->SetName(L"CheekyRender DLSSNR original HDR output");
    color_proxy->SetName(L"CheekyRender DLSSNR color proxy");
    neural_output->SetName(L"CheekyRender DLSSNR neural output");

    D3D12_DESCRIPTOR_HEAP_DESC heap_description{};
    heap_description.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_description.NumDescriptors = 8U;
    heap_description.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    result = device->CreateDescriptorHeap(
        &heap_description,
        IID_PPV_ARGS(&descriptors)
    );
    if (FAILED(result)) {
        return fail("CreateDescriptorHeap", result);
    }
    const auto descriptor_size = device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
    );
    auto cpu = descriptors->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC game_srv{};
    game_srv.Format = game_description.Format;
    game_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    game_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    game_srv.Texture2D.MipLevels = 1U;
    device->CreateShaderResourceView(game_output, &game_srv, cpu);
    cpu.ptr += descriptor_size;
    D3D12_SHADER_RESOURCE_VIEW_DESC fp16_srv{};
    fp16_srv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    fp16_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    fp16_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    fp16_srv.Texture2D.MipLevels = 1U;
    device->CreateShaderResourceView(original_output, &fp16_srv, cpu);
    cpu.ptr += descriptor_size;
    device->CreateShaderResourceView(color_proxy, &fp16_srv, cpu);
    cpu.ptr += descriptor_size;
    device->CreateShaderResourceView(neural_output, &fp16_srv, cpu);
    cpu.ptr += descriptor_size;
    D3D12_UNORDERED_ACCESS_VIEW_DESC fp16_uav{};
    fp16_uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    fp16_uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(original_output, nullptr, &fp16_uav, cpu);
    cpu.ptr += descriptor_size;
    device->CreateUnorderedAccessView(color_proxy, nullptr, &fp16_uav, cpu);
    cpu.ptr += descriptor_size;
    D3D12_UNORDERED_ACCESS_VIEW_DESC game_uav{};
    game_uav.Format = game_description.Format;
    game_uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(game_output, nullptr, &game_uav, cpu);
    cpu.ptr += descriptor_size;
    device->CreateUnorderedAccessView(game_output, nullptr, &game_uav, cpu);

    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 3U;
    ranges[0].BaseShaderRegister = 0U;
    ranges[0].OffsetInDescriptorsFromTableStart = 0U;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 2U;
    ranges[1].BaseShaderRegister = 0U;
    ranges[1].OffsetInDescriptorsFromTableStart = 0U;
    D3D12_ROOT_PARAMETER root_parameters[3]{};
    root_parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    root_parameters[0].DescriptorTable.NumDescriptorRanges = 1U;
    root_parameters[0].DescriptorTable.pDescriptorRanges = &ranges[0];
    root_parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    root_parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    root_parameters[1].DescriptorTable.NumDescriptorRanges = 1U;
    root_parameters[1].DescriptorTable.pDescriptorRanges = &ranges[1];
    root_parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    root_parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    root_parameters[2].Constants.ShaderRegister = 0U;
    root_parameters[2].Constants.Num32BitValues = 20U;
    root_parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC root_description{};
    root_description.NumParameters = 3U;
    root_description.pParameters = root_parameters;
    result = D3D12SerializeRootSignature(
        &root_description,
        D3D_ROOT_SIGNATURE_VERSION_1,
        &serialized_signature,
        &signature_errors
    );
    if (FAILED(result)) {
        return fail("D3D12SerializeRootSignature", result);
    }
    result = device->CreateRootSignature(
        0U,
        serialized_signature->GetBufferPointer(),
        serialized_signature->GetBufferSize(),
        IID_PPV_ARGS(&root_signature)
    );
    if (FAILED(result)) {
        return fail("CreateRootSignature", result);
    }

    constexpr char codec_shader_source[] = R"(
Texture2D<float4> Source0 : register(t0);
Texture2D<float4> Source1 : register(t1);
Texture2D<float4> Source2 : register(t2);
RWTexture2D<float4> Output0 : register(u0);
RWTexture2D<float4> Output1 : register(u1);

cbuffer CodecConstants : register(b0) {
    uint2 Size;
    uint2 SourceSize;
    uint2 SourceBase;
    uint2 ProxySize;
    float PaperWhiteScale;
    float TransferStrength;
    float ColorStrength;
    uint HdrMode;
    uint2 RegionBase;
    uint2 RegionSize;
    float FoveationWidth;
    float FoveationHeight;
    float FoveationRoundness;
    float FoveationFeather;
};

float FoveationShapeDistance(float2 centered) {
    const float2 shape_size = max(
        float2(FoveationWidth, FoveationHeight),
        float2(0.0001, 0.0001)
    );
    const float2 scaled = abs(centered) / shape_size;
    return lerp(
        max(scaled.x, scaled.y),
        length(scaled),
        saturate(FoveationRoundness)
    );
}

float Luminance(float3 color) {
    return dot(color, float3(0.2126, 0.7152, 0.0722));
}

float SrgbEncodeChannel(float value) {
    value = saturate(value);
    return value <= 0.0031308
        ? 12.92 * value
        : 1.055 * pow(value, 1.0 / 2.4) - 0.055;
}

float3 SrgbEncode(float3 color) {
    return float3(
        SrgbEncodeChannel(color.r),
        SrgbEncodeChannel(color.g),
        SrgbEncodeChannel(color.b)
    );
}

float SrgbDecodeChannel(float value) {
    value = saturate(value);
    return value <= 0.04045
        ? value / 12.92
        : pow((value + 0.055) / 1.055, 2.4);
}

float3 SrgbDecode(float3 color) {
    return float3(
        SrgbDecodeChannel(color.r),
        SrgbDecodeChannel(color.g),
        SrgbDecodeChannel(color.b)
    );
}

float4 LoadSource0Bilinear(
    float2 position,
    uint2 origin,
    uint2 dimensions
) {
    const float2 base = floor(position);
    const float2 fraction = position - base;
    const int2 minimum = int2(origin);
    const int2 maximum = minimum + int2(dimensions) - 1;
    const int2 p00 = clamp(int2(base), minimum, maximum);
    const int2 p10 = clamp(p00 + int2(1, 0), minimum, maximum);
    const int2 p01 = clamp(p00 + int2(0, 1), minimum, maximum);
    const int2 p11 = clamp(p00 + int2(1, 1), minimum, maximum);
    return lerp(
        lerp(Source0.Load(int3(p00, 0)), Source0.Load(int3(p10, 0)), fraction.x),
        lerp(Source0.Load(int3(p01, 0)), Source0.Load(int3(p11, 0)), fraction.x),
        fraction.y
    );
}

float4 LoadSource1Bilinear(float2 position, uint2 dimensions) {
    const float2 base = floor(position);
    const float2 fraction = position - base;
    const int2 maximum = int2(dimensions) - 1;
    const int2 p00 = clamp(int2(base), int2(0, 0), maximum);
    const int2 p10 = clamp(p00 + int2(1, 0), int2(0, 0), maximum);
    const int2 p01 = clamp(p00 + int2(0, 1), int2(0, 0), maximum);
    const int2 p11 = clamp(p00 + int2(1, 1), int2(0, 0), maximum);
    return lerp(
        lerp(Source1.Load(int3(p00, 0)), Source1.Load(int3(p10, 0)), fraction.x),
        lerp(Source1.Load(int3(p01, 0)), Source1.Load(int3(p11, 0)), fraction.x),
        fraction.y
    );
}

float4 LoadSource2Bilinear(float2 position, uint2 dimensions) {
    const float2 base = floor(position);
    const float2 fraction = position - base;
    const int2 maximum = int2(dimensions) - 1;
    const int2 p00 = clamp(int2(base), int2(0, 0), maximum);
    const int2 p10 = clamp(p00 + int2(1, 0), int2(0, 0), maximum);
    const int2 p01 = clamp(p00 + int2(0, 1), int2(0, 0), maximum);
    const int2 p11 = clamp(p00 + int2(1, 1), int2(0, 0), maximum);
    return lerp(
        lerp(Source2.Load(int3(p00, 0)), Source2.Load(int3(p10, 0)), fraction.x),
        lerp(Source2.Load(int3(p01, 0)), Source2.Load(int3(p11, 0)), fraction.x),
        fraction.y
    );
}

float3 UpgradeToneMap(float3 original, float3 proxy, float3 neural) {
    float original_y = Luminance(original);
    float proxy_y = Luminance(proxy);
    float neural_y = Luminance(neural);
    float ratio;
    if (original_y < proxy_y) {
        ratio = proxy_y > 0.0 ? original_y / proxy_y : 0.0;
    } else {
        float new_y = neural_y + max(0.0, original_y - proxy_y);
        ratio = neural_y > 0.0 ? new_y / neural_y : 0.0;
    }
    float3 scaled = max(neural * ratio, 0.0);
    return lerp(original, scaled, TransferStrength);
}

[numthreads(16, 16, 1)]
void EncodeMain(uint3 dispatch_id : SV_DispatchThreadID) {
    if (any(dispatch_id.xy >= Size)) return;
    const float4 original = Source0.Load(int3(dispatch_id.xy, 0));
    Output0[dispatch_id.xy] = original;
    if (any(dispatch_id.xy >= ProxySize)) return;
    const float2 source_position =
        float2(SourceBase) +
        (float2(dispatch_id.xy) + 0.5) * float2(SourceSize) /
        float2(ProxySize) - 0.5;
    const float4 proxy_source = LoadSource0Bilinear(
        source_position,
        SourceBase,
        SourceSize
    );
    const float3 linear_color = max(
        proxy_source.rgb / max(PaperWhiteScale, 0.0001),
        0.0
    );
    const float3 encoded = HdrMode != 0
        ? SrgbEncode(linear_color)
        : linear_color;
    Output1[dispatch_id.xy] = float4(encoded, proxy_source.a);
}

[numthreads(16, 16, 1)]
void DecodeMain(uint3 dispatch_id : SV_DispatchThreadID) {
    if (any(dispatch_id.xy >= Size)) return;
    const float4 original_sample = Source0.Load(int3(dispatch_id.xy, 0));
    const bool inside_region = all(dispatch_id.xy >= RegionBase) &&
        all(dispatch_id.xy < RegionBase + RegionSize);
    const float2 centered =
        (float2(dispatch_id.xy) + 0.5) / (0.5 * float2(Size)) - 1.0;
    const float distance_from_center = FoveationShapeDistance(centered);
    const float normalized_feather = FoveationFeather /
        max(0.0001, min(FoveationWidth, FoveationHeight));
    const float foveation_weight = FoveationFeather <= 0.0
        ? (distance_from_center <= 1.0 ? 1.0 : 0.0)
        : 1.0 - smoothstep(
            max(0.0, 1.0 - normalized_feather),
            1.0,
            distance_from_center
        );
    if (!inside_region || foveation_weight <= 0.0) {
        Output0[dispatch_id.xy] = original_sample;
        return;
    }
    const float2 proxy_position =
        (float2(dispatch_id.xy - RegionBase) + 0.5) * float2(ProxySize) /
        float2(RegionSize) - 0.5;
    const float4 proxy_sample = LoadSource1Bilinear(
        proxy_position,
        ProxySize
    );
    const float4 neural_sample = LoadSource2Bilinear(
        proxy_position,
        ProxySize
    );
    if (HdrMode == 0) {
        const float4 processed = lerp(
            original_sample,
            neural_sample,
            ColorStrength
        );
        Output0[dispatch_id.xy] = lerp(
            original_sample,
            processed,
            foveation_weight
        );
        return;
    }
    const float3 original = max(
        original_sample.rgb / max(PaperWhiteScale, 0.0001),
        0.0
    );
    const float3 proxy = SrgbDecode(proxy_sample.rgb);
    const float3 neural = SrgbDecode(neural_sample.rgb);
    const float3 upgraded = UpgradeToneMap(original, proxy, neural);
    const float3 decoded = lerp(original, upgraded, ColorStrength) *
        PaperWhiteScale;
    const float4 processed = float4(max(decoded, 0.0), original_sample.a);
    Output0[dispatch_id.xy] = lerp(
        original_sample,
        processed,
        foveation_weight
    );
}
)";
    result = D3DCompile(
        codec_shader_source,
        sizeof(codec_shader_source) - 1U,
        "CheekyRender DLSSNR codec",
        nullptr,
        nullptr,
        "EncodeMain",
        "cs_5_1",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0U,
        &encode_shader,
        &shader_errors
    );
    if (FAILED(result)) {
        if (shader_errors != nullptr) {
            emit(
                "DLSSNR codec encode compiler: %s",
                static_cast<const char*>(shader_errors->GetBufferPointer())
            );
        }
        return fail("D3DCompile(codec encode)", result);
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_description{};
    pipeline_description.pRootSignature = root_signature;
    pipeline_description.CS.pShaderBytecode = encode_shader->GetBufferPointer();
    pipeline_description.CS.BytecodeLength = encode_shader->GetBufferSize();
    result = device->CreateComputePipelineState(
        &pipeline_description,
        IID_PPV_ARGS(&encode_pipeline)
    );
    if (FAILED(result)) {
        return fail("CreateComputePipelineState(codec encode)", result);
    }
    result = D3DCompile(
        codec_shader_source,
        sizeof(codec_shader_source) - 1U,
        "CheekyRender DLSSNR codec",
        nullptr,
        nullptr,
        "DecodeMain",
        "cs_5_1",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0U,
        &decode_shader,
        &shader_errors
    );
    if (FAILED(result)) {
        if (shader_errors != nullptr) {
            emit(
                "DLSSNR codec decode compiler: %s",
                static_cast<const char*>(shader_errors->GetBufferPointer())
            );
        }
        return fail("D3DCompile(codec decode)", result);
    }
    pipeline_description.CS.pShaderBytecode = decode_shader->GetBufferPointer();
    pipeline_description.CS.BytecodeLength = decode_shader->GetBufferSize();
    result = device->CreateComputePipelineState(
        &pipeline_description,
        IID_PPV_ARGS(&decode_pipeline)
    );
    if (FAILED(result)) {
        return fail("CreateComputePipelineState(codec decode)", result);
    }

    nr_gpu.original_output = original_output;
    nr_gpu.color_proxy = color_proxy;
    nr_gpu.neural_output = neural_output;
    nr_gpu.descriptors = descriptors;
    nr_gpu.root_signature = root_signature;
    nr_gpu.encode_pipeline = encode_pipeline;
    nr_gpu.decode_pipeline = decode_pipeline;
    nr_gpu.game_output = game_output;
    nr_gpu.width = width;
    nr_gpu.height = height;
    nr_gpu.descriptor_size = descriptor_size;
    original_output = nullptr;
    color_proxy = nullptr;
    neural_output = nullptr;
    descriptors = nullptr;
    root_signature = nullptr;
    encode_pipeline = nullptr;
    decode_pipeline = nullptr;
    release_locals();
    nr_gpu_state.store(1U, std::memory_order_release);
    emit(
        "DLSSNR HDR codec and three private FP16 resources created at %ux%u",
        width,
        height
    );
    return true;
}

void dispatch_neural_codec(
    ID3D12GraphicsCommandList* const command_list,
    ID3D12PipelineState* const pipeline,
    const std::uint32_t source_descriptor,
    const std::uint32_t destination_descriptor,
    const NeuralSettings& settings
) noexcept {
    ID3D12DescriptorHeap* heaps[] = {nr_gpu.descriptors};
    command_list->SetDescriptorHeaps(1U, heaps);
    command_list->SetComputeRootSignature(nr_gpu.root_signature);
    command_list->SetPipelineState(pipeline);
    auto gpu = nr_gpu.descriptors->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<std::uint64_t>(source_descriptor) *
        nr_gpu.descriptor_size;
    command_list->SetComputeRootDescriptorTable(0U, gpu);
    gpu = nr_gpu.descriptors->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<std::uint64_t>(destination_descriptor) *
        nr_gpu.descriptor_size;
    command_list->SetComputeRootDescriptorTable(1U, gpu);
    struct CodecConstants {
        std::uint32_t size[2];
        std::uint32_t source_size[2];
        std::uint32_t source_base[2];
        std::uint32_t proxy_size[2];
        float paper_white_scale;
        float transfer_strength;
        float color_strength;
        std::uint32_t hdr_mode;
        std::uint32_t region_base[2];
        std::uint32_t region_size[2];
        float foveation_width;
        float foveation_height;
        float foveation_roundness;
        float foveation_feather;
    };
    static_assert(sizeof(CodecConstants) == 20U * sizeof(std::uint32_t));
    const auto region = neural_foveation_region(
        nr_gpu.width,
        nr_gpu.height,
        settings
    );
    const CodecConstants constants{
        {nr_gpu.width, nr_gpu.height},
        {region.width, region.height},
        {region.base_x, region.base_y},
        {
            scaled_neural_extent(region.width, settings.working_scale),
            scaled_neural_extent(region.height, settings.working_scale),
        },
        settings.paper_white_scale,
        settings.hdr_transfer_strength,
        settings.color_strength,
        1U,
        {region.base_x, region.base_y},
        {region.width, region.height},
        settings.foveated ? settings.foveation_width : 2.0F,
        settings.foveated ? settings.foveation_height : 2.0F,
        settings.foveated ? settings.roundness : 1.0F,
        settings.foveated ? settings.transition_width : 0.0F,
    };
    command_list->SetComputeRoot32BitConstants(
        2U,
        20U,
        &constants,
        0U
    );
    command_list->Dispatch(
        (nr_gpu.width + 15U) / 16U,
        (nr_gpu.height + 15U) / 16U,
        1U
    );
}

void evaluate_neural_feature(
    ID3D12GraphicsCommandList* const command_list
) noexcept {
    if (!neural_rendering_enabled()) {
        nr_was_enabled.store(false, std::memory_order_release);
        publish_neural_status(DlssNrRuntimeState::disabled);
        return;
    }
    if (command_list == nullptr ||
        nr_feature_state.load(std::memory_order_acquire) != 1U ||
        nr_evaluation_state.load(std::memory_order_acquire) == 2U) {
        return;
    }

    SlTagSnapshot depth{};
    SlTagSnapshot motion{};
    SlTagSnapshot output{};
    SlConstantSnapshot constants{};
    bool constants_available{};
    AcquireSRWLockShared(&sl_tag_lock);
    depth = latest_sl_tags[sl_tag_depth];
    motion = latest_sl_tags[sl_tag_motion_vectors];
    output = latest_sl_tags[sl_tag_scaling_output];
    constants = latest_sl_constants;
    constants_available = has_sl_constants;
    ReleaseSRWLockShared(&sl_tag_lock);

    const auto width = output.extent.width != 0U
        ? output.extent.width
        : static_cast<std::uint32_t>(output.resource.width);
    const auto height = output.extent.height != 0U
        ? output.extent.height
        : output.resource.height;
    if (!depth.present || !motion.present || !output.present ||
        !constants_available || width == 0U || height == 0U ||
        output.state == 0xFFFFFFFFU ||
        (depth.state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0U ||
        (motion.state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0U) {
        return;
    }
    if (!initialize_neural_gpu_resources(
            command_list,
            output.resource.resource,
            width,
            height
        )) {
        return;
    }

    const auto evaluate = nr_evaluate_feature.load(std::memory_order_acquire);
    auto* const parameters = nr_feature_parameters;
    const auto* const handle = nr_feature_handle;
    if (evaluate == nullptr || parameters == nullptr || handle == nullptr) {
        return;
    }
    const auto settings = neural_settings();
    const auto settings_signature = neural_live_settings_signature(settings);
    const auto reset_for_reenable = !nr_was_enabled.exchange(
        true,
        std::memory_order_acq_rel
    );
    const auto reset_for_settings = nr_live_settings_signature.exchange(
        settings_signature,
        std::memory_order_acq_rel
    ) != settings_signature;
    const auto region = neural_foveation_region(width, height, settings);
    const auto working_width = scaled_neural_extent(
        region.width,
        settings.working_scale
    );
    const auto working_height = scaled_neural_extent(
        region.height,
        settings.working_scale
    );

    const auto original_output_state =
        static_cast<D3D12_RESOURCE_STATES>(output.state);
    transition_resource(
        command_list,
        nr_gpu.game_output,
        original_output_state,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
    );
    dispatch_neural_codec(
        command_list,
        nr_gpu.encode_pipeline,
        0U,
        4U,
        settings
    );
    insert_uav_barrier(command_list, nr_gpu.original_output);
    insert_uav_barrier(command_list, nr_gpu.color_proxy);
    transition_resource(
        command_list,
        nr_gpu.original_output,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
    );
    transition_resource(
        command_list,
        nr_gpu.color_proxy,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
    );

    const auto depth_width = depth.extent.width != 0U
        ? depth.extent.width
        : static_cast<std::uint32_t>(depth.resource.width);
    const auto depth_height = depth.extent.height != 0U
        ? depth.extent.height
        : depth.resource.height;
    const auto motion_width = motion.extent.width != 0U
        ? motion.extent.width
        : static_cast<std::uint32_t>(motion.resource.width);
    const auto motion_height = motion.extent.height != 0U
        ? motion.extent.height
        : motion.resource.height;
    const auto scale_region = [](
        const std::uint32_t base,
        const std::uint32_t extent,
        const std::uint32_t source_extent,
        const std::uint32_t output_extent
    ) noexcept {
        const auto scaled_base = static_cast<std::uint32_t>(std::floor(
            static_cast<double>(base) * source_extent / output_extent
        ));
        const auto scaled_end = std::min(
            source_extent,
            static_cast<std::uint32_t>(std::ceil(
                static_cast<double>(base + extent) * source_extent /
                    output_extent
            ))
        );
        return std::pair{
            scaled_base,
            (std::max)(1U, scaled_end - scaled_base)
        };
    };
    const auto [depth_region_x, depth_region_width] = scale_region(
        region.base_x,
        region.width,
        depth_width,
        width
    );
    const auto [depth_region_y, depth_region_height] = scale_region(
        region.base_y,
        region.height,
        depth_height,
        height
    );
    const auto [motion_region_x, motion_region_width] = scale_region(
        region.base_x,
        region.width,
        motion_width,
        width
    );
    const auto [motion_region_y, motion_region_height] = scale_region(
        region.base_y,
        region.height,
        motion_height,
        height
    );
    parameters->Set("DLSSNR.Color", nr_gpu.color_proxy);
    parameters->Set("DLSSNR.Output", nr_gpu.neural_output);
    parameters->Set("DLSSNR.MVec", motion.resource.resource);
    parameters->Set("DLSSNR.Depth", depth.resource.resource);
    parameters->Set("DLSSNR.ColorSubrectBaseX", 0U);
    parameters->Set("DLSSNR.ColorSubrectBaseY", 0U);
    parameters->Set("DLSSNR.ColorSubrectWidth", working_width);
    parameters->Set("DLSSNR.ColorSubrectHeight", working_height);
    parameters->Set("DLSSNR.OutputSubrectBaseX", 0U);
    parameters->Set("DLSSNR.OutputSubrectBaseY", 0U);
    parameters->Set("DLSSNR.OutputSubrectWidth", working_width);
    parameters->Set("DLSSNR.OutputSubrectHeight", working_height);
    parameters->Set(
        "DLSSNR.DepthSubrectBaseX",
        depth.extent.left + depth_region_x
    );
    parameters->Set(
        "DLSSNR.DepthSubrectBaseY",
        depth.extent.top + depth_region_y
    );
    parameters->Set("DLSSNR.DepthSubrectWidth", depth_region_width);
    parameters->Set("DLSSNR.DepthSubrectHeight", depth_region_height);
    parameters->Set(
        "DLSSNR.MVecSubrectBaseX",
        motion.extent.left + motion_region_x
    );
    parameters->Set(
        "DLSSNR.MVecSubrectBaseY",
        motion.extent.top + motion_region_y
    );
    parameters->Set("DLSSNR.MVecSubrectWidth", motion_region_width);
    parameters->Set("DLSSNR.MVecSubrectHeight", motion_region_height);
    parameters->Set(
        "DLSSNR.MVecScaleX",
        constants.motion_vector_scale.x *
            settings.motion_scale_x_multiplier
    );
    parameters->Set(
        "DLSSNR.MVecScaleY",
        constants.motion_vector_scale.y *
            settings.motion_scale_y_multiplier
    );
    const auto depth_inverted = settings.depth_convention ==
            DlssNrDepthConvention::normal
        ? 0U
        : settings.depth_convention == DlssNrDepthConvention::reversed
            ? 1U
            : constants.depth_inverted != 0 ? 1U : 0U;
    parameters->Set(
        "DLSSNR.DepthInverted",
        depth_inverted
    );
    parameters->Set("DLSSNR.Enabled", 1U);
    parameters->Set(
        "DLSSNR.Reset",
        constants.reset != 0 || reset_for_reenable || reset_for_settings
            ? 1U
            : 0U
    );
    parameters->Set("DLSSNR.Intensity", settings.intensity);
    parameters->Set(
        "DLSSNR.LocalToneStrength",
        settings.local_tone_strength
    );
    parameters->Set(
        "DLSSNR.LocalStructureStrength",
        settings.local_structure_strength
    );
    parameters->Set(
        "DLSSNR.SkinStructureStrength",
        settings.skin_structure_strength
    );
    parameters->Set(
        "DLSSNR.UseAutoMask",
        settings.automatic_mask ? 1U : 0U
    );
    parameters->Set("DLSSNR.Style", 0U);
    parameters->Set(
        "DLSSNR.UICorrection",
        settings.ui_correction ? 1U : 0U
    );

    const auto result = evaluate(command_list, handle, parameters, nullptr);
    if (!ngx_succeeded(result)) {
        transition_resource(
            command_list,
            nr_gpu.original_output,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS
        );
        transition_resource(
            command_list,
            nr_gpu.color_proxy,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS
        );
        transition_resource(
            command_list,
            nr_gpu.game_output,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            original_output_state
        );
        nr_evaluation_state.store(2U, std::memory_order_release);
        publish_neural_status(
            DlssNrRuntimeState::faulted,
            result,
            working_width,
            working_height,
            nr_evaluation_count.load(std::memory_order_relaxed)
        );
        emit_essential("DLSSNR feature 18 evaluation failed result=0x%08X", result);
        return;
    }

    transition_resource(
        command_list,
        nr_gpu.neural_output,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
    );
    transition_resource(
        command_list,
        nr_gpu.game_output,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS
    );
    dispatch_neural_codec(
        command_list,
        nr_gpu.decode_pipeline,
        1U,
        6U,
        settings
    );
    insert_uav_barrier(command_list, nr_gpu.game_output);
    transition_resource(
        command_list,
        nr_gpu.original_output,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS
    );
    transition_resource(
        command_list,
        nr_gpu.color_proxy,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS
    );
    transition_resource(
        command_list,
        nr_gpu.neural_output,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS
    );
    transition_resource(
        command_list,
        nr_gpu.game_output,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        original_output_state
    );
    const auto evaluation_count = nr_evaluation_count.fetch_add(
        1U,
        std::memory_order_relaxed
    ) + 1U;
    if (evaluation_count == 1U || evaluation_count % 60U == 0U) {
        publish_neural_status(
            DlssNrRuntimeState::active,
            0U,
            working_width,
            working_height,
            evaluation_count
        );
    }
    if (nr_evaluation_state.exchange(1U, std::memory_order_acq_rel) == 0U) {
        emit(
            "DLSSNR feature 18 evaluation active at %ux%u (%.2fx) after "
            "game DLSS output %ux%u foveated=%s shape=%.2fx%.2f "
            "roundness=%.2f",
            working_width,
            working_height,
            static_cast<double>(settings.working_scale),
            width,
            height,
            settings.foveated ? "yes" : "no",
            static_cast<double>(settings.foveation_width),
            static_cast<double>(settings.foveation_height),
            static_cast<double>(settings.roundness)
        );
    }
}

[[nodiscard]] HMODULE imported_module_handle(
    const char* const module_name
) noexcept {
    if (module_name == nullptr) {
        return nullptr;
    }
    std::array<wchar_t, MAX_PATH> wide{};
    const auto length = MultiByteToWideChar(
        CP_ACP,
        0,
        module_name,
        -1,
        wide.data(),
        static_cast<int>(wide.size())
    );
    return length <= 0 ? nullptr : GetModuleHandleW(wide.data());
}

[[nodiscard]] bool patch_module_imports(const HMODULE module) noexcept {
    if (module == nullptr) {
        return false;
    }
    auto* const image = reinterpret_cast<std::byte*>(module);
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

    bool patched{};
    auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(
        image + imports.VirtualAddress
    );
    for (; descriptor->Name != 0U; ++descriptor) {
        if (descriptor->OriginalFirstThunk == 0U ||
            descriptor->FirstThunk == 0U) {
            continue;
        }
        const auto* const imported_name = reinterpret_cast<const char*>(
            image + descriptor->Name
        );
        auto* original = reinterpret_cast<IMAGE_THUNK_DATA64*>(
            image + descriptor->OriginalFirstThunk
        );
        auto* resolved = reinterpret_cast<IMAGE_THUNK_DATA64*>(
            image + descriptor->FirstThunk
        );
        const auto target_module = imported_module_handle(imported_name);
        for (; original->u1.AddressOfData != 0U; ++original, ++resolved) {
            if (IMAGE_SNAP_BY_ORDINAL64(original->u1.Ordinal)) {
                continue;
            }
            const auto* const import =
                reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                    image + original->u1.AddressOfData
                );
            const auto* const function_name =
                reinterpret_cast<const char*>(import->Name);
            auto* const slot = reinterpret_cast<void**>(&resolved->u1.Function);
            if (_stricmp(function_name, "GetProcAddress") == 0) {
                const auto current = reinterpret_cast<GetProcAddressFn>(*slot);
                if (current != &hook_get_proc_address) {
                    GetProcAddressFn expected{};
                    real_get_proc_address.compare_exchange_strong(
                        expected,
                        current,
                        std::memory_order_acq_rel
                    );
                    patched |= patch_slot(
                        slot,
                        reinterpret_cast<void*>(&hook_get_proc_address)
                    );
                }
                continue;
            }
            const auto replacement = replacement_for(
                target_module,
                function_name,
                reinterpret_cast<FARPROC>(*slot)
            );
            if (replacement != reinterpret_cast<FARPROC>(*slot)) {
                patched |= patch_slot(slot, reinterpret_cast<void*>(replacement));
            }
        }
    }
    return patched;
}

using EnumProcessModulesFn = BOOL(WINAPI*)(
    HANDLE,
    HMODULE*,
    DWORD,
    LPDWORD
);

void publish_history_availability(const bool initialized) noexcept {
    auto* shared = control_block();
    if (!shared || shared->abi_minor < 64U) return;
    std::uint32_t missing{};
    if (initialized) {
        if (!fh6::view_history::active())
            missing |= static_cast<std::uint32_t>(Fh6HistoryMissingFlags::view);
        if (!fh6::object_history::active())
            missing |= static_cast<std::uint32_t>(Fh6HistoryMissingFlags::object);
        if (!fh6::packed_motion::active())
            missing |= static_cast<std::uint32_t>(Fh6HistoryMissingFlags::packed_motion);
        if (fh6::view_history::restart_required() || fh6::object_history::restart_required() ||
            fh6::packed_motion::restart_required())
            missing |= static_cast<std::uint32_t>(Fh6HistoryMissingFlags::restart_required);
        missing |= (afw::shadow_capture::address_report() & fh6_shadow_report_mask) << fh6_shadow_report_shift;
    }
    ControlWriteGuard update{*shared};
    shared->fh6_history_missing_groups = missing;
    shared->fh6_history_status_tick_ms = initialized ? GetTickCount64() : 0;
    if (shared->abi_minor >= 65U) {
        const auto locations = initialized ? fh6::view_history::discovery_locations() : 0;
        shared->fh6_history_found_locations = static_cast<std::uint32_t>(locations & 0xFFFFFULL);
        shared->fh6_history_checked_locations = static_cast<std::uint32_t>((locations >> 20U) & 0xFFFFFULL);
    }
}

DWORD WINAPI module_worker(void*) noexcept {
    publish_history_availability(false);
    fh6::view_history::start(&native_camera_identity, &native_history_request,
                            active_log_sink.load(std::memory_order_acquire));
    fh6::object_history::start(active_log_sink.load(std::memory_order_acquire));
    fh6::packed_motion::start(active_log_sink.load(std::memory_order_acquire));
    publish_history_availability(true);
#if XRFB_OBJECT_HISTORY_TRACE
    fh6::object_trace::start(&native_history_request, active_log_sink.load(std::memory_order_acquire));
#endif
#if XRFB_NATIVE_HISTORY_TRACE
    fh6::native_trace::start(&native_camera_identity, &native_trace_requested,
                            active_log_sink.load(std::memory_order_acquire));
#endif
    const auto get_proc = real_get_proc_address.load(std::memory_order_acquire);
    const auto kernel32 = GetModuleHandleW(L"kernel32.dll");
    const auto enumerate = get_proc == nullptr
        ? nullptr
        : reinterpret_cast<EnumProcessModulesFn>(
            get_proc(kernel32, "K32EnumProcessModules")
        );
    const auto event = stop_event.load(std::memory_order_acquire);
    bool announced{};
    // Optional native history discovery may run before the first loaded
    // scene. Retry on this worker, not the render thread, without blocking VR.
    auto next_history_scan = GetTickCount64() + 15000ULL;
    unsigned history_scan_attempts{};
    auto next_history_status = GetTickCount64();
    while (event != nullptr &&
           WaitForSingleObject(event, 250U) == WAIT_TIMEOUT) {
        if (((!fh6::view_history::active() && !fh6::view_history::restart_required()) ||
             (!fh6::packed_motion::active() && !fh6::packed_motion::restart_required())) &&
            GetTickCount64() >= next_history_scan) {
            if (history_scan_attempts < 5U) ++history_scan_attempts;
            if (!fh6::view_history::active() && !fh6::view_history::restart_required())
                fh6::view_history::retry(&native_camera_identity, &native_history_request,
                                         active_log_sink.load(std::memory_order_acquire));
            fh6::packed_motion::retry_discovery(active_log_sink.load(std::memory_order_acquire));
            // Long loads can outlast the initial attempts before the live
            // sampler exists. Continue discovery with a lower scan frequency;
            // discovered hooks are still installed only after restarting FH6.
            next_history_scan = GetTickCount64() + (history_scan_attempts < 5U ? 15000ULL : 60000ULL);
            next_history_status = 0;
        }
        if (GetTickCount64() >= next_history_status) {
            publish_history_availability(true);
            next_history_status = GetTickCount64() + 1000ULL;
        }
        refresh_correlation_enabled();
        drain_correlation_events();
#if XRFB_OBJECT_HISTORY_TRACE
        fh6::object_trace::drain();
#endif
#if XRFB_NATIVE_HISTORY_TRACE
        fh6::native_trace::drain();
#endif
        if (enumerate == nullptr) {
            continue;
        }
        std::array<HMODULE, 512> modules{};
        DWORD required{};
        if (!enumerate(
                GetCurrentProcess(),
                modules.data(),
                static_cast<DWORD>(sizeof(modules)),
                &required
            )) {
            continue;
        }
        const auto count = (std::min)(
            modules.size(),
            static_cast<std::size_t>(required / sizeof(HMODULE))
        );
        bool patched{};
        for (std::size_t index{}; index < count; ++index) {
            if (interception_candidate(modules[index])) {
                patched |= patch_module_imports(modules[index]);
            }
        }
        if (patched && !announced) {
            announced = true;
            emit_essential(
                "dynamic NGX/Streamline API interception armed without ReShade"
            );
        }
    }
    publish_history_availability(false);
    drain_correlation_events();
#if XRFB_OBJECT_HISTORY_TRACE
    fh6::object_trace::drain(true);
#endif
#if XRFB_NATIVE_HISTORY_TRACE
    fh6::native_trace::drain(true);
#endif
    return 0U;
}

}  // namespace

bool frame_correlation_active() noexcept {
    return correlation_enabled.load(std::memory_order_acquire);
}

void note_camera_update(
    const std::uint32_t stage, const std::uint64_t invocation,
    const void* const camera, const void* const context, const void* const caller,
    const std::uint32_t camera_kind, const std::uint32_t eye, const std::uint64_t render_id,
    const bool applied, const float* const position_xyz, const float eye_offset_m
) noexcept {
    CorrelationEvent event{};
    event.kind = stage == 0 ? CorrelationEventKind::camera_update_begin
        : stage == 1 ? CorrelationEventKind::camera_update_pose
        : CorrelationEventKind::camera_update_end;
    event.count = invocation;
    event.object0 = reinterpret_cast<std::uintptr_t>(camera);
    event.object1 = reinterpret_cast<std::uintptr_t>(context);
    event.fingerprint = reinterpret_cast<std::uintptr_t>(caller);
    event.aux0 = camera_kind;
    event.aux1 = applied ? 1U : 0U;
    event.view = eye;
    event.render_id = render_id;
    if (position_xyz != nullptr) {
        event.value0 = position_xyz[0]; event.value1 = position_xyz[1]; event.value2 = position_xyz[2];
    }
    event.value3 = eye_offset_m;
    enqueue_correlation_event(event);
}

void prepare_command_list_submission(
    ID3D12CommandQueue* const queue,
    const UINT command_list_count,
    ID3D12CommandList* const* const command_lists
) noexcept {
    prepare_stereo_dlss_submission(queue, command_list_count, command_lists);
    prepare_peripheral_dlaa_submission(queue, command_list_count, command_lists);
}

void notify_submitted_command_lists(
    ID3D12CommandQueue* const queue,
    const UINT command_list_count,
    ID3D12CommandList* const* const command_lists,
    const std::uint64_t submission_id
) noexcept {
    afw::pipeline_capture::submitted(queue,command_list_count,command_lists);
    submit_gpu_timings(queue, command_list_count, command_lists);
    afw::notify_submission(queue, command_list_count, command_lists);
    afr_fg::notify_submission(queue, command_list_count, command_lists);
    notify_stereo_dlss_submission(queue, command_list_count, command_lists);
    notify_peripheral_dlaa_submission(queue, command_list_count, command_lists);
    notify_dlss_motion_crop_submission(queue, command_list_count, command_lists);
    if (!correlation_enabled.load(std::memory_order_acquire)) {
        return;
    }
    for (UINT index{}; index < command_list_count; ++index) {
        const auto token = consume_command_list_token(command_lists[index]);
        if (token.command_list == nullptr) {
            continue;
        }
        CorrelationEvent event{};
        event.kind = CorrelationEventKind::queue_submit;
        event.token_pointer = token.token_pointer;
        event.token_index = token.token_index;
        event.token_valid = token.token_valid ? 1U : 0U;
        event.object0 = static_cast<std::uint64_t>(
            reinterpret_cast<std::uintptr_t>(command_lists[index])
        );
        event.object1 = static_cast<std::uint64_t>(
            reinterpret_cast<std::uintptr_t>(queue)
        );
        event.count = submission_id;
        event.aux0 = index;
        event.aux1 = command_list_count;
        enqueue_correlation_event(event);
    }
}

FrameTokenIdentity current_simulation_frame_token() noexcept {
    return simulation_frame_token;
}

FrameTokenIdentity current_present_frame_token() noexcept {
    return present_frame_token;
}

void publish_camera_identity(
    const bool driver_source,
    const std::uint32_t view,
    const std::uint64_t render_id,
    const std::uint64_t camera_sequence,
    const std::uint64_t refresh_qpc,
    const std::uint32_t transformed_bindings,
    const std::uint32_t flags,
    const FrameTokenIdentity simulation_token,
    const std::array<float, 16>* const applied_head_view
) noexcept {
    if (driver_source) {
        update_latest_driver_camera_identity(
            view,
            render_id,
            camera_sequence,
            flags
        );
        if (simulation_token.valid) {
            AcquireSRWLockExclusive(&token_camera_identity_lock);
            auto& record = token_camera_identities[
                simulation_token.index % token_camera_identities.size()
            ];
            record = {};
            record.view = view;
            record.render_id = render_id;
            record.camera_sequence = camera_sequence;
            record.flags = flags;
            // Only the pose published with this exact simulation camera may
            // separate vehicle movement from head movement in AFW history.
            if (applied_head_view != nullptr &&
                std::all_of(applied_head_view->begin(), applied_head_view->end(),
                    [](float value) { return std::isfinite(value); })) {
                record.head_view = *applied_head_view;
                record.head_view_valid = true;
            }
            record.token_pointer = simulation_token.pointer;
            record.token_index = simulation_token.index;
            record.token_valid = true;
            record.present = true;
            token_camera_authority_active.store(true, std::memory_order_release);
            ReleaseSRWLockExclusive(&token_camera_identity_lock);
        }
    }
    CorrelationEvent event{};
    event.kind = driver_source
        ? CorrelationEventKind::camera_driver
        : CorrelationEventKind::camera_shadow;
    event.view = view;
    event.render_id = render_id;
    event.camera_sequence = camera_sequence;
    event.related_qpc = refresh_qpc;
    event.aux0 = transformed_bindings;
    event.flags = flags;
    event.token_pointer = simulation_token.pointer;
    event.token_index = simulation_token.index;
    event.token_valid = simulation_token.valid ? 1U : 0U;
    enqueue_correlation_event(event);
}

void note_frame_capture(
    const std::uint64_t swapchain_id,
    const std::uint64_t capture_frame_id,
    const std::uint32_t backbuffer_index,
    const void* const backbuffer_resource,
    const std::uint32_t view,
    const std::uint64_t render_id,
    const std::uint64_t camera_sequence,
    const std::uint32_t flags
) noexcept {
    CorrelationEvent event{};
    event.kind = CorrelationEventKind::frame_capture;
    event.object0 = swapchain_id;
    event.object1 = static_cast<std::uint64_t>(
        reinterpret_cast<std::uintptr_t>(backbuffer_resource)
    );
    event.count = capture_frame_id;
    event.backbuffer_index = backbuffer_index;
    event.view = view;
    event.render_id = render_id;
    event.camera_sequence = camera_sequence;
    event.flags = flags;
    enqueue_correlation_event(event);
}

void note_present(
    const bool entering,
    const std::uint64_t swapchain_id,
    const std::uint64_t present_count,
    const std::uint32_t backbuffer_index,
    const std::uint32_t sync_interval,
    const std::uint32_t present_flags,
    const long result
) noexcept {
    CorrelationEvent event{};
    event.kind = entering
        ? CorrelationEventKind::present_enter
        : CorrelationEventKind::present_exit;
    event.object0 = swapchain_id;
    event.count = present_count;
    event.backbuffer_index = backbuffer_index;
    event.aux0 = sync_interval;
    event.flags = present_flags;
    event.result = static_cast<std::uint32_t>(result);
    enqueue_correlation_event(event);
}

bool install_early_loader_interception() noexcept {
    return patch_module_imports(GetModuleHandleW(nullptr));
}

bool native_shadow_temporal_bypass() noexcept {
    // Retired experiment: native temporal blending remains enabled.
    return false;
}

bool native_shadow_same_eye_history() noexcept {
    return true;
}

bool start_nr_interop(
    const LogSink log_sink,
    const TraceSink trace_sink,
    const ControlSource control_source,
    const LocalVideoMemorySource local_video_memory_source
) noexcept {
    if (log_sink == nullptr ||
        worker_started.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }
    active_log_sink.store(log_sink, std::memory_order_release);
    active_trace_sink.store(trace_sink, std::memory_order_release);
    active_control_source.store(control_source, std::memory_order_release);
    afw::configure(log_sink, control_source);
    active_local_video_memory_source.store(
        local_video_memory_source,
        std::memory_order_release
    );
    refresh_correlation_enabled();
    if (neural_runtime_setup_enabled()) {
        publish_neural_status(DlssNrRuntimeState::waiting_for_runtime);
    } else {
        publish_neural_status(DlssNrRuntimeState::disabled);
        emit_essential("DLSSNR runtime setup disabled; DLSS-SR interception remains active");
    }
    static_cast<void>(install_early_loader_interception());
    const auto created_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (created_event == nullptr) {
        active_log_sink.store(nullptr, std::memory_order_release);
        active_trace_sink.store(nullptr, std::memory_order_release);
        active_local_video_memory_source.store(
            nullptr,
            std::memory_order_release
        );
        worker_started.store(false, std::memory_order_release);
        return false;
    }
    stop_event.store(created_event, std::memory_order_release);
    const auto worker = CreateThread(
        nullptr,
        0U,
        &module_worker,
        nullptr,
        0U,
        nullptr
    );
    if (worker == nullptr) {
        stop_event.store(nullptr, std::memory_order_release);
        CloseHandle(created_event);
        active_log_sink.store(nullptr, std::memory_order_release);
        active_trace_sink.store(nullptr, std::memory_order_release);
        active_local_video_memory_source.store(
            nullptr,
            std::memory_order_release
        );
        worker_started.store(false, std::memory_order_release);
        return false;
    }
    CloseHandle(worker);
    emit_essential("DLSS-SR and neural-rendering interception layer started");
    return true;
}

void stop_nr_interop() noexcept {
    fh6::packed_motion::stop();
    fh6::view_history::stop();
    const auto event = stop_event.load(std::memory_order_acquire);
    if (event != nullptr) {
        SetEvent(event);
    }
}

}  // namespace xrfb::dlss

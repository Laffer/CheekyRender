#pragma once

#include "xrfb/frame_scheduler.hpp"
#include "xrfb/fg_peripheral_method.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

namespace xrfb {

inline constexpr std::uint32_t control_magic = 0x42465258U;  // "XRFB"
inline constexpr std::uint16_t control_abi_major = 1;
inline constexpr std::uint16_t fh6_camera_motion_abi_minor = 69;
inline constexpr std::uint16_t control_abi_minor = 69;
enum class AfwThreshold : unsigned { moving_detection, motion_match, position_ambiguity, depth_ambiguity, packed_depth_motion, dll_motion_ignore };
inline constexpr unsigned afw_threshold_count=6;
inline constexpr const wchar_t* afw_threshold_setting_keys[]{
    L"afwMovingDetectionLevel",L"afwMotionMatchLevel",L"afwPositionAmbiguityLevel",
    L"afwDepthAmbiguityLevel",L"afwPackedDepthMotionLevel",L"afwDllMotionIgnoreLevel"};
inline constexpr unsigned afw_threshold_level(std::uint32_t options,AfwThreshold threshold) noexcept {
    const auto level=(options>>(8U+3U*static_cast<unsigned>(threshold)))&7U;
    return level>6U?6U:level;
}
inline constexpr float afw_threshold_multiplier(std::uint32_t options,AfwThreshold threshold) noexcept {
    return static_cast<float>(1U<<afw_threshold_level(options,threshold));
}
inline constexpr float afw_depth_visibility_tolerances[]{0.003F, 0.006F, 0.012F, 0.024F, 0.048F, 0.096F, 0.192F};
inline constexpr std::uint32_t afw_depth_visibility_index(float value) noexcept {
    std::uint32_t best{};
    const auto distance=[value](float candidate) {return value>candidate?value-candidate:candidate-value;};
    for(std::uint32_t i=1;i<sizeof(afw_depth_visibility_tolerances)/sizeof(float);++i)
        if(distance(afw_depth_visibility_tolerances[i])<distance(afw_depth_visibility_tolerances[best]))best=i;
    return best;
}
inline constexpr std::size_t control_block_size = 3648;
inline constexpr wchar_t default_control_mapping_name[] =
    L"Local\\XRFrameBridge.Control.v1";
inline constexpr wchar_t default_frame_token_name[] =
    // Version 2 allows four credits; an existing v1 semaphore is capped at two.
    L"Local\\XRFrameBridge.FrameToken.v2";
inline constexpr wchar_t default_host_active_event_name[] =
    L"Local\\XRFrameBridge.HostActive.v1";
inline constexpr std::uint32_t camera_test_control_magic = 0x54534358U;

enum class RuntimeState : std::uint32_t {
    stopped = 0,
    waiting_for_game = 1,
    menu = 2,
    rendering = 3,
    faulted = 4,
};

enum class ControlFlags : std::uint32_t {
    none = 0,
    recenter_requested = 1U << 0U,
    depth_available = 1U << 1U,
    interpolation_enabled = 1U << 2U,
    shutdown_requested = 1U << 3U,
    // Process-reported startup state, independent of the launcher's saved setting.
    hook_diagnostics_reported = 1U << 4U,
    hook_diagnostics_enabled = 1U << 5U,
    host_diagnostics_reported = 1U << 6U,
    host_diagnostics_enabled = 1U << 7U,
};

enum class RuntimeSettingFlags : std::uint32_t {
    none = 0,
    sync_fps = 1U << 0U,
    exact_resolution = 1U << 1U,
    // Bit 2 is reserved for the retired background-pause override.
    force_minimize = 1U << 3U,
    // Bits 4-10, 12, and 13 are reserved for retired options.
    filmic_curve = 1U << 11U,
    color_processing = 1U << 14U,
    camera_writer_telemetry = 1U << 15U,
    dlss_neural_rendering = 1U << 16U,
    foveated_dlss = 1U << 17U,
    dlss_sr_feather_transition = 1U << 18U,
    dlss_sr_peripheral_dlaa = 1U << 19U,
    dlss_nr_setup = 1U << 20U,
    foveated_dlss_nr = 1U << 21U,
    frame_buffering = 1U << 22U,
    transport_triple_buffering = 1U << 23U,
    // Bit 24 is reserved for the removed temporal bypass experiment.
    shadow_same_eye_history = 1U << 25U,
    dlss_sr_fix_motion_blur = 1U << 26U,
    disable_warnings = 1U << 27U,
};

enum class Fh6HistoryMissingFlags : std::uint32_t {
    view = 1U << 0U,
    object = 1U << 1U,
    packed_motion = 1U << 2U,
    restart_required = 1U << 3U,
    // Bits 4-18: shadow_capture::address_report() for the launcher.
};
inline constexpr std::uint32_t fh6_shadow_report_shift = 4U;
inline constexpr std::uint32_t fh6_shadow_report_mask = 0x7FFFU;

enum class DlssNrRuntimeState : std::uint32_t {
    disabled = 0,
    waiting_for_runtime = 1,
    runtime_ready = 2,
    feature_ready = 3,
    active = 4,
    faulted = 5,
};

enum class AfwRuntimeState : std::uint32_t {
    disabled = 0,
    waiting_for_inputs = 1,
    active = 2,
    faulted = 3,
};

enum class DlssNrFeatureFlags : std::uint32_t {
    none = 0,
    hdr_codec = 1U << 0U,
    foveated = 1U << 1U,
};

enum class DlssNrSettingFlags : std::uint32_t {
    none = 0,
    automatic_mask = 1U << 0U,
    ui_correction = 1U << 1U,
};

enum class DlssNrDepthConvention : std::uint32_t {
    game_ngx_flags = 0,
    normal = 1,
    reversed = 2,
};

enum class DlssSrPreset : std::uint32_t {
    game = 0,
    preset_k = 1,
    preset_l = 2,
    preset_m = 3,
};

enum class Fh6TimeControlFlags : std::uint32_t {
    none = 0U,
    enabled = 1U << 0U,
};

enum class Fh6TimeControlState : std::uint32_t {
    disabled = 0U,
    calibrating = 1U,
    active = 2U,
    unsupported_build = 3U,
    clock_unavailable = 4U,
    provider_mismatch = 5U,
    owner_exited = 6U,
};

enum class GameState : std::uint32_t {
    unknown = 0,
    title = 1,
    loading = 2,
    menu = 3,
    driving = 4,
};

enum class TrackingStateFlags : std::uint32_t {
    none = 0,
    orientation_valid = 1U << 0U,
    position_valid = 1U << 1U,
    fresh = 1U << 2U,
};

enum class SyncState : std::uint32_t {
    disabled = 0,
    waiting_for_host = 1,
    active = 2,
    stale = 3,
};

enum class SupportedCameraKind : std::uint32_t {
    unknown = 0,
    driver = 1,
    far_chase = 2,
};

enum class Fh6ProfileDiscoveryState : std::uint32_t {
    unavailable = 0,
    compiled_profile = 1,
    generated_profile = 2,
    scanning_registry = 3,
    select_driver = 4,
    select_far_chase = 5,
    validate_pause_cycles = 6,
    restart_required = 7,
    faulted = 8,
};

enum class Fh6ProfileDiscoveryError : std::uint32_t {
    none = 0,
    package_version = 1,
    module_image = 2,
    camera_registry = 3,
    camera_layout = 4,
    state_signature = 5,
    state_transitions = 6,
    persistence = 7,
    generated_profile = 8,
};

enum class VrsMode : std::uint32_t {
    off = 0,
    tier2_foveated = 1,
};

enum class OpenXrGpuTimingFlags : std::uint32_t {
    none = 0,
    timestamps = 1U << 0U,
    pipeline_statistics = 1U << 1U,
};

enum class CarLodRuntimeState : std::uint32_t {
    unavailable = 0,
    scanning = 1,
    ready = 2,
    applied = 3,
    faulted = 4,
    disabled = 5,
};

enum class CarLodSettingFlags : std::uint32_t {
    none = 0,
    enabled = 1U << 0U,
    allow_highest_non_focus = 1U << 1U,
};

struct Fh6CameraMotionStrength {
    float road_bounce{};
    float body_motion{1.0F};
    float impact_motion{1.0F};
};

struct alignas(64) ControlBlockV1 {
    std::uint32_t magic{};
    std::uint16_t abi_major{};
    std::uint16_t abi_minor{};
    std::uint32_t byte_size{};
    std::uint32_t flags{};

    alignas(8) std::uint64_t sequence{};
    std::uint64_t host_heartbeat{};
    std::uint64_t hook_heartbeat{};
    std::uint64_t produced_render_id{};
    std::uint64_t consumed_render_id{};

    std::uint32_t render_mode{};
    std::uint32_t cadence{};
    std::uint32_t next_eye{};
    std::uint32_t runtime_state{};
    std::uint32_t hmd_refresh_millihz{};
    std::uint32_t target_app_fps_millihz{};
    std::uint32_t target_width{};
    std::uint32_t target_height{};
    std::uint32_t adapter_generation{};
    float vrs_inner_radius{0.40F};

    float pose_orientation_xyzw[4]{};
    float pose_position_xyz[3]{};
    float menu_distance_m{9.3F};
    float fov_left_right_up_down[4]{};
    float ipd_offset_m{0.0F};
    float convergence_m{0.5F};
    float world_scale{1.0F};
    float vrs_outer_radius{0.75F};

    char adapter_id[64]{};

    alignas(8) std::uint64_t settings_generation{};
    float resolution_scale{1.0F};
    std::uint32_t exact_width{};
    std::uint32_t exact_height{};
    float seat_offset_xyz[3]{0.0F, 0.0F, -0.057F};
    float pitch_offset_degrees{};
    float fov_offset_degrees{};
    float menu_scale{1.32F};
    std::uint32_t runtime_setting_flags{
        static_cast<std::uint32_t>(RuntimeSettingFlags::sync_fps) |
        static_cast<std::uint32_t>(RuntimeSettingFlags::transport_triple_buffering) |
        static_cast<std::uint32_t>(RuntimeSettingFlags::dlss_neural_rendering) |
        static_cast<std::uint32_t>(RuntimeSettingFlags::foveated_dlss) |
        static_cast<std::uint32_t>(RuntimeSettingFlags::dlss_sr_fix_motion_blur) |
        static_cast<std::uint32_t>(RuntimeSettingFlags::dlss_sr_peripheral_dlaa) |
        static_cast<std::uint32_t>(RuntimeSettingFlags::dlss_sr_feather_transition) |
        static_cast<std::uint32_t>(RuntimeSettingFlags::foveated_dlss_nr) |
        static_cast<std::uint32_t>(RuntimeSettingFlags::filmic_curve) |
        static_cast<std::uint32_t>(RuntimeSettingFlags::color_processing)
    };
    std::uint32_t reserved_color_source{};
    std::uint32_t game_state{};
    char fault_status[96]{};
    std::uint8_t diagnostic_control[16]{};

    float hmd_ipd_m{};
    float effective_ipd_m{};
    alignas(8) std::uint64_t latest_capture_qpc{};
    std::uint32_t frame_age_microseconds{};
    std::uint32_t stale_eye_reuse_count{};
    std::uint64_t submitted_pair_id{};
    std::uint64_t left_frame_id{};
    std::uint64_t right_frame_id{};
    std::uint32_t left_frame_age_microseconds{};
    std::uint32_t right_frame_age_microseconds{};
    std::uint32_t tracking_state_flags{};
    std::uint32_t sync_state{};

    std::uint32_t reserved_projection_mode{};
    // ABI-preserving reuse of an unused word. 0 means historical host behavior.
    std::uint32_t fg_host_selection_delay_ms{10U}; // ABI compatibility; maximum wait is fixed at 10 ms.
    float reserved_sharpening_strength{};
    std::uint32_t vrs_mode{
        static_cast<std::uint32_t>(VrsMode::tier2_foveated)
    };
    std::uint32_t effective_vrs_mode{};
    std::uint32_t vrs_tier{};
    std::uint32_t capture_submit_microseconds{};
    std::uint32_t transport_copy_microseconds{};
    std::uint32_t compositor_render_microseconds{};
    std::uint32_t openxr_frame_cpu_microseconds{};
    std::uint32_t camera_hook_cpu_microseconds{};
    std::uint32_t pacing_wait_microseconds{};
    std::uint32_t dxgi_present_cpu_microseconds{};
    std::uint32_t proxy_frame_cpu_microseconds{};

    float reserved_hud_panels[23]{};
    float color_exposure_ev{};
    float color_contrast{1.0F};
    float color_contrast_pivot{1.0F};
    float color_saturation{1.20F};
    float color_vibrance{0.25F};
    float color_temperature{};
    float color_tint{};
    float color_shadow_lift{};
    float color_black_level{-0.004F};
    float color_highlights{};
    float color_filmic_toe{0.01F};
    float color_filmic_shoulder{};
    float reserved_lut_strength{};
    float reserved_dither_strength{};
    float reserved_definition_strength{};
    std::uint32_t openxr_pre_wait_cpu_microseconds{};
    std::uint32_t openxr_wait_frame_cpu_microseconds{};
    std::uint32_t openxr_tracking_cpu_microseconds{};
    std::uint32_t openxr_begin_frame_cpu_microseconds{};
    std::uint32_t openxr_swapchain_wait_cpu_microseconds{};
    std::uint32_t openxr_end_frame_cpu_microseconds{};
    std::uint32_t openxr_frame_interval_microseconds{};
    std::uint32_t render_width{};
    std::uint32_t render_height{};
    std::uint32_t car_lod_runtime_state{};
    float car_lod_distance_scale{4.0F};
    std::uint32_t car_lod_setting_flags{
        static_cast<std::uint32_t>(CarLodSettingFlags::enabled) |
        static_cast<std::uint32_t>(
            CarLodSettingFlags::allow_highest_non_focus
        )
    };
    std::uint32_t car_lod_high_detail_capacity{5U};
    std::uint32_t car_lod_copy_count{};
    float car_lod_applied_distance_scale{1.0F};
    std::uint32_t car_lod_last_error{};
    alignas(8) std::uint64_t car_lod_applied_generation{};
    float car_lod_preferred_switch_distances[7]{};
    float car_lod_focus_high_quality_switch_distance{};
    std::int32_t car_lod_standard_capacity_per_lod[7]{};
    std::int32_t car_lod_busy_capacity_per_lod[7]{};
    std::uint32_t car_lod_busy_capacity_threshold{};
    std::uint32_t dlss_sr_input_width{};
    std::uint32_t dlss_sr_input_height{};
    std::uint32_t dlss_sr_output_width{};
    std::uint32_t dlss_sr_output_height{};
    float far_chase_fov_offset_degrees{20.0F};
    float dlss_sr_covered_percentage{};
    std::uint32_t supported_camera_kind{};
    std::uint32_t fh6_profile_discovery_state{};
    std::uint32_t fh6_profile_discovery_progress{};
    std::uint32_t fh6_profile_discovery_error{};
    std::uint32_t fh6_time_control_flags{};
    float fh6_time_requested_hour{};
    std::uint32_t fh6_time_control_state{};
    float fh6_time_applied_hour{};
    std::uint32_t fh6_time_owner_process_id{};
    alignas(8) std::uint64_t fh6_time_request_generation{};
    float fh6_calendar_requested_day_offset{};
    float fh6_calendar_applied_day_offset{};
    std::uint32_t dlss_nr_runtime_state{};
    std::uint32_t dlss_nr_last_result{};
    alignas(8) std::uint64_t dlss_nr_evaluation_count{};
    std::uint64_t dlss_nr_intermediate_vram_bytes{};
    std::uint32_t dlss_nr_width{};
    std::uint32_t dlss_nr_height{};
    std::uint32_t dlss_nr_feature_flags{};
    float dlss_nr_intensity{1.0F};
    float dlss_nr_local_tone_strength{1.0F};
    float dlss_nr_local_structure_strength{1.0F};
    float dlss_nr_skin_structure_strength{1.0F};
    float dlss_nr_paper_white_scale{1.0F};
    float dlss_nr_hdr_transfer_strength{1.0F};
    float dlss_nr_color_strength{1.0F};
    float dlss_nr_motion_scale_x_multiplier{1.0F};
    float dlss_nr_motion_scale_y_multiplier{1.0F};
    std::uint32_t dlss_nr_setting_flags{};
    std::uint32_t dlss_nr_depth_convention{};
    float dlss_nr_working_scale{0.8F};
    std::uint32_t dlss_nr_preset{};
    alignas(8) std::uint64_t dlss_nr_reset_generation{};
    std::uint64_t dlss_nr_candidate_frame_count{};
    std::uint32_t dlss_gpu_microseconds{};
    std::uint32_t dlss_nr_gpu_microseconds{};
    float dlss_sr_upscale_width{0.6F};
    std::uint32_t dlss_sr_preset{};
    std::uint32_t dlss_sr_region_input_width{};
    std::uint32_t dlss_sr_region_input_height{};
    std::uint32_t dlss_sr_region_output_width{};
    std::uint32_t dlss_sr_region_output_height{};
    std::uint32_t dlss_sr_total_gpu_microseconds{};
    std::uint32_t dlss_sr_setup_gpu_microseconds{};
    std::uint32_t dlss_sr_composite_gpu_microseconds{};
    float dlss_sr_peripheral_dlaa_scale{0.5F};
    float dlss_sr_transition_width{0.08F};

    std::uint32_t openxr_gpu_copy_microseconds{};
    std::uint32_t openxr_gpu_projection_microseconds{};
    std::uint32_t openxr_gpu_hud_microseconds{};
    std::uint32_t openxr_gpu_render_microseconds{};
    std::uint32_t openxr_gpu_accounted_microseconds{};
    std::uint32_t openxr_gpu_copy_sample_count{};
    std::uint32_t openxr_gpu_render_sample_count{};
    std::uint32_t openxr_gpu_timing_flags{};
    std::uint32_t openxr_projection_draw_count{};
    std::uint32_t openxr_hud_draw_count{};
    std::uint32_t openxr_projection_swapchain_image_count{};
    std::uint32_t openxr_hud_swapchain_image_count{};
    alignas(8) std::uint64_t openxr_projection_pixel_shader_invocations{};
    std::uint64_t openxr_hud_pixel_shader_invocations{};
    std::uint64_t openxr_transport_texture_bytes{};
    std::uint64_t openxr_eye_cache_texture_bytes{};
    std::uint64_t openxr_projection_swapchain_bytes{};
    std::uint64_t openxr_hud_swapchain_bytes{};
    std::uint64_t openxr_identified_texture_bytes{};
    std::uint64_t openxr_gpu_timestamp_frequency{};
    std::uint32_t dlss_sr_watchdog_recovery_count{};
    float dlss_sr_upscale_height{0.45F};
    alignas(8) std::uint64_t dlss_sr_watchdog_last_hit_unix_seconds{};
    float dlss_nr_foveation_width{0.56F};
    float dlss_nr_transition_width{0.08F};
    float dlss_sr_roundness{};
    float dlss_nr_foveation_height{0.56F};
    float dlss_nr_roundness{};
    std::uint32_t afw_runtime_state{};
    std::uint32_t afw_last_error{};
    // Bits 0/1 enable moving history / vehicle compensation for moving history.
    // Bits 2..4 select 0.5, 1, 2, 5, 10 game-world metres, or no cutoff (5).
    // Bits 5..7 select historical depth visibility tolerance: original * 2^index (0..6).
    // Bits 8..25: six 3-bit Original..64x levels in AfwThreshold order.
    // Bits 26..28: moving-history cutoff: 0 = unlimited; 1..5 = 0.5, 1, 2, 5, 10 metres.
    std::uint32_t afw_options{3U | (3U << 2U) | (4U << 26U)}; // Both cutoffs default to 5 m.
    alignas(8) std::uint64_t afw_evaluation_count{};
    wchar_t afw_runtime_path[512]{};
    char afw_status[96]{};
    // Launcher-owned absolute runtime path; no NVIDIA DLL is installed over the game's copy.
    wchar_t dlss_fg_runtime_path[512]{};
    std::uint32_t dlss_fg_gpu_microseconds{}, dlss_fg_total_gpu_microseconds{};
    std::uint64_t dlss_fg_evaluation_count{};
    std::uint64_t dlss_sr_gpu_sample_count{}, dlss_sr_gpu_sample_tick_ms{};
    std::uint32_t dlss_fg_resolution_percent{100};
    std::uint32_t dlss_fg_input_width{}, dlss_fg_input_height{};
    std::uint32_t dlss_fg_sharp_center{1};
    float dlss_fg_center_width{0.5F}, dlss_fg_center_height{0.4F}, dlss_fg_transition_width{};
    std::uint32_t dlss_fg_depth_bits{32}, dlss_fg_motion_bits{32};
    std::uint32_t dlss_fg_center_input_width{}, dlss_fg_center_input_height{};
    std::uint32_t dlss_fg_peripheral_gpu_microseconds{}, dlss_fg_center_gpu_microseconds{};
    std::uint64_t dlss_fg_center_evaluation_count{};
    std::uint32_t foveated_output{};
    float output_focus_width{0.6F}, output_focus_height{0.45F}, output_peripheral_scale{0.5F};
    // Host-owned applied state, distinct from the requested settings above.
    std::uint32_t output_applied_foveation{}, output_texture_width{}, output_texture_height{};
    std::uint32_t transport_applied_slot_count{};
    // Selected stereo pair, not frame.latest_slot; zero means unavailable.
    std::uint32_t selected_pair_published_age_microseconds{};
    // Time since the renderer promoted the complete stereo pair (CPU event).
    std::uint32_t active_pair_age_microseconds{};
    std::uint32_t dlss_fg_peripheral_percent{50};
    // Producer-owned: 1 = direct NGX, 2 = compact scratch, 3 = custom periphery.
    std::uint32_t dlss_fg_output_path{};
    std::uint64_t dlss_fg_private_output_bytes{};
    std::uint32_t dlss_fg_peripheral_method{static_cast<std::uint32_t>(FgPeripheralMethod::bidirectional)};
    std::uint64_t dlss_fg_peripheral_history_bytes{};
    float vrs_center_width{0.6F}, vrs_center_height{0.45F};
    float vrs_roundness{1.0F}, vrs_middle_offset{};
    std::uint32_t dlss_sr_match_foveated{1U};
    // Hook-owned discovery availability, refreshed independently of diagnostics.
    std::uint32_t fh6_history_missing_groups{};
    std::uint64_t fh6_history_status_tick_ms{};
    std::uint32_t fh6_history_found_locations{}, fh6_history_checked_locations{};
    float vrs_height_offset{-0.20F}, dlss_sr_height_offset{-0.20F};
    float dlss_fg_height_offset{-0.20F}, output_height_offset{-0.20F};
    // AFRv3 DLSS-G: 2 = existing 2x, 4 = multi-frame 4x.
    std::uint32_t dlss_fg_multiplier{2U};
    // Keep the game's HUD out of the scene and draw it separately.
    std::uint32_t hud_layer{};
    float hud_layer_width_m{1.6F}, hud_layer_vertical_m{-0.1F}, hud_layer_distance_m{1.4F};
    Fh6CameraMotionStrength fh6_camera_motion{};
};

struct CameraTestControlV1 {
    std::uint32_t magic{};
    std::uint32_t byte_size{};
    std::uint64_t candidate_address{};
};

static_assert(std::is_standard_layout_v<ControlBlockV1>);
static_assert(std::is_trivially_copyable_v<ControlBlockV1>);
static_assert(sizeof(ControlBlockV1) == control_block_size);
static_assert(offsetof(ControlBlockV1, fh6_history_missing_groups) == 3564);
static_assert(offsetof(ControlBlockV1, fh6_history_status_tick_ms) == 3568);
static_assert(offsetof(ControlBlockV1, fh6_history_found_locations) == 3576);
static_assert(offsetof(ControlBlockV1, fh6_history_checked_locations) == 3580);
static_assert(offsetof(ControlBlockV1, vrs_height_offset) == 3584);
static_assert(offsetof(ControlBlockV1, fh6_camera_motion) == 3620);
static_assert(offsetof(ControlBlockV1, dlss_fg_runtime_path) == 2352);
static_assert(offsetof(ControlBlockV1, dlss_fg_gpu_microseconds) == 3376);
static_assert(offsetof(ControlBlockV1, dlss_fg_resolution_percent) == 3408);
static_assert(offsetof(ControlBlockV1, sequence) == 16);
static_assert(offsetof(ControlBlockV1, vrs_inner_radius) == 92);
static_assert(offsetof(ControlBlockV1, vrs_outer_radius) == 156);
static_assert(offsetof(ControlBlockV1, adapter_id) == 160);
static_assert(offsetof(ControlBlockV1, settings_generation) == 224);
static_assert(offsetof(ControlBlockV1, hmd_ipd_m) == 392);
static_assert(offsetof(ControlBlockV1, reserved_hud_panels) == 512);
static_assert(offsetof(ControlBlockV1, color_exposure_ev) == 604);
static_assert(
    offsetof(ControlBlockV1, openxr_pre_wait_cpu_microseconds) == 664
);
static_assert(offsetof(ControlBlockV1, render_width) == 692);
static_assert(offsetof(ControlBlockV1, car_lod_runtime_state) == 700);
static_assert(offsetof(ControlBlockV1, car_lod_preferred_switch_distances) == 736);
static_assert(offsetof(ControlBlockV1, far_chase_fov_offset_degrees) == 844);
static_assert(offsetof(ControlBlockV1, supported_camera_kind) == 852);
static_assert(offsetof(ControlBlockV1, fh6_profile_discovery_state) == 856);
static_assert(offsetof(ControlBlockV1, fh6_time_control_flags) == 868);
static_assert(offsetof(ControlBlockV1, fh6_time_request_generation) == 888);
static_assert(
    offsetof(ControlBlockV1, fh6_calendar_requested_day_offset) == 896
);
static_assert(
    offsetof(ControlBlockV1, fh6_calendar_applied_day_offset) == 900
);
static_assert(offsetof(ControlBlockV1, dlss_nr_runtime_state) == 904);
static_assert(offsetof(ControlBlockV1, dlss_nr_last_result) == 908);
static_assert(offsetof(ControlBlockV1, dlss_nr_evaluation_count) == 912);
static_assert(offsetof(ControlBlockV1, dlss_nr_intermediate_vram_bytes) == 920);
static_assert(offsetof(ControlBlockV1, dlss_nr_width) == 928);
static_assert(offsetof(ControlBlockV1, dlss_nr_height) == 932);
static_assert(offsetof(ControlBlockV1, dlss_nr_feature_flags) == 936);
static_assert(offsetof(ControlBlockV1, dlss_nr_intensity) == 940);
static_assert(offsetof(ControlBlockV1, dlss_nr_setting_flags) == 976);
static_assert(offsetof(ControlBlockV1, dlss_nr_depth_convention) == 980);
static_assert(offsetof(ControlBlockV1, dlss_nr_working_scale) == 984);
static_assert(offsetof(ControlBlockV1, dlss_nr_preset) == 988);
static_assert(offsetof(ControlBlockV1, dlss_nr_reset_generation) == 992);
static_assert(offsetof(ControlBlockV1, dlss_nr_candidate_frame_count) == 1000);
static_assert(offsetof(ControlBlockV1, dlss_gpu_microseconds) == 1008);
static_assert(offsetof(ControlBlockV1, dlss_nr_gpu_microseconds) == 1012);
static_assert(offsetof(ControlBlockV1, dlss_sr_upscale_width) == 1016);
static_assert(offsetof(ControlBlockV1, dlss_sr_preset) == 1020);
static_assert(offsetof(ControlBlockV1, dlss_sr_region_input_width) == 1024);
static_assert(offsetof(ControlBlockV1, dlss_sr_region_output_height) == 1036);
static_assert(offsetof(ControlBlockV1, dlss_sr_total_gpu_microseconds) == 1040);
static_assert(offsetof(ControlBlockV1, dlss_sr_setup_gpu_microseconds) == 1044);
static_assert(
    offsetof(ControlBlockV1, dlss_sr_composite_gpu_microseconds) == 1048
);
static_assert(offsetof(ControlBlockV1, dlss_sr_peripheral_dlaa_scale) == 1052);
static_assert(offsetof(ControlBlockV1, dlss_sr_transition_width) == 1056);
static_assert(offsetof(ControlBlockV1, openxr_gpu_copy_microseconds) == 1060);
static_assert(offsetof(ControlBlockV1, openxr_gpu_timing_flags) == 1088);
static_assert(
    offsetof(ControlBlockV1, openxr_projection_pixel_shader_invocations) ==
    1112
);
static_assert(
    offsetof(ControlBlockV1, openxr_gpu_timestamp_frequency) == 1168
);
static_assert(
    offsetof(ControlBlockV1, dlss_sr_watchdog_recovery_count) == 1176
);
static_assert(
    offsetof(ControlBlockV1, dlss_sr_watchdog_last_hit_unix_seconds) == 1184
);
static_assert(offsetof(ControlBlockV1, dlss_sr_upscale_height) == 1180);
static_assert(offsetof(ControlBlockV1, dlss_nr_foveation_width) == 1192);
static_assert(offsetof(ControlBlockV1, dlss_nr_transition_width) == 1196);
static_assert(offsetof(ControlBlockV1, dlss_sr_roundness) == 1200);
static_assert(offsetof(ControlBlockV1, dlss_nr_foveation_height) == 1204);
static_assert(offsetof(ControlBlockV1, dlss_nr_roundness) == 1208);
static_assert(offsetof(ControlBlockV1, afw_runtime_state) == 1212);
static_assert(offsetof(ControlBlockV1, afw_runtime_path) == 1232);

void initialize_control_block(ControlBlockV1& block) noexcept;

[[nodiscard]] bool validate_control_block(
    const ControlBlockV1& block
) noexcept;

void set_adapter_id(
    ControlBlockV1& block,
    std::string_view adapter_id
) noexcept;

void set_camera_test_candidate(
    ControlBlockV1& block,
    std::uint64_t candidate_address
) noexcept;

[[nodiscard]] std::uint64_t camera_test_candidate(
    const ControlBlockV1& block
) noexcept;

class ControlWriteGuard {
public:
    explicit ControlWriteGuard(ControlBlockV1& block) noexcept;
    ~ControlWriteGuard();

    ControlWriteGuard(const ControlWriteGuard&) = delete;
    ControlWriteGuard& operator=(const ControlWriteGuard&) = delete;

private:
    ControlBlockV1& block_;
};

[[nodiscard]] bool try_read_control_snapshot(
    const ControlBlockV1& shared,
    ControlBlockV1& snapshot,
    std::uint32_t attempts = 64
) noexcept;

}  // namespace xrfb

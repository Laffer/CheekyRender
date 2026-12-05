#pragma once

#include "xrfb/control_protocol.hpp"

#include <cstdint>
#include <array>
#include <filesystem>
#include <string>

namespace xrfb {

inline constexpr std::uint32_t fg_host_max_wait_ms = 10U;

enum class VrPresentationMode : std::uint32_t {
    mono = 0,
    afr = 1,
    afr_half = 2,
    afw = 3,
    afr_v2 = 4,
    afr_half_v2 = 5,
    afr_dlss_fg = 6,
};

struct RuntimeSettings {
    std::uint32_t config_version{5U};
    std::wstring game_path;
    VrPresentationMode mode{VrPresentationMode::mono};
    std::wstring afw_runtime_path;
    bool afw_moving_history{true};
    bool afw_near_history_compensation{true};
    float afw_history_cutoff_m{5.0F}; // Zero removes the compensation distance cutoff.
    float afw_moving_history_cutoff_m{5.0F}; // Zero allows moving history at any distance.
    float afw_history_depth_visibility_tolerance{0.003F};
    std::array<std::uint32_t,afw_threshold_count> afw_threshold_levels{};
    float render_resolution_scale{1.0F};
    // Last headset-runtime recommendation, cached so the launcher can show
    // the pixel result of the render-scale slider before the next launch.
    std::uint32_t render_reference_width{};
    std::uint32_t render_reference_height{};
    // Multiplier on the OpenXR runtime's recommended per-view dimensions.
    float resolution_scale{1.0F};
    // A non-zero pair overrides render_resolution_scale. These legacy member
    // names are retained so existing settings.ini files migrate without
    // changing the requested FH6 render size.
    std::uint32_t exact_width{};
    std::uint32_t exact_height{};
    bool color_processing_enabled{true};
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
    bool color_filmic_curve{true};
    float color_filmic_toe{0.01F};
    float color_filmic_shoulder{};
    VrsMode vrs_mode{VrsMode::tier2_foveated};
    float vrs_inner_radius{0.40F};
    float vrs_outer_radius{0.75F};
    float vrs_center_width{0.60F};
    float vrs_center_height{0.45F};
    float vrs_height_offset{-0.20F};
    float vrs_roundness{1.0F};
    float vrs_middle_offset{};
    bool dlss_sr_match_foveated{true};
    std::uint32_t dlss_fg_multiplier{2};
    std::uint32_t dlss_fg_resolution_percent{100};
    std::uint32_t dlss_fg_peripheral_percent{50};
    std::uint32_t dlss_fg_peripheral_method{static_cast<std::uint32_t>(FgPeripheralMethod::bidirectional)};
    bool dlss_fg_sharp_center{true};
    bool foveated_output{};
    float output_focus_width{0.6F}, output_focus_height{0.45F}, output_peripheral_scale{0.5F};
    float output_height_offset{-0.20F};
    float dlss_fg_center_width{0.5F}, dlss_fg_center_height{0.4F}, dlss_fg_transition_width{};
    float dlss_fg_height_offset{-0.20F};
    std::uint32_t dlss_fg_depth_bits{32}, dlss_fg_motion_bits{32};
    bool foveated_dlss{true};
    bool dlss_sr_feather_transition{true};
    bool dlss_sr_peripheral_dlaa{true};
    bool dlss_sr_fix_motion_blur{true};
    float dlss_sr_upscale_width{0.60F};
    float dlss_sr_upscale_height{0.45F};
    float dlss_sr_height_offset{-0.20F};
    float dlss_sr_roundness{};
    float dlss_sr_peripheral_dlaa_scale{0.5F};
    float dlss_sr_transition_width{0.08F};
    DlssSrPreset dlss_sr_preset{DlssSrPreset::game};
    bool dlss_nr_setup{};
    bool dlss_neural_rendering{true};
    bool foveated_dlss_nr{true};
    float dlss_nr_foveation_width{0.56F};
    float dlss_nr_foveation_height{0.56F};
    float dlss_nr_roundness{};
    float dlss_nr_transition_width{0.08F};
    float dlss_nr_working_scale{0.8F};
    std::uint32_t dlss_nr_preset{};
    float dlss_nr_intensity{1.0F};
    float dlss_nr_local_tone_strength{1.0F};
    float dlss_nr_local_structure_strength{1.0F};
    float dlss_nr_skin_structure_strength{1.0F};
    bool dlss_nr_automatic_mask{};
    bool dlss_nr_ui_correction{};
    float dlss_nr_paper_white_scale{1.0F};
    float dlss_nr_hdr_transfer_strength{1.0F};
    float dlss_nr_color_strength{1.0F};
    DlssNrDepthConvention dlss_nr_depth_convention{
        DlssNrDepthConvention::game_ngx_flags
    };
    float dlss_nr_motion_scale_x_multiplier{1.0F};
    float dlss_nr_motion_scale_y_multiplier{1.0F};
    bool car_lod_enabled{true};
    float car_lod_distance_scale{4.0F};
    bool car_lod_allow_highest_non_focus{true};
    // Zero preserves FH6's native per-LOD capacity arrays.
    std::uint32_t car_lod_high_detail_capacity{5U};
    bool sync_fps{true};
    bool frame_buffering{false};
    bool transport_triple_buffering{true};
    float seat_x_m{};
    float seat_y_m{};
    float seat_z_m{-0.057F};
    float pitch_offset_degrees{};
    float fov_offset_degrees{};
    float world_scale{1.0F};
    float far_chase_fov_offset_degrees{20.0F};
    Fh6CameraMotionStrength fh6_camera_motion{};
    float menu_scale{1.32F};
    float menu_distance_m{9.3F};
    bool hud_layer{true};
    float hud_layer_width_m{1.6F}, hud_layer_vertical_m{-0.1F}, hud_layer_distance_m{1.4F};
    bool force_minimize{};
    // Latched independently by the game and VR host at startup.
    bool performance_diagnostics{};
    bool disable_warnings{};
    // Hidden diagnostic switch. This is intentionally INI-only so normal
    // camera callbacks carry no writer-snapshot overhead.
    bool camera_writer_telemetry{};
    float afr_ipd_offset_m{0.0F};
    // Legacy member name: this is a signed convergence control,
    // not a physical distance in metres.
    float afr_convergence_m{0.5F};
};

[[nodiscard]] RuntimeSettings default_runtime_settings();

void sanitize_runtime_settings(RuntimeSettings& settings) noexcept;
// Apply one INI key through the same parser used when loading settings.
void set_runtime_settings_text(RuntimeSettings& settings, std::wstring_view text) noexcept;

[[nodiscard]] RuntimeSettings load_runtime_settings(
    const std::filesystem::path& path
);

void save_runtime_settings(
    const std::filesystem::path& path,
    const RuntimeSettings& settings
);

[[nodiscard]] std::filesystem::path default_runtime_settings_path();

// Process-lifetime snapshot: changing the saved setting requires a restart.
[[nodiscard]] bool performance_diagnostics_enabled() noexcept;

void publish_runtime_settings(
    ControlBlockV1& control,
    const RuntimeSettings& settings,
    std::uint64_t generation
) noexcept;

}  // namespace xrfb

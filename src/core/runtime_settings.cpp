#include "xrfb/runtime_settings.hpp"

#include "xrfb/control_protocol.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cwctype>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <stdexcept>
#include <string_view>
#include <type_traits>

namespace xrfb {

namespace {

constexpr std::uint32_t current_config_version = 5U;

[[nodiscard]] std::wstring_view trim(std::wstring_view value) noexcept {
    while (!value.empty() && iswspace(value.front()) != 0) {
        value.remove_prefix(1U);
    }
    while (!value.empty() && iswspace(value.back()) != 0) {
        value.remove_suffix(1U);
    }
    return value;
}

template <typename Value>
[[nodiscard]] bool parse_number(
    const std::wstring_view text,
    Value& result
) noexcept {
    try {
        std::size_t consumed{};
        if constexpr (std::is_floating_point_v<Value>) {
            const auto parsed = std::stof(std::wstring{text}, &consumed);
            if (consumed != text.size() || !std::isfinite(parsed)) {
                return false;
            }
            result = static_cast<Value>(parsed);
        } else {
            const auto parsed = std::stoull(std::wstring{text}, &consumed);
            if (consumed != text.size() ||
                parsed > std::numeric_limits<Value>::max()) {
                return false;
            }
            result = static_cast<Value>(parsed);
        }
        return true;
    } catch (...) {
        return false;
    }
}

[[nodiscard]] bool parse_bool(
    const std::wstring_view text,
    bool& result
) noexcept {
    if (text == L"1" || text == L"true" || text == L"on") {
        result = true;
        return true;
    }
    if (text == L"0" || text == L"false" || text == L"off") {
        result = false;
        return true;
    }
    return false;
}

void apply_setting(
    RuntimeSettings& settings,
    const std::wstring_view key,
    const std::wstring_view value
) noexcept {
    if (key == L"vrsCenterWidth") {
        (void)parse_number(value, settings.vrs_center_width);
        return;
    }
    if (key == L"vrsHeightOffset") {
        (void)parse_number(value, settings.vrs_height_offset);
        return;
    }
    if (key == L"outputHeightOffset") {
        (void)parse_number(value, settings.output_height_offset);
        return;
    }
    if (key == L"dlssFgHeightOffset") {
        (void)parse_number(value, settings.dlss_fg_height_offset);
        return;
    }
    if (key == L"dlssSrHeightOffset") {
        (void)parse_number(value, settings.dlss_sr_height_offset);
        return;
    }
    if (key == L"vrsCenterHeight") {
        (void)parse_number(value, settings.vrs_center_height);
        return;
    }
    if (key == L"vrsRoundness") {
        (void)parse_number(value, settings.vrs_roundness);
        return;
    }
    if (key == L"vrsMiddleOffset") {
        (void)parse_number(value, settings.vrs_middle_offset);
        return;
    }
    if (key == L"dlssSrMatchFoveated" || key == L"vrsMatchDlssSr") {
        (void)parse_bool(value, settings.dlss_sr_match_foveated);
        return;
    }
    if (key == L"performanceDiagnostics") {
        (void)parse_bool(value, settings.performance_diagnostics);
        return;
    }
    if (key == L"disableWarnings") {
        (void)parse_bool(value, settings.disable_warnings);
        return;
    }
    if (key == L"dlssFgPeripheralPercent") {
        (void)parse_number(value, settings.dlss_fg_peripheral_percent);
        return;
    }
    if (key == L"dlssFgPeripheralMethod") {
        (void)parse_number(value, settings.dlss_fg_peripheral_method);
        return;
    }
    if (key == L"foveatedOutput") {
        (void)parse_bool(value, settings.foveated_output);
        return;
    }
    if (key == L"outputFocusWidth") {
        (void)parse_number(value, settings.output_focus_width);
        return;
    }
    if (key == L"outputFocusHeight") {
        (void)parse_number(value, settings.output_focus_height);
        return;
    }
    if (key == L"outputPeripheralScale") {
        (void)parse_number(value, settings.output_peripheral_scale);
        return;
    }
    if (key == L"transportTripleBuffering") {
        (void)parse_bool(value, settings.transport_triple_buffering);
        return;
    }
    // Separate from the chain below, which is at the compiler's nesting limit.
    if (key == L"hudLayer") return void(parse_bool(value, settings.hud_layer));
    if (key == L"hudLayerWidth") return void(parse_number(value, settings.hud_layer_width_m));
    if (key == L"hudLayerVertical") return void(parse_number(value, settings.hud_layer_vertical_m));
    if (key == L"hudLayerDistance") return void(parse_number(value, settings.hud_layer_distance_m));
    if (key == L"configVersion") {
        (void)parse_number(value, settings.config_version);
    } else if (key == L"gamePath") {
        settings.game_path = value;
    } else if (key == L"mode") {
        if (value == L"mono") {
            settings.mode = VrPresentationMode::mono;
        } else if (value == L"afr") {
            settings.mode = VrPresentationMode::afr;
        } else if (value == L"afr-half") {
            settings.mode = VrPresentationMode::afr_half;
        } else if (value == L"afw") {
            settings.mode = VrPresentationMode::afw;
        } else if (value == L"afr-v2" || value == L"aer-v2") {
            settings.mode = VrPresentationMode::afr_v2;
        } else if (value == L"afr-half-v2") {
            settings.mode = VrPresentationMode::afr_half_v2;
        } else if (value == L"afr-dlss-fg") {
            settings.mode = VrPresentationMode::afr_dlss_fg;
        }
    } else if (key == L"afwRuntimePath") {
        settings.afw_runtime_path = value;
    } else if (key == L"afwMovingHistory") {
        (void)parse_bool(value, settings.afw_moving_history);
    } else if (key == L"afwNearHistoryCompensation") {
        (void)parse_bool(value, settings.afw_near_history_compensation);
    } else if (key == L"afwMovingHistoryCutoffMetres") {
        (void)parse_number(value, settings.afw_moving_history_cutoff_m);
    } else if (key == L"afwHistoryCutoffMetres") {
        (void)parse_number(value, settings.afw_history_cutoff_m);
    } else if (key == L"afwHistoricalDepthVisibilityTolerance") {
        (void)parse_number(value, settings.afw_history_depth_visibility_tolerance);
    } else if (key.starts_with(L"afw") && key.ends_with(L"Level")) {
        for(unsigned i=0;i<afw_threshold_count;++i)
            if(key==afw_threshold_setting_keys[i]) (void)parse_number(value,settings.afw_threshold_levels[i]);
    } else if (key == L"openxrOutputScale" || key == L"resolutionScale") {
        (void)parse_number(value, settings.resolution_scale);
    } else if (key == L"renderResolutionScale") {
        (void)parse_number(value, settings.render_resolution_scale);
    } else if (key == L"renderReferenceWidth") {
        (void)parse_number(value, settings.render_reference_width);
    } else if (key == L"renderReferenceHeight") {
        (void)parse_number(value, settings.render_reference_height);
    } else if (key == L"renderWidth" || key == L"exactWidth") {
        (void)parse_number(value, settings.exact_width);
    } else if (key == L"renderHeight" || key == L"exactHeight") {
        (void)parse_number(value, settings.exact_height);
    } else if (key == L"colorProcessingEnabled") {
        (void)parse_bool(value, settings.color_processing_enabled);
    } else if (key == L"colorExposure") {
        (void)parse_number(value, settings.color_exposure_ev);
    } else if (key == L"colorContrast") {
        (void)parse_number(value, settings.color_contrast);
    } else if (key == L"colorContrastPivot") {
        (void)parse_number(value, settings.color_contrast_pivot);
    } else if (key == L"colorSaturation") {
        (void)parse_number(value, settings.color_saturation);
    } else if (key == L"colorVibrance") {
        (void)parse_number(value, settings.color_vibrance);
    } else if (key == L"colorTemperature") {
        (void)parse_number(value, settings.color_temperature);
    } else if (key == L"colorTint") {
        (void)parse_number(value, settings.color_tint);
    } else if (key == L"colorShadowLift") {
        (void)parse_number(value, settings.color_shadow_lift);
    } else if (key == L"colorBlackLevel") {
        (void)parse_number(value, settings.color_black_level);
    } else if (key == L"colorHighlights") {
        (void)parse_number(value, settings.color_highlights);
    } else if (key == L"colorFilmicCurve") {
        (void)parse_bool(value, settings.color_filmic_curve);
    } else if (key == L"colorFilmicToe") {
        (void)parse_number(value, settings.color_filmic_toe);
    } else if (key == L"colorFilmicShoulder") {
        (void)parse_number(value, settings.color_filmic_shoulder);
    } else if (key == L"vrsMode") {
        settings.vrs_mode = value == L"tier2-foveated"
            ? VrsMode::tier2_foveated
            : VrsMode::off;
    } else if (key == L"vrsInnerRadius") {
        (void)parse_number(value, settings.vrs_inner_radius);
        settings.vrs_center_width = settings.vrs_center_height = settings.vrs_inner_radius;
        settings.vrs_middle_offset = settings.vrs_outer_radius - settings.vrs_inner_radius;
    } else if (key == L"vrsOuterRadius") {
        (void)parse_number(value, settings.vrs_outer_radius);
        settings.vrs_middle_offset = settings.vrs_outer_radius - settings.vrs_inner_radius;
    } else if (key == L"dlssFgMultiplier") {
        (void)parse_number(value, settings.dlss_fg_multiplier);
    } else if (key == L"dlssFgResolutionPercent") {
        (void)parse_number(value, settings.dlss_fg_resolution_percent);
    } else if (key == L"dlssFgSharpCenter") {
        (void)parse_bool(value, settings.dlss_fg_sharp_center);
    } else if (key == L"dlssFgCenterWidth") {
        (void)parse_number(value, settings.dlss_fg_center_width);
    } else if (key == L"dlssFgCenterHeight") {
        (void)parse_number(value, settings.dlss_fg_center_height);
    } else if (key == L"dlssFgTransitionWidth") {
        (void)parse_number(value, settings.dlss_fg_transition_width);
    } else if (key == L"foveatedDlss") {
        (void)parse_bool(value, settings.foveated_dlss);
    } else if (key == L"dlssSrFeatherTransition") {
        if (parse_bool(value, settings.dlss_sr_feather_transition)) {
            settings.dlss_sr_transition_width =
                settings.dlss_sr_feather_transition ? 0.08F : 0.0F;
        }
    } else if (key == L"dlssSrPeripheralDlaa") {
        (void)parse_bool(value, settings.dlss_sr_peripheral_dlaa);
    } else if (key == L"dlssSrFixMotionBlur") {
        (void)parse_bool(value, settings.dlss_sr_fix_motion_blur);
    } else if (key == L"dlssSrUpscaleRadius") {
        float legacy_radius{};
        if (parse_number(value, legacy_radius)) {
            settings.dlss_sr_upscale_width = legacy_radius;
            settings.dlss_sr_upscale_height = legacy_radius;
            settings.dlss_sr_roundness = 1.0F;
        }
    } else if (key == L"dlssSrUpscaleWidth") {
        (void)parse_number(value, settings.dlss_sr_upscale_width);
    } else if (key == L"dlssSrUpscaleHeight") {
        (void)parse_number(value, settings.dlss_sr_upscale_height);
    } else if (key == L"dlssSrRoundness") {
        (void)parse_number(value, settings.dlss_sr_roundness);
    } else if (key == L"dlssSrPeripheralDlaaScale") {
        (void)parse_number(value, settings.dlss_sr_peripheral_dlaa_scale);
    } else if (key == L"dlssSrTransitionWidth") {
        (void)parse_number(value, settings.dlss_sr_transition_width);
    } else if (key == L"dlssSrPreset") {
        std::uint32_t preset{};
        if (parse_number(value, preset)) {
            settings.dlss_sr_preset = static_cast<DlssSrPreset>(preset);
        }
    } else if (key == L"dlssNeuralRendering") {
        if (parse_bool(value, settings.dlss_neural_rendering)) {
            // Before setup and live use were split, this one setting enabled
            // both. Preserve that behavior for older settings files.
            settings.dlss_nr_setup = settings.dlss_neural_rendering;
        }
    } else if (key == L"dlssNrSetup") {
        (void)parse_bool(value, settings.dlss_nr_setup);
    } else if (key == L"foveatedDlssNr") {
        (void)parse_bool(value, settings.foveated_dlss_nr);
    } else if (key == L"dlssNrFoveationRadius") {
        float legacy_radius{};
        if (parse_number(value, legacy_radius)) {
            settings.dlss_nr_foveation_width = legacy_radius;
            settings.dlss_nr_foveation_height = legacy_radius;
            settings.dlss_nr_roundness = 1.0F;
        }
    } else if (key == L"dlssNrFoveationWidth") {
        (void)parse_number(value, settings.dlss_nr_foveation_width);
    } else if (key == L"dlssNrFoveationHeight") {
        (void)parse_number(value, settings.dlss_nr_foveation_height);
    } else if (key == L"dlssNrRoundness") {
        (void)parse_number(value, settings.dlss_nr_roundness);
    } else if (key == L"dlssNrTransitionWidth") {
        (void)parse_number(value, settings.dlss_nr_transition_width);
    } else if (key == L"dlssNrUpscaling") {
        // Migrate the short-lived combo setting to the real working scale.
        settings.dlss_nr_working_scale = value == L"on" ? 0.5F : 1.0F;
    } else if (key == L"dlssNrWorkingScale") {
        (void)parse_number(value, settings.dlss_nr_working_scale);
    } else if (key == L"dlssNrPreset") {
        (void)parse_number(value, settings.dlss_nr_preset);
    } else if (key == L"dlssNrIntensity") {
        (void)parse_number(value, settings.dlss_nr_intensity);
    } else if (key == L"dlssNrLocalToneStrength") {
        (void)parse_number(value, settings.dlss_nr_local_tone_strength);
    } else if (key == L"dlssNrLocalStructureStrength") {
        (void)parse_number(value, settings.dlss_nr_local_structure_strength);
    } else if (key == L"dlssNrSkinStructureStrength") {
        (void)parse_number(value, settings.dlss_nr_skin_structure_strength);
    } else if (key == L"dlssNrAutomaticMask") {
        (void)parse_bool(value, settings.dlss_nr_automatic_mask);
    } else if (key == L"dlssNrUiCorrection") {
        (void)parse_bool(value, settings.dlss_nr_ui_correction);
    } else if (key == L"dlssNrPaperWhiteScale") {
        (void)parse_number(value, settings.dlss_nr_paper_white_scale);
    } else if (key == L"dlssNrHdrTransferStrength") {
        (void)parse_number(value, settings.dlss_nr_hdr_transfer_strength);
    } else if (key == L"dlssNrColorStrength") {
        (void)parse_number(value, settings.dlss_nr_color_strength);
    } else if (key == L"dlssNrDepthConvention") {
        settings.dlss_nr_depth_convention = value == L"normal"
            ? DlssNrDepthConvention::normal
            : value == L"reversed"
                ? DlssNrDepthConvention::reversed
                : DlssNrDepthConvention::game_ngx_flags;
    } else if (key == L"dlssNrMotionScaleXMultiplier") {
        (void)parse_number(value, settings.dlss_nr_motion_scale_x_multiplier);
    } else if (key == L"dlssNrMotionScaleYMultiplier") {
        (void)parse_number(value, settings.dlss_nr_motion_scale_y_multiplier);
    } else if (key == L"carLodEnabled") {
        (void)parse_bool(value, settings.car_lod_enabled);
    } else if (key == L"carLodDistanceScale") {
        (void)parse_number(value, settings.car_lod_distance_scale);
    } else if (key == L"carLodAllowHighestNonFocus") {
        (void)parse_bool(value, settings.car_lod_allow_highest_non_focus);
    } else if (key == L"carLodHighDetailCapacity") {
        (void)parse_number(value, settings.car_lod_high_detail_capacity);
    } else if (key == L"syncFps") {
        (void)parse_bool(value, settings.sync_fps);
    } else if (key == L"frameBuffering") {
        (void)parse_bool(value, settings.frame_buffering);
    } else if (key == L"seatX") {
        (void)parse_number(value, settings.seat_x_m);
    } else if (key == L"seatY") {
        (void)parse_number(value, settings.seat_y_m);
    } else if (key == L"seatZ") {
        (void)parse_number(value, settings.seat_z_m);
    } else if (key == L"pitchOffset") {
        (void)parse_number(value, settings.pitch_offset_degrees);
    } else if (key == L"fovOffset") {
        (void)parse_number(value, settings.fov_offset_degrees);
    } else if (key == L"worldScale") {
        (void)parse_number(value, settings.world_scale);
    } else if (key == L"chaseFovOffset") {
        (void)parse_number(value, settings.far_chase_fov_offset_degrees);
    } else if (key == L"cockpitRoadBounce") {
        (void)parse_number(value, settings.fh6_camera_motion.road_bounce);
    } else if (key == L"cockpitBodyMotion") {
        (void)parse_number(value, settings.fh6_camera_motion.body_motion);
    } else if (key == L"cockpitImpactMotion") {
        (void)parse_number(value, settings.fh6_camera_motion.impact_motion);
    } else if (key == L"menuScale") {
        (void)parse_number(value, settings.menu_scale);
    } else if (key == L"menuDistance") {
        (void)parse_number(value, settings.menu_distance_m);
    } else if (key == L"forceMinimize") {
        (void)parse_bool(value, settings.force_minimize);
    } else if (key == L"cameraWriterTelemetry") {
        (void)parse_bool(value, settings.camera_writer_telemetry);
    } else if (key == L"afrIpdOffset") {
        (void)parse_number(value, settings.afr_ipd_offset_m);
    } else if (key == L"afrConvergence") {
        (void)parse_number(value, settings.afr_convergence_m);
    }
}

[[nodiscard]] const wchar_t* mode_name(
    const VrPresentationMode mode
) noexcept {
    switch (mode) {
    case VrPresentationMode::afr_dlss_fg:
        return L"afr-dlss-fg";
    case VrPresentationMode::afr_v2:
        return L"afr-v2";
    case VrPresentationMode::afr_half_v2:
        return L"afr-half-v2";
    case VrPresentationMode::afw:
        return L"afw";
    case VrPresentationMode::afr:
        return L"afr";
    case VrPresentationMode::afr_half:
        return L"afr-half";
    case VrPresentationMode::mono:
    default:
        return L"mono";
    }
}

[[nodiscard]] const wchar_t* vrs_mode_name(const VrsMode mode) noexcept {
    return mode == VrsMode::tier2_foveated
        ? L"tier2-foveated"
        : L"off";
}

template <typename Value>
void sanitize_float(Value& value, const Value fallback, const Value low,
                    const Value high) noexcept {
    if (!std::isfinite(value)) {
        value = fallback;
    }
    value = std::clamp(value, low, high);
}

}  // namespace

RuntimeSettings default_runtime_settings() {
    RuntimeSettings settings{};
    settings.game_path =
        L"C:\\XboxGames\\Forza Horizon 6\\Content\\forzahorizon6.exe";
    return settings;
}

void sanitize_runtime_settings(RuntimeSettings& settings) noexcept {
    settings.config_version = current_config_version;
    if (settings.vrs_mode != VrsMode::off &&
        settings.vrs_mode != VrsMode::tier2_foveated) {
        settings.vrs_mode = VrsMode::tier2_foveated;
    }
    sanitize_float(settings.color_exposure_ev, 0.0F, -4.0F, 4.0F);
    sanitize_float(settings.color_contrast, 1.0F, 0.0F, 2.0F);
    sanitize_float(settings.color_contrast_pivot, 1.0F, 0.01F, 1.0F);
    sanitize_float(settings.color_saturation, 1.20F, 0.0F, 2.0F);
    sanitize_float(settings.color_vibrance, 0.25F, -1.0F, 1.0F);
    sanitize_float(settings.color_temperature, 0.0F, -1.0F, 1.0F);
    sanitize_float(settings.color_tint, 0.0F, -1.0F, 1.0F);
    sanitize_float(settings.color_shadow_lift, 0.0F, -0.25F, 0.25F);
    sanitize_float(settings.color_black_level, -0.004F, -0.1F, 0.1F);
    sanitize_float(settings.color_highlights, 0.0F, -1.0F, 1.0F);
    sanitize_float(settings.color_filmic_toe, 0.01F, 0.0F, 1.0F);
    sanitize_float(settings.color_filmic_shoulder, 0.0F, 0.0F, 1.0F);
    sanitize_float(settings.vrs_inner_radius, 0.40F, 0.05F, 0.95F);
    sanitize_float(settings.vrs_outer_radius, 0.75F, 0.1F, 1.5F);
    sanitize_float(settings.vrs_center_width, 0.60F, 0.05F, 1.0F);
    sanitize_float(settings.vrs_center_height, 0.45F, 0.05F, 1.0F);
    sanitize_float(settings.vrs_height_offset, -0.20F, -1.0F, 1.0F);
    sanitize_float(settings.output_height_offset, -0.20F, -1.0F, 1.0F);
    sanitize_float(settings.dlss_fg_height_offset, -0.20F, -1.0F, 1.0F);
    sanitize_float(settings.dlss_sr_height_offset, -0.20F, -1.0F, 1.0F);

    sanitize_float(settings.vrs_roundness, 1.0F, 0.0F, 1.0F);
    sanitize_float(settings.vrs_middle_offset, 0.0F, 0.0F, 1.0F);
    if (settings.dlss_fg_multiplier != 4U) settings.dlss_fg_multiplier = 2U;
    settings.dlss_fg_resolution_percent = std::clamp(
        (((std::min)(settings.dlss_fg_resolution_percent, 100U) + 12U) / 25U) * 25U, 25U, 100U);
    settings.dlss_fg_peripheral_percent = std::clamp(
        (((std::min)(settings.dlss_fg_peripheral_percent, 100U) + 12U) / 25U) * 25U, 25U, 100U);
    if (settings.dlss_fg_peripheral_method > static_cast<std::uint32_t>(FgPeripheralMethod::dlss))
        settings.dlss_fg_peripheral_method = static_cast<std::uint32_t>(FgPeripheralMethod::bidirectional);
    sanitize_float(settings.dlss_fg_center_width,0.5F,0.2F,1.0F);
    sanitize_float(settings.output_focus_width, 0.6F, 0.2F, 1.0F);
    sanitize_float(settings.output_focus_height, 0.45F, 0.2F, 1.0F);
    sanitize_float(settings.output_peripheral_scale, 0.5F, 0.2F, 1.0F);
    sanitize_float(settings.dlss_fg_center_height,0.4F,0.2F,1.0F);
    sanitize_float(settings.dlss_fg_transition_width,0.0F,0.0F,0.3F);
    // Guide precision is fixed; old profiles cannot retain hidden 16-bit modes.
    settings.dlss_fg_depth_bits=32U;
    settings.dlss_fg_motion_bits=32U;
    sanitize_float(settings.dlss_sr_upscale_width, 0.60F, 0.20F, 1.0F);
    sanitize_float(settings.dlss_sr_upscale_height, 0.45F, 0.20F, 1.0F);
    settings.dlss_sr_roundness = 0.0F;
    sanitize_float(settings.dlss_sr_peripheral_dlaa_scale, 0.5F, 0.20F, 1.0F);
    if (settings.afw_moving_history_cutoff_m != 0.0F)
        sanitize_float(settings.afw_moving_history_cutoff_m, 5.0F, 0.5F, 10.0F);
    if (settings.afw_history_cutoff_m != 0.0F)
        sanitize_float(settings.afw_history_cutoff_m, 5.0F, 0.5F, 10.0F);
    sanitize_float(settings.afw_history_depth_visibility_tolerance, 0.003F, 0.003F, 0.192F);
    settings.afw_history_depth_visibility_tolerance = afw_depth_visibility_tolerances[
        afw_depth_visibility_index(settings.afw_history_depth_visibility_tolerance)];
    for(auto& level:settings.afw_threshold_levels)level=(std::min)(level,6U);
    sanitize_float(settings.dlss_sr_transition_width, 0.08F, 0.0F, 0.30F);
    settings.dlss_sr_feather_transition =
        settings.dlss_sr_transition_width > 0.0F;
    if (settings.dlss_sr_preset != DlssSrPreset::game &&
        settings.dlss_sr_preset != DlssSrPreset::preset_k &&
        settings.dlss_sr_preset != DlssSrPreset::preset_l &&
        settings.dlss_sr_preset != DlssSrPreset::preset_m) {
        settings.dlss_sr_preset = DlssSrPreset::game;
    }
    sanitize_float(settings.dlss_nr_working_scale, 0.8F, 0.5F, 1.0F);
    sanitize_float(settings.dlss_nr_foveation_width, 0.56F, 0.20F, 1.0F);
    sanitize_float(settings.dlss_nr_foveation_height, 0.56F, 0.20F, 1.0F);
    sanitize_float(settings.dlss_nr_roundness, 0.0F, 0.0F, 1.0F);
    sanitize_float(settings.dlss_nr_transition_width, 0.08F, 0.0F, 0.30F);
    settings.dlss_nr_preset = std::min(settings.dlss_nr_preset, 1U);
    sanitize_float(settings.dlss_nr_intensity, 1.0F, 0.0F, 2.0F);
    sanitize_float(settings.dlss_nr_local_tone_strength, 1.0F, 0.0F, 2.0F);
    sanitize_float(
        settings.dlss_nr_local_structure_strength,
        1.0F,
        0.0F,
        2.0F
    );
    sanitize_float(
        settings.dlss_nr_skin_structure_strength,
        1.0F,
        -1.0F,
        2.0F
    );
    sanitize_float(settings.dlss_nr_paper_white_scale, 1.0F, 0.1F, 4.0F);
    sanitize_float(
        settings.dlss_nr_hdr_transfer_strength,
        1.0F,
        0.0F,
        2.0F
    );
    sanitize_float(settings.dlss_nr_color_strength, 1.0F, 0.0F, 2.0F);
    sanitize_float(
        settings.dlss_nr_motion_scale_x_multiplier,
        1.0F,
        -2.0F,
        2.0F
    );
    sanitize_float(
        settings.dlss_nr_motion_scale_y_multiplier,
        1.0F,
        -2.0F,
        2.0F
    );
    if (settings.dlss_nr_depth_convention !=
            DlssNrDepthConvention::game_ngx_flags &&
        settings.dlss_nr_depth_convention != DlssNrDepthConvention::normal &&
        settings.dlss_nr_depth_convention != DlssNrDepthConvention::reversed) {
        settings.dlss_nr_depth_convention =
            DlssNrDepthConvention::game_ngx_flags;
    }
    sanitize_float(settings.car_lod_distance_scale, 4.0F, 0.5F, 5.0F);
    settings.car_lod_high_detail_capacity = std::min(
        settings.car_lod_high_detail_capacity,
        32U
    );
    settings.vrs_outer_radius = std::max(
        settings.vrs_outer_radius,
        settings.vrs_inner_radius + 0.05F
    );
    settings.vrs_outer_radius = std::min(settings.vrs_outer_radius, 1.5F);
    sanitize_float(settings.render_resolution_scale, 1.0F, 0.25F, 2.0F);
    sanitize_float(settings.resolution_scale, 1.0F, 0.25F, 2.0F);
    if (settings.render_reference_width == 0U ||
        settings.render_reference_height == 0U) {
        settings.render_reference_width = 0U;
        settings.render_reference_height = 0U;
    } else {
        settings.render_reference_width = std::clamp(
            settings.render_reference_width,
            320U,
            16384U
        );
        settings.render_reference_height = std::clamp(
            settings.render_reference_height,
            320U,
            16384U
        );
    }
    if (settings.exact_width == 0U || settings.exact_height == 0U) {
        settings.exact_width = 0U;
        settings.exact_height = 0U;
    } else {
        settings.exact_width = std::clamp(
            settings.exact_width,
            320U,
            16384U
        );
        settings.exact_height = std::clamp(
            settings.exact_height,
            320U,
            16384U
        );
    }
    sanitize_float(settings.seat_x_m, 0.0F, -0.2F, 0.2F);
    sanitize_float(settings.seat_y_m, 0.0F, -0.2F, 0.2F);
    sanitize_float(settings.seat_z_m, -0.057F, -0.5F, 0.5F);
    sanitize_float(settings.pitch_offset_degrees, 0.0F, -30.0F, 30.0F);
    sanitize_float(settings.fov_offset_degrees, 0.0F, -50.0F, 20.0F);
    sanitize_float(settings.world_scale, 1.0F, 0.5F, 2.0F);
    sanitize_float(
        settings.far_chase_fov_offset_degrees,
        20.0F,
        0.0F,
        50.0F
    );
    sanitize_float(settings.fh6_camera_motion.road_bounce, 0.0F, 0.0F, 1.0F);
    sanitize_float(settings.fh6_camera_motion.body_motion, 1.0F, 0.0F, 1.0F);
    sanitize_float(settings.fh6_camera_motion.impact_motion, 1.0F, 0.0F, 1.0F);
    sanitize_float(settings.menu_scale, 1.32F, 0.1F, 2.0F);
    sanitize_float(settings.menu_distance_m, 9.3F, 1.0F, 10.0F);
    sanitize_float(settings.hud_layer_width_m, 1.6F, 0.4F, 4.0F);
    sanitize_float(settings.hud_layer_vertical_m, -0.1F, -1.0F, 1.0F);
    sanitize_float(settings.hud_layer_distance_m, 1.4F, 0.5F, 4.0F);
    sanitize_float(settings.afr_ipd_offset_m, 0.0F, -0.75F, 0.75F);
    sanitize_float(settings.afr_convergence_m, 0.5F, -0.5F, 0.5F);
}

RuntimeSettings load_runtime_settings(const std::filesystem::path& path) {
    auto settings = default_runtime_settings();
    std::wifstream stream{path};
    if (!stream) {
        return settings;
    }
    stream.imbue(std::locale::classic());
    std::wstring line;
    bool in_settings_section{};
    bool independent_fg_scales{};
    bool legacy_fg_center{};
    while (std::getline(stream, line)) {
        const auto text = trim(line);
        if (text.empty() || text.front() == L';' || text.front() == L'#') {
            continue;
        }
        if (text.front() == L'[' && text.back() == L']') {
            in_settings_section = text == L"[Settings]";
            continue;
        }
        if (!in_settings_section) {
            continue;
        }
        const auto delimiter = text.find(L'=');
        if (delimiter == std::wstring_view::npos) {
            continue;
        }
        if (trim(text.substr(0U, delimiter)) == L"dlssFgPeripheralPercent") independent_fg_scales = true;
        if (trim(text.substr(0U, delimiter)) == L"dlssFgSharpCenter") legacy_fg_center = true;
        apply_setting(
            settings,
            trim(text.substr(0U, delimiter)),
            trim(text.substr(delimiter + 1U))
        );
    }
    // Older profiles used the main scale for periphery and a fixed 100% center.
    if (!independent_fg_scales && legacy_fg_center && settings.dlss_fg_sharp_center) {
        settings.dlss_fg_peripheral_percent = settings.dlss_fg_resolution_percent;
        settings.dlss_fg_resolution_percent = 100;
    }
    sanitize_runtime_settings(settings);
    return settings;
}

void set_runtime_settings_text(RuntimeSettings& settings, std::wstring_view text) noexcept {
    while (!text.empty()) {
        const auto newline = text.find(L'\n');
        const auto line = text.substr(0U, newline);
        const auto split = line.find(L'=');
        if (split != std::wstring_view::npos)
            apply_setting(settings, trim(line.substr(0U, split)), trim(line.substr(split + 1U)));
        if (newline == std::wstring_view::npos) break;
        text.remove_prefix(newline + 1U);
    }
    sanitize_runtime_settings(settings);
}

void save_runtime_settings(
    const std::filesystem::path& path,
    const RuntimeSettings& source
) {
    auto settings = source;
    sanitize_runtime_settings(settings);
    const auto directory = path.parent_path();
    if (!directory.empty()) {
        std::filesystem::create_directories(directory);
    }
    auto temporary = path;
    temporary += L".writing";
    {
        std::wofstream stream{temporary, std::ios::trunc};
        if (!stream) {
            throw std::runtime_error("failed to create runtime settings");
        }
        stream.imbue(std::locale::classic());
        stream << L"[Settings]\n"
               << L"configVersion=" << settings.config_version << L'\n'
               << L"gamePath=" << settings.game_path << L'\n'
               << L"mode=" << mode_name(settings.mode) << L'\n'
               << L"afwRuntimePath=" << settings.afw_runtime_path << L'\n'
               << L"afwMovingHistory=" << (settings.afw_moving_history ? 1 : 0) << L'\n'
               << L"afwNearHistoryCompensation=" << (settings.afw_near_history_compensation ? 1 : 0) << L'\n'
               << L"afwMovingHistoryCutoffMetres=" << settings.afw_moving_history_cutoff_m << L'\n'
               << L"afwHistoryCutoffMetres=" << settings.afw_history_cutoff_m << L'\n'
               << L"afwHistoricalDepthVisibilityTolerance=" << settings.afw_history_depth_visibility_tolerance << L'\n'
               << afw_threshold_setting_keys[0] << L'=' << settings.afw_threshold_levels[0] << L'\n'
               << afw_threshold_setting_keys[1] << L'=' << settings.afw_threshold_levels[1] << L'\n'
               << afw_threshold_setting_keys[2] << L'=' << settings.afw_threshold_levels[2] << L'\n'
               << afw_threshold_setting_keys[3] << L'=' << settings.afw_threshold_levels[3] << L'\n'
               << afw_threshold_setting_keys[4] << L'=' << settings.afw_threshold_levels[4] << L'\n'
               << afw_threshold_setting_keys[5] << L'=' << settings.afw_threshold_levels[5] << L'\n'
               << std::fixed << std::setprecision(6)
               << L"renderResolutionScale="
               << settings.render_resolution_scale << L'\n'
               << L"renderReferenceWidth="
               << settings.render_reference_width << L'\n'
               << L"renderReferenceHeight="
               << settings.render_reference_height << L'\n'
               << L"renderWidth=" << settings.exact_width << L'\n'
               << L"renderHeight=" << settings.exact_height << L'\n'
               << L"openxrOutputScale=" << settings.resolution_scale << L'\n'
               << L"colorProcessingEnabled="
               << (settings.color_processing_enabled ? 1 : 0) << L'\n'
               << L"colorExposure=" << settings.color_exposure_ev << L'\n'
               << L"colorContrast=" << settings.color_contrast << L'\n'
               << L"colorContrastPivot=" << settings.color_contrast_pivot << L'\n'
               << L"colorSaturation=" << settings.color_saturation << L'\n'
               << L"colorVibrance=" << settings.color_vibrance << L'\n'
               << L"colorTemperature=" << settings.color_temperature << L'\n'
               << L"colorTint=" << settings.color_tint << L'\n'
               << L"colorShadowLift=" << settings.color_shadow_lift << L'\n'
               << L"colorBlackLevel=" << settings.color_black_level << L'\n'
               << L"colorHighlights=" << settings.color_highlights << L'\n'
               << L"colorFilmicCurve="
               << (settings.color_filmic_curve ? 1 : 0) << L'\n'
               << L"colorFilmicToe=" << settings.color_filmic_toe << L'\n'
               << L"colorFilmicShoulder="
               << settings.color_filmic_shoulder << L'\n'
               << L"vrsMode=" << vrs_mode_name(settings.vrs_mode) << L'\n'
               << L"vrsCenterWidth=" << settings.vrs_center_width << L'\n'
               << L"vrsCenterHeight=" << settings.vrs_center_height << L'\n'
               << L"vrsHeightOffset=" << settings.vrs_height_offset << L'\n'
               << L"outputHeightOffset=" << settings.output_height_offset << L'\n'
               << L"dlssFgHeightOffset=" << settings.dlss_fg_height_offset << L'\n'
               << L"dlssSrHeightOffset=" << settings.dlss_sr_height_offset << L'\n'

               << L"vrsRoundness=" << settings.vrs_roundness << L'\n'
               << L"vrsMiddleOffset=" << settings.vrs_middle_offset << L'\n'
               << L"dlssSrMatchFoveated=" << (settings.dlss_sr_match_foveated ? 1 : 0) << L'\n'
               << L"dlssFgMultiplier=" << settings.dlss_fg_multiplier << L'\n'
               << L"dlssFgResolutionPercent=" << settings.dlss_fg_resolution_percent << L'\n'
               << L"dlssFgPeripheralPercent=" << settings.dlss_fg_peripheral_percent << L'\n'
               << L"dlssFgPeripheralMethod=" << settings.dlss_fg_peripheral_method << L'\n'
               << L"foveatedOutput=" << (settings.foveated_output ? 1 : 0) << L'\n'
               << L"outputFocusWidth=" << settings.output_focus_width << L'\n'
               << L"outputFocusHeight=" << settings.output_focus_height << L'\n'
               << L"outputPeripheralScale=" << settings.output_peripheral_scale << L'\n'
               << L"dlssFgSharpCenter=" << (settings.dlss_fg_sharp_center?1:0) << L'\n'
               << L"dlssFgCenterWidth=" << settings.dlss_fg_center_width << L'\n'
               << L"dlssFgCenterHeight=" << settings.dlss_fg_center_height << L'\n'
               << L"dlssFgTransitionWidth=" << settings.dlss_fg_transition_width << L'\n'
               << L"foveatedDlss=" << (settings.foveated_dlss ? 1 : 0)
               << L'\n'
               << L"dlssSrFeatherTransition="
               << (settings.dlss_sr_feather_transition ? 1 : 0) << L'\n'
               << L"dlssSrPeripheralDlaa="
               << (settings.dlss_sr_peripheral_dlaa ? 1 : 0) << L'\n'
               << L"dlssSrFixMotionBlur="
               << (settings.dlss_sr_fix_motion_blur ? 1 : 0) << L'\n'
               << L"dlssSrUpscaleWidth="
               << settings.dlss_sr_upscale_width << L'\n'
               << L"dlssSrUpscaleHeight="
               << settings.dlss_sr_upscale_height << L'\n'
               << L"dlssSrPeripheralDlaaScale="
               << settings.dlss_sr_peripheral_dlaa_scale << L'\n'
               << L"dlssSrTransitionWidth="
               << settings.dlss_sr_transition_width << L'\n'
               << L"dlssSrPreset="
               << static_cast<std::uint32_t>(settings.dlss_sr_preset) << L'\n'
               << L"dlssNeuralRendering="
               << (settings.dlss_neural_rendering ? 1 : 0) << L'\n'
               << L"dlssNrSetup=" << (settings.dlss_nr_setup ? 1 : 0) << L'\n'
               << L"foveatedDlssNr="
               << (settings.foveated_dlss_nr ? 1 : 0) << L'\n'
               << L"dlssNrFoveationWidth="
               << settings.dlss_nr_foveation_width << L'\n'
               << L"dlssNrFoveationHeight="
               << settings.dlss_nr_foveation_height << L'\n'
               << L"dlssNrRoundness=" << settings.dlss_nr_roundness << L'\n'
               << L"dlssNrTransitionWidth="
               << settings.dlss_nr_transition_width << L'\n'
               << L"dlssNrWorkingScale="
               << settings.dlss_nr_working_scale << L'\n'
               << L"dlssNrPreset=" << settings.dlss_nr_preset << L'\n'
               << L"dlssNrIntensity=" << settings.dlss_nr_intensity << L'\n'
               << L"dlssNrLocalToneStrength="
               << settings.dlss_nr_local_tone_strength << L'\n'
               << L"dlssNrLocalStructureStrength="
               << settings.dlss_nr_local_structure_strength << L'\n'
               << L"dlssNrSkinStructureStrength="
               << settings.dlss_nr_skin_structure_strength << L'\n'
               << L"dlssNrAutomaticMask="
               << (settings.dlss_nr_automatic_mask ? 1 : 0) << L'\n'
               << L"dlssNrUiCorrection="
               << (settings.dlss_nr_ui_correction ? 1 : 0) << L'\n'
               << L"dlssNrPaperWhiteScale="
               << settings.dlss_nr_paper_white_scale << L'\n'
               << L"dlssNrHdrTransferStrength="
               << settings.dlss_nr_hdr_transfer_strength << L'\n'
               << L"dlssNrColorStrength="
               << settings.dlss_nr_color_strength << L'\n'
               << L"dlssNrDepthConvention="
               << (settings.dlss_nr_depth_convention ==
                       DlssNrDepthConvention::normal
                    ? L"normal"
                    : settings.dlss_nr_depth_convention ==
                          DlssNrDepthConvention::reversed
                        ? L"reversed"
                        : L"game") << L'\n'
               << L"dlssNrMotionScaleXMultiplier="
               << settings.dlss_nr_motion_scale_x_multiplier << L'\n'
               << L"dlssNrMotionScaleYMultiplier="
               << settings.dlss_nr_motion_scale_y_multiplier << L'\n'
               << L"carLodEnabled="
               << (settings.car_lod_enabled ? 1 : 0) << L'\n'
               << L"carLodDistanceScale="
               << settings.car_lod_distance_scale << L'\n'
               << L"carLodAllowHighestNonFocus="
               << (settings.car_lod_allow_highest_non_focus ? 1 : 0)
               << L'\n'
               << L"carLodHighDetailCapacity="
               << settings.car_lod_high_detail_capacity << L'\n'
               << L"syncFps=" << (settings.sync_fps ? 1 : 0) << L'\n'
               << L"frameBuffering=" << (settings.frame_buffering ? 1 : 0) << L'\n'
               << L"transportTripleBuffering=" << (settings.transport_triple_buffering ? 1 : 0) << L'\n'
               << L"seatX=" << settings.seat_x_m << L'\n'
               << L"seatY=" << settings.seat_y_m << L'\n'
               << L"seatZ=" << settings.seat_z_m << L'\n'
               << L"pitchOffset=" << settings.pitch_offset_degrees << L'\n'
               << L"fovOffset=" << settings.fov_offset_degrees << L'\n'
               << L"worldScale=" << settings.world_scale << L'\n'
               << L"chaseFovOffset="
               << settings.far_chase_fov_offset_degrees << L'\n'
               << L"cockpitRoadBounce=" << settings.fh6_camera_motion.road_bounce << L'\n'
               << L"cockpitBodyMotion=" << settings.fh6_camera_motion.body_motion << L'\n'
               << L"cockpitImpactMotion=" << settings.fh6_camera_motion.impact_motion << L'\n'
               << L"menuScale=" << settings.menu_scale << L'\n'
               << L"menuDistance=" << settings.menu_distance_m << L'\n'
               << L"hudLayer=" << (settings.hud_layer ? 1 : 0) << L'\n'
               << L"hudLayerWidth=" << settings.hud_layer_width_m << L'\n'
               << L"hudLayerVertical=" << settings.hud_layer_vertical_m << L'\n'
               << L"hudLayerDistance=" << settings.hud_layer_distance_m << L'\n'
               << L"forceMinimize="
               << (settings.force_minimize ? 1 : 0) << L'\n'
               << L"performanceDiagnostics="
               << (settings.performance_diagnostics ? 1 : 0) << L'\n'
               << L"disableWarnings="
               << (settings.disable_warnings ? 1 : 0) << L'\n'
               << L"cameraWriterTelemetry="
               << (settings.camera_writer_telemetry ? 1 : 0) << L'\n'
               << L"afrIpdOffset=" << settings.afr_ipd_offset_m << L'\n'
               << L"afrConvergence=" << settings.afr_convergence_m << L'\n';
        stream.flush();
        if (!stream) {
            throw std::runtime_error("failed to write runtime settings");
        }
    }
    if (MoveFileExW(
            temporary.c_str(),
            path.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH
        ) == FALSE) {
        const auto error = GetLastError();
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        throw std::runtime_error(
            "failed to publish runtime settings: Windows error " +
            std::to_string(error)
        );
    }
}

bool performance_diagnostics_enabled() noexcept {
    static const bool enabled = []() noexcept {
        try {
            return load_runtime_settings(default_runtime_settings_path())
                .performance_diagnostics;
        } catch (...) {
            return false;
        }
    }();
    return enabled;
}

std::filesystem::path default_runtime_settings_path() {
    std::array<wchar_t, 32768> buffer{};
    const auto length = GetEnvironmentVariableW(
        L"LOCALAPPDATA",
        buffer.data(),
        static_cast<DWORD>(buffer.size())
    );
    if (length == 0U || length >= buffer.size()) {
        throw std::runtime_error("LOCALAPPDATA is unavailable");
    }
    const auto local_app_data = std::filesystem::path{
        std::wstring_view{buffer.data(), length}
    };
    const auto path = local_app_data / L"CheekyRender" / L"settings.ini";
    std::error_code error;
    if (!std::filesystem::exists(path, error)) {
        error.clear();
        std::filesystem::create_directories(path.parent_path(), error);
        if (!error) {
            error.clear();
            std::filesystem::copy_file(
                local_app_data / L"XRFrameBridge" / L"settings.ini",
                path,
                std::filesystem::copy_options::skip_existing,
                error
            );
        }
    }
    return path;
}

void publish_runtime_settings(
    ControlBlockV1& control,
    const RuntimeSettings& source,
    const std::uint64_t generation
) noexcept {
    auto settings = source;
    sanitize_runtime_settings(settings);
    control.settings_generation = generation;
    control.resolution_scale = settings.resolution_scale;
    // Exact dimensions now configure FH6 before launch. The OpenXR host only
    // consumes a scale relative to the captured render surface.
    control.exact_width = 0U;
    control.exact_height = 0U;
    control.seat_offset_xyz[0] = settings.seat_x_m;
    control.seat_offset_xyz[1] = settings.seat_y_m;
    control.seat_offset_xyz[2] = settings.seat_z_m;
    control.pitch_offset_degrees = settings.pitch_offset_degrees;
    control.fov_offset_degrees = settings.fov_offset_degrees;
    control.world_scale = settings.world_scale;
    control.far_chase_fov_offset_degrees =
        settings.far_chase_fov_offset_degrees;
    control.fh6_camera_motion = settings.fh6_camera_motion;
    control.menu_scale = settings.menu_scale;
    control.menu_distance_m = settings.menu_distance_m;
    control.car_lod_distance_scale = settings.car_lod_distance_scale;
    control.car_lod_setting_flags =
        (settings.car_lod_enabled
            ? static_cast<std::uint32_t>(CarLodSettingFlags::enabled)
            : 0U) |
        (settings.car_lod_allow_highest_non_focus
            ? static_cast<std::uint32_t>(
                CarLodSettingFlags::allow_highest_non_focus
            )
            : 0U);
    control.car_lod_high_detail_capacity =
        settings.car_lod_high_detail_capacity;
    control.hud_layer = settings.hud_layer ? 1U : 0U;
    control.hud_layer_width_m = settings.hud_layer_width_m;
    control.hud_layer_vertical_m = settings.hud_layer_vertical_m;
    control.hud_layer_distance_m = settings.hud_layer_distance_m;
    control.ipd_offset_m = settings.afr_ipd_offset_m;
    control.convergence_m = settings.afr_convergence_m;
    control.color_exposure_ev = settings.color_exposure_ev;
    control.color_contrast = settings.color_contrast;
    control.color_contrast_pivot = settings.color_contrast_pivot;
    control.color_saturation = settings.color_saturation;
    control.color_vibrance = settings.color_vibrance;
    control.color_temperature = settings.color_temperature;
    control.color_tint = settings.color_tint;
    control.color_shadow_lift = settings.color_shadow_lift;
    control.color_black_level = settings.color_black_level;
    control.color_highlights = settings.color_highlights;
    control.color_filmic_toe = settings.color_filmic_toe;
    control.color_filmic_shoulder = settings.color_filmic_shoulder;
    auto flags = RuntimeSettingFlags::none;
    const auto add_flag = [&](const RuntimeSettingFlags flag) {
        flags = static_cast<RuntimeSettingFlags>(
            static_cast<std::uint32_t>(flags) |
            static_cast<std::uint32_t>(flag)
        );
    };
    if (settings.sync_fps) {
        add_flag(RuntimeSettingFlags::sync_fps);
    }
    if (settings.frame_buffering) {
        add_flag(RuntimeSettingFlags::frame_buffering);
    }
    if (settings.transport_triple_buffering) {
        add_flag(RuntimeSettingFlags::transport_triple_buffering);
    }
    // Compatibility bit for existing readers; per-eye repair is no longer optional.
    add_flag(RuntimeSettingFlags::shadow_same_eye_history);
    if (settings.force_minimize) {
        add_flag(RuntimeSettingFlags::force_minimize);
    }
    if (settings.disable_warnings) {
        add_flag(RuntimeSettingFlags::disable_warnings);
    }
    if (settings.color_filmic_curve) {
        add_flag(RuntimeSettingFlags::filmic_curve);
    }
    if (settings.color_processing_enabled) {
        add_flag(RuntimeSettingFlags::color_processing);
    }
    if (settings.camera_writer_telemetry) {
        add_flag(RuntimeSettingFlags::camera_writer_telemetry);
    }
    if (settings.dlss_neural_rendering) {
        add_flag(RuntimeSettingFlags::dlss_neural_rendering);
    }
    if (settings.dlss_nr_setup) {
        add_flag(RuntimeSettingFlags::dlss_nr_setup);
    }
    if (settings.foveated_dlss_nr) {
        add_flag(RuntimeSettingFlags::foveated_dlss_nr);
    }
    if (settings.foveated_dlss) {
        add_flag(RuntimeSettingFlags::foveated_dlss);
    }
    if (settings.dlss_sr_feather_transition) {
        add_flag(RuntimeSettingFlags::dlss_sr_feather_transition);
    }
    if (settings.dlss_sr_peripheral_dlaa) {
        add_flag(RuntimeSettingFlags::dlss_sr_peripheral_dlaa);
    }
    if (settings.dlss_sr_fix_motion_blur) {
        add_flag(RuntimeSettingFlags::dlss_sr_fix_motion_blur);
    }
    control.runtime_setting_flags = static_cast<std::uint32_t>(flags);
    control.vrs_mode = static_cast<std::uint32_t>(settings.vrs_mode);
    control.vrs_inner_radius = settings.vrs_inner_radius;
    control.vrs_outer_radius = settings.vrs_outer_radius;
    control.vrs_center_width = settings.vrs_center_width;
    control.vrs_center_height = settings.vrs_center_height;
    control.vrs_height_offset = settings.vrs_height_offset;
    control.output_height_offset = settings.output_height_offset;
    control.dlss_fg_height_offset = settings.dlss_fg_height_offset;
    control.dlss_sr_height_offset = settings.dlss_sr_match_foveated
        ? settings.vrs_height_offset : settings.dlss_sr_height_offset;
    control.vrs_roundness = settings.vrs_roundness;
    control.vrs_middle_offset = settings.vrs_middle_offset;
    control.dlss_sr_match_foveated = settings.dlss_sr_match_foveated ? 1U : 0U;
    control.dlss_fg_multiplier = settings.dlss_fg_multiplier;
    control.dlss_fg_resolution_percent = settings.dlss_fg_resolution_percent;
    control.dlss_fg_peripheral_percent = settings.dlss_fg_peripheral_percent;
    control.dlss_fg_peripheral_method = settings.dlss_fg_peripheral_method;
    control.fg_host_selection_delay_ms = fg_host_max_wait_ms;
    control.foveated_output = settings.foveated_output ? 1U : 0U;
    control.output_focus_width = settings.output_focus_width;
    control.output_focus_height = settings.output_focus_height;
    control.output_peripheral_scale = settings.output_peripheral_scale;
    control.dlss_fg_sharp_center=settings.dlss_fg_sharp_center?1U:0U;
    control.dlss_fg_center_width=settings.dlss_fg_center_width;
    control.dlss_fg_center_height=settings.dlss_fg_center_height;
    control.dlss_fg_transition_width=settings.dlss_fg_transition_width;
    control.dlss_fg_depth_bits=settings.dlss_fg_depth_bits;
    control.dlss_fg_motion_bits=settings.dlss_fg_motion_bits;
    control.dlss_sr_upscale_width = settings.dlss_sr_match_foveated
        ? settings.vrs_center_width : settings.dlss_sr_upscale_width;
    control.dlss_sr_upscale_height = settings.dlss_sr_match_foveated
        ? settings.vrs_center_height : settings.dlss_sr_upscale_height;
    control.dlss_sr_roundness = settings.dlss_sr_roundness;
    control.dlss_sr_peripheral_dlaa_scale =
        settings.dlss_sr_peripheral_dlaa_scale;
    control.dlss_sr_transition_width = settings.dlss_sr_transition_width;
    control.dlss_sr_preset = static_cast<std::uint32_t>(
        settings.dlss_sr_preset
    );
    control.dlss_nr_intensity = settings.dlss_nr_intensity;
    control.dlss_nr_local_tone_strength =
        settings.dlss_nr_local_tone_strength;
    control.dlss_nr_local_structure_strength =
        settings.dlss_nr_local_structure_strength;
    control.dlss_nr_skin_structure_strength =
        settings.dlss_nr_skin_structure_strength;
    control.dlss_nr_paper_white_scale = settings.dlss_nr_paper_white_scale;
    control.dlss_nr_hdr_transfer_strength =
        settings.dlss_nr_hdr_transfer_strength;
    control.dlss_nr_color_strength = settings.dlss_nr_color_strength;
    control.dlss_nr_motion_scale_x_multiplier =
        settings.dlss_nr_motion_scale_x_multiplier;
    control.dlss_nr_motion_scale_y_multiplier =
        settings.dlss_nr_motion_scale_y_multiplier;
    control.dlss_nr_setting_flags =
        (settings.dlss_nr_automatic_mask
            ? static_cast<std::uint32_t>(
                DlssNrSettingFlags::automatic_mask
            )
            : 0U) |
        (settings.dlss_nr_ui_correction
            ? static_cast<std::uint32_t>(DlssNrSettingFlags::ui_correction)
            : 0U);
    control.dlss_nr_depth_convention = static_cast<std::uint32_t>(
        settings.dlss_nr_depth_convention
    );
    control.dlss_nr_working_scale = settings.dlss_nr_working_scale;
    control.dlss_nr_preset = settings.dlss_nr_preset;
    control.dlss_nr_foveation_width = settings.dlss_nr_foveation_width;
    control.dlss_nr_foveation_height = settings.dlss_nr_foveation_height;
    control.dlss_nr_roundness = settings.dlss_nr_roundness;
    control.dlss_nr_transition_width = settings.dlss_nr_transition_width;
    switch (settings.mode) {
    case VrPresentationMode::afr_dlss_fg:
        control.render_mode = static_cast<std::uint32_t>(RenderMode::alternate_stereo_dlss_fg);
        control.cadence = static_cast<std::uint32_t>(Cadence::full);
        break;
    case VrPresentationMode::afr_v2:
        control.render_mode = static_cast<std::uint32_t>(
            RenderMode::alternate_stereo_v2
        );
        control.cadence = static_cast<std::uint32_t>(Cadence::full);
        break;
    case VrPresentationMode::afr_half_v2:
        control.render_mode = static_cast<std::uint32_t>(
            RenderMode::alternate_stereo_v2
        );
        control.cadence = static_cast<std::uint32_t>(
            Cadence::half_interpolated
        );
        break;
    case VrPresentationMode::afw:
        control.render_mode = static_cast<std::uint32_t>(
            RenderMode::alternate_frame_warping
        );
        control.cadence = static_cast<std::uint32_t>(Cadence::full);
        break;
    case VrPresentationMode::afr:
        control.render_mode = static_cast<std::uint32_t>(
            RenderMode::alternate_stereo
        );
        control.cadence = static_cast<std::uint32_t>(Cadence::full);
        break;
    case VrPresentationMode::afr_half:
        control.render_mode = static_cast<std::uint32_t>(
            RenderMode::alternate_stereo
        );
        control.cadence = static_cast<std::uint32_t>(
            Cadence::half_interpolated
        );
        break;
    case VrPresentationMode::mono:
    default:
        control.render_mode = static_cast<std::uint32_t>(RenderMode::mono);
        control.cadence = static_cast<std::uint32_t>(Cadence::full);
        break;
    }
    constexpr float afw_cutoffs[]{0.5F, 1.0F, 2.0F, 5.0F, 10.0F, 0.0F};
    std::uint32_t cutoff{};
    for (std::uint32_t i{1U}; i < std::size(afw_cutoffs); ++i)
        if (std::abs(settings.afw_history_cutoff_m - afw_cutoffs[i]) <
            std::abs(settings.afw_history_cutoff_m - afw_cutoffs[cutoff])) cutoff = i;
    std::uint32_t moving_cutoff{};
    for (std::uint32_t i{1U}; i < std::size(afw_cutoffs); ++i)
        if (std::abs(settings.afw_moving_history_cutoff_m - afw_cutoffs[i]) <
            std::abs(settings.afw_moving_history_cutoff_m - afw_cutoffs[moving_cutoff])) moving_cutoff = i;
    control.afw_options = (((moving_cutoff + 1U) % 6U) << 26U) | (settings.afw_moving_history ? 1U : 0U) |
        (settings.afw_near_history_compensation ? 2U : 0U) | (cutoff << 2U) |
        (afw_depth_visibility_index(settings.afw_history_depth_visibility_tolerance) << 5U);
    for(unsigned i=0;i<afw_threshold_count;++i)
        control.afw_options|=(std::min)(settings.afw_threshold_levels[i],6U)<<(8U+3U*i);
    std::fill(std::begin(control.afw_runtime_path),
              std::end(control.afw_runtime_path), L'\0');
    std::copy_n(settings.afw_runtime_path.begin(),
                (std::min)(settings.afw_runtime_path.size(),
                           std::size(control.afw_runtime_path) - 1U),
                control.afw_runtime_path);
}

}  // namespace xrfb

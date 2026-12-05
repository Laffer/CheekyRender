#include "xrfb/control_protocol.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>

namespace xrfb {

namespace {

[[nodiscard]] std::atomic_ref<std::uint64_t> sequence_ref(
    ControlBlockV1& block
) noexcept {
    return std::atomic_ref<std::uint64_t>(block.sequence);
}

}  // namespace

void initialize_control_block(ControlBlockV1& block) noexcept {
    std::memset(&block, 0, sizeof(block));
    block.magic = control_magic;
    block.abi_major = control_abi_major;
    block.abi_minor = control_abi_minor;
    block.byte_size = static_cast<std::uint32_t>(sizeof(block));
    block.render_mode = static_cast<std::uint32_t>(RenderMode::mono);
    block.cadence = static_cast<std::uint32_t>(Cadence::full);
    block.next_eye = static_cast<std::uint32_t>(Eye::left);
    block.runtime_state =
        static_cast<std::uint32_t>(RuntimeState::stopped);
    block.world_scale = 1.0F;
    block.afw_options = 3U | (3U << 2U) | (4U << 26U); // 5 m near and moving-history cutoffs.
    block.fg_host_selection_delay_ms = 10U;
    block.resolution_scale = 1.0F;
    block.menu_scale = 1.32F;
    block.menu_distance_m = 9.3F;
    block.seat_offset_xyz[2] = -0.057F;
    block.ipd_offset_m = 0.0F;
    block.convergence_m = 0.5F;
    block.color_contrast = 1.0F;
    block.color_contrast_pivot = 1.0F;
    block.color_saturation = 1.20F;
    block.color_vibrance = 0.25F;
    block.color_black_level = -0.004F;
    block.color_filmic_toe = 0.01F;
    block.vrs_inner_radius = 0.40F;
    block.vrs_outer_radius = 0.75F;
    block.vrs_center_width = 0.6F;
    block.vrs_center_height = 0.45F;
    block.vrs_height_offset = block.dlss_sr_height_offset =
        block.dlss_fg_height_offset = block.output_height_offset = -0.20F;
    block.dlss_sr_match_foveated = 1U;
    block.vrs_roundness = 1.0F;
    block.vrs_middle_offset = 0.0F;
    block.far_chase_fov_offset_degrees = 20.0F;
    block.dlss_fg_multiplier = 2;
    block.hud_layer_width_m = 1.6F;
    block.hud_layer_vertical_m = -0.1F;
    block.hud_layer_distance_m = 1.4F;
    block.fh6_camera_motion = {};
    block.dlss_fg_resolution_percent = 100;
    block.dlss_fg_peripheral_percent = 50;
    block.dlss_fg_peripheral_method = static_cast<std::uint32_t>(FgPeripheralMethod::bidirectional);
    block.dlss_fg_sharp_center = 1;
    block.output_focus_width = 0.6F;
    block.output_focus_height = 0.45F;
    block.output_peripheral_scale = 0.5F;
    block.dlss_fg_center_width=0.5F;block.dlss_fg_center_height=0.4F;block.dlss_fg_transition_width=0.0F;
    block.dlss_fg_depth_bits=32;block.dlss_fg_motion_bits=32;
    block.dlss_sr_upscale_width = 0.6F;
    block.dlss_sr_upscale_height = 0.45F;
    block.dlss_nr_foveation_width = 0.56F;
    block.dlss_nr_foveation_height = 0.56F;
    block.dlss_sr_peripheral_dlaa_scale = 0.5F;
    block.dlss_sr_transition_width = 0.08F;
    block.car_lod_distance_scale = 4.0F;
    block.car_lod_setting_flags =
        static_cast<std::uint32_t>(CarLodSettingFlags::enabled) |
        static_cast<std::uint32_t>(
            CarLodSettingFlags::allow_highest_non_focus
        );
    block.car_lod_high_detail_capacity = 5U;
    block.car_lod_applied_distance_scale = 1.0F;
    block.vrs_mode = static_cast<std::uint32_t>(VrsMode::tier2_foveated);
    block.dlss_nr_intensity = 1.0F;
    block.dlss_nr_local_tone_strength = 1.0F;
    block.dlss_nr_local_structure_strength = 1.0F;
    block.dlss_nr_skin_structure_strength = 1.0F;
    block.dlss_nr_paper_white_scale = 1.0F;
    block.dlss_nr_hdr_transfer_strength = 1.0F;
    block.dlss_nr_color_strength = 1.0F;
    block.dlss_nr_motion_scale_x_multiplier = 1.0F;
    block.dlss_nr_motion_scale_y_multiplier = 1.0F;
    block.dlss_nr_depth_convention = static_cast<std::uint32_t>(
        DlssNrDepthConvention::game_ngx_flags
    );
    block.dlss_nr_working_scale = 0.8F;
    block.runtime_setting_flags =
        static_cast<std::uint32_t>(RuntimeSettingFlags::sync_fps) |
        static_cast<std::uint32_t>(RuntimeSettingFlags::dlss_neural_rendering) |
        static_cast<std::uint32_t>(RuntimeSettingFlags::foveated_dlss) |
        static_cast<std::uint32_t>(RuntimeSettingFlags::dlss_sr_fix_motion_blur) |
        static_cast<std::uint32_t>(RuntimeSettingFlags::dlss_sr_peripheral_dlaa) |
        static_cast<std::uint32_t>(RuntimeSettingFlags::dlss_sr_feather_transition) |
        static_cast<std::uint32_t>(RuntimeSettingFlags::foveated_dlss_nr) |
        static_cast<std::uint32_t>(RuntimeSettingFlags::filmic_curve) |
        static_cast<std::uint32_t>(RuntimeSettingFlags::color_processing);
    block.game_state = static_cast<std::uint32_t>(GameState::unknown);
    block.supported_camera_kind = static_cast<std::uint32_t>(
        SupportedCameraKind::unknown
    );
    block.sync_state = static_cast<std::uint32_t>(
        SyncState::waiting_for_host
    );
    block.pose_orientation_xyzw[3] = 1.0F;
}

bool validate_control_block(const ControlBlockV1& block) noexcept {
    return block.magic == control_magic &&
        block.abi_major == control_abi_major &&
        block.byte_size == sizeof(ControlBlockV1);
}

void set_adapter_id(
    ControlBlockV1& block,
    const std::string_view adapter_id
) noexcept {
    std::fill(std::begin(block.adapter_id), std::end(block.adapter_id), '\0');
    const auto count = std::min(
        adapter_id.size(),
        sizeof(block.adapter_id) - 1U
    );
    std::memcpy(block.adapter_id, adapter_id.data(), count);
}

void set_camera_test_candidate(
    ControlBlockV1& block,
    const std::uint64_t candidate_address
) noexcept {
    const CameraTestControlV1 control{
        camera_test_control_magic,
        static_cast<std::uint32_t>(sizeof(CameraTestControlV1)),
        candidate_address,
    };
    std::memcpy(block.diagnostic_control, &control, sizeof(control));
}

std::uint64_t camera_test_candidate(const ControlBlockV1& block) noexcept {
    CameraTestControlV1 control{};
    std::memcpy(&control, block.diagnostic_control, sizeof(control));
    if (control.magic != camera_test_control_magic ||
        control.byte_size != sizeof(CameraTestControlV1)) {
        return 0U;
    }
    return control.candidate_address;
}

ControlWriteGuard::ControlWriteGuard(ControlBlockV1& block) noexcept
    : block_(block) {
    auto sequence = sequence_ref(block_);
    auto expected = sequence.load(std::memory_order_acquire);
    auto observed_odd = expected;
    auto odd_since = std::chrono::steady_clock::time_point{};
    for (;;) {
        if ((expected & 1U) != 0U) {
            const auto now = std::chrono::steady_clock::now();
            if (odd_since == std::chrono::steady_clock::time_point{} ||
                expected != observed_odd) {
                observed_odd = expected;
                odd_since = now;
            } else if (now - odd_since >= std::chrono::milliseconds{500}) {
                // Writers only hold this sequence while copying a small POD
                // block.  An unchanged odd value for this long means a writer
                // exited while holding it; advance to the next even value so
                // future launcher sessions do not spin forever.
                auto abandoned = expected;
                if (sequence.compare_exchange_strong(
                        abandoned,
                        expected + 1U,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire
                    )) {
                    expected += 1U;
                    odd_since = {};
                    continue;
                }
                expected = abandoned;
            }
            std::this_thread::yield();
            expected = sequence.load(std::memory_order_acquire);
            continue;
        }
        odd_since = {};
        if (sequence.compare_exchange_weak(
                expected,
                expected + 1U,
                std::memory_order_acq_rel,
                std::memory_order_acquire
            )) {
            break;
        }
    }
}

ControlWriteGuard::~ControlWriteGuard() {
    auto sequence = sequence_ref(block_);
    sequence.fetch_add(1U, std::memory_order_release);
}

bool try_read_control_snapshot(
    const ControlBlockV1& shared,
    ControlBlockV1& snapshot,
    const std::uint32_t attempts
) noexcept {
    auto& mutable_shared = const_cast<ControlBlockV1&>(shared);
    auto sequence = sequence_ref(mutable_shared);

    for (std::uint32_t attempt = 0; attempt < attempts; ++attempt) {
        const auto before = sequence.load(std::memory_order_acquire);
        if ((before & 1U) != 0U) {
            continue;
        }

        std::memcpy(&snapshot, &shared, sizeof(snapshot));
        std::atomic_thread_fence(std::memory_order_acquire);

        const auto after = sequence.load(std::memory_order_acquire);
        if (before == after && (after & 1U) == 0U) {
            return validate_control_block(snapshot);
        }
    }

    return false;
}

}  // namespace xrfb

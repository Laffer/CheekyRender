#pragma once

#include <cstdint>

namespace xrfb {

enum class RenderMode : std::uint32_t {
    alternate_stereo = 0,
    depth_reconstruction = 1,
    mono = 2,
    alternate_frame_warping = 3,
    alternate_stereo_v2 = 4,
    alternate_stereo_dlss_fg = 5,
};

[[nodiscard]] constexpr bool is_alternate_stereo(
    const std::uint32_t mode
) noexcept {
    return mode == static_cast<std::uint32_t>(RenderMode::alternate_stereo) ||
        mode == static_cast<std::uint32_t>(RenderMode::alternate_stereo_v2);
}

[[nodiscard]] constexpr bool is_alternating_stereo(
    const std::uint32_t mode
) noexcept {
    return is_alternate_stereo(mode) ||
        mode == static_cast<std::uint32_t>(RenderMode::alternate_stereo_dlss_fg) ||
        mode == static_cast<std::uint32_t>(RenderMode::alternate_frame_warping);
}

enum class Cadence : std::uint32_t {
    full = 0,
    half_interpolated = 1,
};

enum class Eye : std::uint32_t {
    left = 0,
    right = 1,
};

struct ScheduleRequest {
    RenderMode mode{RenderMode::alternate_stereo};
    Cadence cadence{Cadence::full};
    double headset_refresh_hz{72.0};
    double measured_native_limit_hz{0.0};
};

struct FrameSchedule {
    double headset_presentation_hz{};
    double native_game_target_hz{};
    double unique_rate_per_eye_hz{};
    double game_renders_per_present{};
    bool interpolation_required{};
    bool native_target_is_achievable{};
};

[[nodiscard]] FrameSchedule make_frame_schedule(
    const ScheduleRequest& request
);

struct AlternateFrameAction {
    std::uint64_t render_id{};
    std::uint64_t pair_id{};
    Eye eye{Eye::left};
    bool fresh_stereo_pair_ready{};
};

class AlternateFrameSequencer {
public:
    explicit AlternateFrameSequencer(Eye first_eye = Eye::left) noexcept;

    [[nodiscard]] AlternateFrameAction next() noexcept;
    void reset(Eye first_eye = Eye::left) noexcept;

private:
    std::uint64_t render_id_{};
    Eye first_eye_{Eye::left};
};

}  // namespace xrfb

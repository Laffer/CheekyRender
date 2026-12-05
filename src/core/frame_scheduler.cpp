#include "xrfb/frame_scheduler.hpp"

#include <cmath>
#include <stdexcept>

namespace xrfb {

namespace {

[[nodiscard]] bool is_valid_rate(const double value) noexcept {
    return std::isfinite(value) && value > 0.0;
}

}  // namespace

FrameSchedule make_frame_schedule(const ScheduleRequest& request) {
    if (!is_valid_rate(request.headset_refresh_hz)) {
        throw std::invalid_argument(
            "headset refresh rate must be finite and greater than zero"
        );
    }

    FrameSchedule result{};
    result.headset_presentation_hz = request.headset_refresh_hz;
    result.interpolation_required =
        request.cadence == Cadence::half_interpolated;

    switch (request.mode) {
    case RenderMode::alternate_stereo:
    case RenderMode::alternate_stereo_v2:
        result.game_renders_per_present =
            request.cadence == Cadence::full ? 2.0 : 1.0;
        result.native_game_target_hz =
            request.headset_refresh_hz *
            result.game_renders_per_present;
        result.unique_rate_per_eye_hz =
            result.native_game_target_hz / 2.0;
        break;

    case RenderMode::alternate_stereo_dlss_fg:
    case RenderMode::alternate_frame_warping:
        if (request.cadence != Cadence::full) {
            throw std::invalid_argument("AFW and AFR DLSS-FG use one rendered eye per display tick");
        }
        result.game_renders_per_present = 1.0;
        result.native_game_target_hz = request.headset_refresh_hz;
        result.unique_rate_per_eye_hz = request.headset_refresh_hz / 2.0;
        result.interpolation_required = true;
        break;

    case RenderMode::depth_reconstruction:
        result.game_renders_per_present =
            request.cadence == Cadence::full ? 1.0 : 0.5;
        result.native_game_target_hz =
            request.cadence == Cadence::full
                ? request.headset_refresh_hz
                : request.headset_refresh_hz / 2.0;
        result.unique_rate_per_eye_hz =
            result.native_game_target_hz;
        break;

    case RenderMode::mono:
        if (request.cadence != Cadence::full) {
            throw std::invalid_argument(
                "half/interpolated cadence is not defined for mono mode"
            );
        }
        result.game_renders_per_present = 1.0;
        result.native_game_target_hz = request.headset_refresh_hz;
        result.unique_rate_per_eye_hz = request.headset_refresh_hz;
        result.interpolation_required = false;
        break;

    default:
        throw std::invalid_argument("unknown render mode");
    }

    result.native_target_is_achievable =
        !is_valid_rate(request.measured_native_limit_hz) ||
        request.measured_native_limit_hz + 0.001 >=
            result.native_game_target_hz;

    return result;
}

AlternateFrameSequencer::AlternateFrameSequencer(
    const Eye first_eye
) noexcept
    : first_eye_(first_eye) {}

AlternateFrameAction AlternateFrameSequencer::next() noexcept {
    const auto is_first = (render_id_ % 2U) == 0U;
    const auto eye = is_first
        ? first_eye_
        : (first_eye_ == Eye::left ? Eye::right : Eye::left);

    AlternateFrameAction action{
        .render_id = render_id_,
        .pair_id = render_id_ / 2U,
        .eye = eye,
        .fresh_stereo_pair_ready = !is_first,
    };
    ++render_id_;
    return action;
}

void AlternateFrameSequencer::reset(const Eye first_eye) noexcept {
    render_id_ = 0;
    first_eye_ = first_eye;
}

}  // namespace xrfb

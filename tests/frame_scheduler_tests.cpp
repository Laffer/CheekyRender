#include "test_support.hpp"

#include "xrfb/frame_scheduler.hpp"

#include <cmath>
#include <stdexcept>

namespace {

[[nodiscard]] bool close_to(
    const double left,
    const double right
) noexcept {
    return std::abs(left - right) < 0.0001;
}

}  // namespace

XRFB_TEST(full_afr_is_two_times_headset_rate) {
    for (const double refresh : {72.0, 90.0, 120.0}) {
        const auto schedule = xrfb::make_frame_schedule(
            {
                .mode = xrfb::RenderMode::alternate_stereo,
                .cadence = xrfb::Cadence::full,
                .headset_refresh_hz = refresh,
            }
        );

        XRFB_REQUIRE(close_to(
            schedule.native_game_target_hz,
            refresh * 2.0
        ));
        XRFB_REQUIRE(close_to(
            schedule.unique_rate_per_eye_hz,
            refresh
        ));
        XRFB_REQUIRE(close_to(schedule.game_renders_per_present, 2.0));
        XRFB_REQUIRE(!schedule.interpolation_required);
    }
}

XRFB_TEST(half_afr_has_half_unique_eye_rate) {
    const auto schedule = xrfb::make_frame_schedule(
        {
            .mode = xrfb::RenderMode::alternate_stereo,
            .cadence = xrfb::Cadence::half_interpolated,
            .headset_refresh_hz = 72.0,
        }
    );

    XRFB_REQUIRE(close_to(schedule.native_game_target_hz, 72.0));
    XRFB_REQUIRE(close_to(schedule.unique_rate_per_eye_hz, 36.0));
    XRFB_REQUIRE(close_to(schedule.game_renders_per_present, 1.0));
    XRFB_REQUIRE(schedule.interpolation_required);
}

XRFB_TEST(dibr_full_rate_matches_headset_rate) {
    const auto schedule = xrfb::make_frame_schedule(
        {
            .mode = xrfb::RenderMode::depth_reconstruction,
            .cadence = xrfb::Cadence::full,
            .headset_refresh_hz = 90.0,
        }
    );

    XRFB_REQUIRE(close_to(schedule.native_game_target_hz, 90.0));
    XRFB_REQUIRE(close_to(schedule.unique_rate_per_eye_hz, 90.0));
    XRFB_REQUIRE(close_to(schedule.game_renders_per_present, 1.0));
}

XRFB_TEST(measured_limit_marks_unachievable_schedule) {
    const auto schedule = xrfb::make_frame_schedule(
        {
            .mode = xrfb::RenderMode::alternate_stereo,
            .cadence = xrfb::Cadence::full,
            .headset_refresh_hz = 90.0,
            .measured_native_limit_hz = 150.0,
        }
    );

    XRFB_REQUIRE(!schedule.native_target_is_achievable);
}

XRFB_TEST(alternating_sequence_submits_only_after_fresh_pair) {
    xrfb::AlternateFrameSequencer sequencer;

    const auto first = sequencer.next();
    const auto second = sequencer.next();
    const auto third = sequencer.next();
    const auto fourth = sequencer.next();

    XRFB_REQUIRE(first.eye == xrfb::Eye::left);
    XRFB_REQUIRE(!first.fresh_stereo_pair_ready);
    XRFB_REQUIRE(first.pair_id == 0U);

    XRFB_REQUIRE(second.eye == xrfb::Eye::right);
    XRFB_REQUIRE(second.fresh_stereo_pair_ready);
    XRFB_REQUIRE(second.pair_id == 0U);

    XRFB_REQUIRE(third.eye == xrfb::Eye::left);
    XRFB_REQUIRE(!third.fresh_stereo_pair_ready);
    XRFB_REQUIRE(third.pair_id == 1U);

    XRFB_REQUIRE(fourth.eye == xrfb::Eye::right);
    XRFB_REQUIRE(fourth.fresh_stereo_pair_ready);
    XRFB_REQUIRE(fourth.pair_id == 1U);
}

XRFB_TEST(invalid_refresh_is_rejected) {
    bool rejected{};
    try {
        static_cast<void>(xrfb::make_frame_schedule(
            {
                .mode = xrfb::RenderMode::alternate_stereo,
                .cadence = xrfb::Cadence::full,
                .headset_refresh_hz = 0.0,
            }
        ));
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    XRFB_REQUIRE(rejected);
}

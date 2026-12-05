#include "test_support.hpp"

#include "xrfb/color_grading.hpp"

#include <array>
#include <cmath>

XRFB_TEST(color_grading_neutral_settings_are_identity) {
    const std::array input{0.03F, 0.18F, 0.75F};
    const auto output = xrfb::apply_color_grading(input, {});
    for (std::size_t channel{}; channel < input.size(); ++channel) {
        XRFB_REQUIRE(std::abs(output[channel] - input[channel]) < 0.000001F);
    }
}

XRFB_TEST(color_grading_exposure_and_black_lift_are_effective) {
    xrfb::ColorGradingSettings settings{};
    settings.exposure_ev = 1.0F;
    settings.black_level = 0.02F;
    const auto output = xrfb::apply_color_grading(
        {0.0F, 0.1F, 0.25F},
        settings
    );
    XRFB_REQUIRE(output[0] > 0.0F);
    XRFB_REQUIRE(output[1] > 0.2F);
    XRFB_REQUIRE(output[2] > 0.5F);
}

XRFB_TEST(color_grading_highlights_target_bright_tones_and_preserve_hue) {
    xrfb::ColorGradingSettings settings{};
    settings.highlights = -1.0F;
    const auto shadows = xrfb::apply_color_grading(
        {0.1F, 0.1F, 0.1F},
        settings
    );
    const auto highlights = xrfb::apply_color_grading(
        {0.8F, 0.6F, 0.4F},
        settings
    );
    const auto upper_midtones = xrfb::apply_color_grading(
        {0.35F, 0.35F, 0.35F},
        settings
    );
    XRFB_REQUIRE(std::abs(shadows[0] - 0.1F) < 0.000001F);
    XRFB_REQUIRE(highlights[0] < 0.8F);
    XRFB_REQUIRE(highlights[1] < 0.6F);
    XRFB_REQUIRE(highlights[2] < 0.4F);
    XRFB_REQUIRE(upper_midtones[0] < 0.33F);
    XRFB_REQUIRE(
        std::abs(highlights[0] / highlights[1] - 0.8F / 0.6F) <
        0.00001F
    );
}

XRFB_TEST(color_grading_positive_highlights_brighten_upper_tones) {
    xrfb::ColorGradingSettings settings{};
    settings.highlights = 1.0F;
    const auto output = xrfb::apply_color_grading(
        {0.75F, 0.75F, 0.75F},
        settings
    );
    XRFB_REQUIRE(output[0] > 0.75F);
    XRFB_REQUIRE(output[0] <= 1.0F);
}

XRFB_TEST(color_grading_highlights_and_filmic_curve_stay_bounded) {
    xrfb::ColorGradingSettings settings{};
    settings.exposure_ev = 4.0F;
    settings.highlights = -1.0F;
    settings.filmic_toe = 0.5F;
    settings.filmic_shoulder = 0.5F;
    const auto output = xrfb::apply_color_grading(
        {0.5F, 0.75F, 1.0F},
        settings
    );
    for (const auto channel : output) {
        XRFB_REQUIRE(std::isfinite(channel));
        XRFB_REQUIRE(channel >= 0.0F);
        XRFB_REQUIRE(channel <= 1.0F);
    }
}

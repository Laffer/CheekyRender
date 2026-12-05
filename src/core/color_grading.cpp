#include "xrfb/color_grading.hpp"

#include <algorithm>
#include <cmath>

namespace xrfb {

namespace {

[[nodiscard]] float smoothstep(
    const float edge0,
    const float edge1,
    const float value
) noexcept {
    const auto t = std::clamp((value - edge0) / (edge1 - edge0), 0.0F, 1.0F);
    return t * t * (3.0F - 2.0F * t);
}

}  // namespace

std::array<float, 3> apply_color_grading(
    const std::array<float, 3>& input,
    const ColorGradingSettings& settings
) noexcept {
    auto color = input;
    const auto exposure = std::exp2(settings.exposure_ev);
    color[0] *= exposure * (1.0F + 0.10F * settings.temperature +
        0.05F * settings.tint);
    color[1] *= exposure * (1.0F - 0.10F * settings.tint);
    color[2] *= exposure * (1.0F - 0.10F * settings.temperature +
        0.05F * settings.tint);

    const auto luma = std::max(
        0.2126F * color[0] + 0.7152F * color[1] + 0.0722F * color[2],
        0.0F
    );
    const auto shadow_weight = 1.0F - std::clamp(luma / 0.5F, 0.0F, 1.0F);
    for (auto& channel : color) {
        channel += settings.black_level +
            settings.shadow_lift * shadow_weight * shadow_weight;
        channel = (channel - settings.contrast_pivot) * settings.contrast +
            settings.contrast_pivot;
    }

    const auto graded_luma = 0.2126F * color[0] +
        0.7152F * color[1] + 0.0722F * color[2];
    const auto maximum = std::max({color[0], color[1], color[2]});
    const auto minimum = std::min({color[0], color[1], color[2]});
    const auto chroma = std::clamp(maximum - minimum, 0.0F, 1.0F);
    const auto effective_saturation = std::max(
        0.0F,
        settings.saturation + settings.vibrance * (1.0F - chroma)
    );
    for (auto& channel : color) {
        channel = graded_luma +
            (channel - graded_luma) * effective_saturation;
        channel = std::max(channel, 0.0F);
    }

    const auto highlight_luma = std::max(
        0.2126F * color[0] + 0.7152F * color[1] + 0.0722F * color[2],
        0.0F
    );
    if (highlight_luma > 0.000001F && settings.highlights != 0.0F) {
        const auto weight = smoothstep(0.20F, 0.75F, highlight_luma);
        const auto adjusted_luma = settings.highlights < 0.0F
            ? highlight_luma /
                (1.0F + -settings.highlights * weight)
            : highlight_luma + settings.highlights * 0.75F * weight *
                std::max(1.0F - highlight_luma, 0.0F);
        const auto ratio = adjusted_luma / highlight_luma;
        for (auto& channel : color) {
            channel *= ratio;
        }
    }

    for (auto& channel : color) {
        if (settings.filmic_toe > 0.0F) {
            const auto denominator = channel +
                settings.filmic_toe * std::max(1.0F - channel, 0.0F);
            channel = denominator > 0.000001F
                ? channel * channel / denominator
                : 0.0F;
        }
        if (settings.filmic_shoulder > 0.0F) {
            channel = channel * (1.0F + settings.filmic_shoulder) /
                (1.0F + settings.filmic_shoulder * channel);
        }
        channel = std::clamp(channel, 0.0F, 1.0F);
    }
    return color;
}

}  // namespace xrfb

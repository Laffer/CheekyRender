#pragma once

#include <array>

namespace xrfb {

struct ColorGradingSettings {
    float exposure_ev{};
    float contrast{1.0F};
    float contrast_pivot{0.18F};
    float saturation{1.0F};
    float vibrance{};
    float temperature{};
    float tint{};
    float shadow_lift{};
    float black_level{};
    float highlights{};
    float filmic_toe{};
    float filmic_shoulder{};
};

[[nodiscard]] std::array<float, 3> apply_color_grading(
    const std::array<float, 3>& linear_rec709,
    const ColorGradingSettings& settings
) noexcept;

}  // namespace xrfb

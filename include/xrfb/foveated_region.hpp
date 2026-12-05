#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace xrfb {
// Positive height moves upward. +/-1 reaches the top/bottom edge without
// clipping the region; zero preserves the centered origin.
inline float foveated_height_offset(float value) noexcept {
    return std::clamp(std::isfinite(value) ? value : -0.20F, -1.0F, 1.0F);
}
inline float foveated_vertical_start(float fraction, float offset) noexcept {
    return 0.5F * (1.0F - std::clamp(fraction, 0.0F, 1.0F)) *
        (1.0F - foveated_height_offset(offset));
}
inline std::uint32_t foveated_vertical_origin(std::uint32_t height,
    std::uint32_t region_height, float offset) noexcept {
    const auto travel = height - (std::min)(height, region_height);
    return static_cast<std::uint32_t>(std::lround(
        0.5 * travel * (1.0 - foveated_height_offset(offset))));
}
} // namespace xrfb

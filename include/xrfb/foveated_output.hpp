#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include "xrfb/foveated_region.hpp"

namespace xrfb {

// Native-density center above a downsampled whole-image context. Packing both
// regions into each slot preserves the existing pair/fence ownership rules.
struct FoveatedOutputLayout {
    std::uint32_t width{}, height{};
    std::uint32_t focus_x{}, focus_y{}, focus_width{}, focus_height{};
    std::uint32_t context_width{}, context_height{};
    bool operator==(const FoveatedOutputLayout&) const = default;
    [[nodiscard]] bool enabled() const noexcept { return focus_width != 0U; }
};

[[nodiscard]] inline FoveatedOutputLayout make_foveated_output_layout(
    std::uint32_t width, std::uint32_t height, bool enabled,
    float focus_width, float focus_height, float peripheral_scale,
    float height_offset = 0.0F
) noexcept {
    FoveatedOutputLayout layout{width, height};
    if (!enabled) return layout;
    const auto fraction = [](float value) {
        return std::isfinite(value) ? std::clamp(value, 0.2F, 1.0F) : 0.5F;
    };
    const auto pixels = [&](std::uint32_t size, float value) {
        return (std::max)(1U, static_cast<std::uint32_t>(
            std::lround(size * fraction(value))));
    };
    layout.focus_width = pixels(width, focus_width);
    layout.focus_height = pixels(height, focus_height);
    layout.focus_x = (width - layout.focus_width) / 2U;
    layout.focus_y = foveated_vertical_origin(height, layout.focus_height, height_offset);
    layout.context_width = pixels(width, peripheral_scale);
    layout.context_height = pixels(height, peripheral_scale);
    layout.width = (std::max)(layout.focus_width, layout.context_width);
    layout.height = layout.focus_height + layout.context_height;
    // Avoid an invalid D3D12 allocation at unusually large game resolutions.
    if (layout.height > 16384U) return {width, height};
    return layout;
}

} // namespace xrfb

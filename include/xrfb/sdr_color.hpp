#pragma once

#include <array>
#include <cstdint>

namespace xrfb {

[[nodiscard]] float srgb_to_linear(float encoded) noexcept;
[[nodiscard]] float linear_to_srgb(float linear) noexcept;

[[nodiscard]] std::array<float, 3> srgb_to_linear(
    const std::array<float, 3>& encoded
) noexcept;

[[nodiscard]] bool source_format_requires_srgb_decode(
    std::uint32_t dxgi_format,
    std::uint32_t dxgi_color_space = 0U
) noexcept;

}  // namespace xrfb

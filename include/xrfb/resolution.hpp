#pragma once

#include <cstdint>

namespace xrfb {

struct ResolutionExtent {
    std::uint32_t width{};
    std::uint32_t height{};
};

[[nodiscard]] ResolutionExtent resolve_openxr_resolution(
    std::uint32_t recommended_width,
    std::uint32_t recommended_height,
    std::uint32_t maximum_width,
    std::uint32_t maximum_height,
    float output_scale
) noexcept;

[[nodiscard]] ResolutionExtent resolve_render_resolution(
    std::uint32_t recommended_width,
    std::uint32_t recommended_height,
    float render_scale,
    bool use_exact,
    std::uint32_t exact_width,
    std::uint32_t exact_height
) noexcept;

}  // namespace xrfb

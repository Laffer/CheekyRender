#include "xrfb/resolution.hpp"

#include <algorithm>
#include <cmath>

namespace xrfb {

ResolutionExtent resolve_openxr_resolution(
    const std::uint32_t recommended_width,
    const std::uint32_t recommended_height,
    const std::uint32_t maximum_width,
    const std::uint32_t maximum_height,
    const float output_scale
) noexcept {
    const auto scale = std::clamp(
        std::isfinite(output_scale) ? output_scale : 1.0F,
        0.25F,
        2.0F
    );
    const auto requested_width = static_cast<std::uint32_t>(std::lround(
        static_cast<double>(recommended_width) * scale
    ));
    const auto requested_height = static_cast<std::uint32_t>(std::lround(
        static_cast<double>(recommended_height) * scale
    ));
    return {
        std::min(requested_width, maximum_width),
        std::min(requested_height, maximum_height),
    };
}

ResolutionExtent resolve_render_resolution(
    const std::uint32_t recommended_width,
    const std::uint32_t recommended_height,
    const float render_scale,
    const bool use_exact,
    const std::uint32_t exact_width,
    const std::uint32_t exact_height
) noexcept {
    const auto exact = use_exact && exact_width != 0U && exact_height != 0U;
    const auto scale = std::clamp(
        std::isfinite(render_scale) ? render_scale : 1.0F,
        0.25F,
        2.0F
    );
    const auto requested_width = exact
        ? exact_width
        : static_cast<std::uint32_t>(std::lround(
            static_cast<double>(recommended_width) * scale
        ));
    const auto requested_height = exact
        ? exact_height
        : static_cast<std::uint32_t>(std::lround(
            static_cast<double>(recommended_height) * scale
        ));
    return {requested_width, requested_height};
}

}  // namespace xrfb

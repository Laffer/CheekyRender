#include "xrfb/hdr_color.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <dxgitype.h>

#include <algorithm>
#include <cmath>

namespace xrfb {

bool is_hdr10_color_space(const std::uint32_t dxgi_color_space) noexcept {
    return dxgi_color_space == static_cast<std::uint32_t>(
        DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
    );
}

float pq_to_nits(const float encoded) noexcept {
    constexpr float m1 = 2610.0F / 16384.0F;
    constexpr float m2 = 2523.0F / 32.0F;
    constexpr float c1 = 3424.0F / 4096.0F;
    constexpr float c2 = 2413.0F / 128.0F;
    constexpr float c3 = 2392.0F / 128.0F;

    const auto value = std::clamp(encoded, 0.0F, 1.0F);
    const auto power = std::pow(value, 1.0F / m2);
    const auto numerator = std::max(power - c1, 0.0F);
    const auto denominator = std::max(c2 - c3 * power, 0.000001F);
    return 10000.0F * std::pow(numerator / denominator, 1.0F / m1);
}

std::array<float, 3> rec2020_to_rec709(
    const std::array<float, 3>& color
) noexcept {
    return {
        1.660491F * color[0] - 0.587641F * color[1] - 0.072850F * color[2],
        -0.124550F * color[0] + 1.132900F * color[1] - 0.008349F * color[2],
        -0.018151F * color[0] - 0.100579F * color[1] + 1.118730F * color[2],
    };
}

std::array<float, 3> tone_map_hdr10_to_sdr(
    const std::array<float, 3>& encoded_rec2020
) noexcept {
    std::array<float, 3> nits_rec2020{};
    for (std::size_t channel = 0; channel < nits_rec2020.size(); ++channel) {
        nits_rec2020[channel] = pq_to_nits(encoded_rec2020[channel]);
    }

    const auto nits_rec709 = rec2020_to_rec709(nits_rec2020);
    std::array<float, 3> mapped{};
    for (std::size_t channel = 0; channel < mapped.size(); ++channel) {
        const auto value = std::max(nits_rec709[channel] / 100.0F, 0.0F);
        const auto numerator = value * (2.51F * value + 0.03F);
        const auto denominator = value * (2.43F * value + 0.59F) + 0.14F;
        mapped[channel] = std::clamp(numerator / denominator, 0.0F, 1.0F);
    }
    return mapped;
}

}  // namespace xrfb

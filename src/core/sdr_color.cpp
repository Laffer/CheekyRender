#include "xrfb/sdr_color.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <dxgiformat.h>
#include <dxgitype.h>

#include <algorithm>
#include <cmath>

namespace xrfb {

float srgb_to_linear(const float encoded) noexcept {
    const auto value = std::clamp(encoded, 0.0F, 1.0F);
    return value <= 0.04045F
        ? value / 12.92F
        : std::pow((value + 0.055F) / 1.055F, 2.4F);
}

float linear_to_srgb(const float linear) noexcept {
    const auto value = std::clamp(linear, 0.0F, 1.0F);
    return value <= 0.0031308F
        ? value * 12.92F
        : 1.055F * std::pow(value, 1.0F / 2.4F) - 0.055F;
}

std::array<float, 3> srgb_to_linear(
    const std::array<float, 3>& encoded
) noexcept {
    return {
        srgb_to_linear(encoded[0]),
        srgb_to_linear(encoded[1]),
        srgb_to_linear(encoded[2]),
    };
}

bool source_format_requires_srgb_decode(
    const std::uint32_t dxgi_format,
    const std::uint32_t dxgi_color_space
) noexcept {
    if (dxgi_color_space == static_cast<std::uint32_t>(
            DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
        ) ||
        dxgi_color_space == static_cast<std::uint32_t>(
            DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
        )) {
        return false;
    }
    switch (static_cast<DXGI_FORMAT>(dxgi_format)) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return true;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    default:
        return false;
    }
}

}  // namespace xrfb

#include "test_support.hpp"

#include "xrfb/sdr_color.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <dxgiformat.h>
#include <dxgitype.h>

#include <cmath>

XRFB_TEST(sdr_color_transfer_matches_reference_points) {
    XRFB_REQUIRE(xrfb::srgb_to_linear(0.0F) == 0.0F);
    XRFB_REQUIRE(xrfb::srgb_to_linear(1.0F) == 1.0F);
    XRFB_REQUIRE(
        std::abs(xrfb::srgb_to_linear(0.5F) - 0.214041F) < 0.00001F
    );
    XRFB_REQUIRE(
        std::abs(xrfb::linear_to_srgb(0.214041F) - 0.5F) < 0.00001F
    );
}

XRFB_TEST(sdr_color_decode_policy_distinguishes_srgb_views) {
    XRFB_REQUIRE(xrfb::source_format_requires_srgb_decode(
        DXGI_FORMAT_R8G8B8A8_UNORM
    ));
    XRFB_REQUIRE(xrfb::source_format_requires_srgb_decode(
        DXGI_FORMAT_R10G10B10A2_UNORM
    ));
    XRFB_REQUIRE(!xrfb::source_format_requires_srgb_decode(
        DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
    ));
    XRFB_REQUIRE(!xrfb::source_format_requires_srgb_decode(
        DXGI_FORMAT_R16G16B16A16_FLOAT
    ));
    XRFB_REQUIRE(!xrfb::source_format_requires_srgb_decode(
        DXGI_FORMAT_R8G8B8A8_UNORM,
        DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
    ));
}

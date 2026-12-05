#include "test_support.hpp"

#include "xrfb/hdr_color.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <dxgitype.h>

#include <array>
#include <cmath>

XRFB_TEST(hdr_color_space_recognizes_hdr10_pq) {
    XRFB_REQUIRE(xrfb::is_hdr10_color_space(
        DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
    ));
    XRFB_REQUIRE(!xrfb::is_hdr10_color_space(
        DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709
    ));
}

XRFB_TEST(pq_transfer_matches_reference_luminance) {
    XRFB_REQUIRE(xrfb::pq_to_nits(0.0F) == 0.0F);
    XRFB_REQUIRE(std::abs(xrfb::pq_to_nits(1.0F) - 10000.0F) < 1.0F);
    XRFB_REQUIRE(std::abs(xrfb::pq_to_nits(0.508078F) - 100.0F) < 0.2F);
    XRFB_REQUIRE(std::abs(xrfb::pq_to_nits(0.751827F) - 1000.0F) < 1.0F);
}

XRFB_TEST(rec2020_to_rec709_preserves_neutral_white) {
    const auto converted = xrfb::rec2020_to_rec709({1.0F, 1.0F, 1.0F});
    for (const auto channel : converted) {
        XRFB_REQUIRE(std::abs(channel - 1.0F) < 0.00001F);
    }
}

XRFB_TEST(hdr10_tone_map_bounds_black_and_reference_white) {
    const auto black = xrfb::tone_map_hdr10_to_sdr({0.0F, 0.0F, 0.0F});
    for (const auto channel : black) {
        XRFB_REQUIRE(channel == 0.0F);
    }

    const auto white = xrfb::tone_map_hdr10_to_sdr(
        {0.508078F, 0.508078F, 0.508078F}
    );
    for (const auto channel : white) {
        XRFB_REQUIRE(std::isfinite(channel));
        XRFB_REQUIRE(std::abs(channel - 0.8038F) < 0.001F);
    }
}

#include "test_support.hpp"

#include "xrfb/resolution.hpp"

XRFB_TEST(openxr_resolution_defaults_to_render_size) {
    const auto extent = xrfb::resolve_openxr_resolution(
        2064U, 2208U, 8192U, 8192U, 1.0F
    );
    XRFB_REQUIRE(extent.width == 2064U);
    XRFB_REQUIRE(extent.height == 2208U);
}

XRFB_TEST(openxr_resolution_scales_and_rounds_render_size) {
    const auto extent = xrfb::resolve_openxr_resolution(
        2063U, 2207U, 8192U, 8192U, 1.25F
    );
    XRFB_REQUIRE(extent.width == 2579U);
    XRFB_REQUIRE(extent.height == 2759U);
}

XRFB_TEST(render_resolution_exact_override_wins_over_scale) {
    const auto extent = xrfb::resolve_render_resolution(
        2064U, 2208U, 0.5F, true, 3000U, 3100U
    );
    XRFB_REQUIRE(extent.width == 3000U);
    XRFB_REQUIRE(extent.height == 3100U);
}

XRFB_TEST(openxr_resolution_clamps_to_runtime_maximum) {
    const auto extent = xrfb::resolve_openxr_resolution(
        5000U, 5000U, 6000U, 5500U, 2.0F
    );
    XRFB_REQUIRE(extent.width == 6000U);
    XRFB_REQUIRE(extent.height == 5500U);
}


XRFB_TEST(render_resolution_scales_runtime_recommendation) {
    const auto extent = xrfb::resolve_render_resolution(
        2905U, 2750U, 1.15F, false, 0U, 0U
    );
    XRFB_REQUIRE(extent.width == 3341U);
    XRFB_REQUIRE(extent.height == 3162U);
}

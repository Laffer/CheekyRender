#include "test_support.hpp"

#include "xrfb/packed_camera.hpp"

#include <array>
#include <cmath>

namespace {

constexpr std::array<float, 16> fh6_camera_record{
    -2021.172363F, 135.042175F, -3108.221191F,
    0.031397F, 0.999459F, -0.009789F,
    0.531168F, -0.024981F, -0.846898F,
    0.846685F, -0.021391F, 0.531665F,
    0.1F, 50000.0F, 1.029744F, 1.056364F,
};

}  // namespace

XRFB_TEST(packed_camera_detects_valid_fh6_layout) {
    const auto camera = xrfb::detect_packed_camera_record(fh6_camera_record);
    XRFB_REQUIRE(camera.has_value());
    XRFB_REQUIRE(std::abs(camera->position[0] + 2021.172363F) < 0.001F);
    XRFB_REQUIRE(std::abs(camera->aspect_ratio - 1.056364F) < 0.0001F);
}

XRFB_TEST(packed_camera_rejects_non_orthonormal_basis) {
    auto values = fh6_camera_record;
    values[3U] = 4.0F;
    XRFB_REQUIRE(!xrfb::detect_packed_camera_record(values).has_value());
}

XRFB_TEST(packed_camera_applies_position_and_local_yaw) {
    const auto camera = xrfb::detect_packed_camera_record(fh6_camera_record);
    XRFB_REQUIRE(camera.has_value());
    constexpr float half_pi = 1.57079632679489661923F;
    const auto adjusted = xrfb::apply_packed_camera_adjustment(
        *camera,
        {1.0F, 2.0F, 3.0F},
        half_pi
    );
    XRFB_REQUIRE(std::abs(adjusted[0] - (camera->position[0] + 1.0F)) < 0.001F);
    XRFB_REQUIRE(std::abs(adjusted[6] + camera->basis[6]) < 0.001F);
    XRFB_REQUIRE(std::abs(adjusted[9] - camera->basis[3]) < 0.001F);
}

XRFB_TEST(packed_camera_applies_six_dof_pose_in_camera_basis) {
    const auto camera = xrfb::detect_packed_camera_record(fh6_camera_record);
    XRFB_REQUIRE(camera.has_value());
    xrfb::CameraPoseDelta pose{};
    pose.position_xyz = {1.0F, 2.0F, 3.0F};
    pose.world_units_per_meter = 2.0F;
    pose.eye_offset_m = 0.25F;
    const auto adjusted = xrfb::apply_packed_camera_pose(*camera, pose);
    XRFB_REQUIRE(adjusted.has_value());
    for (std::size_t component{}; component < 3U; ++component) {
        const auto expected = camera->position[component] +
            2.5F * camera->basis[3U + component] +
            4.0F * camera->basis[component] +
            6.0F * camera->basis[6U + component];
        XRFB_REQUIRE(std::abs((*adjusted)[component] - expected) < 0.001F);
        XRFB_REQUIRE(
            std::abs((*adjusted)[3U + component] -
                     camera->basis[component]) < 0.001F
        );
        XRFB_REQUIRE(
            std::abs((*adjusted)[6U + component] -
                     camera->basis[3U + component]) < 0.001F
        );
        XRFB_REQUIRE(
            std::abs((*adjusted)[9U + component] -
                     camera->basis[6U + component]) < 0.001F
        );
    }
}

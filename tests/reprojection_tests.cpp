#include "test_support.hpp"

#include "xrfb/reprojection.hpp"

#include <cmath>

namespace {

[[nodiscard]] bool near(const float left, const float right) noexcept {
    return std::abs(left - right) < 1.0e-5F;
}

}  // namespace

XRFB_TEST(rotation_reprojection_identity_pose_is_identity_matrix) {
    xrfb::RotationMatrix3x3 matrix{};
    XRFB_REQUIRE(xrfb::rotation_reprojection_matrix(
        {0.0F, 0.0F, 0.0F, 1.0F},
        {0.0F, 0.0F, 0.0F, 1.0F},
        matrix
    ));
    for (std::size_t index{}; index < matrix.size(); ++index) {
        XRFB_REQUIRE(near(matrix[index], index % 4U == 0U ? 1.0F : 0.0F));
    }
}

XRFB_TEST(rotation_reprojection_cancels_equal_render_and_current_rotation) {
    constexpr auto sine = 0.3826834324F;
    constexpr auto cosine = 0.9238795325F;
    xrfb::RotationMatrix3x3 matrix{};
    XRFB_REQUIRE(xrfb::rotation_reprojection_matrix(
        {0.0F, sine, 0.0F, cosine},
        {0.0F, sine, 0.0F, cosine},
        matrix
    ));
    for (std::size_t index{}; index < matrix.size(); ++index) {
        XRFB_REQUIRE(near(matrix[index], index % 4U == 0U ? 1.0F : 0.0F));
    }
}

XRFB_TEST(rotation_reprojection_rejects_invalid_quaternion) {
    xrfb::RotationMatrix3x3 matrix{};
    XRFB_REQUIRE(!xrfb::rotation_reprojection_matrix(
        {0.0F, 0.0F, 0.0F, 0.0F},
        {0.0F, 0.0F, 0.0F, 1.0F},
        matrix
    ));
}

XRFB_TEST(rotation_reprojection_maps_current_yaw_ray_to_render_space) {
    constexpr auto sine = 0.7071067812F;
    xrfb::RotationMatrix3x3 matrix{};
    XRFB_REQUIRE(xrfb::rotation_reprojection_matrix(
        {0.0F, 0.0F, 0.0F, 1.0F},
        {0.0F, sine, 0.0F, sine},
        matrix
    ));
    const xrfb::RotationMatrix3x3 expected{
        0.0F, 0.0F, 1.0F,
        0.0F, 1.0F, 0.0F,
        -1.0F, 0.0F, 0.0F,
    };
    for (std::size_t index{}; index < matrix.size(); ++index) {
        XRFB_REQUIRE(near(matrix[index], expected[index]));
    }
}

XRFB_TEST(full_reprojection_uses_previous_distinct_pose_generation) {
    xrfb::ReprojectionPoseHistory history{};
    bool used_previous{};
    constexpr xrfb::QuaternionXyzw first{0.0F, 0.1F, 0.0F, 0.9949874F};
    constexpr xrfb::QuaternionXyzw first_repeated{
        0.0F, 0.2F, 0.0F, 0.9797959F
    };
    constexpr xrfb::QuaternionXyzw second{0.0F, 0.3F, 0.0F, 0.9539392F};

    XRFB_REQUIRE(xrfb::observe_reprojection_pose(history, 10U, first));
    auto selected = xrfb::full_reprojection_render_orientation(
        history,
        first,
        used_previous
    );
    XRFB_REQUIRE(!used_previous);
    XRFB_REQUIRE(near(selected[1], first[1]));

    XRFB_REQUIRE(xrfb::observe_reprojection_pose(
        history,
        10U,
        first_repeated
    ));
    XRFB_REQUIRE(history.previous_generation == 0U);
    XRFB_REQUIRE(xrfb::observe_reprojection_pose(history, 11U, second));
    selected = xrfb::full_reprojection_render_orientation(
        history,
        second,
        used_previous
    );
    XRFB_REQUIRE(used_previous);
    XRFB_REQUIRE(near(selected[1], first_repeated[1]));
}

XRFB_TEST(full_reprojection_resets_history_when_generation_restarts) {
    xrfb::ReprojectionPoseHistory history{};
    XRFB_REQUIRE(xrfb::observe_reprojection_pose(
        history,
        20U,
        {0.0F, 0.1F, 0.0F, 0.9949874F}
    ));
    XRFB_REQUIRE(xrfb::observe_reprojection_pose(
        history,
        21U,
        {0.0F, 0.2F, 0.0F, 0.9797959F}
    ));
    XRFB_REQUIRE(xrfb::observe_reprojection_pose(
        history,
        1U,
        {0.0F, 0.3F, 0.0F, 0.9539392F}
    ));
    bool used_previous{};
    (void)xrfb::full_reprojection_render_orientation(
        history,
        history.latest_orientation,
        used_previous
    );
    XRFB_REQUIRE(!used_previous);
}

XRFB_TEST(mono_projection_centers_asymmetric_eye_fovs_on_same_source_ray) {
    const std::array<xrfb::TangentFov, 2> eyes{
        xrfb::TangentFov{-1.20F, 0.90F, 1.0F, -1.0F},
        xrfb::TangentFov{-0.90F, 1.20F, 1.0F, -1.0F},
    };
    const auto source = xrfb::standard_projection_source_fov(
        eyes,
        16.0F / 9.0F
    );
    XRFB_REQUIRE(source.has_value());
    XRFB_REQUIRE(near((*source)[0], -(*source)[1]));
    XRFB_REQUIRE(near((*source)[2], -(*source)[3]));

    for (const auto& eye : eyes) {
        const auto zero_ray_u = -eye[0] / (eye[1] - eye[0]);
        const auto zero_ray_v = eye[2] / (eye[2] - eye[3]);
        const auto remapped = xrfb::remap_projection_uv(
            eye,
            *source,
            {zero_ray_u, zero_ray_v}
        );
        XRFB_REQUIRE(remapped.has_value());
        XRFB_REQUIRE(near((*remapped)[0], 0.5F));
        XRFB_REQUIRE(near((*remapped)[1], 0.5F));
    }
}

XRFB_TEST(mono_projection_matches_standard_projection_contract) {
    constexpr auto degrees_to_radians = 0.0174532925199433F;
    const auto tangent = [](const float degrees) {
        return std::tan(degrees * degrees_to_radians);
    };
    const std::array<xrfb::TangentFov, 2> eyes{
        xrfb::TangentFov{
            tangent(-49.34F), tangent(35.36F),
            tangent(36.07F), tangent(-47.12F),
        },
        xrfb::TangentFov{
            tangent(-35.36F), tangent(49.34F),
            tangent(36.07F), tangent(-47.12F),
        },
    };
    constexpr auto aspect = 16.0F / 9.0F;
    const auto source = xrfb::standard_projection_source_fov(eyes, aspect);
    XRFB_REQUIRE(source.has_value());
    XRFB_REQUIRE(near((*source)[1] / (*source)[2], aspect));
    const auto expected_vertical_half = std::tan(
        ((36.07F - -47.12F) * 0.5F) * degrees_to_radians
    );
    XRFB_REQUIRE(near((*source)[2], expected_vertical_half));
    XRFB_REQUIRE(near((*source)[3], -expected_vertical_half));
}

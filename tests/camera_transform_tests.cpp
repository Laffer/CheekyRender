#include "test_support.hpp"

#include "xrfb/camera_transform.hpp"

#include <array>
#include <cmath>

namespace {

constexpr xrfb::Matrix4x4 identity{
    1.0F, 0.0F, 0.0F, 0.0F,
    0.0F, 1.0F, 0.0F, 0.0F,
    0.0F, 0.0F, 1.0F, 0.0F,
    0.0F, 0.0F, 0.0F, 1.0F,
};

constexpr xrfb::Matrix4x4 projection{
    0.974279F, 0.0F, 0.0F, 0.0F,
    0.0F, 1.732051F, 0.0F, 0.0F,
    0.0F, 0.0F, 1.0001F, 1.0F,
    0.0F, 0.0F, -0.10001F, 0.0F,
};

void require_near(
    const xrfb::Matrix4x4& actual,
    const xrfb::Matrix4x4& expected,
    const float tolerance = 0.0002F
) {
    for (std::size_t index{}; index < actual.size(); ++index) {
        XRFB_REQUIRE(std::abs(actual[index] - expected[index]) <= tolerance);
    }
}

}  // namespace

XRFB_TEST(camera_transform_inverts_projection) {
    const auto inverse = xrfb::invert_matrix4x4(projection);
    XRFB_REQUIRE(inverse.has_value());
    require_near(xrfb::multiply_matrix4x4(projection, *inverse), identity);
}

XRFB_TEST(camera_transform_identity_delta_preserves_wvp) {
    const auto transformed = xrfb::apply_row_vector_camera_delta(
        projection,
        projection,
        identity,
        projection
    );
    XRFB_REQUIRE(transformed.has_value());
    require_near(*transformed, projection);
}

XRFB_TEST(camera_transform_builds_six_dof_row_view_delta) {
    xrfb::CameraPoseDelta pose{};
    pose.position_xyz = {1.0F, 2.0F, 3.0F};
    pose.world_units_per_meter = 2.0F;
    pose.eye_offset_m = 0.25F;
    const auto view = xrfb::make_row_vector_view_delta(pose);
    XRFB_REQUIRE(view.has_value());
    XRFB_REQUIRE(std::abs((*view)[12] + 2.5F) < 0.0001F);
    XRFB_REQUIRE(std::abs((*view)[13] + 4.0F) < 0.0001F);
    XRFB_REQUIRE(std::abs((*view)[14] + 6.0F) < 0.0001F);
}

XRFB_TEST(camera_transform_keeps_eye_offset_head_local_during_yaw) {
    constexpr float half_sqrt_two = 0.70710678118F;
    xrfb::CameraPoseDelta pose{};
    pose.orientation_xyzw = {
        0.0F, half_sqrt_two, 0.0F, half_sqrt_two,
    };
    pose.eye_offset_m = 0.032F;
    const auto view = xrfb::make_row_vector_view_delta(pose);
    XRFB_REQUIRE(view.has_value());
    XRFB_REQUIRE(std::abs((*view)[12] + 0.032F) < 0.0001F);
    XRFB_REQUIRE(std::abs((*view)[14]) < 0.0001F);
}

XRFB_TEST(camera_transform_computes_pose_relative_to_tracking_origin) {
    xrfb::TrackedPose origin{};
    origin.position_xyz = {10.0F, 5.0F, -2.0F};
    xrfb::TrackedPose current = origin;
    current.position_xyz = {10.25F, 4.5F, -1.0F};
    const auto relative = xrfb::relative_tracked_pose(origin, current);
    XRFB_REQUIRE(relative.has_value());
    XRFB_REQUIRE(std::abs(relative->position_xyz[0] - 0.25F) < 0.0001F);
    XRFB_REQUIRE(std::abs(relative->position_xyz[1] + 0.5F) < 0.0001F);
    XRFB_REQUIRE(std::abs(relative->position_xyz[2] - 1.0F) < 0.0001F);
    XRFB_REQUIRE(std::abs(relative->orientation_xyzw[3] - 1.0F) < 0.0001F);
}

XRFB_TEST(camera_transform_yaw_aligned_position_ignores_origin_pitch) {
    xrfb::TrackedPose origin{};
    origin.orientation_xyzw = {
        0.3826834324F, 0.0F, 0.0F, 0.9238795325F,
    };
    xrfb::TrackedPose current = origin;
    current.position_xyz = {0.0F, 0.25F, -1.0F};
    const auto relative = xrfb::relative_tracked_pose_yaw_aligned(
        origin,
        current
    );
    XRFB_REQUIRE(relative.has_value());
    XRFB_REQUIRE(std::abs(relative->position_xyz[0]) < 0.0001F);
    XRFB_REQUIRE(std::abs(relative->position_xyz[1] - 0.25F) < 0.0001F);
    XRFB_REQUIRE(std::abs(relative->position_xyz[2] + 1.0F) < 0.0001F);
}

XRFB_TEST(camera_transform_yaw_aligned_recenter_does_not_bake_head_tilt) {
    xrfb::TrackedPose tilted_origin{};
    tilted_origin.position_xyz = {1.0F, 2.0F, 3.0F};
    tilted_origin.orientation_xyzw = {
        0.3826834324F, 0.0F, 0.0F, 0.9238795325F,
    };
    xrfb::TrackedPose upright = tilted_origin;
    upright.orientation_xyzw = {0.0F, 0.0F, 0.0F, 1.0F};

    const auto relative = xrfb::relative_tracked_pose_yaw_aligned(
        tilted_origin,
        upright
    );
    XRFB_REQUIRE(relative.has_value());
    XRFB_REQUIRE(std::abs(relative->orientation_xyzw[0]) < 0.0001F);
    XRFB_REQUIRE(std::abs(relative->orientation_xyzw[1]) < 0.0001F);
    XRFB_REQUIRE(std::abs(relative->orientation_xyzw[2]) < 0.0001F);
    XRFB_REQUIRE(std::abs(relative->orientation_xyzw[3] - 1.0F) < 0.0001F);
    XRFB_REQUIRE(std::abs(relative->position_xyz[0]) < 0.0001F);
    XRFB_REQUIRE(std::abs(relative->position_xyz[1]) < 0.0001F);
    XRFB_REQUIRE(std::abs(relative->position_xyz[2]) < 0.0001F);
}

XRFB_TEST(camera_transform_yaw_aligned_position_follows_origin_yaw) {
    constexpr float half_sqrt_two = 0.70710678118F;
    xrfb::TrackedPose origin{};
    origin.orientation_xyzw = {
        0.0F, half_sqrt_two, 0.0F, half_sqrt_two,
    };
    xrfb::TrackedPose current = origin;
    current.position_xyz = {-1.0F, 0.0F, 0.0F};
    const auto relative = xrfb::relative_tracked_pose_yaw_aligned(
        origin,
        current
    );
    XRFB_REQUIRE(relative.has_value());
    XRFB_REQUIRE(std::abs(relative->position_xyz[0]) < 0.0001F);
    XRFB_REQUIRE(std::abs(relative->position_xyz[1]) < 0.0001F);
    XRFB_REQUIRE(std::abs(relative->position_xyz[2] + 1.0F) < 0.0001F);
}

XRFB_TEST(camera_transform_anchors_screen_in_front_of_viewer) {
    xrfb::TrackedPose viewer{};
    viewer.position_xyz = {1.0F, 1.6F, 3.0F};
    const auto screen = xrfb::anchored_screen_pose(viewer, 3.0F);
    XRFB_REQUIRE(screen.has_value());
    XRFB_REQUIRE(std::abs(screen->position_xyz[0] - 1.0F) < 0.0001F);
    XRFB_REQUIRE(std::abs(screen->position_xyz[1] - 1.6F) < 0.0001F);
    XRFB_REQUIRE(std::abs(screen->position_xyz[2]) < 0.0001F);
    XRFB_REQUIRE(std::abs(screen->orientation_xyzw[3] - 1.0F) < 0.0001F);
}

XRFB_TEST(camera_transform_anchored_screen_follows_yaw_and_stays_level) {
    constexpr float half_sqrt_two = 0.70710678118F;
    xrfb::TrackedPose viewer{};
    viewer.orientation_xyzw = {
        0.0F, half_sqrt_two, 0.0F, half_sqrt_two,
    };
    viewer.position_xyz = {0.0F, 1.7F, 0.0F};
    const auto screen = xrfb::anchored_screen_pose(viewer, 2.0F);
    XRFB_REQUIRE(screen.has_value());
    XRFB_REQUIRE(std::abs(screen->position_xyz[0] + 2.0F) < 0.0001F);
    XRFB_REQUIRE(std::abs(screen->position_xyz[1] - 1.7F) < 0.0001F);
    XRFB_REQUIRE(std::abs(screen->position_xyz[2]) < 0.0001F);
    XRFB_REQUIRE(std::abs(screen->orientation_xyzw[0]) < 0.0001F);
    XRFB_REQUIRE(std::abs(screen->orientation_xyzw[2]) < 0.0001F);
    XRFB_REQUIRE(
        std::abs(screen->orientation_xyzw[1] - half_sqrt_two) < 0.0001F
    );
}

XRFB_TEST(camera_transform_rejects_invalid_screen_distance) {
    XRFB_REQUIRE(!xrfb::anchored_screen_pose({}, 0.0F).has_value());
}

XRFB_TEST(camera_transform_anchors_side_panel_and_aims_it_at_viewer) {
    xrfb::TrackedPose viewer{};
    viewer.position_xyz = {1.0F, 1.6F, 2.0F};
    const auto panel = xrfb::anchored_panel_pose(
        viewer,
        -0.4F,
        -0.3F,
        0.8F
    );
    XRFB_REQUIRE(panel.has_value());
    XRFB_REQUIRE(std::abs(panel->position_xyz[0] - 0.6F) < 0.0001F);
    XRFB_REQUIRE(std::abs(panel->position_xyz[1] - 1.3F) < 0.0001F);
    XRFB_REQUIRE(std::abs(panel->position_xyz[2] - 1.2F) < 0.0001F);

    const auto& q = panel->orientation_xyzw;
    const std::array<float, 3> panel_normal{
        2.0F * (q[0] * q[2] + q[3] * q[1]),
        2.0F * (q[1] * q[2] - q[3] * q[0]),
        1.0F - 2.0F * (q[0] * q[0] + q[1] * q[1]),
    };
    std::array<float, 3> toward_viewer{
        viewer.position_xyz[0] - panel->position_xyz[0],
        viewer.position_xyz[1] - panel->position_xyz[1],
        viewer.position_xyz[2] - panel->position_xyz[2],
    };
    const auto length = std::sqrt(
        toward_viewer[0] * toward_viewer[0] +
        toward_viewer[1] * toward_viewer[1] +
        toward_viewer[2] * toward_viewer[2]
    );
    for (auto& component : toward_viewer) {
        component /= length;
    }
    const auto alignment =
        panel_normal[0] * toward_viewer[0] +
        panel_normal[1] * toward_viewer[1] +
        panel_normal[2] * toward_viewer[2];
    XRFB_REQUIRE(alignment > 0.999F);
}

XRFB_TEST(camera_transform_anchored_panel_follows_viewer_yaw) {
    constexpr float half_sqrt_two = 0.70710678118F;
    xrfb::TrackedPose viewer{};
    viewer.orientation_xyzw = {
        0.0F, half_sqrt_two, 0.0F, half_sqrt_two,
    };
    const auto panel = xrfb::anchored_panel_pose(
        viewer,
        0.4F,
        -0.3F,
        0.8F
    );
    XRFB_REQUIRE(panel.has_value());
    XRFB_REQUIRE(std::abs(panel->position_xyz[0] + 0.8F) < 0.0001F);
    XRFB_REQUIRE(std::abs(panel->position_xyz[1] + 0.3F) < 0.0001F);
    XRFB_REQUIRE(std::abs(panel->position_xyz[2] + 0.4F) < 0.0001F);
}

XRFB_TEST(camera_transform_rejects_invalid_panel_distance) {
    XRFB_REQUIRE(
        !xrfb::anchored_panel_pose({}, 0.4F, -0.3F, 0.0F).has_value()
    );
}

XRFB_TEST(camera_transform_converts_openxr_to_left_handed_camera_basis) {
    xrfb::TrackedPose pose{};
    pose.orientation_xyzw = {0.1F, 0.2F, 0.3F, 0.9F};
    pose.position_xyz = {1.0F, 2.0F, -3.0F};
    const auto converted = xrfb::openxr_pose_to_left_handed_camera(
        pose,
        4.0F,
        0.032F
    );
    XRFB_REQUIRE(converted.has_value());
    XRFB_REQUIRE(converted->orientation_xyzw[0] == -0.1F);
    XRFB_REQUIRE(converted->orientation_xyzw[1] == -0.2F);
    XRFB_REQUIRE(converted->orientation_xyzw[2] == 0.3F);
    XRFB_REQUIRE(converted->position_xyz[2] == 3.0F);
    XRFB_REQUIRE(converted->world_units_per_meter == 4.0F);
    XRFB_REQUIRE(converted->eye_offset_m == 0.032F);
}

XRFB_TEST(camera_transform_applies_view_delta_between_projection_terms) {
    xrfb::Matrix4x4 world_view{
        1.0F, 0.0F, 0.0F, 0.0F,
        0.0F, 1.0F, 0.0F, 0.0F,
        0.0F, 0.0F, 1.0F, 0.0F,
        5.0F, -2.0F, 7.0F, 1.0F,
    };
    xrfb::CameraPoseDelta pose{};
    pose.position_xyz = {0.25F, -0.5F, 1.0F};
    const auto view_delta = xrfb::make_row_vector_view_delta(pose);
    XRFB_REQUIRE(view_delta.has_value());
    const auto wvp = xrfb::multiply_matrix4x4(world_view, projection);
    const auto transformed = xrfb::apply_row_vector_camera_delta(
        wvp,
        projection,
        *view_delta,
        projection
    );
    XRFB_REQUIRE(transformed.has_value());
    const auto expected = xrfb::multiply_matrix4x4(
        xrfb::multiply_matrix4x4(world_view, *view_delta),
        projection
    );
    require_near(*transformed, expected);
}

XRFB_TEST(camera_transform_adjusts_vertical_fov_without_changing_aspect) {
    const auto wider = xrfb::adjust_row_vector_vertical_fov(
        projection,
        10.0F
    );
    XRFB_REQUIRE(wider.has_value());
    XRFB_REQUIRE((*wider)[0] < projection[0]);
    XRFB_REQUIRE((*wider)[5] < projection[5]);
    XRFB_REQUIRE(
        std::abs(
            (*wider)[0] / (*wider)[5] - projection[0] / projection[5]
        ) < 0.0001F
    );
    XRFB_REQUIRE((*wider)[10] == projection[10]);
    XRFB_REQUIRE((*wider)[14] == projection[14]);
}

XRFB_TEST(camera_transform_uses_off_axis_convergence_without_toe_in) {
    const auto left = xrfb::adjust_row_vector_stereo_projection(
        projection,
        -0.032F,
        2.0F
    );
    const auto right = xrfb::adjust_row_vector_stereo_projection(
        projection,
        0.032F,
        2.0F
    );
    XRFB_REQUIRE(left.has_value());
    XRFB_REQUIRE(right.has_value());
    XRFB_REQUIRE((*left)[8] < projection[8]);
    XRFB_REQUIRE((*right)[8] > projection[8]);
    XRFB_REQUIRE((*left)[0] == projection[0]);
    XRFB_REQUIRE((*right)[5] == projection[5]);
}

XRFB_TEST(camera_transform_rejects_invalid_inputs) {
    xrfb::Matrix4x4 singular{};
    XRFB_REQUIRE(!xrfb::invert_matrix4x4(singular).has_value());
    xrfb::CameraPoseDelta pose{};
    pose.orientation_xyzw = {0.0F, 0.0F, 0.0F, 0.0F};
    XRFB_REQUIRE(!xrfb::make_row_vector_view_delta(pose).has_value());
}

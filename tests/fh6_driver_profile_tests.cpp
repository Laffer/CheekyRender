#include "test_support.hpp"

#include "xrfb/fh6_driver_profile.hpp"

#include <cmath>

namespace {

void require_near(const float actual, const float expected) {
    XRFB_REQUIRE(std::abs(actual - expected) < 0.0002F);
}

}  // namespace

XRFB_TEST(fh6_driver_profile_matches_current_xbox_package) {
    const auto profile = xrfb::fh6_driver_profile_for_package(
        L"Microsoft.ForteBaseGame_3.403.798.0_x64__8wekyb3d8bbwe"
    );
    XRFB_REQUIRE(profile.has_value());
    XRFB_REQUIRE(profile->driver_vtable_rva == 0x063E4330U);
    XRFB_REQUIRE(profile->follow_camera_vtable_rvas[0U] == 0x063D95E8U);
    XRFB_REQUIRE(profile->follow_camera_vtable_rvas[1U] == 0x063D9958U);
    XRFB_REQUIRE(profile->race_active_rva == 0x0A88EAD0U);
    XRFB_REQUIRE(profile->position_x_offset == 0x540U);
    XRFB_REQUIRE(profile->direction_offset == 0x570U);
    XRFB_REQUIRE(profile->camera_select_flag_offset == 0x644U);
    XRFB_REQUIRE(profile->fov_object_pointer_offset == 0x608U);
    XRFB_REQUIRE(profile->fov_degrees_offset == 0x18U);
    XRFB_REQUIRE(profile->fov_min_offset == 0x1CU);
    XRFB_REQUIRE(profile->fov_max_offset == 0x20U);
}

XRFB_TEST(fh6_driver_profile_rejects_unknown_build) {
    XRFB_REQUIRE(
        !xrfb::fh6_driver_profile_for_package(
            L"Microsoft.ForteBaseGame_3.404.0.0_x64__8wekyb3d8bbwe"
        ).has_value()
    );
    XRFB_REQUIRE(
        !xrfb::fh6_driver_profile_for_package(
            L"Microsoft.ForteBaseGame_13.420.696.0_x64__8wekyb3d8bbwe"
        ).has_value()
    );
}

XRFB_TEST(fh6_latest_driver_profile_is_the_discovery_layout_template) {
    const auto& profile = xrfb::latest_fh6_driver_profile();
    XRFB_REQUIRE(profile.package_version == L"3.420.696.0");
    XRFB_REQUIRE(profile.follow_camera_transform_offset == 0x310U);
    XRFB_REQUIRE(profile.position_x_offset == 0x540U);
    XRFB_REQUIRE(profile.inner_direction_pointer_offset == 0x76E0U);
}

XRFB_TEST(fh6_presentation_requires_fresh_driver_camera_for_vr) {
    XRFB_REQUIRE(
        xrfb::classify_fh6_presentation_state(
            true, true, true, false, true, false
        ) == xrfb::GameState::driving
    );
    XRFB_REQUIRE(
        xrfb::classify_fh6_presentation_state(
            true, true, false, true, true, false
        ) == xrfb::GameState::menu
    );
}

XRFB_TEST(fh6_presentation_keeps_nonrace_cameras_flat) {
    XRFB_REQUIRE(
        xrfb::classify_fh6_presentation_state(
            true, false, true, false, true, false
        ) == xrfb::GameState::menu
    );
    XRFB_REQUIRE(
        xrfb::classify_fh6_presentation_state(
            true, false, false, false, true, true
        ) == xrfb::GameState::loading
    );
}

XRFB_TEST(fh6_driver_position_stays_in_cockpit_local_axes) {
    xrfb::CameraPoseDelta pose{};
    pose.position_xyz = {1.0F, 2.0F, 3.0F};
    pose.world_units_per_meter = 2.0F;
    const auto transformed = xrfb::transform_fh6_camera_position(
        pose
    );
    XRFB_REQUIRE(transformed.has_value());
    require_near((*transformed)[0], 2.0F);
    require_near((*transformed)[1], 4.0F);
    require_near((*transformed)[2], 6.0F);
}

XRFB_TEST(fh6_follow_world_position_maps_local_offsets_and_scale) {
    const xrfb::Fh6CameraBasis basis{
        {0.0F, 0.0F, -1.0F},
        {0.0F, 1.0F, 0.0F},
        {1.0F, 0.0F, 0.0F},
    };
    xrfb::CameraPoseDelta pose{};
    // One metre right, two metres up, and three metres behind. VR scale 2
    // converts those to 2/4/6 FH6 world units before basis mapping.
    pose.position_xyz = {1.0F, 2.0F, -3.0F};
    pose.world_units_per_meter = 2.0F;
    const auto translated = xrfb::translate_fh6_follow_world_position(
        {10.0, 20.0, 30.0},
        basis,
        pose
    );
    XRFB_REQUIRE(translated.has_value());
    XRFB_REQUIRE(std::abs((*translated)[0U] - 4.0) < 0.0001);
    XRFB_REQUIRE(std::abs((*translated)[1U] - 24.0) < 0.0001);
    XRFB_REQUIRE(std::abs((*translated)[2U] - 28.0) < 0.0001);
}

XRFB_TEST(fh6_driver_basis_applies_local_yaw_to_forward_vector) {
    const auto basis = xrfb::make_fh6_camera_basis(
        {0.0F, 0.0F, 1.0F},
        {0.0F, 1.0F, 0.0F}
    );
    XRFB_REQUIRE(basis.has_value());
    xrfb::CameraPoseDelta pose{};
    constexpr float half_sqrt_two = 0.70710678118F;
    pose.orientation_xyzw = {
        0.0F, half_sqrt_two, 0.0F, half_sqrt_two,
    };
    const auto rotated = xrfb::rotate_fh6_camera_basis(*basis, pose);
    XRFB_REQUIRE(rotated.has_value());
    require_near(rotated->forward[0], 1.0F);
    require_near(rotated->forward[1], 0.0F);
    require_near(rotated->forward[2], 0.0F);
    require_near(rotated->up[0], 0.0F);
    require_near(rotated->up[1], 1.0F);
    require_near(rotated->up[2], 0.0F);
}

XRFB_TEST(fh6_follow_camera_producer_accepts_scaled_forward_vector) {
    XRFB_REQUIRE(xrfb::valid_fh6_follow_camera_producer(
        {-2013.2169189453125, 136.11820220947266, -3088.286819458008, 1.0},
        {-4.099361F, -0.588040F, 2.586390F},
        {0.0F, 1.0F, 0.0F}
    ));
}

XRFB_TEST(fh6_follow_camera_producer_rejects_parallel_basis_vectors) {
    XRFB_REQUIRE(!xrfb::valid_fh6_follow_camera_producer(
        {1.0, 2.0, 3.0, 1.0},
        {0.0F, 5.0F, 0.0F},
        {0.0F, 1.0F, 0.0F}
    ));
}

XRFB_TEST(fh6_follow_camera_identity_pose_preserves_affine_transform) {
    const std::array<float, 16> camera{
        1.0F, 0.0F, 0.0F, 0.0F,
        0.0F, 1.0F, 0.0F, 0.0F,
        0.0F, 0.0F, 1.0F, 0.0F,
        10.0F, 20.0F, 30.0F, 1.0F,
    };
    const auto applied = xrfb::apply_fh6_follow_camera_pose(
        camera,
        xrfb::CameraPoseDelta{}
    );
    XRFB_REQUIRE(applied.has_value());
    for (std::size_t index{}; index < camera.size(); ++index) {
        require_near((*applied)[index], camera[index]);
    }
}

XRFB_TEST(fh6_follow_camera_applies_local_rotation_and_translation) {
    const std::array<float, 16> camera{
        0.0F, 0.0F, -1.0F, 0.0F,
        0.0F, 1.0F, 0.0F, 0.0F,
        1.0F, 0.0F, 0.0F, 0.0F,
        10.0F, 20.0F, 30.0F, 1.0F,
    };
    xrfb::CameraPoseDelta pose{};
    constexpr float half_sqrt_two = 0.70710678118F;
    pose.orientation_xyzw = {
        0.0F, half_sqrt_two, 0.0F, half_sqrt_two,
    };
    pose.position_xyz = {1.0F, 2.0F, 3.0F};
    pose.world_units_per_meter = 2.0F;
    pose.eye_offset_m = 0.25F;

    const auto applied = xrfb::apply_fh6_follow_camera_pose(camera, pose);
    XRFB_REQUIRE(applied.has_value());
    require_near((*applied)[0U], 1.0F);
    require_near((*applied)[8U], 0.0F);
    require_near((*applied)[9U], 0.0F);
    require_near((*applied)[10U], 1.0F);
    require_near((*applied)[12U], -24.5F);
    require_near((*applied)[13U], 16.0F);
    require_near((*applied)[14U], 8.0F);
}

XRFB_TEST(fh6_follow_camera_rejects_non_affine_output) {
    std::array<float, 16> camera{
        1.0F, 0.0F, 0.0F, 1.0F,
        0.0F, 1.0F, 0.0F, 0.0F,
        0.0F, 0.0F, 1.0F, 0.0F,
        0.0F, 0.0F, 0.0F, 1.0F,
    };
    XRFB_REQUIRE(!xrfb::apply_fh6_follow_camera_pose(
        camera,
        xrfb::CameraPoseDelta{}
    ).has_value());

    camera[3U] = 0.0F;
    camera[0U] = 2.0F;
    XRFB_REQUIRE(!xrfb::apply_fh6_follow_camera_pose(
        camera,
        xrfb::CameraPoseDelta{}
    ).has_value());
}

XRFB_TEST(fh6_driver_position_binding_does_not_accumulate_pose) {
    xrfb::Fh6CameraPositionBinding binding{};
    const std::array<float, 3> base{10.0F, 20.0F, 30.0F};
    const std::array<float, 3> delta{0.25F, 0.5F, -0.75F};
    const auto first = xrfb::bind_fh6_camera_position(
        binding,
        base,
        delta
    );
    XRFB_REQUIRE(first.has_value());
    const auto second = xrfb::bind_fh6_camera_position(
        binding,
        *first,
        delta
    );
    XRFB_REQUIRE(second.has_value());
    require_near((*second)[0], 10.25F);
    require_near((*second)[1], 20.5F);
    require_near((*second)[2], 29.25F);
}

XRFB_TEST(fh6_driver_position_binding_tracks_game_camera_changes) {
    xrfb::Fh6CameraPositionBinding binding{};
    const auto first = xrfb::bind_fh6_camera_position(
        binding,
        {10.0F, 20.0F, 30.0F},
        {1.0F, 2.0F, 3.0F}
    );
    XRFB_REQUIRE(first.has_value());
    const auto moved = xrfb::bind_fh6_camera_position(
        binding,
        {100.0F, 200.0F, 300.0F},
        {1.0F, 2.0F, 3.0F}
    );
    XRFB_REQUIRE(moved.has_value());
    require_near((*moved)[0], 101.0F);
    require_near((*moved)[1], 202.0F);
    require_near((*moved)[2], 303.0F);
}

XRFB_TEST(fh6_driver_position_binding_restores_only_owned_value) {
    xrfb::Fh6CameraPositionBinding binding{};
    const auto applied = xrfb::bind_fh6_camera_position(
        binding,
        {10.0F, 20.0F, 30.0F},
        {1.0F, 2.0F, 3.0F}
    );
    XRFB_REQUIRE(applied.has_value());
    const auto restore = xrfb::release_fh6_camera_position(
        binding,
        *applied
    );
    XRFB_REQUIRE(restore.has_value());
    require_near((*restore)[0], 10.0F);
    require_near((*restore)[1], 20.0F);
    require_near((*restore)[2], 30.0F);

    const auto reapplied = xrfb::bind_fh6_camera_position(
        binding,
        {10.0F, 20.0F, 30.0F},
        {1.0F, 2.0F, 3.0F}
    );
    XRFB_REQUIRE(reapplied.has_value());
    XRFB_REQUIRE(
        !xrfb::release_fh6_camera_position(
            binding,
            {11.5F, 22.0F, 33.0F}
        ).has_value()
    );
}

XRFB_TEST(fh6_driver_fov_binding_widens_limits) {
    xrfb::Fh6CameraFovBinding binding{};
    const xrfb::Fh6CameraFov original{70.0F, 50.0F, 90.0F};
    const auto applied = xrfb::bind_fh6_camera_fov(
        binding,
        original,
        66.9F
    );
    XRFB_REQUIRE(applied.has_value());
    require_near(applied->vertical_degrees, 66.9F);
    require_near(applied->minimum_degrees, 50.0F);
    require_near(applied->maximum_degrees, 90.0F);

    const auto widened = xrfb::bind_fh6_camera_fov(
        binding,
        *applied,
        110.0F
    );
    XRFB_REQUIRE(widened.has_value());
    require_near(widened->minimum_degrees, 50.0F);
    require_near(widened->maximum_degrees, 120.0F);
}

XRFB_TEST(fh6_driver_fov_binding_restores_only_owned_values) {
    xrfb::Fh6CameraFovBinding binding{};
    const xrfb::Fh6CameraFov original{70.0F, 50.0F, 90.0F};
    const auto applied = xrfb::bind_fh6_camera_fov(
        binding,
        original,
        66.9F
    );
    XRFB_REQUIRE(applied.has_value());
    const auto restore = xrfb::release_fh6_camera_fov(binding, *applied);
    XRFB_REQUIRE(restore.has_value());
    require_near(restore->vertical_degrees, original.vertical_degrees);

    const auto reapplied = xrfb::bind_fh6_camera_fov(
        binding,
        original,
        66.9F
    );
    XRFB_REQUIRE(reapplied.has_value());
    XRFB_REQUIRE(!xrfb::release_fh6_camera_fov(
        binding,
        {72.0F, reapplied->minimum_degrees, reapplied->maximum_degrees}
    ).has_value());
}

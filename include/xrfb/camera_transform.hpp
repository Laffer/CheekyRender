#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace xrfb {

using Matrix4x4 = std::array<float, 16>;

struct TrackedPose {
    std::array<float, 4> orientation_xyzw{0.0F, 0.0F, 0.0F, 1.0F};
    std::array<float, 3> position_xyz{};
};

struct CameraPoseDelta {
    std::array<float, 4> orientation_xyzw{0.0F, 0.0F, 0.0F, 1.0F};
    std::array<float, 3> position_xyz{};
    float world_units_per_meter{1.0F};
    float eye_offset_m{};
    // Host heartbeat of the tracking sample used to build this camera pose.
    // Zero means that the caller did not associate the pose with a sample.
    std::uint64_t tracking_generation{};
};

[[nodiscard]] std::optional<TrackedPose> relative_tracked_pose(
    const TrackedPose& origin,
    const TrackedPose& current
) noexcept;

// Keeps the recenter origin level with the tracking space. Origin position and
// yaw are retained, while pitch and roll at the instant of recentering are not
// baked into either orientation or translation.
[[nodiscard]] std::optional<TrackedPose>
relative_tracked_pose_yaw_aligned(
    const TrackedPose& origin,
    const TrackedPose& current
) noexcept;

// Places a level, world-anchored screen in front of the viewer. The viewer's
// pitch and roll are intentionally ignored so the screen remains upright.
[[nodiscard]] std::optional<TrackedPose> anchored_screen_pose(
    const TrackedPose& viewer,
    float distance_m
) noexcept;

// Places an upright panel in the viewer's yaw-aligned seated space and aims
// its +Z-facing front surface back toward the viewer. Positive lateral values
// are to the viewer's right, positive vertical values are up, and distance is
// forward from the viewer.
[[nodiscard]] std::optional<TrackedPose> anchored_panel_pose(
    const TrackedPose& viewer,
    float lateral_m,
    float vertical_m,
    float distance_m
) noexcept;

[[nodiscard]] std::optional<CameraPoseDelta>
openxr_pose_to_left_handed_camera(
    const TrackedPose& pose,
    float world_units_per_meter,
    float eye_offset_m = 0.0F
) noexcept;

[[nodiscard]] Matrix4x4 multiply_matrix4x4(
    const Matrix4x4& left,
    const Matrix4x4& right
) noexcept;

[[nodiscard]] std::optional<Matrix4x4> invert_matrix4x4(
    const Matrix4x4& matrix
) noexcept;

[[nodiscard]] std::optional<Matrix4x4> make_row_vector_view_delta(
    const CameraPoseDelta& pose
) noexcept;

[[nodiscard]] std::optional<Matrix4x4>
apply_row_vector_camera_delta(
    const Matrix4x4& world_view_projection,
    const Matrix4x4& game_projection,
    const Matrix4x4& view_delta,
    const Matrix4x4& eye_projection
) noexcept;

// Adjusts a conventional row-vector perspective projection while preserving
// its aspect ratio, handedness, near/far mapping, and any off-axis terms.
[[nodiscard]] std::optional<Matrix4x4>
adjust_row_vector_vertical_fov(
    const Matrix4x4& projection,
    float offset_degrees
) noexcept;

// Adds a horizontal off-axis shift for parallel stereo. A convergence of
// zero keeps the projections parallel with no forced zero-parallax plane.
[[nodiscard]] std::optional<Matrix4x4>
adjust_row_vector_stereo_projection(
    const Matrix4x4& projection,
    float eye_offset_m,
    float convergence_m
) noexcept;

}  // namespace xrfb

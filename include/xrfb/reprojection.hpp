#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace xrfb {

using QuaternionXyzw = std::array<float, 4>;
using RotationMatrix3x3 = std::array<float, 9>;
using TangentFov = std::array<float, 4>;

struct ReprojectionPoseHistory {
    std::uint64_t latest_generation{};
    std::uint64_t previous_generation{};
    QuaternionXyzw latest_orientation{0.0F, 0.0F, 0.0F, 1.0F};
    QuaternionXyzw previous_orientation{0.0F, 0.0F, 0.0F, 1.0F};
};

// Records distinct tracking generations. Repeated camera callbacks for one
// host pose update the latest sample without consuming the previous sample.
[[nodiscard]] bool observe_reprojection_pose(
    ReprojectionPoseHistory& history,
    std::uint64_t generation,
    const QuaternionXyzw& orientation
) noexcept;

// Full uses the preceding distinct generation when one is available. During
// startup it safely falls back to the exact (Mid) camera pose.
[[nodiscard]] QuaternionXyzw full_reprojection_render_orientation(
    const ReprojectionPoseHistory& history,
    const QuaternionXyzw& mid_orientation,
    bool& used_previous_generation
) noexcept;

[[nodiscard]] bool rotation_reprojection_matrix(
    const QuaternionXyzw& render_orientation,
    const QuaternionXyzw& current_orientation,
    RotationMatrix3x3& current_to_render
) noexcept;

// The standard projection treats the flat FH6 render as a centered,
// symmetric frustum whose vertical span is the HMD's raw vertical FOV and
// whose horizontal span follows the source texture aspect ratio.
[[nodiscard]] std::optional<TangentFov> standard_projection_source_fov(
    const std::array<TangentFov, 2>& eye_fovs,
    float source_aspect
) noexcept;

[[nodiscard]] std::optional<std::array<float, 2>> remap_projection_uv(
    const TangentFov& target_fov,
    const TangentFov& source_fov,
    const std::array<float, 2>& target_uv
) noexcept;

}  // namespace xrfb

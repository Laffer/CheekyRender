#pragma once

#include "xrfb/camera_transform.hpp"

#include <array>
#include <optional>

namespace xrfb {

struct PackedCameraRecord {
    std::array<float, 3> position{};
    std::array<float, 9> basis{};
    float near_z{};
    float far_z{};
    float vertical_fov{};
    float aspect_ratio{};
};

[[nodiscard]] std::optional<PackedCameraRecord>
detect_packed_camera_record(const std::array<float, 16>& values) noexcept;

[[nodiscard]] std::array<float, 12> apply_packed_camera_adjustment(
    const PackedCameraRecord& camera,
    const std::array<float, 3>& world_position_offset,
    float yaw_radians
) noexcept;

[[nodiscard]] std::optional<std::array<float, 12>> apply_packed_camera_pose(
    const PackedCameraRecord& camera,
    const CameraPoseDelta& pose
) noexcept;

}  // namespace xrfb

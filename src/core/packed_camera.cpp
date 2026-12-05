#include "xrfb/packed_camera.hpp"

#include <algorithm>
#include <cmath>

namespace xrfb {
namespace {

[[nodiscard]] float basis_dot(
    const std::array<float, 9>& basis,
    const std::size_t left,
    const std::size_t right
) noexcept {
    float result{};
    for (std::size_t component{}; component < 3U; ++component) {
        result += basis[left * 3U + component] *
            basis[right * 3U + component];
    }
    return result;
}

}  // namespace

std::optional<PackedCameraRecord> detect_packed_camera_record(
    const std::array<float, 16>& values
) noexcept {
    if (!std::all_of(values.begin(), values.end(), [](const float value) {
            return std::isfinite(value);
        })) {
        return std::nullopt;
    }

    PackedCameraRecord camera{};
    std::copy_n(values.begin(), camera.position.size(), camera.position.begin());
    std::copy_n(
        values.begin() + camera.position.size(),
        camera.basis.size(),
        camera.basis.begin()
    );
    camera.near_z = values[12U];
    camera.far_z = values[13U];
    camera.vertical_fov = values[14U];
    camera.aspect_ratio = values[15U];

    for (const auto position : camera.position) {
        if (std::abs(position) > 10000000.0F) {
            return std::nullopt;
        }
    }
    for (std::size_t row{}; row < 3U; ++row) {
        if (std::abs(basis_dot(camera.basis, row, row) - 1.0F) > 0.02F) {
            return std::nullopt;
        }
    }
    if (std::abs(basis_dot(camera.basis, 0U, 1U)) > 0.02F ||
        std::abs(basis_dot(camera.basis, 0U, 2U)) > 0.02F ||
        std::abs(basis_dot(camera.basis, 1U, 2U)) > 0.02F) {
        return std::nullopt;
    }
    const auto determinant =
        camera.basis[0U] *
            (camera.basis[4U] * camera.basis[8U] -
             camera.basis[5U] * camera.basis[7U]) -
        camera.basis[1U] *
            (camera.basis[3U] * camera.basis[8U] -
             camera.basis[5U] * camera.basis[6U]) +
        camera.basis[2U] *
            (camera.basis[3U] * camera.basis[7U] -
             camera.basis[4U] * camera.basis[6U]);
    if (std::abs(std::abs(determinant) - 1.0F) > 0.02F ||
        camera.near_z <= 0.0F || camera.near_z >= 10.0F ||
        camera.far_z <= camera.near_z * 100.0F ||
        camera.vertical_fov <= 0.2F || camera.vertical_fov >= 3.0F ||
        camera.aspect_ratio <= 0.5F || camera.aspect_ratio >= 4.0F) {
        return std::nullopt;
    }
    return camera;
}

std::array<float, 12> apply_packed_camera_adjustment(
    const PackedCameraRecord& camera,
    const std::array<float, 3>& world_position_offset,
    const float yaw_radians
) noexcept {
    std::array<float, 12> result{};
    for (std::size_t component{}; component < 3U; ++component) {
        result[component] =
            camera.position[component] + world_position_offset[component];
        result[3U + component] = camera.basis[component];
    }
    const auto sine = std::sin(yaw_radians);
    const auto cosine = std::cos(yaw_radians);
    for (std::size_t component{}; component < 3U; ++component) {
        const auto horizontal = camera.basis[3U + component];
        const auto forward = camera.basis[6U + component];
        result[6U + component] =
            cosine * horizontal - sine * forward;
        result[9U + component] =
            sine * horizontal + cosine * forward;
    }
    return result;
}

std::optional<std::array<float, 12>> apply_packed_camera_pose(
    const PackedCameraRecord& camera,
    const CameraPoseDelta& pose
) noexcept {
    const auto view_delta = make_row_vector_view_delta(pose);
    if (!view_delta.has_value()) {
        return std::nullopt;
    }

    // FH6 stores the basis as up, right, forward. Convert it to the
    // conventional right, up, forward row order while composing the local
    // headset rotation, then restore FH6's order in the packed result.
    const std::array<float, 9> conventional_basis{
        camera.basis[3U], camera.basis[4U], camera.basis[5U],
        camera.basis[0U], camera.basis[1U], camera.basis[2U],
        camera.basis[6U], camera.basis[7U], camera.basis[8U],
    };
    std::array<float, 9> rotated{};
    for (std::size_t row{}; row < 3U; ++row) {
        for (std::size_t column{}; column < 3U; ++column) {
            for (std::size_t inner{}; inner < 3U; ++inner) {
                rotated[row * 3U + column] +=
                    (*view_delta)[row * 4U + inner] *
                    conventional_basis[inner * 3U + column];
            }
        }
    }

    const std::array<float, 3> local_position{
        pose.position_xyz[0U] * pose.world_units_per_meter,
        pose.position_xyz[1U] * pose.world_units_per_meter,
        pose.position_xyz[2U] * pose.world_units_per_meter,
    };
    std::array<float, 12> result{};
    for (std::size_t component{}; component < 3U; ++component) {
        result[component] = camera.position[component] +
            local_position[0U] * conventional_basis[component] +
            local_position[1U] * conventional_basis[3U + component] +
            local_position[2U] * conventional_basis[6U + component] +
            pose.eye_offset_m * pose.world_units_per_meter *
                rotated[component];
        result[3U + component] = rotated[3U + component];
        result[6U + component] = rotated[component];
        result[9U + component] = rotated[6U + component];
    }
    return result;
}

}  // namespace xrfb

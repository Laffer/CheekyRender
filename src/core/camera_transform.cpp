#include "xrfb/camera_transform.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace xrfb {

namespace {

[[nodiscard]] bool finite_matrix(const Matrix4x4& matrix) noexcept {
    return std::all_of(
        matrix.begin(),
        matrix.end(),
        [](const float value) { return std::isfinite(value); }
    );
}

[[nodiscard]] std::optional<std::array<double, 4>> normalized_quaternion(
    const std::array<float, 4>& value
) noexcept {
    double norm{};
    for (const auto component : value) {
        if (!std::isfinite(component)) {
            return std::nullopt;
        }
        norm += static_cast<double>(component) * component;
    }
    if (norm < 1.0e-12) {
        return std::nullopt;
    }
    const auto reciprocal = 1.0 / std::sqrt(norm);
    return std::array<double, 4>{
        value[0] * reciprocal,
        value[1] * reciprocal,
        value[2] * reciprocal,
        value[3] * reciprocal,
    };
}

[[nodiscard]] std::array<double, 4> multiply_quaternion(
    const std::array<double, 4>& left,
    const std::array<double, 4>& right
) noexcept {
    return {
        left[3] * right[0] + left[0] * right[3] +
            left[1] * right[2] - left[2] * right[1],
        left[3] * right[1] - left[0] * right[2] +
            left[1] * right[3] + left[2] * right[0],
        left[3] * right[2] + left[0] * right[1] -
            left[1] * right[0] + left[2] * right[3],
        left[3] * right[3] - left[0] * right[0] -
            left[1] * right[1] - left[2] * right[2],
    };
}

[[nodiscard]] std::array<double, 3> rotate_vector(
    const std::array<double, 4>& quaternion,
    const std::array<double, 3>& vector
) noexcept {
    const std::array<double, 3> q{
        quaternion[0],
        quaternion[1],
        quaternion[2],
    };
    const std::array<double, 3> cross{
        q[1] * vector[2] - q[2] * vector[1],
        q[2] * vector[0] - q[0] * vector[2],
        q[0] * vector[1] - q[1] * vector[0],
    };
    const std::array<double, 3> twice{
        2.0 * cross[0],
        2.0 * cross[1],
        2.0 * cross[2],
    };
    return {
        vector[0] + quaternion[3] * twice[0] +
            q[1] * twice[2] - q[2] * twice[1],
        vector[1] + quaternion[3] * twice[1] +
            q[2] * twice[0] - q[0] * twice[2],
        vector[2] + quaternion[3] * twice[2] +
            q[0] * twice[1] - q[1] * twice[0],
    };
}

}  // namespace

std::optional<TrackedPose> relative_tracked_pose(
    const TrackedPose& origin,
    const TrackedPose& current
) noexcept {
    const auto origin_orientation = normalized_quaternion(
        origin.orientation_xyzw
    );
    const auto current_orientation = normalized_quaternion(
        current.orientation_xyzw
    );
    if (!origin_orientation.has_value() ||
        !current_orientation.has_value() ||
        !std::all_of(
            origin.position_xyz.begin(),
            origin.position_xyz.end(),
            [](const float value) { return std::isfinite(value); }
        ) ||
        !std::all_of(
            current.position_xyz.begin(),
            current.position_xyz.end(),
            [](const float value) { return std::isfinite(value); }
        )) {
        return std::nullopt;
    }

    const std::array<double, 4> inverse_origin{
        -(*origin_orientation)[0],
        -(*origin_orientation)[1],
        -(*origin_orientation)[2],
        (*origin_orientation)[3],
    };
    const auto relative_orientation = multiply_quaternion(
        inverse_origin,
        *current_orientation
    );
    const std::array<double, 3> displacement{
        static_cast<double>(current.position_xyz[0]) -
            origin.position_xyz[0],
        static_cast<double>(current.position_xyz[1]) -
            origin.position_xyz[1],
        static_cast<double>(current.position_xyz[2]) -
            origin.position_xyz[2],
    };
    const auto relative_position = rotate_vector(
        inverse_origin,
        displacement
    );
    return TrackedPose{
        {
            static_cast<float>(relative_orientation[0]),
            static_cast<float>(relative_orientation[1]),
            static_cast<float>(relative_orientation[2]),
            static_cast<float>(relative_orientation[3]),
        },
        {
            static_cast<float>(relative_position[0]),
            static_cast<float>(relative_position[1]),
            static_cast<float>(relative_position[2]),
        },
    };
}

std::optional<TrackedPose> relative_tracked_pose_yaw_aligned(
    const TrackedPose& origin,
    const TrackedPose& current
) noexcept {
    const auto origin_orientation = normalized_quaternion(
        origin.orientation_xyzw
    );
    if (!origin_orientation.has_value()) {
        return std::nullopt;
    }

    auto horizontal_forward = rotate_vector(
        *origin_orientation,
        {0.0, 0.0, -1.0}
    );
    const auto horizontal_length = std::sqrt(
        horizontal_forward[0] * horizontal_forward[0] +
        horizontal_forward[2] * horizontal_forward[2]
    );
    if (!std::isfinite(horizontal_length) || horizontal_length < 1.0e-6) {
        return std::nullopt;
    }
    horizontal_forward[0] /= horizontal_length;
    horizontal_forward[1] = 0.0;
    horizontal_forward[2] /= horizontal_length;
    const auto yaw = std::atan2(
        -horizontal_forward[0],
        -horizontal_forward[2]
    );
    const auto half_yaw = yaw * 0.5;
    auto level_origin = origin;
    level_origin.orientation_xyzw = {
        0.0F,
        static_cast<float>(std::sin(half_yaw)),
        0.0F,
        static_cast<float>(std::cos(half_yaw)),
    };
    return relative_tracked_pose(level_origin, current);
}

std::optional<TrackedPose> anchored_screen_pose(
    const TrackedPose& viewer,
    const float distance_m
) noexcept {
    const auto orientation = normalized_quaternion(
        viewer.orientation_xyzw
    );
    if (!orientation.has_value() || !std::isfinite(distance_m) ||
        distance_m <= 0.0F || !std::all_of(
            viewer.position_xyz.begin(),
            viewer.position_xyz.end(),
            [](const float value) { return std::isfinite(value); }
        )) {
        return std::nullopt;
    }

    auto forward = rotate_vector(*orientation, {0.0, 0.0, -1.0});
    const auto horizontal_length = std::sqrt(
        forward[0] * forward[0] + forward[2] * forward[2]
    );
    if (!std::isfinite(horizontal_length) || horizontal_length < 1.0e-6) {
        return std::nullopt;
    }
    forward[0] /= horizontal_length;
    forward[1] = 0.0;
    forward[2] /= horizontal_length;

    const auto yaw = std::atan2(-forward[0], -forward[2]);
    const auto half_yaw = yaw * 0.5;
    return TrackedPose{
        {
            0.0F,
            static_cast<float>(std::sin(half_yaw)),
            0.0F,
            static_cast<float>(std::cos(half_yaw)),
        },
        {
            static_cast<float>(
                viewer.position_xyz[0] + forward[0] * distance_m
            ),
            viewer.position_xyz[1],
            static_cast<float>(
                viewer.position_xyz[2] + forward[2] * distance_m
            ),
        },
    };
}

std::optional<TrackedPose> anchored_panel_pose(
    const TrackedPose& viewer,
    const float lateral_m,
    const float vertical_m,
    const float distance_m
) noexcept {
    const auto orientation = normalized_quaternion(
        viewer.orientation_xyzw
    );
    if (!orientation.has_value() || !std::isfinite(lateral_m) ||
        !std::isfinite(vertical_m) || !std::isfinite(distance_m) ||
        distance_m <= 0.0F || !std::all_of(
            viewer.position_xyz.begin(),
            viewer.position_xyz.end(),
            [](const float value) { return std::isfinite(value); }
        )) {
        return std::nullopt;
    }

    auto forward = rotate_vector(*orientation, {0.0, 0.0, -1.0});
    const auto horizontal_length = std::sqrt(
        forward[0] * forward[0] + forward[2] * forward[2]
    );
    if (!std::isfinite(horizontal_length) || horizontal_length < 1.0e-6) {
        return std::nullopt;
    }
    forward[0] /= horizontal_length;
    forward[1] = 0.0;
    forward[2] /= horizontal_length;
    const std::array<double, 3> right{
        -forward[2],
        0.0,
        forward[0],
    };

    const std::array<double, 3> position{
        viewer.position_xyz[0] + right[0] * lateral_m +
            forward[0] * distance_m,
        viewer.position_xyz[1] + vertical_m,
        viewer.position_xyz[2] + right[2] * lateral_m +
            forward[2] * distance_m,
    };
    std::array<double, 3> toward_viewer{
        viewer.position_xyz[0] - position[0],
        viewer.position_xyz[1] - position[1],
        viewer.position_xyz[2] - position[2],
    };
    const auto direction_length = std::sqrt(
        toward_viewer[0] * toward_viewer[0] +
        toward_viewer[1] * toward_viewer[1] +
        toward_viewer[2] * toward_viewer[2]
    );
    if (!std::isfinite(direction_length) || direction_length < 1.0e-6) {
        return std::nullopt;
    }
    for (auto& component : toward_viewer) {
        component /= direction_length;
    }

    const auto yaw = std::atan2(toward_viewer[0], toward_viewer[2]);
    const auto pitch = -std::asin(std::clamp(
        toward_viewer[1],
        -1.0,
        1.0
    ));
    const auto half_yaw = yaw * 0.5;
    const auto half_pitch = pitch * 0.5;
    const auto sin_yaw = std::sin(half_yaw);
    const auto cos_yaw = std::cos(half_yaw);
    const auto sin_pitch = std::sin(half_pitch);
    const auto cos_pitch = std::cos(half_pitch);

    return TrackedPose{
        {
            static_cast<float>(cos_yaw * sin_pitch),
            static_cast<float>(sin_yaw * cos_pitch),
            static_cast<float>(-sin_yaw * sin_pitch),
            static_cast<float>(cos_yaw * cos_pitch),
        },
        {
            static_cast<float>(position[0]),
            static_cast<float>(position[1]),
            static_cast<float>(position[2]),
        },
    };
}

std::optional<CameraPoseDelta> openxr_pose_to_left_handed_camera(
    const TrackedPose& pose,
    const float world_units_per_meter,
    const float eye_offset_m
) noexcept {
    if (!normalized_quaternion(pose.orientation_xyzw).has_value() ||
        !std::all_of(
            pose.position_xyz.begin(),
            pose.position_xyz.end(),
            [](const float value) { return std::isfinite(value); }
        ) ||
        !std::isfinite(world_units_per_meter) ||
        world_units_per_meter <= 0.0F || !std::isfinite(eye_offset_m)) {
        return std::nullopt;
    }
    return CameraPoseDelta{
        {
            -pose.orientation_xyzw[0],
            -pose.orientation_xyzw[1],
            pose.orientation_xyzw[2],
            pose.orientation_xyzw[3],
        },
        {
            pose.position_xyz[0],
            pose.position_xyz[1],
            -pose.position_xyz[2],
        },
        world_units_per_meter,
        eye_offset_m,
    };
}

Matrix4x4 multiply_matrix4x4(
    const Matrix4x4& left,
    const Matrix4x4& right
) noexcept {
    Matrix4x4 result{};
    for (std::size_t row{}; row < 4U; ++row) {
        for (std::size_t column{}; column < 4U; ++column) {
            double value{};
            for (std::size_t inner{}; inner < 4U; ++inner) {
                value += static_cast<double>(left[row * 4U + inner]) *
                    static_cast<double>(right[inner * 4U + column]);
            }
            result[row * 4U + column] = static_cast<float>(value);
        }
    }
    return result;
}

std::optional<Matrix4x4> invert_matrix4x4(
    const Matrix4x4& matrix
) noexcept {
    if (!finite_matrix(matrix)) {
        return std::nullopt;
    }

    std::array<std::array<double, 8>, 4> augmented{};
    for (std::size_t row{}; row < 4U; ++row) {
        for (std::size_t column{}; column < 4U; ++column) {
            augmented[row][column] = matrix[row * 4U + column];
        }
        augmented[row][row + 4U] = 1.0;
    }

    constexpr double minimum_pivot = 1.0e-10;
    for (std::size_t column{}; column < 4U; ++column) {
        auto pivot = column;
        for (auto row = column + 1U; row < 4U; ++row) {
            if (std::abs(augmented[row][column]) >
                std::abs(augmented[pivot][column])) {
                pivot = row;
            }
        }
        if (std::abs(augmented[pivot][column]) < minimum_pivot) {
            return std::nullopt;
        }
        if (pivot != column) {
            std::swap(augmented[pivot], augmented[column]);
        }

        const auto divisor = augmented[column][column];
        for (auto& value : augmented[column]) {
            value /= divisor;
        }
        for (std::size_t row{}; row < 4U; ++row) {
            if (row == column) {
                continue;
            }
            const auto factor = augmented[row][column];
            for (std::size_t entry{}; entry < 8U; ++entry) {
                augmented[row][entry] -=
                    factor * augmented[column][entry];
            }
        }
    }

    Matrix4x4 inverse{};
    for (std::size_t row{}; row < 4U; ++row) {
        for (std::size_t column{}; column < 4U; ++column) {
            const auto value = augmented[row][column + 4U];
            if (!std::isfinite(value)) {
                return std::nullopt;
            }
            inverse[row * 4U + column] = static_cast<float>(value);
        }
    }
    return inverse;
}

std::optional<Matrix4x4> make_row_vector_view_delta(
    const CameraPoseDelta& pose
) noexcept {
    const auto x = static_cast<double>(pose.orientation_xyzw[0]);
    const auto y = static_cast<double>(pose.orientation_xyzw[1]);
    const auto z = static_cast<double>(pose.orientation_xyzw[2]);
    const auto w = static_cast<double>(pose.orientation_xyzw[3]);
    const auto norm = x * x + y * y + z * z + w * w;
    if (!std::isfinite(norm) || norm < 1.0e-12 ||
        !std::isfinite(pose.world_units_per_meter) ||
        pose.world_units_per_meter <= 0.0F ||
        !std::all_of(
            pose.position_xyz.begin(),
            pose.position_xyz.end(),
            [](const float value) { return std::isfinite(value); }
        ) ||
        !std::isfinite(pose.eye_offset_m)) {
        return std::nullopt;
    }

    const auto reciprocal = 1.0 / std::sqrt(norm);
    const auto qx = x * reciprocal;
    const auto qy = y * reciprocal;
    const auto qz = z * reciprocal;
    const auto qw = w * reciprocal;
    Matrix4x4 result{
        static_cast<float>(1.0 - 2.0 * (qy * qy + qz * qz)),
        static_cast<float>(2.0 * (qx * qy - qz * qw)),
        static_cast<float>(2.0 * (qx * qz + qy * qw)),
        0.0F,
        static_cast<float>(2.0 * (qx * qy + qz * qw)),
        static_cast<float>(1.0 - 2.0 * (qx * qx + qz * qz)),
        static_cast<float>(2.0 * (qy * qz - qx * qw)),
        0.0F,
        static_cast<float>(2.0 * (qx * qz - qy * qw)),
        static_cast<float>(2.0 * (qy * qz + qx * qw)),
        static_cast<float>(1.0 - 2.0 * (qx * qx + qy * qy)),
        0.0F,
        0.0F,
        0.0F,
        0.0F,
        1.0F,
    };

    const std::array<double, 3> camera_position{
        static_cast<double>(pose.position_xyz[0]) *
            pose.world_units_per_meter,
        static_cast<double>(pose.position_xyz[1]) *
            pose.world_units_per_meter,
        static_cast<double>(pose.position_xyz[2]) *
            pose.world_units_per_meter,
    };
    for (std::size_t column{}; column < 3U; ++column) {
        double translated{};
        for (std::size_t inner{}; inner < 3U; ++inner) {
            translated += camera_position[inner] *
                result[inner * 4U + column];
        }
        result[12U + column] = static_cast<float>(-translated);
    }
    // The interocular offset is head-local. Applying it after the head
    // rotation keeps the stereo baseline attached to the viewer's right
    // vector instead of incorrectly pinning it to tracking-space X.
    result[12U] -= pose.eye_offset_m * pose.world_units_per_meter;
    return result;
}

std::optional<Matrix4x4> apply_row_vector_camera_delta(
    const Matrix4x4& world_view_projection,
    const Matrix4x4& game_projection,
    const Matrix4x4& view_delta,
    const Matrix4x4& eye_projection
) noexcept {
    if (!finite_matrix(world_view_projection) ||
        !finite_matrix(view_delta) || !finite_matrix(eye_projection)) {
        return std::nullopt;
    }
    const auto inverse_projection = invert_matrix4x4(game_projection);
    if (!inverse_projection.has_value()) {
        return std::nullopt;
    }
    return multiply_matrix4x4(
        multiply_matrix4x4(
            multiply_matrix4x4(
                world_view_projection,
                *inverse_projection
            ),
            view_delta
        ),
        eye_projection
    );
}

std::optional<Matrix4x4> adjust_row_vector_vertical_fov(
    const Matrix4x4& projection,
    const float offset_degrees
) noexcept {
    if (!finite_matrix(projection) || !std::isfinite(offset_degrees) ||
        std::abs(projection[0]) < 1.0e-6F ||
        std::abs(projection[5]) < 1.0e-6F) {
        return std::nullopt;
    }
    constexpr float radians_per_degree =
        3.14159265358979323846F / 180.0F;
    const auto current = 2.0F * std::atan(1.0F / std::abs(projection[5]));
    const auto adjusted = std::clamp(
        current + offset_degrees * radians_per_degree,
        10.0F * radians_per_degree,
        170.0F * radians_per_degree
    );
    const auto scale = std::tan(current * 0.5F) /
        std::tan(adjusted * 0.5F);
    if (!std::isfinite(scale) || scale <= 0.0F) {
        return std::nullopt;
    }
    auto result = projection;
    result[0] *= scale;
    result[5] *= scale;
    return result;
}

std::optional<Matrix4x4> adjust_row_vector_stereo_projection(
    const Matrix4x4& projection,
    const float eye_offset_m,
    const float convergence_m
) noexcept {
    if (!finite_matrix(projection) || !std::isfinite(eye_offset_m) ||
        !std::isfinite(convergence_m) || convergence_m < 0.0F) {
        return std::nullopt;
    }
    auto result = projection;
    if (convergence_m > 0.001F && std::abs(eye_offset_m) > 1.0e-6F) {
        result[8] += eye_offset_m * result[0] / convergence_m;
    }
    return result;
}

}  // namespace xrfb

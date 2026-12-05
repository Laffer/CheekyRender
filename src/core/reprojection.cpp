#include "xrfb/reprojection.hpp"

#include <algorithm>
#include <cmath>

namespace xrfb {

namespace {

[[nodiscard]] bool normalize(
    const QuaternionXyzw& input,
    QuaternionXyzw& output
) noexcept {
    auto length_squared = 0.0F;
    for (const auto component : input) {
        if (!std::isfinite(component)) {
            return false;
        }
        length_squared += component * component;
    }
    if (length_squared < 1.0e-8F) {
        return false;
    }
    const auto inverse_length = 1.0F / std::sqrt(length_squared);
    for (std::size_t index{}; index < input.size(); ++index) {
        output[index] = input[index] * inverse_length;
    }
    return true;
}

[[nodiscard]] QuaternionXyzw multiply(
    const QuaternionXyzw& left,
    const QuaternionXyzw& right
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

}  // namespace

bool observe_reprojection_pose(
    ReprojectionPoseHistory& history,
    const std::uint64_t generation,
    const QuaternionXyzw& orientation
) noexcept {
    QuaternionXyzw normalized{};
    if (generation == 0U || !normalize(orientation, normalized)) {
        return false;
    }
    if (history.latest_generation == 0U ||
        generation < history.latest_generation) {
        history = {};
        history.latest_generation = generation;
        history.latest_orientation = normalized;
        return true;
    }
    if (generation == history.latest_generation) {
        history.latest_orientation = normalized;
        return true;
    }
    history.previous_generation = history.latest_generation;
    history.previous_orientation = history.latest_orientation;
    history.latest_generation = generation;
    history.latest_orientation = normalized;
    return true;
}

QuaternionXyzw full_reprojection_render_orientation(
    const ReprojectionPoseHistory& history,
    const QuaternionXyzw& mid_orientation,
    bool& used_previous_generation
) noexcept {
    used_previous_generation = history.previous_generation != 0U;
    return used_previous_generation
        ? history.previous_orientation
        : mid_orientation;
}

bool rotation_reprojection_matrix(
    const QuaternionXyzw& render_orientation,
    const QuaternionXyzw& current_orientation,
    RotationMatrix3x3& current_to_render
) noexcept {
    QuaternionXyzw render{};
    QuaternionXyzw current{};
    if (!normalize(render_orientation, render) ||
        !normalize(current_orientation, current)) {
        return false;
    }
    const QuaternionXyzw inverse_render{
        -render[0],
        -render[1],
        -render[2],
        render[3],
    };
    QuaternionXyzw delta{};
    if (!normalize(multiply(inverse_render, current), delta)) {
        return false;
    }
    const auto x = delta[0];
    const auto y = delta[1];
    const auto z = delta[2];
    const auto w = delta[3];
    current_to_render = {
        1.0F - 2.0F * (y * y + z * z),
        2.0F * (x * y - z * w),
        2.0F * (x * z + y * w),
        2.0F * (x * y + z * w),
        1.0F - 2.0F * (x * x + z * z),
        2.0F * (y * z - x * w),
        2.0F * (x * z - y * w),
        2.0F * (y * z + x * w),
        1.0F - 2.0F * (x * x + y * y),
    };
    return true;
}

std::optional<TangentFov> standard_projection_source_fov(
    const std::array<TangentFov, 2>& eye_fovs,
    const float source_aspect
) noexcept {
    if (!std::isfinite(source_aspect) || source_aspect <= 0.0F) {
        return std::nullopt;
    }
    auto vertical_angle = 0.0F;
    for (const auto& fov : eye_fovs) {
        if (!std::all_of(fov.begin(), fov.end(), [](const float value) {
                return std::isfinite(value);
            }) || fov[1] - fov[0] <= 0.01F ||
            fov[2] - fov[3] <= 0.01F) {
            return std::nullopt;
        }
        vertical_angle += std::atan(fov[2]) - std::atan(fov[3]);
    }
    vertical_angle *= 0.5F;
    const auto vertical_half = std::tan(vertical_angle * 0.5F);
    const auto horizontal_half = vertical_half * source_aspect;
    if (horizontal_half <= 0.005F || vertical_half <= 0.005F) {
        return std::nullopt;
    }
    return TangentFov{
        -horizontal_half,
        horizontal_half,
        vertical_half,
        -vertical_half,
    };
}

std::optional<std::array<float, 2>> remap_projection_uv(
    const TangentFov& target_fov,
    const TangentFov& source_fov,
    const std::array<float, 2>& target_uv
) noexcept {
    const auto valid = [](const TangentFov& fov) {
        return std::all_of(fov.begin(), fov.end(), [](const float value) {
                   return std::isfinite(value);
               }) && fov[1] - fov[0] > 0.01F &&
            fov[2] - fov[3] > 0.01F;
    };
    if (!valid(target_fov) || !valid(source_fov) ||
        !std::isfinite(target_uv[0]) || !std::isfinite(target_uv[1])) {
        return std::nullopt;
    }
    const auto horizontal = target_fov[0] + target_uv[0] *
        (target_fov[1] - target_fov[0]);
    const auto vertical = target_fov[2] - target_uv[1] *
        (target_fov[2] - target_fov[3]);
    return std::array<float, 2>{
        (horizontal - source_fov[0]) /
            (source_fov[1] - source_fov[0]),
        (source_fov[2] - vertical) /
            (source_fov[2] - source_fov[3]),
    };
}

}  // namespace xrfb

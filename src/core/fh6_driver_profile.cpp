#include "xrfb/fh6_driver_profile.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace xrfb {

namespace {

constexpr Fh6DriverProfile profiles[]{
    {
        L"3.420.696.0",
        0x06857300U,
        {0x0684D3E0U, 0x0684D750U},
        0x0A7EE5BCU,
        0x310U,
        0x48U,
        0x540U,
        0x544U,
        0x548U,
        0x570U,
        0x76E0U,
        0x4E0U,
        0x644U,
        0x608U,
        0x18U,
        0x1CU,
        0x20U,
    },
    {
        L"3.430.771.0",
        0x064077C8U,
        {0x063FCAA8U, 0x063FCE18U},
        0x0AA04ADCU,
        0x310U,
        0x48U,
        0x540U,
        0x544U,
        0x548U,
        0x570U,
        0x76E0U,
        0x4E0U,
        0x644U,
        0x608U,
        0x18U,
        0x1CU,
        0x20U,
        0x006A78A0U,
        0x006784E8U,
        0x550U,
    },
    {
        L"3.403.798.0",
        0x063E4330U,
        {0x063D95E8U, 0x063D9958U},
        0x0A88EAD0U,
        0x310U,
        0x48U,
        0x540U,
        0x544U,
        0x548U,
        0x570U,
        0x76E0U,
        0x4E0U,
        0x644U,
        0x608U,
        0x18U,
        0x1CU,
        0x20U,
    },
    {
        L"6.403.798.0",
        0x063F63C0U,
        {0x063EB678U, 0x063EB9E8U},
        0x0A895300U,
        0x310U,
        0x48U,
        0x540U,
        0x544U,
        0x548U,
        0x570U,
        0x76E0U,
        0x4E0U,
        0x644U,
        0x608U,
        0x18U,
        0x1CU,
        0x20U,
    },
};

[[nodiscard]] bool finite_vector(
    const std::array<float, 3>& value
) noexcept {
    return std::all_of(
        value.begin(),
        value.end(),
        [](const float component) { return std::isfinite(component); }
    );
}

[[nodiscard]] bool safe_camera_position(
    const std::array<float, 3>& value
) noexcept {
    return std::all_of(
        value.begin(),
        value.end(),
        [](const float component) {
            return std::isfinite(component) &&
                std::abs(component) < 10000000.0F;
        }
    );
}

[[nodiscard]] float dot(
    const std::array<float, 3>& left,
    const std::array<float, 3>& right
) noexcept {
    return left[0] * right[0] + left[1] * right[1] +
        left[2] * right[2];
}

[[nodiscard]] std::array<float, 3> cross(
    const std::array<float, 3>& left,
    const std::array<float, 3>& right
) noexcept {
    return {
        left[1] * right[2] - left[2] * right[1],
        left[2] * right[0] - left[0] * right[2],
        left[0] * right[1] - left[1] * right[0],
    };
}

[[nodiscard]] std::optional<std::array<float, 3>> normalized(
    const std::array<float, 3>& value
) noexcept {
    if (!finite_vector(value)) {
        return std::nullopt;
    }
    const auto length_squared = dot(value, value);
    if (!std::isfinite(length_squared) || length_squared < 1.0e-8F) {
        return std::nullopt;
    }
    const auto reciprocal = 1.0F / std::sqrt(length_squared);
    return std::array<float, 3>{
        value[0] * reciprocal,
        value[1] * reciprocal,
        value[2] * reciprocal,
    };
}

[[nodiscard]] std::optional<std::array<float, 4>> normalized_quaternion(
    const std::array<float, 4>& value
) noexcept {
    double length_squared{};
    for (const auto component : value) {
        if (!std::isfinite(component)) {
            return std::nullopt;
        }
        length_squared += static_cast<double>(component) * component;
    }
    if (length_squared < 1.0e-12) {
        return std::nullopt;
    }
    const auto reciprocal = static_cast<float>(
        1.0 / std::sqrt(length_squared)
    );
    return std::array<float, 4>{
        value[0] * reciprocal,
        value[1] * reciprocal,
        value[2] * reciprocal,
        value[3] * reciprocal,
    };
}

[[nodiscard]] std::array<float, 3> rotate_vector(
    const std::array<float, 4>& quaternion,
    const std::array<float, 3>& vector
) noexcept {
    const std::array<float, 3> imaginary{
        quaternion[0], quaternion[1], quaternion[2],
    };
    const auto first_cross = cross(imaginary, vector);
    const std::array<float, 3> doubled{
        first_cross[0] * 2.0F,
        first_cross[1] * 2.0F,
        first_cross[2] * 2.0F,
    };
    const auto second_cross = cross(imaginary, doubled);
    return {
        vector[0] + quaternion[3] * doubled[0] + second_cross[0],
        vector[1] + quaternion[3] * doubled[1] + second_cross[1],
        vector[2] + quaternion[3] * doubled[2] + second_cross[2],
    };
}

[[nodiscard]] std::array<float, 3> basis_vector(
    const Fh6CameraBasis& basis,
    const std::array<float, 3>& local
) noexcept {
    return {
        basis.right[0] * local[0] + basis.up[0] * local[1] +
            basis.forward[0] * local[2],
        basis.right[1] * local[0] + basis.up[1] * local[1] +
            basis.forward[1] * local[2],
        basis.right[2] * local[0] + basis.up[2] * local[1] +
            basis.forward[2] * local[2],
    };
}

}  // namespace

GameState classify_fh6_presentation_state(
    const bool race_state_known,
    const bool race_active,
    const bool camera_fresh,
    const bool was_driving,
    const bool ever_driven,
    const bool recently_left_driver
) noexcept {
    if (!race_state_known) {
        return camera_fresh
            ? was_driving ? GameState::driving : GameState::menu
            : GameState::title;
    }
    if (race_active) {
        return camera_fresh ? GameState::driving : GameState::menu;
    }
    if (camera_fresh) {
        return GameState::menu;
    }
    if (!ever_driven) {
        return GameState::title;
    }
    return recently_left_driver ? GameState::loading : GameState::title;
}

std::optional<Fh6DriverProfile> fh6_driver_profile_for_package(
    const std::wstring_view package_full_name
) noexcept {
    for (const auto& profile : profiles) {
        const auto position = package_full_name.find(profile.package_version);
        const auto end = position == std::wstring_view::npos
            ? position
            : position + profile.package_version.size();
        const auto left_boundary = position == 0U ||
            (position != std::wstring_view::npos &&
             package_full_name[position - 1U] == L'_');
        const auto right_boundary = end == package_full_name.size() ||
            (end != std::wstring_view::npos &&
             package_full_name[end] == L'_');
        if (position != std::wstring_view::npos && left_boundary &&
            right_boundary) {
            return profile;
        }
    }
    return std::nullopt;
}

const Fh6DriverProfile& latest_fh6_driver_profile() noexcept {
    return profiles[0U];
}

std::optional<Fh6CameraBasis> make_fh6_camera_basis(
    const std::array<float, 3>& forward,
    const std::array<float, 3>& up
) noexcept {
    const auto normalized_forward = normalized(forward);
    const auto normalized_up = normalized(up);
    if (!normalized_forward.has_value() || !normalized_up.has_value()) {
        return std::nullopt;
    }
    const auto right = normalized(cross(*normalized_up, *normalized_forward));
    if (!right.has_value()) {
        return std::nullopt;
    }
    const auto corrected_up = normalized(cross(*normalized_forward, *right));
    if (!corrected_up.has_value()) {
        return std::nullopt;
    }
    return Fh6CameraBasis{*right, *corrected_up, *normalized_forward};
}

bool valid_fh6_follow_camera_producer(
    const std::array<double, 4>& world_position,
    const std::array<float, 3>& forward,
    const std::array<float, 3>& up
) noexcept {
    if (!std::all_of(
            world_position.begin(),
            world_position.end(),
            [](const double value) {
                return std::isfinite(value) && std::abs(value) < 10000000.0;
            }
        ) || !std::all_of(
            forward.begin(),
            forward.end(),
            [](const float value) {
                return std::isfinite(value) && std::abs(value) < 10000000.0F;
            }
        ) || !std::all_of(
            up.begin(),
            up.end(),
            [](const float value) {
                return std::isfinite(value) && std::abs(value) < 10000000.0F;
            }
        )) {
        return false;
    }
    // The producer supplies an up reference, not the final camera up axis.
    // Pitched chase cameras legitimately have a forward component along it;
    // require a usable basis, as the native camera construction does.
    return make_fh6_camera_basis(forward, up).has_value();
}

std::optional<std::array<float, 3>> transform_fh6_camera_position(
    const CameraPoseDelta& pose
) noexcept {
    if (!finite_vector(pose.position_xyz) ||
        !std::isfinite(pose.world_units_per_meter) ||
        pose.world_units_per_meter <= 0.0F ||
        !std::isfinite(pose.eye_offset_m)) {
        return std::nullopt;
    }
    const auto quaternion = normalized_quaternion(pose.orientation_xyzw);
    if (!quaternion.has_value()) {
        return std::nullopt;
    }
    const auto eye_position = rotate_vector(
        *quaternion, {pose.eye_offset_m, 0.0F, 0.0F}
    );
    std::array<float, 3> local{};
    for (std::size_t axis{}; axis < local.size(); ++axis) {
        local[axis] = (pose.position_xyz[axis] + eye_position[axis]) *
            pose.world_units_per_meter;
    }
    // These Driver fields are cockpit-local offsets, not world coordinates.
    // The tracked X/Y/Z values are added directly to them. Rotating
    // through the world-facing camera basis here turns a pure forward lean
    // into a diagonal movement whenever the car is not world-axis aligned.
    // Only the head-local eye offset rotates with the head; tracked head
    // translation is already expressed in the recentered tracking frame.
    return local;
}

std::optional<std::array<double, 3>>
translate_fh6_follow_world_position(
    const std::array<double, 3>& world_position,
    const Fh6CameraBasis& basis,
    const CameraPoseDelta& pose
) noexcept {
    if (!std::all_of(
            world_position.begin(),
            world_position.end(),
            [](const double value) { return std::isfinite(value); }
        )) {
        return std::nullopt;
    }
    const auto validated_basis = make_fh6_camera_basis(
        basis.forward,
        basis.up
    );
    const auto local_position = transform_fh6_camera_position(pose);
    if (!validated_basis.has_value() || !local_position.has_value()) {
        return std::nullopt;
    }
    std::array<double, 3> translated{};
    for (std::size_t axis{}; axis < translated.size(); ++axis) {
        translated[axis] = world_position[axis] +
            static_cast<double>(validated_basis->right[axis]) *
                (*local_position)[0U] +
            static_cast<double>(validated_basis->up[axis]) *
                (*local_position)[1U] +
            static_cast<double>(validated_basis->forward[axis]) *
                (*local_position)[2U];
    }
    if (!std::all_of(
            translated.begin(),
            translated.end(),
            [](const double value) { return std::isfinite(value); }
        )) {
        return std::nullopt;
    }
    return translated;
}

std::optional<Fh6CameraBasis> rotate_fh6_camera_basis(
    const Fh6CameraBasis& basis,
    const CameraPoseDelta& pose
) noexcept {
    const auto quaternion = normalized_quaternion(pose.orientation_xyzw);
    if (!quaternion.has_value()) {
        return std::nullopt;
    }
    const auto local_right = rotate_vector(*quaternion, {1.0F, 0.0F, 0.0F});
    const auto local_up = rotate_vector(*quaternion, {0.0F, 1.0F, 0.0F});
    const auto local_forward = rotate_vector(
        *quaternion,
        {0.0F, 0.0F, 1.0F}
    );
    return make_fh6_camera_basis(
        basis_vector(basis, local_forward),
        basis_vector(basis, local_up)
    );
}

std::optional<std::array<float, 16>> apply_fh6_follow_camera_pose(
    const std::array<float, 16>& world_to_view,
    const CameraPoseDelta& pose
) noexcept {
    if (!std::all_of(
            world_to_view.begin(),
            world_to_view.end(),
            [](const float value) { return std::isfinite(value); }
        ) || std::abs(world_to_view[3U]) > 0.05F ||
        std::abs(world_to_view[7U]) > 0.05F ||
        std::abs(world_to_view[11U]) > 0.05F ||
        std::abs(world_to_view[15U] - 1.0F) > 0.05F) {
        return std::nullopt;
    }

    const Fh6CameraBasis basis{
        {world_to_view[0U], world_to_view[1U], world_to_view[2U]},
        {world_to_view[4U], world_to_view[5U], world_to_view[6U]},
        {world_to_view[8U], world_to_view[9U], world_to_view[10U]},
    };
    if (std::abs(dot(basis.right, basis.right) - 1.0F) > 0.03F ||
        std::abs(dot(basis.up, basis.up) - 1.0F) > 0.03F ||
        std::abs(dot(basis.forward, basis.forward) - 1.0F) > 0.03F ||
        std::abs(dot(basis.right, basis.up)) > 0.03F ||
        std::abs(dot(basis.right, basis.forward)) > 0.03F ||
        std::abs(dot(basis.up, basis.forward)) > 0.03F) {
        return std::nullopt;
    }
    const auto validated_basis = make_fh6_camera_basis(basis.forward, basis.up);
    if (!validated_basis.has_value() ||
        dot(validated_basis->right, basis.right) < 0.97F) {
        return std::nullopt;
    }
    const auto view_delta = make_row_vector_view_delta(pose);
    if (!view_delta.has_value()) {
        return std::nullopt;
    }
    // Row-vector points enter the game's view space first, then the tracked
    // local view delta: p * Vgame * inverse(H). Post-multiplication keeps head
    // pitch/yaw/roll in camera-local axes instead of rotating around world axes.
    return multiply_matrix4x4(world_to_view, *view_delta);
}

std::optional<std::array<float, 3>> bind_fh6_camera_position(
    Fh6CameraPositionBinding& binding,
    const std::array<float, 3>& observed_position,
    const std::array<float, 3>& position_delta
) noexcept {
    if (!finite_vector(observed_position) || !finite_vector(position_delta)) {
        return std::nullopt;
    }

    if (!binding.active ||
        observed_position != binding.last_applied_position) {
        binding.base_position = observed_position;
    }
    for (std::size_t axis{}; axis < observed_position.size(); ++axis) {
        binding.last_applied_position[axis] =
            binding.base_position[axis] + position_delta[axis];
    }
    if (!safe_camera_position(binding.last_applied_position)) {
        binding = {};
        return std::nullopt;
    }
    binding.active = true;
    return binding.last_applied_position;
}

std::optional<std::array<float, 3>> release_fh6_camera_position(
    Fh6CameraPositionBinding& binding,
    const std::array<float, 3>& observed_position
) noexcept {
    if (!finite_vector(observed_position)) {
        binding = {};
        return std::nullopt;
    }
    const auto restore = binding.active &&
            observed_position == binding.last_applied_position
        ? std::optional<std::array<float, 3>>{binding.base_position}
        : std::nullopt;
    binding = {};
    return restore;
}

std::optional<Fh6CameraFov> bind_fh6_camera_fov(
    Fh6CameraFovBinding& binding,
    const Fh6CameraFov& observed,
    const float target_vertical_degrees
) noexcept {
    const auto valid = [](const Fh6CameraFov& value) {
        return std::isfinite(value.vertical_degrees) &&
            std::isfinite(value.minimum_degrees) &&
            std::isfinite(value.maximum_degrees) &&
            value.vertical_degrees > 1.0F && value.vertical_degrees < 179.0F &&
            value.minimum_degrees > -360.0F &&
            value.maximum_degrees < 360.0F;
    };
    if (!valid(observed) || !std::isfinite(target_vertical_degrees) ||
        target_vertical_degrees <= 1.0F ||
        target_vertical_degrees >= 179.0F) {
        return std::nullopt;
    }
    if (!binding.active ||
        observed.vertical_degrees != binding.last_applied.vertical_degrees ||
        observed.minimum_degrees != binding.last_applied.minimum_degrees ||
        observed.maximum_degrees != binding.last_applied.maximum_degrees) {
        binding.base = observed;
    }
    binding.last_applied = {
        target_vertical_degrees,
        std::min(binding.base.minimum_degrees, target_vertical_degrees - 10.0F),
        std::max(binding.base.maximum_degrees, target_vertical_degrees + 10.0F),
    };
    binding.active = true;
    return binding.last_applied;
}

std::optional<Fh6CameraFov> release_fh6_camera_fov(
    Fh6CameraFovBinding& binding,
    const Fh6CameraFov& observed
) noexcept {
    const auto restore = binding.active &&
            observed.vertical_degrees == binding.last_applied.vertical_degrees &&
            observed.minimum_degrees == binding.last_applied.minimum_degrees &&
            observed.maximum_degrees == binding.last_applied.maximum_degrees
        ? std::optional<Fh6CameraFov>{binding.base}
        : std::nullopt;
    binding = {};
    return restore;
}

}  // namespace xrfb

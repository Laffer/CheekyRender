#pragma once

#include "xrfb/camera_transform.hpp"
#include "xrfb/control_protocol.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace xrfb {

struct Fh6DriverProfile {
    std::wstring_view package_version;
    std::uintptr_t driver_vtable_rva{};
    std::array<std::uintptr_t, 2> follow_camera_vtable_rvas{};
    std::uintptr_t race_active_rva{};
    std::size_t follow_camera_transform_offset{};
    std::size_t inner_object_offset{};
    std::size_t position_x_offset{};
    std::size_t position_y_offset{};
    std::size_t position_z_offset{};
    std::size_t direction_offset{};
    std::size_t inner_direction_pointer_offset{};
    std::size_t inner_up_back_offset{};
    std::size_t camera_select_flag_offset{};
    std::size_t fov_object_pointer_offset{};
    std::size_t fov_degrees_offset{};
    std::size_t fov_min_offset{};
    std::size_t fov_max_offset{};
    std::uintptr_t driver_position_getter_rva{};
    std::uintptr_t driver_position_consumer_return_rva{};
    std::size_t driver_world_position_offset{};
};

struct Fh6CameraBasis {
    std::array<float, 3> right{};
    std::array<float, 3> up{};
    std::array<float, 3> forward{};
};

struct Fh6CameraPositionBinding {
    bool active{};
    std::array<float, 3> base_position{};
    std::array<float, 3> last_applied_position{};
};

struct Fh6CameraFov {
    float vertical_degrees{};
    float minimum_degrees{};
    float maximum_degrees{};
};

struct Fh6CameraFovBinding {
    bool active{};
    Fh6CameraFov base{};
    Fh6CameraFov last_applied{};
};

[[nodiscard]] std::optional<Fh6DriverProfile>
fh6_driver_profile_for_package(std::wstring_view package_full_name) noexcept;

[[nodiscard]] const Fh6DriverProfile& latest_fh6_driver_profile() noexcept;

// Immersive presentation is reserved for a race with a freshly updating
// supported camera callback. Race-active cutscenes, replays, and unsupported
// cameras remain flat-screen.
[[nodiscard]] GameState classify_fh6_presentation_state(
    bool race_state_known,
    bool race_active,
    bool camera_fresh,
    bool was_driving,
    bool ever_driven,
    bool recently_left_driver
) noexcept;

[[nodiscard]] std::optional<Fh6CameraBasis> make_fh6_camera_basis(
    const std::array<float, 3>& forward,
    const std::array<float, 3>& up
) noexcept;

[[nodiscard]] bool valid_fh6_follow_camera_producer(
    const std::array<double, 4>& world_position,
    const std::array<float, 3>& forward,
    const std::array<float, 3>& up
) noexcept;

[[nodiscard]] std::optional<std::array<float, 3>>
transform_fh6_camera_position(
    const CameraPoseDelta& pose
) noexcept;

// Applies a camera-local XR translation to the FollowCam controller's
// authoritative world position. Local +X/+Y/+Z map through the controller's
// right/up/forward basis; world scale is applied by the pose conversion.
[[nodiscard]] std::optional<std::array<double, 3>>
translate_fh6_follow_world_position(
    const std::array<double, 3>& world_position,
    const Fh6CameraBasis& basis,
    const CameraPoseDelta& pose
) noexcept;

[[nodiscard]] std::optional<Fh6CameraBasis> rotate_fh6_camera_basis(
    const Fh6CameraBasis& basis,
    const CameraPoseDelta& pose
) noexcept;

// Composes a local XR camera pose onto the affine world-to-view matrix produced
// by the FollowCam slot-12 callback. The inverse local pose is post-multiplied
// for FH6's row-vector convention so it stays in camera-local axes.
[[nodiscard]] std::optional<std::array<float, 16>>
apply_fh6_follow_camera_pose(
    const std::array<float, 16>& world_to_view,
    const CameraPoseDelta& pose
) noexcept;

// FH6 consumes the Driver position after the hooked update method returns.
// Keep the translated position live without accumulating the headset delta on
// every call. If the game changes the position itself, the new value becomes
// the baseline for the next pose.
[[nodiscard]] std::optional<std::array<float, 3>>
bind_fh6_camera_position(
    Fh6CameraPositionBinding& binding,
    const std::array<float, 3>& observed_position,
    const std::array<float, 3>& position_delta
) noexcept;

// Returns the baseline only while the currently observed fields still match
// the last values owned by the bridge. This prevents cleanup from overwriting
// a newer position supplied by the game.
[[nodiscard]] std::optional<std::array<float, 3>>
release_fh6_camera_position(
    Fh6CameraPositionBinding& binding,
    const std::array<float, 3>& observed_position
) noexcept;

// FH6 clamps the active vertical FOV through the limits stored beside it.
// Widen those limits to at least
// target +/- 10 degrees, while retaining the original values for cleanup.
[[nodiscard]] std::optional<Fh6CameraFov> bind_fh6_camera_fov(
    Fh6CameraFovBinding& binding,
    const Fh6CameraFov& observed,
    float target_vertical_degrees
) noexcept;

[[nodiscard]] std::optional<Fh6CameraFov> release_fh6_camera_fov(
    Fh6CameraFovBinding& binding,
    const Fh6CameraFov& observed
) noexcept;

}  // namespace xrfb

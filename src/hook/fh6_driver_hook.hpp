#pragma once

#include "xrfb/camera_transform.hpp"
#include "xrfb/control_protocol.hpp"
#include "xrfb/frame_transport_protocol.hpp"

#include <Windows.h>

namespace xrfb::fh6 {

// Keep the identity in the camera callback's stack frame alongside its pose.
// In particular, a nested camera update must not replace the outer view's
// identity while the engine constructs that view.
struct CameraPoseSource {
    FrameEye eye{FrameEye::mono};
    std::uint64_t render_id{};
    bool stereo{};
    std::uint64_t simulation_token_pointer{};
    std::uint32_t simulation_token_index{};
    bool simulation_token_valid{};
};

using PoseReader = bool (*)(
    CameraPoseDelta& pose,
    CameraPoseSource& source
) noexcept;
using VerticalFovReader = bool (*)(float& vertical_fov_degrees) noexcept;
using FarChaseFovOffsetReader = bool (*)(float& offset_degrees) noexcept;
using CameraMotionReader = bool (*)(Fh6CameraMotionStrength& strengths) noexcept;
using PoseAppliedObserver = void (*)(
    const CameraPoseDelta& pose,
    const CameraPoseSource& source
) noexcept;
using LogSink = void (*)(const char* message) noexcept;
using ProfileDiscoveryObserver = void (*)(
    Fh6ProfileDiscoveryState state,
    std::uint32_t progress,
    Fh6ProfileDiscoveryError error
) noexcept;

[[nodiscard]] bool start_driver_hook(
    HMODULE game_module,
    PoseReader pose_reader,
    VerticalFovReader fov_reader,
    FarChaseFovOffsetReader far_chase_fov_offset_reader,
    CameraMotionReader camera_motion_reader,
    PoseAppliedObserver pose_applied_observer,
    LogSink log_sink,
    ProfileDiscoveryObserver profile_discovery_observer,
    bool camera_writer_telemetry
) noexcept;

void stop_driver_hook() noexcept;

[[nodiscard]] std::uint64_t last_camera_update_milliseconds() noexcept;
[[nodiscard]] SupportedCameraKind active_camera_kind() noexcept;
[[nodiscard]] bool race_state_known() noexcept;
[[nodiscard]] bool race_active() noexcept;

}  // namespace xrfb::fh6

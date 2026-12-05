#pragma once

#include <cstdint>
#include <type_traits>

namespace xrfb {

// Optional, standalone host-to-launcher telemetry. The existing ControlBlockV1
// mapping and ABI do not change. Producer is the OpenXR host thread only.
inline constexpr wchar_t display_age_live_mapping_name[] =
    L"Local\\XRFrameBridge.DisplayAgeStatus.v1";
inline constexpr std::uint32_t display_age_live_magic = 0x45474144U; // DAGE
inline constexpr std::uint32_t display_age_live_version = 1U;

enum DisplayAgeLiveFlags : std::uint32_t {
    display_age_submitted = 1U << 0U,
    display_age_predicted_valid = 1U << 1U,
    display_age_capture_valid = 1U << 2U,
    display_age_camera_valid = 1U << 3U,
};

struct alignas(8) DisplayAgeLiveStatus {
    std::uint32_t magic{};
    std::uint32_t version{};
    std::uint32_t size{};
    // Even while stable; odd while the single host writer is updating.
    volatile std::int32_t sequence{};
    std::uint32_t host_pid{};
    std::uint32_t render_mode{};
    std::uint32_t flags{};
    std::uint32_t reserved{};
    std::uint64_t write_qpc{};
    std::uint64_t xr_tick{};
    std::uint64_t selected_frame_id{};
    // Microsecond intervals are 0 when unavailable; use flags for validity.
    std::uint32_t capture_to_predicted_display_us{};
    std::uint32_t camera_to_predicted_display_us{};
    std::uint32_t capture_to_xr_end_begin_us{};
    std::uint32_t camera_to_xr_end_begin_us{};
};
static_assert(std::is_standard_layout_v<DisplayAgeLiveStatus>);
static_assert(std::is_trivially_copyable_v<DisplayAgeLiveStatus>);
static_assert(sizeof(DisplayAgeLiveStatus) == 72);

}  // namespace xrfb

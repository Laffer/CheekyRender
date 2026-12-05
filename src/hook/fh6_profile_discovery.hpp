#pragma once

#include "xrfb/control_protocol.hpp"
#include "xrfb/fh6_discovered_profile.hpp"
#include "xrfb/fh6_driver_profile.hpp"

#include <Windows.h>

#include <optional>
#include <string_view>

namespace xrfb::fh6 {

using DiscoveryLogSink = void (*)(const char* message) noexcept;
using DiscoveryStatusSink = void (*)(
    Fh6ProfileDiscoveryState state,
    std::uint32_t progress,
    Fh6ProfileDiscoveryError error
) noexcept;

struct Fh6ProfileDiscoveryResult {
    std::optional<Fh6DiscoveredProfile> profile;
    Fh6ProfileDiscoveryError error{Fh6ProfileDiscoveryError::none};
};

[[nodiscard]] Fh6ProfileDiscoveryResult discover_fh6_profile(
    HMODULE game_module,
    std::wstring_view package_version,
    const Fh6DriverProfile& layout_template,
    HANDLE stop_event,
    DiscoveryLogSink log_sink,
    DiscoveryStatusSink status_sink
) noexcept;

[[nodiscard]] bool generated_fh6_profile_matches_image(
    HMODULE game_module,
    const Fh6DiscoveredProfile& profile,
    DiscoveryLogSink log_sink = nullptr
) noexcept;

[[nodiscard]] std::uint64_t fh6_module_image_size(HMODULE game_module) noexcept;

struct Fh6StereoLayout {
    std::uintptr_t getter_rva{};
    std::uintptr_t consumer_return_rva{};
    std::size_t world_position_offset{};
};

[[nodiscard]] std::optional<Fh6StereoLayout> discover_fh6_stereo_layout(
    HMODULE game_module, std::uintptr_t driver_vtable_rva
) noexcept;

}  // namespace xrfb::fh6

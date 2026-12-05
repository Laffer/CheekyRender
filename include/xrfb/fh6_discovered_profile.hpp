#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace xrfb {

struct Fh6DiscoveredProfile {
    std::wstring package_version;
    std::wstring template_version;
    std::uint64_t module_size{};
    std::uintptr_t driver_vtable_rva{};
    std::uintptr_t follow_vtable_rva{};
    std::uintptr_t follow2_vtable_rva{};
    std::uintptr_t race_active_rva{};
    std::uintptr_t driver_position_getter_rva{};
    std::uintptr_t driver_position_consumer_return_rva{};
    std::size_t driver_world_position_offset{};
};

[[nodiscard]] bool valid_fh6_discovered_profile(
    const Fh6DiscoveredProfile& profile
) noexcept;

[[nodiscard]] std::filesystem::path default_fh6_discovered_profile_path();

[[nodiscard]] std::optional<Fh6DiscoveredProfile>
load_fh6_discovered_profile(const std::filesystem::path& path);

void save_fh6_discovered_profile(
    const std::filesystem::path& path,
    const Fh6DiscoveredProfile& profile
);

}  // namespace xrfb

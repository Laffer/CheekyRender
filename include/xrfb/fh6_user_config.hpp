#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

namespace xrfb {

[[nodiscard]] std::filesystem::path default_fh6_user_config_path();

[[nodiscard]] std::vector<std::filesystem::path>
existing_fh6_user_config_paths();

void set_fh6_render_resolution(
    const std::filesystem::path& path,
    std::uint32_t width,
    std::uint32_t height
);

}  // namespace xrfb

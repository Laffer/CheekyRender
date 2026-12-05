#pragma once

#include <array>
#include <cstdint>

namespace xrfb {

[[nodiscard]] bool is_hdr10_color_space(
    std::uint32_t dxgi_color_space
) noexcept;

[[nodiscard]] float pq_to_nits(float encoded) noexcept;

[[nodiscard]] std::array<float, 3> rec2020_to_rec709(
    const std::array<float, 3>& linear_rec2020
) noexcept;

[[nodiscard]] std::array<float, 3> tone_map_hdr10_to_sdr(
    const std::array<float, 3>& encoded_rec2020
) noexcept;

}  // namespace xrfb

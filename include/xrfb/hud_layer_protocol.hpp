#pragma once

#include <cstdint>
#include <string>
#include <type_traits>

namespace xrfb {

// Separate HUD image from the game proxy to the OpenXR host. The proxy draws
// into a small ring of shared textures and publishes the newest finished one.
// Textures allow simultaneous access, so no state or ownership handshake is
// needed: the ring is long enough that a slot is not redrawn while in use.
inline constexpr std::uint32_t hud_layer_magic = 0x44554858U;  // "XHUD"
inline constexpr std::uint32_t hud_layer_slot_count = 4U;
inline constexpr std::uint32_t hud_layer_maximum_width = 2304U;
// The host falls back to the HUD inside the scene once updates stop.
inline constexpr std::uint64_t hud_layer_stale_ms = 500U;

struct alignas(64) HudLayerBlock {
    std::uint32_t magic{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t reserved{};
    std::uint64_t generation{};      // textures and fence; 0 while unavailable
    std::uint64_t latest{};          // fence value << 8 | slot
    std::uint64_t published_tick_ms{};
};
static_assert(std::is_standard_layout_v<HudLayerBlock>);
static_assert(sizeof(HudLayerBlock) == 64);

[[nodiscard]] inline std::wstring hud_layer_name(
    const wchar_t* const kind, const std::uint32_t producer_pid,
    const std::uint32_t swapchain_id, const std::uint64_t generation = 0U,
    const std::uint32_t slot = 0U
) {
    return L"Local\\XRFrameBridge.Hud." + std::wstring{kind} + L"." +
        std::to_wstring(producer_pid) + L"." + std::to_wstring(swapchain_id) +
        L"." + std::to_wstring(generation) + L"." + std::to_wstring(slot);
}

}  // namespace xrfb

#pragma once

#include <Windows.h>
#include <d3d12.h>

#include <cstdint>

// Captures the game's image before its fixed HUD, and extracts that HUD into
// its own transparent image.
//
// FH6 draws into the swap chain buffer in this order:
//   1. the finished scene, one full-screen triangle that leaves alpha at 0
//   2. UI attached to the world: gamertags and pins
//   3. the fixed HUD, laid out on a plane at a constant distance
// Steps 2 and 3 share a command list that is recorded on another thread, usually
// before step 1, and executed after it. The UI uses premultiplied blending that accumulates alpha. Capturing right
// before step 3 leaves tags and pins in the scene. All of this is recognized
// from the D3D12 calls, so it depends on no game address.
namespace xrfb::hud_layer {

using LogSink = void (*)(const char*) noexcept;

// Command-list hooks (recording threads).
[[nodiscard]] bool observing() noexcept;
void on_render_targets(ID3D12GraphicsCommandList* list, UINT count, ID3D12Resource* target) noexcept;
// CPU address of constants the GPU reads at this address, or null.
using ResolveConstants = const void* (*)(D3D12_GPU_VIRTUAL_ADDRESS) noexcept;
void on_constants(ID3D12GraphicsCommandList* list, UINT parameter, D3D12_GPU_VIRTUAL_ADDRESS address) noexcept;
void before_draw(ID3D12GraphicsCommandList* list, ResolveConstants resolve) noexcept;
void after_draw(ID3D12GraphicsCommandList* list, UINT vertices, UINT instances) noexcept;

// Present thread. Returns the scene without HUD in PRESENT (COMMON) state, ready
// to be used in place of the swap chain buffer, or null when it is unavailable
// for this frame. Also publishes the HUD image for the host.
[[nodiscard]] ID3D12Resource* present(
    ID3D12CommandQueue* queue, UINT buffer_index, ID3D12Resource* buffer,
    bool requested, std::uint32_t swapchain_id, LogSink log) noexcept;
// End of this buffer's frame, whether or not its scene was used.
void finish_frame(UINT buffer_index) noexcept;
// The swap chain buffers are about to be released or replaced.
void forget_buffers() noexcept;

}  // namespace xrfb::hud_layer

#pragma once
#include "fh6_view_history.hpp"
#include <d3d12.h>
#include <wrl/client.h>

namespace xrfb::fh6::packed_motion {
struct Capture {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    D3D12_RESOURCE_STATES state{};
    view_history::GuideOwnership owner{};
};
void start(dlss::LogSink) noexcept;
[[nodiscard]] bool active() noexcept;
[[nodiscard]] bool restart_required() noexcept;
void stop() noexcept;
// Retry discovery/persistence only; never install hooks after startup.
void retry_discovery(dlss::LogSink) noexcept;
// Records only the native packed guide's transitions, on the command list
// used by the game. Unknown/split states are ineligible for copying.
// The central D3D12 hook owner forwards the native call and notifies us.
void enable_barrier_observation() noexcept;
void on_barriers(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*) noexcept;
bool capture(ID3D12GraphicsCommandList*, view_history::GuideOwnership, Capture&) noexcept;
#if XRFB_NATIVE_HISTORY_TRACE
void* installed_velocity_hook() noexcept;
#endif
} // namespace xrfb::fh6::packed_motion

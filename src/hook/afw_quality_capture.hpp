#pragma once
#include "afw_bridge.hpp"
#include "afw_runtime_abi.hpp"
#include "fh6_view_history.hpp"

namespace xrfb::afw::quality_capture {
// Presentation/input calls hold the AFW mutex. Pre-DLSS color is copied on its existing input
// list; private guides/output are copied on the presentation list. No new
// waits or descriptor changes. Native upload-interface hooks separately report
// native/selected packets into a bounded CPU queue during the same hotkey session.
// Ctrl+Shift+F10, with the game focused, starts one bounded eight-second capture.
void record_input(ID3D12GraphicsCommandList*, const Input&, ID3D12Fence*,
                  std::uint64_t ready_value) noexcept;
void record(ID3D12GraphicsCommandList*, ID3D12Resource* native,
            const abi::Texture& reconstructed, ID3D12Resource* depth,
            ID3D12Resource* motion, const Input&, const abi::Camera&,
            bool clear, std::uint32_t requested_options,
            std::uint32_t effective_options, const ControlBlockV1&,
            ID3D12Fence*, dlss::LogSink) noexcept;
void submitted(std::uint64_t fence_value) noexcept;
void drain() noexcept;
void pause() noexcept;
[[nodiscard]] bool recording_packets() noexcept;
// Called by engine workers; no file I/O, waits, GPU work, or ownership inference.
void world_packet(std::uintptr_t payload, std::uint32_t instance, std::uint32_t count,
                  std::uintptr_t caller_rva, const fh6::view_history::GuideOwnership&,
                  std::uint32_t selection, bool instanced, bool submitted, bool stable,
                  const unsigned char* native, const unsigned char* selected) noexcept;
}

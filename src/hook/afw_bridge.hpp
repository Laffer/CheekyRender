#pragma once

#include "dlss_nr_interop.hpp"
#include "xrfb/control_protocol.hpp"

#include <d3d12.h>
#include <array>
#include <wrl/client.h>

namespace xrfb::afw {

// Uncropped Streamline guides retain their exact frame/camera ownership and
// native motion interval. Copies precede reuse of the game's temporal buffers.
struct Input {
    dlss::FrameTokenIdentity token{};
    std::uint64_t render_id{};
    std::uint64_t camera_sequence{}, history_generation{};
    std::uint32_t eye{}; // 0=left, 1=right
    ID3D12Resource* depth{};
    ID3D12Resource* motion{};
    // Optional native packed X/Y/depth-motion guide. Independent of the
    // public Normal N->N-2 motion input; unavailable ownership/state is null.
    Microsoft::WRL::ComPtr<ID3D12Resource> packed_motion;
    D3D12_RESOURCE_STATES packed_motion_state{};
    D3D12_RESOURCE_STATES depth_state{};
    D3D12_RESOURCE_STATES motion_state{};
    D3D12_BOX depth_region{};
    D3D12_BOX motion_region{};
    std::array<float, 16> view_to_clip{}; // Streamline row-vector convention
    // Exact head/eye view delta applied to this token's native camera. Never
    // substitute the latest tracking pose when compensating old cockpit data.
    std::array<float, 16> head_view{};
    bool head_view_valid{};
    std::array<float, 3> position{}, right{}, up{}, forward{};
    std::array<float, 2> motion_scale{}; // Streamline normalized UV units
    std::array<float, 2> jitter{}; // Native pixel jitter, retained for diagnostics
    bool camera_motion_included{};
    bool same_eye_motion{};
    bool depth_inverted{};
    bool reset{};
    // Diagnostic-only source color, captured before the native DLSS evaluation.
    ID3D12Resource* color{};
    D3D12_RESOURCE_STATES color_state{};
    D3D12_BOX color_region{};
    std::array<float, 16> clip_to_previous{};
    float invalid_motion{};
    bool motion_jittered{}, motion_dilated{};
};

void configure(dlss::LogSink log, dlss::ControlSource control) noexcept;
void capture_inputs(ID3D12GraphicsCommandList* commands, const Input& input) noexcept;
void notify_submission(ID3D12CommandQueue* queue, UINT count,
                       ID3D12CommandList* const* commands) noexcept;

// Records AFW and copies finished eyes into any non-null shared targets.
// Null targets advance native history without publishing a transport pair.
// The caller closes/submits commands, then calls finish_submission. False
// leaves the pair unpublished.
[[nodiscard]] bool warp(
    ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* commands,
    ID3D12Resource* backbuffer, const std::array<ID3D12Resource*, 2>& targets,
    dlss::FrameTokenIdentity token, std::uint64_t render_id, std::uint32_t eye,
    std::uint64_t camera_sequence,
    const ControlBlockV1& settings
) noexcept;
void finish_submission(ID3D12CommandQueue* queue) noexcept;
void invalidate_history() noexcept;
// Missing exact-frame guides retain the host's last complete AFW pair.
bool inputs_available(dlss::FrameTokenIdentity, std::uint64_t render_id,
                      std::uint32_t eye, std::uint64_t camera_sequence) noexcept;

} // namespace xrfb::afw

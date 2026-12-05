#pragma once

#include "afw_bridge.hpp"
#include "xrfb/frame_transport_protocol.hpp"

namespace xrfb::afr_fg {

struct Input {
    afw::Input guides{};
    std::array<float, 16> clip_to_previous{};
    float camera_near{}, camera_far{}, invalid_motion{};
    bool motion_jittered{}, motion_dilated{};
};

// Returns true only when the guide-conversion dispatch was actually recorded.
// Optional timestamp is placed AFTER guide dispatch and restoration barriers.
bool capture(ID3D12GraphicsCommandList*, const Input&,
             ID3D12QueryHeap* timestamp_heap = nullptr, UINT timestamp_index = 0U) noexcept;
void notify_submission(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*) noexcept;
// Release private captures only after both their capture and copy retire.
void retire_completed() noexcept;

// Private normalized guides are consumed directly by in-game FG. The lease
// protects capture resources until the FG command submission retires.
struct GuideWaitTiming {
    // These measurements characterize an enqueued GPU-side Queue::Wait;
    // they do NOT claim to measure its GPU stall duration.
    std::uint64_t signal_submit_qpc{}, wait_request_qpc{}, wait_return_qpc{};
    std::uint64_t ready_value{}, completed_at_wait{};
    bool same_queue{}, fence_pending{}, fence_invalid{};
    unsigned producer_queue_type{}, consumer_queue_type{};
};
struct GuideLease {
    Microsoft::WRL::ComPtr<ID3D12Resource> depth, motion;
    Microsoft::WRL::ComPtr<ID3D12Fence> ready_fence;
    GuideWaitTiming wait_timing{};
    FrameDlssGuide metadata{};
    std::size_t index{4U};
};
bool acquire(ID3D12CommandQueue*, dlss::FrameTokenIdentity,
             std::uint64_t render, std::uint64_t camera_sequence,
             std::uint32_t eye, GuideLease&) noexcept;
void finish(GuideLease&, ID3D12Fence*, std::uint64_t) noexcept;
void cancel(GuideLease&) noexcept;

} // namespace xrfb::afr_fg

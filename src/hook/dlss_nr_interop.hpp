#pragma once

#include <Windows.h>

#include <array>
#include <cstddef>
#include <cstdint>

struct ID3D12CommandList;
struct ID3D12CommandQueue;

namespace xrfb {
struct ControlBlockV1;
}

namespace xrfb::dlss {

using LogSink = void (*)(const char* message) noexcept;
using TraceSink = void (*)(const char* data, std::size_t bytes) noexcept;
using ControlSource = ControlBlockV1* (*)() noexcept;
[[nodiscard]] bool native_shadow_temporal_bypass() noexcept;
[[nodiscard]] bool native_shadow_same_eye_history() noexcept;

struct LocalVideoMemorySnapshot {
    std::uint64_t dedicated_capacity_bytes{};
    std::uint64_t budget_bytes{};
    std::uint64_t current_usage_bytes{};
    std::uint64_t current_reservation_bytes{};
    std::uint64_t available_for_reservation_bytes{};
};

using LocalVideoMemorySource = bool (*)(
    LUID adapter_luid,
    LocalVideoMemorySnapshot& snapshot
) noexcept;

// Install the main executable's GetProcAddress interception as early as
// possible. The implementation only substitutes named NVIDIA NGX/Streamline
// entry points and leaves every other lookup untouched.
[[nodiscard]] bool install_early_loader_interception() noexcept;

// Starts the lightweight module watcher that extends the same interception to
// Streamline modules loaded after the DXGI proxy.
[[nodiscard]] bool start_nr_interop(
    LogSink log_sink,
    TraceSink trace_sink,
    ControlSource control_source,
    LocalVideoMemorySource local_video_memory_source
) noexcept;

void stop_nr_interop() noexcept;

[[nodiscard]] bool frame_correlation_active() noexcept;

struct FrameTokenIdentity {
    std::uint64_t pointer{};
    std::uint32_t index{};
    bool valid{};
};

// Required rendering state: thread-local Streamline marker scopes.
// Simulation and Present can belong to different frames at the same instant.
// These scopes must remain active even when diagnostic tracing is disabled.
[[nodiscard]] FrameTokenIdentity current_simulation_frame_token() noexcept;
[[nodiscard]] FrameTokenIdentity current_present_frame_token() noexcept;

// stage: 0=callback entry, 1=pose selected, 2=callback exit.
void note_camera_update(
    std::uint32_t stage, std::uint64_t invocation,
    const void* camera, const void* context, const void* caller,
    std::uint32_t camera_kind, std::uint32_t eye, std::uint64_t render_id,
    bool applied, const float* position_xyz, float eye_offset_m
) noexcept;

// Before submission, order isolated DLSS motion history across game queues.
void prepare_command_list_submission(
    ID3D12CommandQueue* queue,
    UINT command_list_count,
    ID3D12CommandList* const* command_lists
) noexcept;

// After submission, retire recorded GPU timings and AFW/DLSS guide buffers.
void notify_submitted_command_lists(
    ID3D12CommandQueue* queue,
    UINT command_list_count,
    ID3D12CommandList* const* command_lists,
    std::uint64_t submission_id
) noexcept;

// Publishes camera ownership required by DLSS temporal history, regardless of
// diagnostic settings. Also enqueues an observation when tracing is enabled.
// Do not put this call behind a telemetry guard.
void publish_camera_identity(
    bool driver_source,
    std::uint32_t view,
    std::uint64_t render_id,
    std::uint64_t camera_sequence,
    std::uint64_t refresh_qpc,
    std::uint32_t transformed_bindings,
    std::uint32_t flags,
    FrameTokenIdentity simulation_token = {},
    const std::array<float, 16>* applied_head_view = nullptr
) noexcept;

// Diagnostic observations only: fixed-size records are enqueued when tracing
// is enabled and drained asynchronously by the interop worker.
void note_frame_capture(
    std::uint64_t swapchain_id,
    std::uint64_t capture_frame_id,
    std::uint32_t backbuffer_index,
    const void* backbuffer_resource,
    std::uint32_t view,
    std::uint64_t render_id,
    std::uint64_t camera_sequence,
    std::uint32_t flags
) noexcept;

void note_present(
    bool entering,
    std::uint64_t swapchain_id,
    std::uint64_t present_count,
    std::uint32_t backbuffer_index,
    std::uint32_t sync_interval,
    std::uint32_t present_flags,
    long result
) noexcept;

}  // namespace xrfb::dlss

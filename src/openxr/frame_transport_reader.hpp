#pragma once

#include "xrfb/frame_transport_protocol.hpp"

#include <Windows.h>

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <mutex>
#include <thread>
#include <memory>
#include <deque>
#include <condition_variable>
#include <atomic>

namespace xrfb::openxr_host {

struct TransportTimingRow {
    std::uint64_t generation{}, frame{}, pair{}, snapshot_qpc{}, producer_heartbeat_qpc{};
    std::uint64_t producer_done_at_first_observation{}, producer_ready_observed_qpc{};
    std::uint64_t action_qpc{}, copy_submit_qpc{}, gpu_begin_qpc{}, gpu_end_qpc{};
    std::uint64_t fence{}, fence_observed_qpc{}, ack_before_qpc{}, ack_after_qpc{}, ack_prefix{};
    std::uint32_t slot{}, eye{}, disposition{}; // 0 queued, 1 copied, 2 obsolete, 3 ignored, 4 retired
    bool latest_in_snapshot{};
};

// One row per OpenXR iteration in AFR DLSS-FG. The producer's pair ID is
// distinct from the host's monotonically increasing cache revision.
struct HostFgPhaseRow {
    std::uint64_t generation{}, xr_tick{}, wait_return_qpc{};
    std::uint64_t snapshot_qpc{}, initial_available_pair{}, initial_published_qpc{};
    std::uint64_t initial_latest_capture_qpc{}, initial_latest_slot_pair{};
    std::uint64_t commit_snapshot_qpc{}, commit_available_pair{}, commit_published_qpc{};
    std::uint64_t selected_qpc{}, selected_producer_pair{}, selected_cache_revision{};
    std::uint64_t selected_left_frame{}, selected_right_frame{};
    std::uint64_t selected_left_capture_qpc{}, selected_right_capture_qpc{};
    std::uint64_t selected_published_qpc{};
    std::uint64_t render_return_qpc{}, end_frame_begin_qpc{}, end_frame_return_qpc{};
    std::uint64_t predicted_display_time{}; // OpenXR XrTime, NOT QPC.
    std::uint64_t delay_begin_qpc{}, delay_end_qpc{}, early_token_release_qpc{};
    std::uint64_t end_token_release_qpc{};
    std::uint32_t configured_host_delay_ms{}; // Now maximum adaptive wait (legacy CSV field).
    std::uint64_t adaptive_baseline_pair{}, adaptive_arrived_pair{};
    std::uint64_t adaptive_baseline_snapshot_qpc{}, adaptive_baseline_published_qpc{};
    std::uint64_t adaptive_wait_begin_qpc{}, adaptive_wait_end_qpc{};
    // 0=off; 1=new pair observed before blocking; 2=new pair observed after
    // at least one wait; 3=timeout/safety cutoff; 4=invalid baseline snapshot;
    // 5=transport generation changed.
    std::uint32_t adaptive_wait_result{}, adaptive_wakeups{};
    std::uint32_t submitted{}, stereo{}, newest_pair_missed{}, producer_pair_reused{};
    // Display-age instrumentation, all driving modes. Camera refresh is a
    // hook-side CAMERA IDENTITY timestamp, not confirmed simulation-world time.
    std::uint32_t render_mode{}, frame_should_render{}, xr_time_conversion_valid{};
    std::uint64_t predicted_display_qpc{}, predicted_period_xrtime{};
    std::uint64_t selected_left_camera_refresh_qpc{}, selected_right_camera_refresh_qpc{};
    std::uint64_t projection_submit_qpc{}, projection_fence_value{};
    std::uint64_t release_swapchain_qpc{};

};

struct ProjectionFenceTimingRow {
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    std::uint64_t completion{}, xr_tick{}, predicted_display_qpc{};
    std::uint64_t projection_submit_qpc{}, source_capture_qpc{}, source_camera_qpc{};
    std::uint32_t render_mode{};
};

struct TransportFrameTiming {
    TransportTimingRow row;
    Microsoft::WRL::ComPtr<ID3D12Fence> completion_fence;
    const std::uint64_t* gpu_ticks{};
    std::uint64_t gpu_frequency{}, calibration_gpu{}, calibration_cpu{};
};

[[nodiscard]] inline std::uint64_t transport_qpc() noexcept {
    LARGE_INTEGER value{}; QueryPerformanceCounter(&value);
    return static_cast<std::uint64_t>(value.QuadPart);
}

class FrameTransportReader {
public:
    FrameTransportReader(
        std::uint32_t producer_pid,
        std::uint32_t swapchain_id,
        std::chrono::milliseconds timeout
    );
    ~FrameTransportReader();

    FrameTransportReader(const FrameTransportReader&) = delete;
    FrameTransportReader& operator=(const FrameTransportReader&) = delete;

    [[nodiscard]] bool producer_exited() const noexcept;

    [[nodiscard]] FrameTransportBlockV1 wait_for_ready_frame(
        std::chrono::milliseconds timeout
    ) const;

    [[nodiscard]] bool try_snapshot(
        FrameTransportBlockV1& snapshot
    ) const noexcept;

    // Push receiver wakes immediately after a producer publication (without
    // waiting for xrWaitFrame). It retains only the latest metadata snapshot.
    // It does NOT own source textures; revalidate directly before GPU copies.
    [[nodiscard]] bool try_push_snapshot(FrameTransportBlockV1& snapshot,
        std::uint64_t& observed_qpc) const noexcept;
    // Observe receiver notifications without consuming the producer's auto-reset
    // event. The OpenXR thread waits on this condition variable; the receiver
    // remains the only thread that consumes the named producer event.
    [[nodiscard]] std::uint64_t push_revision() const noexcept;
    [[nodiscard]] bool wait_for_push_update(
        std::uint64_t& revision,
        std::chrono::steady_clock::time_point deadline) noexcept;
    [[nodiscard]] bool push_receiver_active() const noexcept {
        return push_receiver_active_.load(std::memory_order_acquire);
    }

    void acknowledge(std::uint64_t frame_id) noexcept;
    void retire_generation(std::uint64_t generation) noexcept;
    [[nodiscard]] std::shared_ptr<TransportFrameTiming> trace_frame(
        const FrameTransportBlockV1& frame, std::uint32_t slot, std::uint64_t snapshot_qpc,
        std::uint64_t producer_done, std::uint64_t producer_observed_qpc) noexcept;
    void trace_copy(const std::shared_ptr<TransportFrameTiming>& trace, std::uint64_t submitted_qpc,
        ID3D12Fence* fence, std::uint64_t completion, const std::uint64_t* gpu_ticks,
        std::uint64_t frequency, std::uint64_t calibration_gpu, std::uint64_t calibration_cpu) noexcept;
    void trace_discard(const std::shared_ptr<TransportFrameTiming>& trace,
        ID3D12Fence* fence, std::uint64_t completion, bool obsolete) noexcept;
    // Called before a timestamp context is reused/unmapped, as well as on ACK.
    void capture_gpu_completion(const std::shared_ptr<TransportFrameTiming>& trace) noexcept;
    void retire_gpu_timing(const std::shared_ptr<TransportFrameTiming>& trace) noexcept;
    void trace_fg_phase(const HostFgPhaseRow& row) noexcept;
    // Non-blocking enqueue; a separate worker observes the GPU fence event.
    void trace_projection_completion(ProjectionFenceTimingRow row) noexcept;

    // The XR loop retains its polling fallback; this releases completed FG
    // copy prefixes without waiting for another xrWaitFrame/Present cycle.
    [[nodiscard]] bool acknowledge_after(ID3D12Fence* fence,
        std::uint64_t completion, std::uint64_t frame_id) noexcept;

private:
    struct ProcessHandleCloser {
        void operator()(void* handle) const noexcept { CloseHandle(handle); }
    };
    // Retain the process object so PID reuse cannot attach us to another game.
    std::unique_ptr<void, ProcessHandleCloser> producer_process_;
    void push_receiver_worker() noexcept;
    void stop_push_receiver() noexcept;
    mutable std::mutex push_snapshot_mutex_;
    FrameTransportBlockV1 push_snapshot_{};
    std::uint64_t push_observed_qpc_{};
    std::uint64_t push_heartbeat_{};
    std::uint64_t push_revision_{};
    mutable std::condition_variable push_changed_;
    HANDLE push_stop_{}, push_ready_{};
    std::thread push_thread_;
    std::atomic<bool> push_receiver_active_{};
    void capture_gpu_completion_locked(TransportFrameTiming& trace) noexcept;
    void start_timing_log(std::uint32_t producer_pid) noexcept;
    void timing_log_worker(std::wstring base_path) noexcept;
    void projection_completion_worker(std::wstring csv_path) noexcept;
    void queue_timing_row(const TransportTimingRow& row) noexcept;
    std::mutex trace_mutex_, timing_log_mutex_;
    std::deque<std::shared_ptr<TransportFrameTiming>> traces_;
    std::deque<TransportTimingRow> timing_rows_;
    std::deque<HostFgPhaseRow> phase_rows_;
    std::mutex projection_mutex_;
    std::condition_variable projection_changed_;
    std::deque<ProjectionFenceTimingRow> projection_pending_;
    std::thread projection_thread_;
    HANDLE projection_stop_event_{};
    bool projection_stop_{};
    std::condition_variable timing_log_wake_;
    std::thread timing_log_thread_;
    std::atomic<bool> timing_log_enabled_{};
    std::atomic<std::uint64_t> timing_log_dropped_{};
    std::atomic<std::uint64_t> phase_log_dropped_{};
    bool timing_log_stop_{};
    void acknowledgement_worker() noexcept;
    void stop_acknowledgement_worker() noexcept;
    struct PendingAcknowledgement {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        std::uint64_t completion{}, frame_id{};
    };
    std::mutex acknowledgement_mutex_;
    std::thread acknowledgement_thread_;
    HANDLE acknowledgement_stop_{}, acknowledgement_wake_{}, acknowledgement_complete_{};
    std::array<PendingAcknowledgement, frame_transport_slot_capacity * 2U> acknowledgements_{};
    std::size_t acknowledgement_count_{};
    bool acknowledgement_disabled_{};
    HANDLE mapping_{};
    FrameTransportBlockV1* block_{};
};

[[nodiscard]] std::uint32_t wait_for_process_id(
    const std::wstring& executable_name,
    std::chrono::milliseconds timeout
);

}  // namespace xrfb::openxr_host

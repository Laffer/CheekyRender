#include "frame_transport_reader.hpp"
#include "xrfb/runtime_settings.hpp"

#include <TlHelp32.h>
#include <algorithm>
#include <utility>

#include <stdexcept>
#include <iostream>
#include <thread>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>

namespace xrfb::openxr_host {

namespace {

[[nodiscard]] std::uint32_t find_process_id(
    const std::wstring& executable_name
) noexcept {
    const auto snapshot = CreateToolhelp32Snapshot(
        TH32CS_SNAPPROCESS,
        0
    );
    if (snapshot == INVALID_HANDLE_VALUE) {
        return 0U;
    }

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    std::uint32_t result{};
    if (Process32FirstW(snapshot, &entry) != FALSE) {
        do {
            if (_wcsicmp(
                    entry.szExeFile,
                    executable_name.c_str()
                ) == 0) {
                result = entry.th32ProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry) != FALSE);
    }
    CloseHandle(snapshot);
    return result;
}

}  // namespace

FrameTransportReader::FrameTransportReader(
    const std::uint32_t producer_pid,
    const std::uint32_t swapchain_id,
    const std::chrono::milliseconds timeout
) : producer_process_(OpenProcess(SYNCHRONIZE, FALSE, producer_pid)) {
    if (!producer_process_) {
        throw std::runtime_error("unable to monitor the FH6 process (Windows error " +
            std::to_string(GetLastError()) + ")");
    }
    (void)performance_diagnostics_enabled(); // Latch before waiting for the game.
    const auto name = frame_transport_mapping_name(
        producer_pid,
        swapchain_id
    );
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    do {
        if (producer_exited()) {
            throw std::runtime_error("FH6 exited before its frame transport was ready");
        }
        mapping_ = OpenFileMappingW(
            FILE_MAP_ALL_ACCESS,
            FALSE,
            name.c_str()
        );
        if (mapping_ != nullptr) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    } while (std::chrono::steady_clock::now() < deadline);

    if (mapping_ == nullptr) {
        throw std::runtime_error(
            "timed out waiting for the FH6 frame transport"
        );
    }

    block_ = static_cast<FrameTransportBlockV1*>(
        MapViewOfFile(
            mapping_,
            FILE_MAP_ALL_ACCESS,
            0,
            0,
            0 // Map the entire producer mapping, including legacy blocks.
        )
    );
    if (block_ == nullptr) {
        CloseHandle(mapping_);
        mapping_ = nullptr;
        throw std::runtime_error("MapViewOfFile failed");
    }
    // The producer creates this named event. CreateEventW also supports a
    // startup race where the consumer attaches before producer publication.
    push_ready_ = CreateEventW(nullptr, FALSE, FALSE,
        frame_transport_ready_event_name(producer_pid, swapchain_id).c_str());
    push_stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (push_ready_ && push_stop_) {
        try {
            push_thread_ = std::thread{[this] { push_receiver_worker(); }};
            push_receiver_active_.store(true, std::memory_order_release);
        } catch (...) {
            std::cerr << "Transport push receiver unavailable: thread creation failed; polling retained\n";
        }
    } else {
        std::cerr << "Transport push receiver unavailable: event creation failed; polling retained\n";
    }
    if (performance_diagnostics_enabled()) start_timing_log(producer_pid);
}

FrameTransportReader::~FrameTransportReader() {
    stop_push_receiver();
    // The compositor destroys/drains its renderer before the mapped reader.
    // Stop the worker before unmapping the shared acknowledgement field.
    stop_acknowledgement_worker();
    {
        std::lock_guard lock{projection_mutex_}; projection_stop_ = true;
    }
    projection_changed_.notify_all();
    if (projection_stop_event_) SetEvent(projection_stop_event_);
    if (projection_thread_.joinable()) projection_thread_.join();
    if (projection_stop_event_) CloseHandle(projection_stop_event_);
    {
        std::lock_guard lock{trace_mutex_};
        for (const auto& trace : traces_) {
            capture_gpu_completion_locked(*trace);
            trace->row.disposition = 4U; queue_timing_row(trace->row);
        }
        traces_.clear();
    }
    {
        std::lock_guard lock{timing_log_mutex_}; timing_log_stop_ = true;
    }
    timing_log_wake_.notify_one();
    if (timing_log_thread_.joinable()) timing_log_thread_.join();
    if (block_ != nullptr) {
        UnmapViewOfFile(block_);
    }
    if (mapping_ != nullptr) {
        CloseHandle(mapping_);
    }
}

bool FrameTransportReader::producer_exited() const noexcept {
    return WaitForSingleObject(producer_process_.get(), 0U) == WAIT_OBJECT_0;
}

FrameTransportBlockV1 FrameTransportReader::wait_for_ready_frame(
    const std::chrono::milliseconds timeout
) const {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    do {
        if (producer_exited()) {
            throw std::runtime_error("FH6 exited before its first captured frame");
        }
        FrameTransportBlockV1 snapshot{};
        if (try_snapshot(snapshot) &&
            snapshot.state == static_cast<std::uint32_t>(
                FrameTransportState::ready
            ) &&
            snapshot.produced_frame_id != 0U) {
            return snapshot;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    } while (std::chrono::steady_clock::now() < deadline);

    throw std::runtime_error(
        "timed out waiting for the first captured FH6 frame"
    );
}

bool FrameTransportReader::try_snapshot(
    FrameTransportBlockV1& snapshot
) const noexcept {
    return block_ != nullptr &&
        try_read_frame_transport_snapshot(*block_, snapshot);
}

bool FrameTransportReader::try_push_snapshot(
    FrameTransportBlockV1& snapshot, std::uint64_t& observed_qpc
) const noexcept {
    if (!push_receiver_active()) return false;
    std::lock_guard lock{push_snapshot_mutex_};
    if (!push_observed_qpc_) return false;
    snapshot = push_snapshot_;
    observed_qpc = push_observed_qpc_;
    return true;
}

std::uint64_t FrameTransportReader::push_revision() const noexcept {
    std::lock_guard lock{push_snapshot_mutex_};
    return push_revision_;
}

bool FrameTransportReader::wait_for_push_update(
    std::uint64_t& revision,
    const std::chrono::steady_clock::time_point deadline) noexcept {
    std::unique_lock lock{push_snapshot_mutex_};
    // Periodic bounded fallback handles coalesced/missing producer events or
    // a temporarily unavailable receiver. This is NOT a busy-spin.
    const auto next_check = (std::min)(deadline,
        std::chrono::steady_clock::now() + std::chrono::milliseconds{1});
    push_changed_.wait_until(lock, next_check, [&] {
        return push_revision_ != revision;
    });
    const bool changed = push_revision_ != revision;
    revision = push_revision_;
    return changed;
}

void FrameTransportReader::push_receiver_worker() noexcept {
    SetThreadDescription(GetCurrentThread(), L"CheekyRender FG push receiver");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    const HANDLE events[] = {push_stop_, push_ready_};
    // Snapshot once on startup. Notifications coalesce by design: when a
    // consumer falls behind it receives the latest valid metadata, not a FIFO.
    for (bool first = true;; first = false) {
        if (!first && WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) break;
        if (WaitForSingleObject(push_stop_, 0) == WAIT_OBJECT_0) break;
        FrameTransportBlockV1 next{};
        if (!try_snapshot(next)) continue;
        const auto observed = transport_qpc();
        bool changed{};
        {
            std::lock_guard lock{push_snapshot_mutex_};
            if (next.resource_generation != push_snapshot_.resource_generation ||
                next.produced_frame_id != push_snapshot_.produced_frame_id ||
                next.producer_heartbeat != push_heartbeat_ ||
                next.state != push_snapshot_.state) {
                push_heartbeat_ = next.producer_heartbeat;
                push_observed_qpc_ = observed;
                push_snapshot_ = next;
                ++push_revision_;
                changed = true;
            }
        }
        if (changed) push_changed_.notify_all();
    }
}

void FrameTransportReader::stop_push_receiver() noexcept {
    if (push_stop_) SetEvent(push_stop_);
    if (push_thread_.joinable()) push_thread_.join();
    push_receiver_active_.store(false, std::memory_order_release);
    push_changed_.notify_all();
    if (push_ready_) { CloseHandle(push_ready_); push_ready_ = nullptr; }
    if (push_stop_) { CloseHandle(push_stop_); push_stop_ = nullptr; }
}

void FrameTransportReader::retire_generation(std::uint64_t generation) noexcept {
    {
        std::lock_guard lock{trace_mutex_};
        for (auto it = traces_.begin(); it != traces_.end();) {
            const auto& trace = *it;
            if (trace->row.generation > generation) { ++it; continue; }
            capture_gpu_completion_locked(*trace);
            trace->row.disposition = 4U; queue_timing_row(trace->row);
            it = traces_.erase(it);
        }
    }
    if (block_ != nullptr) acknowledge_retired_resource_generation(*block_, generation);
}

void FrameTransportReader::acknowledge(const std::uint64_t frame_id) noexcept {
    if (!block_) return;
    std::lock_guard lock{trace_mutex_};
    for (const auto& trace : traces_) if (trace->row.frame <= frame_id)
        capture_gpu_completion_locked(*trace);
    const auto before = transport_qpc();
    acknowledge_consumed_frame(*block_, frame_id);
    const auto after = transport_qpc();
    const auto prefix = consumed_frame_id(*block_);
    for (auto it = traces_.begin(); it != traces_.end();) {
        const auto& trace = *it;
        if (trace->row.frame > prefix) { ++it; continue; }
        trace->row.ack_before_qpc = before; trace->row.ack_after_qpc = after;
        trace->row.ack_prefix = prefix;
        queue_timing_row(trace->row);
        it = traces_.erase(it);
    }
}

std::shared_ptr<TransportFrameTiming> FrameTransportReader::trace_frame(
    const FrameTransportBlockV1& frame, std::uint32_t slot, std::uint64_t snapshot_qpc,
    std::uint64_t producer_done, std::uint64_t producer_observed_qpc) noexcept {
    if (!timing_log_enabled_ || slot >= frame.slot_count ||
        !frame.slot_frame_ids[slot] || frame.slot_frame_ids[slot] <= frame.consumed_frame_id) return {};
    try {
        std::lock_guard lock{trace_mutex_};
        if (block_ && frame.slot_frame_ids[slot] <= consumed_frame_id(*block_)) return {};
        const auto ready = producer_done != UINT64_MAX && producer_done >= frame.slot_frame_ids[slot];
        for (const auto& trace : traces_) if (trace->row.generation == frame.resource_generation &&
            trace->row.frame == frame.slot_frame_ids[slot]) {
            if (ready && !trace->row.producer_ready_observed_qpc)
                trace->row.producer_ready_observed_qpc = producer_observed_qpc;
            return trace;
        }
        if (traces_.size() >= 128U) { ++timing_log_dropped_; return {}; }
        auto trace = std::make_shared<TransportFrameTiming>();
        trace->row.generation = frame.resource_generation;
        trace->row.frame = frame.slot_frame_ids[slot]; trace->row.pair = frame.slot_pair_ids[slot];
        trace->row.slot = slot; trace->row.eye = frame.slot_eyes[slot];
        trace->row.snapshot_qpc = snapshot_qpc;
        trace->row.producer_done_at_first_observation = producer_done;
        if (ready) trace->row.producer_ready_observed_qpc = producer_observed_qpc;
        trace->row.producer_heartbeat_qpc = frame.producer_heartbeat;
        trace->row.latest_in_snapshot = trace->row.frame == frame.produced_frame_id;
        traces_.push_back(trace); return trace;
    } catch (...) { ++timing_log_dropped_; return {}; }
}

void FrameTransportReader::trace_copy(const std::shared_ptr<TransportFrameTiming>& trace,
    std::uint64_t submitted_qpc, ID3D12Fence* fence, std::uint64_t completion,
    const std::uint64_t* gpu_ticks, std::uint64_t frequency,
    std::uint64_t calibration_gpu, std::uint64_t calibration_cpu) noexcept {
    if (!trace) return;
    std::lock_guard lock{trace_mutex_};
    trace->row.disposition = 1U; trace->row.action_qpc = submitted_qpc;
    trace->row.copy_submit_qpc = submitted_qpc; trace->row.fence = completion;
    trace->completion_fence = fence; trace->gpu_ticks = gpu_ticks;
    trace->gpu_frequency = frequency; trace->calibration_gpu = calibration_gpu;
    trace->calibration_cpu = calibration_cpu;
}

void FrameTransportReader::trace_discard(const std::shared_ptr<TransportFrameTiming>& trace,
    ID3D12Fence* fence, std::uint64_t completion, bool obsolete) noexcept {
    if (!trace) return;
    std::lock_guard lock{trace_mutex_};
    trace->row.disposition = obsolete ? 2U : 3U;
    trace->row.action_qpc = transport_qpc(); trace->row.fence = completion;
    trace->completion_fence = fence;
}

void FrameTransportReader::capture_gpu_completion_locked(TransportFrameTiming& trace) noexcept {
    if (!trace.completion_fence || trace.row.fence_observed_qpc) return;
    const auto completed = trace.completion_fence->GetCompletedValue();
    if (completed == UINT64_MAX || completed < trace.row.fence) return;
    trace.row.fence_observed_qpc = transport_qpc();
    if (trace.gpu_ticks && trace.gpu_frequency && trace.calibration_cpu) {
        LARGE_INTEGER cpu_frequency{}; QueryPerformanceFrequency(&cpu_frequency);
        const auto calibrated = [&](std::uint64_t tick) {
            const auto cpu = static_cast<long double>(trace.calibration_cpu) +
                (static_cast<long double>(tick) - trace.calibration_gpu) * cpu_frequency.QuadPart /
                trace.gpu_frequency;
            return cpu > 0 && cpu < static_cast<long double>(UINT64_MAX)
                ? static_cast<std::uint64_t>(cpu) : 0ULL;
        };
        trace.row.gpu_begin_qpc = calibrated(trace.gpu_ticks[0]);
        trace.row.gpu_end_qpc = calibrated(trace.gpu_ticks[1]);
    }
    // The renderer captures this before the command context can reuse the
    // query/readback indices, and before the mapped resource is unmapped.
    trace.gpu_ticks = nullptr;
}

void FrameTransportReader::capture_gpu_completion(
    const std::shared_ptr<TransportFrameTiming>& trace) noexcept {
    if (!trace) return;
    std::lock_guard lock{trace_mutex_}; capture_gpu_completion_locked(*trace);
}

void FrameTransportReader::retire_gpu_timing(
    const std::shared_ptr<TransportFrameTiming>& trace) noexcept {
    if (!trace) return;
    std::lock_guard lock{trace_mutex_};
    capture_gpu_completion_locked(*trace);
    // On teardown/device failure the fence may never retire. Invalidate the
    // mapped pointer even then, before the renderer unmaps the readback buffer.
    trace->gpu_ticks = nullptr;
}

void FrameTransportReader::start_timing_log(std::uint32_t producer_pid) noexcept {
    try {
        wchar_t local[32768]{};
        const auto count = GetEnvironmentVariableW(L"LOCALAPPDATA", local, static_cast<DWORD>(std::size(local)));
        if (!count || count >= std::size(local)) return;
        const auto directory = std::filesystem::path{local} / L"CheekyRender" / L"Logs";
        std::filesystem::create_directories(directory);
        auto base = directory / (L"host-transport-" + std::to_wstring(producer_pid) + L"-" +
            std::to_wstring(GetCurrentProcessId()));
        timing_log_enabled_ = true;
        timing_log_thread_ = std::thread{[this, path = base.wstring()] { timing_log_worker(path); }};
        projection_stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (projection_stop_event_) {
            try {
                projection_thread_ = std::thread{[this, path = base.wstring() + L"-projection-fences.csv"] {
                    projection_completion_worker(path);
                }};
            } catch (...) {
                CloseHandle(projection_stop_event_); projection_stop_event_ = nullptr;
            }
        }
        std::cout << "All-mode OpenXR display age CSV: " << base.string()
            << "-phase.csv (async, one row per OpenXR iteration; QPC ticks)\n";
        std::cout << "Transport timing CSV: " << base.string()
            << "-{0,1}.csv (bounded asynchronous log; QPC timestamps)\n" << std::flush;
    } catch (...) {
        timing_log_enabled_ = false;
        std::cerr << "Transport timing CSV unavailable; rendering continues\n" << std::flush;
    }
}

void FrameTransportReader::queue_timing_row(const TransportTimingRow& row) noexcept {
    if (!timing_log_enabled_) return;
    try {
        std::lock_guard lock{timing_log_mutex_};
        if (timing_rows_.size() >= 8192U) { ++timing_log_dropped_; return; }
        timing_rows_.push_back(row);
        if (timing_rows_.size() >= 64U) timing_log_wake_.notify_one();
    } catch (...) { ++timing_log_dropped_; }
}

void FrameTransportReader::trace_projection_completion(ProjectionFenceTimingRow row) noexcept {
    if (!timing_log_enabled_ || !projection_thread_.joinable() || !row.fence ||
        row.completion == 0U) return;
    try {
        std::lock_guard lock{projection_mutex_};
        if (projection_stop_ || projection_pending_.size() >= 2048U) return;
        projection_pending_.push_back(std::move(row));
        projection_changed_.notify_one();
    } catch (...) {}
}

void FrameTransportReader::projection_completion_worker(std::wstring csv_path) noexcept {
    SetThreadDescription(GetCurrentThread(), L"CheekyRender OpenXR GPU fence timing");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const HANDLE completed_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!completed_event) return;
    try {
        std::ofstream output(std::filesystem::path{csv_path}, std::ios::out | std::ios::trunc);
        LARGE_INTEGER frequency{}; QueryPerformanceFrequency(&frequency);
        output << "qpc_frequency,xr_tick,render_mode,projection_fence_value,projection_submit_qpc,"
                  "gpu_fence_observed_qpc,predicted_display_qpc,source_capture_qpc,source_camera_refresh_qpc,"
                  "projection_submit_to_fence_observed_ms,predicted_display_to_fence_observed_ms,"
                  "capture_to_fence_observed_ms,camera_refresh_to_fence_observed_ms,status\n";
        output << std::fixed << std::setprecision(4);
        for (;;) {
            ProjectionFenceTimingRow r{};
            {
                std::unique_lock lock{projection_mutex_};
                projection_changed_.wait(lock, [&] { return projection_stop_ || !projection_pending_.empty(); });
                if (projection_stop_) break;
                r = std::move(projection_pending_.front());
                projection_pending_.pop_front();
            }
            const auto observed = r.fence->GetCompletedValue();
            const auto status = observed == UINT64_MAX ? 1U :
                (observed >= r.completion ? 0U :
                    (SUCCEEDED(r.fence->SetEventOnCompletion(r.completion, completed_event)) ? 0U : 1U));
            bool stopped{};
            if (!status) {
                const HANDLE events[]{projection_stop_event_, completed_event};
                // Confirm the actual fence value: an event can be observed
                // late, or be left signaled by a previous fence request.
                while (r.fence->GetCompletedValue() < r.completion) {
                    if (WaitForMultipleObjects(2, events, FALSE, INFINITE)
                            != WAIT_OBJECT_0 + 1U) {
                        stopped = true;
                        break;
                    }
                }
            }
            if (stopped) break;
            const auto qpc = status ? 0U : transport_qpc();
            const auto ms = [&](std::uint64_t older) {
                return older && qpc && qpc >= older && frequency.QuadPart > 0
                    ? static_cast<double>(qpc - older) * 1000.0 / frequency.QuadPart : -1.0;
            };
            output << frequency.QuadPart << ',' << r.xr_tick << ',' << r.render_mode << ','
                << r.completion << ',' << r.projection_submit_qpc << ',' << qpc << ','
                << r.predicted_display_qpc << ',' << r.source_capture_qpc << ','
                << r.source_camera_qpc << ',' << ms(r.projection_submit_qpc) << ','
                << (r.predicted_display_qpc && qpc ?
                    static_cast<double>(static_cast<std::int64_t>(qpc) - static_cast<std::int64_t>(r.predicted_display_qpc))
                        * 1000.0 / frequency.QuadPart : -1.0)
                << ',' << ms(r.source_capture_qpc) << ',' << ms(r.source_camera_qpc)
                << ',' << status << '\n';
            output.flush();
        }
    } catch (...) {
        std::cerr << "Projection fence timing CSV stopped; rendering continues\n" << std::flush;
    }
    CloseHandle(completed_event);
}

void FrameTransportReader::trace_fg_phase(const HostFgPhaseRow& row) noexcept {
    if (!timing_log_enabled_) return;
    try {
        std::lock_guard lock{timing_log_mutex_};
        if (phase_rows_.size() >= 8192U) { ++phase_log_dropped_; return; }
        phase_rows_.push_back(row);
        if (phase_rows_.size() >= 64U) timing_log_wake_.notify_one();
    } catch (...) { ++phase_log_dropped_; }
}

void FrameTransportReader::timing_log_worker(std::wstring base_path) noexcept {
    SetThreadDescription(GetCurrentThread(), L"CheekyRender transport timing log");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    try {
        LARGE_INTEGER frequency{}; QueryPerformanceFrequency(&frequency);
        const auto ms = [&](std::uint64_t from, std::uint64_t to) {
            return from && to >= from ? static_cast<double>(to - from) * 1000.0 / frequency.QuadPart : -1.0;
        };
        std::ofstream phase_output(std::filesystem::path{base_path + L"-phase.csv"},
            std::ios::out | std::ios::trunc);
        if (!phase_output) throw std::runtime_error("cannot open FG phase CSV");
        phase_output << "qpc_frequency,generation,xr_tick,wait_return_qpc,snapshot_qpc,"
            "initial_available_pair,initial_published_qpc,initial_latest_capture_qpc,"
            "initial_latest_slot_pair,commit_snapshot_qpc,commit_available_pair,"
            "commit_published_qpc,selected_qpc,selected_producer_pair,"
            "selected_cache_revision,selected_left_frame,selected_right_frame,"
            "selected_left_capture_qpc,selected_right_capture_qpc,"
            "selected_published_qpc,render_return_qpc,end_frame_begin_qpc,"
            "end_frame_return_qpc,predicted_display_xrtime,submitted,stereo,"
            "newest_pair_missed,producer_pair_reused,dropped_rows,"
            "configured_host_delay_ms,delay_begin_qpc,delay_end_qpc,"
            "early_token_release_qpc,end_token_release_qpc,"
            "adaptive_baseline_pair,adaptive_arrived_pair,adaptive_wait_begin_qpc,"
            "adaptive_wait_end_qpc,adaptive_wait_result,adaptive_wakeups,"
            "adaptive_baseline_snapshot_qpc,adaptive_baseline_published_qpc,"
            "render_mode,frame_should_render,xr_time_conversion_valid,predicted_display_qpc,"
            "predicted_display_period_xrtime,selected_left_camera_refresh_qpc,"
            "selected_right_camera_refresh_qpc,projection_submit_qpc,projection_fence_value,"
            "release_swapchain_qpc,capture_age_at_predicted_display_ms,"
            "camera_refresh_age_at_predicted_display_ms,"
            "capture_age_at_xr_end_frame_ms,camera_refresh_age_at_xr_end_frame_ms\n";
        std::ofstream output;
        std::uint64_t row_count{}, segment{};
        const auto open_segment = [&] {
            if (output.is_open()) output.close();
            output.open(std::filesystem::path{base_path + L"-" + std::to_wstring(segment % 2U) + L".csv"},
                std::ios::out | std::ios::trunc);
            if (!output) throw std::runtime_error("cannot open transport timing CSV");
            output << "segment,qpc_frequency,generation,frame,pair,slot,eye,disposition,first_snapshot_qpc,"
                "snapshot_producer_heartbeat_qpc,latest_in_snapshot,producer_done_at_first_observation,producer_ready_observed_qpc,action_qpc,copy_submit_qpc,"
                "gpu_copy_begin_qpc,gpu_copy_end_qpc,host_fence,fence_observed_qpc,ack_before_qpc,ack_after_qpc,"
                "ack_prefix,snapshot_to_action_ms,producer_ready_to_action_ms,copy_submit_to_gpu_begin_ms,gpu_copy_ms,copy_submit_to_fence_observed_ms,"
                "gpu_end_to_fence_observed_ms,fence_observed_to_ack_ms,total_snapshot_to_ack_ms,dropped_rows\n";
            output << std::fixed << std::setprecision(4);
        };
        open_segment();
        for (;;) {
            std::deque<TransportTimingRow> batch;
            std::deque<HostFgPhaseRow> phase_batch;
            bool stop{};
            {
                std::unique_lock lock{timing_log_mutex_};
                timing_log_wake_.wait_for(lock, std::chrono::seconds{1}, [&] {
                    return timing_log_stop_ || timing_rows_.size() >= 64U || phase_rows_.size() >= 64U;
                });
                batch.swap(timing_rows_); phase_batch.swap(phase_rows_); stop = timing_log_stop_;
            }
            for (const auto& r : batch) {
                if (row_count == 100000U) { ++segment; row_count = 0U; open_segment(); }
                const char* disposition[] = {"queued", "copied", "obsolete", "ignored", "retired"};
                output << segment << ',' << frequency.QuadPart << ',' << r.generation << ',' << r.frame << ','
                    << r.pair << ',' << r.slot << ',' << r.eye << ',' << disposition[(std::min)(r.disposition, 4U)]
                    << ',' << r.snapshot_qpc << ',' << r.producer_heartbeat_qpc << ',' << r.latest_in_snapshot
                    << ',' << r.producer_done_at_first_observation << ',' << r.producer_ready_observed_qpc
                    << ',' << r.action_qpc << ',' << r.copy_submit_qpc << ',' << r.gpu_begin_qpc << ','
                    << r.gpu_end_qpc << ',' << r.fence << ',' << r.fence_observed_qpc << ',' << r.ack_before_qpc
                    << ',' << r.ack_after_qpc << ',' << r.ack_prefix << ','
                    << ms(r.snapshot_qpc, r.copy_submit_qpc ? r.copy_submit_qpc : r.action_qpc) << ','
                    << ms(r.producer_ready_observed_qpc, r.copy_submit_qpc ? r.copy_submit_qpc : r.action_qpc) << ','
                    << ms(r.copy_submit_qpc, r.gpu_begin_qpc) << ',' << ms(r.gpu_begin_qpc, r.gpu_end_qpc) << ','
                    << ms(r.copy_submit_qpc, r.fence_observed_qpc) << ',' << ms(r.gpu_end_qpc, r.fence_observed_qpc)
                    << ',' << ms(r.fence_observed_qpc, r.ack_before_qpc) << ',' << ms(r.snapshot_qpc, r.ack_after_qpc)
                    << ',' << timing_log_dropped_.load() << '\n';
                ++row_count;
            }
            for (const auto& r : phase_batch) {
                phase_output << frequency.QuadPart << ',' << r.generation << ',' << r.xr_tick
                    << ',' << r.wait_return_qpc << ',' << r.snapshot_qpc
                    << ',' << r.initial_available_pair << ',' << r.initial_published_qpc
                    << ',' << r.initial_latest_capture_qpc << ',' << r.initial_latest_slot_pair
                    << ',' << r.commit_snapshot_qpc << ',' << r.commit_available_pair
                    << ',' << r.commit_published_qpc << ',' << r.selected_qpc
                    << ',' << r.selected_producer_pair << ',' << r.selected_cache_revision
                    << ',' << r.selected_left_frame << ',' << r.selected_right_frame
                    << ',' << r.selected_left_capture_qpc << ',' << r.selected_right_capture_qpc
                    << ',' << r.selected_published_qpc << ',' << r.render_return_qpc
                    << ',' << r.end_frame_begin_qpc << ',' << r.end_frame_return_qpc
                    << ',' << r.predicted_display_time << ',' << r.submitted
                    << ',' << r.stereo << ',' << r.newest_pair_missed
                    << ',' << r.producer_pair_reused << ',' << phase_log_dropped_.load()
                    << ',' << r.configured_host_delay_ms << ',' << r.delay_begin_qpc
                    << ',' << r.delay_end_qpc << ',' << r.early_token_release_qpc
                    << ',' << r.end_token_release_qpc
                    << ',' << r.adaptive_baseline_pair << ',' << r.adaptive_arrived_pair
                    << ',' << r.adaptive_wait_begin_qpc << ',' << r.adaptive_wait_end_qpc
                    << ',' << r.adaptive_wait_result << ',' << r.adaptive_wakeups
                    << ',' << r.adaptive_baseline_snapshot_qpc
                    << ',' << r.adaptive_baseline_published_qpc
                    << ',' << r.render_mode << ',' << r.frame_should_render
                    << ',' << r.xr_time_conversion_valid << ',' << r.predicted_display_qpc
                    << ',' << r.predicted_period_xrtime
                    << ',' << r.selected_left_camera_refresh_qpc
                    << ',' << r.selected_right_camera_refresh_qpc
                    << ',' << r.projection_submit_qpc << ',' << r.projection_fence_value
                    << ',' << r.release_swapchain_qpc;
                const auto oldest_capture = r.selected_left_capture_qpc && r.selected_right_capture_qpc
                    ? (std::min)(r.selected_left_capture_qpc, r.selected_right_capture_qpc) : 0U;
                const auto oldest_camera = r.selected_left_camera_refresh_qpc && r.selected_right_camera_refresh_qpc
                    ? (std::min)(r.selected_left_camera_refresh_qpc, r.selected_right_camera_refresh_qpc) : 0U;
                phase_output << ',' << ms(oldest_capture, r.predicted_display_qpc)
                    << ',' << ms(oldest_camera, r.predicted_display_qpc)
                    << ',' << ms(oldest_capture, r.end_frame_begin_qpc)
                    << ',' << ms(oldest_camera, r.end_frame_begin_qpc) << '\n';
            }
            phase_output.flush();
            if (!phase_output) throw std::runtime_error("FG phase CSV write failed");
            // Buffer individual rows; flushing is confined to this I/O thread.
            output.flush();
            if (!output) throw std::runtime_error("transport timing CSV write failed");
            if (stop) break;
        }
    } catch (...) {
        timing_log_enabled_ = false;
        std::cerr << "Transport timing CSV stopped; rendering continues\n" << std::flush;
    }
}

bool FrameTransportReader::acknowledge_after(ID3D12Fence* fence,
    const std::uint64_t completion, const std::uint64_t frame_id) noexcept {
    if (!block_ || !fence || !frame_id) return false;
    std::lock_guard lock{acknowledgement_mutex_};
    if (acknowledgement_disabled_) return false;
    if (!acknowledgement_thread_.joinable()) {
        acknowledgement_stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        acknowledgement_wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        acknowledgement_complete_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (acknowledgement_stop_ && acknowledgement_wake_ && acknowledgement_complete_) {
            try { acknowledgement_thread_ = std::thread{[this] { acknowledgement_worker(); }}; }
            catch (...) { acknowledgement_disabled_ = true; }
        } else acknowledgement_disabled_ = true;
        if (acknowledgement_disabled_) {
            for (auto* event : {&acknowledgement_stop_, &acknowledgement_wake_, &acknowledgement_complete_}) {
                if (*event) CloseHandle(*event); *event = nullptr;
            }
            std::cerr << "Transport: async host acknowledgement unavailable; XR-loop polling retained\n" << std::flush;
            return false;
        }
        std::cout << "Transport: host acknowledgement worker active; release on copy GPU completion\n" << std::flush;
    }
    if (acknowledgement_count_ == acknowledgements_.size()) return false;
    acknowledgements_[acknowledgement_count_++] = {fence, completion, frame_id};
    SetEvent(acknowledgement_wake_);
    return true;
}

void FrameTransportReader::acknowledgement_worker() noexcept {
    SetThreadDescription(GetCurrentThread(), L"CheekyRender transport acknowledgements");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    for (;;) {
        if (WaitForSingleObject(acknowledgement_stop_, 0) == WAIT_OBJECT_0) return;
        PendingAcknowledgement pending{};
        {
            std::lock_guard lock{acknowledgement_mutex_};
            if (acknowledgement_count_) pending = acknowledgements_[0];
        }
        if (!pending.fence) {
            const HANDLE events[]{acknowledgement_stop_, acknowledgement_wake_};
            if (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) return;
            continue;
        }
        auto completed = pending.fence->GetCompletedValue();
        if (completed != UINT64_MAX && completed < pending.completion) {
            const auto result = pending.fence->SetEventOnCompletion(pending.completion, acknowledgement_complete_);
            if (FAILED(result)) {
                std::lock_guard lock{acknowledgement_mutex_}; acknowledgement_disabled_ = true;
                std::cerr << "Transport: host acknowledgement fence event failed; XR-loop polling retained\n" << std::flush;
                return;
            }
            const HANDLE events[]{acknowledgement_stop_, acknowledgement_complete_};
            if (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) return;
            completed = pending.fence->GetCompletedValue();
        }
        if (completed == UINT64_MAX) {
            std::lock_guard lock{acknowledgement_mutex_}; acknowledgement_disabled_ = true;
            return; // Device removal is never permission to overwrite a source.
        }
        if (completed < pending.completion) continue;
        acknowledge(pending.frame_id);
        {
            std::lock_guard lock{acknowledgement_mutex_};
            for (std::size_t i = 1; i < acknowledgement_count_; ++i)
                acknowledgements_[i - 1] = std::move(acknowledgements_[i]);
            acknowledgements_[--acknowledgement_count_] = {};
        }
    }
}

void FrameTransportReader::stop_acknowledgement_worker() noexcept {
    if (acknowledgement_thread_.joinable()) {
        SetEvent(acknowledgement_stop_);
        acknowledgement_thread_.join();
    }
    for (auto* event : {&acknowledgement_stop_, &acknowledgement_wake_, &acknowledgement_complete_}) {
        if (*event) CloseHandle(*event); *event = nullptr;
    }
}

std::uint32_t wait_for_process_id(
    const std::wstring& executable_name,
    const std::chrono::milliseconds timeout
) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    do {
        if (const auto process_id = find_process_id(executable_name);
            process_id != 0U) {
            return process_id;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
    } while (std::chrono::steady_clock::now() < deadline);

    throw std::runtime_error("timed out waiting for Forza Horizon 6");
}

}  // namespace xrfb::openxr_host

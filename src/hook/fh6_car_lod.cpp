#include "fh6_car_lod.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <vector>

namespace xrfb::fh6 {

namespace {

constexpr std::array<float, 7> baseline_distances{
    0.0F, 22.5F, 37.5F, 75.0F, 112.5F, 125.0F, 1000.0F,
};
constexpr std::array<std::int32_t, 7> baseline_standard{
    0, 3, 3, 3, 1000, 1000, 1000,
};
constexpr std::array<std::int32_t, 7> baseline_busy{
    0, 2, 3, 3, 6, 1000, 1000,
};
constexpr std::size_t lod_controls_size = 0x60U;
constexpr std::size_t lod_controls_parent_offset = 0x98U;

std::atomic<bool> worker_started{};
std::atomic<HANDLE> stop_event{};
std::atomic<CarLodControlProvider> active_control_provider{};
std::atomic<CarLodLogSink> active_log_sink{};

struct RemoteVectorLayout {
    std::uintptr_t begin{};
    std::uintptr_t end{};
    std::uintptr_t capacity{};

    bool operator==(const RemoteVectorLayout&) const = default;
};

struct LocatedLodControls {
    std::uintptr_t address{};
    std::array<RemoteVectorLayout, 3> vectors{};
};

struct LiveLodValues {
    std::array<float, 7> distances{};
    std::array<std::int32_t, 7> standard{};
    std::array<std::int32_t, 7> busy{};
    float focus_distance{};
    std::uint32_t busy_threshold{};
};

struct RequestedLodSettings {
    bool enabled{true};
    float distance_scale{1.0F};
    bool allow_highest_non_focus{};
    std::uint32_t high_detail_capacity{};
    std::uint64_t generation{};
};

void emit(const char* const message) noexcept {
    const auto sink = active_log_sink.load(std::memory_order_acquire);
    if (sink != nullptr) {
        sink(message);
    }
}

[[nodiscard]] bool readable_region(
    const MEMORY_BASIC_INFORMATION& region
) noexcept {
    if (region.State != MEM_COMMIT ||
        (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0U) {
        return false;
    }
    const auto access = region.Protect & 0xffU;
    return access == PAGE_READONLY || access == PAGE_READWRITE ||
        access == PAGE_WRITECOPY || access == PAGE_EXECUTE_READ ||
        access == PAGE_EXECUTE_READWRITE ||
        access == PAGE_EXECUTE_WRITECOPY;
}

[[nodiscard]] bool read_exact(
    const std::uintptr_t address,
    void* const data,
    const std::size_t size
) noexcept {
    SIZE_T received{};
    return ReadProcessMemory(
               GetCurrentProcess(),
               reinterpret_cast<const void*>(address),
               data,
               size,
               &received
           ) != FALSE && received == size;
}

[[nodiscard]] bool write_exact(
    const std::uintptr_t address,
    const void* const data,
    const std::size_t size
) noexcept {
    SIZE_T written{};
    return WriteProcessMemory(
               GetCurrentProcess(),
               reinterpret_cast<void*>(address),
               data,
               size,
               &written
           ) != FALSE && written == size;
}

[[nodiscard]] std::optional<std::size_t> vector_count(
    const RemoteVectorLayout& vector,
    const std::size_t element_size
) noexcept {
    constexpr std::uintptr_t maximum_user_address =
        0x00007fffffffffffULL;
    if (vector.begin < 0x10000U || vector.begin > maximum_user_address ||
        vector.end < vector.begin || vector.capacity < vector.end ||
        vector.capacity > maximum_user_address ||
        (vector.end - vector.begin) % element_size != 0U ||
        (vector.capacity - vector.begin) % element_size != 0U) {
        return std::nullopt;
    }
    const auto count = static_cast<std::size_t>(
        (vector.end - vector.begin) / element_size
    );
    const auto capacity = static_cast<std::size_t>(
        (vector.capacity - vector.begin) / element_size
    );
    if (count != 7U || capacity < count || capacity > 64U) {
        return std::nullopt;
    }
    return count;
}

[[nodiscard]] bool plausible_parent(const std::byte* const bytes) noexcept {
    const auto u32_value = [&](const std::size_t offset) {
        std::uint32_t value{};
        std::memcpy(&value, bytes + offset, sizeof(value));
        return value;
    };
    if (u32_value(0x00U) > 1U || u32_value(0x20U) > 1U ||
        u32_value(0x2cU) > 1U) {
        return false;
    }
    for (const auto offset : {0x04U, 0x08U, 0x0cU, 0x10U, 0x14U}) {
        std::int32_t value{};
        std::memcpy(&value, bytes + offset, sizeof(value));
        if (value < -32 || value > 256) {
            return false;
        }
    }
    for (const auto offset : {0x18U, 0x1cU, 0x24U, 0x28U, 0x30U, 0x34U}) {
        float value{};
        std::memcpy(&value, bytes + offset, sizeof(value));
        if (!std::isfinite(value) || std::abs(value) > 1'000'000.0F) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool approximately_equal(
    const float left,
    const float right
) noexcept {
    return std::abs(left - right) <=
        0.0001F * std::max(1.0F, std::abs(right));
}

[[nodiscard]] bool controlled_capacities(
    const std::array<std::int32_t, 7>& standard,
    const std::array<std::int32_t, 7>& busy
) noexcept {
    if (standard[4] != 1000 || standard[5] != 1000 ||
        standard[6] != 1000 || busy[5] != 1000 || busy[6] != 1000) {
        return false;
    }
    const auto valid_value = [](const std::int32_t value) {
        return value >= 0 && value <= 32;
    };
    return std::all_of(standard.begin(), standard.begin() + 4, valid_value) &&
        std::all_of(busy.begin(), busy.begin() + 5, valid_value);
}

[[nodiscard]] std::optional<float> known_scale(
    const LiveLodValues& values
) noexcept {
    if (!controlled_capacities(values.standard, values.busy) ||
        !approximately_equal(values.distances.front(), 0.0F) ||
        !approximately_equal(values.distances.back(), 1000.0F)) {
        return std::nullopt;
    }
    const auto scale = values.distances[1] / baseline_distances[1];
    if (!std::isfinite(scale) || scale < 0.5F || scale > 5.0F) {
        return std::nullopt;
    }
    for (std::size_t index = 1U; index + 1U < baseline_distances.size();
         ++index) {
        if (!approximately_equal(
                values.distances[index],
                baseline_distances[index] * scale
            )) {
            return std::nullopt;
        }
    }
    // Identify the fields we actually override using their shared scale and
    // capacity signature. Unmodified fade/ghost/wheel fields are not stable
    // identifiers across game versions (0x58 is 0x00000005 in 3.461.691.0).
    // The busy threshold is displayed, but its native value need not be 25.
    if (!approximately_equal(values.focus_distance, 22.5F * scale) ||
        values.busy_threshold == 0U || values.busy_threshold > 1'000'000U) {
        return std::nullopt;
    }
    return scale;
}

[[nodiscard]] std::optional<LiveLodValues> read_values(
    const LocatedLodControls& controls
) noexcept {
    // The game can recreate these vectors. Never read or subsequently write
    // cached backing allocations after their owning table has changed.
    std::array<RemoteVectorLayout, 3> current_vectors{};
    if (!read_exact(
            controls.address,
            current_vectors.data(),
            sizeof(current_vectors)
        ) || current_vectors != controls.vectors) {
        return std::nullopt;
    }
    LiveLodValues values{};
    if (!read_exact(
            controls.vectors[0].begin,
            values.distances.data(),
            sizeof(values.distances)
        ) ||
        !read_exact(
            controls.vectors[1].begin,
            values.standard.data(),
            sizeof(values.standard)
        ) ||
        !read_exact(
            controls.vectors[2].begin,
            values.busy.data(),
            sizeof(values.busy)
        )) {
        return std::nullopt;
    }
    std::array<std::uint32_t, 4> scalars{};
    if (!read_exact(
            controls.address + 0x48U,
            scalars.data(),
            sizeof(scalars)
        )) {
        return std::nullopt;
    }
    std::memcpy(&values.focus_distance, &scalars[0], sizeof(float));
    values.busy_threshold = scalars[3];
    return values;
}

[[nodiscard]] std::vector<LocatedLodControls> scan_controls() {
    constexpr std::size_t maximum_region_size = 256U * 1024U * 1024U;
    constexpr std::size_t minimum_region_size = 64U * 1024U * 1024U;
    std::vector<LocatedLodControls> candidates;
    std::uintptr_t address{};
    MEMORY_BASIC_INFORMATION region{};
    while (candidates.size() < 16U && VirtualQuery(
               reinterpret_cast<const void*>(address),
               &region,
               sizeof(region)
           ) == sizeof(region)) {
        const auto base = reinterpret_cast<std::uintptr_t>(region.BaseAddress);
        const auto size = static_cast<std::size_t>(region.RegionSize);
        if (region.Type == MEM_PRIVATE && readable_region(region) &&
            size > minimum_region_size && size <= maximum_region_size &&
            size >= lod_controls_size) {
            std::vector<std::byte> bytes(size);
            SIZE_T received{};
            if (ReadProcessMemory(
                    GetCurrentProcess(),
                    reinterpret_cast<const void*>(base),
                    bytes.data(),
                    size,
                    &received
                ) != FALSE && received >= lod_controls_size) {
                for (std::size_t offset{};
                     offset + lod_controls_size <= received &&
                     candidates.size() < 16U;
                     offset += alignof(std::uintptr_t)) {
                    if (offset < lod_controls_parent_offset ||
                        !plausible_parent(
                            bytes.data() + offset -
                                lod_controls_parent_offset
                        )) {
                        continue;
                    }
                    LocatedLodControls candidate{.address = base + offset};
                    std::memcpy(
                        candidate.vectors.data(),
                        bytes.data() + offset,
                        sizeof(candidate.vectors)
                    );
                    if (!vector_count(candidate.vectors[0], sizeof(float)) ||
                        !vector_count(
                            candidate.vectors[1],
                            sizeof(std::int32_t)
                        ) ||
                        !vector_count(
                            candidate.vectors[2],
                            sizeof(std::int32_t)
                        )) {
                        continue;
                    }
                    const auto values = read_values(candidate);
                    if (values.has_value() && known_scale(*values)) {
                        candidates.push_back(candidate);
                    }
                }
            }
        }
        if (base > std::numeric_limits<std::uintptr_t>::max() - size) {
            break;
        }
        const auto next = base + size;
        if (next <= address) {
            break;
        }
        address = next;
    }
    return candidates;
}

void publish_status(
    const CarLodRuntimeState state,
    const std::vector<LocatedLodControls>& controls,
    const LiveLodValues* const values,
    const float applied_scale,
    const std::uint64_t generation,
    const std::uint32_t error
) noexcept {
    const auto provider = active_control_provider.load(
        std::memory_order_acquire
    );
    auto* const control = provider != nullptr ? provider() : nullptr;
    if (control == nullptr) {
        return;
    }
    ControlWriteGuard update{*control};
    control->car_lod_runtime_state = static_cast<std::uint32_t>(state);
    control->car_lod_copy_count = static_cast<std::uint32_t>(controls.size());
    control->car_lod_applied_distance_scale = applied_scale;
    control->car_lod_applied_generation = generation;
    control->car_lod_last_error = error;
    if (values == nullptr) {
        return;
    }
    std::copy(
        values->distances.begin(),
        values->distances.end(),
        control->car_lod_preferred_switch_distances
    );
    control->car_lod_focus_high_quality_switch_distance =
        values->focus_distance;
    std::copy(
        values->standard.begin(),
        values->standard.end(),
        control->car_lod_standard_capacity_per_lod
    );
    std::copy(
        values->busy.begin(),
        values->busy.end(),
        control->car_lod_busy_capacity_per_lod
    );
    control->car_lod_busy_capacity_threshold = values->busy_threshold;
}

[[nodiscard]] std::optional<RequestedLodSettings> read_request() noexcept {
    const auto provider = active_control_provider.load(
        std::memory_order_acquire
    );
    auto* const control = provider != nullptr ? provider() : nullptr;
    ControlBlockV1 snapshot{};
    if (control == nullptr || !try_read_control_snapshot(*control, snapshot)) {
        return std::nullopt;
    }
    RequestedLodSettings request{};
    request.enabled =
        (snapshot.car_lod_setting_flags & static_cast<std::uint32_t>(
            CarLodSettingFlags::enabled
        )) != 0U;
    request.distance_scale = std::clamp(
        std::isfinite(snapshot.car_lod_distance_scale)
            ? snapshot.car_lod_distance_scale
            : 1.0F,
        0.5F,
        5.0F
    );
    request.allow_highest_non_focus =
        (snapshot.car_lod_setting_flags & static_cast<std::uint32_t>(
            CarLodSettingFlags::allow_highest_non_focus
        )) != 0U;
    request.high_detail_capacity = std::min(
        snapshot.car_lod_high_detail_capacity,
        32U
    );
    request.generation = snapshot.settings_generation;
    return request;
}

[[nodiscard]] LiveLodValues target_values(
    const RequestedLodSettings& request
) noexcept {
    LiveLodValues target{};
    target.distances = baseline_distances;
    const auto effective_scale = request.enabled
        ? request.distance_scale
        : 1.0F;
    for (std::size_t index = 1U; index + 1U < target.distances.size();
         ++index) {
        target.distances[index] *= effective_scale;
    }
    target.standard = baseline_standard;
    target.busy = baseline_busy;
    if (request.enabled && request.high_detail_capacity != 0U) {
        const auto capacity = static_cast<std::int32_t>(
            request.high_detail_capacity
        );
        for (std::size_t index = 1U; index < 4U; ++index) {
            target.standard[index] = capacity;
        }
        for (std::size_t index = 1U; index < 4U; ++index) {
            target.busy[index] = capacity;
        }
        target.busy[4] = std::max(target.busy[4], capacity);
    }
    if (request.enabled && request.allow_highest_non_focus) {
        const auto capacity = static_cast<std::int32_t>(
            request.high_detail_capacity == 0U
                ? 3U
                : request.high_detail_capacity
        );
        target.standard[0] = capacity;
        target.busy[0] = capacity;
    }
    target.focus_distance = 22.5F * effective_scale;
    target.busy_threshold = 25U;
    return target;
}

[[nodiscard]] bool write_values(
    const LocatedLodControls& controls,
    const LiveLodValues& values
) noexcept {
    std::array<RemoteVectorLayout, 3> current_vectors{};
    if (!read_exact(
            controls.address,
            current_vectors.data(),
            sizeof(current_vectors)
        ) || current_vectors != controls.vectors) {
        return false;
    }
    return write_exact(
               controls.vectors[0].begin,
               values.distances.data(),
               sizeof(values.distances)
           ) &&
        write_exact(
            controls.vectors[1].begin,
            values.standard.data(),
            sizeof(values.standard)
        ) &&
        write_exact(
            controls.vectors[2].begin,
            values.busy.data(),
            sizeof(values.busy)
        ) &&
        write_exact(
            controls.address + 0x48U,
            &values.focus_distance,
            sizeof(values.focus_distance)
        );
}

[[nodiscard]] bool same_written_values(
    const LiveLodValues& left,
    const LiveLodValues& right
) noexcept {
    return left.distances == right.distances &&
        left.standard == right.standard && left.busy == right.busy &&
        approximately_equal(left.focus_distance, right.focus_distance);
}

[[nodiscard]] bool apply_transaction(
    const std::vector<LocatedLodControls>& controls,
    const LiveLodValues& target,
    LiveLodValues& verified
) noexcept {
    std::vector<LiveLodValues> previous;
    previous.reserve(controls.size());
    for (const auto& controls_copy : controls) {
        const auto values = read_values(controls_copy);
        if (!values.has_value() || !known_scale(*values)) {
            return false;
        }
        previous.push_back(*values);
    }
    for (std::size_t index{}; index < controls.size(); ++index) {
        if (!write_values(controls[index], target)) {
            for (std::size_t rollback{}; rollback <= index; ++rollback) {
                (void)write_values(controls[rollback], previous[rollback]);
            }
            return false;
        }
    }
    for (std::size_t index{}; index < controls.size(); ++index) {
        const auto values = read_values(controls[index]);
        if (!values.has_value() || !same_written_values(*values, target)) {
            for (std::size_t rollback{}; rollback < controls.size();
                 ++rollback) {
                (void)write_values(controls[rollback], previous[rollback]);
            }
            return false;
        }
        verified = *values;
    }
    return true;
}

DWORD WINAPI car_lod_worker(void*) noexcept {
    const auto worker_stop_event = stop_event.load(std::memory_order_acquire);
    if (worker_stop_event == nullptr) {
        worker_started.store(false, std::memory_order_release);
        return 0U;
    }
    struct WorkerCleanup {
        ~WorkerCleanup() {
            const auto owned_event = stop_event.exchange(
                nullptr,
                std::memory_order_acq_rel
            );
            if (owned_event != nullptr) {
                CloseHandle(owned_event);
            }
            active_control_provider.store(nullptr, std::memory_order_release);
            active_log_sink.store(nullptr, std::memory_order_release);
            worker_started.store(false, std::memory_order_release);
        }
    } cleanup;
    std::vector<LocatedLodControls> controls;
    RequestedLodSettings last_request{};
    bool has_last_request{};
    unsigned scan_misses{};
    try {
        if (WaitForSingleObject(worker_stop_event, 5000U) != WAIT_TIMEOUT) {
            return 0U;
        }
        while (WaitForSingleObject(worker_stop_event, 0U) == WAIT_TIMEOUT) {
        const auto request = read_request();
        if (!request.has_value()) {
            publish_status(
                CarLodRuntimeState::unavailable,
                controls,
                nullptr,
                1.0F,
                0U,
                0U
            );
        } else if (!request->enabled) {
            const auto native = target_values(*request);
            if (controls.empty()) {
                publish_status(
                    CarLodRuntimeState::disabled,
                    controls,
                    &native,
                    1.0F,
                    request->generation,
                    0U
                );
            } else {
                LiveLodValues restored{};
                if (apply_transaction(controls, native, restored)) {
                    publish_status(
                        CarLodRuntimeState::disabled,
                        controls,
                        &restored,
                        1.0F,
                        request->generation,
                        0U
                    );
                    emit("FH6 vehicle LOD disabled; native values restored");
                } else {
                    publish_status(
                        CarLodRuntimeState::faulted,
                        controls,
                        nullptr,
                        1.0F,
                        0U,
                        2U
                    );
                    emit("FH6 vehicle LOD disable restore failed; transaction rolled back");
                }
                controls.clear();
                has_last_request = false;
            }
        } else {
            if (controls.empty()) {
                publish_status(
                    CarLodRuntimeState::scanning,
                    controls,
                    nullptr,
                    1.0F,
                    0U,
                    0U
                );
                controls = scan_controls();
                if (controls.empty()) {
                    publish_status(
                        CarLodRuntimeState::faulted,
                        controls,
                        nullptr,
                        1.0F,
                        0U,
                        1U
                    );
                    // The controls only exist once the open world has loaded, so
                    // misses during startup are expected; log sparsely.
                    if (scan_misses++ % 30U == 0U)
                        emit("FH6 vehicle LOD controls not loaded yet (normal until the open world loads); retrying");
                } else {
                    scan_misses = 0U;
                    emit("FH6 vehicle LOD controls located and verified");
                    has_last_request = false;
                }
            }
            if (!controls.empty()) {
                const auto changed = !has_last_request ||
                    request->enabled != last_request.enabled ||
                    request->generation != last_request.generation ||
                    !approximately_equal(
                        request->distance_scale,
                        last_request.distance_scale
                    ) ||
                    request->allow_highest_non_focus !=
                        last_request.allow_highest_non_focus ||
                    request->high_detail_capacity !=
                        last_request.high_detail_capacity;
                LiveLodValues live{};
                if (changed) {
                    const auto target = target_values(*request);
                    if (!apply_transaction(controls, target, live)) {
                        publish_status(
                            CarLodRuntimeState::faulted,
                            controls,
                            nullptr,
                            1.0F,
                            0U,
                            2U
                        );
                        emit("FH6 vehicle LOD write failed; transaction rolled back");
                        controls.clear();
                    } else {
                        last_request = *request;
                        has_last_request = true;
                        publish_status(
                            request->distance_scale == 1.0F &&
                                    !request->allow_highest_non_focus &&
                                    request->high_detail_capacity == 0U
                                ? CarLodRuntimeState::ready
                                : CarLodRuntimeState::applied,
                            controls,
                            &live,
                            request->distance_scale,
                            request->generation,
                            0U
                        );
                        emit("FH6 vehicle LOD settings applied and verified");
                    }
                } else {
                    const auto values = read_values(controls.front());
                    if (!values.has_value() || !known_scale(*values)) {
                        controls.clear();
                        has_last_request = false;
                    } else {
                        publish_status(
                            request->distance_scale == 1.0F &&
                                    !request->allow_highest_non_focus &&
                                    request->high_detail_capacity == 0U
                                ? CarLodRuntimeState::ready
                                : CarLodRuntimeState::applied,
                            controls,
                            &*values,
                            request->distance_scale,
                            request->generation,
                            0U
                        );
                    }
                }
            }
        }
            if (WaitForSingleObject(worker_stop_event, 1000U) !=
                WAIT_TIMEOUT) {
                break;
            }
        }
    } catch (...) {
        publish_status(
            CarLodRuntimeState::faulted,
            controls,
            nullptr,
            1.0F,
            0U,
            3U
        );
        emit("FH6 vehicle LOD worker faulted; no unverified write retained");
    }
    return 0U;
}

}  // namespace

bool start_car_lod_controller(
    const HMODULE game_module,
    const CarLodControlProvider control_provider,
    const CarLodLogSink log_sink
) noexcept {
    if (game_module == nullptr || control_provider == nullptr ||
        log_sink == nullptr ||
        worker_started.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }
    active_control_provider.store(control_provider, std::memory_order_release);
    active_log_sink.store(log_sink, std::memory_order_release);
    const auto created_stop_event = CreateEventW(
        nullptr,
        TRUE,
        FALSE,
        nullptr
    );
    if (created_stop_event == nullptr) {
        active_control_provider.store(nullptr, std::memory_order_release);
        active_log_sink.store(nullptr, std::memory_order_release);
        worker_started.store(false, std::memory_order_release);
        return false;
    }
    stop_event.store(created_stop_event, std::memory_order_release);
    const auto worker = CreateThread(
        nullptr,
        0U,
        &car_lod_worker,
        nullptr,
        0U,
        nullptr
    );
    if (worker == nullptr) {
        stop_event.store(nullptr, std::memory_order_release);
        CloseHandle(created_stop_event);
        active_control_provider.store(nullptr, std::memory_order_release);
        active_log_sink.store(nullptr, std::memory_order_release);
        worker_started.store(false, std::memory_order_release);
        return false;
    }
    CloseHandle(worker);
    return true;
}

void stop_car_lod_controller() noexcept {
    const auto event = stop_event.load(std::memory_order_acquire);
    if (event != nullptr) {
        SetEvent(event);
    }
}

}  // namespace xrfb::fh6

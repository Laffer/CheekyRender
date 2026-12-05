#include "fh6_time_control.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace xrfb::fh6 {

extern "C" __declspec(noinline) std::uint64_t* __fastcall
xrfb_fh6_time_getter(void*, std::uint64_t* output) noexcept;

namespace {

constexpr std::size_t supported_module_size = 0x0B36E000U;
constexpr std::size_t clock_manager_slot_rva = 0x0A815BA8U;
constexpr std::size_t clock_provider_offset = 0x170U;
constexpr std::size_t clock_provider_vtable_rva = 0x0684A718U;
constexpr std::size_t clock_getter_rva = 0x0152E110U;
constexpr std::size_t clock_vtable_entries = 6U;
constexpr std::size_t clock_getter_slot = 1U;
constexpr std::size_t weather_manager_slot_rva = 0x0A7D98F8U;
constexpr std::size_t weather_time_offset = 0x38U;
constexpr std::size_t calibration_samples = 64U;
constexpr double raw_day_period = 15.25;
constexpr double raw_day_anchor_hour = 15.25;

struct TimeWarpPoint {
    double raw_phase;
    double unwrapped_hour;
};

// FH6 deliberately accelerates the authored night.  These points were
// measured from the evaluated WeatherManager phase while sweeping the source
// clock in Autumn.  Daylight is effectively 1:1; the extra points invert the
// compressed dusk/night/dawn section.  The endpoints make the curve periodic.
constexpr std::array time_warp_points{
    TimeWarpPoint{0.00, 15.25},
    TimeWarpPoint{2.25, 17.50},
    TimeWarpPoint{2.50, 17.75},
    TimeWarpPoint{2.75, 18.5755},
    TimeWarpPoint{3.00, 19.9754},
    TimeWarpPoint{3.25, 21.3753},
    TimeWarpPoint{3.50, 22.7752},
    TimeWarpPoint{3.75, 24.1751},
    TimeWarpPoint{4.00, 25.5744},
    TimeWarpPoint{4.25, 26.9736},
    TimeWarpPoint{4.75, 28.7430},
    TimeWarpPoint{5.25, 29.25},
    TimeWarpPoint{15.25, 39.25},
};

SRWLOCK state_lock = SRWLOCK_INIT;
std::atomic<std::uint64_t> fixed_timestamp{};
std::array<std::uintptr_t, clock_vtable_entries> cloned_vtable{};

struct TimeControlRuntime {
    std::byte* game_base{};
    std::uintptr_t clock_manager{};
    std::uintptr_t provider{};
    std::uintptr_t original_vtable{};
    std::uintptr_t weather_manager{};
    HANDLE owner_process{};
    DWORD owner_process_id{};
    std::uint64_t previous_timestamp{};
    float previous_weather_time{};
    bool has_previous_sample{};
    std::array<double, calibration_samples> ratios{};
    std::size_t ratio_count{};
    double ticks_per_raw_unit{};
    std::uint64_t base_timestamp{};
    float base_hour{};
    double base_raw_phase{};
    float applied_hour{};
    float applied_calendar_day_offset{};
    std::uint64_t applied_generation{};
    bool active{};
};

TimeControlRuntime runtime{};

using ClockGetter = std::uint64_t* (__fastcall*)(
    void* provider,
    std::uint64_t* output
);

[[nodiscard]] bool enabled(const ControlBlockV1& control) noexcept {
    return (control.fh6_time_control_flags & static_cast<std::uint32_t>(
        Fh6TimeControlFlags::enabled
    )) != 0U;
}

[[nodiscard]] std::byte* resolve_game_base() noexcept {
    auto* const base = reinterpret_cast<std::byte*>(GetModuleHandleW(nullptr));
    if (base == nullptr) {
        return nullptr;
    }
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
        return nullptr;
    }
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
        base + dos->e_lfanew
    );
    return nt->Signature == IMAGE_NT_SIGNATURE &&
            nt->OptionalHeader.SizeOfImage == supported_module_size
        ? base
        : nullptr;
}

template <typename T>
[[nodiscard]] T read_value(const std::uintptr_t address) noexcept {
    T value{};
    if (address != 0U) {
        std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    }
    return value;
}

void reset_calibration() noexcept {
    runtime.previous_timestamp = 0U;
    runtime.previous_weather_time = 0.0F;
    runtime.has_previous_sample = false;
    runtime.ratios.fill(0.0);
    runtime.ratio_count = 0U;
    runtime.ticks_per_raw_unit = 0.0;
}

void close_owner_process() noexcept {
    if (runtime.owner_process != nullptr) {
        CloseHandle(runtime.owner_process);
        runtime.owner_process = nullptr;
    }
    runtime.owner_process_id = 0U;
}

[[nodiscard]] bool owner_alive(const DWORD process_id) noexcept {
    if (process_id == 0U) {
        return false;
    }
    if (runtime.owner_process_id != process_id ||
        runtime.owner_process == nullptr) {
        close_owner_process();
        runtime.owner_process = OpenProcess(
            SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
            FALSE,
            process_id
        );
        runtime.owner_process_id = process_id;
    }
    return runtime.owner_process != nullptr &&
        WaitForSingleObject(runtime.owner_process, 0U) == WAIT_TIMEOUT;
}

void publish_state(
    ControlBlockV1* const control,
    const Fh6TimeControlState state,
    const float applied_hour,
    const float applied_calendar_day_offset,
    const bool clear_enabled = false
) noexcept {
    if (control == nullptr) {
        return;
    }
    ControlWriteGuard update{*control};
    control->fh6_time_control_state = static_cast<std::uint32_t>(state);
    control->fh6_time_applied_hour = applied_hour;
    control->fh6_calendar_applied_day_offset =
        applied_calendar_day_offset;
    if (clear_enabled) {
        control->fh6_time_control_flags &= ~static_cast<std::uint32_t>(
            Fh6TimeControlFlags::enabled
        );
    }
}

void restore_provider() noexcept {
    if (runtime.active && runtime.provider != 0U &&
        runtime.original_vtable != 0U) {
        auto* const slot = reinterpret_cast<void**>(runtime.provider);
        const auto current = reinterpret_cast<std::uintptr_t>(
            InterlockedCompareExchangePointer(
                slot,
                reinterpret_cast<void*>(runtime.original_vtable),
                reinterpret_cast<void*>(cloned_vtable.data())
            )
        );
        static_cast<void>(current);
    }
    runtime.active = false;
    runtime.game_base = nullptr;
    runtime.clock_manager = 0U;
    runtime.provider = 0U;
    runtime.original_vtable = 0U;
    runtime.weather_manager = 0U;
    runtime.applied_generation = 0U;
    runtime.base_timestamp = 0U;
    runtime.base_hour = 0.0F;
    runtime.base_raw_phase = 0.0;
    runtime.applied_hour = 0.0F;
    runtime.applied_calendar_day_offset = 0.0F;
    reset_calibration();
}

[[nodiscard]] float normalize_hour(const float normalized_time) noexcept {
    auto normalized = std::fmod(normalized_time, 1.0F);
    if (normalized < 0.0F) {
        normalized += 1.0F;
    }
    return normalized * 24.0F;
}

[[nodiscard]] float current_weather_time() noexcept {
    return read_value<float>(
        runtime.weather_manager + weather_time_offset
    );
}

struct RawPhaseMapping {
    double raw_phase;
    double raw_per_hour;
};

[[nodiscard]] RawPhaseMapping raw_phase_for_hour(const float hour) noexcept {
    auto unwrapped = static_cast<double>(hour);
    while (unwrapped < raw_day_anchor_hour) {
        unwrapped += 24.0;
    }
    while (unwrapped >= raw_day_anchor_hour + 24.0) {
        unwrapped -= 24.0;
    }
    for (std::size_t index = 1U; index < time_warp_points.size(); ++index) {
        const auto& lower = time_warp_points[index - 1U];
        const auto& upper = time_warp_points[index];
        if (unwrapped > upper.unwrapped_hour) {
            continue;
        }
        const auto hour_span = upper.unwrapped_hour - lower.unwrapped_hour;
        const auto raw_span = upper.raw_phase - lower.raw_phase;
        if (hour_span <= 0.0 || raw_span <= 0.0) {
            return {};
        }
        const auto amount = std::clamp(
            (unwrapped - lower.unwrapped_hour) / hour_span,
            0.0,
            1.0
        );
        return {
            lower.raw_phase + amount * raw_span,
            raw_span / hour_span,
        };
    }
    return {};
}

[[nodiscard]] bool read_original_timestamp(
    std::uint64_t& timestamp
) noexcept {
    if (runtime.game_base == nullptr || runtime.provider == 0U) {
        return false;
    }
    const auto getter = reinterpret_cast<ClockGetter>(
        reinterpret_cast<std::uintptr_t>(runtime.game_base) + clock_getter_rva
    );
    timestamp = 0U;
    return getter(reinterpret_cast<void*>(runtime.provider), &timestamp) ==
            &timestamp &&
        timestamp != 0U;
}

[[nodiscard]] std::uint64_t timestamp_for_request(
    const float hour,
    const float calendar_day_offset
) noexcept {
    const auto target = raw_phase_for_hour(hour);
    if (!std::isfinite(target.raw_phase) ||
        target.raw_per_hour <= 0.0 ||
        !std::isfinite(runtime.ticks_per_raw_unit)) {
        return 0U;
    }
    // First select the nearest occurrence of the requested civil time, then
    // move explicitly through the absolute FH6 timeline in visible-day units.
    // Keeping these terms separate prevents the time-of-day slider from
    // silently changing the calendar or season.
    auto delta = target.raw_phase - runtime.base_raw_phase;
    while (delta > raw_day_period * 0.5) delta -= raw_day_period;
    while (delta < -raw_day_period * 0.5) delta += raw_day_period;
    delta += static_cast<double>(calendar_day_offset) * raw_day_period;
    const auto shifted = static_cast<long double>(runtime.base_timestamp) +
        static_cast<long double>(delta * runtime.ticks_per_raw_unit);
    if (shifted <= 0.0L ||
        shifted >= static_cast<long double>(UINT64_MAX)) {
        return 0U;
    }
    return static_cast<std::uint64_t>(std::llround(shifted));
}

[[nodiscard]] bool resolve_clock_objects() noexcept {
    runtime.game_base = resolve_game_base();
    if (runtime.game_base == nullptr) {
        return false;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(runtime.game_base);
    runtime.clock_manager = read_value<std::uintptr_t>(
        base + clock_manager_slot_rva
    );
    runtime.weather_manager = read_value<std::uintptr_t>(
        base + weather_manager_slot_rva
    );
    runtime.provider = runtime.clock_manager != 0U
        ? runtime.clock_manager + clock_provider_offset
        : 0U;
    return runtime.clock_manager != 0U && runtime.weather_manager != 0U &&
        runtime.provider != 0U;
}

[[nodiscard]] bool collect_calibration_sample() noexcept {
    std::uint64_t timestamp{};
    const auto weather_time = current_weather_time();
    if (!std::isfinite(weather_time) ||
        !read_original_timestamp(timestamp)) {
        return false;
    }
    if (runtime.has_previous_sample) {
        auto time_delta = static_cast<double>(
            weather_time - runtime.previous_weather_time
        );
        if (time_delta < -0.5) time_delta += 1.0;
        if (time_delta > 0.5) time_delta -= 1.0;
        const auto hour_delta = time_delta * 24.0;
        if (std::abs(hour_delta) > 0.000001 &&
            runtime.ratio_count < calibration_samples) {
            const auto tick_delta = timestamp >= runtime.previous_timestamp
                ? static_cast<long double>(
                    timestamp - runtime.previous_timestamp
                )
                : -static_cast<long double>(
                    runtime.previous_timestamp - timestamp
                );
            const auto ratio = static_cast<double>(
                tick_delta / static_cast<long double>(hour_delta)
            );
            if (std::isfinite(ratio) &&
                std::abs(ratio) > 1.0e6 &&
                std::abs(ratio) < 1.0e12) {
                runtime.ratios[runtime.ratio_count++] = ratio;
            }
        }
    }
    runtime.previous_timestamp = timestamp;
    runtime.previous_weather_time = weather_time;
    runtime.has_previous_sample = true;
    return runtime.ratio_count >= calibration_samples;
}

[[nodiscard]] bool install_provider(
    const float requested_hour,
    const float requested_calendar_day_offset,
    const std::uint64_t generation
) noexcept {
    const auto base = reinterpret_cast<std::uintptr_t>(runtime.game_base);
    const auto expected_vtable = base + clock_provider_vtable_rva;
    const auto current_vtable = read_value<std::uintptr_t>(runtime.provider);
    if (current_vtable != expected_vtable) {
        return false;
    }
    std::memcpy(
        cloned_vtable.data(),
        reinterpret_cast<const void*>(current_vtable),
        sizeof(cloned_vtable)
    );
    if (cloned_vtable[clock_getter_slot] != base + clock_getter_rva) {
        return false;
    }
    auto sorted = runtime.ratios;
    std::ranges::sort(sorted);
    if (!read_original_timestamp(runtime.base_timestamp)) {
        return false;
    }
    runtime.base_hour = normalize_hour(current_weather_time());
    const auto base_mapping = raw_phase_for_hour(runtime.base_hour);
    if (base_mapping.raw_per_hour <= 0.0) {
        return false;
    }
    // Calibration observes ticks per evaluated civil hour. Undo FH6's local
    // night acceleration to recover the constant source-clock raw-unit scale.
    runtime.ticks_per_raw_unit =
        sorted[sorted.size() / 2U] / base_mapping.raw_per_hour;
    runtime.base_raw_phase = base_mapping.raw_phase;
    if (!std::isfinite(runtime.ticks_per_raw_unit) ||
        std::abs(runtime.ticks_per_raw_unit) < 1.0e6 ||
        std::abs(runtime.ticks_per_raw_unit) > 1.0e13) {
        return false;
    }
    const auto desired = timestamp_for_request(
        requested_hour,
        requested_calendar_day_offset
    );
    if (desired == 0U) {
        return false;
    }
    fixed_timestamp.store(desired, std::memory_order_release);
    cloned_vtable[clock_getter_slot] = reinterpret_cast<std::uintptr_t>(
        static_cast<ClockGetter>(&xrfb_fh6_time_getter)
    );
    runtime.original_vtable = current_vtable;
    InterlockedExchangePointer(
        reinterpret_cast<void**>(runtime.provider),
        cloned_vtable.data()
    );
    if (read_value<std::uintptr_t>(runtime.provider) !=
        reinterpret_cast<std::uintptr_t>(cloned_vtable.data())) {
        runtime.original_vtable = 0U;
        return false;
    }
    runtime.applied_generation = generation;
    runtime.applied_hour = requested_hour;
    runtime.applied_calendar_day_offset =
        requested_calendar_day_offset;
    runtime.active = true;
    return true;
}

}  // namespace

extern "C" __declspec(noinline) std::uint64_t* __fastcall
xrfb_fh6_time_getter(
    void*,
    std::uint64_t* const output
) noexcept {
    if (output != nullptr) {
        *output = fixed_timestamp.load(std::memory_order_acquire);
    }
    return output;
}

void update_time_control(ControlBlockV1* const control) noexcept {
    if (control == nullptr || !TryAcquireSRWLockExclusive(&state_lock)) {
        return;
    }
    ControlBlockV1 snapshot{};
    const auto valid = try_read_control_snapshot(*control, snapshot);
    if (!valid || !enabled(snapshot)) {
        restore_provider();
        close_owner_process();
        if (valid) {
            publish_state(
                control,
                Fh6TimeControlState::disabled,
                0.0F,
                0.0F
            );
        }
        ReleaseSRWLockExclusive(&state_lock);
        return;
    }
    if (!owner_alive(snapshot.fh6_time_owner_process_id)) {
        restore_provider();
        publish_state(
            control,
            Fh6TimeControlState::owner_exited,
            0.0F,
            0.0F,
            true
        );
        ReleaseSRWLockExclusive(&state_lock);
        return;
    }
    if (!std::isfinite(snapshot.fh6_time_requested_hour) ||
        snapshot.fh6_time_requested_hour < 0.0F ||
        snapshot.fh6_time_requested_hour >= 24.0F ||
        !std::isfinite(snapshot.fh6_calendar_requested_day_offset) ||
        snapshot.fh6_calendar_requested_day_offset < -28.0F ||
        snapshot.fh6_calendar_requested_day_offset > 28.0F) {
        restore_provider();
        publish_state(
            control,
            Fh6TimeControlState::clock_unavailable,
            0.0F,
            0.0F
        );
        ReleaseSRWLockExclusive(&state_lock);
        return;
    }
    if (runtime.active) {
        const auto current_manager = read_value<std::uintptr_t>(
            reinterpret_cast<std::uintptr_t>(runtime.game_base) +
                clock_manager_slot_rva
        );
        const auto active_vtable = read_value<std::uintptr_t>(runtime.provider);
        if (current_manager != runtime.clock_manager ||
            active_vtable != reinterpret_cast<std::uintptr_t>(
                cloned_vtable.data()
            )) {
            restore_provider();
            publish_state(
                control,
                Fh6TimeControlState::provider_mismatch,
                0.0F,
                0.0F
            );
            ReleaseSRWLockExclusive(&state_lock);
            return;
        }
        if (snapshot.fh6_time_request_generation !=
                runtime.applied_generation ||
            snapshot.fh6_time_requested_hour != runtime.applied_hour ||
            snapshot.fh6_calendar_requested_day_offset !=
                runtime.applied_calendar_day_offset) {
            const auto desired = timestamp_for_request(
                snapshot.fh6_time_requested_hour,
                snapshot.fh6_calendar_requested_day_offset
            );
            if (desired == 0U) {
                restore_provider();
                publish_state(
                    control,
                    Fh6TimeControlState::clock_unavailable,
                    0.0F,
                    0.0F
                );
                ReleaseSRWLockExclusive(&state_lock);
                return;
            }
            fixed_timestamp.store(desired, std::memory_order_release);
            runtime.applied_generation =
                snapshot.fh6_time_request_generation;
            runtime.applied_hour = snapshot.fh6_time_requested_hour;
            runtime.applied_calendar_day_offset =
                snapshot.fh6_calendar_requested_day_offset;
        }
        publish_state(
            control,
            Fh6TimeControlState::active,
            runtime.applied_hour,
            runtime.applied_calendar_day_offset
        );
        ReleaseSRWLockExclusive(&state_lock);
        return;
    }
    if (runtime.game_base == nullptr && !resolve_clock_objects()) {
        publish_state(
            control,
            resolve_game_base() == nullptr
                ? Fh6TimeControlState::unsupported_build
                : Fh6TimeControlState::clock_unavailable,
            0.0F,
            0.0F
        );
        ReleaseSRWLockExclusive(&state_lock);
        return;
    }
    if (!collect_calibration_sample()) {
        publish_state(
            control,
            Fh6TimeControlState::calibrating,
            0.0F,
            0.0F
        );
        ReleaseSRWLockExclusive(&state_lock);
        return;
    }
    if (!install_provider(
            snapshot.fh6_time_requested_hour,
            snapshot.fh6_calendar_requested_day_offset,
            snapshot.fh6_time_request_generation
        )) {
        restore_provider();
        publish_state(
            control,
            Fh6TimeControlState::provider_mismatch,
            0.0F,
            0.0F
        );
        ReleaseSRWLockExclusive(&state_lock);
        return;
    }
    publish_state(
        control,
        Fh6TimeControlState::active,
        runtime.applied_hour,
        runtime.applied_calendar_day_offset
    );
    ReleaseSRWLockExclusive(&state_lock);
}

void stop_time_control() noexcept {
    AcquireSRWLockExclusive(&state_lock);
    restore_provider();
    close_owner_process();
    ReleaseSRWLockExclusive(&state_lock);
}

}  // namespace xrfb::fh6

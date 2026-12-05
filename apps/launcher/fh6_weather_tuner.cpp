#include "fh6_weather_tuner.hpp"

#include <Windows.h>
#include <TlHelp32.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <map>
#include <numeric>
#include <sstream>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace xrfb::fh6 {

namespace {

constexpr wchar_t process_name[] = L"forzahorizon6.exe";
constexpr std::size_t supported_module_size = 0x0B36E000U;
constexpr std::size_t controller_vtable_rva = 0x06B0A368U;
constexpr std::size_t scalar_curve_vtable_rva = 0x06B7A140U;
constexpr std::size_t controller_state_offset = 0x6A0U;
constexpr std::size_t controller_profile_offset = 0xFA8U;
constexpr std::size_t source_profile_offset = 0x08U;
constexpr std::size_t source_fog_preset_offset = 0x1200U;
constexpr std::size_t maximum_scanned_region = 16U * 1024U * 1024U;
constexpr std::size_t scan_chunk_bytes = 4U * 1024U * 1024U;

constexpr std::size_t clock_manager_slot_rva = 0x0A815BA8U;
constexpr std::size_t clock_provider_offset = 0x170U;
constexpr std::size_t clock_timestamp_offset = 0x1A8U;
constexpr std::size_t clock_provider_vtable_rva = 0x0684A718U;
constexpr std::size_t clock_getter_rva = 0x0152E110U;
constexpr std::size_t clock_vtable_size = 0x30U;
constexpr std::size_t clock_getter_slot = 0x08U;
constexpr std::size_t clock_setter_slot = 0x10U;
constexpr std::size_t clock_setter_rva = 0x01532390U;
constexpr std::size_t weather_manager_slot_rva = 0x0A7D98F8U;
constexpr std::size_t weather_time_offset = 0x38U;
constexpr std::size_t time_vtable_offset = 0x20U;
constexpr std::size_t time_allocation_size = 0x100U;

struct FieldRuntimeDefinition {
    WeatherFieldDefinition ui;
    std::size_t source_offset{};
    std::size_t destination_offset{};
    float output_to_source_scale{1.0F};
};

constexpr std::array<FieldRuntimeDefinition, weather_field_count> fields{{
    {{L"Sun intensity", 0, 200, 0.1F, 1, L""}, 0x250U, 0x030U, 1.0F},
    {{L"Sun temperature", 20, 400, 50.0F, 0, L" K"}, 0x260U, 0x034U, 1.0F},
    {{L"Sun illuminance", 0, 200, 1000.0F, 0, L" lux"}, 0x270U, 0x038U, 1.0F},
    {{L"Sun azimuth", 0, 360, 1.0F, 0, L" deg"}, 0x2A0U, 0x0A0U, 1.0F},
    {{L"Sun altitude", -20, 90, 1.0F, 0, L" deg"}, 0x2B0U, 0x0A4U, 1.0F},
    {{L"Cloud speed", -50, 100, 1.0F, 0, L""}, 0x320U, 0x0F0U, 1.0F},
    {{L"Cloud direction", 0, 360, 1.0F, 0, L" deg"}, 0x330U, 0x0F4U, 1.0F},
    {{L"Cloud sun shadow", 0, 100, 0.01F, 2, L""}, 0x340U, 0x0F8U, 1.0F},
    {{L"Cloud shadow power", 0, 100, 0.05F, 2, L""}, 0x350U, 0x0FCU, 1.0F},
    {{L"Cloud distant shadow", 0, 100, 0.01F, 2, L""}, 0x360U, 0x100U, 1.0F},
    {{L"Moon intensity", 0, 100, 0.1F, 1, L""}, 0x638U, 0x210U, 1.0F},
    {{L"Distant fog start", 0, 2000, 10.0F, 0, L" m"}, 0x3D8U, 0x130U, 1.0F},
    {{L"Distant fog density", 0, 500, 0.1F, 1, L""}, 0x3E8U, 0x134U, 100000.0F},
    {{L"Distant fog scale", 0, 300, 0.01F, 2, L""}, 0x3F8U, 0x138U, 1.0F},
    {{L"Sky fog density", 0, 500, 0.1F, 1, L""}, 0x458U, 0x150U, 100000.0F},
    {{L"Fog sphericalise", 0, 100, 0.01F, 2, L""}, 0x468U, 0x154U, 1.0F},
    {{L"Sky fog colour scale", 0, 500, 0.01F, 2, L""}, 0x478U, 0x158U, 1.0F},
    {{L"Fog average sky", 0, 100, 0.01F, 2, L""}, 0x488U, 0x15CU, 1.0F},
    {{L"Fog hue offset", -100, 100, 0.01F, 2, L""}, 0x498U, 0x1A0U, 1.0F},
    {{L"Fog saturation offset", -100, 100, 0.01F, 2, L""}, 0x4A8U, 0x1A4U, 1.0F},
    {{L"Fog luminance offset", -100, 100, 0.01F, 2, L""}, 0x4B8U, 0x1A8U, 1.0F},
    {{L"Height fog start", 0, 2000, 10.0F, 0, L" m"}, 0x4E8U, 0x16CU, 1.0F},
    {{L"Height fog density", 0, 200, 0.1F, 1, L""}, 0x4F8U, 0x170U, 1.0F},
    {{L"Height fog scale", 0, 200, 0.001F, 3, L""}, 0x508U, 0x174U, 1.0F},
    {{L"Height fog height", -100, 500, 10.0F, 0, L" m"}, 0x518U, 0x178U, 1.0F},
    {{L"Fog scatter screen", 0, 100, 0.001F, 3, L""}, 0x558U, 0x1B0U, 1.0F},
    {{L"Fog scatter sigma", 0, 200, 0.01F, 2, L""}, 0x568U, 0x1B4U, 1.0F},
    {{L"Fog scatter tonemap", 0, 200, 0.1F, 1, L""}, 0x588U, 0x1BCU, 1.0F},
    {{L"Moon azimuth", 0, 360, 1.0F, 0, L" deg"}, 0x5B8U, 0x1F0U, 1.0F},
    {{L"Moon altitude", -90, 90, 1.0F, 0, L" deg"}, 0x5C8U, 0x1F4U, 1.0F},
    {{L"Moon size", 0, 200, 0.01F, 2, L""}, 0x618U, 0x1F8U, 10.0F},
    {{L"Moon fade", 0, 100, 0.01F, 2, L""}, 0x648U, 0x214U, 1.0F},
    {{L"Atmospheric wetness (visual)", 0, 100, 0.01F, 2, L""}, 0x6C0U, 0x234U, 1.0F},
}};

static_assert(fields.size() == weather_field_count);

class UniqueHandle {
public:
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE value) noexcept : value_(value) {}
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    UniqueHandle(UniqueHandle&& other) noexcept
        : value_(std::exchange(other.value_, nullptr)) {}
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset();
            value_ = std::exchange(other.value_, nullptr);
        }
        return *this;
    }
    ~UniqueHandle() { reset(); }

    [[nodiscard]] HANDLE get() const noexcept { return value_; }
    [[nodiscard]] explicit operator bool() const noexcept {
        return value_ != nullptr && value_ != INVALID_HANDLE_VALUE;
    }
    void reset(HANDLE value = nullptr) noexcept {
        if (*this) {
            CloseHandle(value_);
        }
        value_ = value;
    }

private:
    HANDLE value_{};
};

[[nodiscard]] bool readable_protection(const DWORD protection) noexcept {
    return (protection & (PAGE_GUARD | PAGE_NOACCESS)) == 0U;
}

[[nodiscard]] std::wstring windows_error_text(const wchar_t* const action) {
    std::wostringstream text;
    text << action << L" failed (Win32 " << GetLastError() << L')';
    return text.str();
}

[[nodiscard]] std::optional<DWORD> find_process_id() noexcept {
    UniqueHandle snapshot{CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0U)};
    if (!snapshot) {
        return std::nullopt;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot.get(), &entry) == FALSE) {
        return std::nullopt;
    }
    do {
        if (_wcsicmp(entry.szExeFile, process_name) == 0) {
            return entry.th32ProcessID;
        }
    } while (Process32NextW(snapshot.get(), &entry) != FALSE);
    return std::nullopt;
}

struct ModuleInfo {
    std::uintptr_t base{};
    std::size_t size{};
};

[[nodiscard]] std::optional<ModuleInfo> find_module(
    const DWORD process_id
) noexcept {
    UniqueHandle snapshot{CreateToolhelp32Snapshot(
        TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32,
        process_id
    )};
    if (!snapshot) {
        return std::nullopt;
    }
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Module32FirstW(snapshot.get(), &entry) == FALSE) {
        return std::nullopt;
    }
    do {
        if (_wcsicmp(entry.szModule, process_name) == 0) {
            return ModuleInfo{
                reinterpret_cast<std::uintptr_t>(entry.modBaseAddr),
                static_cast<std::size_t>(entry.modBaseSize),
            };
        }
    } while (Module32NextW(snapshot.get(), &entry) != FALSE);
    return std::nullopt;
}

}  // namespace

class WeatherTunerSession::Impl {
public:
    [[nodiscard]] bool read_bytes(
        const std::uintptr_t address,
        void* const destination,
        const std::size_t size
    ) const noexcept {
        if (!process_ || address == 0U || destination == nullptr || size == 0U) {
            return false;
        }
        SIZE_T read{};
        return ReadProcessMemory(
            process_.get(),
            reinterpret_cast<const void*>(address),
            destination,
            size,
            &read
        ) != FALSE && read == size;
    }

    template <typename T>
    [[nodiscard]] std::optional<T> read(
        const std::uintptr_t address
    ) const noexcept {
        T value{};
        if (!read_bytes(address, &value, sizeof(value))) {
            return std::nullopt;
        }
        return value;
    }

    [[nodiscard]] bool write_float(
        const std::uintptr_t address,
        const float value
    ) const noexcept {
        return write_bytes(address, &value, sizeof(value));
    }

    [[nodiscard]] bool write_bytes(
        const std::uintptr_t address,
        const void* const data,
        const std::size_t size
    ) const noexcept {
        SIZE_T written{};
        return process_ && address != 0U && data != nullptr && size != 0U &&
            WriteProcessMemory(
            process_.get(),
            reinterpret_cast<void*>(address),
            data,
            size,
            &written
        ) != FALSE && written == size;
    }

    [[nodiscard]] std::optional<std::string> read_game_string(
        const std::uintptr_t address
    ) const {
        std::array<std::byte, 32> object{};
        if (!read_bytes(address, object.data(), object.size())) {
            return std::nullopt;
        }
        std::uint64_t length{};
        std::uint64_t capacity{};
        std::memcpy(&length, object.data() + 16U, sizeof(length));
        std::memcpy(&capacity, object.data() + 24U, sizeof(capacity));
        if (length == 0U || length > 127U || capacity < length) {
            return std::nullopt;
        }
        std::string result(static_cast<std::size_t>(length), '\0');
        if (capacity < 16U) {
            std::memcpy(result.data(), object.data(), result.size());
        } else {
            std::uintptr_t pointer{};
            std::memcpy(&pointer, object.data(), sizeof(pointer));
            if (!read_bytes(pointer, result.data(), result.size())) {
                return std::nullopt;
            }
        }
        if (!std::all_of(result.begin(), result.end(), [](const char value) {
                const auto character = static_cast<unsigned char>(value);
                return character >= 0x20U && character < 0x7FU;
            })) {
            return std::nullopt;
        }
        return result;
    }

    template <typename Visitor>
    void scan_private_regions(Visitor&& visitor) const {
        SYSTEM_INFO system{};
        GetSystemInfo(&system);
        auto address = reinterpret_cast<std::uintptr_t>(
            system.lpMinimumApplicationAddress
        );
        const auto maximum = reinterpret_cast<std::uintptr_t>(
            system.lpMaximumApplicationAddress
        );
        std::vector<std::byte> buffer(scan_chunk_bytes);
        while (address < maximum) {
            MEMORY_BASIC_INFORMATION region{};
            if (VirtualQueryEx(
                    process_.get(),
                    reinterpret_cast<const void*>(address),
                    &region,
                    sizeof(region)
                ) != sizeof(region)) {
                address += 0x1000U;
                continue;
            }
            const auto base = reinterpret_cast<std::uintptr_t>(
                region.BaseAddress
            );
            const auto region_size = static_cast<std::size_t>(region.RegionSize);
            const auto end = base > maximum - region_size
                ? maximum
                : base + region_size;
            if (region.State == MEM_COMMIT && region.Type == MEM_PRIVATE &&
                readable_protection(region.Protect) && region_size > 0U &&
                region_size <= maximum_scanned_region) {
                for (auto cursor = base; cursor < end;) {
                    const auto requested = std::min<std::size_t>(
                        buffer.size(),
                        end - cursor
                    );
                    SIZE_T bytes_read{};
                    if (ReadProcessMemory(
                            process_.get(),
                            reinterpret_cast<const void*>(cursor),
                            buffer.data(),
                            requested,
                            &bytes_read
                        ) != FALSE && bytes_read > 0U) {
                        if (!visitor(cursor, std::span{
                                buffer.data(),
                                static_cast<std::size_t>(bytes_read)
                            })) {
                            return;
                        }
                    }
                    cursor += requested;
                }
            }
            if (end <= address) {
                break;
            }
            address = end;
        }
    }

    [[nodiscard]] bool plausible_controller(
        const std::uintptr_t candidate
    ) const {
        const auto temperature = read<float>(
            candidate + controller_state_offset + 0x34U
        );
        const auto illuminance = read<float>(
            candidate + controller_state_offset + 0x38U
        );
        const auto altitude = read<float>(
            candidate + controller_state_offset + 0xA4U
        );
        return temperature.has_value() && illuminance.has_value() &&
            altitude.has_value() && std::isfinite(*temperature) &&
            std::isfinite(*illuminance) && std::isfinite(*altitude) &&
            *temperature >= 1000.0F && *temperature <= 20000.0F &&
            *illuminance >= 0.0F && *illuminance <= 500000.0F &&
            *altitude >= -180.0F && *altitude <= 180.0F;
    }

    [[nodiscard]] std::optional<std::pair<std::uintptr_t, std::string>>
    find_controller() const {
        const auto expected = module_base_ + controller_vtable_rva;
        std::optional<std::pair<std::uintptr_t, std::string>> result;
        scan_private_regions([
            &result,
            expected,
            this
        ](const std::uintptr_t base, const std::span<const std::byte> data) {
            for (std::size_t offset{}; offset + sizeof(expected) <= data.size();
                 offset += alignof(std::uintptr_t)) {
                std::uintptr_t value{};
                std::memcpy(&value, data.data() + offset, sizeof(value));
                if (value != expected) {
                    continue;
                }
                const auto candidate = base + offset;
                const auto profile = read_game_string(
                    candidate + controller_profile_offset
                );
                if (!profile.has_value() || !plausible_controller(candidate)) {
                    continue;
                }
                if (profile->starts_with("Forte_") ||
                    profile->starts_with("Woodstock_")) {
                    result = std::pair{candidate, *profile};
                    return false;
                }
            }
            return true;
        });
        return result;
    }

    [[nodiscard]] bool validate_source(
        const std::uintptr_t candidate,
        const std::string_view profile
    ) const {
        const auto name = read_game_string(candidate + source_profile_offset);
        if (!name.has_value() || *name != profile) {
            return false;
        }
        constexpr std::array offsets{
            0x250U, 0x260U, 0x270U, 0x2A0U, 0x2B0U,
            0x300U, 0x320U, 0x458U, 0x4F8U, 0x6C0U,
        };
        const auto expected = module_base_ + scalar_curve_vtable_rva;
        for (const auto offset : offsets) {
            const auto vtable = read<std::uintptr_t>(candidate + offset);
            if (!vtable.has_value() || *vtable != expected) {
                return false;
            }
        }
        const auto fog_preset = read<std::uintptr_t>(
            candidate + source_fog_preset_offset
        );
        return fog_preset.has_value() && *fog_preset != 0U &&
            read<std::uintptr_t>(*fog_preset).has_value();
    }

    [[nodiscard]] std::optional<std::uintptr_t> find_source(
        const std::string_view profile
    ) const {
        std::optional<std::uintptr_t> result;
        // Short MSVC strings are inline, so their bytes identify the enclosing
        // source directly. Longer profile names live in a separate heap block
        // and require the vtable-based fallback below.
        if (profile.size() < 16U) {
            scan_private_regions([
                &result,
                profile,
                this
            ](const std::uintptr_t base, const std::span<const std::byte> data) {
                if (profile.empty() || data.size() < profile.size()) {
                    return true;
                }
                const auto first = reinterpret_cast<const char*>(data.data());
                const auto last = first + data.size();
                auto cursor = first;
                while (cursor + profile.size() <= last) {
                    const auto found = std::search(
                        cursor,
                        last,
                        profile.begin(),
                        profile.end()
                    );
                    if (found == last) {
                        break;
                    }
                    const auto match = base + static_cast<std::uintptr_t>(
                        found - first
                    );
                    if (match >= source_profile_offset) {
                        const auto candidate = match - source_profile_offset;
                        if (validate_source(candidate, profile)) {
                            result = candidate;
                            return false;
                        }
                    }
                    cursor = found + 1;
                }
                return true;
            });
        }
        if (result.has_value()) {
            return result;
        }

        const auto expected_curve = module_base_ + scalar_curve_vtable_rva;
        scan_private_regions([
            &result,
            expected_curve,
            profile,
            this
        ](const std::uintptr_t base, const std::span<const std::byte> data) {
            for (std::size_t offset{};
                 offset + sizeof(expected_curve) <= data.size();
                 offset += alignof(std::uintptr_t)) {
                std::uintptr_t value{};
                std::memcpy(&value, data.data() + offset, sizeof(value));
                if (value != expected_curve) {
                    continue;
                }
                const auto match = base + offset;
                if (match < 0x250U) {
                    continue;
                }
                const auto candidate = match - 0x250U;
                if (validate_source(candidate, profile)) {
                    result = candidate;
                    return false;
                }
            }
            return true;
        });
        return result;
    }

    [[nodiscard]] std::optional<std::uintptr_t> weather_manager() const {
        const auto manager = read<std::uintptr_t>(
            module_base_ + weather_manager_slot_rva
        );
        return manager.has_value() && *manager != 0U
            ? manager
            : std::nullopt;
    }

    [[nodiscard]] std::optional<float> natural_hour() const {
        const auto manager = weather_manager();
        const auto value = manager.has_value()
            ? read<float>(*manager + weather_time_offset)
            : std::nullopt;
        if (!value.has_value() || !std::isfinite(*value)) {
            return std::nullopt;
        }
        auto normalized = std::fmod(*value, 1.0F);
        if (normalized < 0.0F) {
            normalized += 1.0F;
        }
        return normalized * 24.0F;
    }

    [[nodiscard]] std::optional<std::pair<std::uint64_t, double>>
    calibrate_clock(std::wstring& error) const {
        const auto clock = read<std::uintptr_t>(
            module_base_ + clock_manager_slot_rva
        );
        const auto weather = weather_manager();
        if (!clock.has_value() || *clock == 0U || !weather.has_value()) {
            error = L"FH6 clock state is unavailable";
            return std::nullopt;
        }

        std::vector<double> ticks_per_hour;
        auto previous_tick = read<std::uint64_t>(
            *clock + clock_timestamp_offset
        );
        auto previous_time = read<float>(*weather + weather_time_offset);
        if (!previous_tick.has_value() || !previous_time.has_value()) {
            error = L"Could not read the FH6 clock";
            return std::nullopt;
        }
        for (int sample{}; sample < 10; ++sample) {
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
            const auto tick = read<std::uint64_t>(
                *clock + clock_timestamp_offset
            );
            const auto time = read<float>(*weather + weather_time_offset);
            if (!tick.has_value() || !time.has_value()) {
                continue;
            }
            auto time_delta = static_cast<double>(*time - *previous_time);
            if (time_delta < -0.5) {
                time_delta += 1.0;
            } else if (time_delta > 0.5) {
                time_delta -= 1.0;
            }
            if (*tick > *previous_tick && time_delta > 0.000001) {
                const auto ratio = static_cast<double>(
                    *tick - *previous_tick
                ) / (time_delta * 24.0);
                if (std::isfinite(ratio) && ratio > 1.0e6 && ratio < 1.0e12) {
                    ticks_per_hour.push_back(ratio);
                }
            }
            previous_tick = tick;
            previous_time = time;
        }
        if (ticks_per_hour.size() < 3U) {
            error = L"FH6 time was not advancing enough to calibrate";
            return std::nullopt;
        }
        std::ranges::sort(ticks_per_hour);
        return std::pair{
            *previous_tick,
            ticks_per_hour[ticks_per_hour.size() / 2U],
        };
    }

    [[nodiscard]] bool install_time_override(
        const float target_hour,
        std::wstring& error
    ) {
        const auto clock = read<std::uintptr_t>(
            module_base_ + clock_manager_slot_rva
        );
        if (!clock.has_value() || *clock == 0U) {
            error = L"FH6 clock manager is unavailable";
            return false;
        }
        const auto provider = *clock + clock_provider_offset;
        const auto vtable = read<std::uintptr_t>(provider);
        const auto expected_vtable = module_base_ + clock_provider_vtable_rva;
        if (!vtable.has_value() || *vtable != expected_vtable) {
            error = L"FH6 clock provider did not match this game build";
            return false;
        }
        std::array<std::byte, clock_vtable_size> table{};
        if (!read_bytes(*vtable, table.data(), table.size())) {
            error = L"Could not read the FH6 clock provider";
            return false;
        }
        std::uintptr_t getter{};
        std::uintptr_t setter{};
        std::memcpy(&getter, table.data() + clock_getter_slot, sizeof(getter));
        std::memcpy(&setter, table.data() + clock_setter_slot, sizeof(setter));
        if (getter != module_base_ + clock_getter_rva) {
            error = L"FH6 clock getter did not match this game build";
            return false;
        }
        if (setter != module_base_ + clock_setter_rva) {
            error = L"FH6 clock setter did not match this game build";
            return false;
        }

        const auto calibration = calibrate_clock(error);
        if (!calibration.has_value()) {
            if (error.empty()) {
                error = L"Could not read the current FH6 time";
            }
            return false;
        }

        const auto allocation = reinterpret_cast<std::uintptr_t>(
            VirtualAllocEx(
                process_.get(),
                nullptr,
                time_allocation_size,
                MEM_COMMIT | MEM_RESERVE,
                PAGE_READWRITE
            )
        );
        if (allocation == 0U) {
            error = windows_error_text(L"VirtualAllocEx(time override)");
            return false;
        }

        std::array<std::byte, time_allocation_size> payload{};
        std::memcpy(
            payload.data() + time_vtable_offset,
            table.data(),
            table.size()
        );
        std::memcpy(
            payload.data() + time_vtable_offset + clock_setter_slot,
            &getter,
            sizeof(getter)
        );
        if (!write_bytes(allocation, payload.data(), payload.size())) {
            error = windows_error_text(L"WriteProcessMemory(time override)");
            return false;
        }
        const auto remote_vtable = allocation + time_vtable_offset;
        if (!write_bytes(provider, &remote_vtable, sizeof(remote_vtable))) {
            error = windows_error_text(L"WriteProcessMemory(clock provider)");
            return false;
        }
        const auto installed = read<std::uintptr_t>(provider);
        if (!installed.has_value() || *installed != remote_vtable) {
            (void)write_bytes(provider, &expected_vtable, sizeof(expected_vtable));
            error = L"FH6 rejected the fixed-time clock provider";
            return false;
        }

        const auto timestamp_address = *clock + clock_timestamp_offset;
        auto frozen_timestamp = read<std::uint64_t>(timestamp_address);
        int stable_samples{};
        for (int sample{}; sample < 20 && stable_samples < 3; ++sample) {
            std::this_thread::sleep_for(std::chrono::milliseconds{20});
            const auto current = read<std::uint64_t>(timestamp_address);
            if (!current.has_value()) {
                continue;
            }
            stable_samples = frozen_timestamp.has_value() &&
                *current == *frozen_timestamp
                ? stable_samples + 1
                : 0;
            frozen_timestamp = current;
        }
        const auto base_hour = natural_hour();
        if (!frozen_timestamp.has_value() || stable_samples < 3 ||
            !base_hour.has_value()) {
            (void)write_bytes(provider, &expected_vtable, sizeof(expected_vtable));
            error = L"FH6 clock timestamp did not freeze";
            return false;
        }

        time_base_hour_ = *base_hour;
        time_base_timestamp_ = *frozen_timestamp;
        time_original_timestamp_ = *frozen_timestamp;
        time_ticks_per_hour_ = calibration->second;
        auto delta = static_cast<double>(target_hour - time_base_hour_);
        while (delta > 12.0) delta -= 24.0;
        while (delta < -12.0) delta += 24.0;
        const auto shifted = static_cast<long double>(time_base_timestamp_) +
            static_cast<long double>(delta * time_ticks_per_hour_);
        if (shifted < 0.0L ||
            shifted > static_cast<long double>(UINT64_MAX)) {
            (void)write_bytes(provider, &expected_vtable, sizeof(expected_vtable));
            error = L"Requested FH6 time is outside the clock range";
            return false;
        }
        const auto desired = static_cast<std::uint64_t>(std::llround(shifted));
        if (!write_bytes(timestamp_address, &desired, sizeof(desired))) {
            (void)write_bytes(provider, &expected_vtable, sizeof(expected_vtable));
            error = windows_error_text(L"WriteProcessMemory(clock timestamp)");
            return false;
        }
        time_clock_manager_ = *clock;
        time_provider_ = provider;
        time_original_vtable_ = expected_vtable;
        time_allocation_ = allocation;
        time_timestamp_address_ = timestamp_address;
        time_timestamp_value_ = desired;
        time_remote_vtable_ = remote_vtable;
        time_hour_ = target_hour;
        time_override_active_ = true;
        return true;
    }

    [[nodiscard]] bool restore_time_override() noexcept {
        if (!time_override_active_) {
            return true;
        }
        bool restored = false;
        if (process_ && WaitForSingleObject(process_.get(), 0U) == WAIT_TIMEOUT) {
            const auto manager = read<std::uintptr_t>(
                module_base_ + clock_manager_slot_rva
            );
            const auto active_vtable = read<std::uintptr_t>(time_provider_);
            if (manager.has_value() && *manager == time_clock_manager_ &&
                active_vtable.has_value()) {
                restored = *active_vtable == time_original_vtable_ ||
                    (*active_vtable == time_remote_vtable_ &&
                        write_bytes(
                            time_timestamp_address_,
                            &time_original_timestamp_,
                            sizeof(time_original_timestamp_)
                        ) &&
                        write_bytes(
                            time_provider_,
                            &time_original_vtable_,
                            sizeof(time_original_vtable_)
                        ));
            }
        }
        // Deliberately keep the remote page allocated until FH6 exits. Even
        // after the original vtable is restored, a game thread may still be
        // returning through the cloned provider table.
        time_override_active_ = false;
        time_clock_manager_ = 0U;
        time_provider_ = 0U;
        time_original_vtable_ = 0U;
        time_allocation_ = 0U;
        time_timestamp_address_ = 0U;
        time_timestamp_value_ = 0U;
        time_remote_vtable_ = 0U;
        return restored;
    }

    [[nodiscard]] std::optional<std::vector<std::uintptr_t>> value_slots(
        const std::size_t field_index
    ) const {
        if (field_index >= fields.size()) {
            return std::nullopt;
        }
        const auto curve = source_ + fields[field_index].source_offset;
        const auto payload = read<std::uintptr_t>(curve + 8U);
        const auto backend = payload.has_value()
            ? read<std::uintptr_t>(*payload + 8U)
            : std::nullopt;
        const auto descriptors = backend.has_value()
            ? read<std::uintptr_t>(*backend + 8U)
            : std::nullopt;
        if (!descriptors.has_value()) {
            return std::nullopt;
        }
        const auto mode = read<std::uint32_t>(*descriptors);
        const auto begin = read<std::uintptr_t>(*descriptors + 8U);
        const auto end = read<std::uintptr_t>(*descriptors + 16U);
        if (!mode.has_value() || *mode != 0U || !begin.has_value() ||
            !end.has_value() || *end <= *begin || *end - *begin > 0x10000U ||
            (*end - *begin) % 8U != 0U) {
            return std::nullopt;
        }
        std::vector<std::uintptr_t> result;
        for (auto address = *begin + 4U; address < *end; address += 8U) {
            const auto value = read<float>(address);
            if (!value.has_value() || !std::isfinite(*value)) {
                return std::nullopt;
            }
            result.push_back(address);
        }
        return result.empty()
            ? std::nullopt
            : std::optional<std::vector<std::uintptr_t>>{std::move(result)};
    }

    [[nodiscard]] bool restore_weather_overrides(
        std::wstring& status
    ) noexcept {
        if (originals_.empty()) {
            overridden_.fill(false);
            status = L"No authored weather overrides are active";
            return true;
        }
        if (!process_ || WaitForSingleObject(process_.get(), 0U) != WAIT_TIMEOUT ||
            !validate_source(source_, profile_)) {
            originals_.clear();
            overridden_.fill(false);
            status = L"FH6 weather source changed; stale overrides were discarded";
            return false;
        }
        bool restored = true;
        for (const auto& [address, value] : originals_) {
            restored = write_float(address, value) && restored;
        }
        originals_.clear();
        overridden_.fill(false);
        status = restored
            ? L"All weather curves restored to FH6 control"
            : L"One or more weather curves could not be restored";
        return restored;
    }

    [[nodiscard]] bool attach(std::wstring& status) {
        const auto started = std::chrono::steady_clock::now();
        const auto process_id = find_process_id();
        if (!process_id.has_value()) {
            status = L"FH6 is not running";
            return false;
        }
        const auto module = find_module(*process_id);
        if (!module.has_value()) {
            status = L"FH6 module could not be enumerated";
            return false;
        }
        if (module->size != supported_module_size) {
            std::wostringstream text;
            text << L"Unsupported FH6 image size 0x" << std::hex << module->size;
            status = text.str();
            return false;
        }

        const auto preserve_time = time_override_active_ && process_ &&
            process_id_ == *process_id && module_base_ == module->base &&
            module_size_ == module->size &&
            WaitForSingleObject(process_.get(), 0U) == WAIT_TIMEOUT;
        if (preserve_time) {
            std::wstring ignored;
            (void)restore_weather_overrides(ignored);
            controller_ = 0U;
            source_ = 0U;
            profile_.clear();
            status_.clear();
        } else {
            detach(true);
            UniqueHandle process{OpenProcess(
                PROCESS_QUERY_INFORMATION | PROCESS_VM_READ |
                    PROCESS_VM_OPERATION | PROCESS_VM_WRITE | SYNCHRONIZE,
                FALSE,
                *process_id
            )};
            if (!process) {
                status = windows_error_text(L"OpenProcess(FH6)");
                return false;
            }
            process_ = std::move(process);
            process_id_ = *process_id;
            module_base_ = module->base;
            module_size_ = module->size;
        }

        const auto controller = find_controller();
        if (!controller.has_value()) {
            status = L"Active weather controller was not found";
            if (!preserve_time) {
                detach(false);
            }
            return false;
        }
        controller_ = controller->first;
        profile_ = controller->second;
        const auto source = find_source(profile_);
        if (!source.has_value()) {
            status = L"Authored source for " + std::wstring{
                profile_.begin(), profile_.end()
            } + L" was not found";
            controller_ = 0U;
            profile_.clear();
            if (!preserve_time) {
                detach(false);
            }
            return false;
        }
        source_ = *source;
        const auto elapsed = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - started
        ).count();
        std::wostringstream text;
        text << L"Attached to " << std::wstring{profile_.begin(), profile_.end()}
             << L" in " << std::fixed << std::setprecision(1) << elapsed
             << L" s — move a slider to override that field";
        status_ = text.str();
        status = status_;
        return true;
    }

    void detach(const bool restore_overrides) noexcept {
        if (restore_overrides) {
            std::wstring ignored;
            (void)restore_all(ignored);
        } else {
            (void)restore_time_override();
        }
        process_.reset();
        process_id_ = 0U;
        module_base_ = 0U;
        module_size_ = 0U;
        controller_ = 0U;
        source_ = 0U;
        profile_.clear();
        status_.clear();
        originals_.clear();
        overridden_.fill(false);
    }

    [[nodiscard]] bool attached() const noexcept {
        return process_ && controller_ != 0U && source_ != 0U;
    }

    [[nodiscard]] bool healthy() const noexcept {
        if (!attached() || WaitForSingleObject(process_.get(), 0U) != WAIT_TIMEOUT) {
            return false;
        }
        const auto controller_vtable = read<std::uintptr_t>(controller_);
        const auto profile = read_game_string(controller_ + controller_profile_offset);
        return controller_vtable.has_value() &&
            *controller_vtable == module_base_ + controller_vtable_rva &&
            profile.has_value() && *profile == profile_ &&
            validate_source(source_, profile_);
    }

    [[nodiscard]] std::optional<float> current_hour(
        std::wstring& error
    ) const {
        if (!process_ || WaitForSingleObject(process_.get(), 0U) != WAIT_TIMEOUT) {
            error = L"FH6 is no longer running";
            return std::nullopt;
        }
        if (time_override_active_) {
            const auto manager = read<std::uintptr_t>(
                module_base_ + clock_manager_slot_rva
            );
            const auto active_vtable = read<std::uintptr_t>(time_provider_);
            const auto active_timestamp = read<std::uint64_t>(
                time_timestamp_address_
            );
            if (!manager.has_value() || *manager != time_clock_manager_ ||
                !active_vtable.has_value() ||
                *active_vtable != time_remote_vtable_ ||
                !active_timestamp.has_value() ||
                *active_timestamp != time_timestamp_value_) {
                error = L"FH6 clock source changed; press Refresh";
                return std::nullopt;
            }
            return time_hour_;
        }
        const auto hour = natural_hour();
        if (!hour.has_value()) {
            error = L"Could not read the current FH6 time";
            return std::nullopt;
        }
        error.clear();
        return hour;
    }

    [[nodiscard]] bool set_hour(
        const float hour,
        std::wstring& error
    ) {
        if (!std::isfinite(hour) || hour < 0.0F || hour >= 24.0F) {
            error = L"Time of day must be between 0 and 24 hours";
            return false;
        }
        if (!process_ || WaitForSingleObject(process_.get(), 0U) != WAIT_TIMEOUT) {
            error = L"FH6 is no longer running";
            return false;
        }
        if (!time_override_active_) {
            if (!install_time_override(hour, error)) {
                return false;
            }
        } else {
            const auto manager = read<std::uintptr_t>(
                module_base_ + clock_manager_slot_rva
            );
            const auto active_vtable = read<std::uintptr_t>(time_provider_);
            if (!manager.has_value() || *manager != time_clock_manager_ ||
                !active_vtable.has_value() ||
                *active_vtable != time_remote_vtable_) {
                error = L"FH6 clock source changed; press Refresh";
                return false;
            }
            auto delta = static_cast<double>(hour - time_base_hour_);
            while (delta > 12.0) delta -= 24.0;
            while (delta < -12.0) delta += 24.0;
            const auto shifted = static_cast<long double>(time_base_timestamp_) +
                static_cast<long double>(delta * time_ticks_per_hour_);
            if (shifted < 0.0L ||
                shifted > static_cast<long double>(UINT64_MAX)) {
                error = L"Requested FH6 time is outside the clock range";
                return false;
            }
            const auto desired = static_cast<std::uint64_t>(
                std::llround(shifted)
            );
            if (!write_bytes(
                    time_timestamp_address_,
                    &desired,
                    sizeof(desired)
                )) {
                error = windows_error_text(L"WriteProcessMemory(time value)");
                return false;
            }
            const auto persisted = read<std::uint64_t>(time_timestamp_address_);
            if (!persisted.has_value() || *persisted != desired) {
                error = L"FH6 did not retain the requested clock timestamp";
                return false;
            }
            time_timestamp_value_ = desired;
            time_hour_ = hour;
        }
        std::wostringstream text;
        text << L"Time fixed at " << std::fixed << std::setprecision(2)
             << hour << L" h — Restore all returns to natural time";
        status_ = text.str();
        error.clear();
        return true;
    }

    [[nodiscard]] std::optional<float> current_value(
        const std::size_t field_index,
        std::wstring& error
    ) const {
        if (field_index >= fields.size()) {
            error = L"Invalid weather field";
            return std::nullopt;
        }
        if (!healthy()) {
            error = L"Weather session changed; press Refresh";
            return std::nullopt;
        }
        const auto& field = fields[field_index];
        const auto output = read<float>(
            controller_ + controller_state_offset + field.destination_offset
        );
        if (!output.has_value() || !std::isfinite(*output)) {
            error = L"Could not read live weather value";
            return std::nullopt;
        }
        return *output * field.output_to_source_scale;
    }

    [[nodiscard]] bool set_value(
        const std::size_t field_index,
        const float value,
        std::wstring& error
    ) {
        if (field_index >= fields.size() || !std::isfinite(value)) {
            error = L"Invalid weather value";
            return false;
        }
        if (!healthy()) {
            error = L"Weather session changed; press Refresh";
            return false;
        }
        const auto slots = value_slots(field_index);
        if (!slots.has_value()) {
            error = L"The authored curve could not be resolved";
            return false;
        }
        for (const auto address : *slots) {
            if (!originals_.contains(address)) {
                const auto original = read<float>(address);
                if (!original.has_value()) {
                    error = L"Could not capture the original curve value";
                    return false;
                }
                originals_.emplace(address, *original);
            }
        }
        for (const auto address : *slots) {
            if (!write_float(address, value)) {
                error = windows_error_text(L"WriteProcessMemory(weather)");
                return false;
            }
        }
        overridden_[field_index] = true;
        std::wostringstream text;
        text << L"Overriding " << fields[field_index].ui.label
             << L" — Restore all returns control to FH6";
        status_ = text.str();
        error.clear();
        return true;
    }

    [[nodiscard]] bool restore_all(std::wstring& status) noexcept {
        const auto had_time_override = time_override_active_;
        const auto time_restored = restore_time_override();
        const auto had_weather_overrides = !originals_.empty();
        std::wstring weather_status;
        const auto weather_restored = restore_weather_overrides(weather_status);
        const auto restored = weather_restored && time_restored;
        if (!had_time_override && !had_weather_overrides) {
            status = attached()
                ? L"No weather or time overrides are active"
                : L"Weather tuner is detached";
        } else if (restored) {
            status = had_time_override && had_weather_overrides
                ? L"Natural time and all weather curves restored"
                : (had_time_override
                    ? L"Natural FH6 time restored"
                    : L"All weather curves restored to FH6 control");
        } else {
            status = L"One or more time/weather overrides could not be restored";
        }
        status_ = status;
        return restored;
    }

    UniqueHandle process_;
    DWORD process_id_{};
    std::uintptr_t module_base_{};
    std::size_t module_size_{};
    std::uintptr_t controller_{};
    std::uintptr_t source_{};
    std::string profile_;
    std::wstring status_;
    std::map<std::uintptr_t, float> originals_;
    std::array<bool, weather_field_count> overridden_{};
    bool time_override_active_{};
    std::uintptr_t time_clock_manager_{};
    std::uintptr_t time_provider_{};
    std::uintptr_t time_original_vtable_{};
    std::uintptr_t time_allocation_{};
    std::uintptr_t time_timestamp_address_{};
    std::uintptr_t time_remote_vtable_{};
    std::uint64_t time_base_timestamp_{};
    std::uint64_t time_original_timestamp_{};
    std::uint64_t time_timestamp_value_{};
    double time_ticks_per_hour_{};
    float time_base_hour_{};
    float time_hour_{};
};

std::span<const WeatherFieldDefinition>
weather_field_definitions() noexcept {
    static const auto definitions = [] {
        std::array<WeatherFieldDefinition, weather_field_count> result{};
        for (std::size_t index{}; index < result.size(); ++index) {
            result[index] = fields[index].ui;
        }
        return result;
    }();
    return definitions;
}

WeatherTunerSession::WeatherTunerSession()
    : impl_(std::make_unique<Impl>()) {}

WeatherTunerSession::~WeatherTunerSession() {
    impl_->detach(true);
}

bool WeatherTunerSession::attach(std::wstring& status) {
    return impl_->attach(status);
}

void WeatherTunerSession::detach(const bool restore_overrides) noexcept {
    impl_->detach(restore_overrides);
}

bool WeatherTunerSession::attached() const noexcept {
    return impl_->attached();
}

std::wstring WeatherTunerSession::profile_name() const {
    const auto& profile = impl_->profile_;
    return {profile.begin(), profile.end()};
}

std::wstring WeatherTunerSession::status() const {
    return impl_->status_;
}

bool WeatherTunerSession::healthy() const noexcept {
    return impl_->healthy();
}

bool WeatherTunerSession::overridden(const std::size_t field_index) const noexcept {
    return field_index < impl_->overridden_.size() && impl_->overridden_[field_index];
}

bool WeatherTunerSession::time_overridden() const noexcept {
    return impl_->time_override_active_;
}

std::optional<float> WeatherTunerSession::current_hour(
    std::wstring& error
) const {
    return impl_->current_hour(error);
}

bool WeatherTunerSession::set_hour(
    const float hour,
    std::wstring& error
) {
    return impl_->set_hour(hour, error);
}

std::optional<float> WeatherTunerSession::current_value(
    const std::size_t field_index,
    std::wstring& error
) const {
    return impl_->current_value(field_index, error);
}

bool WeatherTunerSession::set_value(
    const std::size_t field_index,
    const float value,
    std::wstring& error
) {
    return impl_->set_value(field_index, value, error);
}

bool WeatherTunerSession::restore_all(std::wstring& status) noexcept {
    return impl_->restore_all(status);
}

}  // namespace xrfb::fh6

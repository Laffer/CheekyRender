#include "xrfb/control_protocol.hpp"
#include "xrfb/display_age_live_status.hpp"
#include "xrfb/deployment.hpp"
#include "xrfb/runtime_settings.hpp"
#include "xrfb/resolution.hpp"
#include "xrfb/shared_control_region.hpp"

#include "fh6_weather_tuner.hpp"

#include <Windows.h>
#include <CommCtrl.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <Shellapi.h>
#include <TlHelp32.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

// WPF keeps the native controller hidden. Modal prompts must be owned by
// the visible frontend instead, so Windows keeps them above that window.
int launcher_message_box(HWND owner, LPCWSTR text, LPCWSTR title, UINT flags) {
    if (owner != nullptr && !IsWindowVisible(owner)) {
        const auto visible_owner = GetWindow(owner, GW_OWNER);
        if (visible_owner != nullptr && IsWindowVisible(visible_owner)) owner = visible_owner;
    }
    return MessageBoxW(owner, text, title, flags | MB_SETFOREGROUND);
}

constexpr wchar_t release_version[] = L"0.2.3";
constexpr wchar_t window_class_name[] = L"CheekyRenderControllerWindow";
constexpr wchar_t color_tuning_window_class_name[] =
    L"CheekyRenderColorTuningWindow";
constexpr wchar_t weather_tuning_window_class_name[] =
    L"CheekyRenderWeatherTuningWindow";
constexpr UINT_PTR status_timer_id = 1U;
constexpr UINT status_timer_ms = 500U;
// WPF front-end IPC; deliberately reuse the existing native process controller.
constexpr UINT wpf_bridge_reload = WM_APP + 0x310U;
constexpr UINT wpf_bridge_action = WM_APP + 0x311U;

constexpr std::uint32_t process_diagnostics_flags =
    static_cast<std::uint32_t>(xrfb::ControlFlags::hook_diagnostics_reported) |
    static_cast<std::uint32_t>(xrfb::ControlFlags::hook_diagnostics_enabled) |
    static_cast<std::uint32_t>(xrfb::ControlFlags::host_diagnostics_reported) |
    static_cast<std::uint32_t>(xrfb::ControlFlags::host_diagnostics_enabled);
constexpr int toggle_dlss_nr_hotkey_id = 0x4E52;
constexpr int disable_warnings_id = 4000;

[[nodiscard]] std::wstring format_local_unix_timestamp(
    const std::uint64_t seconds
) {
    if (seconds == 0U) {
        return L"never";
    }
    const auto value = static_cast<std::time_t>(seconds);
    if (value < 0 || static_cast<std::uint64_t>(value) != seconds) {
        return L"unavailable";
    }
    std::tm local{};
    if (localtime_s(&local, &value) != 0) {
        return L"unavailable";
    }
    wchar_t buffer[32]{};
    if (std::wcsftime(
            buffer,
            std::size(buffer),
            L"%Y-%m-%d %H:%M:%S",
            &local
        ) == 0U) {
        return L"unavailable";
    }
    return buffer;
}

enum ControlId : int {
    game_edit_id = 1001,
    uninstall_button_id,
    start_button_id,
    stop_button_id,
    recenter_button_id,
    reset_camera_button_id,
    reset_all_button_id,
    mode_id,
    render_resolution_scale_id,
    render_resolution_probe_id,
    resolution_scale_id,
    exact_width_id,
    exact_height_id,
    seat_x_id,
    seat_y_id,
    seat_z_id,
    pitch_id,
    fov_id,
    world_scale_id,
    menu_scale_id,
    afr_ipd_id,
    sync_fps_id,
    frame_buffering_id,
    transport_triple_buffering_id,
    force_minimize_id,
    performance_diagnostics_id,
    vrs_mode_id,
    vrs_center_width_id,
    vrs_middle_offset_id,
    vrs_center_height_id,
    vrs_roundness_id,
    dlss_sr_match_foveated_id,
    foveated_dlss_id,
    dlss_sr_transition_width_id,
    dlss_sr_peripheral_dlaa_id,
    dlss_sr_fix_motion_blur_id,
    dlss_sr_width_id,
    dlss_sr_height_id,
    dlss_sr_peripheral_dlaa_scale_id,
    dlss_sr_preset_id,
    dlss_fg_multiplier_id,
    dlss_fg_resolution_id, dlss_fg_peripheral_id, dlss_fg_peripheral_method_id,
    dlss_fg_collapse_id,
    dlss_fg_sharp_center_id, dlss_fg_center_width_id, dlss_fg_center_height_id,
    dlss_fg_transition_width_id,
    foveated_output_id, output_focus_width_id, output_focus_height_id, output_peripheral_scale_id,
    dlss_nr_setup_id,
    dlss_neural_rendering_id,
    foveated_dlss_nr_id,
    dlss_nr_foveation_width_id,
    dlss_nr_foveation_height_id,
    dlss_nr_roundness_id,
    dlss_nr_transition_width_id,
    dlss_nr_working_scale_id,
    dlss_nr_preset_id,
    dlss_nr_intensity_id,
    dlss_nr_local_tone_id,
    dlss_nr_local_structure_id,
    dlss_nr_skin_structure_id,
    dlss_nr_automatic_mask_id,
    dlss_nr_ui_correction_id,
    dlss_nr_paper_white_id,
    dlss_nr_hdr_transfer_id,
    dlss_nr_color_strength_id,
    dlss_nr_depth_convention_id,
    dlss_nr_motion_scale_x_id,
    dlss_nr_motion_scale_y_id,
    car_lod_enabled_id,
    car_lod_distance_scale_id,
    car_lod_allow_highest_non_focus_id,
    car_lod_high_detail_capacity_id,
    color_tuning_button_id,
    afw_tuning_button_id,
    weather_tuning_button_id,
    color_processing_id,
    color_exposure_id,
    color_contrast_id,
    color_contrast_pivot_id,
    color_saturation_id,
    color_vibrance_id,
    color_temperature_id,
    color_tint_id,
    color_shadow_lift_id,
    color_black_level_id,
    color_highlights_id,
    color_filmic_curve_id,
    color_filmic_toe_id,
    color_filmic_shoulder_id,
    color_reset_id,
    open_logs_button_id,
    status_label_id,
    menu_distance_id,
    chase_fov_id,
    rendering_collapse_id,
    foveated_collapse_id,
    vehicle_lod_collapse_id,
    camera_collapse_id,
    flat_screen_collapse_id,
    dlss_sr_collapse_id,
    dlss_nr_collapse_id,
    output_collapse_id,
};

constexpr int weather_attach_id = 4801;
constexpr int weather_restore_id = 4802;
constexpr int weather_time_slider_id = 4900;
constexpr int weather_calendar_slider_id = 4901;
constexpr int weather_slider_first_id = 5000;

struct SliderControl {
    HWND label{};
    HWND track{};
    HWND value{};
    float units_per_tick{1.0F};
    int precision{2};
    bool show_sign{};
    const wchar_t* suffix{L""};
};

struct ProcessGpuUsage {
    bool running{};
    std::optional<double> percent;
    std::optional<std::uint64_t> dedicated_bytes;
};

struct GpuUsageSnapshot {
    ProcessGpuUsage forza;
    ProcessGpuUsage openxr_host;
    ProcessGpuUsage virtual_desktop;
};

class GpuUsageMonitor {
public:
    GpuUsageMonitor() noexcept = default;

    void initialize() noexcept {
        if (query_ != nullptr) return;
        if (PdhOpenQueryW(nullptr, 0U, &query_) != ERROR_SUCCESS) {
            return;
        }
        static_cast<void>(PdhAddEnglishCounterW(
                query_,
                L"\\GPU Engine(*)\\Utilization Percentage",
                0U,
                &utilization_counter_
            ));
        static_cast<void>(PdhAddEnglishCounterW(
                query_,
                L"\\GPU Process Memory(*)\\Dedicated Usage",
                0U,
                &dedicated_memory_counter_
            ));
        if (utilization_counter_ == nullptr &&
            dedicated_memory_counter_ == nullptr) {
            close();
            return;
        }
        if (PdhCollectQueryData(query_) != ERROR_SUCCESS) {
            close();
        }
    }

    GpuUsageMonitor(const GpuUsageMonitor&) = delete;
    GpuUsageMonitor& operator=(const GpuUsageMonitor&) = delete;

    ~GpuUsageMonitor() {
        close();
    }

    [[nodiscard]] GpuUsageSnapshot sample() noexcept {
        GpuUsageSnapshot snapshot{};
        initialize();
        const auto tracked_processes = find_tracked_processes(snapshot);
        if (query_ == nullptr || tracked_processes.empty()) {
            return snapshot;
        }
        if (PdhCollectQueryData(query_) != ERROR_SUCCESS) {
            return snapshot;
        }

        sample_utilization(tracked_processes, snapshot);
        sample_dedicated_memory(tracked_processes, snapshot);
        return snapshot;
    }

private:
    using TrackedProcesses = std::vector<std::pair<DWORD, std::size_t>>;

    static void close_snapshot(const HANDLE snapshot) noexcept {
        if (snapshot != INVALID_HANDLE_VALUE) {
            CloseHandle(snapshot);
        }
    }

    [[nodiscard]] static TrackedProcesses find_tracked_processes(
        GpuUsageSnapshot& usage
    ) noexcept {
        TrackedProcesses tracked;
        const auto process_snapshot = CreateToolhelp32Snapshot(
            TH32CS_SNAPPROCESS,
            0U
        );
        if (process_snapshot == INVALID_HANDLE_VALUE) {
            return tracked;
        }
        PROCESSENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        if (Process32FirstW(process_snapshot, &entry) != FALSE) {
            do {
                std::optional<std::size_t> target;
                if (_wcsicmp(entry.szExeFile, L"forzahorizon6.exe") == 0) {
                    target = 0U;
                    usage.forza.running = true;
                } else if (_wcsicmp(
                               entry.szExeFile,
                               L"xrfb-openxr-host.exe"
                           ) == 0) {
                    target = 1U;
                    usage.openxr_host.running = true;
                } else if (_wcsicmp(
                               entry.szExeFile,
                               L"VirtualDesktop.Streamer.exe"
                           ) == 0 ||
                           _wcsicmp(
                               entry.szExeFile,
                               L"VirtualDesktop.Service.exe"
                           ) == 0 ||
                           _wcsicmp(
                               entry.szExeFile,
                               L"VirtualDesktop.exe"
                           ) == 0) {
                    target = 2U;
                    usage.virtual_desktop.running = true;
                }
                if (target.has_value()) {
                    tracked.emplace_back(entry.th32ProcessID, *target);
                }
            } while (Process32NextW(process_snapshot, &entry) != FALSE);
        }
        close_snapshot(process_snapshot);
        return tracked;
    }

    [[nodiscard]] static std::optional<DWORD> parse_instance_pid(
        const std::wstring_view instance
    ) noexcept {
        constexpr std::wstring_view prefix{L"pid_"};
        if (!instance.starts_with(prefix)) {
            return std::nullopt;
        }
        const auto end = instance.find(L'_', prefix.size());
        if (end == std::wstring_view::npos || end == prefix.size()) {
            return std::nullopt;
        }
        std::uint64_t value{};
        for (const auto character : instance.substr(
                 prefix.size(),
                 end - prefix.size()
             )) {
            if (character < L'0' || character > L'9') {
                return std::nullopt;
            }
            value = value * 10U + static_cast<std::uint64_t>(
                character - L'0'
            );
            if (value > MAXDWORD) {
                return std::nullopt;
            }
        }
        return static_cast<DWORD>(value);
    }

    void sample_utilization(
        const TrackedProcesses& tracked_processes,
        GpuUsageSnapshot& snapshot
    ) const noexcept {
        if (utilization_counter_ == nullptr) {
            return;
        }
        DWORD byte_count{};
        DWORD item_count{};
        if (PdhGetFormattedCounterArrayW(
                utilization_counter_,
                PDH_FMT_DOUBLE,
                &byte_count,
                &item_count,
                nullptr
            ) != PDH_MORE_DATA || byte_count == 0U) {
            return;
        }
        std::vector<std::byte> storage(byte_count);
        auto* const items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(
            storage.data()
        );
        if (PdhGetFormattedCounterArrayW(
                utilization_counter_,
                PDH_FMT_DOUBLE,
                &byte_count,
                &item_count,
                items
            ) != ERROR_SUCCESS) {
            return;
        }
        std::array<double, 3> totals{};
        for (DWORD index{}; index < item_count; ++index) {
            const auto& item = items[index];
            const std::wstring_view instance = item.szName == nullptr
                ? std::wstring_view{}
                : std::wstring_view{item.szName};
            if ((instance.find(L"engtype_3d") == std::wstring_view::npos &&
                 instance.find(L"engtype_3D") == std::wstring_view::npos) ||
                (item.FmtValue.CStatus != PDH_CSTATUS_VALID_DATA &&
                 item.FmtValue.CStatus != PDH_CSTATUS_NEW_DATA) ||
                !std::isfinite(item.FmtValue.doubleValue)) {
                continue;
            }
            const auto pid = parse_instance_pid(instance);
            const auto process = pid.has_value()
                ? std::find_if(
                    tracked_processes.begin(),
                    tracked_processes.end(),
                    [pid](const auto& entry) { return entry.first == *pid; }
                )
                : tracked_processes.end();
            if (process != tracked_processes.end()) {
                totals[process->second] += (std::max)(
                    item.FmtValue.doubleValue,
                    0.0
                );
            }
        }
        ProcessGpuUsage* targets[]{
            &snapshot.forza,
            &snapshot.openxr_host,
            &snapshot.virtual_desktop,
        };
        for (std::size_t index{}; index < std::size(targets); ++index) {
            if (targets[index]->running) {
                targets[index]->percent = std::clamp(totals[index], 0.0, 100.0);
            }
        }
    }

    void sample_dedicated_memory(
        const TrackedProcesses& tracked_processes,
        GpuUsageSnapshot& snapshot
    ) const noexcept {
        if (dedicated_memory_counter_ == nullptr) {
            return;
        }
        DWORD byte_count{};
        DWORD item_count{};
        if (PdhGetFormattedCounterArrayW(
                dedicated_memory_counter_,
                PDH_FMT_LARGE,
                &byte_count,
                &item_count,
                nullptr
            ) != PDH_MORE_DATA || byte_count == 0U) {
            return;
        }
        std::vector<std::byte> storage(byte_count);
        auto* const items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(
            storage.data()
        );
        if (PdhGetFormattedCounterArrayW(
                dedicated_memory_counter_,
                PDH_FMT_LARGE,
                &byte_count,
                &item_count,
                items
            ) != ERROR_SUCCESS) {
            return;
        }
        std::array<std::uint64_t, 3> totals{};
        for (DWORD index{}; index < item_count; ++index) {
            const auto& item = items[index];
            if (item.szName == nullptr ||
                (item.FmtValue.CStatus != PDH_CSTATUS_VALID_DATA &&
                 item.FmtValue.CStatus != PDH_CSTATUS_NEW_DATA) ||
                item.FmtValue.largeValue < 0) {
                continue;
            }
            const auto pid = parse_instance_pid(item.szName);
            const auto process = pid.has_value()
                ? std::find_if(
                    tracked_processes.begin(),
                    tracked_processes.end(),
                    [pid](const auto& entry) { return entry.first == *pid; }
                )
                : tracked_processes.end();
            if (process != tracked_processes.end()) {
                totals[process->second] += static_cast<std::uint64_t>(
                    item.FmtValue.largeValue
                );
            }
        }
        ProcessGpuUsage* targets[]{
            &snapshot.forza,
            &snapshot.openxr_host,
            &snapshot.virtual_desktop,
        };
        for (std::size_t index{}; index < std::size(targets); ++index) {
            if (targets[index]->running) {
                targets[index]->dedicated_bytes = totals[index];
            }
        }
    }

    void close() noexcept {
        if (query_ != nullptr) {
            PdhCloseQuery(query_);
            query_ = nullptr;
            utilization_counter_ = nullptr;
            dedicated_memory_counter_ = nullptr;
        }
    }

    PDH_HQUERY query_{};
    PDH_HCOUNTER utilization_counter_{};
    PDH_HCOUNTER dedicated_memory_counter_{};
};

[[nodiscard]] std::wstring format_gpu_usage(
    const ProcessGpuUsage& usage
) {
    if (!usage.running) {
        return L"--";
    }
    if (!usage.percent.has_value()) {
        return L"n/a";
    }
    std::wostringstream text;
    text << std::fixed << std::setprecision(1) << *usage.percent << L'%';
    return text.str();
}

[[nodiscard]] std::wstring format_gpu_memory(
    const ProcessGpuUsage& usage
) {
    if (!usage.running) {
        return L"--";
    }
    if (!usage.dedicated_bytes.has_value()) {
        return L"n/a";
    }
    std::wostringstream text;
    const auto mib = static_cast<double>(*usage.dedicated_bytes) /
        (1024.0 * 1024.0);
    if (mib >= 1024.0) {
        text << std::fixed << std::setprecision(2) << mib / 1024.0 << L" GiB";
    } else {
        text << std::fixed << std::setprecision(0) << mib << L" MiB";
    }
    return text.str();
}

struct ProxyStatusFileStamp {
    std::filesystem::path path;
    bool exists{};
    std::uintmax_t size{};
    std::filesystem::file_time_type modified{};
    bool operator==(const ProxyStatusFileStamp&) const = default;
};

[[nodiscard]] ProxyStatusFileStamp proxy_status_file_stamp(const std::filesystem::path& path) {
    ProxyStatusFileStamp stamp{path};
    stamp.exists = std::filesystem::exists(path);
    if (stamp.exists) {
        stamp.size = std::filesystem::file_size(path);
        stamp.modified = std::filesystem::last_write_time(path);
    }
    return stamp;
}

struct LauncherState {
    std::filesystem::path executable_directory;
    std::filesystem::path settings_path;
    std::filesystem::path log_directory;
    std::filesystem::path host_log_path;
    std::filesystem::path render_resolution_probe_log_path;
    xrfb::SharedControlRegion control;
    xrfb::RuntimeSettings settings;
    // Status-only cache. Deployment/uninstallation still verify file contents.
    std::array<ProxyStatusFileStamp, 2> proxy_status_stamps{};
    std::optional<xrfb::ProxyFileInspection> proxy_status_inspection;
    std::wstring last_runtime_status;
    ULONGLONG last_quiet_status_tick{};
    GpuUsageMonitor gpu_usage;
    std::uint64_t settings_generation{1U};
    HWND window{};
    HWND game_edit{};
    HWND uninstall_button{};
    HWND start_button{};
    HWND stop_button{};
    HWND status_label{};
    HWND rendering_group{};
    HWND rendering_collapse{};
    HWND foveated_group{};
    HWND foveated_collapse{};
    HWND vrs_mode_label{};
    HWND vrs_description{};
    HWND vehicle_lod_group{};
    HWND vehicle_lod_collapse{};
    HWND vehicle_lod_runtime_label{};
    HWND vehicle_lod_raw_label{};
    HWND camera_group{};
    HWND camera_collapse{};
    HWND camera_view_heading{};
    HWND camera_position_heading{};
    HWND seat_position_heading{};
    HWND flat_screen_group{};
    HWND flat_screen_collapse{};
    HWND recenter_button{};
    HWND reset_camera_button{};
    HWND reset_all_button{};
    HWND color_tuning_button{};
    HWND weather_tuning_button{};
    HWND status_group{};
    HWND mode{};
    SliderControl render_resolution_scale;
    HWND render_resolution_probe_button{};
    SliderControl resolution_scale;
    HWND exact_width{};
    HWND exact_height{};
    SliderControl seat_x;
    SliderControl seat_y;
    SliderControl seat_z;
    SliderControl pitch;
    SliderControl fov;
    SliderControl world_scale;
    SliderControl menu_scale;
    SliderControl menu_distance;
    SliderControl chase_fov;
    SliderControl afr_ipd;
    HWND dlss_fg_multiplier{}, dlss_fg_multiplier_label{};
    HWND sync_fps{};
    HWND frame_buffering{};
    HWND transport_triple_buffering{};
    HWND force_minimize{};
    HWND performance_diagnostics{};
    HWND disable_warnings{};
    HWND vrs_mode{};
    SliderControl vrs_center_width;
    SliderControl vrs_middle_offset;
    SliderControl vrs_center_height;
    SliderControl vrs_roundness;
    HWND dlss_sr_match_foveated{};
    HWND dlss_fg_group{}, dlss_fg_collapse{}, dlss_fg_resolution{}, dlss_fg_resolution_label{}, dlss_fg_description{};
    HWND dlss_fg_sharp_center{};
    HWND dlss_fg_peripheral{}, dlss_fg_peripheral_label{};
    HWND dlss_fg_peripheral_method{}, dlss_fg_peripheral_method_label{};
    SliderControl dlss_fg_center_width,dlss_fg_center_height,dlss_fg_transition_width;
    HWND output_group{}, output_collapse{}, foveated_output{}, output_description{};
    SliderControl output_focus_width, output_focus_height, output_peripheral_scale;
    HWND dlss_sr_group{};
    HWND dlss_sr_collapse{};
    HWND foveated_dlss{};
    SliderControl dlss_sr_transition_width;
    HWND dlss_sr_peripheral_dlaa{};
    HWND dlss_sr_fix_motion_blur{};
    SliderControl dlss_sr_width;
    SliderControl dlss_sr_height;
    SliderControl dlss_sr_peripheral_dlaa_scale;
    HWND dlss_sr_preset_label{};
    HWND dlss_sr_preset{};
    HWND dlss_nr_setup{};
    HWND dlss_neural_rendering{};
    bool dlss_nr_hotkey_registered{};
    HWND foveated_dlss_nr{};
    HWND dlss_nr_group{};
    HWND dlss_nr_collapse{};
    SliderControl dlss_nr_working_scale;
    SliderControl dlss_nr_foveation_width;
    SliderControl dlss_nr_foveation_height;
    SliderControl dlss_nr_roundness;
    SliderControl dlss_nr_transition_width;
    HWND dlss_nr_preset_label{};
    HWND dlss_nr_preset{};
    SliderControl dlss_nr_intensity;
    SliderControl dlss_nr_local_tone;
    SliderControl dlss_nr_local_structure;
    SliderControl dlss_nr_skin_structure;
    HWND dlss_nr_automatic_mask{};
    HWND dlss_nr_ui_correction{};
    SliderControl dlss_nr_paper_white;
    SliderControl dlss_nr_hdr_transfer;
    SliderControl dlss_nr_color_strength;
    HWND dlss_nr_depth_label{};
    HWND dlss_nr_depth_convention{};
    SliderControl dlss_nr_motion_scale_x;
    SliderControl dlss_nr_motion_scale_y;
    HWND car_lod_enabled{};
    SliderControl car_lod_distance_scale;
    HWND car_lod_allow_highest_non_focus{};
    SliderControl car_lod_high_detail_capacity;
    HWND color_tuning_window{};
    HWND afw_tuning_button{}, afw_tuning_window{}, afw_moving_history{}, afw_near_history{}, afw_cutoff{}, afw_moving_cutoff{}, afw_depth_visibility{};
    std::array<HWND,xrfb::afw_threshold_count> afw_thresholds{};
    HWND weather_tuning_window{};
    HWND weather_status_label{};
    HWND weather_attach_button{};
    HWND weather_restore_button{};
    SliderControl weather_time;
    SliderControl weather_calendar;
    std::array<SliderControl, xrfb::fh6::weather_field_count> weather_sliders{};
    xrfb::fh6::WeatherTunerSession weather_session;
    bool updating_weather_controls{};
    HWND color_processing{};
    SliderControl color_exposure;
    SliderControl color_contrast;
    SliderControl color_contrast_pivot;
    SliderControl color_saturation;
    SliderControl color_vibrance;
    SliderControl color_temperature;
    SliderControl color_tint;
    SliderControl color_shadow_lift;
    SliderControl color_black_level;
    SliderControl color_highlights;
    HWND color_filmic_curve{};
    SliderControl color_filmic_toe;
    SliderControl color_filmic_shoulder;
    HANDLE host_process{};
    HANDLE game_process{};
    HANDLE render_resolution_probe_process{};
    bool render_resolution_probe_failed{};
    bool render_resolution_probe_fill_fields{};
    bool updating_controls{};
    bool no_activate_tuning{};
    bool rendering_expanded{true};
    bool foveated_expanded{};
    bool vehicle_lod_expanded{};
    bool camera_expanded{};
    bool flat_screen_expanded{};
    bool dlss_fg_expanded{};
    bool output_expanded{};
    bool dlss_sr_expanded{};
    bool dlss_nr_expanded{};
    std::vector<HWND> rendering_controls;
    std::vector<HWND> foveated_controls;
    std::vector<HWND> vehicle_lod_controls;
    std::vector<HWND> camera_controls;
    std::vector<HWND> flat_screen_controls;
    std::vector<HWND> dlss_fg_controls;
    std::vector<HWND> output_controls;
    std::vector<HWND> dlss_sr_controls;
    std::vector<HWND> dlss_nr_controls;

    explicit LauncherState(std::filesystem::path directory)
        : executable_directory(std::move(directory)),
          settings_path(xrfb::default_runtime_settings_path()),
          log_directory(settings_path.parent_path() / L"Logs"),
          host_log_path(log_directory / L"host.log"),
          render_resolution_probe_log_path(
              log_directory / L"render-resolution-probe.log"
          ),
          settings(xrfb::load_runtime_settings(settings_path)) {
        settings.afw_runtime_path = (executable_directory / L"PDAFWPlugin.dll").wstring();
        xrfb::ControlWriteGuard update{control.control()};
        // Require fresh reports instead of displaying a previous session's state.
        control.control().flags &= ~process_diagnostics_flags;
        xrfb::publish_runtime_settings(
            control.control(),
            settings,
            settings_generation
        );
        const auto fg_runtime=(executable_directory / L"host" / L"nvngx_dlssg.dll").wstring();
        std::copy_n(fg_runtime.begin(),(std::min)(fg_runtime.size(),
            std::size(control.control().dlss_fg_runtime_path)-1U),control.control().dlss_fg_runtime_path);
    }

    ~LauncherState() {
        if (host_process != nullptr) {
            CloseHandle(host_process);
        }
        if (game_process != nullptr) {
            CloseHandle(game_process);
        }
        if (render_resolution_probe_process != nullptr) {
            CloseHandle(render_resolution_probe_process);
        }
    }
};

[[nodiscard]] std::filesystem::path executable_directory() {
    std::array<wchar_t, 32768> path{};
    const auto length = GetModuleFileNameW(
        nullptr,
        path.data(),
        static_cast<DWORD>(path.size())
    );
    if (length == 0U || length >= path.size()) {
        throw std::runtime_error("GetModuleFileNameW failed");
    }
    return std::filesystem::path{
        std::wstring_view{path.data(), length}
    }.parent_path();
}

[[nodiscard]] std::wstring widen_message(const std::string& message) {
    if (message.empty()) {
        return {};
    }
    const auto size = MultiByteToWideChar(
        CP_UTF8,
        0,
        message.data(),
        static_cast<int>(message.size()),
        nullptr,
        0
    );
    if (size <= 0) {
        return std::wstring{message.begin(), message.end()};
    }
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(
        CP_UTF8,
        0,
        message.data(),
        static_cast<int>(message.size()),
        result.data(),
        size
    );
    return result;
}

void set_default_font(const HWND control) {
    SendMessageW(
        control,
        WM_SETFONT,
        reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)),
        TRUE
    );
}

HWND add_control(
    const HWND parent,
    const wchar_t* const class_name,
    const wchar_t* const text,
    const DWORD style,
    const int x,
    const int y,
    const int width,
    const int height,
    const int id = 0,
    const DWORD extended_style = 0U
) {
    const auto control = CreateWindowExW(
        extended_style,
        class_name,
        text,
        WS_CHILD | WS_VISIBLE | style,
        x,
        y,
        width,
        height,
        parent,
        id == 0 ? nullptr : reinterpret_cast<HMENU>(
            static_cast<INT_PTR>(id)
        ),
        nullptr,
        nullptr
    );
    if (control == nullptr) {
        throw std::runtime_error("CreateWindowExW(control) failed");
    }
    set_default_font(control);
    return control;
}

[[nodiscard]] std::vector<HWND> child_controls(const HWND parent) {
    std::vector<HWND> controls;
    for (auto child = GetWindow(parent, GW_CHILD); child != nullptr;
         child = GetWindow(child, GW_HWNDNEXT)) {
        controls.push_back(child);
    }
    return controls;
}

[[nodiscard]] std::vector<HWND> new_child_controls(
    const HWND parent,
    const std::vector<HWND>& existing
) {
    auto controls = child_controls(parent);
    controls.erase(
        std::remove_if(
            controls.begin(),
            controls.end(),
            [&](const HWND control) {
                return std::find(
                    existing.begin(),
                    existing.end(),
                    control
                ) != existing.end();
            }
        ),
        controls.end()
    );
    return controls;
}

void show_section_controls(
    const std::vector<HWND>& controls,
    const bool visible
) noexcept {
    for (const auto control : controls) {
        ShowWindow(control, visible ? SW_SHOWNA : SW_HIDE);
    }
}

SliderControl add_slider_row(
    const HWND parent,
    const wchar_t* const label,
    const int x,
    const int y,
    const int width,
    const int id,
    const int minimum,
    const int maximum,
    const float units_per_tick,
    const int precision,
    const bool show_sign = false,
    const wchar_t* const suffix = L""
) {
    const auto compact = width < 500;
    const auto label_width = compact ? 100 : 140;
    const auto value_width = compact ? 70 : 95;
    constexpr int gap = 8;
    const auto track_width = width - label_width - value_width - gap * 2;
    SliderControl slider{
        .label = add_control(
            parent,
            L"STATIC",
            label,
            SS_LEFT,
            x,
            y + 4,
            label_width,
            20
        ),
        .track = add_control(
            parent,
            TRACKBAR_CLASSW,
            L"",
            TBS_HORZ | TBS_NOTICKS,
            x + label_width + gap,
            y,
            track_width,
            28,
            id
        ),
        .value = add_control(
            parent,
            L"STATIC",
            L"",
            SS_RIGHT,
            x + width - value_width,
            y + 4,
            value_width,
            20
        ),
        .units_per_tick = units_per_tick,
        .precision = precision,
        .show_sign = show_sign,
        .suffix = suffix,
    };
    SendMessageW(slider.track, TBM_SETRANGEMIN, FALSE, minimum);
    SendMessageW(slider.track, TBM_SETRANGEMAX, TRUE, maximum);
    SendMessageW(slider.track, TBM_SETLINESIZE, 0, 1);
    SendMessageW(
        slider.track,
        TBM_SETPAGESIZE,
        0,
        std::max(1, (maximum - minimum) / 20)
    );
    return slider;
}

[[nodiscard]] float slider_value(const SliderControl& slider) noexcept {
    return static_cast<float>(
        SendMessageW(slider.track, TBM_GETPOS, 0, 0)
    ) * slider.units_per_tick;
}

void update_slider_readout(const SliderControl& slider) {
    wchar_t format[32]{};
    swprintf_s(
        format,
        slider.show_sign ? L"%%+.%df%%s" : L"%%.%df%%s",
        slider.precision
    );
    wchar_t text[64]{};
    swprintf_s(
        text,
        format,
        static_cast<double>(slider_value(slider)),
        slider.suffix
    );
    SetWindowTextW(slider.value, text);
}

void set_slider_value(const SliderControl& slider, const float value) {
    const auto ticks = static_cast<int>(std::lround(
        value / slider.units_per_tick
    ));
    SendMessageW(slider.track, TBM_SETPOS, TRUE, ticks);
    update_slider_readout(slider);
}

[[nodiscard]] std::wstring control_text(HWND control);

[[nodiscard]] bool color_tuning_controls_created(
    const LauncherState& state
) noexcept {
    return state.color_exposure.track != nullptr;
}

void populate_color_tuning_controls(LauncherState& state) {
    if (!color_tuning_controls_created(state)) {
        return;
    }
    SendMessageW(
        state.color_processing,
        BM_SETCHECK,
        state.settings.color_processing_enabled ? BST_CHECKED : BST_UNCHECKED,
        0
    );
    set_slider_value(state.color_exposure, state.settings.color_exposure_ev);
    set_slider_value(state.color_contrast, state.settings.color_contrast);
    set_slider_value(
        state.color_contrast_pivot,
        state.settings.color_contrast_pivot
    );
    set_slider_value(state.color_saturation, state.settings.color_saturation);
    set_slider_value(state.color_vibrance, state.settings.color_vibrance);
    set_slider_value(state.color_temperature, state.settings.color_temperature);
    set_slider_value(state.color_tint, state.settings.color_tint);
    set_slider_value(state.color_shadow_lift, state.settings.color_shadow_lift);
    set_slider_value(state.color_black_level, state.settings.color_black_level);
    set_slider_value(
        state.color_highlights,
        state.settings.color_highlights
    );
    SendMessageW(
        state.color_filmic_curve,
        BM_SETCHECK,
        state.settings.color_filmic_curve ? BST_CHECKED : BST_UNCHECKED,
        0
    );
    set_slider_value(state.color_filmic_toe, state.settings.color_filmic_toe);
    set_slider_value(
        state.color_filmic_shoulder,
        state.settings.color_filmic_shoulder
    );
}

void read_color_tuning_controls(
    const LauncherState& state,
    xrfb::RuntimeSettings& settings
) {
    if (!color_tuning_controls_created(state)) {
        return;
    }
    settings.color_processing_enabled = SendMessageW(
        state.color_processing,
        BM_GETCHECK,
        0,
        0
    ) == BST_CHECKED;
    settings.color_exposure_ev = slider_value(state.color_exposure);
    settings.color_contrast = slider_value(state.color_contrast);
    settings.color_contrast_pivot = slider_value(state.color_contrast_pivot);
    settings.color_saturation = slider_value(state.color_saturation);
    settings.color_vibrance = slider_value(state.color_vibrance);
    settings.color_temperature = slider_value(state.color_temperature);
    settings.color_tint = slider_value(state.color_tint);
    settings.color_shadow_lift = slider_value(state.color_shadow_lift);
    settings.color_black_level = slider_value(state.color_black_level);
    settings.color_highlights = slider_value(
        state.color_highlights
    );
    settings.color_filmic_curve = SendMessageW(
        state.color_filmic_curve,
        BM_GETCHECK,
        0,
        0
    ) == BST_CHECKED;
    settings.color_filmic_toe = slider_value(state.color_filmic_toe);
    settings.color_filmic_shoulder = slider_value(
        state.color_filmic_shoulder
    );
}

[[nodiscard]] SliderControl* color_tuning_slider(
    LauncherState& state,
    const HWND control
) noexcept {
    const std::array<SliderControl*, 12> sliders{
        &state.color_exposure,
        &state.color_contrast,
        &state.color_contrast_pivot,
        &state.color_saturation,
        &state.color_vibrance,
        &state.color_temperature,
        &state.color_tint,
        &state.color_shadow_lift,
        &state.color_black_level,
        &state.color_highlights,
        &state.color_filmic_toe,
        &state.color_filmic_shoulder,
    };
    const auto found = std::find_if(
        sliders.begin(),
        sliders.end(),
        [control](const SliderControl* const slider) {
            return slider->track == control;
        }
    );
    return found == sliders.end() ? nullptr : *found;
}

[[nodiscard]] bool parse_uint_control(
    HWND control,
    std::uint32_t& value
) noexcept;

[[nodiscard]] bool is_live_slider(
    const LauncherState& state,
    const HWND control
) noexcept {
    return control == state.render_resolution_scale.track ||
        control == state.resolution_scale.track ||
        control == state.seat_x.track ||
        control == state.seat_y.track || control == state.seat_z.track ||
        control == state.pitch.track || control == state.fov.track ||
        control == state.chase_fov.track ||
        control == state.world_scale.track ||
        control == state.menu_scale.track ||
        control == state.menu_distance.track ||
        control == state.afr_ipd.track ||
        control == state.vrs_center_width.track ||
        control == state.vrs_middle_offset.track ||
        control == state.vrs_center_height.track ||
        control == state.vrs_roundness.track ||
        control == state.dlss_sr_width.track ||
        control == state.dlss_sr_height.track ||
        control == state.dlss_fg_center_width.track || control == state.dlss_fg_center_height.track ||
        control == state.dlss_fg_transition_width.track ||
        control == state.output_focus_width.track ||
        control == state.output_focus_height.track ||
        control == state.output_peripheral_scale.track ||
        control == state.dlss_sr_transition_width.track ||
        control == state.dlss_sr_peripheral_dlaa_scale.track ||
        control == state.dlss_nr_foveation_width.track ||
        control == state.dlss_nr_foveation_height.track ||
        control == state.dlss_nr_roundness.track ||
        control == state.dlss_nr_transition_width.track ||
        control == state.dlss_nr_working_scale.track ||
        control == state.dlss_nr_intensity.track ||
        control == state.dlss_nr_local_tone.track ||
        control == state.dlss_nr_local_structure.track ||
        control == state.dlss_nr_skin_structure.track ||
        control == state.dlss_nr_paper_white.track ||
        control == state.dlss_nr_hdr_transfer.track ||
        control == state.dlss_nr_color_strength.track ||
        control == state.dlss_nr_motion_scale_x.track ||
        control == state.dlss_nr_motion_scale_y.track ||
        control == state.car_lod_distance_scale.track ||
        control == state.car_lod_high_detail_capacity.track;
}

void update_render_resolution_readout(const LauncherState& state) {
    std::uint32_t exact_width{};
    std::uint32_t exact_height{};
    const auto width_valid = parse_uint_control(
        state.exact_width,
        exact_width
    );
    const auto height_valid = parse_uint_control(
        state.exact_height,
        exact_height
    );
    const auto has_exact = width_valid && height_valid &&
        exact_width != 0U && exact_height != 0U;
    const auto scaled = width_valid && height_valid &&
        exact_width == 0U && exact_height == 0U;
    const auto probing = state.render_resolution_probe_process != nullptr;
    wchar_t text[128]{};
    if (has_exact) {
        swprintf_s(
            text,
            L"manual: %u x %u",
            exact_width,
            exact_height
        );
    } else if (!scaled) {
        swprintf_s(text, L"enter both dimensions, or 0 x 0");
    } else if (state.settings.render_reference_width != 0U &&
               state.settings.render_reference_height != 0U) {
        const auto extent = xrfb::resolve_render_resolution(
            state.settings.render_reference_width,
            state.settings.render_reference_height,
            slider_value(state.render_resolution_scale),
            false,
            0U,
            0U
        );
        swprintf_s(
            text,
            L"%.2fx -> %u x %u",
            static_cast<double>(slider_value(
                state.render_resolution_scale
            )),
            extent.width,
            extent.height
        );
    } else if (probing) {
        swprintf_s(
            text,
            L"%.2fx -> fetching...",
            static_cast<double>(slider_value(
                state.render_resolution_scale
            ))
        );
    } else if (state.render_resolution_probe_failed) {
        swprintf_s(
            text,
            L"%.2fx -> fetch failed",
            static_cast<double>(slider_value(
                state.render_resolution_scale
            ))
        );
    } else {
        swprintf_s(
            text,
            L"%.2fx -> click Fetch",
            static_cast<double>(slider_value(
                state.render_resolution_scale
            ))
        );
    }
    SetWindowTextW(state.render_resolution_scale.value, text);
    if (state.render_resolution_probe_button != nullptr) {
        SetWindowTextW(
            state.render_resolution_probe_button,
            probing ? L"..." :
                (state.render_resolution_probe_failed ? L"Retry" : L"Fetch")
        );
        EnableWindow(
            state.render_resolution_probe_button,
            !probing
        );
    }
}

void update_slider_readouts(const LauncherState& state) {
    update_slider_readout(state.render_resolution_scale);
    update_render_resolution_readout(state);
    update_slider_readout(state.resolution_scale);
    update_slider_readout(state.seat_x);
    update_slider_readout(state.seat_y);
    update_slider_readout(state.seat_z);
    update_slider_readout(state.pitch);
    update_slider_readout(state.fov);
    update_slider_readout(state.chase_fov);
    update_slider_readout(state.world_scale);
    update_slider_readout(state.menu_scale);
    update_slider_readout(state.menu_distance);
    update_slider_readout(state.afr_ipd);
    update_slider_readout(state.vrs_center_width);
    update_slider_readout(state.vrs_middle_offset);
    update_slider_readout(state.vrs_center_height);
    update_slider_readout(state.vrs_roundness);
    update_slider_readout(state.dlss_sr_width);
    update_slider_readout(state.dlss_sr_height);
    update_slider_readout(state.output_focus_width);
    update_slider_readout(state.output_focus_height);
    update_slider_readout(state.output_peripheral_scale);
    update_slider_readout(state.dlss_fg_center_width);
    update_slider_readout(state.dlss_fg_center_height);
    update_slider_readout(state.dlss_fg_transition_width);
    update_slider_readout(state.dlss_sr_transition_width);
    update_slider_readout(state.dlss_sr_peripheral_dlaa_scale);
    update_slider_readout(state.dlss_nr_foveation_width);
    update_slider_readout(state.dlss_nr_foveation_height);
    update_slider_readout(state.dlss_nr_roundness);
    update_slider_readout(state.dlss_nr_transition_width);
    update_slider_readout(state.dlss_nr_working_scale);
    update_slider_readout(state.dlss_nr_intensity);
    update_slider_readout(state.dlss_nr_local_tone);
    update_slider_readout(state.dlss_nr_local_structure);
    update_slider_readout(state.dlss_nr_skin_structure);
    update_slider_readout(state.dlss_nr_paper_white);
    update_slider_readout(state.dlss_nr_hdr_transfer);
    update_slider_readout(state.dlss_nr_color_strength);
    update_slider_readout(state.dlss_nr_motion_scale_x);
    update_slider_readout(state.dlss_nr_motion_scale_y);
    update_slider_readout(state.car_lod_distance_scale);
    if (slider_value(state.car_lod_high_detail_capacity) == 0.0F) {
        SetWindowTextW(
            state.car_lod_high_detail_capacity.value,
            L"Game default"
        );
    } else {
        update_slider_readout(state.car_lod_high_detail_capacity);
    }
}

[[nodiscard]] std::wstring control_text(const HWND control) {
    const auto length = GetWindowTextLengthW(control);
    std::wstring value(static_cast<std::size_t>(length) + 1U, L'\0');
    GetWindowTextW(control, value.data(), length + 1);
    value.resize(static_cast<std::size_t>(length));
    return value;
}

void set_uint_text(const HWND control, const std::uint32_t value) {
    SetWindowTextW(control, std::to_wstring(value).c_str());
}

[[nodiscard]] bool parse_uint_control(
    const HWND control,
    std::uint32_t& value
) noexcept {
    try {
        const auto text = control_text(control);
        std::size_t consumed{};
        const auto parsed = std::stoull(text, &consumed);
        if (consumed != text.size() || parsed > UINT32_MAX) {
            return false;
        }
        value = static_cast<std::uint32_t>(parsed);
        return true;
    } catch (...) {
        return false;
    }
}

void position_control(
    const HWND control,
    const int x,
    const int y,
    const int width,
    const int height
) noexcept {
    if (control != nullptr) {
        SetWindowPos(
            control,
            nullptr,
            x,
            y,
            width,
            height,
            SWP_NOACTIVATE | SWP_NOZORDER
        );
    }
}

void position_slider(
    const SliderControl& slider,
    const int x,
    const int y,
    const int width
) noexcept {
    const auto compact = width < 500;
    const auto label_width = compact ? 100 : 140;
    const auto value_width = compact ? 70 : 95;
    constexpr int gap = 8;
    const auto track_width = width - label_width - value_width - gap * 2;
    position_control(slider.label, x, y + 4, label_width, 20);
    position_control(
        slider.track,
        x + label_width + gap,
        y,
        track_width,
        28
    );
    position_control(
        slider.value,
        x + width - value_width,
        y + 4,
        value_width,
        20
    );
}

void show_slider(const SliderControl& slider, const bool visible) noexcept {
    const auto command = visible ? SW_SHOWNA : SW_HIDE;
    ShowWindow(slider.label, command);
    ShowWindow(slider.track, command);
    ShowWindow(slider.value, command);
}

void update_vrs_geometry_controls(LauncherState& state) {
    const auto matched = SendMessageW(state.dlss_sr_match_foveated, BM_GETCHECK, 0, 0) == BST_CHECKED;
    for (const auto* slider : {&state.dlss_sr_width, &state.dlss_sr_height})
        SendMessageW(slider->track, TBM_SETRANGEMIN, TRUE, matched ? 5 : 20);
    if (matched) {
        set_slider_value(state.dlss_sr_width, slider_value(state.vrs_center_width));
        set_slider_value(state.dlss_sr_height, slider_value(state.vrs_center_height));
        set_slider_value(state.vrs_roundness, 0.0F);
    }
    for (const auto* slider : {&state.dlss_sr_width, &state.dlss_sr_height, &state.vrs_roundness}) {
        EnableWindow(slider->label, !matched);
        EnableWindow(slider->track, !matched);
        EnableWindow(slider->value, !matched);
    }
}

void size_launcher_for_client(
    const HWND window,
    const int client_width,
    const int client_height
) noexcept {
    RECT bounds{0, 0, client_width, client_height};
    if (AdjustWindowRectEx(
            &bounds,
            static_cast<DWORD>(GetWindowLongPtrW(window, GWL_STYLE)),
            FALSE,
            static_cast<DWORD>(GetWindowLongPtrW(window, GWL_EXSTYLE))
        ) == FALSE) {
        return;
    }
    SetWindowPos(
        window,
        nullptr,
        0,
        0,
        bounds.right - bounds.left,
        bounds.bottom - bounds.top,
        SWP_NOMOVE | SWP_NOACTIVATE | SWP_NOZORDER
    );
}

void layout_launcher(LauncherState& state) noexcept {
    if (state.window == nullptr || state.foveated_group == nullptr) {
        return;
    }
    const auto foveated = SendMessageW(
        state.vrs_mode,
        CB_GETCURSEL,
        0,
        0
    ) == static_cast<LRESULT>(xrfb::VrsMode::tier2_foveated);
    constexpr int rendering_y = 142;
    const auto rendering_height = state.rendering_expanded ? 210 : 32;
    const auto foveated_y = rendering_y + rendering_height + 8;
    const auto foveated_height = state.foveated_expanded
        ? (foveated ? 182 : 52)
        : 32;
    const auto dlss_sr_y = foveated_y + foveated_height + 8;
    const auto dlss_sr_section_height = state.dlss_sr_expanded ? 254 : 32;
    const auto dlss_fg_y = dlss_sr_y + dlss_sr_section_height + 8;
    const auto dlss_fg_height = state.dlss_fg_expanded ? 302 : 32;
    const auto output_y = dlss_fg_y + dlss_fg_height + 8;
    const auto output_height = state.output_expanded ? 204 : 32;
    const auto dlss_nr_y = output_y + output_height + 8;
    const auto dlss_nr_height = state.dlss_nr_expanded ? 318 : 32;
    const auto vehicle_lod_y = dlss_nr_y + dlss_nr_height + 8;
    const auto vehicle_lod_height = state.vehicle_lod_expanded ? 258 : 32;
    const auto camera_y = vehicle_lod_y + vehicle_lod_height + 8;
    const auto camera_height = state.camera_expanded ? 230 : 32;
    const auto flat_screen_height = state.flat_screen_expanded ? 92 : 32;
    const auto flat_screen_y = camera_y + camera_height + 8;
    const auto actions_y = flat_screen_y + flat_screen_height + 8;
    const auto status_y = actions_y + 42;

    position_control(
        state.rendering_group,
        16,
        rendering_y,
        718,
        rendering_height
    );
    position_control(
        state.rendering_collapse,
        90,
        rendering_y + 1,
        44,
        18
    );
    SetWindowTextW(
        state.rendering_collapse,
        state.rendering_expanded ? L"Hide" : L"Show"
    );
    show_section_controls(
        state.rendering_controls,
        state.rendering_expanded
    );
    ShowWindow(state.afw_tuning_button,
        state.rendering_expanded && state.settings.mode == xrfb::VrPresentationMode::afw ? SW_SHOW : SW_HIDE);

    position_control(
        state.foveated_group,
        16,
        foveated_y,
        718,
        foveated_height
    );
    position_control(
        state.foveated_collapse,
        132,
        foveated_y + 1,
        44,
        18
    );
    SetWindowTextW(
        state.foveated_collapse,
        state.foveated_expanded ? L"Hide" : L"Show"
    );
    show_section_controls(
        state.foveated_controls,
        state.foveated_expanded
    );
    position_control(state.vrs_mode_label, 28, foveated_y + 22, 42, 20);
    position_control(state.vrs_mode, 78, foveated_y + 16, 145, 80);
    position_control(
        state.vrs_description,
        238,
        foveated_y + 22,
        286,
        20
    );
    update_vrs_geometry_controls(state);
    show_slider(
        state.vrs_center_width,
        state.foveated_expanded && foveated
    );
    show_slider(
        state.vrs_middle_offset,
        state.foveated_expanded && foveated
    );
    position_slider(state.vrs_center_width, 28, foveated_y + 50, 684);
    show_slider(state.vrs_center_height, state.foveated_expanded && foveated);
    show_slider(state.vrs_roundness, state.foveated_expanded && foveated);
    position_slider(state.vrs_center_height, 28, foveated_y + 82, 684);
    position_slider(state.vrs_roundness, 28, foveated_y + 114, 684);
    position_slider(state.vrs_middle_offset, 28, foveated_y + 146, 684);
    position_control(
        state.dlss_sr_group,
        16,
        dlss_sr_y,
        718,
        dlss_sr_section_height
    );
    position_control(
        state.dlss_sr_collapse,
        126,
        dlss_sr_y + 1,
        44,
        18
    );
    SetWindowTextW(
        state.dlss_sr_collapse,
        state.dlss_sr_expanded ? L"Hide" : L"Show"
    );
    show_section_controls(state.dlss_sr_controls, state.dlss_sr_expanded);
    position_control(state.foveated_dlss, 28, dlss_sr_y + 20, 190, 24);
    position_control(
        state.dlss_sr_preset_label,
        230,
        dlss_sr_y + 24,
        44,
        20
    );
    position_control(state.dlss_sr_preset, 278, dlss_sr_y + 18, 210, 100);
    position_control(state.dlss_sr_fix_motion_blur, 506, dlss_sr_y + 20, 210, 24);
    position_control(state.dlss_sr_match_foveated, 28, dlss_sr_y + 50, 260, 24);
    position_slider(state.dlss_sr_width, 28, dlss_sr_y + 86, 616);
    position_slider(state.dlss_sr_height, 28, dlss_sr_y + 118, 616);
    position_slider(
        state.dlss_sr_transition_width,
        28,
        dlss_sr_y + 150,
        616
    );
    position_control(
        state.dlss_sr_peripheral_dlaa,
        28,
        dlss_sr_y + 178,
        250,
        24
    );
    position_slider(
        state.dlss_sr_peripheral_dlaa_scale,
        28,
        dlss_sr_y + 210,
        616
    );
    position_control(state.dlss_fg_group, 16, dlss_fg_y, 718, dlss_fg_height);
    position_control(state.dlss_fg_collapse, 128, dlss_fg_y + 1, 44, 18);
    SetWindowTextW(state.dlss_fg_collapse, state.dlss_fg_expanded ? L"Hide" : L"Show");
    show_section_controls(state.dlss_fg_controls, state.dlss_fg_expanded);
    position_control(state.dlss_fg_resolution_label, 28, dlss_fg_y + 28, 180, 20);
    position_control(state.dlss_fg_resolution, 215, dlss_fg_y + 22, 200, 110);
    position_control(state.dlss_fg_sharp_center,28,dlss_fg_y+54,260,24);
    position_control(state.dlss_fg_peripheral_label,28,dlss_fg_y+88,180,20);
    position_control(state.dlss_fg_peripheral,215,dlss_fg_y+82,200,110);
    position_control(state.dlss_fg_peripheral_method_label,28,dlss_fg_y+120,180,20);
    position_control(state.dlss_fg_peripheral_method,215,dlss_fg_y+114,494,180);
    position_slider(state.dlss_fg_center_width,28,dlss_fg_y+148,616);
    position_slider(state.dlss_fg_center_height,28,dlss_fg_y+180,616);
    position_slider(state.dlss_fg_transition_width,28,dlss_fg_y+212,616);
    position_control(state.dlss_fg_description,28,dlss_fg_y+248,684,44);
    position_control(state.output_group, 16, output_y, 718, output_height);
    position_control(state.output_collapse, 300, output_y + 1, 44, 18);
    SetWindowTextW(state.output_collapse, state.output_expanded ? L"Hide" : L"Show");
    show_section_controls(state.output_controls, state.output_expanded);
    position_control(state.foveated_output, 28, output_y + 24, 420, 24);
    position_slider(state.output_focus_width, 28, output_y + 58, 616);
    position_slider(state.output_focus_height, 28, output_y + 90, 616);
    position_slider(state.output_peripheral_scale, 28, output_y + 122, 616);
    position_control(state.output_description, 28, output_y + 158, 684, 36);
    position_control(state.dlss_nr_group, 16, dlss_nr_y, 718, dlss_nr_height);
    position_control(
        state.dlss_nr_collapse,
        162,
        dlss_nr_y + 1,
        44,
        18
    );
    SetWindowTextW(
        state.dlss_nr_collapse,
        state.dlss_nr_expanded ? L"Hide" : L"Show"
    );
    show_section_controls(state.dlss_nr_controls, state.dlss_nr_expanded);
    position_control(
        state.dlss_nr_setup,
        28,
        dlss_nr_y + 20,
        258,
        24
    );
    position_control(
        state.dlss_neural_rendering,
        294,
        dlss_nr_y + 20,
        176,
        24
    );
    position_control(
        state.dlss_nr_preset_label,
        500,
        dlss_nr_y + 24,
        46,
        20
    );
    position_control(state.dlss_nr_preset, 552, dlss_nr_y + 18, 94, 80);
    position_control(state.foveated_dlss_nr, 28, dlss_nr_y + 50, 250, 24);
    position_slider(state.dlss_nr_foveation_width, 28, dlss_nr_y + 78, 330);
    position_slider(state.dlss_nr_foveation_height, 28, dlss_nr_y + 106, 330);
    position_slider(state.dlss_nr_roundness, 28, dlss_nr_y + 134, 330);
    position_slider(state.dlss_nr_transition_width, 28, dlss_nr_y + 162, 330);
    position_slider(state.dlss_nr_working_scale, 28, dlss_nr_y + 190, 330);
    position_slider(state.dlss_nr_intensity, 382, dlss_nr_y + 50, 330);
    position_slider(state.dlss_nr_local_tone, 382, dlss_nr_y + 78, 330);
    position_slider(state.dlss_nr_local_structure, 382, dlss_nr_y + 106, 330);
    position_slider(state.dlss_nr_skin_structure, 382, dlss_nr_y + 134, 330);
    position_slider(state.dlss_nr_paper_white, 382, dlss_nr_y + 162, 330);
    position_slider(state.dlss_nr_hdr_transfer, 382, dlss_nr_y + 190, 330);
    position_slider(state.dlss_nr_color_strength, 382, dlss_nr_y + 218, 330);
    position_slider(state.dlss_nr_motion_scale_x, 382, dlss_nr_y + 246, 330);
    position_slider(state.dlss_nr_motion_scale_y, 382, dlss_nr_y + 274, 330);
    position_control(
        state.dlss_nr_automatic_mask,
        28,
        dlss_nr_y + 220,
        132,
        24
    );
    position_control(
        state.dlss_nr_ui_correction,
        166,
        dlss_nr_y + 220,
        142,
        24
    );
    position_control(
        state.dlss_nr_depth_label,
        28,
        dlss_nr_y + 252,
        96,
        20
    );
    position_control(
        state.dlss_nr_depth_convention,
        130,
        dlss_nr_y + 246,
        170,
        90
    );

    position_control(
        state.car_lod_enabled,
        28,
        vehicle_lod_y + 20,
        260,
        24
    );
    position_control(
        state.vehicle_lod_group,
        16,
        vehicle_lod_y,
        718,
        vehicle_lod_height
    );
    position_control(
        state.vehicle_lod_collapse,
        94,
        vehicle_lod_y + 1,
        44,
        18
    );
    SetWindowTextW(
        state.vehicle_lod_collapse,
        state.vehicle_lod_expanded ? L"Hide" : L"Show"
    );
    show_section_controls(
        state.vehicle_lod_controls,
        state.vehicle_lod_expanded
    );
    position_slider(
        state.car_lod_distance_scale,
        28,
        vehicle_lod_y + 48,
        684
    );
    position_control(
        state.car_lod_allow_highest_non_focus,
        28,
        vehicle_lod_y + 80,
        300,
        24
    );
    position_slider(
        state.car_lod_high_detail_capacity,
        28,
        vehicle_lod_y + 108,
        684
    );
    position_control(
        state.vehicle_lod_runtime_label,
        28,
        vehicle_lod_y + 142,
        684,
        18
    );
    position_control(
        state.vehicle_lod_raw_label,
        28,
        vehicle_lod_y + 162,
        684,
        82
    );

    position_control(state.camera_group, 16, camera_y, 718, camera_height);
    position_control(
        state.camera_collapse,
        284,
        camera_y + 1,
        44,
        18
    );
    SetWindowTextW(
        state.camera_collapse,
        state.camera_expanded ? L"Hide" : L"Show"
    );
    show_section_controls(state.camera_controls, state.camera_expanded);
    position_control(
        state.camera_view_heading,
        28,
        camera_y + 20,
        330,
        18
    );
    position_control(
        state.camera_position_heading,
        382,
        camera_y + 20,
        330,
        18
    );
    position_slider(state.fov, 28, camera_y + 42, 330);
    position_slider(state.world_scale, 28, camera_y + 70, 330);
    position_slider(state.pitch, 28, camera_y + 98, 330);
    position_slider(state.chase_fov, 28, camera_y + 126, 330);
    position_slider(state.afr_ipd, 382, camera_y + 42, 330);
    position_control(
        state.seat_position_heading,
        382,
        camera_y + 76,
        330,
        18
    );
    position_slider(state.seat_x, 382, camera_y + 98, 330);
    position_slider(state.seat_y, 382, camera_y + 126, 330);
    position_slider(state.seat_z, 382, camera_y + 154, 330);
    position_control(
        state.reset_camera_button,
        28,
        camera_y + 192,
        170,
        28
    );
    position_control(
        state.flat_screen_group,
        16,
        flat_screen_y,
        718,
        flat_screen_height
    );
    position_control(
        state.flat_screen_collapse,
        132,
        flat_screen_y + 1,
        44,
        18
    );
    SetWindowTextW(
        state.flat_screen_collapse,
        state.flat_screen_expanded ? L"Hide" : L"Show"
    );
    show_section_controls(
        state.flat_screen_controls,
        state.flat_screen_expanded
    );
    position_slider(state.menu_scale, 28, flat_screen_y + 24, 684);
    position_slider(state.menu_distance, 28, flat_screen_y + 52, 684);

    position_control(state.color_tuning_button, 28, actions_y, 140, 32);
    position_control(state.performance_diagnostics, 178, actions_y, 374, 32);
    position_control(state.disable_warnings, 560, actions_y, 162, 32);
    position_control(state.status_group, 16, status_y, 718, 358);
    position_control(state.status_label, 28, status_y + 22, 694, 324);

    size_launcher_for_client(state.window, 760, status_y + 374);
    InvalidateRect(state.window, nullptr, TRUE);
}

void set_vehicle_lod_tuning_enabled(LauncherState& state) noexcept {
    const auto enabled = SendMessageW(
        state.car_lod_enabled,
        BM_GETCHECK,
        0,
        0
    ) == BST_CHECKED;
    for (const auto control : {
             state.car_lod_distance_scale.label,
             state.car_lod_distance_scale.track,
             state.car_lod_distance_scale.value,
             state.car_lod_allow_highest_non_focus,
             state.car_lod_high_detail_capacity.label,
             state.car_lod_high_detail_capacity.track,
             state.car_lod_high_detail_capacity.value,
         }) {
        EnableWindow(control, enabled ? TRUE : FALSE);
    }
}

void update_fg_controls(LauncherState& state) noexcept {
    if (state.settings.mode != xrfb::VrPresentationMode::afw && state.afw_tuning_window)
        DestroyWindow(state.afw_tuning_window);
    const auto foveated = state.settings.dlss_fg_sharp_center;
    const auto automatic = state.settings.mode == xrfb::VrPresentationMode::afr_dlss_fg;
    ShowWindow(state.dlss_fg_multiplier, automatic && state.rendering_expanded ? SW_SHOW : SW_HIDE);
    ShowWindow(state.dlss_fg_multiplier_label, automatic && state.rendering_expanded ? SW_SHOW : SW_HIDE);
    const bool mfg4=automatic && state.settings.dlss_fg_multiplier==4U;
    ShowWindow(state.transport_triple_buffering, !mfg4 && state.rendering_expanded ? SW_SHOW : SW_HIDE);
    for (auto control : {state.dlss_fg_peripheral, state.dlss_fg_peripheral_label,
         state.dlss_fg_peripheral_method, state.dlss_fg_peripheral_method_label,
         state.dlss_fg_center_width.label, state.dlss_fg_center_width.track, state.dlss_fg_center_width.value,
         state.dlss_fg_center_height.label, state.dlss_fg_center_height.track, state.dlss_fg_center_height.value,
         state.dlss_fg_transition_width.label, state.dlss_fg_transition_width.track, state.dlss_fg_transition_width.value})
        EnableWindow(control, foveated);
    for (auto control : {state.foveated_output,
         state.output_focus_width.label, state.output_focus_width.track, state.output_focus_width.value,
         state.output_focus_height.label, state.output_focus_height.track, state.output_focus_height.value,
         state.output_peripheral_scale.label, state.output_peripheral_scale.track, state.output_peripheral_scale.value})
        EnableWindow(control, !automatic);
    SetWindowTextW(state.output_description, automatic
        ? L"Automatic - controlled by DLSS FG. Manual settings are retained for other modes.\nNative centers retain their pixel density; generated regions use the FG scales."
        : L"Fixed center at native pixel density. Periphery scale applies to width and height.\nApplies on slider release; compare VRAM and OpenXR GPU timings below. AFW bypasses this.");
}

void populate_settings_controls(LauncherState& state) {
    state.updating_controls = true;
    if (state.afw_tuning_window) {
        SendMessageW(state.afw_moving_history, BM_SETCHECK, state.settings.afw_moving_history ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(state.afw_near_history, BM_SETCHECK, state.settings.afw_near_history_compensation ? BST_CHECKED : BST_UNCHECKED, 0);
        constexpr float cutoffs[]{0.5F, 1.0F, 2.0F, 5.0F, 10.0F, 0.0F};
        unsigned index{};
        for (unsigned i{1U}; i < std::size(cutoffs); ++i)
            if (std::abs(state.settings.afw_history_cutoff_m - cutoffs[i]) <
                std::abs(state.settings.afw_history_cutoff_m - cutoffs[index])) index = i;
        SendMessageW(state.afw_cutoff, CB_SETCURSEL, index, 0);
        unsigned moving_index{};
        for(unsigned j=1U;j<std::size(cutoffs);++j)
            if(std::abs(state.settings.afw_moving_history_cutoff_m-cutoffs[j])<
                std::abs(state.settings.afw_moving_history_cutoff_m-cutoffs[moving_index])) moving_index=j;
        SendMessageW(state.afw_moving_cutoff,CB_SETCURSEL,moving_index,0);
        SendMessageW(state.afw_depth_visibility, CB_SETCURSEL,
            xrfb::afw_depth_visibility_index(state.settings.afw_history_depth_visibility_tolerance), 0);
        for(unsigned i=0;i<xrfb::afw_threshold_count;++i)
            SendMessageW(state.afw_thresholds[i],CB_SETCURSEL,state.settings.afw_threshold_levels[i],0);
    }
    SetWindowTextW(state.game_edit, state.settings.game_path.c_str());
    SendMessageW(
        state.mode,
        CB_SETCURSEL,
        static_cast<WPARAM>(state.settings.mode),
        0
    );
    set_slider_value(
        state.render_resolution_scale,
        state.settings.render_resolution_scale
    );
    set_slider_value(
        state.resolution_scale,
        state.settings.resolution_scale
    );
    set_uint_text(state.exact_width, state.settings.exact_width);
    set_uint_text(state.exact_height, state.settings.exact_height);
    update_render_resolution_readout(state);
    SendMessageW(
        state.vrs_mode,
        CB_SETCURSEL,
        static_cast<WPARAM>(state.settings.vrs_mode),
        0
    );
    set_slider_value(
        state.vrs_center_width,
        state.settings.vrs_center_width
    );
    set_slider_value(
        state.vrs_middle_offset,
        state.settings.vrs_middle_offset
    );
    set_slider_value(state.vrs_center_height, state.settings.vrs_center_height);
    set_slider_value(state.vrs_roundness, state.settings.vrs_roundness);
    SendMessageW(state.dlss_sr_match_foveated, BM_SETCHECK,
        state.settings.dlss_sr_match_foveated ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(
        state.foveated_dlss,
        BM_SETCHECK,
        state.settings.foveated_dlss ? BST_CHECKED : BST_UNCHECKED,
        0
    );
    set_slider_value(
        state.dlss_sr_transition_width,
        state.settings.dlss_sr_transition_width
    );
    SendMessageW(state.dlss_sr_fix_motion_blur, BM_SETCHECK,
        state.settings.dlss_sr_fix_motion_blur ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(
        state.dlss_sr_peripheral_dlaa,
        BM_SETCHECK,
        state.settings.dlss_sr_peripheral_dlaa
            ? BST_CHECKED
            : BST_UNCHECKED,
        0
    );
    SendMessageW(state.dlss_fg_multiplier, CB_SETCURSEL, state.settings.dlss_fg_multiplier == 4U ? 1 : 0, 0);
    SendMessageW(state.dlss_fg_resolution, CB_SETCURSEL,
        state.settings.dlss_fg_resolution_percent / 25U - 1U, 0);
    SendMessageW(state.dlss_fg_peripheral, CB_SETCURSEL,
        state.settings.dlss_fg_peripheral_percent / 25U - 1U, 0);
    SendMessageW(state.dlss_fg_peripheral_method, CB_SETCURSEL,
        state.settings.dlss_fg_peripheral_method, 0);
    SendMessageW(state.dlss_fg_sharp_center,BM_SETCHECK,state.settings.dlss_fg_sharp_center?BST_CHECKED:BST_UNCHECKED,0);
    SendMessageW(state.foveated_output, BM_SETCHECK,
        state.settings.foveated_output ? BST_CHECKED : BST_UNCHECKED, 0);
    set_slider_value(state.output_focus_width, state.settings.output_focus_width);
    set_slider_value(state.output_focus_height, state.settings.output_focus_height);
    set_slider_value(state.output_peripheral_scale, state.settings.output_peripheral_scale);
    set_slider_value(state.dlss_fg_center_width,state.settings.dlss_fg_center_width);
    set_slider_value(state.dlss_fg_center_height,state.settings.dlss_fg_center_height);
    set_slider_value(state.dlss_fg_transition_width,state.settings.dlss_fg_transition_width);
    set_slider_value(state.dlss_sr_width, state.settings.dlss_sr_upscale_width);
    set_slider_value(
        state.dlss_sr_height,
        state.settings.dlss_sr_upscale_height
    );
    set_slider_value(
        state.dlss_sr_peripheral_dlaa_scale,
        state.settings.dlss_sr_peripheral_dlaa_scale
    );
    SendMessageW(
        state.dlss_sr_preset,
        CB_SETCURSEL,
        static_cast<WPARAM>(state.settings.dlss_sr_preset),
        0
    );
    SendMessageW(
        state.dlss_nr_setup,
        BM_SETCHECK,
        state.settings.dlss_nr_setup ? BST_CHECKED : BST_UNCHECKED,
        0
    );
    SendMessageW(
        state.dlss_neural_rendering,
        BM_SETCHECK,
        state.settings.dlss_neural_rendering ? BST_CHECKED : BST_UNCHECKED,
        0
    );
    SendMessageW(
        state.foveated_dlss_nr,
        BM_SETCHECK,
        state.settings.foveated_dlss_nr ? BST_CHECKED : BST_UNCHECKED,
        0
    );
    set_slider_value(
        state.dlss_nr_foveation_width,
        state.settings.dlss_nr_foveation_width
    );
    set_slider_value(
        state.dlss_nr_foveation_height,
        state.settings.dlss_nr_foveation_height
    );
    set_slider_value(state.dlss_nr_roundness, state.settings.dlss_nr_roundness);
    set_slider_value(
        state.dlss_nr_transition_width,
        state.settings.dlss_nr_transition_width
    );
    set_slider_value(
        state.dlss_nr_working_scale,
        state.settings.dlss_nr_working_scale
    );
    SendMessageW(
        state.dlss_nr_preset,
        CB_SETCURSEL,
        state.settings.dlss_nr_preset,
        0
    );
    set_slider_value(state.dlss_nr_intensity, state.settings.dlss_nr_intensity);
    set_slider_value(
        state.dlss_nr_local_tone,
        state.settings.dlss_nr_local_tone_strength
    );
    set_slider_value(
        state.dlss_nr_local_structure,
        state.settings.dlss_nr_local_structure_strength
    );
    set_slider_value(
        state.dlss_nr_skin_structure,
        state.settings.dlss_nr_skin_structure_strength
    );
    SendMessageW(
        state.dlss_nr_automatic_mask,
        BM_SETCHECK,
        state.settings.dlss_nr_automatic_mask ? BST_CHECKED : BST_UNCHECKED,
        0
    );
    SendMessageW(
        state.dlss_nr_ui_correction,
        BM_SETCHECK,
        state.settings.dlss_nr_ui_correction ? BST_CHECKED : BST_UNCHECKED,
        0
    );
    set_slider_value(
        state.dlss_nr_paper_white,
        state.settings.dlss_nr_paper_white_scale
    );
    set_slider_value(
        state.dlss_nr_hdr_transfer,
        state.settings.dlss_nr_hdr_transfer_strength
    );
    set_slider_value(
        state.dlss_nr_color_strength,
        state.settings.dlss_nr_color_strength
    );
    SendMessageW(
        state.dlss_nr_depth_convention,
        CB_SETCURSEL,
        static_cast<WPARAM>(state.settings.dlss_nr_depth_convention),
        0
    );
    set_slider_value(
        state.dlss_nr_motion_scale_x,
        state.settings.dlss_nr_motion_scale_x_multiplier
    );
    set_slider_value(
        state.dlss_nr_motion_scale_y,
        state.settings.dlss_nr_motion_scale_y_multiplier
    );
    SendMessageW(
        state.car_lod_enabled,
        BM_SETCHECK,
        state.settings.car_lod_enabled ? BST_CHECKED : BST_UNCHECKED,
        0
    );
    set_slider_value(
        state.car_lod_distance_scale,
        state.settings.car_lod_distance_scale
    );
    SendMessageW(
        state.car_lod_allow_highest_non_focus,
        BM_SETCHECK,
        state.settings.car_lod_allow_highest_non_focus
            ? BST_CHECKED
            : BST_UNCHECKED,
        0
    );
    set_slider_value(
        state.car_lod_high_detail_capacity,
        static_cast<float>(state.settings.car_lod_high_detail_capacity)
    );
    set_slider_value(state.seat_x, state.settings.seat_x_m);
    set_slider_value(state.seat_y, state.settings.seat_y_m);
    set_slider_value(state.seat_z, state.settings.seat_z_m);
    set_slider_value(state.pitch, state.settings.pitch_offset_degrees);
    set_slider_value(state.fov, state.settings.fov_offset_degrees);
    set_slider_value(
        state.chase_fov,
        state.settings.far_chase_fov_offset_degrees
    );
    set_slider_value(state.world_scale, state.settings.world_scale);
    populate_color_tuning_controls(state);
    set_slider_value(state.menu_scale, state.settings.menu_scale);
    set_slider_value(
        state.menu_distance,
        state.settings.menu_distance_m
    );
    set_slider_value(state.afr_ipd, state.settings.afr_ipd_offset_m);
    SendMessageW(
        state.sync_fps,
        BM_SETCHECK,
        state.settings.sync_fps ? BST_CHECKED : BST_UNCHECKED,
        0
    );
    SendMessageW(
        state.frame_buffering,
        BM_SETCHECK,
        state.settings.frame_buffering ? BST_CHECKED : BST_UNCHECKED,
        0
    );
    SendMessageW(state.transport_triple_buffering, BM_SETCHECK,
        state.settings.transport_triple_buffering ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(state.performance_diagnostics, BM_SETCHECK,
        state.settings.performance_diagnostics ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(state.disable_warnings, BM_SETCHECK,
        state.settings.disable_warnings ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(
        state.force_minimize,
        BM_SETCHECK,
        state.settings.force_minimize ? BST_CHECKED : BST_UNCHECKED,
        0
    );
    state.updating_controls = false;
    set_vehicle_lod_tuning_enabled(state);
    update_fg_controls(state);
    layout_launcher(state);
}

[[nodiscard]] bool read_settings_controls(LauncherState& state) {
    auto updated = state.settings;
    updated.game_path = control_text(state.game_edit);
    const auto selected_mode = SendMessageW(state.mode, CB_GETCURSEL, 0, 0);
    if (selected_mode < 0 || selected_mode >
        static_cast<LRESULT>(xrfb::VrPresentationMode::afr_dlss_fg)) {
        return false;
    }
    updated.mode = static_cast<xrfb::VrPresentationMode>(selected_mode);
    const auto selected_vrs = SendMessageW(
        state.vrs_mode,
        CB_GETCURSEL,
        0,
        0
    );
    if (selected_vrs < 0 || selected_vrs > 1) {
        return false;
    }
    updated.vrs_mode = static_cast<xrfb::VrsMode>(selected_vrs);
    updated.foveated_dlss = SendMessageW(
        state.foveated_dlss,
        BM_GETCHECK,
        0,
        0
    ) == BST_CHECKED;
    updated.dlss_sr_transition_width = slider_value(
        state.dlss_sr_transition_width
    );
    updated.dlss_sr_feather_transition =
        updated.dlss_sr_transition_width > 0.0F;
    updated.dlss_sr_peripheral_dlaa = SendMessageW(
        state.dlss_sr_peripheral_dlaa,
        BM_GETCHECK,
        0,
        0
    ) == BST_CHECKED;
    updated.dlss_sr_fix_motion_blur = SendMessageW(
        state.dlss_sr_fix_motion_blur, BM_GETCHECK, 0, 0
    ) == BST_CHECKED;
    const auto selected_sr_preset = SendMessageW(
        state.dlss_sr_preset,
        CB_GETCURSEL,
        0,
        0
    );
    if (selected_sr_preset < 0 || selected_sr_preset > 3) {
        return false;
    }
    updated.dlss_fg_multiplier = SendMessageW(state.dlss_fg_multiplier, CB_GETCURSEL, 0, 0) == 1 ? 4U : 2U;
    const auto fg_resolution_index = SendMessageW(state.dlss_fg_resolution, CB_GETCURSEL, 0, 0);
    updated.dlss_fg_resolution_percent = fg_resolution_index >= 0
        ? static_cast<std::uint32_t>(fg_resolution_index + 1) * 25U : 100U;
    const auto peripheral_index = SendMessageW(state.dlss_fg_peripheral, CB_GETCURSEL, 0, 0);
    updated.dlss_fg_peripheral_percent = peripheral_index >= 0
        ? static_cast<std::uint32_t>(peripheral_index + 1) * 25U : 50U;
    const auto peripheral_method = SendMessageW(state.dlss_fg_peripheral_method, CB_GETCURSEL, 0, 0);
    updated.dlss_fg_peripheral_method = peripheral_method >= 0 && peripheral_method <= 3
        ? static_cast<std::uint32_t>(peripheral_method) : static_cast<std::uint32_t>(xrfb::FgPeripheralMethod::bidirectional);
    updated.foveated_output = SendMessageW(state.foveated_output, BM_GETCHECK, 0, 0) == BST_CHECKED;
    updated.output_focus_width = slider_value(state.output_focus_width);
    updated.output_focus_height = slider_value(state.output_focus_height);
    updated.output_peripheral_scale = slider_value(state.output_peripheral_scale);
    updated.dlss_fg_sharp_center=SendMessageW(state.dlss_fg_sharp_center,BM_GETCHECK,0,0)==BST_CHECKED;
    updated.dlss_fg_center_width=slider_value(state.dlss_fg_center_width);
    updated.dlss_fg_center_height=slider_value(state.dlss_fg_center_height);
    updated.dlss_fg_transition_width=slider_value(state.dlss_fg_transition_width);
    updated.dlss_sr_match_foveated = SendMessageW(state.dlss_sr_match_foveated, BM_GETCHECK, 0, 0) == BST_CHECKED;
    if (!updated.dlss_sr_match_foveated) {
        updated.dlss_sr_upscale_width = slider_value(state.dlss_sr_width);
        updated.dlss_sr_upscale_height = slider_value(state.dlss_sr_height);
    }
    updated.dlss_sr_roundness = 0.0F;
    updated.dlss_sr_peripheral_dlaa_scale = slider_value(
        state.dlss_sr_peripheral_dlaa_scale
    );
    updated.dlss_sr_preset = static_cast<xrfb::DlssSrPreset>(
        selected_sr_preset
    );
    updated.dlss_nr_setup = SendMessageW(
        state.dlss_nr_setup,
        BM_GETCHECK,
        0,
        0
    ) == BST_CHECKED;
    updated.dlss_neural_rendering = SendMessageW(
        state.dlss_neural_rendering,
        BM_GETCHECK,
        0,
        0
    ) == BST_CHECKED;
    updated.foveated_dlss_nr = SendMessageW(
        state.foveated_dlss_nr,
        BM_GETCHECK,
        0,
        0
    ) == BST_CHECKED;
    updated.dlss_nr_foveation_width = slider_value(
        state.dlss_nr_foveation_width
    );
    updated.dlss_nr_foveation_height = slider_value(
        state.dlss_nr_foveation_height
    );
    updated.dlss_nr_roundness = slider_value(state.dlss_nr_roundness);
    updated.dlss_nr_transition_width = slider_value(
        state.dlss_nr_transition_width
    );
    const auto selected_dlss_preset = SendMessageW(
        state.dlss_nr_preset,
        CB_GETCURSEL,
        0,
        0
    );
    const auto selected_dlss_depth = SendMessageW(
        state.dlss_nr_depth_convention,
        CB_GETCURSEL,
        0,
        0
    );
    if (selected_dlss_preset < 0 || selected_dlss_preset > 1 ||
        selected_dlss_depth < 0 || selected_dlss_depth > 2) {
        return false;
    }
    updated.dlss_nr_working_scale = slider_value(
        state.dlss_nr_working_scale
    );
    updated.dlss_nr_preset = static_cast<std::uint32_t>(
        selected_dlss_preset
    );
    updated.dlss_nr_intensity = slider_value(state.dlss_nr_intensity);
    updated.dlss_nr_local_tone_strength = slider_value(
        state.dlss_nr_local_tone
    );
    updated.dlss_nr_local_structure_strength = slider_value(
        state.dlss_nr_local_structure
    );
    updated.dlss_nr_skin_structure_strength = slider_value(
        state.dlss_nr_skin_structure
    );
    updated.dlss_nr_automatic_mask = SendMessageW(
        state.dlss_nr_automatic_mask,
        BM_GETCHECK,
        0,
        0
    ) == BST_CHECKED;
    updated.dlss_nr_ui_correction = SendMessageW(
        state.dlss_nr_ui_correction,
        BM_GETCHECK,
        0,
        0
    ) == BST_CHECKED;
    updated.dlss_nr_paper_white_scale = slider_value(
        state.dlss_nr_paper_white
    );
    updated.dlss_nr_hdr_transfer_strength = slider_value(
        state.dlss_nr_hdr_transfer
    );
    updated.dlss_nr_color_strength = slider_value(
        state.dlss_nr_color_strength
    );
    updated.dlss_nr_depth_convention =
        static_cast<xrfb::DlssNrDepthConvention>(selected_dlss_depth);
    updated.dlss_nr_motion_scale_x_multiplier = slider_value(
        state.dlss_nr_motion_scale_x
    );
    updated.dlss_nr_motion_scale_y_multiplier = slider_value(
        state.dlss_nr_motion_scale_y
    );
    updated.render_resolution_scale = slider_value(
        state.render_resolution_scale
    );
    updated.resolution_scale = slider_value(state.resolution_scale);
    updated.vrs_center_width = slider_value(state.vrs_center_width);
    updated.vrs_center_height = slider_value(state.vrs_center_height);
    if (!updated.dlss_sr_match_foveated) updated.vrs_roundness = slider_value(state.vrs_roundness);
    updated.vrs_middle_offset = slider_value(state.vrs_middle_offset);
    updated.car_lod_distance_scale = slider_value(
        state.car_lod_distance_scale
    );
    updated.car_lod_enabled = SendMessageW(
        state.car_lod_enabled,
        BM_GETCHECK,
        0,
        0
    ) == BST_CHECKED;
    updated.car_lod_allow_highest_non_focus = SendMessageW(
        state.car_lod_allow_highest_non_focus,
        BM_GETCHECK,
        0,
        0
    ) == BST_CHECKED;
    updated.car_lod_high_detail_capacity = static_cast<std::uint32_t>(
        std::lround(slider_value(state.car_lod_high_detail_capacity))
    );
    updated.seat_x_m = slider_value(state.seat_x);
    updated.seat_y_m = slider_value(state.seat_y);
    updated.seat_z_m = slider_value(state.seat_z);
    updated.pitch_offset_degrees = slider_value(state.pitch);
    updated.fov_offset_degrees = slider_value(state.fov);
    updated.far_chase_fov_offset_degrees = slider_value(state.chase_fov);
    updated.world_scale = slider_value(state.world_scale);
    read_color_tuning_controls(state, updated);
    updated.menu_scale = slider_value(state.menu_scale);
    updated.menu_distance_m = slider_value(state.menu_distance);
    updated.afr_ipd_offset_m = slider_value(state.afr_ipd);
    if (!parse_uint_control(state.exact_width, updated.exact_width) ||
        !parse_uint_control(state.exact_height, updated.exact_height) ||
        updated.game_path.empty()) {
        return false;
    }
    updated.sync_fps = SendMessageW(
        state.sync_fps,
        BM_GETCHECK,
        0,
        0
    ) == BST_CHECKED;
    updated.frame_buffering = SendMessageW(
        state.frame_buffering,
        BM_GETCHECK,
        0,
        0
    ) == BST_CHECKED;
    updated.transport_triple_buffering = SendMessageW(
        state.transport_triple_buffering, BM_GETCHECK, 0, 0) == BST_CHECKED;
    updated.performance_diagnostics = SendMessageW(
        state.performance_diagnostics, BM_GETCHECK, 0, 0) == BST_CHECKED;
    updated.disable_warnings = SendMessageW(
        state.disable_warnings, BM_GETCHECK, 0, 0) == BST_CHECKED;
    updated.force_minimize = SendMessageW(
        state.force_minimize,
        BM_GETCHECK,
        0,
        0
    ) == BST_CHECKED;
    xrfb::sanitize_runtime_settings(updated);
    if (state.afw_tuning_window) {
        updated.afw_moving_history = SendMessageW(state.afw_moving_history, BM_GETCHECK, 0, 0) == BST_CHECKED;
        updated.afw_near_history_compensation = SendMessageW(state.afw_near_history, BM_GETCHECK, 0, 0) == BST_CHECKED;
        constexpr float cutoffs[]{0.5F, 1.0F, 2.0F, 5.0F, 10.0F, 0.0F};
        const auto index = SendMessageW(state.afw_cutoff, CB_GETCURSEL, 0, 0);
        if (index >= 0 && index < static_cast<LRESULT>(std::size(cutoffs)))
            updated.afw_history_cutoff_m = cutoffs[index];
        const auto moving_index=SendMessageW(state.afw_moving_cutoff,CB_GETCURSEL,0,0);
        if(moving_index>=0 && moving_index<static_cast<LRESULT>(std::size(cutoffs)))
            updated.afw_moving_history_cutoff_m=cutoffs[moving_index];
        const auto depth_index=SendMessageW(state.afw_depth_visibility,CB_GETCURSEL,0,0);
        if(depth_index>=0 && depth_index<static_cast<LRESULT>(std::size(xrfb::afw_depth_visibility_tolerances)))
            updated.afw_history_depth_visibility_tolerance=xrfb::afw_depth_visibility_tolerances[depth_index];
        for(unsigned i=0;i<xrfb::afw_threshold_count;++i) {
            const auto level=SendMessageW(state.afw_thresholds[i],CB_GETCURSEL,0,0);
            if(level>=0 && level<=6)updated.afw_threshold_levels[i]=static_cast<std::uint32_t>(level);
        }
    }
    updated.afw_runtime_path = (state.executable_directory / L"PDAFWPlugin.dll").wstring();
    state.settings = std::move(updated);
    return true;
}

void show_error(const HWND owner, const std::exception& error);

void publish_settings(LauncherState& state, const bool persist = true) {
    if (state.updating_controls || !read_settings_controls(state)) {
        return;
    }
    update_fg_controls(state);
    update_vrs_geometry_controls(state);
    if (persist) {
        xrfb::save_runtime_settings(state.settings_path, state.settings);
    }
    xrfb::ControlWriteGuard update{state.control.control()};
    xrfb::publish_runtime_settings(
        state.control.control(),
        state.settings,
        ++state.settings_generation
    );
}

void show_error(const HWND owner, const std::exception& error);

void reset_color_tuning(LauncherState& state) {
    const auto defaults = xrfb::default_runtime_settings();
    state.settings.color_exposure_ev = defaults.color_exposure_ev;
    state.settings.color_contrast = defaults.color_contrast;
    state.settings.color_contrast_pivot = defaults.color_contrast_pivot;
    state.settings.color_saturation = defaults.color_saturation;
    state.settings.color_vibrance = defaults.color_vibrance;
    state.settings.color_temperature = defaults.color_temperature;
    state.settings.color_tint = defaults.color_tint;
    state.settings.color_shadow_lift = defaults.color_shadow_lift;
    state.settings.color_black_level = defaults.color_black_level;
    state.settings.color_highlights = defaults.color_highlights;
    state.settings.color_filmic_curve = defaults.color_filmic_curve;
    state.settings.color_filmic_toe = defaults.color_filmic_toe;
    state.settings.color_filmic_shoulder = defaults.color_filmic_shoulder;
    state.settings.color_processing_enabled =
        defaults.color_processing_enabled;
    state.updating_controls = true;
    populate_color_tuning_controls(state);
    state.updating_controls = false;
    publish_settings(state);
}

[[nodiscard]] std::optional<std::size_t> weather_slider_index(
    const LauncherState& state,
    const HWND track
) noexcept {
    for (std::size_t index{}; index < state.weather_sliders.size(); ++index) {
        if (state.weather_sliders[index].track == track) {
            return index;
        }
    }
    return std::nullopt;
}

void enable_weather_time_slider(LauncherState& state, const bool enabled) {
    if (state.weather_time.track != nullptr) {
        EnableWindow(state.weather_time.track, enabled ? TRUE : FALSE);
    }
    if (state.weather_calendar.track != nullptr) {
        EnableWindow(state.weather_calendar.track, enabled ? TRUE : FALSE);
    }
}

void enable_weather_field_sliders(LauncherState& state, const bool enabled) {
    for (const auto& slider : state.weather_sliders) {
        if (slider.track != nullptr) {
            EnableWindow(slider.track, enabled ? TRUE : FALSE);
        }
    }
}

void enable_weather_sliders(LauncherState& state, const bool enabled) {
    enable_weather_time_slider(state, enabled);
    enable_weather_field_sliders(state, enabled);
    if (state.weather_restore_button != nullptr) {
        EnableWindow(state.weather_restore_button, enabled ? TRUE : FALSE);
    }
}

void set_weather_status(LauncherState& state, const std::wstring_view text) {
    if (state.weather_status_label != nullptr) {
        SetWindowTextW(
            state.weather_status_label,
            std::wstring{text}.c_str()
        );
    }
}

[[nodiscard]] bool read_fh6_time_control(
    LauncherState& state,
    xrfb::ControlBlockV1& snapshot
) noexcept {
    return xrfb::try_read_control_snapshot(state.control.control(), snapshot);
}

void request_fixed_fh6_time(
    LauncherState& state,
    const float hour,
    const float calendar_day_offset
) {
    xrfb::ControlWriteGuard update{state.control.control()};
    auto& control = state.control.control();
    control.fh6_time_control_flags |= static_cast<std::uint32_t>(
        xrfb::Fh6TimeControlFlags::enabled
    );
    control.fh6_time_requested_hour = std::clamp(hour, 0.0F, 23.75F);
    control.fh6_calendar_requested_day_offset = std::clamp(
        calendar_day_offset,
        -28.0F,
        28.0F
    );
    control.fh6_time_owner_process_id = GetCurrentProcessId();
    control.fh6_time_control_state = static_cast<std::uint32_t>(
        xrfb::Fh6TimeControlState::calibrating
    );
    ++control.fh6_time_request_generation;
}

void clear_fixed_fh6_time(LauncherState& state) noexcept {
    xrfb::ControlWriteGuard update{state.control.control()};
    auto& control = state.control.control();
    control.fh6_time_control_flags &= ~static_cast<std::uint32_t>(
        xrfb::Fh6TimeControlFlags::enabled
    );
    control.fh6_time_owner_process_id = 0U;
    control.fh6_calendar_requested_day_offset = 0.0F;
    control.fh6_calendar_applied_day_offset = 0.0F;
    control.fh6_time_control_state = static_cast<std::uint32_t>(
        xrfb::Fh6TimeControlState::disabled
    );
    ++control.fh6_time_request_generation;
}

void populate_weather_sliders(LauncherState& state) {
    state.updating_weather_controls = true;
    xrfb::ControlBlockV1 control_snapshot{};
    const auto fixed_time_requested =
        read_fh6_time_control(state, control_snapshot) &&
        (control_snapshot.fh6_time_control_flags &
            static_cast<std::uint32_t>(
                xrfb::Fh6TimeControlFlags::enabled
            )) != 0U;
    std::wstring time_error;
    const auto current_hour = fixed_time_requested
        ? std::optional<float>{control_snapshot.fh6_time_requested_hour}
        : state.weather_session.current_hour(time_error);
    if (!current_hour.has_value()) {
        state.updating_weather_controls = false;
        enable_weather_time_slider(state, false);
        enable_weather_field_sliders(state, false);
        set_weather_status(state, time_error);
        return;
    }
    set_slider_value(state.weather_time, *current_hour);
    set_slider_value(
        state.weather_calendar,
        fixed_time_requested
            ? control_snapshot.fh6_calendar_requested_day_offset
            : 0.0F
    );
    enable_weather_time_slider(state, true);
    if (state.weather_restore_button != nullptr) {
        EnableWindow(state.weather_restore_button, TRUE);
    }
    if (!state.weather_session.attached()) {
        state.updating_weather_controls = false;
        enable_weather_field_sliders(state, false);
        return;
    }
    const auto definitions = xrfb::fh6::weather_field_definitions();
    for (std::size_t index{}; index < definitions.size(); ++index) {
        std::wstring error;
        const auto current = state.weather_session.current_value(index, error);
        if (!current.has_value()) {
            state.updating_weather_controls = false;
            enable_weather_field_sliders(state, false);
            set_weather_status(state, error);
            return;
        }
        const auto minimum = static_cast<float>(
            definitions[index].minimum_tick
        ) * definitions[index].units_per_tick;
        const auto maximum = static_cast<float>(
            definitions[index].maximum_tick
        ) * definitions[index].units_per_tick;
        set_slider_value(
            state.weather_sliders[index],
            std::clamp(*current, minimum, maximum)
        );
    }
    state.updating_weather_controls = false;
    enable_weather_field_sliders(state, true);
}

void attach_weather_tuner(LauncherState& state) {
    set_weather_status(
        state,
        L"Scanning FH6 for the active authored weather source…"
    );
    if (state.weather_tuning_window != nullptr) {
        UpdateWindow(state.weather_tuning_window);
    }
    std::wstring status;
    const auto attached = state.weather_session.attach(status);
    set_weather_status(state, status);
    if (attached) {
        populate_weather_sliders(state);
    } else {
        populate_weather_sliders(state);
    }
}

void restore_weather_tuner(LauncherState& state) {
    clear_fixed_fh6_time(state);
    std::wstring status;
    (void)state.weather_session.restore_all(status);
    populate_weather_sliders(state);
    set_weather_status(state, status);
}

void update_weather_session_health(LauncherState& state) {
    if (state.weather_tuning_window == nullptr ||
        !IsWindowVisible(state.weather_tuning_window)) {
        return;
    }
    std::wstring clock_status;
    xrfb::ControlBlockV1 time_control{};
    const auto fixed_clock_active =
        read_fh6_time_control(state, time_control) &&
        (time_control.fh6_time_control_flags & static_cast<std::uint32_t>(
            xrfb::Fh6TimeControlFlags::enabled
        )) != 0U;
    if (fixed_clock_active) {
        const auto time_state = static_cast<xrfb::Fh6TimeControlState>(
            time_control.fh6_time_control_state
        );
        enable_weather_time_slider(state, true);
        std::wostringstream status;
        switch (time_state) {
        case xrfb::Fh6TimeControlState::active:
            status << L"Time fixed in XFR at " << std::fixed
                   << std::setprecision(2)
                   << time_control.fh6_time_applied_hour << L" h, calendar "
                   << std::showpos
                   << time_control.fh6_calendar_applied_day_offset
                   << std::noshowpos << L" d";
            break;
        case xrfb::Fh6TimeControlState::calibrating:
            status << L"Calibrating the injected FH6 clock…";
            break;
        case xrfb::Fh6TimeControlState::unsupported_build:
            status << L"Injected time control does not support this FH6 build";
            break;
        case xrfb::Fh6TimeControlState::clock_unavailable:
            status << L"Injected time control could not resolve the FH6 clock";
            break;
        case xrfb::Fh6TimeControlState::provider_mismatch:
            status << L"FH6 rejected the injected XFR clock provider";
            break;
        case xrfb::Fh6TimeControlState::owner_exited:
            status << L"Time control owner exited; natural time restored";
            break;
        default:
            status << L"Waiting for the injected XFR time controller…";
            break;
        }
        clock_status = status.str();
    }
    if (!state.weather_session.attached()) {
        if (!clock_status.empty()) {
            set_weather_status(state, clock_status);
        }
        return;
    }
    if (!state.weather_session.healthy()) {
        enable_weather_field_sliders(state, false);
        std::wstring time_error;
        enable_weather_time_slider(
            state,
            state.weather_session.current_hour(time_error).has_value()
        );
        if (state.weather_restore_button != nullptr) {
            EnableWindow(state.weather_restore_button, TRUE);
        }
        set_weather_status(
            state,
            L"Weather profile changed — time and calendar remain fixed and "
            L"adjustable. Press Refresh to reattach only the weather fields."
        );
        return;
    }
    if (!clock_status.empty()) {
        set_weather_status(state, clock_status);
    }
}

LRESULT CALLBACK weather_tuning_window_procedure(
    const HWND window,
    const UINT message,
    const WPARAM word_parameter,
    const LPARAM long_parameter
) {
    auto* state = reinterpret_cast<LauncherState*>(GetWindowLongPtrW(
        window,
        GWLP_USERDATA
    ));
    if (message == WM_NCCREATE) {
        const auto* const create = reinterpret_cast<CREATESTRUCTW*>(
            long_parameter
        );
        state = static_cast<LauncherState*>(create->lpCreateParams);
        SetWindowLongPtrW(
            window,
            GWLP_USERDATA,
            reinterpret_cast<LONG_PTR>(state)
        );
    }
    try {
        switch (message) {
        case WM_HSCROLL:
            if (state != nullptr && !state->updating_weather_controls) {
                const auto track = reinterpret_cast<HWND>(long_parameter);
                if (track == state->weather_time.track) {
                    update_slider_readout(state->weather_time);
                    request_fixed_fh6_time(
                        *state,
                        slider_value(state->weather_time),
                        slider_value(state->weather_calendar)
                    );
                    set_weather_status(
                        *state,
                        L"Time request sent to the injected XFR clock…"
                    );
                    return 0;
                }
                if (track == state->weather_calendar.track) {
                    update_slider_readout(state->weather_calendar);
                    request_fixed_fh6_time(
                        *state,
                        slider_value(state->weather_time),
                        slider_value(state->weather_calendar)
                    );
                    set_weather_status(
                        *state,
                        L"Calendar request sent to the injected XFR clock…"
                    );
                    return 0;
                }
                const auto index = weather_slider_index(*state, track);
                if (index.has_value()) {
                    auto& slider = state->weather_sliders[*index];
                    update_slider_readout(slider);
                    std::wstring error;
                    if (!state->weather_session.set_value(
                            *index,
                            slider_value(slider),
                            error
                        )) {
                        set_weather_status(*state, error);
                    } else {
                        set_weather_status(
                            *state,
                            state->weather_session.status()
                        );
                    }
                    return 0;
                }
            }
            break;
        case WM_COMMAND:
            if (state == nullptr || HIWORD(word_parameter) != BN_CLICKED) {
                break;
            }
            if (LOWORD(word_parameter) == weather_attach_id) {
                attach_weather_tuner(*state);
                return 0;
            }
            if (LOWORD(word_parameter) == weather_restore_id) {
                restore_weather_tuner(*state);
                return 0;
            }
            break;
        case WM_CLOSE:
            ShowWindow(window, SW_HIDE);
            return 0;
        case WM_NCDESTROY:
            if (state != nullptr) {
                state->weather_tuning_window = nullptr;
                state->weather_status_label = nullptr;
                state->weather_attach_button = nullptr;
                state->weather_restore_button = nullptr;
                state->weather_time = {};
                state->weather_calendar = {};
                state->weather_sliders = {};
            }
            break;
        default:
            break;
        }
    } catch (const std::exception& error) {
        show_error(window, error);
    }
    return DefWindowProcW(window, message, word_parameter, long_parameter);
}

void open_weather_tuning_window(LauncherState& state) {
    if (state.weather_tuning_window != nullptr) {
        ShowWindow(state.weather_tuning_window, SW_SHOW);
        SetForegroundWindow(state.weather_tuning_window);
        return;
    }
    const auto window = CreateWindowExW(
        WS_EX_TOOLWINDOW,
        weather_tuning_window_class_name,
        L"FH6 weather and lighting",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        1088,
        640,
        state.window,
        nullptr,
        GetModuleHandleW(nullptr),
        &state
    );
    if (window == nullptr) {
        throw std::runtime_error("CreateWindowExW(weather tuning) failed");
    }
    state.weather_tuning_window = window;
    constexpr std::array<const wchar_t*, 3> group_names{
        L"Sun, clouds & light",
        L"Fog colour & distance",
        L"Height fog, night & wetness",
    };
    constexpr int column_width = 340;
    constexpr int column_stride = 352;
    add_control(
        window,
        L"BUTTON",
        L"Clock & calendar",
        BS_GROUPBOX,
        12,
        8,
        1044,
        88
    );
    state.weather_time = add_slider_row(
        window,
        L"Fixed clock",
        24,
        25,
        1018,
        weather_time_slider_id,
        0,
        95,
        0.25F,
        2,
        false,
        L" h"
    );
    state.weather_calendar = add_slider_row(
        window,
        L"Calendar offset (experimental)",
        24,
        55,
        1018,
        weather_calendar_slider_id,
        -112,
        112,
        0.25F,
        2,
        true,
        L" d"
    );
    for (int column{}; column < 3; ++column) {
        add_control(
            window,
            L"BUTTON",
            group_names[static_cast<std::size_t>(column)],
            BS_GROUPBOX,
            12 + column * column_stride,
            102,
            column_width,
            358
        );
    }
    const auto definitions = xrfb::fh6::weather_field_definitions();
    for (std::size_t index{}; index < definitions.size(); ++index) {
        const auto column = static_cast<int>(index / 11U);
        const auto row = static_cast<int>(index % 11U);
        const auto& definition = definitions[index];
        state.weather_sliders[index] = add_slider_row(
            window,
            definition.label,
            24 + column * column_stride,
            124 + row * 30,
            316,
            weather_slider_first_id + static_cast<int>(index),
            definition.minimum_tick,
            definition.maximum_tick,
            definition.units_per_tick,
            definition.precision,
            definition.minimum_tick < 0,
            definition.suffix
        );
    }
    add_control(
        window,
        L"STATIC",
        L"Moving a slider overrides that authored curve until Restore all. "
        L"Experimental fields are strongly mapped but not all are visually validated.",
        SS_LEFT,
        18,
        468,
        1038,
        34
    );
    state.weather_status_label = add_control(
        window,
        L"STATIC",
        L"Not attached",
        SS_LEFT,
        18,
        504,
        1038,
        40,
        0,
        WS_EX_CLIENTEDGE
    );
    state.weather_attach_button = add_control(
        window,
        L"BUTTON",
        L"Refresh / attach",
        BS_PUSHBUTTON,
        18,
        556,
        130,
        28,
        weather_attach_id
    );
    state.weather_restore_button = add_control(
        window,
        L"BUTTON",
        L"Restore all",
        BS_PUSHBUTTON,
        158,
        556,
        110,
        28,
        weather_restore_id
    );
    add_control(
        window,
        L"STATIC",
        L"Calendar offset traverses the absolute timeline; season labels and "
        L"snapshot load/save are not yet mapped.",
        SS_RIGHT,
        286,
        560,
        770,
        20
    );
    enable_weather_sliders(state, false);
    ShowWindow(window, SW_SHOW);
    UpdateWindow(window);
    attach_weather_tuner(state);
}

LRESULT CALLBACK color_tuning_window_procedure(
    const HWND window,
    const UINT message,
    const WPARAM word_parameter,
    const LPARAM long_parameter
) {
    auto* state = reinterpret_cast<LauncherState*>(GetWindowLongPtrW(
        window,
        GWLP_USERDATA
    ));
    if (message == WM_NCCREATE) {
        const auto* const create = reinterpret_cast<CREATESTRUCTW*>(
            long_parameter
        );
        state = static_cast<LauncherState*>(create->lpCreateParams);
        SetWindowLongPtrW(
            window,
            GWLP_USERDATA,
            reinterpret_cast<LONG_PTR>(state)
        );
    }
    try {
        switch (message) {
        case WM_HSCROLL:
            if (state != nullptr) {
                const auto control = reinterpret_cast<HWND>(long_parameter);
                if (auto* const slider = color_tuning_slider(*state, control);
                    slider != nullptr) {
                    update_slider_readout(*slider);
                    const auto tracking = LOWORD(word_parameter) ==
                        TB_THUMBTRACK;
                    publish_settings(*state, !tracking);
                    return 0;
                }
            }
            break;
        case WM_COMMAND:
            if (state == nullptr) {
                break;
            }
            if (LOWORD(word_parameter) == color_reset_id &&
                HIWORD(word_parameter) == BN_CLICKED) {
                reset_color_tuning(*state);
                return 0;
            }
            if ((LOWORD(word_parameter) == color_filmic_curve_id ||
                 LOWORD(word_parameter) == color_processing_id) &&
                HIWORD(word_parameter) == BN_CLICKED) {
                publish_settings(*state);
                return 0;
            }
            break;
        case WM_CLOSE:
            ShowWindow(window, SW_HIDE);
            return 0;
        case WM_NCDESTROY:
            if (state != nullptr) {
                state->color_tuning_window = nullptr;
            }
            break;
        default:
            break;
        }
    } catch (const std::exception& error) {
        show_error(window, error);
    }
    return DefWindowProcW(window, message, word_parameter, long_parameter);
}

LRESULT CALLBACK afw_tuning_window_procedure(HWND window, UINT message, WPARAM w, LPARAM l) {
    auto* state = reinterpret_cast<LauncherState*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        state = static_cast<LauncherState*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
    }
    try {
        if (message == WM_COMMAND && state && (HIWORD(w) == BN_CLICKED || HIWORD(w) == CBN_SELCHANGE)) {
            publish_settings(*state); return 0;
        }
        if (message == WM_CLOSE) { ShowWindow(window, SW_HIDE); return 0; }
        if (message == WM_NCDESTROY && state) {
            state->afw_tuning_window = state->afw_moving_history = state->afw_near_history = state->afw_cutoff = state->afw_moving_cutoff = state->afw_depth_visibility = nullptr;
            state->afw_thresholds.fill(nullptr);
        }
    } catch (const std::exception& error) { show_error(window, error); }
    return DefWindowProcW(window, message, w, l);
}
void open_afw_tuning_window(LauncherState& state) {
    if (state.settings.mode != xrfb::VrPresentationMode::afw) return;
    if (!state.afw_tuning_window) {
        state.afw_tuning_window = CreateWindowExW(WS_EX_TOOLWINDOW, L"CheekyRender.AFW.Options",
            L"AFW history options", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
            CW_USEDEFAULT, CW_USEDEFAULT, 520, 590, state.window, nullptr, GetModuleHandleW(nullptr), &state);
        if (!state.afw_tuning_window) throw std::runtime_error("Could not open AFW options");
        const auto window = state.afw_tuning_window;
        state.afw_moving_history = add_control(window, L"BUTTON", L"Allow moving-object AFW history",
            BS_AUTOCHECKBOX, 18, 16, 470, 24, 1);
        state.afw_near_history = add_control(window, L"BUTTON", L"Compensate moving AFW history for vehicle movement",
            BS_AUTOCHECKBOX, 18, 48, 470, 24, 2);
        add_control(window, L"STATIC", L"Compensation cutoff", 0U, 18, 86, 160, 20);
        state.afw_cutoff = add_control(window, L"COMBOBOX", L"", CBS_DROPDOWNLIST,
            182, 80, 150, 130, 3, WS_EX_CLIENTEDGE);
        for (const auto* label : {L"0.5 metres", L"1 metre", L"2 metres", L"5 metres", L"10 metres", L"No cutoff"})
            SendMessageW(state.afw_cutoff, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
        add_control(window,L"STATIC",L"Moving-object history cutoff",0U,18,122,276,20);
        state.afw_moving_cutoff=add_control(window,L"COMBOBOX",L"",CBS_DROPDOWNLIST,
            300,116,180,130,11,WS_EX_CLIENTEDGE);
        for(const auto* label:{L"0.5 metres",L"1 metre",L"2 metres",L"5 metres",L"10 metres",L"No cutoff"})
            SendMessageW(state.afw_moving_cutoff,CB_ADDSTRING,0,reinterpret_cast<LPARAM>(label));
        add_control(window,L"STATIC",L"Historical depth visibility tolerance",0U,18,158,276,20);
        state.afw_depth_visibility=add_control(window,L"COMBOBOX",L"",CBS_DROPDOWNLIST,
            300,152,180,200,4,WS_EX_CLIENTEDGE);
        for(const auto* label:{L"Original (0.003)",L"2x (0.006)",L"4x (0.012)",L"8x (0.024)",L"16x (0.048)",L"32x (0.096)",L"64x (0.192)"})
            SendMessageW(state.afw_depth_visibility,CB_ADDSTRING,0,reinterpret_cast<LPARAM>(label));
        constexpr const wchar_t* titles[]{L"Moving-object detection threshold",L"Object-motion match tolerance",
            L"Candidate position ambiguity",L"Candidate depth ambiguity",L"Packed depth-motion match tolerance",L"DLL motion-ignore threshold"};
        constexpr float originals[]{1.25F,1.25F,0.5F,0.001F,0.F,2.5F};
        constexpr const wchar_t* levels[]{L"Original",L"2x",L"4x",L"8x",L"16x",L"32x",L"64x"};
        for(unsigned i=0;i<xrfb::afw_threshold_count;++i) {
            const auto y=194+static_cast<int>(i)*36;
            add_control(window,L"STATIC",titles[i],0U,18,y,276,20);
            state.afw_thresholds[i]=add_control(window,L"COMBOBOX",L"",CBS_DROPDOWNLIST,300,y-6,180,200,5+i,WS_EX_CLIENTEDGE);
            for(unsigned level=0;level<7;++level) {
                wchar_t label[96]{};
                if(i==static_cast<unsigned>(xrfb::AfwThreshold::packed_depth_motion))
                    _snwprintf_s(label,std::size(label),_TRUNCATE,L"%s (format dependent)",levels[level]);
                else _snwprintf_s(label,std::size(label),_TRUNCATE,L"%s (%.6g%s)",levels[level],
                    static_cast<double>(originals[i]*(1U<<level)),i<3?L" px":L"");
                SendMessageW(state.afw_thresholds[i],CB_ADDSTRING,0,reinterpret_cast<LPARAM>(label));
            }
        }
        add_control(window,L"STATIC",L"Higher moving-object detection thresholds classify fewer pixels as moving. "
            L"Higher traffic tolerances accept wider mismatches. Tolerance controls default to Original.",0U,18,416,470,60);
        add_control(window,L"STATIC",L"Traffic thresholds require moving-object history and vehicle compensation. "
            L"The DLL threshold controls its own motion-ignore parameter.",0U,18,484,470,52);
    }
    SendMessageW(state.afw_moving_history, BM_SETCHECK, state.settings.afw_moving_history ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(state.afw_near_history, BM_SETCHECK, state.settings.afw_near_history_compensation ? BST_CHECKED : BST_UNCHECKED, 0);
    constexpr float cutoffs[]{0.5F, 1.0F, 2.0F, 5.0F, 10.0F, 0.0F};
    unsigned index{};
    for (unsigned i{1U}; i < std::size(cutoffs); ++i)
        if (std::abs(state.settings.afw_history_cutoff_m - cutoffs[i]) <
            std::abs(state.settings.afw_history_cutoff_m - cutoffs[index])) index = i;
    SendMessageW(state.afw_cutoff, CB_SETCURSEL, index, 0);
    unsigned moving_index{};
    for(unsigned j=1U;j<std::size(cutoffs);++j)
        if(std::abs(state.settings.afw_moving_history_cutoff_m-cutoffs[j])<
            std::abs(state.settings.afw_moving_history_cutoff_m-cutoffs[moving_index])) moving_index=j;
    SendMessageW(state.afw_moving_cutoff,CB_SETCURSEL,moving_index,0);
    SendMessageW(state.afw_depth_visibility,CB_SETCURSEL,
        xrfb::afw_depth_visibility_index(state.settings.afw_history_depth_visibility_tolerance),0);
    for(unsigned i=0;i<xrfb::afw_threshold_count;++i)
        SendMessageW(state.afw_thresholds[i],CB_SETCURSEL,state.settings.afw_threshold_levels[i],0);
    ShowWindow(state.afw_tuning_window, SW_SHOW);
    SetForegroundWindow(state.afw_tuning_window);
}

void open_color_tuning_window(LauncherState& state) {
    if (state.color_tuning_window != nullptr) {
        ShowWindow(state.color_tuning_window, SW_SHOW);
        SetForegroundWindow(state.color_tuning_window);
        return;
    }
    const auto window = CreateWindowExW(
        WS_EX_TOOLWINDOW,
        color_tuning_window_class_name,
        L"Color grading — SDR",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        730,
        358,
        state.window,
        nullptr,
        GetModuleHandleW(nullptr),
        &state
    );
    if (window == nullptr) {
        throw std::runtime_error("CreateWindowExW(color tuning) failed");
    }
    state.color_tuning_window = window;
    add_control(window, L"BUTTON", L"Color grading", BS_GROUPBOX,
                12, 8, 696, 220);
    state.color_exposure = add_slider_row(
        window, L"Exposure", 24, 30, 318, color_exposure_id,
        -400, 400, 0.01F, 2, true, L" EV"
    );
    state.color_contrast = add_slider_row(
        window, L"Contrast", 24, 60, 318, color_contrast_id,
        0, 200, 0.01F, 2
    );
    state.color_contrast_pivot = add_slider_row(
        window, L"Contrast pivot", 24, 90, 318, color_contrast_pivot_id,
        1, 100, 0.01F, 2
    );
    state.color_saturation = add_slider_row(
        window, L"Saturation", 24, 120, 318, color_saturation_id,
        0, 200, 0.01F, 2
    );
    state.color_vibrance = add_slider_row(
        window, L"Vibrance", 24, 150, 318, color_vibrance_id,
        -100, 100, 0.01F, 2, true
    );
    state.color_temperature = add_slider_row(
        window, L"Temperature", 24, 180, 318, color_temperature_id,
        -100, 100, 0.01F, 2, true
    );
    state.color_tint = add_slider_row(
        window, L"Tint", 24, 210, 318, color_tint_id,
        -100, 100, 0.01F, 2, true
    );
    state.color_shadow_lift = add_slider_row(
        window, L"Shadow lift", 378, 30, 318, color_shadow_lift_id,
        -250, 250, 0.001F, 3, true
    );
    state.color_black_level = add_slider_row(
        window, L"Black level", 378, 60, 318, color_black_level_id,
        -100, 100, 0.001F, 3, true
    );
    state.color_highlights = add_slider_row(
        window, L"Highlights", 378, 90, 318,
        color_highlights_id, -100, 100, 0.01F, 2, true
    );
    state.color_filmic_toe = add_slider_row(
        window, L"Filmic toe", 378, 120, 318, color_filmic_toe_id,
        0, 100, 0.01F, 2
    );
    state.color_filmic_shoulder = add_slider_row(
        window, L"Filmic shoulder", 378, 150, 318,
        color_filmic_shoulder_id, 0, 100, 0.01F, 2
    );
    state.color_processing = add_control(
        window,
        L"BUTTON",
        L"Enable color grading",
        BS_AUTOCHECKBOX,
        24,
        238,
        180,
        24,
        color_processing_id
    );
    state.color_filmic_curve = add_control(
        window, L"BUTTON", L"Enable filmic toe / shoulder",
        BS_AUTOCHECKBOX, 220, 238, 210, 24, color_filmic_curve_id
    );
    add_control(
        window, L"STATIC",
        L"Source sampling uses the fixed hardware-sRGB path.",
        0U, 446, 240, 250, 20
    );
    add_control(
        window, L"BUTTON", L"Reset color", BS_PUSHBUTTON,
        586, 278, 110, 28, color_reset_id
    );
    state.updating_controls = true;
    populate_color_tuning_controls(state);
    state.updating_controls = false;
    ShowWindow(window, SW_SHOW);
    UpdateWindow(window);
}

[[nodiscard]] bool process_running(const wchar_t* const executable_name) {
    const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0U);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return false;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    auto found = false;
    if (Process32FirstW(snapshot, &entry) != FALSE) {
        do {
            if (_wcsicmp(entry.szExeFile, executable_name) == 0) {
                found = true;
                break;
            }
        } while (Process32NextW(snapshot, &entry) != FALSE);
    }
    CloseHandle(snapshot);
    return found;
}

[[nodiscard]] HANDLE open_process_handle(
    const wchar_t* const executable_name,
    const DWORD desired_access
) noexcept {
    const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0U);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return nullptr;
    }
    HANDLE process{};
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry) != FALSE) {
        do {
            if (_wcsicmp(entry.szExeFile, executable_name) == 0) {
                process = OpenProcess(desired_access, FALSE, entry.th32ProcessID);
                if (process != nullptr) {
                    break;
                }
            }
        } while (Process32NextW(snapshot, &entry) != FALSE);
    }
    CloseHandle(snapshot);
    return process;
}

[[nodiscard]] bool process_alive(HANDLE& process) noexcept {
    if (process == nullptr) {
        return false;
    }
    if (WaitForSingleObject(process, 0U) == WAIT_TIMEOUT) {
        return true;
    }
    CloseHandle(process);
    process = nullptr;
    return false;
}

[[nodiscard]] bool runtime_host_active() noexcept {
    const auto signal = OpenEventW(
        SYNCHRONIZE,
        FALSE,
        xrfb::default_host_active_event_name
    );
    if (signal == nullptr) {
        return false;
    }
    const auto active = WaitForSingleObject(signal, 0U) == WAIT_OBJECT_0;
    CloseHandle(signal);
    return active;
}

void show_error(const HWND owner, const std::exception& error) {
    const auto message = widen_message(error.what());
    launcher_message_box(
        owner,
        message.c_str(),
        L"CheekyRender error",
        MB_OK | MB_ICONERROR
    );
}

void show_result(
    const HWND owner,
    const wchar_t* const title,
    const xrfb::DeploymentResult& result
) {
    const auto message = widen_message(result.message);
    launcher_message_box(owner, message.c_str(), title, MB_OK | MB_ICONINFORMATION);
}

[[nodiscard]] bool install_proxy(
    const HWND owner,
    LauncherState& state
) {
#if XRFB_ENABLE_GAME_DEPLOYMENT
    const auto game = std::filesystem::path{state.settings.game_path};
    const auto proxy_source = state.executable_directory / L"dxgi.dll";
    const auto inspection = xrfb::inspect_proxy_file(
        game.parent_path(),
        proxy_source
    );
    if (inspection.state == xrfb::ProxyFileState::current) {
        return true;
    }
    if (process_running(L"forzahorizon6.exe")) {
        launcher_message_box(
            owner,
            L"Close FH6 before CheekyRender copies or replaces dxgi.dll.",
            L"FH6 is running",
            MB_OK | MB_ICONWARNING
        );
        return false;
    }
    if (inspection.state == xrfb::ProxyFileState::different) {
        if (launcher_message_box(
                owner,
                L"The current dxgi.dll in the Forza Horizon 6 folder does "
                L"not match this version's dxgi.dll. This could be from an "
                L"older version of this mod or a different mod like ReShade."
                L"\r\n\r\nDo you still want to continue and overwrite the "
                L"file with this mod's dxgi.dll?",
                L"Replace existing dxgi.dll?",
                MB_OKCANCEL | MB_DEFBUTTON2 | MB_ICONWARNING
            ) != IDOK) {
            return false;
        }
    }
    static_cast<void>(xrfb::deploy_proxy_file(
        game.parent_path(),
        proxy_source,
        inspection.state == xrfb::ProxyFileState::different
    ));
    return true;
#else
    static_cast<void>(state);
    launcher_message_box(
        owner,
        L"FH6 installation is disabled in this build. Use a launcher built "
        L"with XRFB_ENABLE_FH6_DEPLOYMENT=ON.",
        L"CheekyRender cannot start",
        MB_OK | MB_ICONERROR
    );
    return false;
#endif
}

void uninstall_proxy(const HWND owner, LauncherState& state) {
    if (process_running(L"forzahorizon6.exe")) {
        launcher_message_box(
            owner,
            L"Close FH6 before uninstalling the mod.",
            L"FH6 is running",
            MB_OK | MB_ICONWARNING
        );
        return;
    }
    const auto game = std::filesystem::path{state.settings.game_path};
    const auto inspection = xrfb::inspect_proxy_file(
        game.parent_path(),
        state.executable_directory / L"dxgi.dll"
    );
    if (inspection.state == xrfb::ProxyFileState::different) {
        if (launcher_message_box(
                owner,
                L"The current dxgi.dll in the Forza Horizon 6 folder does "
                L"not match this version's dxgi.dll. This could be from an "
                L"older version of this mod or a different mod like ReShade."
                L"\r\n\r\nDo you still want to continue with deleting the "
                L"file?",
                L"Delete different dxgi.dll?",
                MB_OKCANCEL | MB_DEFBUTTON2 | MB_ICONWARNING
            ) != IDOK) {
            return;
        }
    }
    const auto result = xrfb::uninstall_proxy_file(game.parent_path());
    show_result(owner, L"CheekyRender uninstalled", result);
}

[[nodiscard]] HANDLE launch_process(
    const std::filesystem::path& application,
    const std::filesystem::path& working_directory,
    const DWORD creation_flags,
    const std::filesystem::path* const output_log = nullptr,
    const std::wstring_view arguments = {}
) {
    if (!std::filesystem::exists(application)) {
        throw std::runtime_error(
            "executable not found: " + application.string()
        );
    }
    std::wstring command_line = L"\"" + application.wstring() + L"\"";
    if (!arguments.empty()) {
        command_line += L" ";
        command_line += arguments;
    }
    std::vector<wchar_t> mutable_command(
        command_line.begin(),
        command_line.end()
    );
    mutable_command.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    HANDLE log_file{};
    BOOL inherit_handles = FALSE;
    if (output_log != nullptr) {
        std::filesystem::create_directories(output_log->parent_path());
        SECURITY_ATTRIBUTES security{};
        security.nLength = sizeof(security);
        security.bInheritHandle = TRUE;
        log_file = CreateFileW(
            output_log->c_str(),
            GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            &security,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        );
        if (log_file == INVALID_HANDLE_VALUE) {
            throw std::runtime_error(
                "unable to create host log; Windows error " +
                std::to_string(GetLastError())
            );
        }
        startup.dwFlags |= STARTF_USESTDHANDLES;
        startup.hStdOutput = log_file;
        startup.hStdError = log_file;
        startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        inherit_handles = TRUE;
    }
    PROCESS_INFORMATION process{};
    const auto created = CreateProcessW(
            application.c_str(),
            mutable_command.data(),
            nullptr,
            nullptr,
            inherit_handles,
            creation_flags | CREATE_UNICODE_ENVIRONMENT,
            nullptr,
            working_directory.c_str(),
            &startup,
            &process
        );
    if (log_file != nullptr && log_file != INVALID_HANDLE_VALUE) {
        CloseHandle(log_file);
    }
    if (created == FALSE) {
        throw std::runtime_error(
            "CreateProcessW failed with Windows error " +
            std::to_string(GetLastError())
        );
    }
    CloseHandle(process.hThread);
    return process.hProcess;
}

[[nodiscard]] bool scaled_render_resolution_selected(
    const LauncherState& state
) noexcept {
    std::uint32_t width{};
    std::uint32_t height{};
    return parse_uint_control(state.exact_width, width) &&
        parse_uint_control(state.exact_height, height) &&
        width == 0U && height == 0U;
}

void start_render_resolution_probe(LauncherState& state, const bool fill_fields = false) {
    if (state.render_resolution_probe_process != nullptr) {
        // An explicit Fetch also consumes an already-running automatic query.
        state.render_resolution_probe_fill_fields |= fill_fields;
        return;
    }
    if (!fill_fields && !scaled_render_resolution_selected(state)) return;
    state.render_resolution_probe_failed = false;
    state.render_resolution_probe_fill_fields = fill_fields;
    const auto host_application = state.executable_directory /
        L"host" / L"xrfb-openxr-host.exe";
    state.render_resolution_probe_process = launch_process(
        host_application,
        host_application.parent_path(),
        CREATE_NO_WINDOW,
        &state.render_resolution_probe_log_path,
        L"--probe-render-resolution"
    );
    update_render_resolution_readout(state);
}

void poll_render_resolution_probe(LauncherState& state) {
    if (state.render_resolution_probe_process == nullptr ||
        WaitForSingleObject(
            state.render_resolution_probe_process,
            0U
        ) == WAIT_TIMEOUT) {
        return;
    }

    DWORD exit_code{};
    const auto success = GetExitCodeProcess(
        state.render_resolution_probe_process,
        &exit_code
    ) != FALSE && exit_code == 0U;
    CloseHandle(state.render_resolution_probe_process);
    state.render_resolution_probe_process = nullptr;

    std::uint64_t width{};
    std::uint64_t height{};
    std::ifstream probe_output{state.render_resolution_probe_log_path};
    const auto has_resolution = success &&
        static_cast<bool>(probe_output >> width >> height) &&
        width != 0U && height != 0U &&
        width <= UINT32_MAX && height <= UINT32_MAX;
    if (has_resolution) {
        state.settings.render_reference_width = static_cast<std::uint32_t>(
            width
        );
        state.settings.render_reference_height = static_cast<std::uint32_t>(
            height
        );
        state.render_resolution_probe_failed = false;
        if (state.render_resolution_probe_fill_fields) {
            const auto extent = xrfb::resolve_render_resolution(
                state.settings.render_reference_width, state.settings.render_reference_height,
                state.settings.render_resolution_scale, false, 0U, 0U);
            state.settings.exact_width = extent.width;
            state.settings.exact_height = extent.height;
            populate_settings_controls(state);
            publish_settings(state);
        }
        xrfb::save_runtime_settings(state.settings_path, state.settings);
    } else {
        state.render_resolution_probe_failed = true;
    }
    update_render_resolution_readout(state);
}

void clear_control_flag(
    LauncherState& state,
    const xrfb::ControlFlags flag
) {
    xrfb::ControlWriteGuard update{state.control.control()};
    state.control.control().flags &= ~static_cast<std::uint32_t>(flag);
}

void clear_runtime_fault(LauncherState& state) noexcept {
    xrfb::ControlWriteGuard update{state.control.control()};
    state.control.control().fault_status[0] = '\0';
    if (state.control.control().runtime_state == static_cast<std::uint32_t>(
            xrfb::RuntimeState::faulted
        )) {
        state.control.control().runtime_state = static_cast<std::uint32_t>(
            xrfb::RuntimeState::waiting_for_game
        );
    }
}

void request_control_flag(
    LauncherState& state,
    const xrfb::ControlFlags flag
) {
    xrfb::ControlWriteGuard update{state.control.control()};
    state.control.control().flags |= static_cast<std::uint32_t>(flag);
}

void stop_vr(LauncherState& state) noexcept;

void start_vr(const HWND owner, LauncherState& state) {
    publish_settings(state);
    if (state.settings.mode == xrfb::VrPresentationMode::afw &&
        !std::filesystem::is_regular_file(state.settings.afw_runtime_path)) {
        throw std::runtime_error(
            "AFW requires PDAFWPlugin.dll next to CheekyRender.exe."
        );
    }
    if (!install_proxy(owner, state)) {
        return;
    }
    {
        xrfb::ControlWriteGuard update{state.control.control()};
        state.control.control().flags &= ~process_diagnostics_flags;
    }
    const auto game_running = process_running(L"forzahorizon6.exe");
    if (!game_running) {
        if (process_alive(state.host_process) || runtime_host_active()) {
            stop_vr(state);
        }
        const auto host_application = state.executable_directory /
            L"host" / L"xrfb-openxr-host.exe";
        auto prepare_process = launch_process(
            host_application,
            host_application.parent_path(),
            CREATE_NO_WINDOW,
            &state.host_log_path,
            L"--prepare-render-resolution"
        );
        const auto wait_result = WaitForSingleObject(prepare_process, 15000U);
        if (wait_result == WAIT_TIMEOUT) {
            TerminateProcess(prepare_process, 1U);
            WaitForSingleObject(prepare_process, 1000U);
            CloseHandle(prepare_process);
            throw std::runtime_error(
                "timed out preparing the FH6 render resolution"
            );
        }
        DWORD exit_code{};
        const auto has_exit_code = GetExitCodeProcess(
            prepare_process,
            &exit_code
        ) != FALSE;
        CloseHandle(prepare_process);
        if (!has_exit_code || exit_code != 0U) {
            throw std::runtime_error(
                "unable to prepare the FH6 render resolution; check that "
                "the headset and active OpenXR runtime are available"
            );
        }
        // The probe caches the runtime-recommended base so the render-scale
        // slider can show its resulting pixel dimensions immediately.
        const auto fg_settings=state.settings;
        const auto dlss_fg_resolution_percent = state.settings.dlss_fg_resolution_percent;
        const auto foveated_dlss = state.settings.foveated_dlss;
        const auto dlss_sr_transition_width =
            state.settings.dlss_sr_transition_width;
        const auto dlss_sr_peripheral_dlaa =
            state.settings.dlss_sr_peripheral_dlaa;
        const auto dlss_sr_upscale_width =
            state.settings.dlss_sr_upscale_width;
        const auto dlss_sr_upscale_height =
            state.settings.dlss_sr_upscale_height;
        const auto dlss_sr_peripheral_dlaa_scale =
            state.settings.dlss_sr_peripheral_dlaa_scale;
        const auto dlss_sr_preset = state.settings.dlss_sr_preset;
        const auto dlss_sr_fix_motion_blur = state.settings.dlss_sr_fix_motion_blur;
        const auto dlss_neural_rendering =
            state.settings.dlss_neural_rendering;
        const auto dlss_nr_setup = state.settings.dlss_nr_setup;
        const auto foveated_dlss_nr = state.settings.foveated_dlss_nr;
        const auto dlss_nr_foveation_width =
            state.settings.dlss_nr_foveation_width;
        const auto dlss_nr_foveation_height =
            state.settings.dlss_nr_foveation_height;
        const auto dlss_nr_roundness = state.settings.dlss_nr_roundness;
        const auto dlss_nr_transition_width =
            state.settings.dlss_nr_transition_width;
        state.settings = xrfb::load_runtime_settings(state.settings_path);
        state.settings.dlss_fg_resolution_percent = dlss_fg_resolution_percent;
        state.settings.foveated_output = fg_settings.foveated_output;
        state.settings.output_focus_width = fg_settings.output_focus_width;
        state.settings.output_focus_height = fg_settings.output_focus_height;
        state.settings.output_height_offset = fg_settings.output_height_offset;
        state.settings.output_peripheral_scale = fg_settings.output_peripheral_scale;
        state.settings.dlss_fg_sharp_center=fg_settings.dlss_fg_sharp_center;
        state.settings.dlss_fg_peripheral_percent=fg_settings.dlss_fg_peripheral_percent;
        state.settings.dlss_fg_peripheral_method=fg_settings.dlss_fg_peripheral_method;
        state.settings.dlss_fg_center_width=fg_settings.dlss_fg_center_width;
        state.settings.dlss_fg_center_height=fg_settings.dlss_fg_center_height;
        state.settings.dlss_fg_height_offset=fg_settings.dlss_fg_height_offset;
        state.settings.dlss_fg_transition_width=fg_settings.dlss_fg_transition_width;
        state.settings.foveated_dlss = foveated_dlss;
        state.settings.dlss_sr_transition_width = dlss_sr_transition_width;
        state.settings.dlss_sr_feather_transition =
            dlss_sr_transition_width > 0.0F;
        state.settings.dlss_sr_peripheral_dlaa = dlss_sr_peripheral_dlaa;
        state.settings.dlss_sr_upscale_width = dlss_sr_upscale_width;
        state.settings.dlss_sr_upscale_height = dlss_sr_upscale_height;
        state.settings.dlss_sr_height_offset = fg_settings.dlss_sr_height_offset;
        state.settings.vrs_height_offset = fg_settings.vrs_height_offset;
        state.settings.dlss_sr_roundness = 0.0F;
        state.settings.dlss_sr_peripheral_dlaa_scale =
            dlss_sr_peripheral_dlaa_scale;
        state.settings.dlss_sr_preset = dlss_sr_preset;
        state.settings.dlss_sr_fix_motion_blur = dlss_sr_fix_motion_blur;
        state.settings.dlss_neural_rendering = dlss_neural_rendering;
        state.settings.dlss_nr_setup = dlss_nr_setup;
        state.settings.foveated_dlss_nr = foveated_dlss_nr;
        state.settings.dlss_nr_foveation_width = dlss_nr_foveation_width;
        state.settings.dlss_nr_foveation_height = dlss_nr_foveation_height;
        state.settings.dlss_nr_roundness = dlss_nr_roundness;
        state.settings.dlss_nr_transition_width = dlss_nr_transition_width;
        populate_settings_controls(state);
        publish_settings(state);
    }
    // The resolution probe and preparation modes use the same executable
    // name as the persistent compositor.  Only the compositor creates the
    // host-active signal, so do not let a short-lived utility process make us
    // skip the real host during a cold launch.
    if (!process_alive(state.host_process) && !runtime_host_active()) {
        clear_control_flag(state, xrfb::ControlFlags::shutdown_requested);
        clear_runtime_fault(state);
        const auto host_application = state.executable_directory /
            L"host" / L"xrfb-openxr-host.exe";
        state.host_process = launch_process(
            host_application,
            host_application.parent_path(),
            CREATE_NO_WINDOW,
            &state.host_log_path
        );
    }
    if (!game_running) {
        const auto game = std::filesystem::path{state.settings.game_path};
        state.game_process = launch_process(game, game.parent_path(), 0U);
    }
}

void stop_vr(LauncherState& state) noexcept {
    const auto active = runtime_host_active();
    if (!process_alive(state.host_process) && active) {
        state.host_process = open_process_handle(
            L"xrfb-openxr-host.exe",
            SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION
        );
    }
    if (state.host_process == nullptr && !active) {
        return;
    }
    request_control_flag(state, xrfb::ControlFlags::shutdown_requested);
    if (state.host_process == nullptr) {
        return;
    }
    if (WaitForSingleObject(state.host_process, 3000U) == WAIT_TIMEOUT) {
        TerminateProcess(state.host_process, 0U);
        WaitForSingleObject(state.host_process, 1000U);
    }
    CloseHandle(state.host_process);
    state.host_process = nullptr;
}

[[nodiscard]] const wchar_t* runtime_state_name(
    const std::uint32_t value
) noexcept {
    switch (static_cast<xrfb::RuntimeState>(value)) {
    case xrfb::RuntimeState::stopped:
        return L"stopped";
    case xrfb::RuntimeState::waiting_for_game:
        return L"waiting";
    case xrfb::RuntimeState::menu:
        return L"menu";
    case xrfb::RuntimeState::rendering:
        return L"tracking/rendering";
    case xrfb::RuntimeState::faulted:
        return L"faulted";
    default:
        return L"unknown";
    }
}

[[nodiscard]] const wchar_t* sync_state_name(
    const std::uint32_t value
) noexcept {
    switch (static_cast<xrfb::SyncState>(value)) {
    case xrfb::SyncState::disabled:
        return L"off";
    case xrfb::SyncState::waiting_for_host:
        return L"waiting";
    case xrfb::SyncState::active:
        return L"active";
    case xrfb::SyncState::stale:
        return L"stale";
    default:
        return L"unknown";
    }
}

[[nodiscard]] const wchar_t* dlss_nr_state_name(
    const std::uint32_t value
) noexcept {
    switch (static_cast<xrfb::DlssNrRuntimeState>(value)) {
    case xrfb::DlssNrRuntimeState::disabled:
        return L"disabled";
    case xrfb::DlssNrRuntimeState::waiting_for_runtime:
        return L"waiting for DLSS";
    case xrfb::DlssNrRuntimeState::runtime_ready:
        return L"runtime ready";
    case xrfb::DlssNrRuntimeState::feature_ready:
        return L"feature ready";
    case xrfb::DlssNrRuntimeState::active:
        return L"active";
    case xrfb::DlssNrRuntimeState::faulted:
        return L"faulted";
    default:
        return L"unknown";
    }
}

[[nodiscard]] const wchar_t* presentation_mode_name(
    const std::uint32_t render_mode,
    const std::uint32_t cadence
) noexcept {
    if (render_mode == static_cast<std::uint32_t>(xrfb::RenderMode::mono)) {
        return L"mono";
    }
    if (render_mode == static_cast<std::uint32_t>(
            xrfb::RenderMode::alternate_frame_warping)) {
        return L"AFW";
    }
    if (render_mode == static_cast<std::uint32_t>(
            xrfb::RenderMode::alternate_stereo_v2)) {
        return cadence == static_cast<std::uint32_t>(xrfb::Cadence::half_interpolated)
            ? L"Half Rate AFR v2" : L"Full Rate AFR v2";
    }
    if(render_mode == static_cast<std::uint32_t>(xrfb::RenderMode::alternate_stereo_dlss_fg))
        return L"AFR v3 DLSS-FG";
    if (xrfb::is_alternate_stereo(render_mode)) {
        return cadence == static_cast<std::uint32_t>(
                xrfb::Cadence::half_interpolated
            )
            ? L"AFR-half"
            : L"full AFR";
    }
    return L"unsupported";
}

[[nodiscard]] const wchar_t* game_state_name(
    const std::uint32_t value
) noexcept {
    switch (static_cast<xrfb::GameState>(value)) {
    case xrfb::GameState::title:
        return L"title";
    case xrfb::GameState::loading:
        return L"loading";
    case xrfb::GameState::menu:
        return L"menu";
    case xrfb::GameState::driving:
        return L"driving";
    case xrfb::GameState::unknown:
    default:
        return L"unknown";
    }
}

void set_no_activate_tuning(
    LauncherState& state,
    const bool enabled
) noexcept {
    if (state.window == nullptr || state.no_activate_tuning == enabled) {
        return;
    }
    auto style = GetWindowLongPtrW(state.window, GWL_EXSTYLE);
    style &= ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE);
    style |= WS_EX_APPWINDOW;
    SetWindowLongPtrW(state.window, GWL_EXSTYLE, style);
    SetWindowPos(
        state.window,
        HWND_NOTOPMOST,
        0,
        0,
        0,
        0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED
    );
    state.no_activate_tuning = enabled;
}

[[nodiscard]] bool mouse_target_needs_keyboard_focus(
    const HWND window
) noexcept {
    POINT cursor{};
    if (GetCursorPos(&cursor) == FALSE) {
        return false;
    }
    const auto target = WindowFromPoint(cursor);
    if (target == nullptr || GetAncestor(target, GA_ROOT) != window) {
        return false;
    }
    std::array<wchar_t, 64> class_name{};
    if (GetClassNameW(
            target,
            class_name.data(),
            static_cast<int>(class_name.size())
        ) == 0) {
        return false;
    }
    return _wcsicmp(class_name.data(), L"EDIT") == 0;
}

// Read the host's optional live status without touching the potentially huge
// all-mode CSV files. Open fresh every poll so a restarted host is detected.
[[nodiscard]] bool try_read_display_age_live(
    xrfb::DisplayAgeLiveStatus& result) noexcept {
    const HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE,
        xrfb::display_age_live_mapping_name);
    if (!mapping) return false;
    const auto* shared = static_cast<const xrfb::DisplayAgeLiveStatus*>(
        MapViewOfFile(mapping, FILE_MAP_READ, 0, 0,
            sizeof(xrfb::DisplayAgeLiveStatus)));
    bool valid = false;
    if (shared) {
        for (int attempt = 0; attempt < 4; ++attempt) {
            const auto before = shared->sequence;
            if (before & 1) continue;
            MemoryBarrier();
            xrfb::DisplayAgeLiveStatus sample{};
            // Copy fields, not the volatile sequence field.
            sample.magic = shared->magic;
            sample.version = shared->version;
            sample.size = shared->size;
            sample.host_pid = shared->host_pid;
            sample.render_mode = shared->render_mode;
            sample.flags = shared->flags;
            sample.write_qpc = shared->write_qpc;
            sample.xr_tick = shared->xr_tick;
            sample.selected_frame_id = shared->selected_frame_id;
            sample.capture_to_predicted_display_us =
                shared->capture_to_predicted_display_us;
            sample.camera_to_predicted_display_us =
                shared->camera_to_predicted_display_us;
            sample.capture_to_xr_end_begin_us =
                shared->capture_to_xr_end_begin_us;
            sample.camera_to_xr_end_begin_us =
                shared->camera_to_xr_end_begin_us;
            MemoryBarrier();
            const auto after = shared->sequence;
            if (before != after || (after & 1)) continue;
            if (sample.magic != xrfb::display_age_live_magic ||
                sample.version != xrfb::display_age_live_version ||
                sample.size != sizeof(sample) || !sample.write_qpc) break;
            LARGE_INTEGER now{}, frequency{};
            if (QueryPerformanceCounter(&now) &&
                QueryPerformanceFrequency(&frequency) &&
                frequency.QuadPart > 0 &&
                static_cast<std::uint64_t>(now.QuadPart) >= sample.write_qpc &&
                static_cast<std::uint64_t>(now.QuadPart) - sample.write_qpc <
                    static_cast<std::uint64_t>(frequency.QuadPart) * 2U) {
                result = sample;
                valid = true;
            }
            break;
        }
        UnmapViewOfFile(shared);
    }
    CloseHandle(mapping);
    return valid;
}

// SetWindowText resets the scroll position every refresh. Preserve the user's
// scroll offset so the live Runtime Status can be inspected without jumping.
void set_runtime_status_text(HWND edit, const std::wstring& value) noexcept {
    if (!edit) return;
    const int old_line = static_cast<int>(SendMessageW(
        edit, EM_GETFIRSTVISIBLELINE, 0, 0));
    DWORD selection_start{}, selection_end{};
    SendMessageW(edit, EM_GETSEL,
        reinterpret_cast<WPARAM>(&selection_start),
        reinterpret_cast<LPARAM>(&selection_end));
    SendMessageW(edit, WM_SETREDRAW, FALSE, 0);
    SetWindowTextW(edit, value.c_str());
    SendMessageW(edit, EM_SETSEL, selection_start, selection_end);
    const int new_line = static_cast<int>(SendMessageW(
        edit, EM_GETFIRSTVISIBLELINE, 0, 0));
    SendMessageW(edit, EM_LINESCROLL, 0, old_line - new_line);
    SendMessageW(edit, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(edit, nullptr, FALSE);
}

void update_status(LauncherState& state) {
    try {
        const auto game = std::filesystem::path{state.settings.game_path};
        const auto proxy_source = state.executable_directory / L"dxgi.dll";
        const std::array stamps{
            proxy_status_file_stamp(proxy_source),
            proxy_status_file_stamp(game.parent_path() / L"dxgi.dll")};
        if (!state.proxy_status_inspection || stamps != state.proxy_status_stamps) {
            state.proxy_status_inspection = xrfb::inspect_proxy_file(game.parent_path(), proxy_source);
            state.proxy_status_stamps = stamps;
        }
        const auto& proxy_inspection = *state.proxy_status_inspection;
        const wchar_t* proxy_status{};
        switch (proxy_inspection.state) {
        case xrfb::ProxyFileState::missing:
            proxy_status = L"not installed (will be copied on Start)";
            break;
        case xrfb::ProxyFileState::current:
            proxy_status = L"CheekyRender is current";
            break;
        case xrfb::ProxyFileState::different:
            proxy_status = L"different dxgi.dll present (confirmation required)";
            break;
        }
        xrfb::ControlBlockV1 snapshot{};
        const auto has_control = xrfb::try_read_control_snapshot(
            state.control.control(),
            snapshot
        );
        const auto host_alive = process_alive(state.host_process) ||
            runtime_host_active();
        const auto game_alive = process_running(L"forzahorizon6.exe");
        const auto flag_set = [&](const xrfb::ControlFlags flag) {
            return has_control && (snapshot.flags & static_cast<std::uint32_t>(flag)) != 0U;
        };
        const bool hook_reported = flag_set(xrfb::ControlFlags::hook_diagnostics_reported);
        const bool host_reported = flag_set(xrfb::ControlFlags::host_diagnostics_reported);
        const bool hook_diagnostics = flag_set(xrfb::ControlFlags::hook_diagnostics_enabled);
        const bool host_diagnostics = flag_set(xrfb::ControlFlags::host_diagnostics_enabled);
        // Show measurements only after both processes confirm the enabled state.
        const bool show_diagnostics = state.settings.performance_diagnostics &&
            game_alive && host_alive && hook_reported && host_reported &&
            hook_diagnostics && host_diagnostics;
        const auto gpu_usage = state.gpu_usage.sample();
        set_no_activate_tuning(state, game_alive);
        if (state.vehicle_lod_expanded) {
            if (!game_alive) {
                SetWindowTextW(
                    state.vehicle_lod_runtime_label,
                    L"Runtime: FH6 is not running (configured defaults shown)"
                );
                SetWindowTextW(
                    state.vehicle_lod_raw_label,
                    L"PreferredSwitchDistances: 0, 90, 150, 300, 450, 500, 1000\r\n"
                    L"FocusCarHighQualitySwitchDistance: 90\r\n"
                    L"StandardCapacityPerLOD: 5, 5, 5, 5, 1000, 1000, 1000\r\n"
                    L"BusyCapacityPerLOD: 5, 5, 5, 5, 6, 1000, 1000\r\n"
                    L"BusyCapacityThreshold: 25"
                );
            } else if (!has_control) {
                SetWindowTextW(
                    state.vehicle_lod_runtime_label,
                    L"Runtime: waiting for the injected mod"
                );
            } else {
                const auto lod_state = static_cast<xrfb::CarLodRuntimeState>(
                    snapshot.car_lod_runtime_state
                );
                std::wostringstream lod_status;
                lod_status << L"Runtime: ";
                switch (lod_state) {
                case xrfb::CarLodRuntimeState::scanning:
                    lod_status << L"scanning for validated FH6 tables";
                    break;
                case xrfb::CarLodRuntimeState::ready:
                    lod_status << L"ready";
                    break;
                case xrfb::CarLodRuntimeState::applied:
                    lod_status << L"applied";
                    break;
                case xrfb::CarLodRuntimeState::faulted:
                    switch (snapshot.car_lod_last_error) {
                    case 1U:
                        lod_status << L"no compatible LOD tables found; retrying";
                        break;
                    case 2U:
                        lod_status << L"LOD update or verification failed; retrying";
                        break;
                    case 3U:
                        lod_status << L"LOD worker stopped after an internal error";
                        break;
                    default:
                        lod_status << L"LOD error " << snapshot.car_lod_last_error;
                        break;
                    }
                    break;
                case xrfb::CarLodRuntimeState::disabled:
                    lod_status << L"disabled; native values restored; scan idle";
                    break;
                case xrfb::CarLodRuntimeState::unavailable:
                default:
                    lod_status << L"waiting";
                    break;
                }
                if (snapshot.car_lod_copy_count != 0U) {
                    lod_status << L"    Copies: " << snapshot.car_lod_copy_count
                               << L"    Applied scale: " << std::fixed
                               << std::setprecision(2)
                               << snapshot.car_lod_applied_distance_scale
                               << L'x';
                }
                SetWindowTextW(
                    state.vehicle_lod_runtime_label,
                    lod_status.str().c_str()
                );
                if (show_diagnostics && (lod_state == xrfb::CarLodRuntimeState::ready ||
                    lod_state == xrfb::CarLodRuntimeState::applied ||
                    lod_state == xrfb::CarLodRuntimeState::disabled)) {
                    const auto append_float_array = [](
                        std::wostringstream& output,
                        const float* const values
                    ) {
                        for (std::size_t index{}; index < 7U; ++index) {
                            if (index != 0U) {
                                output << L", ";
                            }
                            output << values[index];
                        }
                    };
                    const auto append_int_array = [](
                        std::wostringstream& output,
                        const std::int32_t* const values
                    ) {
                        for (std::size_t index{}; index < 7U; ++index) {
                            if (index != 0U) {
                                output << L", ";
                            }
                            output << values[index];
                        }
                    };
                    std::wostringstream raw;
                    raw << std::defaultfloat << std::setprecision(6)
                        << L"PreferredSwitchDistances: ";
                    append_float_array(
                        raw,
                        snapshot.car_lod_preferred_switch_distances
                    );
                    raw << L"\r\nFocusCarHighQualitySwitchDistance: "
                        << snapshot.car_lod_focus_high_quality_switch_distance
                        << L"\r\nStandardCapacityPerLOD: ";
                    append_int_array(
                        raw,
                        snapshot.car_lod_standard_capacity_per_lod
                    );
                    raw << L"\r\nBusyCapacityPerLOD: ";
                    append_int_array(
                        raw,
                        snapshot.car_lod_busy_capacity_per_lod
                    );
                    raw << L"\r\nBusyCapacityThreshold: "
                        << snapshot.car_lod_busy_capacity_threshold;
                    SetWindowTextW(
                        state.vehicle_lod_raw_label,
                        raw.str().c_str()
                    );
                }
            }
            if (!show_diagnostics) SetWindowTextW(state.vehicle_lod_raw_label,
                L"Raw LOD tables are available with performance diagnostics enabled.");
        }
        std::wostringstream text;
        text << L"CheekyRender v" << release_version
             << L"\r\nDXGI: " << proxy_status
             << L"\r\nHost: " << (host_alive ? L"running" : L"stopped")
             << L"    FH6: " << (game_alive ? L"running" : L"stopped");
        if ((game_alive && (!hook_reported || hook_diagnostics != state.settings.performance_diagnostics)) ||
            (host_alive && (!host_reported || host_diagnostics != state.settings.performance_diagnostics)))
            text << L"\r\nRestart game + VR host to confirm the saved diagnostics setting.";
        text << L"\r\nGPU 3D: Forza "
             << format_gpu_usage(gpu_usage.forza)
             << L"    OpenXR Host "
             << format_gpu_usage(gpu_usage.openxr_host)
             << L"    Virtual Desktop "
             << format_gpu_usage(gpu_usage.virtual_desktop)
             << L"\r\nGPU VRAM: Forza "
             << format_gpu_memory(gpu_usage.forza)
             << L"    OpenXR Host "
             << format_gpu_memory(gpu_usage.openxr_host)
             << L"    Virtual Desktop "
             << format_gpu_memory(gpu_usage.virtual_desktop);
        if (has_control) {
            text << L"\r\nRuntime: " << runtime_state_name(snapshot.runtime_state)
                 << L"    Game state: " << game_state_name(snapshot.game_state)
                 << L"    Mode: " << presentation_mode_name(
                        snapshot.render_mode,
                        snapshot.cadence
                    )
                 << L"    HMD: "
                 << static_cast<double>(snapshot.hmd_refresh_millihz) / 1000.0
                 << L" Hz    Target: "
                 << static_cast<double>(snapshot.target_app_fps_millihz) /
                        1000.0
                 << L" FPS"
                 << L"    Sync: " << sync_state_name(snapshot.sync_state)
                 << L"\r\nFH6 render resolution: "
                 << snapshot.render_width
                 << L" x " << snapshot.render_height
                 << L"    OpenXR output: "
                 << snapshot.target_width
                 << L" x " << snapshot.target_height
                 << L"    Settings generation: "
                 << snapshot.settings_generation
                 << L"    VRS: "
                 << (snapshot.effective_vrs_mode == static_cast<std::uint32_t>(
                         xrfb::VrsMode::tier2_foveated
                     ) ? L"foveated" : L"off")
                 << L" (tier " << snapshot.vrs_tier << L")"
                 << L"\r\nTracking: "
                 << ((snapshot.tracking_state_flags & static_cast<std::uint32_t>(
                         xrfb::TrackingStateFlags::fresh
                     )) != 0U ? L"fresh" : L"not fresh")
                 << L"    IPD: " << snapshot.effective_ipd_m * 1000.0F
                 << L" mm";
            if (show_diagnostics) {
            const auto foveated_sr_requested =
                (snapshot.runtime_setting_flags & static_cast<std::uint32_t>(
                    xrfb::RuntimeSettingFlags::foveated_dlss
                )) != 0U;
            const auto foveated_sr_active =
                snapshot.dlss_sr_input_width != 0U &&
                snapshot.dlss_sr_input_height != 0U &&
                snapshot.dlss_sr_output_width != 0U &&
                snapshot.dlss_sr_output_height != 0U &&
                snapshot.dlss_sr_region_input_width != 0U &&
                snapshot.dlss_sr_region_input_height != 0U &&
                snapshot.dlss_sr_region_output_width != 0U &&
                snapshot.dlss_sr_region_output_height != 0U &&
                snapshot.dlss_sr_covered_percentage > 0.0F;
            text << L"\r\nFoveated DLSS-SR: "
                 << (foveated_sr_active
                        ? L"active"
                        : foveated_sr_requested ? L"requested; waiting"
                                                 : L"off");
            if (foveated_sr_active) {
                text << L"    Full: " << snapshot.dlss_sr_input_width
                     << L" x " << snapshot.dlss_sr_input_height
                     << L" -> " << snapshot.dlss_sr_output_width
                     << L" x " << snapshot.dlss_sr_output_height
                     << L"    DLSS region: "
                     << snapshot.dlss_sr_region_input_width
                     << L" x " << snapshot.dlss_sr_region_input_height
                     << L" -> " << snapshot.dlss_sr_region_output_width
                     << L" x " << snapshot.dlss_sr_region_output_height
                     << L"    DLSS-covered: " << std::fixed
                     << std::setprecision(1)
                     << snapshot.dlss_sr_covered_percentage << L'%';
            }
            const auto nr_setup_requested =
                (snapshot.runtime_setting_flags & static_cast<std::uint32_t>(
                    xrfb::RuntimeSettingFlags::dlss_nr_setup
                )) != 0U;
            const auto nr_live_requested =
                (snapshot.runtime_setting_flags & static_cast<std::uint32_t>(
                    xrfb::RuntimeSettingFlags::dlss_neural_rendering
                )) != 0U;
            text << L"\r\nDLSS NR setup: "
                 << dlss_nr_state_name(snapshot.dlss_nr_runtime_state)
                 << L"    Loaded: " << (nr_setup_requested ? L"requested" : L"off")
                 << L"    In game: " << (nr_live_requested ? L"on" : L"off")
                 << L"    Evaluations: "
                 << snapshot.dlss_nr_evaluation_count
                 << L" / DLSS frames: "
                 << snapshot.dlss_nr_candidate_frame_count;
            const auto append_gpu_time = [&](const std::uint32_t microseconds) {
                if (microseconds != 0U) {
                    text << std::fixed << std::setprecision(2)
                         << static_cast<double>(microseconds) / 1000.0
                         << L" ms";
                } else {
                    text << L"measuring";
                }
            };
            const auto append_sr_time = [&](const std::uint32_t microseconds) {
                if (snapshot.dlss_sr_gpu_sample_count != 0U) {
                    text << std::fixed << std::setprecision(2) << microseconds / 1000.0 << L" ms";
                } else text << L"waiting for sample";
            };
            text << L"\r\nDLSS SR GPU: NVIDIA call ";
            append_sr_time(snapshot.dlss_gpu_microseconds);
            text << L"    Peripheral DLAA/setup ";
            append_sr_time(snapshot.dlss_sr_setup_gpu_microseconds);
            text << L"    Final composite ";
            append_sr_time(snapshot.dlss_sr_composite_gpu_microseconds);
            text << L"    Total ";
            append_sr_time(snapshot.dlss_sr_total_gpu_microseconds);
            text << L"    Samples: " << snapshot.dlss_sr_gpu_sample_count;
            if (snapshot.dlss_sr_gpu_sample_tick_ms != 0U) {
                text << L"    Age: " << GetTickCount64() - snapshot.dlss_sr_gpu_sample_tick_ms << L" ms";
            }
            if(snapshot.render_mode==static_cast<std::uint32_t>(xrfb::RenderMode::alternate_stereo_dlss_fg)) {
                text << L"\r\nDLSS FG scale: " << snapshot.dlss_fg_resolution_percent << L"% width/height";
                if(snapshot.dlss_fg_sharp_center) text << L" center    Periphery: " << snapshot.dlss_fg_peripheral_percent << L"% "
                    << xrfb::fg_peripheral_method_name(snapshot.dlss_fg_peripheral_method);
                text << L"    Whole-image input: " << snapshot.dlss_fg_input_width << L" x " << snapshot.dlss_fg_input_height;
                text << L"\r\nFG output: " << (snapshot.dlss_fg_output_path == 1U ? L"direct NGX transport" :
                    snapshot.dlss_fg_output_path == 2U ? L"compact scratch selection" :
                    snapshot.dlss_fg_output_path == 3U ? L"custom periphery / DLSS center" : L"waiting")
                     << L"    Private output textures: " << std::fixed << std::setprecision(2)
                     << snapshot.dlss_fg_private_output_bytes / (1024.0 * 1024.0) << L" MiB";
                text << L"    Periphery history: " << snapshot.dlss_fg_peripheral_history_bytes / (1024.0 * 1024.0) << L" MiB";
                text << L"\r\nFG GPU: periphery + center ";
                append_gpu_time(snapshot.dlss_fg_gpu_microseconds);
                text << L"    Periphery ";append_gpu_time(snapshot.dlss_fg_peripheral_gpu_microseconds);
                text << L"    Center ";append_gpu_time(snapshot.dlss_fg_center_gpu_microseconds);
                text << L"    Including copies/selection ";
                append_gpu_time(snapshot.dlss_fg_total_gpu_microseconds);
                text << L"    Evaluations: " << snapshot.dlss_fg_evaluation_count;
                text << L"\r\nDLSS FG center: " << (snapshot.dlss_fg_center_input_width?L"enabled":L"off")
                    << L"    Input: " << snapshot.dlss_fg_center_input_width << L" x " << snapshot.dlss_fg_center_input_height
                    << L"    Evaluations: " << snapshot.dlss_fg_center_evaluation_count;
            }
            text << L"\r\nDLSS-SR watchdog: session hits "
                 << snapshot.dlss_sr_watchdog_recovery_count
                 << L"    Last hit: "
                 << format_local_unix_timestamp(
                        snapshot.dlss_sr_watchdog_last_hit_unix_seconds
                    );
            text << L"\r\nDLSS NR GPU: pipeline ";
            if (snapshot.dlss_nr_runtime_state == static_cast<std::uint32_t>(xrfb::DlssNrRuntimeState::disabled)) text << L"off";
            else append_gpu_time(snapshot.dlss_nr_gpu_microseconds);
            if (snapshot.dlss_nr_width != 0U &&
                snapshot.dlss_nr_height != 0U) {
                text << L"    Working size: " << snapshot.dlss_nr_width
                     << L" x " << snapshot.dlss_nr_height;
            }
            if (snapshot.dlss_nr_intermediate_vram_bytes != 0U) {
                text << L"    Bridge textures: "
                     << snapshot.dlss_nr_intermediate_vram_bytes
                     << L" bytes (" << std::fixed << std::setprecision(2)
                     << static_cast<double>(
                            snapshot.dlss_nr_intermediate_vram_bytes
                        ) / (1024.0 * 1024.0)
                     << L" MiB)";
            }
            if ((snapshot.dlss_nr_feature_flags & static_cast<std::uint32_t>(
                    xrfb::DlssNrFeatureFlags::hdr_codec
                )) != 0U) {
                text << L"    HDR codec";
            }
            if ((snapshot.dlss_nr_feature_flags & static_cast<std::uint32_t>(
                    xrfb::DlssNrFeatureFlags::foveated
                )) != 0U) {
                text << L"    Foveated NR";
            }
            if (snapshot.dlss_nr_last_result != 0U) {
                text << L"    Last NGX: 0x" << std::hex
                     << snapshot.dlss_nr_last_result << std::dec;
            }
            const auto triple_requested = (snapshot.runtime_setting_flags & static_cast<std::uint32_t>(
                xrfb::RuntimeSettingFlags::transport_triple_buffering)) != 0U;
            const bool mfg4=snapshot.abi_minor>=68U && snapshot.dlss_fg_multiplier==4U &&
                snapshot.render_mode==static_cast<std::uint32_t>(xrfb::RenderMode::alternate_stereo_dlss_fg);
            if(mfg4) text << L"\r\n4x transport: automatic";
            else text << L"\r\nTransport triple buffering: " << (triple_requested ? L"on" : L"off");
            text << L"    Allocated slots: " << snapshot.transport_applied_slot_count;
            if (snapshot.transport_applied_slot_count != (mfg4 ? 8U : triple_requested ? 6U : 4U))
                text << L"    change pending or transport inactive";
            text << L"\r\nFoveated output: "
                 << (snapshot.output_applied_foveation ? L"compact" : L"full resolution")
                 << L"    Transport/cache: " << snapshot.output_texture_width << L" x " << snapshot.output_texture_height;
            if (snapshot.render_mode == static_cast<std::uint32_t>(xrfb::RenderMode::alternate_frame_warping))
                text << L"    AFW bypass";
            else if (snapshot.render_mode == static_cast<std::uint32_t>(xrfb::RenderMode::alternate_stereo_dlss_fg))
                text << L"    Automatic DLSS FG transport";
            else if (snapshot.foveated_output != snapshot.output_applied_foveation)
                text << L"    change pending or unavailable";
            text << L"\r\nOpenXR GPU (rolling): copy ";
            append_gpu_time(snapshot.openxr_gpu_copy_microseconds);
            text << L"    projection ";
            append_gpu_time(snapshot.openxr_gpu_projection_microseconds);
            text << L"    HUD ";
            if (snapshot.openxr_hud_draw_count == 0U &&
                snapshot.openxr_gpu_render_sample_count != 0U) {
                text << L"off";
            } else {
                append_gpu_time(snapshot.openxr_gpu_hud_microseconds);
            }
            text << L"    render ";
            append_gpu_time(snapshot.openxr_gpu_render_microseconds);
            text << L"    accounted ";
            append_gpu_time(snapshot.openxr_gpu_accounted_microseconds);
            text << L"\r\nOpenXR shader workload: projection "
                 << std::fixed << std::setprecision(2)
                 << static_cast<double>(
                        snapshot.openxr_projection_pixel_shader_invocations
                    ) / 1'000'000.0
                 << L" M PS invocations ("
                 << snapshot.openxr_projection_draw_count
                 << L" draws), HUD "
                 << static_cast<double>(
                        snapshot.openxr_hud_pixel_shader_invocations
                    ) / 1'000'000.0
                 << L" M (" << snapshot.openxr_hud_draw_count << L" draws)";
            text << L"\r\nOpenXR telemetry: "
                 << ((snapshot.openxr_gpu_timing_flags &
                      static_cast<std::uint32_t>(
                          xrfb::OpenXrGpuTimingFlags::timestamps
                      )) != 0U ? L"timestamps" : L"no timestamps")
                 << L"/"
                 << ((snapshot.openxr_gpu_timing_flags &
                      static_cast<std::uint32_t>(
                          xrfb::OpenXrGpuTimingFlags::pipeline_statistics
                      )) != 0U ? L"pipeline stats" : L"no pipeline stats");
            if (snapshot.openxr_gpu_timestamp_frequency != 0U) {
                text << L"    clock " << std::fixed << std::setprecision(1)
                     << static_cast<double>(
                            snapshot.openxr_gpu_timestamp_frequency
                        ) / 1'000'000.0
                     << L" MHz";
            }
            text << L"    samples copy/render "
                 << snapshot.openxr_gpu_copy_sample_count << L"/"
                 << snapshot.openxr_gpu_render_sample_count;
            const auto mib = [](const std::uint64_t bytes) {
                return static_cast<double>(bytes) / (1024.0 * 1024.0);
            };
            text << L"\r\nOpenXR identified textures: transport "
                 << std::fixed << std::setprecision(1)
                 << mib(snapshot.openxr_transport_texture_bytes)
                 << L" MiB, eye cache "
                 << mib(snapshot.openxr_eye_cache_texture_bytes)
                 << L" MiB";
            text << L"\r\nOpenXR runtime-facing textures: projection swapchain "
                 << mib(snapshot.openxr_projection_swapchain_bytes)
                 << L" MiB, HUD "
                 << mib(snapshot.openxr_hud_swapchain_bytes)
                 << L" MiB, total "
                 << mib(snapshot.openxr_identified_texture_bytes)
                 << L" MiB    images "
                 << snapshot.openxr_projection_swapchain_image_count
                 << L" + " << snapshot.openxr_hud_swapchain_image_count;
            // This is predicted display image age, NOT measured pixel-on-panel
            // latency. Camera refresh is hook-side, not a world-state sample.
            xrfb::DisplayAgeLiveStatus display_age{};
            const auto has_live_age = host_alive &&
                try_read_display_age_live(display_age) &&
                display_age.render_mode == snapshot.render_mode &&
                (display_age.flags & xrfb::display_age_submitted) != 0U;
            text << L"\r\nPredicted HMD image age (oldest eye): ";
            if (has_live_age &&
                (display_age.flags & xrfb::display_age_predicted_valid)) {
                text << L"capture ";
                if (display_age.flags & xrfb::display_age_capture_valid)
                    text << std::fixed << std::setprecision(2)
                         << display_age.capture_to_predicted_display_us / 1000.0 << L" ms";
                else text << L"n/a";
                text << L"    camera refresh ";
                if (display_age.flags & xrfb::display_age_camera_valid)
                    text << std::fixed << std::setprecision(2)
                         << display_age.camera_to_predicted_display_us / 1000.0 << L" ms";
                else text << L"n/a";
            } else {
                text << (has_live_age ? L"QPC conversion unavailable" :
                    L"waiting for live host frame");
            }
            text << L"\r\nAge at xrEndFrame call (CPU): ";
            if (has_live_age) {
                text << L"capture ";
                if (display_age.flags & xrfb::display_age_capture_valid)
                    text << std::fixed << std::setprecision(2)
                         << display_age.capture_to_xr_end_begin_us / 1000.0 << L" ms";
                else text << L"n/a";
                text << L"    camera refresh ";
                if (display_age.flags & xrfb::display_age_camera_valid)
                    text << std::fixed << std::setprecision(2)
                         << display_age.camera_to_xr_end_begin_us / 1000.0 << L" ms";
                else text << L"n/a";
                text << L"    XR tick " << display_age.xr_tick;
            } else text << L"waiting";
            text << L"\r\nAge caveat: predicted display, not measured Quest scanout;"
                    L" camera refresh is not verified world-state time";
            text << L"\r\nFrame ages (ms, legacy host): source/latest "
                 << static_cast<double>(snapshot.frame_age_microseconds) / 1000.0
                 << L"    published/pair "
                 << static_cast<double>(snapshot.selected_pair_published_age_microseconds) / 1000.0
                 << L"    active/pair "
                 << static_cast<double>(snapshot.active_pair_age_microseconds) / 1000.0;
            text << L"\r\nLatency work (CPU/GPU waits included): capture "
                 << static_cast<double>(
                        snapshot.capture_submit_microseconds
                    ) / 1000.0
                 << L" ms, transport "
                 << static_cast<double>(
                        snapshot.transport_copy_microseconds
                    ) / 1000.0
                 << L" ms, compositor "
                 << static_cast<double>(
                        snapshot.compositor_render_microseconds
                    ) / 1000.0
                 << L" ms, XR frame "
                 << static_cast<double>(
                        snapshot.openxr_frame_cpu_microseconds
                    ) / 1000.0
                 << L" ms";
            text << L"\r\nXR timing: interval "
                 << static_cast<double>(
                        snapshot.openxr_frame_interval_microseconds
                    ) / 1000.0
                 << L" ms, pre-wait "
                 << static_cast<double>(
                        snapshot.openxr_pre_wait_cpu_microseconds
                    ) / 1000.0
                 << L" ms, xrWaitFrame "
                 << static_cast<double>(
                        snapshot.openxr_wait_frame_cpu_microseconds
                    ) / 1000.0
                 << L" ms, tracking "
                 << static_cast<double>(
                        snapshot.openxr_tracking_cpu_microseconds
                    ) / 1000.0
                 << L" ms, xrBeginFrame "
                 << static_cast<double>(
                        snapshot.openxr_begin_frame_cpu_microseconds
                    ) / 1000.0
                 << L" ms, swapchain wait "
                 << static_cast<double>(
                        snapshot.openxr_swapchain_wait_cpu_microseconds
                    ) / 1000.0
                 << L" ms, xrEndFrame "
                 << static_cast<double>(
                        snapshot.openxr_end_frame_cpu_microseconds
                    ) / 1000.0
                 << L" ms";
            text << L"\r\nProxy CPU (120-frame average): camera "
                 << static_cast<double>(
                        snapshot.camera_hook_cpu_microseconds
                    ) / 1000.0
                 << L" ms, pacing "
                 << static_cast<double>(
                        snapshot.pacing_wait_microseconds
                    ) / 1000.0
                 << L" ms, capture "
                 << static_cast<double>(
                        snapshot.capture_submit_microseconds
                    ) / 1000.0
                 << L" ms, DXGI Present "
                 << static_cast<double>(
                        snapshot.dxgi_present_cpu_microseconds
                    ) / 1000.0
                 << L" ms, total "
                 << static_cast<double>(
                        snapshot.proxy_frame_cpu_microseconds
                    ) / 1000.0
                 << L" ms";
            } else {
                text << L"\r\nDetailed diagnostic readouts are disabled."
                     << L"\r\nAutomatic DLSS slowdown recovery remains enabled.";
            }
            if (snapshot.fault_status[0] != '\0') {
                text << L"\r\nFault: "
                     << widen_message(std::string{snapshot.fault_status});
            }
            if (snapshot.render_mode == static_cast<std::uint32_t>(
                    xrfb::RenderMode::alternate_frame_warping)) {
                text << L"\r\nAFW: " << widen_message(snapshot.afw_status);
                if (show_diagnostics) text << L"    Warps: " << snapshot.afw_evaluation_count;
            }
            const auto profile_state =
                static_cast<xrfb::Fh6ProfileDiscoveryState>(
                    snapshot.fh6_profile_discovery_state
                );
            switch (profile_state) {
            case xrfb::Fh6ProfileDiscoveryState::compiled_profile:
                text << L"\r\nFH6 profile: built-in profile active";
                break;
            case xrfb::Fh6ProfileDiscoveryState::generated_profile:
                text << L"\r\nFH6 profile: generated profile active";
                break;
            case xrfb::Fh6ProfileDiscoveryState::scanning_registry:
                text << L"\r\nFH6 profile update: scanning the new build. Load into free roam."
                        L" This can take a few minutes; please wait.";
                break;
            case xrfb::Fh6ProfileDiscoveryState::select_driver:
                text << L"\r\nFH6 profile update: select Driver camera in free roam";
                break;
            case xrfb::Fh6ProfileDiscoveryState::select_far_chase:
                text << L"\r\nFH6 profile update: select Far Chase in free roam";
                break;
            case xrfb::Fh6ProfileDiscoveryState::validate_pause_cycles:
                text << L"\r\nFH6 profile update: pause/unpause five times ("
                     << snapshot.fh6_profile_discovery_progress << L"/5)";
                break;
            case xrfb::Fh6ProfileDiscoveryState::restart_required:
                text << L"\r\nFH6 profile update: validated and saved; restart FH6";
                break;
            case xrfb::Fh6ProfileDiscoveryState::faulted:
                if (snapshot.fh6_profile_discovery_error ==
                    static_cast<std::uint32_t>(
                        xrfb::Fh6ProfileDiscoveryError::package_version
                    )) {
                    text << L"\r\nFH6 profile update failed: game build "
                            L"version unavailable";
                } else {
                    text << L"\r\nFH6 profile update failed; code "
                         << snapshot.fh6_profile_discovery_error;
                }
                text << L" (game memory was not modified)";
                break;
            case xrfb::Fh6ProfileDiscoveryState::unavailable:
            default:
                break;
            }
        }
        const auto status = text.str();
        if (status != state.last_runtime_status) {
            set_runtime_status_text(state.status_label, status);
            state.last_runtime_status = status;
        }
        EnableWindow(state.stop_button, host_alive ? TRUE : FALSE);
        EnableWindow(state.start_button, host_alive ? FALSE : TRUE);
        std::error_code target_error;
        const auto has_local_dxgi = std::filesystem::exists(
            game.parent_path() / L"dxgi.dll",
            target_error
        );
        EnableWindow(
            state.uninstall_button,
            has_local_dxgi && !target_error && !game_alive ? TRUE : FALSE
        );
    } catch (const std::exception& error) {
        state.last_runtime_status.clear();
        set_runtime_status_text(state.status_label, widen_message(error.what()));
    }
}

void reset_camera_settings(LauncherState& state) {
    const auto defaults = xrfb::default_runtime_settings();
    state.settings.seat_x_m = defaults.seat_x_m;
    state.settings.seat_y_m = defaults.seat_y_m;
    state.settings.seat_z_m = defaults.seat_z_m;
    state.settings.pitch_offset_degrees = defaults.pitch_offset_degrees;
    state.settings.fov_offset_degrees = defaults.fov_offset_degrees;
    state.settings.far_chase_fov_offset_degrees =
        defaults.far_chase_fov_offset_degrees;
    state.settings.world_scale = defaults.world_scale;
    state.settings.fh6_camera_motion = defaults.fh6_camera_motion;
    populate_settings_controls(state);
    publish_settings(state);
}

void reset_all_settings(LauncherState& state) {
    const auto game_path = state.settings.game_path;
    state.settings = xrfb::default_runtime_settings();
    state.settings.game_path = game_path;
    populate_settings_controls(state);
    publish_settings(state);
}

void reset_dlss_nr_feature(LauncherState& state) {
    publish_settings(state);
    xrfb::ControlWriteGuard update{state.control.control()};
    ++state.control.control().dlss_nr_reset_generation;
    state.control.control().dlss_nr_last_result = 0U;
    state.control.control().dlss_nr_runtime_state =
        static_cast<std::uint32_t>(xrfb::DlssNrRuntimeState::runtime_ready);
}

[[nodiscard]] bool is_live_setting_control(const int id) noexcept {
    return id == game_edit_id ||
        id == disable_warnings_id ||
        id == mode_id || id == dlss_fg_multiplier_id ||
        id == vrs_mode_id || id == foveated_output_id ||
        (id >= dlss_fg_resolution_id && id <= dlss_fg_transition_width_id) ||
        (id >= foveated_dlss_id && id <= dlss_sr_preset_id) ||
        (id >= dlss_nr_setup_id &&
         id <= dlss_nr_motion_scale_y_id) ||
        id == car_lod_enabled_id ||
        id == car_lod_allow_highest_non_focus_id ||
        (id >= resolution_scale_id && id <= force_minimize_id);
}

void create_controls(const HWND window, LauncherState& state) {
    add_control(
        window,
        L"BUTTON",
        L"Game & session",
        BS_GROUPBOX,
        16,
        8,
        718,
        126
    );
    add_control(window, L"STATIC", L"FH6 executable", 0U, 28, 27, 150, 18);
    state.game_edit = add_control(
        window, L"EDIT", L"", ES_AUTOHSCROLL, 28, 45, 694, 24,
        game_edit_id, WS_EX_CLIENTEDGE
    );
    state.uninstall_button = add_control(
        window, L"BUTTON", L"Uninstall Mod", BS_PUSHBUTTON,
        28, 78, 116, 30, uninstall_button_id
    );
    state.start_button = add_control(
        window, L"BUTTON", L"Start VR + FH6", BS_DEFPUSHBUTTON,
        152, 78, 132, 30, start_button_id
    );
    state.stop_button = add_control(
        window, L"BUTTON", L"Stop VR", BS_PUSHBUTTON,
        292, 78, 76, 30, stop_button_id
    );
    add_control(
        window, L"BUTTON", L"Open logs", BS_PUSHBUTTON,
        376, 78, 80, 30, open_logs_button_id
    );
    state.recenter_button = add_control(
        window, L"BUTTON", L"Recenter (Ctrl+Space)", BS_PUSHBUTTON,
        462, 78, 132, 30, recenter_button_id
    );
    state.reset_all_button = add_control(
        window, L"BUTTON", L"Reset All Settings", BS_PUSHBUTTON,
        600, 78, 122, 30, reset_all_button_id
    );
    state.rendering_group = add_control(
        window,
        L"BUTTON",
        L"Rendering",
        BS_GROUPBOX,
        16,
        142,
        718,
        210
    );
    const auto rendering_existing = child_controls(window);
    add_control(window, L"STATIC", L"VR mode", 0U, 28, 164, 54, 20);
    state.mode = add_control(
        window, L"COMBOBOX", L"",
        CBS_DROPDOWNLIST | WS_VSCROLL,
        88, 158, 204, 120, mode_id, WS_EX_CLIENTEDGE
    );
    SendMessageW(state.mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Mono"));
    SendMessageW(state.mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Full-rate AFR"));
    SendMessageW(state.mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"AFR-half"));
    SendMessageW(state.mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"AFW (PureDark)"));
    SendMessageW(state.mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Full Rate AFR v2"));
    SendMessageW(state.mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Half Rate AFR v2"));
    SendMessageW(state.mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"AFR v3 DLSS-FG"));

    add_control(
        window,
        L"STATIC",
        L"Exact render resolution",
        0U,
        304,
        164,
        108,
        20
    );
    state.exact_width = add_control(
        window, L"EDIT", L"", ES_AUTOHSCROLL, 418, 158, 68, 24,
        exact_width_id, WS_EX_CLIENTEDGE
    );
    add_control(window, L"STATIC", L"x", 0U, 494, 164, 12, 20);
    state.exact_height = add_control(
        window, L"EDIT", L"", ES_AUTOHSCROLL, 510, 158, 68, 24,
        exact_height_id, WS_EX_CLIENTEDGE
    );
    add_control(
        window,
        L"STATIC",
        L"0 x 0 = automatic",
        0U,
        588,
        164,
        124,
        20
    );

    state.dlss_fg_multiplier_label = add_control(window, L"STATIC", L"DLSS-FG", 0U, 28, 196, 70, 20);
    state.dlss_fg_multiplier = add_control(window, L"COMBOBOX", L"",
        CBS_DROPDOWNLIST | WS_VSCROLL, 102, 190, 190, 120, dlss_fg_multiplier_id, WS_EX_CLIENTEDGE);
    SendMessageW(state.dlss_fg_multiplier, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"2x (standard)"));
    SendMessageW(state.dlss_fg_multiplier, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"4x (multi-frame)"));
    state.sync_fps = add_control(window, L"BUTTON", L"Sync FPS", BS_AUTOCHECKBOX, 28, 222, 95, 24, sync_fps_id);
    state.frame_buffering = add_control(window, L"BUTTON", L"Frame buffering (AFR)", BS_AUTOCHECKBOX, 133, 222, 180, 24, frame_buffering_id);
    state.force_minimize = add_control(window, L"BUTTON", L"Minimize mirror", BS_AUTOCHECKBOX, 323, 222, 130, 24, force_minimize_id);
    state.transport_triple_buffering = add_control(window, L"BUTTON",
        L"Transport triple buffering", BS_AUTOCHECKBOX, 28, 254, 245, 24, transport_triple_buffering_id);
    add_control(window, L"STATIC", L"4 slots off / 6 slots on", 0U, 282, 258, 170, 20);
    state.afw_tuning_button = add_control(window, L"BUTTON", L"AFW history options...", BS_PUSHBUTTON, 463, 254, 249, 24, afw_tuning_button_id);

    state.render_resolution_scale = add_slider_row(
        window, L"Render scale (restart)", 28, 282, 684,
        render_resolution_scale_id, 25, 200, 0.01F, 2, false, L"x"
    );
    position_control(
        state.render_resolution_scale.track,
        176,
        282,
        270,
        28
    );
    position_control(
        state.render_resolution_scale.value,
        454,
        286,
        190,
        20
    );
    state.render_resolution_probe_button = add_control(
        window,
        L"BUTTON",
        L"Fetch",
        BS_PUSHBUTTON,
        652,
        281,
        60,
        27,
        render_resolution_probe_id
    );
    state.resolution_scale = add_slider_row(window, L"OpenXR output scale", 28, 314, 684, resolution_scale_id, 25, 200, 0.01F, 2, false, L"x");
    state.rendering_controls = new_child_controls(
        window,
        rendering_existing
    );
    state.rendering_collapse = add_control(
        window,
        L"BUTTON",
        L"Hide",
        BS_PUSHBUTTON,
        90,
        143,
        44,
        18,
        rendering_collapse_id
    );

    state.foveated_group = add_control(
        window,
        L"BUTTON",
        L"Foveated rendering",
        BS_GROUPBOX,
        16,
        364,
        718,
        148
    );
    const auto foveated_existing = child_controls(window);
    state.vrs_mode_label = add_control(
        window, L"STATIC", L"Mode", 0U, 28, 386, 42, 20
    );
    state.vrs_mode = add_control(
        window, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL,
        78, 380, 145, 80, vrs_mode_id, WS_EX_CLIENTEDGE
    );
    SendMessageW(state.vrs_mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Off"));
    SendMessageW(state.vrs_mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Foveated"));
    state.vrs_description = add_control(
        window,
        L"STATIC",
        L"Requires D3D12 VRS Tier 2.",
        0U,
        238,
        386,
        440,
        20
    );
    state.vrs_center_width = add_slider_row(window, L"Center width", 28, 414, 684, vrs_center_width_id, 5, 100, 0.01F, 2);
    state.vrs_center_height = add_slider_row(window, L"Center height", 28, 446, 684, vrs_center_height_id, 5, 100, 0.01F, 2);
    state.vrs_roundness = add_slider_row(window, L"Center roundness", 28, 478, 684, vrs_roundness_id, 0, 100, 0.01F, 2);
    state.vrs_middle_offset = add_slider_row(window, L"Middle region offset", 28, 510, 684, vrs_middle_offset_id, 0, 100, 0.01F, 2);
    state.foveated_controls = new_child_controls(
        window,
        foveated_existing
    );
    state.foveated_collapse = add_control(
        window,
        L"BUTTON",
        L"Show",
        BS_PUSHBUTTON,
        132,
        365,
        44,
        18,
        foveated_collapse_id
    );

    state.dlss_sr_group = add_control(
        window,
        L"BUTTON",
        L"Foveated DLSS-SR",
        BS_GROUPBOX,
        16,
        490,
        718,
        224
    );
    const auto dlss_sr_existing = child_controls(window);
    state.foveated_dlss = add_control(
        window,
        L"BUTTON",
        L"Override game DLSS-SR",
        BS_AUTOCHECKBOX,
        28,
        510,
        190,
        24,
        foveated_dlss_id
    );
    state.dlss_sr_peripheral_dlaa = add_control(
        window,
        L"BUTTON",
        L"Peripheral DLAA (preset E)",
        BS_AUTOCHECKBOX,
        28,
        640,
        250,
        24,
        dlss_sr_peripheral_dlaa_id
    );
    state.dlss_sr_preset_label = add_control(
        window, L"STATIC", L"Model", 0U, 230, 514, 44, 20
    );
    state.dlss_sr_preset = add_control(
        window,
        L"COMBOBOX",
        L"",
        CBS_DROPDOWNLIST | WS_VSCROLL,
        278,
        508,
        210,
        100,
        dlss_sr_preset_id,
        WS_EX_CLIENTEDGE
    );
    state.dlss_sr_fix_motion_blur = add_control(
        window, L"BUTTON", L"Fix motion-vector blur", BS_AUTOCHECKBOX,
        506, 510, 210, 24, dlss_sr_fix_motion_blur_id
    );
    SendMessageW(state.dlss_sr_preset, CB_ADDSTRING, 0,
        reinterpret_cast<LPARAM>(L"Use game preset"));
    SendMessageW(state.dlss_sr_preset, CB_ADDSTRING, 0,
        reinterpret_cast<LPARAM>(L"Preset K (quality)"));
    SendMessageW(state.dlss_sr_preset, CB_ADDSTRING, 0,
        reinterpret_cast<LPARAM>(L"Preset L (stable/sharp)"));
    SendMessageW(state.dlss_sr_preset, CB_ADDSTRING, 0,
        reinterpret_cast<LPARAM>(L"Preset M (performance)"));
    state.dlss_sr_width = add_slider_row(
        window, L"DLSS width", 28, 548, 616,
        dlss_sr_width_id, 20, 100, 0.01F, 2
    );
    state.dlss_sr_height = add_slider_row(
        window, L"DLSS height", 28, 580, 616,
        dlss_sr_height_id, 20, 100, 0.01F, 2
    );
    state.dlss_sr_transition_width = add_slider_row(
        window, L"Transition width", 28, 612, 616,
        dlss_sr_transition_width_id, 0, 30, 0.01F, 2
    );
    state.dlss_sr_peripheral_dlaa_scale = add_slider_row(
        window, L"DLAA scale (internal res)", 28, 672, 616,
        dlss_sr_peripheral_dlaa_scale_id, 20, 100, 0.01F, 2
    );
    state.dlss_sr_match_foveated = add_control(window, L"BUTTON", L"Match foveated rendering", BS_AUTOCHECKBOX,
        28, 540, 260, 24, dlss_sr_match_foveated_id);
    state.dlss_sr_controls = new_child_controls(window, dlss_sr_existing);
    state.dlss_sr_collapse = add_control(
        window,
        L"BUTTON",
        L"Hide",
        BS_PUSHBUTTON,
        126,
        491,
        44,
        18,
        dlss_sr_collapse_id
    );

    state.dlss_fg_group = add_control(window, L"BUTTON", L"Foveated DLSS-FG",
        BS_GROUPBOX, 16, 490, 718, 270);
    const auto dlss_fg_existing = child_controls(window);
    state.dlss_fg_resolution_label = add_control(window, L"STATIC", L"FG scale (width/height)",
        0U, 28, 518, 180, 20);
    state.dlss_fg_resolution = add_control(window, L"COMBOBOX", L"",
        CBS_DROPDOWNLIST | WS_VSCROLL, 215, 512, 200, 110, dlss_fg_resolution_id, WS_EX_CLIENTEDGE);
    for (const auto* label : {L"25%", L"50%", L"75%", L"100% (native size)"})
        SendMessageW(state.dlss_fg_resolution, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
    state.dlss_fg_sharp_center=add_control(window,L"BUTTON",L"Enable foveation",BS_AUTOCHECKBOX,
        28,544,260,24,dlss_fg_sharp_center_id);
    state.dlss_fg_peripheral_label=add_control(window,L"STATIC",L"Periphery scale",0U,28,578,180,20);
    state.dlss_fg_peripheral=add_control(window,L"COMBOBOX",L"",CBS_DROPDOWNLIST|WS_VSCROLL,
        215,572,200,110,dlss_fg_peripheral_id,WS_EX_CLIENTEDGE);
    for(const auto* label : {L"25%",L"50%",L"75%",L"100% (native size)"})
        SendMessageW(state.dlss_fg_peripheral,CB_ADDSTRING,0,reinterpret_cast<LPARAM>(label));
    state.dlss_fg_peripheral_method_label=add_control(window,L"STATIC",L"Periphery method",0U,28,610,180,20);
    state.dlss_fg_peripheral_method=add_control(window,L"COMBOBOX",L"",CBS_DROPDOWNLIST|WS_VSCROLL,
        215,604,494,180,dlss_fg_peripheral_method_id,WS_EX_CLIENTEDGE);
    for(std::uint32_t method=0;method<=3;++method)
        SendMessageW(state.dlss_fg_peripheral_method,CB_ADDSTRING,0,
            reinterpret_cast<LPARAM>(xrfb::fg_peripheral_method_name(method)));
    state.dlss_fg_center_width=add_slider_row(window,L"Center width",28,574,616,dlss_fg_center_width_id,20,100,0.01F,2);
    state.dlss_fg_center_height=add_slider_row(window,L"Center height",28,606,616,dlss_fg_center_height_id,20,100,0.01F,2);
    state.dlss_fg_transition_width=add_slider_row(window,L"Transition width",28,638,616,dlss_fg_transition_width_id,0,30,0.01F,2);
    state.dlss_fg_description = add_control(window, L"STATIC",
        L"FG scale applies to the whole image, or the DLSS center with foveation enabled.\nPeriphery scale applies to every method. None holds the previous same-eye frame.",
        0U, 28, 547, 684, 36);
    state.dlss_fg_controls = new_child_controls(window, dlss_fg_existing);
    state.dlss_fg_collapse = add_control(window, L"BUTTON", L"Show", BS_PUSHBUTTON,
        128, 491, 44, 18, dlss_fg_collapse_id);
    state.output_group = add_control(window, L"BUTTON", L"Foveated output (Reduce VRAM usage)",
        BS_GROUPBOX, 16, 770, 718, 204);
    const auto output_existing = child_controls(window);
    state.foveated_output = add_control(window, L"BUTTON", L"Compact output - live toggle",
        BS_AUTOCHECKBOX, 28, 794, 420, 24, foveated_output_id);
    state.output_focus_width = add_slider_row(window, L"Focus width", 28, 828, 616,
        output_focus_width_id, 20, 100, 0.01F, 2);
    state.output_focus_height = add_slider_row(window, L"Focus height", 28, 860, 616,
        output_focus_height_id, 20, 100, 0.01F, 2);
    state.output_peripheral_scale = add_slider_row(window, L"Periphery resolution", 28, 892, 616,
        output_peripheral_scale_id, 20, 100, 0.01F, 2);
    state.output_description = add_control(window, L"STATIC",
        L"Fixed center at native pixel density. Periphery scale applies to width and height.\nApplies on slider release; compare VRAM and OpenXR GPU timings below. AFW bypasses this.",
        0U, 28, 928, 684, 36);
    state.output_controls = new_child_controls(window, output_existing);
    state.output_collapse = add_control(window, L"BUTTON", L"Show", BS_PUSHBUTTON,
        300, 771, 44, 18, output_collapse_id);

    state.dlss_nr_group = add_control(
        window,
        L"BUTTON",
        L"DLSS 5 Neural Rendering",
        BS_GROUPBOX,
        16,
        490,
        718,
        318
    );
    const auto dlss_nr_existing = child_controls(window);
    state.dlss_nr_setup = add_control(
        window,
        L"BUTTON",
        L"Load/setup NR runtime (restart FH6)",
        BS_AUTOCHECKBOX,
        28,
        510,
        258,
        24,
        dlss_nr_setup_id
    );
    state.dlss_neural_rendering = add_control(
        window,
        L"BUTTON",
        L"Enable NR (Alt+Shift+5)",
        BS_AUTOCHECKBOX,
        294,
        510,
        176,
        24,
        dlss_neural_rendering_id
    );
    state.foveated_dlss_nr = add_control(
        window,
        L"BUTTON",
        L"Foveate DLSS-NR",
        BS_AUTOCHECKBOX,
        28,
        540,
        250,
        24,
        foveated_dlss_nr_id
    );
    state.dlss_nr_foveation_width = add_slider_row(
        window, L"NR width", 28, 568, 330,
        dlss_nr_foveation_width_id, 20, 100, 0.01F, 2
    );
    state.dlss_nr_foveation_height = add_slider_row(
        window, L"NR height", 28, 596, 330,
        dlss_nr_foveation_height_id, 20, 100, 0.01F, 2
    );
    state.dlss_nr_roundness = add_slider_row(
        window, L"NR shape roundness", 28, 624, 330,
        dlss_nr_roundness_id, 0, 100, 0.01F, 2
    );
    state.dlss_nr_transition_width = add_slider_row(
        window, L"NR transition width", 28, 652, 330,
        dlss_nr_transition_width_id, 0, 30, 0.01F, 2
    );
    state.dlss_nr_working_scale = add_slider_row(
        window, L"NR working scale", 28, 680, 330,
        dlss_nr_working_scale_id, 50, 100, 0.01F, 2, false, L"x"
    );
    state.dlss_nr_preset_label = add_control(
        window, L"STATIC", L"Preset", 0U, 500, 514, 46, 20
    );
    state.dlss_nr_preset = add_control(
        window,
        L"COMBOBOX",
        L"",
        CBS_DROPDOWNLIST | WS_VSCROLL,
        552,
        508,
        94,
        80,
        dlss_nr_preset_id,
        WS_EX_CLIENTEDGE
    );
    SendMessageW(
        state.dlss_nr_preset,
        CB_ADDSTRING,
        0,
        reinterpret_cast<LPARAM>(L"Default")
    );
    SendMessageW(
        state.dlss_nr_preset,
        CB_ADDSTRING,
        0,
        reinterpret_cast<LPARAM>(L"Preset 1")
    );
    state.dlss_nr_intensity = add_slider_row(
        window, L"NR intensity", 382, 540, 330,
        dlss_nr_intensity_id, 0, 200, 0.01F, 2
    );
    state.dlss_nr_local_tone = add_slider_row(
        window, L"Local tone", 382, 568, 330,
        dlss_nr_local_tone_id, 0, 200, 0.01F, 2
    );
    state.dlss_nr_local_structure = add_slider_row(
        window, L"Local structure", 382, 596, 330,
        dlss_nr_local_structure_id, 0, 200, 0.01F, 2
    );
    state.dlss_nr_skin_structure = add_slider_row(
        window, L"Skin structure", 382, 624, 330,
        dlss_nr_skin_structure_id, -100, 200, 0.01F, 2
    );
    state.dlss_nr_paper_white = add_slider_row(
        window, L"Paper-white", 382, 652, 330,
        dlss_nr_paper_white_id, 10, 400, 0.01F, 2
    );
    state.dlss_nr_hdr_transfer = add_slider_row(
        window, L"HDR transfer", 382, 680, 330,
        dlss_nr_hdr_transfer_id, 0, 200, 0.01F, 2
    );
    state.dlss_nr_color_strength = add_slider_row(
        window, L"Color strength", 382, 708, 330,
        dlss_nr_color_strength_id, 0, 200, 0.01F, 2
    );
    state.dlss_nr_motion_scale_x = add_slider_row(
        window, L"Motion scale X", 382, 736, 330,
        dlss_nr_motion_scale_x_id, -2000, 2000, 0.001F, 3
    );
    state.dlss_nr_motion_scale_y = add_slider_row(
        window, L"Motion scale Y", 382, 764, 330,
        dlss_nr_motion_scale_y_id, -2000, 2000, 0.001F, 3
    );
    state.dlss_nr_automatic_mask = add_control(
        window, L"BUTTON", L"Automatic mask", BS_AUTOCHECKBOX,
        28, 710, 132, 24, dlss_nr_automatic_mask_id
    );
    state.dlss_nr_ui_correction = add_control(
        window, L"BUTTON", L"NR UI correction", BS_AUTOCHECKBOX,
        166, 710, 142, 24, dlss_nr_ui_correction_id
    );
    state.dlss_nr_depth_label = add_control(
        window, L"STATIC", L"Depth convention", 0U, 28, 742, 96, 20
    );
    state.dlss_nr_depth_convention = add_control(
        window,
        L"COMBOBOX",
        L"",
        CBS_DROPDOWNLIST | WS_VSCROLL,
        130,
        680,
        170,
        90,
        dlss_nr_depth_convention_id,
        WS_EX_CLIENTEDGE
    );
    SendMessageW(
        state.dlss_nr_depth_convention,
        CB_ADDSTRING,
        0,
        reinterpret_cast<LPARAM>(L"Use game NGX flag")
    );
    SendMessageW(
        state.dlss_nr_depth_convention,
        CB_ADDSTRING,
        0,
        reinterpret_cast<LPARAM>(L"Normal depth")
    );
    SendMessageW(
        state.dlss_nr_depth_convention,
        CB_ADDSTRING,
        0,
        reinterpret_cast<LPARAM>(L"Reversed depth")
    );
    state.dlss_nr_controls = new_child_controls(window, dlss_nr_existing);
    state.dlss_nr_collapse = add_control(
        window,
        L"BUTTON",
        L"Hide",
        BS_PUSHBUTTON,
        162,
        491,
        44,
        18,
        dlss_nr_collapse_id
    );

    state.vehicle_lod_group = add_control(
        window,
        L"BUTTON",
        L"Vehicle LOD",
        BS_GROUPBOX,
        16,
        488,
        718,
        258
    );
    const auto vehicle_lod_existing = child_controls(window);
    state.car_lod_enabled = add_control(
        window,
        L"BUTTON",
        L"Enable Vehicle LOD override",
        BS_AUTOCHECKBOX,
        28,
        508,
        260,
        24,
        car_lod_enabled_id
    );
    state.car_lod_distance_scale = add_slider_row(
        window,
        L"Distance scale",
        28,
        536,
        684,
        car_lod_distance_scale_id,
        50,
        500,
        0.01F,
        2,
        false,
        L"x"
    );
    state.car_lod_allow_highest_non_focus = add_control(
        window,
        L"BUTTON",
        L"Allow highest LOD for non-focus cars",
        BS_AUTOCHECKBOX,
        28,
        568,
        300,
        24,
        car_lod_allow_highest_non_focus_id
    );
    state.car_lod_high_detail_capacity = add_slider_row(
        window,
        L"High-detail car capacity",
        28,
        596,
        684,
        car_lod_high_detail_capacity_id,
        0,
        32,
        1.0F,
        0
    );
    state.vehicle_lod_runtime_label = add_control(
        window,
        L"STATIC",
        L"Runtime: FH6 is not running (configured defaults shown)",
        0U,
        28,
        630,
        684,
        18
    );
    state.vehicle_lod_raw_label = add_control(
        window,
        L"STATIC",
        L"PreferredSwitchDistances: 0, 90, 150, 300, 450, 500, 1000\r\n"
        L"FocusCarHighQualitySwitchDistance: 90\r\n"
        L"StandardCapacityPerLOD: 5, 5, 5, 5, 1000, 1000, 1000\r\n"
        L"BusyCapacityPerLOD: 5, 5, 5, 5, 6, 1000, 1000\r\n"
        L"BusyCapacityThreshold: 25",
        SS_LEFT,
        28,
        650,
        684,
        82,
        0,
        WS_EX_CLIENTEDGE
    );
    state.vehicle_lod_controls = new_child_controls(
        window,
        vehicle_lod_existing
    );
    state.vehicle_lod_collapse = add_control(
        window,
        L"BUTTON",
        L"Hide",
        BS_PUSHBUTTON,
        94,
        489,
        44,
        18,
        vehicle_lod_collapse_id
    );

    state.camera_group = add_control(
        window,
        L"BUTTON",
        L"View & camera — position: Shift+Alt+WASD/QE",
        BS_GROUPBOX,
        16,
        488,
        718,
        230
    );
    const auto camera_existing = child_controls(window);
    state.camera_view_heading = add_control(
        window, L"STATIC", L"View & scale", 0U, 28, 508, 330, 18
    );
    state.camera_position_heading = add_control(
        window, L"STATIC", L"Stereo", 0U, 382, 508, 330, 18
    );
    state.seat_position_heading = add_control(
        window, L"STATIC", L"Seat position", 0U, 382, 564, 330, 18
    );
    state.fov = add_slider_row(window, L"FOV", 28, 530, 330, fov_id, -500, 200, 0.1F, 1, true, L" deg");
    state.world_scale = add_slider_row(window, L"VR scale", 28, 558, 330, world_scale_id, 50, 200, 0.01F, 2);
    state.pitch = add_slider_row(window, L"Pitch", 28, 586, 330, pitch_id, -300, 300, 0.1F, 1, true, L" deg");
    state.chase_fov = add_slider_row(
        window,
        L"Chase Cam FOV",
        28,
        614,
        330,
        chase_fov_id,
        0,
        500,
        0.1F,
        1,
        true,
        L" deg"
    );
    state.afr_ipd = add_slider_row(window, L"IPD offset", 382, 530, 330, afr_ipd_id, -750, 750, 0.001F, 3, true);
    state.seat_x = add_slider_row(window, L"Position X", 382, 586, 330, seat_x_id, -200, 200, 0.001F, 3, true);
    state.seat_y = add_slider_row(window, L"Position Y", 382, 614, 330, seat_y_id, -200, 200, 0.001F, 3, true);
    state.seat_z = add_slider_row(window, L"Position Z", 382, 642, 330, seat_z_id, -500, 500, 0.001F, 3, true);
    state.reset_camera_button = add_control(
        window,
        L"BUTTON",
        L"Reset Camera Settings",
        BS_PUSHBUTTON,
        28,
        736,
        170,
        28,
        reset_camera_button_id
    );
    state.camera_controls = new_child_controls(window, camera_existing);
    state.camera_collapse = add_control(
        window,
        L"BUTTON",
        L"Hide",
        BS_PUSHBUTTON,
        284,
        489,
        44,
        18,
        camera_collapse_id
    );
    state.flat_screen_group = add_control(
        window,
        L"BUTTON",
        L"Flat screen settings",
        BS_GROUPBOX,
        16,
        698,
        718,
        92
    );
    const auto flat_screen_existing = child_controls(window);
    state.menu_scale = add_slider_row(
        window, L"Size", 28, 722, 684, menu_scale_id,
        10, 200, 0.01F, 2, false, L"x"
    );
    state.menu_distance = add_slider_row(
        window, L"Distance", 28, 750, 684, menu_distance_id,
        10, 100, 0.1F, 1, false, L" m"
    );
    state.flat_screen_controls = new_child_controls(
        window,
        flat_screen_existing
    );
    state.flat_screen_collapse = add_control(
        window,
        L"BUTTON",
        L"Show",
        BS_PUSHBUTTON,
        132,
        699,
        44,
        18,
        flat_screen_collapse_id
    );
    state.color_tuning_button = add_control(
        window,
        L"BUTTON",
        L"Color Grading",
        BS_PUSHBUTTON,
        28,
        700,
        140,
        32,
        color_tuning_button_id
    );
    state.performance_diagnostics = add_control(
        window, L"BUTTON", L"Performance diagnostics (restart game + VR)",
        BS_AUTOCHECKBOX, 178, 700, 374, 32, performance_diagnostics_id
    );
    state.disable_warnings = add_control(
        window, L"BUTTON", L"Disable Warnings",
        BS_AUTOCHECKBOX, 560, 700, 162, 32, disable_warnings_id
    );
    state.status_group = add_control(
        window, L"BUTTON", L"Runtime status", BS_GROUPBOX,
        16, 742, 718, 190
    );
    state.status_label = add_control(
        window, L"EDIT", L"", ES_MULTILINE | ES_READONLY |
            ES_AUTOVSCROLL | WS_VSCROLL | WS_TABSTOP,
        28, 764, 694, 156,
        status_label_id, WS_EX_CLIENTEDGE
    );
    populate_settings_controls(state);
}

LRESULT CALLBACK window_procedure(
    const HWND window,
    const UINT message,
    const WPARAM word_parameter,
    const LPARAM long_parameter
) {
    auto* state = reinterpret_cast<LauncherState*>(
        GetWindowLongPtrW(window, GWLP_USERDATA)
    );
    try {
        switch (message) {
        case WM_CREATE: {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(long_parameter);
            state = static_cast<LauncherState*>(create->lpCreateParams);
            state->window = window;
            SetWindowLongPtrW(
                window,
                GWLP_USERDATA,
                reinterpret_cast<LONG_PTR>(state)
            );
            create_controls(window, *state);
            state->dlss_nr_hotkey_registered = RegisterHotKey(
                window,
                toggle_dlss_nr_hotkey_id,
                MOD_ALT | MOD_SHIFT | MOD_NOREPEAT,
                '5'
            ) != FALSE;
            if (!state->dlss_nr_hotkey_registered) {
                throw std::runtime_error(
                    "unable to register Alt+Shift+5 for DLSS-NR; another "
                    "application may already be using it"
                );
            }
            clear_fixed_fh6_time(*state);
            start_render_resolution_probe(*state);
            SetTimer(window, status_timer_id, status_timer_ms, nullptr);
            update_status(*state);
            return 0;
        }
        case WM_COPYDATA:
            if (state != nullptr) {
                const auto* data = reinterpret_cast<const COPYDATASTRUCT*>(long_parameter);
                if (!data || data->dwData != 0x43525331U || !data->lpData ||
                    data->cbData < sizeof(wchar_t) || data->cbData > 65536U ||
                    data->cbData % sizeof(wchar_t) != 0U) return 0;
                const auto* text = static_cast<const wchar_t*>(data->lpData);
                const auto count = data->cbData / sizeof(wchar_t);
                if (text[count - 1U] != L'\0') return 0;
                const std::wstring_view setting{text, count - 1U};
                const auto split = setting.find(L'=');
                if (split == std::wstring_view::npos || split == 0U) return 0;
                const auto key = setting.substr(0U, split);
                try {
                    xrfb::set_runtime_settings_text(state->settings, setting);
                    populate_settings_controls(*state);
                    const auto reset_nr = key == L"dlssNrPreset" || key == L"dlssNrWorkingScale" ||
                        key == L"dlssNrFoveationWidth" || key == L"dlssNrFoveationHeight" ||
                        key == L"dlssNrRoundness" || key == L"dlssNrTransitionWidth";
                    if (reset_nr) reset_dlss_nr_feature(*state);
                    else publish_settings(*state);
                    update_status(*state);
                    return 1;
                } catch (const std::exception& error) {
                    show_error(window, error);
                }
            }
            return 0;
        case wpf_bridge_reload:
            if (state != nullptr) {
                // WPF only modifies the on-disk INI atomically. Let the native
                // loader sanitize values and reuse the existing ABI publisher.
                state->settings = xrfb::load_runtime_settings(state->settings_path);
                populate_settings_controls(*state);
                {
                    xrfb::ControlWriteGuard update{state->control.control()};
                    xrfb::publish_runtime_settings(state->control.control(),
                        state->settings, ++state->settings_generation);
                }
                update_status(*state);
                return 1;
            }
            return 0;
        case wpf_bridge_action:
            if (state == nullptr) return 0;
            switch (word_parameter) {
            case 2: start_vr(window, *state); update_status(*state); return 1;
            case 3: stop_vr(*state); update_status(*state); return 1;
            case 4: request_control_flag(*state, xrfb::ControlFlags::recenter_requested); return 1;
            case 5: start_render_resolution_probe(*state, true); return 1;
            case 6: uninstall_proxy(window, *state); update_status(*state); return 1;
            case 7: reset_camera_settings(*state); return 1;
            case 8: reset_all_settings(*state); return 1;
            case 16: reset_color_tuning(*state); return 1;
            case 14: return reinterpret_cast<LRESULT>(state->status_label);
            case 18: return reinterpret_cast<LRESULT>(state->render_resolution_scale.value);
            case 19: return reinterpret_cast<LRESULT>(state->render_resolution_probe_button);
            case 22: {
                // One consistent snapshot for the WPF address-details popout.
                xrfb::ControlBlockV1 snapshot{};
                if (!xrfb::try_read_control_snapshot(state->control.control(), snapshot) ||
                    snapshot.abi_minor < 65U) return 0;
                const auto now = GetTickCount64();
                const bool fresh = snapshot.fh6_history_status_tick_ms &&
                    now >= snapshot.fh6_history_status_tick_ms &&
                    now - snapshot.fh6_history_status_tick_ms <= 10000ULL;
                const std::uint64_t report = (snapshot.fh6_history_found_locations & 0xFFFFFULL) |
                    ((snapshot.fh6_history_checked_locations & 0xFFFFFULL) << 20U) |
                    ((snapshot.fh6_history_missing_groups & 7ULL) << 40U) |
                    ((snapshot.fh6_profile_discovery_state & 15ULL) << 43U) |
                    (static_cast<std::uint64_t>(fresh) << 47U) |
                    ((snapshot.fh6_history_missing_groups & 8ULL) << 45U) |
                    (static_cast<std::uint64_t>((snapshot.fh6_history_missing_groups >>
                        xrfb::fh6_shadow_report_shift) & xrfb::fh6_shadow_report_mask) << 49U);
                return static_cast<LRESULT>(report);
            }
            case 21: {
                const auto frontend = reinterpret_cast<HWND>(long_parameter);
                if (!IsWindow(frontend) || GetAncestor(frontend, GA_ROOT) != frontend) return 0;
                SetLastError(ERROR_SUCCESS);
                if (SetWindowLongPtrW(window, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(frontend)) == 0 &&
                    GetLastError() != ERROR_SUCCESS) return 0;
                return 1;
            }
            case 20: return state->render_resolution_probe_process != nullptr ? 1 :
                (state->render_resolution_probe_failed ? 2 : 0);
            case 15: return (IsWindowEnabled(state->start_button) ? 1 : 0) |
                (IsWindowEnabled(state->stop_button) ? 2 : 0);
            case 9:
                // Initial INI missing on a clean installation: persist the
                // native defaults for the new UI to discover all settings.
                xrfb::save_runtime_settings(state->settings_path, state->settings);
                return 1;
            default: return 0;
            }
        case WM_TIMER:
            if (state != nullptr && word_parameter == status_timer_id) {
                poll_render_resolution_probe(*state);
                const auto now = GetTickCount64();
                if (state->settings.performance_diagnostics ||
                    now - state->last_quiet_status_tick >= 2000U) {
                    state->last_quiet_status_tick = now;
                    update_status(*state);
                }
                update_weather_session_health(*state);
                return 0;
            }
            break;
        case WM_MOUSEACTIVATE:
            if (state != nullptr && state->no_activate_tuning) {
                return mouse_target_needs_keyboard_focus(window)
                    ? MA_ACTIVATE
                    : MA_NOACTIVATE;
            }
            break;
        case WM_HOTKEY:
            if (state != nullptr &&
                word_parameter == toggle_dlss_nr_hotkey_id) {
                const auto enabled = SendMessageW(
                    state->dlss_neural_rendering,
                    BM_GETCHECK,
                    0,
                    0
                ) != BST_CHECKED;
                SendMessageW(
                    state->dlss_neural_rendering,
                    BM_SETCHECK,
                    enabled ? BST_CHECKED : BST_UNCHECKED,
                    0
                );
                publish_settings(*state);
                update_status(*state);
                return 0;
            }
            break;
        case WM_HSCROLL:
            if (state != nullptr && is_live_slider(
                    *state,
                    reinterpret_cast<HWND>(long_parameter)
                )) {
                update_slider_readouts(*state);
                const auto control = reinterpret_cast<HWND>(long_parameter);
                const auto tracking = LOWORD(word_parameter) == TB_THUMBTRACK;
                const auto vrs_ring = control == state->vrs_center_width.track ||
                    control == state->vrs_middle_offset.track ||
                    control == state->vrs_center_height.track || control == state->vrs_roundness.track;
                const auto output_geometry = control == state->output_focus_width.track ||
                    control == state->output_focus_height.track || control == state->output_peripheral_scale.track;
                const auto fg_geometry=control==state->dlss_fg_center_width.track || control==state->dlss_fg_center_height.track;
                const auto nr_geometry =
                    control == state->dlss_nr_working_scale.track ||
                    control == state->dlss_nr_foveation_width.track ||
                    control == state->dlss_nr_foveation_height.track ||
                    control == state->dlss_nr_roundness.track ||
                    control == state->dlss_nr_transition_width.track;
                // VRS resources and NR feature history are expensive to rebuild.
                // Preview while dragging and apply geometry when the thumb is
                // released so tuning does not create a stall on every tick.
                if (nr_geometry) {
                    if (!tracking) {
                        reset_dlss_nr_feature(*state);
                    }
                } else if (!tracking || !(vrs_ring || fg_geometry || output_geometry)) {
                    publish_settings(*state, !tracking);
                }
                return 0;
            }
            break;
        case WM_COMMAND:
            if (state == nullptr) {
                break;
            }
            switch (LOWORD(word_parameter)) {
            case dlss_sr_match_foveated_id:
                if (HIWORD(word_parameter) == BN_CLICKED && !state->updating_controls) {
                    if (SendMessageW(state->dlss_sr_match_foveated, BM_GETCHECK, 0, 0) != BST_CHECKED) {
                        SendMessageW(state->dlss_sr_width.track, TBM_SETRANGEMIN, TRUE, 20);
                        SendMessageW(state->dlss_sr_height.track, TBM_SETRANGEMIN, TRUE, 20);
                        set_slider_value(state->dlss_sr_width, state->settings.dlss_sr_upscale_width);
                        set_slider_value(state->dlss_sr_height, state->settings.dlss_sr_upscale_height);
                        set_slider_value(state->vrs_roundness, state->settings.vrs_roundness);
                    }
                    publish_settings(*state);
                    layout_launcher(*state);
                }
                return 0;
            case uninstall_button_id:
                uninstall_proxy(window, *state);
                update_status(*state);
                return 0;
            case start_button_id:
                start_vr(window, *state);
                update_status(*state);
                return 0;
            case render_resolution_probe_id:
                start_render_resolution_probe(*state);
                return 0;
            case stop_button_id:
                stop_vr(*state);
                update_status(*state);
                return 0;
            case recenter_button_id:
                request_control_flag(*state, xrfb::ControlFlags::recenter_requested);
                return 0;
            case color_tuning_button_id:
                open_color_tuning_window(*state);
                return 0;
            case afw_tuning_button_id:
                open_afw_tuning_window(*state);
                return 0;
            case weather_tuning_button_id:
                open_weather_tuning_window(*state);
                return 0;
            case rendering_collapse_id:
                state->rendering_expanded = !state->rendering_expanded;
                layout_launcher(*state);
                return 0;
            case foveated_collapse_id:
                state->foveated_expanded = !state->foveated_expanded;
                layout_launcher(*state);
                return 0;
            case vehicle_lod_collapse_id:
                state->vehicle_lod_expanded = !state->vehicle_lod_expanded;
                layout_launcher(*state);
                return 0;
            case camera_collapse_id:
                state->camera_expanded = !state->camera_expanded;
                layout_launcher(*state);
                return 0;
            case flat_screen_collapse_id:
                state->flat_screen_expanded = !state->flat_screen_expanded;
                layout_launcher(*state);
                return 0;
            case dlss_fg_collapse_id:
                state->dlss_fg_expanded = !state->dlss_fg_expanded;
                layout_launcher(*state);
                return 0;
            case output_collapse_id:
                state->output_expanded = !state->output_expanded;
                layout_launcher(*state);
                return 0;
            case dlss_sr_collapse_id:
                state->dlss_sr_expanded = !state->dlss_sr_expanded;
                layout_launcher(*state);
                return 0;
            case dlss_nr_collapse_id:
                state->dlss_nr_expanded = !state->dlss_nr_expanded;
                layout_launcher(*state);
                return 0;
            case reset_camera_button_id:
                reset_camera_settings(*state);
                return 0;
            case reset_all_button_id: {
                const auto confirmation = launcher_message_box(
                    state->window,
                    L"Reset all settings to their defaults?\n\n"
                    L"The FH6 executable path will be kept.",
                    L"Reset All Settings",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2
                );
                if (confirmation != IDYES) {
                    return 0;
                }
                reset_all_settings(*state);
                start_render_resolution_probe(*state);
                return 0;
            }
            case open_logs_button_id:
                std::filesystem::create_directories(state->log_directory);
                if (reinterpret_cast<INT_PTR>(ShellExecuteW(
                        window,
                        L"open",
                        state->log_directory.c_str(),
                        nullptr,
                        nullptr,
                        SW_SHOWNORMAL
                    )) <= 32) {
                    throw std::runtime_error("unable to open the log folder");
                }
                return 0;
            case performance_diagnostics_id:
                if (HIWORD(word_parameter) == BN_CLICKED && !state->updating_controls) {
                    // Persist without changing any running process's diagnostics.
                    state->settings.performance_diagnostics = SendMessageW(
                        state->performance_diagnostics, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    xrfb::save_runtime_settings(state->settings_path, state->settings);
                    update_fg_controls(*state);
                    layout_launcher(*state);
                    update_status(*state);
                }
                return 0;
            default:
                if (is_live_setting_control(LOWORD(word_parameter)) &&
                    (HIWORD(word_parameter) == EN_CHANGE ||
                     HIWORD(word_parameter) == BN_CLICKED ||
                     HIWORD(word_parameter) == CBN_SELCHANGE)) {
                    publish_settings(*state);
                    if (LOWORD(word_parameter) == exact_width_id ||
                        LOWORD(word_parameter) == exact_height_id) {
                        update_render_resolution_readout(*state);
                        start_render_resolution_probe(*state);
                    }
                    if ((LOWORD(word_parameter) == vrs_mode_id || LOWORD(word_parameter) == mode_id) &&
                        HIWORD(word_parameter) == CBN_SELCHANGE) {
                        layout_launcher(*state);
                    }
                    if (LOWORD(word_parameter) == car_lod_enabled_id) {
                        set_vehicle_lod_tuning_enabled(*state);
                    }
                    if (LOWORD(word_parameter) == dlss_nr_preset_id &&
                        HIWORD(word_parameter) == CBN_SELCHANGE) {
                        reset_dlss_nr_feature(*state);
                    }
                }
                break;
            }
            break;
        case WM_DESTROY:
            if (state != nullptr) {
                KillTimer(window, status_timer_id);
                if (state->dlss_nr_hotkey_registered) {
                    UnregisterHotKey(window, toggle_dlss_nr_hotkey_id);
                    state->dlss_nr_hotkey_registered = false;
                }
                clear_fixed_fh6_time(*state);
                std::wstring weather_status;
                (void)state->weather_session.restore_all(weather_status);
                if (state->color_tuning_window != nullptr) {
                    DestroyWindow(state->color_tuning_window);
                }
                if (state->afw_tuning_window) DestroyWindow(state->afw_tuning_window);
                if (state->weather_tuning_window != nullptr) {
                    DestroyWindow(state->weather_tuning_window);
                }
                stop_vr(*state);
            }
            PostQuitMessage(0);
            return 0;
        default:
            break;
        }
    } catch (const std::exception& error) {
        show_error(window, error);
    }
    return DefWindowProcW(window, message, word_parameter, long_parameter);
}

}  // namespace

// Runs on the managed launcher's dedicated controller thread. This DLL has no
// standalone UI or executable entry point.
extern "C" __declspec(dllexport) int WINAPI RunController() {
    const auto instance = GetModuleHandleW(nullptr);
    try {
        INITCOMMONCONTROLSEX common_controls{
            .dwSize = sizeof(INITCOMMONCONTROLSEX),
            .dwICC = ICC_BAR_CLASSES,
        };
        if (InitCommonControlsEx(&common_controls) == FALSE) {
            throw std::runtime_error("InitCommonControlsEx failed");
        }
        LauncherState state{executable_directory()};
        WNDCLASSW window_class{};
        window_class.lpfnWndProc = window_procedure;
        window_class.hInstance = instance;
        window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        window_class.hbrBackground = reinterpret_cast<HBRUSH>(
            COLOR_WINDOW + 1
        );
        window_class.lpszClassName = window_class_name;
        if (RegisterClassW(&window_class) == 0U) {
            throw std::runtime_error("RegisterClassW failed");
        }
        auto color_tuning_class = window_class;
        color_tuning_class.lpfnWndProc = color_tuning_window_procedure;
        color_tuning_class.lpszClassName = color_tuning_window_class_name;
        if (RegisterClassW(&color_tuning_class) == 0U) {
            throw std::runtime_error("RegisterClassW(color tuning) failed");
        }
        auto afw_tuning_class = window_class;
        afw_tuning_class.lpfnWndProc = afw_tuning_window_procedure;
        afw_tuning_class.lpszClassName = L"CheekyRender.AFW.Options";
        if (RegisterClassW(&afw_tuning_class) == 0U) throw std::runtime_error("RegisterClassW(AFW options) failed");
        auto weather_tuning_class = window_class;
        weather_tuning_class.lpfnWndProc = weather_tuning_window_procedure;
        weather_tuning_class.lpszClassName = weather_tuning_window_class_name;
        if (RegisterClassW(&weather_tuning_class) == 0U) {
            throw std::runtime_error("RegisterClassW(weather tuning) failed");
        }
        const auto window = CreateWindowExW(
            0,
            window_class_name,
            L"CheekyRender FH6 VR",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
            CW_USEDEFAULT,
            CW_USEDEFAULT,
            760,
            954,
            nullptr,
            nullptr,
            instance,
            &state
        );
        if (window == nullptr) {
            throw std::runtime_error("CreateWindowExW failed");
        }
        // Hidden Win32 controls adapt the existing settings/lifecycle handlers.
        // Only CheekyRender.exe (WPF) owns a visible launcher window.
        UpdateWindow(window);
        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        return static_cast<int>(message.wParam);
    } catch (const std::exception& error) {
        launcher_message_box(
            nullptr,
            widen_message(error.what()).c_str(),
            L"CheekyRender launcher error",
            MB_OK | MB_ICONERROR
        );
        return 1;
    }
}

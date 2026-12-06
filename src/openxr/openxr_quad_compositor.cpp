#include "openxr_quad_compositor.hpp"
#include "xrfb_quad_shader.hpp"
#include "flash_capture.hpp"

#include "xrfb/hud_layer_protocol.hpp"
#include "xrfb/display_age_live_status.hpp"
#include "xrfb/camera_transform.hpp"
#include "xrfb/color_grading.hpp"
#include "xrfb/fh6_user_config.hpp"
#include "xrfb/reprojection.hpp"
#include "xrfb/resolution.hpp"
#include "xrfb/runtime_settings.hpp"
#include "xrfb/shared_control_region.hpp"

#include <Windows.h>
#include <avrt.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include "profile_instruction_overlay.hpp"
#include "vr_mod_menu.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace xrfb::openxr_host {

namespace {

using Microsoft::WRL::ComPtr;

struct FgPublishedPair {
    std::uint64_t pair{}, published_qpc{};
};

[[nodiscard]] FgPublishedPair latest_published_fg_pair(
    const FrameTransportBlockV1& frame) noexcept {
    if (frame.state != static_cast<std::uint32_t>(FrameTransportState::ready) ||
        frame.slot_count > frame_transport_slot_capacity) return {};
    FgPublishedPair best{};
    std::uint64_t last_frame{};
    for (std::uint32_t l = 0; l < frame.slot_count; ++l) {
        if (frame.slot_eyes[l] != static_cast<std::uint32_t>(FrameEye::left) ||
            !(frame.slot_camera_flags[l] & static_cast<std::uint32_t>(FrameCameraFlags::dlss_fg_pair)) ||
            frame.slot_frame_ids[l] == 0U || !frame.slot_pair_ids[l] ||
            !frame.slot_published_qpc[l]) continue;
        for (std::uint32_t r = 0; r < frame.slot_count; ++r) {
            if (frame.slot_eyes[r] != static_cast<std::uint32_t>(FrameEye::right) ||
                !(frame.slot_camera_flags[r] & static_cast<std::uint32_t>(FrameCameraFlags::dlss_fg_pair)) ||
                frame.slot_pair_ids[r] != frame.slot_pair_ids[l] ||
                !frame.slot_published_qpc[r] || !frame.slot_frame_ids[r]) continue;
            const auto frame_id = (std::max)(frame.slot_frame_ids[l], frame.slot_frame_ids[r]);
            if (frame_id > frame.produced_frame_id || frame_id <= last_frame) continue;
            const auto left_render = frame.slot_camera_render_ids[l];
            const auto right_render = frame.slot_camera_render_ids[r];
            const bool gen_l = (frame.slot_camera_flags[l] &
                static_cast<std::uint32_t>(FrameCameraFlags::dlss_fg_generated)) != 0U;
            const bool gen_r = (frame.slot_camera_flags[r] &
                static_cast<std::uint32_t>(FrameCameraFlags::dlss_fg_generated)) != 0U;
            const bool mfg4=(frame.slot_camera_flags[l] &
                static_cast<std::uint32_t>(FrameCameraFlags::dlss_fg_mfg4))!=0U;
            if(!left_render || !right_render || (mfg4 ? left_render != right_render :
                (gen_l != gen_r ? left_render != right_render :
                    ((std::max)(left_render, right_render) -
                     (std::min)(left_render, right_render)) != 1U))) continue;
            last_frame = frame_id;
            best = {frame.slot_pair_ids[l],
                (std::max)(frame.slot_published_qpc[l], frame.slot_published_qpc[r])};
        }
    }
    return best;
}

// The game's fixed HUD, drawn whole on one floating panel.
constexpr std::uint32_t hud_texture_size = 1792U;
constexpr float keyboard_camera_speed_m_per_second = 0.25F;
[[nodiscard]] constexpr DXGI_FORMAT cache_resource_format(
    const DXGI_FORMAT source_format
) noexcept {
    switch (source_format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    default:
        return source_format;
    }
}

[[nodiscard]] constexpr DXGI_FORMAT fixed_sdr_view_format(
    const DXGI_FORMAT source_format
) noexcept {
    switch (source_format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        // DXGI has no sRGB view for the 10-bit format used by FH6 during
        // startup. Sample it as UNORM and decode sRGB in the pixel shader.
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

[[nodiscard]] constexpr bool fixed_sdr_requires_shader_decode(
    const DXGI_FORMAT source_format
) noexcept {
    return source_format == DXGI_FORMAT_R10G10B10A2_UNORM;
}

class FrameThreadScheduling final {
public:
    FrameThreadScheduling() noexcept {
        mmcss_handle_ = AvSetMmThreadCharacteristicsW(
            L"Games",
            &task_index_
        );
        if (mmcss_handle_ == nullptr) {
            std::cout << "frame pacing:  MMCSS registration failed error="
                      << GetLastError() << "\n" << std::flush;
            return;
        }
        if (AvSetMmThreadPriority(mmcss_handle_, AVRT_PRIORITY_HIGH) == FALSE) {
            std::cout << "frame pacing:  MMCSS priority failed error="
                      << GetLastError() << "\n" << std::flush;
            AvRevertMmThreadCharacteristics(mmcss_handle_);
            mmcss_handle_ = nullptr;
            return;
        }
        std::cout << "frame pacing:  MMCSS Games/High active\n"
                  << std::flush;
    }

    ~FrameThreadScheduling() {
        if (mmcss_handle_ != nullptr) {
            AvRevertMmThreadCharacteristics(mmcss_handle_);
        }
    }

    FrameThreadScheduling(const FrameThreadScheduling&) = delete;
    FrameThreadScheduling& operator=(const FrameThreadScheduling&) = delete;

private:
    DWORD task_index_{};
    HANDLE mmcss_handle_{};
};
[[noreturn]] void fail_xr(
    const char* const operation,
    const XrResult result
) {
    throw std::runtime_error(
        std::string{operation} + " failed with XrResult " +
        std::to_string(result)
    );
}

void check_xr(
    const XrResult result,
    const char* const operation
) {
    if (XR_FAILED(result)) {
        fail_xr(operation, result);
    }
}

void check_hr(
    const HRESULT result,
    const char* const operation
) {
    if (FAILED(result)) {
        throw std::runtime_error(
            std::string{operation} + " failed with HRESULT 0x" +
            [&] {
                std::array<char, 16> text{};
                _snprintf_s(
                    text.data(),
                    text.size(),
                    _TRUNCATE,
                    "%08X",
                    static_cast<unsigned>(result)
                );
                return std::string{text.data()};
            }()
        );
    }
}

[[nodiscard]] bool luid_equal(
    const LUID& left,
    const LUID& right
) noexcept {
    return left.HighPart == right.HighPart &&
        left.LowPart == right.LowPart;
}

[[nodiscard]] std::uint32_t elapsed_microseconds(
    const std::chrono::steady_clock::time_point started
) noexcept {
    if (!performance_diagnostics_enabled()) return 0U;
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - started
    ).count();
    return static_cast<std::uint32_t>(std::clamp<std::int64_t>(
        elapsed,
        0,
        UINT32_MAX
    ));
}

[[nodiscard]] LUID transport_luid(
    const FrameTransportBlockV1& frame
) noexcept {
    return LUID{
        frame.adapter_luid_low,
        frame.adapter_luid_high,
    };
}

[[nodiscard]] std::string luid_text(const LUID& luid) {
    std::array<char, 32> text{};
    _snprintf_s(
        text.data(),
        text.size(),
        _TRUNCATE,
        "%08X:%08X",
        static_cast<unsigned>(luid.HighPart),
        static_cast<unsigned>(luid.LowPart)
    );
    return text.data();
}

[[nodiscard]] bool supports_instance_extension(const char* name) {
    std::uint32_t count{};
    check_xr(
        xrEnumerateInstanceExtensionProperties(
            nullptr,
            0,
            &count,
            nullptr
        ),
        "xrEnumerateInstanceExtensionProperties(count)"
    );
    std::vector<XrExtensionProperties> extensions(
        count,
        XrExtensionProperties{XR_TYPE_EXTENSION_PROPERTIES}
    );
    check_xr(
        xrEnumerateInstanceExtensionProperties(
            nullptr,
            count,
            &count,
            extensions.data()
        ),
        "xrEnumerateInstanceExtensionProperties"
    );
    return std::any_of(
        extensions.begin(),
        extensions.end(),
        [name](const XrExtensionProperties& extension) {
            return std::strcmp(
                extension.extensionName,
                name
            ) == 0;
        }
    );
}

[[nodiscard]] XrInstance create_instance(bool* win32_time_enabled = nullptr) {
    if (!supports_instance_extension(XR_KHR_D3D12_ENABLE_EXTENSION_NAME)) {
        throw std::runtime_error(
            "the active OpenXR runtime does not expose "
            "XR_KHR_D3D12_enable"
        );
    }

    // Optional standardized XrTime -> Windows QPC mapping.  Without it,
    // predictedDisplayTime remains raw XrTime and must not be subtracted from QPC.
    const bool win32_supported = supports_instance_extension(
        XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME);
    const char* extensions[] = {
        XR_KHR_D3D12_ENABLE_EXTENSION_NAME,
        XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME,
    };
    if (win32_time_enabled) *win32_time_enabled = win32_supported;
    XrInstanceCreateInfo create_info{
        XR_TYPE_INSTANCE_CREATE_INFO,
    };
    strncpy_s(
        create_info.applicationInfo.applicationName,
        "CheekyRender",
        _TRUNCATE
    );
    create_info.applicationInfo.applicationVersion = 1U;
    strncpy_s(
        create_info.applicationInfo.engineName,
        "CheekyRender",
        _TRUNCATE
    );
    create_info.applicationInfo.engineVersion = 1U;
    create_info.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    create_info.enabledExtensionCount = win32_supported ? 2U : 1U;
    create_info.enabledExtensionNames = extensions;

    XrInstance instance{XR_NULL_HANDLE};
    auto result = xrCreateInstance(&create_info, &instance);
    // An optional timing extension should never prevent the host starting.
    if (XR_FAILED(result) && win32_supported) {
        create_info.enabledExtensionCount = 1U;
        if (win32_time_enabled) *win32_time_enabled = false;
        result = xrCreateInstance(&create_info, &instance);
    }
    check_xr(result, "xrCreateInstance");
    return instance;
}

[[nodiscard]] XrSystemId get_hmd_system(const XrInstance instance) {
    XrSystemGetInfo system_info{XR_TYPE_SYSTEM_GET_INFO};
    system_info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId system{XR_NULL_SYSTEM_ID};
    const auto result = xrGetSystem(instance, &system_info, &system);
    if (result == XR_ERROR_FORM_FACTOR_UNAVAILABLE) {
        throw std::runtime_error(
            "the active OpenXR runtime is available, but no headset is "
            "currently connected and ready"
        );
    }
    check_xr(result, "xrGetSystem(HMD)");
    return system;
}

[[nodiscard]] XrGraphicsRequirementsD3D12KHR get_requirements(
    const XrInstance instance,
    const XrSystemId system
) {
    PFN_xrGetD3D12GraphicsRequirementsKHR get_d3d12_requirements{};
    check_xr(
        xrGetInstanceProcAddr(
            instance,
            "xrGetD3D12GraphicsRequirementsKHR",
            reinterpret_cast<PFN_xrVoidFunction*>(
                &get_d3d12_requirements
            )
        ),
        "xrGetInstanceProcAddr(xrGetD3D12GraphicsRequirementsKHR)"
    );
    if (get_d3d12_requirements == nullptr) {
        throw std::runtime_error(
            "xrGetD3D12GraphicsRequirementsKHR is unavailable"
        );
    }
    XrGraphicsRequirementsD3D12KHR requirements{
        XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR,
    };
    check_xr(
        get_d3d12_requirements(instance, system, &requirements),
        "xrGetD3D12GraphicsRequirementsKHR"
    );
    return requirements;
}

template <typename Interface>
[[nodiscard]] ComPtr<Interface> open_named_d3d12_object(
    ID3D12Device* const device,
    const std::wstring& name
) {
    HANDLE handle{};
    check_hr(
        device->OpenSharedHandleByName(
            name.c_str(),
            GENERIC_ALL,
            &handle
        ),
        "ID3D12Device::OpenSharedHandleByName"
    );
    ComPtr<Interface> object;
    const auto result = device->OpenSharedHandle(
        handle,
        __uuidof(Interface),
        reinterpret_cast<void**>(object.GetAddressOf())
    );
    CloseHandle(handle);
    check_hr(result, "ID3D12Device::OpenSharedHandle");
    return object;
}

struct HostGpuTelemetrySnapshot {
    std::uint32_t copy_microseconds{};
    std::uint32_t projection_microseconds{};
    std::uint32_t hud_microseconds{};
    std::uint32_t render_microseconds{};
    std::uint32_t copy_sample_count{};
    std::uint32_t render_sample_count{};
    std::uint32_t timing_flags{};
    std::uint32_t projection_draw_count{};
    std::uint32_t hud_draw_count{};
    std::uint64_t projection_pixel_shader_invocations{};
    std::uint64_t hud_pixel_shader_invocations{};
    std::uint64_t timestamp_frequency{};
};

struct HostResourceTelemetrySnapshot {
    std::uint32_t projection_swapchain_image_count{};
    std::uint32_t hud_swapchain_image_count{};
    std::uint64_t transport_texture_bytes{};
    std::uint64_t eye_cache_texture_bytes{};
    std::uint64_t projection_swapchain_bytes{};
    std::uint64_t hud_swapchain_bytes{};
    std::uint64_t identified_texture_bytes{};
};

// The game's OS cursor is a hardware overlay, so it is absent from the
// captured backbuffer. Menus draw it from the game window's cursor position.
class GameCursorTracker final {
public:
    [[nodiscard]] std::optional<std::array<float, 2>> query(
        const std::uint32_t producer_pid
    ) noexcept {
        if (producer_pid == 0U) {
            return std::nullopt;
        }
        const auto now = GetTickCount64();
        if (producer_pid != pid_ || now >= next_search_ms_ ||
            (window_ != nullptr && IsWindow(window_) == FALSE)) {
            pid_ = producer_pid;
            window_ = find_window(producer_pid);
            next_search_ms_ = now + 2000U;
        }
        if (window_ == nullptr || IsIconic(window_) != FALSE) {
            return std::nullopt;
        }
        CURSORINFO cursor{sizeof(CURSORINFO)};
        if (GetCursorInfo(&cursor) == FALSE ||
            (cursor.flags & CURSOR_SHOWING) == 0U) {
            return std::nullopt;
        }
        RECT client{};
        POINT origin{};
        if (GetClientRect(window_, &client) == FALSE ||
            ClientToScreen(window_, &origin) == FALSE ||
            client.right <= 0 || client.bottom <= 0) {
            return std::nullopt;
        }
        const auto u = static_cast<float>(cursor.ptScreenPos.x - origin.x) /
            static_cast<float>(client.right);
        const auto v = static_cast<float>(cursor.ptScreenPos.y - origin.y) /
            static_cast<float>(client.bottom);
        if (u < 0.0F || u > 1.0F || v < 0.0F || v > 1.0F) {
            return std::nullopt;
        }
        return std::array<float, 2>{u, v};
    }

private:
    struct Search {
        DWORD pid{};
        HWND best{};
        LONGLONG best_area{};
    };

    static BOOL CALLBACK visit(HWND window, LPARAM parameter) noexcept {
        auto& search = *reinterpret_cast<Search*>(parameter);
        DWORD pid{};
        GetWindowThreadProcessId(window, &pid);
        if (pid != search.pid || IsWindowVisible(window) == FALSE ||
            GetWindow(window, GW_OWNER) != nullptr) {
            return TRUE;
        }
        RECT client{};
        if (GetClientRect(window, &client) == FALSE) {
            return TRUE;
        }
        const auto area = static_cast<LONGLONG>(client.right) * client.bottom;
        if (search.best == nullptr || area > search.best_area) {
            search.best = window;
            search.best_area = area;
        }
        return TRUE;
    }

    [[nodiscard]] static HWND find_window(const std::uint32_t pid) noexcept {
        Search search{pid};
        EnumWindows(&GameCursorTracker::visit, reinterpret_cast<LPARAM>(&search));
        return search.best;
    }

    std::uint32_t pid_{};
    HWND window_{};
    std::uint64_t next_search_ms_{};
};

class D3D12QuadRenderer {
public:
    D3D12QuadRenderer(
        ID3D12Device* const device,
        ID3D12CommandQueue* const queue,
        const DXGI_FORMAT target_format,
        const std::uint32_t target_width,
        const std::uint32_t target_height,
        const std::uint32_t target_array_size,
        const std::vector<XrSwapchainImageD3D12KHR>& images,
        const std::vector<XrSwapchainImageD3D12KHR>& hud_images,
        const bool flash_capture_supported
    )
        : device_(device),
          queue_(queue),
          target_width_(target_width),
          target_height_(target_height),
          target_array_size_(target_array_size),
          images_(images),
          hud_images_(hud_images) {
        create_command_objects();
        create_gpu_telemetry_resources();
        create_target_views(target_format);
        refresh_resource_telemetry();
        create_pipeline(target_format);
        target_format_ = target_format;
        if (performance_diagnostics_enabled() && flash_capture_supported && !FlashCapture::requested_directory().empty()) {
            try {
                flash_capture_ = std::make_unique<FlashCapture>(device_.Get(),
                    completion_fence_.Get(), queue_.Get());
            } catch (const std::exception& error) {
                std::cout << "Flash capture unavailable: " << error.what() << '\n' << std::flush;
            }
        }
    }

    ~D3D12QuadRenderer() {
        wait_gpu_noexcept();
        if (flash_capture_) {
            flash_capture_->drain();
            flash_capture_.reset();
        }
        if (trace_owner_) for (auto& context : command_contexts_)
            trace_owner_->retire_gpu_timing(context.transport_trace);
        if (timestamp_readback_ != nullptr && timestamp_results_ != nullptr) {
            timestamp_readback_->Unmap(0U, nullptr);
        }
        if (pipeline_statistics_readback_ != nullptr &&
            pipeline_statistics_results_ != nullptr) {
            pipeline_statistics_readback_->Unmap(0U, nullptr);
        }
        if (completion_event_ != nullptr) {
            CloseHandle(completion_event_);
        }
    }

    void update_frame(
        const FrameTransportBlockV1& frame,
        FrameTransportReader& transport,
        const bool frame_buffering,
        const std::uint64_t snapshot_qpc
    ) {
        trace_owner_ = &transport;
        acknowledge_completed_transport(transport);
        if (frame.state != static_cast<std::uint32_t>(
                FrameTransportState::ready
            ) ||
            frame.produced_frame_id == 0U ||
            frame.latest_slot >= frame.slot_count) {
            return;
        }
        if (frame.resource_generation != generation_ ||
            frame.width != source_width_ ||
            frame.height != source_height_ ||
            frame.format != source_format_ ||
            frame.slot_count != source_slot_count_ ||
            frame.color_space != source_color_space_) {
            configure_source(frame);
        }
        const auto producer_done = producer_fence_->GetCompletedValue();
        const auto producer_observed_qpc = transport_qpc();
        for (std::uint32_t slot{}; slot < frame.slot_count; ++slot) {
            if (frame.slot_eyes[slot] != static_cast<std::uint32_t>(FrameEye::mono) &&
                frame.slot_frame_ids[slot] != processed_slot_frame_ids_[slot])
                transport_traces_[slot] = transport.trace_frame(frame, slot, snapshot_qpc, producer_done, producer_observed_qpc);
        }
        auto newest_processed = last_frame_id_;
        const auto latest_slot = frame.latest_slot;
        const auto latest_is_mono = static_cast<FrameEye>(
            frame.slot_eyes[latest_slot]
        ) == FrameEye::mono;
        if (latest_is_mono) {
            const auto latest_frame_id = frame.slot_frame_ids[latest_slot];
            if (latest_frame_id != 0U &&
                latest_frame_id != processed_slot_frame_ids_[latest_slot]) {
                select_direct_mono_slot(frame, latest_slot, transport);
                processed_slot_frame_ids_[latest_slot] = latest_frame_id;
                newest_processed = std::max(
                    newest_processed,
                    latest_frame_id
                );
            }
        } else {
            const auto paired_mode = afw_mode_ || dlss_fg_mode_ ||
                stereo_cadence_ != Cadence::half_interpolated;
            const auto newest_pair = paired_mode ? newest_complete_transport_pair(frame)
                : std::optional<std::array<std::uint32_t, 2>>{};
            if (paired_mode && !newest_pair) return;
            if (newest_pair) {
                const auto first_selected = (std::min)(
                    frame.slot_frame_ids[(*newest_pair)[0]],
                    frame.slot_frame_ids[(*newest_pair)[1]]);
                std::uint32_t skipped{};
                for (std::uint32_t slot{}; slot < frame.slot_count; ++slot) {
                    const auto id = frame.slot_frame_ids[slot];
                    if (id && id < first_selected && id != processed_slot_frame_ids_[slot]) {
                        transport.trace_discard(transport_traces_[slot], completion_fence_.Get(), source_release_fence_, true);
                        processed_slot_frame_ids_[slot] = id;
                        newest_processed = (std::max)(newest_processed, id);
                        ++skipped;
                    }
                }
                // This prefix never includes a selected source. It is released
                // only after prior uses of shared sources (copies/mono draws)
                // retire. Rendering private caches need not delay this release.
                // The selected pair is already producer-GPU complete.
                if (first_selected > 1U) defer_transport_acknowledgement(
                    transport, first_selected - 1U, source_release_fence_);
                const auto selected_pair_id = frame.slot_pair_ids[(*newest_pair)[0]];
                for (std::size_t eye{}; eye < staged_eye_valid_.size(); ++eye) {
                    if (pending_pair_ids_[eye] != selected_pair_id) staged_eye_valid_[eye] = false;
                }
                if (skipped) {
                    obsolete_transport_frames_ += skipped;
                    const auto now = GetTickCount64();
                    if (++transport_catchups_ <= 8U || now - last_transport_catchup_log_ >= 1000U) {
                        last_transport_catchup_log_ = now;
                        std::cout << "AFR transport catch-up pair=" << selected_pair_id
                            << " firstFrame=" << first_selected << " skippedFrames=" << skipped
                            << " totalSkippedFrames=" << obsolete_transport_frames_
                            << " priorUseFence=" << source_release_fence_ << '\n' << std::flush;
                    }
                }
            }
            // A stereo pair is copied into private active/pending textures so
            // each eye can outlive its producer slot independently. Any mono
            // slot previously sampled directly is released only after these
            // ordered copies finish below.
            active_direct_mono_ = false;
            std::array<std::uint32_t, frame_transport_slot_capacity> slots{};
            for (std::uint32_t slot{}; slot < slots.size(); ++slot) {
                slots[slot] = slot;
            }
            std::sort(
                slots.begin(),
                slots.begin() + frame.slot_count,
                [&](const std::uint32_t left, const std::uint32_t right) {
                    return frame.slot_frame_ids[left] <
                        frame.slot_frame_ids[right];
                }
            );
            const auto buffered_revision = active_pair_id_;
            for (std::uint32_t index{}; index < frame.slot_count; ++index) {
                const auto slot = slots[index];
                if (newest_pair && slot != (*newest_pair)[0] && slot != (*newest_pair)[1]) continue;
                const auto slot_frame_id = frame.slot_frame_ids[slot];
                if (slot_frame_id == 0U ||
                    slot_frame_id == processed_slot_frame_ids_[slot]) {
                    continue;
                }
                const auto slot_eye = static_cast<FrameEye>(
                    frame.slot_eyes[slot]
                );
                if (slot_eye != FrameEye::left &&
                    slot_eye != FrameEye::right) {
                    // Old mono slots can coexist with the first stereo pair
                    // during a live mode transition. They were never copied
                    // and no longer need to enter the AFR cache.
                    processed_slot_frame_ids_[slot] = slot_frame_id;
                    continue;
                }
                if (!copy_stereo_transport_slot(frame, slot))
                    transport.trace_discard(transport_traces_[slot], completion_fence_.Get(), completion_value_, false);
                // Each copied source can be released at its own fence. Do not
                // hold it behind a newer copy's completion target.
                defer_transport_acknowledgement(transport, slot_frame_id, completion_value_);
                acknowledge_completed_transport(transport);
                processed_slot_frame_ids_[slot] = slot_frame_id;
                newest_processed = std::max(newest_processed, slot_frame_id);
                // Promote at most the selected newest complete pair this cycle.
                // Half AFR retains its existing single-eye update policy.
                if ((paired_mode || frame_buffering) && active_pair_id_ != buffered_revision) {
                    break;
                }
            }
        }
        if (newest_processed != last_frame_id_) {
            last_frame_id_ = newest_processed;
            if (!latest_is_mono) {
                active_direct_frame_id_ = 0U;
                active_direct_last_use_completion_ = 0U;
            }
            acknowledge_completed_transport(transport);
        }
    }

    void retire_source_generation(const FrameTransportBlockV1& frame,
                                  FrameTransportReader& transport) {
        wait_gpu();
        acknowledge_completed_transport(transport);
        release_eye_cache_resources();
        for (auto& source : source_textures_) source.Reset();
        producer_fence_.Reset();
        active_direct_mono_ = false;
        active_direct_frame_id_ = 0U;
        pending_acknowledgement_count_ = 0U;
        cache_has_frame_ = active_stereo_pair_ = false;
        generation_ = 0U;
        source_slot_count_ = 0U;
        refresh_resource_telemetry();
        // All old host work and references have retired. No new opens may use
        // this generation after the producer receives this acknowledgement.
        transport.retire_generation(frame.resource_generation);
    }

    [[nodiscard]] std::uint32_t transport_slot_count() const noexcept {
        return source_slot_count_;
    }

    [[nodiscard]] const FoveatedOutputLayout& output_layout() const noexcept {
        return output_layout_;
    }

    void acknowledge_completed_transport(
        FrameTransportReader& transport
    ) noexcept {
        if (pending_acknowledgement_count_ == 0U) {
            return;
        }
        const auto completed = completion_fence_
            ? completion_fence_->GetCompletedValue() : 0U;
        // UINT64_MAX indicates device removal, not successful completion.
        if (completed == UINT64_MAX) {
            return;
        }
        std::size_t ready{};
        while (ready < pending_acknowledgement_count_) {
            const auto& pending = pending_acknowledgements_[ready];
            if (pending.completion > completed) {
                break;
            }
            ++ready;
        }
        if (ready == 0U) {
            return;
        }
        const auto released = pending_acknowledgements_[ready - 1U];
        transport.acknowledge(released.frame_id);
        for (std::size_t i = ready; i < pending_acknowledgement_count_; ++i) {
            pending_acknowledgements_[i - ready] = pending_acknowledgements_[i];
        }
        pending_acknowledgement_count_ -= ready;
    }

    [[nodiscard]] bool has_frame() const noexcept {
        return cache_has_frame_;
    }

    [[nodiscard]] bool has_stereo_pair() const noexcept {
        return cache_has_frame_ && active_stereo_pair_;
    }

    [[nodiscard]] std::uint64_t active_pair_id() const noexcept {
        return active_pair_id_;
    }

    [[nodiscard]] std::uint64_t active_transport_pair_id() const noexcept {
        return active_transport_pair_id_;
    }

    [[nodiscard]] std::uint64_t active_pair_published_qpc() const noexcept {
        if (!cache_has_frame_ || active_pair_id_ == 0U) return 0U;
        // A stereo pair is ready only once BOTH eyes have been published.
        // For FG they're published together; ordinary AFR may differ.
        return (std::max)(active_eye_published_qpc_[0], active_eye_published_qpc_[1]);
    }

    [[nodiscard]] std::uint64_t active_pair_promotion_qpc() const noexcept {
        return cache_has_frame_ ? active_pair_promotion_qpc_ : 0U;
    }

    [[nodiscard]] std::uint64_t active_eye_frame_id(
        const std::size_t eye
    ) const noexcept {
        return eye < active_eye_frame_ids_.size()
            ? active_eye_frame_ids_[eye]
            : 0U;
    }

    [[nodiscard]] std::uint64_t active_eye_camera_refresh_qpc(
        const std::size_t eye) const noexcept {
        return eye < active_eye_camera_refresh_qpc_.size()
            ? active_eye_camera_refresh_qpc_[eye] : 0U;
    }
    [[nodiscard]] ID3D12Fence* projection_completion_fence() const noexcept {
        return completion_fence_.Get();
    }
    [[nodiscard]] std::uint64_t projection_completion_value() const noexcept {
        return completion_value_;
    }
    [[nodiscard]] std::uint64_t active_eye_capture_qpc(
        const std::size_t eye
    ) const noexcept {
        return eye < active_eye_capture_qpc_.size()
            ? active_eye_capture_qpc_[eye]
            : 0U;
    }

    [[nodiscard]] float source_aspect() const noexcept {
        return source_height_ == 0U
            ? 16.0F / 9.0F
            : static_cast<float>(source_width_) /
                static_cast<float>(source_height_);
    }

    // Follows the proxy's separate HUD image. False while there is none to show.
    [[nodiscard]] bool update_hud_layer(const std::uint32_t producer_pid, const std::uint32_t swapchain_id) {
        hud_slot_.reset();
        if (producer_pid == 0U) return false;
        if (producer_pid != hud_producer_pid_ || swapchain_id != hud_swapchain_id_) {
            hud_block_.reset();
            hud_producer_pid_ = producer_pid;
            hud_swapchain_id_ = swapchain_id;
            hud_generation_ = 0U;
            hud_next_open_ms_ = 0U;
        }
        const auto now = GetTickCount64();
        if (!hud_block_) {
            if (now < hud_next_open_ms_) return false;
            hud_next_open_ms_ = now + 1000U;
            const auto mapping = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE,
                hud_layer_name(L"Control", producer_pid, swapchain_id).c_str());
            if (mapping == nullptr) return false;
            auto* const view = MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0U, 0U, sizeof(HudLayerBlock));
            CloseHandle(mapping);
            if (view == nullptr) return false;
            hud_block_.reset(static_cast<HudLayerBlock*>(view));
            hud_next_open_ms_ = 0U;
        }
        auto& block = *hud_block_;
        const auto generation = std::atomic_ref{block.generation}.load(std::memory_order_acquire);
        if (generation == 0U || block.magic != hud_layer_magic ||
            now - std::atomic_ref{block.published_tick_ms}.load(std::memory_order_relaxed) > hud_layer_stale_ms)
            return false;
        if (generation != hud_generation_) {
            if (now < hud_next_open_ms_) return false;
            hud_next_open_ms_ = now + 1000U;
            try {
                std::array<ComPtr<ID3D12Resource>, hud_layer_slot_count> textures;
                for (std::uint32_t slot{}; slot < hud_layer_slot_count; ++slot)
                    textures[slot] = open_named_d3d12_object<ID3D12Resource>(device_.Get(),
                        hud_layer_name(L"Texture", producer_pid, swapchain_id, generation, slot));
                auto fence = open_named_d3d12_object<ID3D12Fence>(device_.Get(),
                    hud_layer_name(L"Fence", producer_pid, swapchain_id, generation));
                wait_gpu();  // the descriptors below may still be in use
                for (std::uint32_t slot{}; slot < hud_layer_slot_count; ++slot) {
                    auto descriptor = srv_heap_->GetCPUDescriptorHandleForHeapStart();
                    descriptor.ptr += (hud_source_descriptor_base + slot) * srv_increment_;
                    device_->CreateShaderResourceView(textures[slot].Get(), nullptr, descriptor);
                }
                hud_textures_ = std::move(textures);
                hud_fence_ = std::move(fence);
                hud_generation_ = generation;
                std::cout << "HUD layer connected " << block.width << 'x' << block.height << '\n' << std::flush;
            } catch (const std::exception& error) {
                std::cout << "HUD layer unavailable: " << error.what() << '\n' << std::flush;
                return false;
            }
        }
        if (hud_last_generation_ != generation) hud_last_slot_.reset();
        hud_last_generation_ = generation;
        const auto latest = std::atomic_ref{block.latest}.load(std::memory_order_acquire);
        if (latest >> 8U != 0U && hud_fence_->GetCompletedValue() >= latest >> 8U)
            hud_last_slot_ = static_cast<std::uint32_t>(latest & 0xFFU) % hud_layer_slot_count;
        hud_slot_ = hud_last_slot_;
        return hud_slot_.has_value();
    }

    void set_color_controls(const ControlBlockV1& settings) noexcept {
        const auto enabled = (settings.runtime_setting_flags &
            static_cast<std::uint32_t>(
                RuntimeSettingFlags::color_processing
            )) != 0U;
        color_grading_ = enabled ? ColorGradingSettings{
            .exposure_ev = settings.color_exposure_ev,
            .contrast = settings.color_contrast,
            .contrast_pivot = settings.color_contrast_pivot,
            .saturation = settings.color_saturation,
            .vibrance = settings.color_vibrance,
            .temperature = settings.color_temperature,
            .tint = settings.color_tint,
            .shadow_lift = settings.color_shadow_lift,
            .black_level = settings.color_black_level,
            .highlights = settings.color_highlights,
            .filmic_toe = 0.0F,
            .filmic_shoulder = 0.0F,
        } : ColorGradingSettings{};
        if (enabled && (settings.runtime_setting_flags &
                static_cast<std::uint32_t>(
                    RuntimeSettingFlags::filmic_curve
                )) != 0U) {
            color_grading_.filmic_toe = settings.color_filmic_toe;
            color_grading_.filmic_shoulder = settings.color_filmic_shoulder;
        }
    }

    void set_menu_cursor(
        const std::optional<std::array<float, 2>>& cursor_uv
    ) noexcept {
        menu_cursor_uv_ = cursor_uv;
    }

    void set_render_options(
        const VrsMode vrs_mode,
        const QuaternionXyzw& current_orientation,
        const std::array<std::array<float, 4>, 2>& current_fov,
        const bool projection_mapping_enabled,
        const bool shared_mono_projection,
        const Cadence stereo_cadence,
        const bool afw_mode,
        const bool dlss_fg_mode
    ) {
        vrs_mode_ = vrs_mode;
        current_orientation_ = current_orientation;
        current_fov_ = current_fov;
        projection_mapping_enabled_ = projection_mapping_enabled;
        shared_mono_projection_ = shared_mono_projection;
        if(dlss_fg_mode_ != dlss_fg_mode) {
            dlss_fg_mode_=dlss_fg_mode;
            staged_eye_valid_.fill(false);
        }
        if (stereo_cadence_ != stereo_cadence || afw_mode_ != afw_mode) {
            // A staged eye from the previous cadence must not complete the
            // first pair under the new policy. Keep displaying the active
            // cache until new camera-identified images can replace it.
            staged_eye_valid_.fill(false);
            stereo_cadence_ = stereo_cadence;
            afw_mode_ = afw_mode;
        }
    }

    [[nodiscard]] XrFovf shared_mono_fov() const noexcept {
        std::array<TangentFov, 2> tangent_fovs{};
        for (std::size_t eye{}; eye < tangent_fovs.size(); ++eye) {
            for (std::size_t edge{}; edge < tangent_fovs[eye].size(); ++edge) {
                tangent_fovs[eye][edge] = std::tan(current_fov_[eye][edge]);
            }
        }
        const auto central = standard_projection_source_fov(
            tangent_fovs,
            source_aspect()
        );
        if (!central.has_value()) {
            return XrFovf{
                current_fov_[0][0],
                current_fov_[0][1],
                current_fov_[0][2],
                current_fov_[0][3],
            };
        }
        return XrFovf{
            std::atan((*central)[0]),
            std::atan((*central)[1]),
            std::atan((*central)[2]),
            std::atan((*central)[3]),
        };
    }

    [[nodiscard]] bool vrs_tier2_supported() const noexcept {
        return vrs_tier2_supported_;
    }

    [[nodiscard]] bool vrs_effective() const noexcept {
        return vrs_mode_ == VrsMode::tier2_foveated &&
            vrs_tier2_supported_ && shading_rate_image_ != nullptr;
    }

    [[nodiscard]] HostGpuTelemetrySnapshot gpu_telemetry() const noexcept {
        return gpu_telemetry_;
    }

    [[nodiscard]] HostResourceTelemetrySnapshot resource_telemetry()
        const noexcept {
        return resource_telemetry_;
    }

    void render(
        const std::uint32_t image_index,
        const std::array<XrView, 2>& submitted_views,
        const XrTime display_time,
        const std::optional<std::uint32_t> hud_image_index = std::nullopt
    ) {
        if (!cache_has_frame_ || image_index >= images_.size()) {
            return;
        }
        reset_command_list();
        auto& telemetry_context =
            command_contexts_[active_command_context_];
        telemetry_context.gpu_work = GpuWorkKind::render;
        const auto timestamp_query = static_cast<UINT>(
            active_command_context_ * timestamps_per_context
        );
        const auto statistics_query = static_cast<UINT>(
            active_command_context_ * pipeline_queries_per_context
        );
        if (timestamp_query_heap_ != nullptr) {
            command_list_->EndQuery(
                timestamp_query_heap_.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                timestamp_query
            );
        }
        if (active_direct_mono_) {
            transition_resource(
                source_textures_[active_direct_slot_].Get(),
                D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
            );
        }

        const D3D12_VIEWPORT viewport{
            0.0F,
            0.0F,
            static_cast<float>(target_width_),
            static_cast<float>(target_height_),
            0.0F,
            1.0F,
        };
        const D3D12_RECT scissor{
            0,
            0,
            static_cast<LONG>(target_width_),
            static_cast<LONG>(target_height_),
        };
        command_list_->RSSetViewports(1, &viewport);
        command_list_->RSSetScissorRects(1, &scissor);
        command_list_->SetGraphicsRootSignature(root_signature_.Get());
        ID3D12DescriptorHeap* heaps[] = {srv_heap_.Get()};
        command_list_->SetDescriptorHeaps(1, heaps);
        command_list_->IASetPrimitiveTopology(
            D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST
        );
        if (command_list5_ != nullptr) {
            constexpr D3D12_SHADING_RATE_COMBINER combiners[] = {
                D3D12_SHADING_RATE_COMBINER_PASSTHROUGH,
                D3D12_SHADING_RATE_COMBINER_MAX,
            };
            command_list5_->RSSetShadingRate(
                D3D12_SHADING_RATE_1X1,
                combiners
            );
            command_list5_->RSSetShadingRateImage(
                vrs_effective() ? shading_rate_image_.Get() : nullptr
            );
        }
        const auto use_shared_mono_mrt = shared_mono_projection_ &&
            target_array_size_ >= 2U && mono_projection_pipeline_ != nullptr;
        const auto rendered_array_size = use_shared_mono_mrt
            ? std::min(target_array_size_, 1U)
            : target_array_size_;
        const auto draw_projection = [&](
            ID3D12PipelineState* const pipeline_state,
            const bool count_draws
        ) {
            command_list_->SetPipelineState(pipeline_state);
            for (std::uint32_t array_index{};
                 array_index < rendered_array_size;
                 ++array_index) {
                auto source = srv_heap_->GetGPUDescriptorHandleForHeapStart();
                const auto eye_source = active_stereo_pair_
                    ? std::min<std::uint32_t>(array_index, 1U)
                    : 0U;
                const auto constants = pixel_constants(
                    eye_source,
                    array_index
                );
                command_list_->SetGraphicsRoot32BitConstants(
                    1,
                    static_cast<UINT>(constants.size()),
                    constants.data(),
                    0U
                );
                const auto source_descriptor_index = active_direct_mono_
                    ? direct_source_descriptor_base + active_direct_slot_
                    : eye_source;
                source.ptr += static_cast<UINT64>(source_descriptor_index) *
                    srv_increment_;
                command_list_->SetGraphicsRootDescriptorTable(0, source);
                const auto descriptor_index =
                    static_cast<std::size_t>(image_index) *
                        target_array_size_ +
                    array_index;
                const auto rtv = D3D12_CPU_DESCRIPTOR_HANDLE{
                    rtv_heap_->GetCPUDescriptorHandleForHeapStart().ptr +
                    descriptor_index * rtv_increment_,
                };
                if (use_shared_mono_mrt) {
                    const std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 2> rtvs{
                        rtv,
                        D3D12_CPU_DESCRIPTOR_HANDLE{
                            rtv.ptr + rtv_increment_,
                        },
                    };
                    command_list_->OMSetRenderTargets(
                        static_cast<UINT>(rtvs.size()),
                        rtvs.data(),
                        FALSE,
                        nullptr
                    );
                } else {
                    command_list_->OMSetRenderTargets(
                        1,
                        &rtv,
                        FALSE,
                        nullptr
                    );
                }
                command_list_->DrawInstanced(3, 1, 0, 0);
                if (count_draws && performance_diagnostics_enabled()) {
                    ++telemetry_context.projection_draw_count;
                }
            }
        };

        if (pipeline_statistics_query_heap_ != nullptr) {
            command_list_->BeginQuery(
                pipeline_statistics_query_heap_.Get(),
                D3D12_QUERY_TYPE_PIPELINE_STATISTICS,
                statistics_query
            );
        }
        draw_projection(
            use_shared_mono_mrt
                ? mono_projection_pipeline_.Get()
                : projection_pipeline_.Get(),
            true
        );
        if (pipeline_statistics_query_heap_ != nullptr) {
            command_list_->EndQuery(
                pipeline_statistics_query_heap_.Get(),
                D3D12_QUERY_TYPE_PIPELINE_STATISTICS,
                statistics_query
            );
            command_list_->ResolveQueryData(
                pipeline_statistics_query_heap_.Get(),
                D3D12_QUERY_TYPE_PIPELINE_STATISTICS,
                statistics_query,
                1U,
                pipeline_statistics_readback_.Get(),
                statistics_query *
                    sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)
            );
            telemetry_context.projection_statistics_resolved = true;
        }
        if (timestamp_query_heap_ != nullptr) {
            command_list_->EndQuery(
                timestamp_query_heap_.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                timestamp_query + 1U
            );
        }
        if (command_list5_ != nullptr) {
            command_list5_->RSSetShadingRateImage(nullptr);
        }
        if (hud_image_index && *hud_image_index < hud_images_.size() && hud_slot_) {
            if (pipeline_statistics_query_heap_ != nullptr) {
                command_list_->BeginQuery(
                    pipeline_statistics_query_heap_.Get(),
                    D3D12_QUERY_TYPE_PIPELINE_STATISTICS,
                    statistics_query + 1U
                );
            }
            command_list_->SetPipelineState(hud_pipeline_.Get());
            auto source = srv_heap_->GetGPUDescriptorHandleForHeapStart();
            source.ptr += static_cast<UINT64>(hud_source_descriptor_base + *hud_slot_) *
                srv_increment_;
            command_list_->SetGraphicsRootDescriptorTable(0, source);
            constexpr auto size = static_cast<float>(hud_texture_size);
            const D3D12_VIEWPORT hud_viewport{0.0F, 0.0F, size, size, 0.0F, 1.0F};
            const D3D12_RECT hud_scissor{0, 0, static_cast<LONG>(hud_texture_size), static_cast<LONG>(hud_texture_size)};
            command_list_->RSSetViewports(1, &hud_viewport);
            command_list_->RSSetScissorRects(1, &hud_scissor);
            const auto constants = pixel_constants(0U, 0U);
            command_list_->SetGraphicsRoot32BitConstants(
                1,
                static_cast<UINT>(constants.size()),
                constants.data(),
                0U
            );
            const auto rtv = D3D12_CPU_DESCRIPTOR_HANDLE{
                rtv_heap_->GetCPUDescriptorHandleForHeapStart().ptr +
                (images_.size() * target_array_size_ + *hud_image_index) * rtv_increment_,
            };
            command_list_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            command_list_->DrawInstanced(3, 1, 0, 0);
            if (performance_diagnostics_enabled()) ++telemetry_context.hud_draw_count;
            if (pipeline_statistics_query_heap_ != nullptr) {
                command_list_->EndQuery(
                    pipeline_statistics_query_heap_.Get(),
                    D3D12_QUERY_TYPE_PIPELINE_STATISTICS,
                    statistics_query + 1U
                );
                command_list_->ResolveQueryData(
                    pipeline_statistics_query_heap_.Get(),
                    D3D12_QUERY_TYPE_PIPELINE_STATISTICS,
                    statistics_query + 1U,
                    1U,
                    pipeline_statistics_readback_.Get(),
                    (statistics_query + 1U) *
                        sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)
                );
                telemetry_context.hud_statistics_resolved = true;
            }
        }
        if (flash_capture_) {
            FlashCapture::Metadata metadata{};
            metadata.generation = generation_;
            metadata.pair = active_pair_id_;
            metadata.revision = active_cache_revision_;
            metadata.frame = active_eye_frame_ids_;
            metadata.render = active_camera_render_ids_;
            metadata.capture_qpc = active_eye_capture_qpc_;
            metadata.source_pose = active_stereo_pair_ ? active_eye_render_orientations_
                : active_eye_full_reprojection_orientations_;
            metadata.warp_target = current_orientation_;
            metadata.source_width = source_width_;
            metadata.source_height = source_height_;
            metadata.source_format = source_format_;
            metadata.target_format = static_cast<UINT>(target_format_);
            metadata.stereo = active_stereo_pair_;
            metadata.driving = projection_mapping_enabled_;
            metadata.cadence = static_cast<UINT>(stereo_cadence_);
            metadata.submitted_views = submitted_views;
            metadata.display_time = display_time;
            for (UINT eye = 0; eye < 2; ++eye) {
                metadata.camera_eye[eye] = static_cast<UINT>(active_camera_eyes_[eye]);
                metadata.camera_sequence[eye] = active_camera_sequences_[eye];
                metadata.camera_transformed[eye] = active_camera_transformed_[eye];
                const auto constants = pixel_constants(active_stereo_pair_ ? eye : 0, eye);
                std::copy_n(constants.begin(), metadata.constants[eye].size(), metadata.constants[eye].begin());
            }
            auto* left = active_direct_mono_ ? source_textures_[active_direct_slot_].Get()
                : active_eye_textures_[0].Get();
            auto* right = active_stereo_pair_ ? active_eye_textures_[1].Get() : left;
            flash_capture_->record(command_list_.Get(), {left, right},
                fixed_sdr_view_format(static_cast<DXGI_FORMAT>(source_format_)),
                images_[image_index].texture, target_format_, metadata, completion_value_ + 1);
        }
        if (active_direct_mono_) {
            transition_resource(
                source_textures_[active_direct_slot_].Get(),
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COPY_DEST
            );
        }
        if (timestamp_query_heap_ != nullptr) {
            constexpr UINT final_timestamp_offset = 2U;
            command_list_->EndQuery(
                timestamp_query_heap_.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                timestamp_query + final_timestamp_offset
            );
            command_list_->ResolveQueryData(
                timestamp_query_heap_.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                timestamp_query,
                final_timestamp_offset + 1U,
                timestamp_readback_.Get(),
                timestamp_query * sizeof(std::uint64_t)
            );
            telemetry_context.timestamp_count = final_timestamp_offset + 1U;
        }
        execute();
        if (active_direct_mono_) {
            active_direct_last_use_completion_ = completion_value_;
            source_release_fence_ = completion_value_;
        }
    }

private:
    static constexpr std::size_t command_context_count = 8U;
    static constexpr std::size_t timestamps_per_context = 3U;
    static constexpr std::size_t pipeline_queries_per_context = 2U;
    static constexpr std::size_t cached_source_descriptor_count = 4U;
    static constexpr std::size_t direct_source_descriptor_base =
        cached_source_descriptor_count;
    static constexpr std::size_t hud_source_descriptor_base =
        direct_source_descriptor_base + frame_transport_slot_capacity;

    enum class GpuWorkKind : std::uint8_t {
        none,
        copy,
        render,
    };

    struct CommandContext {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> command_list;
        ComPtr<ID3D12GraphicsCommandList5> command_list5;
        std::uint64_t completion_value{};
        GpuWorkKind gpu_work{GpuWorkKind::none};
        std::uint32_t timestamp_count{};
        bool projection_statistics_resolved{};
        bool hud_statistics_resolved{};
        std::shared_ptr<TransportFrameTiming> transport_trace;
        std::uint32_t projection_draw_count{};
        std::uint32_t hud_draw_count{};
    };

    [[nodiscard]] std::optional<std::array<std::uint32_t, 2>>
    newest_complete_transport_pair(const FrameTransportBlockV1& frame) const noexcept {
        const auto producer_done = producer_fence_->GetCompletedValue();
        if (producer_done == UINT64_MAX) return std::nullopt;
        const auto usable = [&](std::uint32_t slot, FrameEye eye) {
            const auto id = frame.slot_frame_ids[slot];
            const auto flags = frame.slot_camera_flags[slot];
            const auto warped = (flags & static_cast<std::uint32_t>(FrameCameraFlags::afw_pair)) != 0U;
            const auto fg = (flags & static_cast<std::uint32_t>(FrameCameraFlags::dlss_fg_pair)) != 0U;
            const auto index = eye == FrameEye::left ? 0U : 1U;
            if (!id || id > producer_done || !frame.slot_pair_ids[slot] ||
                frame.slot_eyes[slot] != static_cast<std::uint32_t>(eye) ||
                frame.slot_camera_eyes[slot] != static_cast<std::uint32_t>(eye) ||
                !(flags & static_cast<std::uint32_t>(FrameCameraFlags::pose_valid)) ||
                !frame.slot_camera_render_ids[slot] || warped != afw_mode_ || fg != dlss_fg_mode_) return false;
            if (active_stereo_pair_ && active_eye_valid_[index] &&
                (fg ? frame.slot_camera_render_ids[slot] < active_camera_render_ids_[index] :
                      frame.slot_camera_render_ids[slot] <= active_camera_render_ids_[index])) return false;
            // An acknowledged source may already be overwritten by the game.
            // Use its staged cache only; never re-read a processed source.
            return (id != processed_slot_frame_ids_[slot] && id > frame.consumed_frame_id) ||
                (staged_eye_valid_[index] && pending_eye_frame_ids_[index] == id &&
                 pending_pair_ids_[index] == frame.slot_pair_ids[slot]);
        };
        std::optional<std::array<std::uint32_t, 2>> newest;
        std::optional<std::array<std::uint32_t, 2>> newest_mfg, previous_mfg;
        std::uint64_t newest_frame{};
        for (std::uint32_t left{}; left < frame.slot_count; ++left) {
            if (!usable(left, FrameEye::left)) continue;
            for (std::uint32_t right{}; right < frame.slot_count; ++right) {
                if (!usable(right, FrameEye::right) ||
                    frame.slot_pair_ids[left] != frame.slot_pair_ids[right] ||
                    (frame.slot_frame_ids[left] == processed_slot_frame_ids_[left] &&
                     frame.slot_frame_ids[right] == processed_slot_frame_ids_[right])) continue;
                const auto l = frame.slot_camera_render_ids[left], r = frame.slot_camera_render_ids[right];
                bool compatible{};
                if (afw_mode_) compatible = l == r &&
                    frame.slot_camera_sequences[left] == frame.slot_camera_sequences[right] &&
                    frame.slot_capture_qpc[left] == frame.slot_capture_qpc[right];
                else if (dlss_fg_mode_) {
                    const auto generated = [&](std::uint32_t slot) {
                        return (frame.slot_camera_flags[slot] & static_cast<std::uint32_t>(
                            FrameCameraFlags::dlss_fg_generated)) != 0U;
                    };
                    const bool mfg4=(frame.slot_camera_flags[left] &
                        static_cast<std::uint32_t>(FrameCameraFlags::dlss_fg_mfg4))!=0U;
                    compatible = mfg4 ? l==r : generated(left) != generated(right) ? l == r :
                        !generated(left) && (std::max)(l, r) - (std::min)(l, r) == 1U;
                } else compatible = l < r && r - l == 1U;
                const auto latest = (std::max)(frame.slot_frame_ids[left], frame.slot_frame_ids[right]);
                const bool mfg4=(frame.slot_camera_flags[left] &
                    static_cast<std::uint32_t>(FrameCameraFlags::dlss_fg_mfg4))!=0U;
                const auto pair_id=frame.slot_pair_ids[left];
                if(compatible && mfg4 && pair_id>active_transport_pair_id_) {
                    // Preserve both phases of the newest ready batch. If the
                    // host fell behind, discard older pairs rather than growing
                    // display age by replaying the entire ring in order.
                    const std::array<std::uint32_t,2> candidate{left,right};
                    if(!newest_mfg || pair_id>frame.slot_pair_ids[(*newest_mfg)[0]]) {
                        previous_mfg=newest_mfg;
                        newest_mfg=candidate;
                    } else if(pair_id<frame.slot_pair_ids[(*newest_mfg)[0]] &&
                        (!previous_mfg || pair_id>frame.slot_pair_ids[(*previous_mfg)[0]])) {
                        previous_mfg=candidate;
                    }
                }
                if(compatible && !mfg4 && latest>newest_frame) {
                    newest_frame=latest;newest=std::array<std::uint32_t,2>{left,right};
                }
            }
        }
        if(newest_mfg) return previous_mfg ? previous_mfg : newest_mfg;
        return newest;
    }

    void defer_transport_acknowledgement(
        FrameTransportReader& transport,
        const std::uint64_t frame_id,
        const std::uint64_t completion
    ) noexcept {
        if (frame_id == 0U) {
            return;
        }
        // Keep polling as a fallback. The worker publishes the same safe
        // prefix on fence completion, including prefixes of discarded pairs.
        static_cast<void>(transport.acknowledge_after(completion_fence_.Get(), completion, frame_id));
        if (pending_acknowledgement_count_ != 0U) {
            auto& last = pending_acknowledgements_[
                pending_acknowledgement_count_ - 1U
            ];
            // Mono transitions can cover the same prefix again. Retain its
            // latest use fence, without delaying earlier pending entries.
            // If capacity is reached, conservatively merge only the tail;
            // earlier completed prefixes remain independently releasable.
            if (frame_id <= last.frame_id ||
                pending_acknowledgement_count_ == pending_acknowledgements_.size()) {
                last.frame_id = (std::max)(last.frame_id, frame_id);
                last.completion = (std::max)(last.completion, completion);
                return;
            }
        }
        pending_acknowledgements_[pending_acknowledgement_count_++] = {
            frame_id, completion
        };
    }

    void create_command_objects() {
        check_hr(
            device_->CreateFence(
                0,
                D3D12_FENCE_FLAG_NONE,
                IID_PPV_ARGS(&completion_fence_)
            ),
            "ID3D12Device::CreateFence"
        );
        completion_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (completion_event_ == nullptr) {
            throw std::runtime_error("CreateEventW failed");
        }
        for (auto& context : command_contexts_) {
            check_hr(
                device_->CreateCommandAllocator(
                    D3D12_COMMAND_LIST_TYPE_DIRECT,
                    IID_PPV_ARGS(&context.allocator)
                ),
                "ID3D12Device::CreateCommandAllocator"
            );
            check_hr(
                device_->CreateCommandList(
                    0,
                    D3D12_COMMAND_LIST_TYPE_DIRECT,
                    context.allocator.Get(),
                    nullptr,
                    IID_PPV_ARGS(&context.command_list)
                ),
                "ID3D12Device::CreateCommandList"
            );
            check_hr(
                context.command_list->Close(),
                "ID3D12GraphicsCommandList::Close"
            );
            static_cast<void>(
                context.command_list.As(&context.command_list5)
            );
        }
        allocator_ = command_contexts_[0].allocator;
        command_list_ = command_contexts_[0].command_list;
        command_list5_ = command_contexts_[0].command_list5;
    }

    [[nodiscard]] ComPtr<ID3D12Resource> create_readback_buffer(
        const std::uint64_t byte_size
    ) const {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        heap.CreationNodeMask = 1U;
        heap.VisibleNodeMask = 1U;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = byte_size;
        buffer.Height = 1U;
        buffer.DepthOrArraySize = 1U;
        buffer.MipLevels = 1U;
        buffer.SampleDesc.Count = 1U;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> resource;
        check_hr(
            device_->CreateCommittedResource(
                &heap,
                D3D12_HEAP_FLAG_NONE,
                &buffer,
                D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr,
                IID_PPV_ARGS(&resource)
            ),
            "ID3D12Device::CreateCommittedResource(telemetry readback)"
        );
        return resource;
    }

    void create_gpu_telemetry_resources() noexcept {
        if (!performance_diagnostics_enabled()) return;
        try {
            check_hr(
                queue_->GetTimestampFrequency(&gpu_telemetry_.timestamp_frequency),
                "ID3D12CommandQueue::GetTimestampFrequency"
            );
            D3D12_QUERY_HEAP_DESC heap{};
            heap.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
            heap.Count = static_cast<UINT>(
                command_context_count * timestamps_per_context
            );
            check_hr(
                device_->CreateQueryHeap(
                    &heap,
                    IID_PPV_ARGS(&timestamp_query_heap_)
                ),
                "ID3D12Device::CreateQueryHeap(timestamp)"
            );
            timestamp_readback_ = create_readback_buffer(
                heap.Count * sizeof(std::uint64_t)
            );
            void* mapped{};
            D3D12_RANGE read_range{0U, static_cast<SIZE_T>(
                heap.Count * sizeof(std::uint64_t)
            )};
            check_hr(
                timestamp_readback_->Map(0U, &read_range, &mapped),
                "ID3D12Resource::Map(timestamp readback)"
            );
            timestamp_results_ = static_cast<std::uint64_t*>(mapped);
            gpu_telemetry_.timing_flags |= static_cast<std::uint32_t>(
                OpenXrGpuTimingFlags::timestamps
            );
        } catch (const std::exception& error) {
            timestamp_query_heap_.Reset();
            timestamp_readback_.Reset();
            timestamp_results_ = nullptr;
            gpu_telemetry_.timestamp_frequency = 0U;
            std::cout << "OpenXR GPU timestamps unavailable: "
                      << error.what() << "\n" << std::flush;
        }

        try {
            D3D12_QUERY_HEAP_DESC heap{};
            heap.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
            heap.Count = static_cast<UINT>(
                command_context_count * pipeline_queries_per_context
            );
            check_hr(
                device_->CreateQueryHeap(
                    &heap,
                    IID_PPV_ARGS(&pipeline_statistics_query_heap_)
                ),
                "ID3D12Device::CreateQueryHeap(pipeline statistics)"
            );
            pipeline_statistics_readback_ = create_readback_buffer(
                heap.Count * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)
            );
            void* mapped{};
            D3D12_RANGE read_range{0U, static_cast<SIZE_T>(
                heap.Count * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)
            )};
            check_hr(
                pipeline_statistics_readback_->Map(0U, &read_range, &mapped),
                "ID3D12Resource::Map(pipeline statistics readback)"
            );
            pipeline_statistics_results_ = static_cast<
                D3D12_QUERY_DATA_PIPELINE_STATISTICS*
            >(mapped);
            gpu_telemetry_.timing_flags |= static_cast<std::uint32_t>(
                OpenXrGpuTimingFlags::pipeline_statistics
            );
        } catch (const std::exception& error) {
            pipeline_statistics_query_heap_.Reset();
            pipeline_statistics_readback_.Reset();
            pipeline_statistics_results_ = nullptr;
            std::cout << "OpenXR pipeline statistics unavailable: "
                      << error.what() << "\n" << std::flush;
        }
    }

    void create_vrs_resources() {
        D3D12_FEATURE_DATA_D3D12_OPTIONS6 options{};
        if (FAILED(device_->CheckFeatureSupport(
                D3D12_FEATURE_D3D12_OPTIONS6,
                &options,
                sizeof(options)
            )) ||
            options.VariableShadingRateTier !=
                D3D12_VARIABLE_SHADING_RATE_TIER_2 ||
            options.ShadingRateImageTileSize == 0U ||
            command_list5_ == nullptr) {
            return;
        }
        const auto tile_size = options.ShadingRateImageTileSize;
        const auto image_width = (target_width_ + tile_size - 1U) / tile_size;
        const auto image_height =
            (target_height_ + tile_size - 1U) / tile_size;
        if (image_width == 0U || image_height == 0U) {
            return;
        }

        D3D12_HEAP_PROPERTIES default_heap{};
        default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        default_heap.CreationNodeMask = 1U;
        default_heap.VisibleNodeMask = 1U;
        D3D12_RESOURCE_DESC image{};
        image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        image.Width = image_width;
        image.Height = image_height;
        image.DepthOrArraySize = 1U;
        image.MipLevels = 1U;
        image.Format = DXGI_FORMAT_R8_UINT;
        image.SampleDesc.Count = 1U;
        image.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        check_hr(
            device_->CreateCommittedResource(
                &default_heap,
                D3D12_HEAP_FLAG_NONE,
                &image,
                D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr,
                IID_PPV_ARGS(&shading_rate_image_)
            ),
            "ID3D12Device::CreateCommittedResource(VRS image)"
        );

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        std::uint64_t upload_bytes{};
        device_->GetCopyableFootprints(
            &image,
            0U,
            1U,
            0U,
            &footprint,
            nullptr,
            nullptr,
            &upload_bytes
        );
        D3D12_HEAP_PROPERTIES upload_heap{};
        upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        upload_heap.CreationNodeMask = 1U;
        upload_heap.VisibleNodeMask = 1U;
        D3D12_RESOURCE_DESC upload_description{};
        upload_description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        upload_description.Width = upload_bytes;
        upload_description.Height = 1U;
        upload_description.DepthOrArraySize = 1U;
        upload_description.MipLevels = 1U;
        upload_description.SampleDesc.Count = 1U;
        upload_description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> upload;
        check_hr(
            device_->CreateCommittedResource(
                &upload_heap,
                D3D12_HEAP_FLAG_NONE,
                &upload_description,
                D3D12_RESOURCE_STATE_GENERIC_READ,
                nullptr,
                IID_PPV_ARGS(&upload)
            ),
            "ID3D12Device::CreateCommittedResource(VRS upload)"
        );
        std::byte* mapped{};
        check_hr(
            upload->Map(0U, nullptr, reinterpret_cast<void**>(&mapped)),
            "ID3D12Resource::Map(VRS upload)"
        );
        std::memset(mapped, 0, static_cast<std::size_t>(upload_bytes));
        for (std::uint32_t y{}; y < image_height; ++y) {
            auto* const row = mapped + footprint.Offset +
                static_cast<std::size_t>(y) * footprint.Footprint.RowPitch;
            for (std::uint32_t x{}; x < image_width; ++x) {
                const auto normalized_x =
                    (static_cast<float>(x) + 0.5F) /
                        static_cast<float>(image_width) * 2.0F - 1.0F;
                const auto normalized_y =
                    (static_cast<float>(y) + 0.5F) /
                        static_cast<float>(image_height) * 2.0F - 1.0F;
                const auto central = normalized_x * normalized_x +
                    normalized_y * normalized_y <= 0.16F;
                row[x] = static_cast<std::byte>(central
                    ? D3D12_SHADING_RATE_1X1
                    : D3D12_SHADING_RATE_2X2);
            }
        }
        upload->Unmap(0U, nullptr);

        reset_command_list();
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = shading_rate_image_.Get();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = upload.Get();
        source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        source.PlacedFootprint = footprint;
        command_list_->CopyTextureRegion(
            &destination,
            0U,
            0U,
            0U,
            &source,
            nullptr
        );
        transition_resource(
            shading_rate_image_.Get(),
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE
        );
        execute();
        wait_gpu();
        vrs_tier2_supported_ = true;
    }

    void create_target_views(const DXGI_FORMAT format) {
        D3D12_DESCRIPTOR_HEAP_DESC description{};
        description.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        description.NumDescriptors = static_cast<UINT>(
            images_.size() * target_array_size_ + hud_images_.size()
        );
        check_hr(
            device_->CreateDescriptorHeap(
                &description,
                IID_PPV_ARGS(&rtv_heap_)
            ),
            "ID3D12Device::CreateDescriptorHeap(RTV)"
        );
        rtv_increment_ = device_->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_RTV
        );
        auto handle = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        for (const auto& image : images_) {
            for (std::uint32_t array_index{};
                 array_index < target_array_size_;
                 ++array_index) {
                D3D12_RENDER_TARGET_VIEW_DESC view{};
                view.Format = format;
                view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
                view.Texture2DArray.ArraySize = 1U;
                view.Texture2DArray.FirstArraySlice = array_index;
                view.Texture2DArray.MipSlice = 0U;
                view.Texture2DArray.PlaneSlice = 0U;
                device_->CreateRenderTargetView(image.texture, &view, handle);
                handle.ptr += rtv_increment_;
            }
        }
        for (const auto& image : hud_images_) {
            D3D12_RENDER_TARGET_VIEW_DESC view{};
            view.Format = format;
            view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            view.Texture2D.MipSlice = 0U;
            view.Texture2D.PlaneSlice = 0U;
            device_->CreateRenderTargetView(image.texture, &view, handle);
            handle.ptr += rtv_increment_;
        }

        D3D12_DESCRIPTOR_HEAP_DESC srv_description{};
        srv_description.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        // Cached AFR resources own the first four immutable descriptors.
        // Each shared transport slot owns one additional immutable descriptor,
        // allowing mono frames to be sampled directly without rewriting a
        // descriptor that an older GPU submission may still reference.
        srv_description.NumDescriptors = static_cast<UINT>(
            hud_source_descriptor_base + hud_layer_slot_count
        );
        srv_description.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        check_hr(
            device_->CreateDescriptorHeap(
                &srv_description,
                IID_PPV_ARGS(&srv_heap_)
            ),
            "ID3D12Device::CreateDescriptorHeap(SRV)"
        );
        srv_increment_ = device_->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
        );
    }

    [[nodiscard]] static ComPtr<ID3DBlob> compile_shader(
        const char* const source,
        const char* const entry,
        const char* const target
    ) {
        ComPtr<ID3DBlob> shader;
        ComPtr<ID3DBlob> errors;
        const auto result = D3DCompile(
            source,
            std::strlen(source),
            "xrfb-quad.hlsl",
            nullptr,
            nullptr,
            entry,
            target,
            D3DCOMPILE_ENABLE_STRICTNESS,
            0,
            &shader,
            &errors
        );
        if (FAILED(result)) {
            const auto detail = errors == nullptr
                ? std::string{}
                : std::string{
                    static_cast<const char*>(errors->GetBufferPointer()),
                    errors->GetBufferSize(),
                };
            throw std::runtime_error("D3DCompile failed: " + detail);
        }
        return shader;
    }

    [[nodiscard]] std::array<std::uint32_t, 52> pixel_constants(
        const std::size_t source_eye,
        const std::size_t target_eye
    ) const noexcept {
        std::array<std::uint32_t, 52> constants{};
        const auto put_float = [&](const std::size_t index, const float value) {
            constants[index] = std::bit_cast<std::uint32_t>(value);
        };

        RotationMatrix3x3 rotation{
            1.0F, 0.0F, 0.0F,
            0.0F, 1.0F, 0.0F,
            0.0F, 0.0F, 1.0F,
        };
        const auto selected_source = std::min<std::size_t>(source_eye, 1U);
        const auto selected_target = std::min<std::size_t>(target_eye, 1U);
        // Mono and stereo images carry the pose associated with their render.
        // Using the previous tracking generation adds an extra head-motion
        // correction and causes jitter with simulation-token frame association.
        const auto& render_orientation =
            active_eye_render_orientations_[selected_source];
        const auto reprojection = rotation_reprojection_matrix(
            render_orientation,
            current_orientation_,
            rotation
        );
        std::array<TangentFov, 2> tangent_fovs{};
        for (std::size_t eye{}; eye < tangent_fovs.size(); ++eye) {
            for (std::size_t edge{}; edge < tangent_fovs[eye].size(); ++edge) {
                tangent_fovs[eye][edge] = std::tan(current_fov_[eye][edge]);
            }
        }
        auto source_fov = tangent_fovs[selected_source];
        const auto central_source = standard_projection_source_fov(
            tangent_fovs,
            source_aspect()
        );
        if (central_source.has_value()) {
            source_fov = *central_source;
        }
        auto target_fov = tangent_fovs[selected_target];
        if (shared_mono_projection_ && central_source.has_value()) {
            target_fov = *central_source;
        }
        const auto valid_fov = remap_projection_uv(
            target_fov,
            source_fov,
            {0.5F, 0.5F}
        ).has_value();
        const auto projection_mapping_required = reprojection ||
            (!shared_mono_projection_ && central_source.has_value());
        constants[0] = projection_mapping_enabled_ && valid_fov &&
                projection_mapping_required
            ? 1U
            : 0U;
        constants[2] = fixed_sdr_requires_shader_decode(
            static_cast<DXGI_FORMAT>(source_format_)
        ) ? 1U : 0U;
        // FG transport uses typed UNORM UAV resources. Cached eyes still have
        // sRGB views, but a startup/menu mono frame samples the transport itself.
        if(active_direct_mono_ && source_textures_[active_direct_slot_] &&
           source_textures_[active_direct_slot_]->GetDesc().Format == DXGI_FORMAT_R8G8B8A8_UNORM)
            constants[2] = 1U;
        for (std::size_t row{}; row < 3U; ++row) {
            for (std::size_t column{}; column < 3U; ++column) {
                put_float(4U + row * 4U + column, rotation[row * 3U + column]);
            }
        }
        for (std::size_t edge{}; edge < source_fov.size(); ++edge) {
            put_float(16U + edge, source_fov[edge]);
            put_float(20U + edge, target_fov[edge]);
        }
        put_float(24U, color_grading_.exposure_ev);
        put_float(25U, color_grading_.contrast);
        put_float(26U, color_grading_.contrast_pivot);
        put_float(27U, color_grading_.saturation);
        put_float(28U, color_grading_.vibrance);
        put_float(29U, color_grading_.temperature);
        put_float(30U, color_grading_.tint);
        put_float(31U, color_grading_.shadow_lift);
        put_float(32U, color_grading_.black_level);
        put_float(33U, color_grading_.highlights);
        put_float(34U, color_grading_.filmic_toe);
        put_float(35U, color_grading_.filmic_shoulder);
        if (menu_cursor_uv_) {
            constants[1] = 1U;
            put_float(36U, (*menu_cursor_uv_)[0]);
            put_float(37U, (*menu_cursor_uv_)[1]);
            put_float(38U, menu_cursor_height);
            put_float(39U, source_aspect());
        }
        const auto& region = active_output_regions_[selected_source];
        const bool regional = region.context_width != 0U;
        constants[3] = regional ? (region.focus_width != 0U ? 1U : 2U) : (output_layout_.enabled() ? 1U : 0U);
        if (output_layout_.enabled() || regional) {
            put_float(40U, static_cast<float>(output_layout_.focus_x) / source_width_);
            put_float(41U, static_cast<float>(output_layout_.focus_y) / source_height_);
            put_float(42U, static_cast<float>(output_layout_.focus_width) / source_width_);
            put_float(43U, static_cast<float>(output_layout_.focus_height) / source_height_);
            put_float(44U, static_cast<float>(regional ? region.context_width : output_layout_.context_width));
            put_float(45U, static_cast<float>(regional ? region.context_height : output_layout_.context_height));
            put_float(46U, static_cast<float>(output_layout_.width));
            put_float(47U, static_cast<float>(output_layout_.height));
            put_float(48U, static_cast<float>(regional ? region.focus_width : output_layout_.focus_width));
            put_float(49U, static_cast<float>(regional ? region.focus_height : output_layout_.focus_height));
            put_float(50U, static_cast<float>(regional ? region.context_y : output_layout_.focus_height));
            const float focus_density = output_layout_.focus_width != 0U && output_layout_.focus_height != 0U
                ? (std::min)(static_cast<float>(region.focus_width) / output_layout_.focus_width,
                             static_cast<float>(region.focus_height) / output_layout_.focus_height) : 1.0F;
            put_float(51U, regional ? region.feather_pixels * focus_density : 8.0F);
        }
        return constants;
    }

    void create_pipeline(const DXGI_FORMAT target_format) {
        const auto vertex = compile_shader(
            quad_shader_source,
            "VertexMain",
            "vs_5_0"
        );
        const auto projection_pixel = compile_shader(
            quad_shader_source,
            "ProjectionPixelMain",
            "ps_5_0"
        );
        const auto mono_projection_pixel = compile_shader(
            quad_shader_source,
            "ProjectionPixelMainMono",
            "ps_5_0"
        );
        const auto hud_pixel = compile_shader(
            quad_shader_source,
            "HudPixelMain",
            "ps_5_0"
        );

        D3D12_DESCRIPTOR_RANGE source_range{};
        source_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        source_range.NumDescriptors = 1U;
        source_range.BaseShaderRegister = 0U;
        source_range.OffsetInDescriptorsFromTableStart =
            D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        std::array<D3D12_ROOT_PARAMETER, 2> parameters{};
        parameters[0].ParameterType =
            D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[0].DescriptorTable.NumDescriptorRanges = 1U;
        parameters[0].DescriptorTable.pDescriptorRanges = &source_range;
        parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        parameters[1].ParameterType =
            D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[1].Constants.ShaderRegister = 0U;
        parameters[1].Constants.RegisterSpace = 0U;
        parameters[1].Constants.Num32BitValues = 52U;
        parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC root{};
        root.NumParameters = static_cast<UINT>(parameters.size());
        root.pParameters = parameters.data();
        root.NumStaticSamplers = 1U;
        root.pStaticSamplers = &sampler;
        root.Flags =
            D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        ComPtr<ID3DBlob> serialized;
        ComPtr<ID3DBlob> errors;
        check_hr(
            D3D12SerializeRootSignature(
                &root,
                D3D_ROOT_SIGNATURE_VERSION_1,
                &serialized,
                &errors
            ),
            "D3D12SerializeRootSignature"
        );
        check_hr(
            device_->CreateRootSignature(
                0U,
                serialized->GetBufferPointer(),
                serialized->GetBufferSize(),
                IID_PPV_ARGS(&root_signature_)
            ),
            "ID3D12Device::CreateRootSignature"
        );

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
        pipeline.pRootSignature = root_signature_.Get();
        pipeline.VS = {
            vertex->GetBufferPointer(),
            vertex->GetBufferSize(),
        };
        pipeline.PS = {
            projection_pixel->GetBufferPointer(),
            projection_pixel->GetBufferSize(),
        };
        pipeline.BlendState.RenderTarget[0].RenderTargetWriteMask =
            D3D12_COLOR_WRITE_ENABLE_ALL;
        pipeline.SampleMask = UINT_MAX;
        pipeline.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pipeline.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pipeline.RasterizerState.DepthClipEnable = TRUE;
        pipeline.DepthStencilState.DepthEnable = FALSE;
        pipeline.DepthStencilState.StencilEnable = FALSE;
        pipeline.PrimitiveTopologyType =
            D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pipeline.NumRenderTargets = 1U;
        pipeline.RTVFormats[0] = target_format;
        pipeline.SampleDesc.Count = 1U;
        check_hr(
            device_->CreateGraphicsPipelineState(
                &pipeline,
                IID_PPV_ARGS(&projection_pipeline_)
            ),
            "ID3D12Device::CreateGraphicsPipelineState(projection)"
        );

        pipeline.PS = {
            mono_projection_pixel->GetBufferPointer(),
            mono_projection_pixel->GetBufferSize(),
        };
        pipeline.BlendState.RenderTarget[1] =
            pipeline.BlendState.RenderTarget[0];
        pipeline.NumRenderTargets = 2U;
        pipeline.RTVFormats[1] = target_format;
        check_hr(
            device_->CreateGraphicsPipelineState(
                &pipeline,
                IID_PPV_ARGS(&mono_projection_pipeline_)
            ),
            "ID3D12Device::CreateGraphicsPipelineState(projection mono MRT)"
        );

        pipeline.PS = {
            hud_pixel->GetBufferPointer(),
            hud_pixel->GetBufferSize(),
        };
        pipeline.BlendState.RenderTarget[1] = {};
        pipeline.NumRenderTargets = 1U;
        pipeline.RTVFormats[1] = DXGI_FORMAT_UNKNOWN;
        check_hr(
            device_->CreateGraphicsPipelineState(
                &pipeline,
                IID_PPV_ARGS(&hud_pipeline_)
            ),
            "ID3D12Device::CreateGraphicsPipelineState(HUD)"
        );
        std::cout
            << "projection pipeline: fixed full reprojection, hardware-sRGB "
               "sample, color grade, dual-eye output\n"
            << std::flush;
    }
    void transition_resource(
        ID3D12Resource* const resource,
        const D3D12_RESOURCE_STATES before,
        const D3D12_RESOURCE_STATES after
    ) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource =
            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
        command_list_->ResourceBarrier(1, &barrier);
    }

    void open_transport_texture(
        const FrameTransportBlockV1& frame,
        const std::uint32_t slot
    ) {
        if (source_textures_[slot] != nullptr) {
            return;
        }
        source_textures_[slot] = open_named_d3d12_object<ID3D12Resource>(
            device_.Get(),
            frame_transport_texture_name(
                frame.producer_pid,
                frame.swapchain_id,
                frame.resource_generation,
                slot
            )
        );
        const auto expected_format = cache_resource_format(
            static_cast<DXGI_FORMAT>(frame.format)
        );
        const auto description = source_textures_[slot]->GetDesc();
        if (description.Width != output_layout_.width || description.Height != output_layout_.height) {
            throw std::runtime_error("shared transport texture dimensions do not match the output layout");
        }
        const auto typed_format = static_cast<DXGI_FORMAT>(frame.format) == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
            ? DXGI_FORMAT_R8G8B8A8_UNORM : static_cast<DXGI_FORMAT>(frame.format);
        if (description.Format != expected_format && description.Format != typed_format) {
            throw std::runtime_error(
                "shared transport texture has an incompatible color format; reinstall the "
                "rebuilt CheekyRender proxy"
            );
        }
        const auto view_format = fixed_sdr_view_format(
            static_cast<DXGI_FORMAT>(source_format_)
        );
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = description.Format == typed_format ? typed_format : view_format;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping =
            D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1U;
        auto descriptor = srv_heap_->GetCPUDescriptorHandleForHeapStart();
        descriptor.ptr += (direct_source_descriptor_base + slot) *
            srv_increment_;
        device_->CreateShaderResourceView(
            source_textures_[slot].Get(),
            &view,
            descriptor
        );
    }

    void select_direct_mono_slot(
        const FrameTransportBlockV1& frame,
        const std::uint32_t slot,
        FrameTransportReader& transport
    ) {
        release_eye_cache_resources();
        open_transport_texture(frame, slot);
        const auto frame_id = frame.slot_frame_ids[slot];
        check_hr(
            queue_->Wait(producer_fence_.Get(), frame_id),
            "ID3D12CommandQueue::Wait(producer fence)"
        );

        // Keep frame N pinned by acknowledging at most N-1. The completion
        // associated with the previously selected slot guarantees its final
        // projection draw has restored COPY_DEST before the producer can
        // reuse it. The pending queue releases only completed prefixes, and
        // the currently sampled mono slot remains pinned.
        if (frame_id > 1U) {
            defer_transport_acknowledgement(
                transport,
                frame_id - 1U,
                active_direct_last_use_completion_
            );
            acknowledge_completed_transport(transport);
        }

        active_direct_mono_ = true;
        active_direct_slot_ = slot;
        active_direct_frame_id_ = frame_id;
        active_direct_last_use_completion_ = 0U;
        active_stereo_pair_ = false;
        cache_has_frame_ = true;
        active_pair_id_ = frame.slot_pair_ids[slot];
        active_pair_promotion_qpc_ = transport_qpc();
        active_eye_frame_ids_.fill(frame_id);
        active_output_regions_.fill(frame.slot_output_regions[slot]);
        active_eye_capture_qpc_.fill(frame.slot_capture_qpc[slot]);
        active_eye_camera_refresh_qpc_.fill(frame.slot_camera_refresh_qpc[slot]);
        active_eye_published_qpc_.fill(frame.slot_published_qpc[slot]);
        const QuaternionXyzw orientation{
            frame.slot_render_orientation_xyzw[slot][0],
            frame.slot_render_orientation_xyzw[slot][1],
            frame.slot_render_orientation_xyzw[slot][2],
            frame.slot_render_orientation_xyzw[slot][3],
        };
        active_eye_render_orientations_.fill(orientation);
        const QuaternionXyzw full_orientation{
            frame.slot_full_reprojection_orientation_xyzw[slot][0],
            frame.slot_full_reprojection_orientation_xyzw[slot][1],
            frame.slot_full_reprojection_orientation_xyzw[slot][2],
            frame.slot_full_reprojection_orientation_xyzw[slot][3],
        };
        active_eye_full_reprojection_orientations_.fill(full_orientation);
        gpu_telemetry_.copy_microseconds = 0U;
        if (!mono_zero_copy_logged_) {
            std::cout
                << "mono transport: direct shared-texture sampling "
                   "(zero-copy)\n"
                << std::flush;
            mono_zero_copy_logged_ = true;
        }
    }

    bool copy_stereo_transport_slot(
        const FrameTransportBlockV1& frame,
        const std::uint32_t slot
    ) {
        open_transport_texture(frame, slot);
        const auto frame_id = frame.slot_frame_ids[slot];
        check_hr(
            queue_->Wait(producer_fence_.Get(), frame_id),
            "ID3D12CommandQueue::Wait(producer fence)"
        );

        const auto transported_eye = static_cast<FrameEye>(
            frame.slot_eyes[slot]
        );
        const auto stereo = transported_eye == FrameEye::left ||
            transported_eye == FrameEye::right;
        if (!stereo) {
            throw std::runtime_error(
                "stereo transport copy received a mono slot"
            );
        }
        ensure_eye_cache_resources();
        const auto eye = transported_eye == FrameEye::right ? 1U : 0U;
        const auto camera_eye = static_cast<FrameEye>(
            frame.slot_camera_eyes[slot]
        );
        const auto camera_flags = frame.slot_camera_flags[slot];
        const auto warped = (camera_flags & static_cast<std::uint32_t>(
            FrameCameraFlags::afw_pair)) != 0U;
        // Ignore queued images from a different render mode. AFW must replace
        // both eyes from one evaluation, even if the saved AFR cadence is half.
        if (warped != afw_mode_) return false;
        const auto camera_pose_valid =
            (camera_flags & static_cast<std::uint32_t>(
                FrameCameraFlags::pose_valid
            )) != 0U;
        const auto camera_eye_matches = camera_pose_valid &&
            camera_eye == transported_eye;
        if (stereo) {
            const auto trace = ++camera_identity_traces_;
            if (!camera_eye_matches) {
                ++camera_identity_faults_;
            }
            const auto report_fault = !camera_eye_matches &&
                (camera_identity_faults_ <= 16U ||
                 camera_identity_faults_ % 120U == 0U);
            if (report_fault || trace <= 8U || trace % 120U == 0U) {
                const auto eye_name = [](const FrameEye value) {
                    return value == FrameEye::left
                        ? "left"
                        : value == FrameEye::right ? "right" : "mono";
                };
                std::cout
                    << (camera_eye_matches
                        ? "AFR routing trace"
                        : "AFR IDENTITY FAULT")
                    << " frame=" << frame_id
                    << " pair=" << frame.slot_pair_ids[slot]
                    << " slot=" << slot
                    << " destination=" << eye_name(transported_eye)
                    << " camera=" << eye_name(camera_eye)
                    << " cameraRender="
                    << frame.slot_camera_render_ids[slot]
                    << " sequence="
                    << frame.slot_camera_sequences[slot]
                    << " offset="
                    << frame.slot_camera_eye_offsets_m[slot]
                    << " transformed="
                    << frame.slot_camera_transformed_bindings[slot]
                    << " faults=" << camera_identity_faults_
                    << "\n" << std::flush;
            }
        }
        if (!camera_eye_matches ||
            frame.slot_camera_render_ids[slot] == 0U) {
            return false;
        }

        const bool fg_pair=(frame.slot_camera_flags[slot]&static_cast<unsigned>(FrameCameraFlags::dlss_fg_pair))!=0;
        const bool generated=(frame.slot_camera_flags[slot]&static_cast<unsigned>(FrameCameraFlags::dlss_fg_generated))!=0;
        const auto other_eye = 1U - eye;
        const auto camera_render_id = frame.slot_camera_render_ids[slot];
        const auto adjacent_renders = [&](const std::uint64_t left,
                                         const std::uint64_t right) noexcept {
            if (left == 0U || right == 0U) {
                return false;
            }
            const auto lower = (std::min)(left, right);
            const auto upper = (std::max)(left, right);
            return (afw_mode_ || (fg_pair && (generated || pending_fg_generated_[other_eye]))) ? upper == lower : upper - lower == 1U;
        };
        if (active_stereo_pair_ && active_eye_valid_[eye] &&
            (fg_pair ? camera_render_id < active_camera_render_ids_[eye] :
                       camera_render_id <= active_camera_render_ids_[eye])) {
            return false;
        }
        const auto allow_single_eye_update =
            !afw_mode_ && !dlss_fg_mode_ && stereo_cadence_ == Cadence::half_interpolated;
        const auto can_update_one_eye = allow_single_eye_update &&
            active_stereo_pair_ &&
            active_eye_valid_[other_eye] && adjacent_renders(
                camera_render_id,
                active_camera_render_ids_[other_eye]
            );
        // Full AFR only promotes the producer's complete left/right pair.
        // Adjacency alone also accepts right(N) + left(N+1), which changes
        // which eye is older when the host catches only half of a new pair.
        const auto same_pair = frame.slot_pair_ids[slot] != 0U &&
            frame.slot_pair_ids[slot] == pending_pair_ids_[other_eye];
        const auto left_render_id = eye == 0U
            ? camera_render_id : pending_camera_render_ids_[other_eye];
        const auto right_render_id = eye == 1U
            ? camera_render_id : pending_camera_render_ids_[other_eye];
        const auto complete_native_pair = same_pair && !pending_fg_pairs_[other_eye] && warped == pending_afw_pairs_[other_eye] &&
            (warped ? afw_mode_ && left_render_id == right_render_id
                        && frame.slot_camera_sequences[slot] ==
                            pending_camera_sequences_[other_eye]
                        && frame.slot_capture_qpc[slot] ==
                            pending_eye_capture_qpc_[other_eye]
                    : left_render_id < right_render_id);
        const bool mfg4=(frame.slot_camera_flags[slot] &
            static_cast<unsigned>(FrameCameraFlags::dlss_fg_mfg4))!=0U;
        const bool complete_fg_pair=dlss_fg_mode_ && same_pair && fg_pair && pending_fg_pairs_[other_eye] &&
            (mfg4 ? left_render_id==right_render_id :
             ((generated!=pending_fg_generated_[other_eye]) ? left_render_id==right_render_id :
             (!generated && (std::max)(left_render_id,right_render_id)-(std::min)(left_render_id,right_render_id)==1)));
        const bool complete_pair=fg_pair ? complete_fg_pair : complete_native_pair;
        const auto can_resynchronize = !can_update_one_eye &&
            staged_eye_valid_[other_eye] &&
            (allow_single_eye_update || complete_pair) && adjacent_renders(
                camera_render_id,
                pending_camera_render_ids_[other_eye]
            );
        const auto copy_to_active = can_update_one_eye || can_resynchronize;
        auto& target = copy_to_active
            ? active_eye_textures_[eye]
            : pending_eye_textures_[eye];
        auto& target_valid = copy_to_active
            ? active_eye_valid_[eye]
            : pending_eye_valid_[eye];

        reset_command_list();
        auto& telemetry_context =
            command_contexts_[active_command_context_];
        telemetry_context.gpu_work = GpuWorkKind::copy;
        telemetry_context.transport_trace = transport_traces_[slot];
        if (timestamp_query_heap_ != nullptr) {
            const auto query = static_cast<UINT>(
                active_command_context_ * timestamps_per_context
            );
            command_list_->EndQuery(
                timestamp_query_heap_.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                query
            );
        }
        if (target_valid) {
            transition_resource(
                target.Get(),
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COPY_DEST
            );
        }
        transition_resource(
            source_textures_[slot].Get(),
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_COPY_SOURCE
        );
        command_list_->CopyResource(
            target.Get(),
            source_textures_[slot].Get()
        );
        transition_resource(
            source_textures_[slot].Get(),
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_COPY_DEST
        );
        transition_resource(
            target.Get(),
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
        );
        target_valid = true;

        const auto set_pending_metadata = [&]() noexcept {
            pending_output_regions_[eye] = frame.slot_output_regions[slot];
            pending_pair_ids_[eye] = frame.slot_pair_ids[slot];
            pending_fg_pairs_[eye]=fg_pair;pending_fg_generated_[eye]=generated;
            pending_afw_pairs_[eye] = warped;
            pending_eye_frame_ids_[eye] = frame_id;
            pending_eye_capture_qpc_[eye] = frame.slot_capture_qpc[slot];
            pending_eye_camera_refresh_qpc_[eye] = frame.slot_camera_refresh_qpc[slot];
            pending_eye_published_qpc_[eye] = frame.slot_published_qpc[slot];
            pending_camera_eyes_[eye] = camera_eye;
            pending_camera_sequences_[eye] =
                frame.slot_camera_sequences[slot];
            pending_camera_render_ids_[eye] =
                frame.slot_camera_render_ids[slot];
            pending_camera_transformed_[eye] =
                frame.slot_camera_transformed_bindings[slot];
            pending_eye_render_orientations_[eye] = {
                frame.slot_render_orientation_xyzw[slot][0],
                frame.slot_render_orientation_xyzw[slot][1],
                frame.slot_render_orientation_xyzw[slot][2],
                frame.slot_render_orientation_xyzw[slot][3],
            };
            pending_eye_full_reprojection_orientations_[eye] = {
                frame.slot_full_reprojection_orientation_xyzw[slot][0],
                frame.slot_full_reprojection_orientation_xyzw[slot][1],
                frame.slot_full_reprojection_orientation_xyzw[slot][2],
                frame.slot_full_reprojection_orientation_xyzw[slot][3],
            };
            staged_eye_valid_[eye] = true;
        };
        const auto set_active_metadata_from_slot = [&]() noexcept {
            active_output_regions_[eye] = frame.slot_output_regions[slot];
            active_eye_frame_ids_[eye] = frame_id;
            active_eye_capture_qpc_[eye] = frame.slot_capture_qpc[slot];
            active_eye_camera_refresh_qpc_[eye] = frame.slot_camera_refresh_qpc[slot];
            active_eye_published_qpc_[eye] = frame.slot_published_qpc[slot];
            active_camera_eyes_[eye] = camera_eye;
            active_camera_sequences_[eye] =
                frame.slot_camera_sequences[slot];
            active_camera_render_ids_[eye] = camera_render_id;
            active_camera_transformed_[eye] =
                frame.slot_camera_transformed_bindings[slot];
            active_eye_render_orientations_[eye] = {
                frame.slot_render_orientation_xyzw[slot][0],
                frame.slot_render_orientation_xyzw[slot][1],
                frame.slot_render_orientation_xyzw[slot][2],
                frame.slot_render_orientation_xyzw[slot][3],
            };
            active_eye_full_reprojection_orientations_[eye] = {
                frame.slot_full_reprojection_orientation_xyzw[slot][0],
                frame.slot_full_reprojection_orientation_xyzw[slot][1],
                frame.slot_full_reprojection_orientation_xyzw[slot][2],
                frame.slot_full_reprojection_orientation_xyzw[slot][3],
            };
            staged_eye_valid_[eye] = false;
        };
        const auto set_active_metadata_from_pending = [&, other_eye]()
            noexcept {
            active_output_regions_[other_eye] = pending_output_regions_[other_eye];
            active_eye_frame_ids_[other_eye] =
                pending_eye_frame_ids_[other_eye];
            active_eye_capture_qpc_[other_eye] =
                pending_eye_capture_qpc_[other_eye];
            active_eye_camera_refresh_qpc_[other_eye] =
                pending_eye_camera_refresh_qpc_[other_eye];
            active_eye_published_qpc_[other_eye] =
                pending_eye_published_qpc_[other_eye];
            active_camera_eyes_[other_eye] = pending_camera_eyes_[other_eye];
            active_camera_sequences_[other_eye] =
                pending_camera_sequences_[other_eye];
            active_camera_render_ids_[other_eye] =
                pending_camera_render_ids_[other_eye];
            active_camera_transformed_[other_eye] =
                pending_camera_transformed_[other_eye];
            active_eye_render_orientations_[other_eye] =
                pending_eye_render_orientations_[other_eye];
            active_eye_full_reprojection_orientations_[other_eye] =
                pending_eye_full_reprojection_orientations_[other_eye];
            staged_eye_valid_[other_eye] = false;
        };

        if (!copy_to_active) {
            set_pending_metadata();
        } else {
            set_active_metadata_from_slot();
            if (can_resynchronize) {
                auto& staged = pending_eye_textures_[other_eye];
                auto& active = active_eye_textures_[other_eye];
                transition_resource(
                    staged.Get(),
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_COPY_SOURCE
                );
                if (active_eye_valid_[other_eye]) {
                    transition_resource(
                        active.Get(),
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_COPY_DEST
                    );
                }
                command_list_->CopyResource(active.Get(), staged.Get());
                transition_resource(
                    staged.Get(),
                    D3D12_RESOURCE_STATE_COPY_SOURCE,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
                );
                transition_resource(
                    active.Get(),
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
                );
                active_eye_valid_[other_eye] = true;
                set_active_metadata_from_pending();
            }
            active_stereo_pair_ = active_eye_valid_[0] &&
                active_eye_valid_[1];
            cache_has_frame_ = active_stereo_pair_;
            active_pair_id_ = ++active_cache_revision_;
            // Transport pair IDs come from FH6, cache revisions are host-local.
            active_transport_pair_id_ = complete_fg_pair ? frame.slot_pair_ids[slot] : 0U;
            active_pair_promotion_qpc_ = transport_qpc();
            if(complete_fg_pair) {
                const bool pair_generated=generated || pending_fg_generated_[other_eye];
                const auto count=++fg_received_pairs_;
                if(count<=8 || count%120==0 || pair_generated!=fg_last_pair_generated_)
                    std::cout<<"AFR DLSS-FG received in-game pair="<<frame.slot_pair_ids[slot]
                        <<" generated="<<(pair_generated?"yes":"no")<<" target="<<active_camera_render_ids_[0]
                        <<" total="<<count<<"\n"<<std::flush;
                fg_last_pair_generated_=pair_generated;
            }
            const auto promotion = ++camera_pair_promotions_;
            const auto identity_fault =
                active_camera_eyes_[0] != FrameEye::left ||
                active_camera_eyes_[1] != FrameEye::right;
            if (identity_fault || promotion <= 8U ||
                promotion % 120U == 0U) {
                const auto eye_name = eye == 0U ? "left" : "right";
                std::cout
                    << (identity_fault
                        ? "AFR CACHE IDENTITY FAULT"
                        : "AFR rolling cache")
                    << " revision=" << active_pair_id_
                    << " mode="
                    << (can_resynchronize ? "resync" : "partial")
                    << " updated=" << eye_name
                    << " leftFrame=" << active_eye_frame_ids_[0]
                    << " rightFrame=" << active_eye_frame_ids_[1]
                    << " leftRender=" << active_camera_render_ids_[0]
                    << " rightRender=" << active_camera_render_ids_[1]
                    << " skew=" << ((std::max)(
                        active_camera_render_ids_[0],
                        active_camera_render_ids_[1]
                    ) - (std::min)(
                        active_camera_render_ids_[0],
                        active_camera_render_ids_[1]
                    ))
                    << "\n" << std::flush;
            }
        }
        if (timestamp_query_heap_ != nullptr) {
            const auto query = static_cast<UINT>(
                active_command_context_ * timestamps_per_context
            );
            command_list_->EndQuery(
                timestamp_query_heap_.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                query + 1U
            );
            command_list_->ResolveQueryData(
                timestamp_query_heap_.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                query,
                2U,
                timestamp_readback_.Get(),
                query * sizeof(std::uint64_t)
            );
            telemetry_context.timestamp_count = 2U;
        }
        execute();
        source_release_fence_ = completion_value_;
        return true;
    }

    void ensure_eye_cache_resources() {
        if (active_eye_textures_[0] != nullptr) {
            return;
        }
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = 1U;
        heap.VisibleNodeMask = 1U;
        D3D12_RESOURCE_DESC texture{};
        texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texture.Width = output_layout_.width;
        texture.Height = output_layout_.height;
        texture.DepthOrArraySize = 1U;
        texture.MipLevels = 1U;
        texture.Format = cache_resource_format(
            static_cast<DXGI_FORMAT>(source_format_)
        );
        texture.SampleDesc.Count = 1U;
        texture.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        for (std::size_t eye{}; eye < active_eye_textures_.size(); ++eye) {
            check_hr(
                device_->CreateCommittedResource(
                    &heap,
                    D3D12_HEAP_FLAG_NONE,
                    &texture,
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    nullptr,
                    IID_PPV_ARGS(&active_eye_textures_[eye])
                ),
                "ID3D12Device::CreateCommittedResource(active eye)"
            );
            check_hr(
                device_->CreateCommittedResource(
                    &heap,
                    D3D12_HEAP_FLAG_NONE,
                    &texture,
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    nullptr,
                    IID_PPV_ARGS(&pending_eye_textures_[eye])
                ),
                "ID3D12Device::CreateCommittedResource(pending eye)"
            );
        }
        create_cache_source_views();
        pending_output_regions_.fill({});active_output_regions_.fill({});
        pending_eye_valid_.fill(false);
        active_eye_valid_.fill(false);
        staged_eye_valid_.fill(false);
        refresh_resource_telemetry();
        std::cout << "AFR transport: allocated private eye cache\n"
                  << std::flush;
    }

    void release_eye_cache_resources() {
        if (active_eye_textures_[0] == nullptr) {
            return;
        }
        wait_gpu();
        for (auto& texture : active_eye_textures_) {
            texture.Reset();
        }
        for (auto& texture : pending_eye_textures_) {
            texture.Reset();
        }
        pending_eye_valid_.fill(false);
        active_eye_valid_.fill(false);
        staged_eye_valid_.fill(false);
        pending_output_regions_.fill({});active_output_regions_.fill({});
        active_camera_eyes_.fill(FrameEye::mono);
        active_camera_sequences_.fill(0U);
        active_camera_render_ids_.fill(0U);
        active_camera_transformed_.fill(0U);
        active_pair_id_ = 0U;
        active_transport_pair_id_ = 0U;
        active_pair_promotion_qpc_ = 0U;
        active_cache_revision_ = 0U;
        active_stereo_pair_ = false;
        cache_has_frame_ = false;
        refresh_resource_telemetry();
        std::cout << "mono transport: released private eye cache\n"
                  << std::flush;
    }

    void configure_source(const FrameTransportBlockV1& frame) {
        wait_gpu();
        for (auto& source : source_textures_) {
            source.Reset();
        }
        for (auto& texture : active_eye_textures_) {
            texture.Reset();
        }
        for (auto& texture : pending_eye_textures_) {
            texture.Reset();
        }
        producer_fence_ = open_named_d3d12_object<ID3D12Fence>(
            device_.Get(),
            frame_transport_fence_name(
                frame.producer_pid,
                frame.swapchain_id,
                frame.resource_generation
            )
        );

        generation_ = frame.resource_generation;
        source_slot_count_ = frame.slot_count;
        source_width_ = frame.width;
        source_height_ = frame.height;
        source_format_ = frame.format;
        output_layout_ = frame.output_layout;
        source_color_space_ = frame.color_space;
        if (fixed_sdr_view_format(
                static_cast<DXGI_FORMAT>(frame.format)
            ) == DXGI_FORMAT_UNKNOWN) {
            throw std::runtime_error(
                "the fixed SDR projection path requires an RGBA8, BGRA8, "
                "or R10G10B10A2 source"
            );
        }

        std::cout
            << "color pipeline: fixed SDR "
            << (fixed_sdr_requires_shader_decode(
                    static_cast<DXGI_FORMAT>(frame.format)
                ) ? "shader" : "hardware")
            << " sRGB decode\n"
            << std::flush;
        last_frame_id_ = 0U;
        processed_slot_frame_ids_.fill(0U);
        pending_pair_ids_.fill(0U);
        pending_afw_pairs_.fill(false);
        pending_eye_frame_ids_.fill(0U);
        pending_eye_capture_qpc_.fill(0U);
        pending_eye_camera_refresh_qpc_.fill(0U);
        pending_eye_published_qpc_.fill(0U);
        pending_camera_eyes_.fill(FrameEye::mono);
        pending_camera_sequences_.fill(0U);
        pending_camera_render_ids_.fill(0U);
        pending_camera_transformed_.fill(0U);
        active_eye_frame_ids_.fill(0U);
        active_eye_capture_qpc_.fill(0U);
        active_eye_camera_refresh_qpc_.fill(0U);
        active_eye_published_qpc_.fill(0U);
        active_camera_eyes_.fill(FrameEye::mono);
        active_camera_sequences_.fill(0U);
        active_camera_render_ids_.fill(0U);
        active_camera_transformed_.fill(0U);
        pending_eye_render_orientations_.fill(
            QuaternionXyzw{0.0F, 0.0F, 0.0F, 1.0F}
        );
        pending_eye_full_reprojection_orientations_.fill(
            QuaternionXyzw{0.0F, 0.0F, 0.0F, 1.0F}
        );
        active_eye_render_orientations_.fill(
            QuaternionXyzw{0.0F, 0.0F, 0.0F, 1.0F}
        );
        active_eye_full_reprojection_orientations_.fill(
            QuaternionXyzw{0.0F, 0.0F, 0.0F, 1.0F}
        );
        pending_eye_valid_.fill(false);
        active_eye_valid_.fill(false);
        staged_eye_valid_.fill(false);
        active_pair_id_ = 0U;
        active_transport_pair_id_ = 0U;
        active_pair_promotion_qpc_ = 0U;
        active_cache_revision_ = 0U;
        active_direct_mono_ = false;
        active_direct_slot_ = 0U;
        active_direct_frame_id_ = 0U;
        active_direct_last_use_completion_ = 0U;
        pending_acknowledgement_count_ = 0U;
        active_stereo_pair_ = false;
        cache_has_frame_ = false;
        mono_zero_copy_logged_ = false;
        refresh_resource_telemetry();
    }

    void create_cache_source_views() noexcept {
        const auto view_format = fixed_sdr_view_format(
            static_cast<DXGI_FORMAT>(source_format_)
        );
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = view_format;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping =
            D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1;
        for (std::size_t eye{}; eye < active_eye_textures_.size(); ++eye) {
            auto descriptor = srv_heap_->GetCPUDescriptorHandleForHeapStart();
            descriptor.ptr += eye * srv_increment_;
            device_->CreateShaderResourceView(
                active_eye_textures_[eye].Get(),
                &view,
                descriptor
            );
            descriptor = srv_heap_->GetCPUDescriptorHandleForHeapStart();
            descriptor.ptr +=
                (active_eye_textures_.size() + eye) * srv_increment_;
            device_->CreateShaderResourceView(
                pending_eye_textures_[eye].Get(),
                &view,
                descriptor
            );
        }
    }

    [[nodiscard]] std::uint64_t allocation_bytes(
        const D3D12_RESOURCE_DESC& description
    ) const noexcept {
        const auto info = device_->GetResourceAllocationInfo(
            0U,
            1U,
            &description
        );
        return info.SizeInBytes == std::numeric_limits<std::uint64_t>::max()
            ? 0U
            : info.SizeInBytes;
    }

    [[nodiscard]] std::uint64_t allocation_bytes(
        ID3D12Resource* const resource
    ) const noexcept {
        return resource == nullptr ? 0U : allocation_bytes(resource->GetDesc());
    }

    void refresh_resource_telemetry() noexcept {
        if (!performance_diagnostics_enabled()) return;
        HostResourceTelemetrySnapshot snapshot{};
        snapshot.projection_swapchain_image_count =
            static_cast<std::uint32_t>(images_.size());
        for (const auto& image : images_) {
            snapshot.projection_swapchain_bytes += allocation_bytes(image.texture);
        }
        snapshot.hud_swapchain_image_count = static_cast<std::uint32_t>(hud_images_.size());
        for (const auto& image : hud_images_) {
            snapshot.hud_swapchain_bytes += allocation_bytes(image.texture);
        }
        if (generation_ != 0U && source_width_ != 0U && source_height_ != 0U &&
            source_format_ != 0U) {
            D3D12_RESOURCE_DESC source{};
            source.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            source.Width = output_layout_.width;
            source.Height = output_layout_.height;
            source.Flags = output_layout_.enabled() ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
            source.DepthOrArraySize = 1U;
            source.MipLevels = 1U;
            source.Format = static_cast<DXGI_FORMAT>(source_format_);
            source.SampleDesc.Count = 1U;
            source.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            const auto one_source = allocation_bytes(source);
            snapshot.transport_texture_bytes = one_source *
                source_slot_count_;
            for (const auto& texture : active_eye_textures_) {
                snapshot.eye_cache_texture_bytes += allocation_bytes(
                    texture.Get()
                );
            }
            for (const auto& texture : pending_eye_textures_) {
                snapshot.eye_cache_texture_bytes += allocation_bytes(
                    texture.Get()
                );
            }
        }
        snapshot.identified_texture_bytes =
            snapshot.transport_texture_bytes +
            snapshot.eye_cache_texture_bytes +
            snapshot.projection_swapchain_bytes +
            snapshot.hud_swapchain_bytes;
        resource_telemetry_ = snapshot;
    }

    [[nodiscard]] static std::uint32_t rolling_average(
        const std::uint32_t previous,
        const std::uint32_t sample
    ) noexcept {
        return previous == 0U
            ? sample
            : static_cast<std::uint32_t>(
                (static_cast<std::uint64_t>(previous) * 7U + sample) / 8U
            );
    }

    [[nodiscard]] static std::uint64_t rolling_average(
        const std::uint64_t previous,
        const std::uint64_t sample
    ) noexcept {
        return previous == 0U ? sample : (previous * 7U + sample) / 8U;
    }

    [[nodiscard]] std::uint32_t ticks_to_microseconds(
        const std::uint64_t begin,
        const std::uint64_t end
    ) const noexcept {
        if (end < begin || gpu_telemetry_.timestamp_frequency == 0U) {
            return 0U;
        }
        const auto microseconds = static_cast<double>(end - begin) *
            1'000'000.0 /
            static_cast<double>(gpu_telemetry_.timestamp_frequency);
        return static_cast<std::uint32_t>(std::clamp(
            microseconds,
            0.0,
            static_cast<double>(std::numeric_limits<std::uint32_t>::max())
        ));
    }

    void collect_gpu_telemetry(
        CommandContext& context,
        const std::size_t context_index
    ) noexcept {
        if (!performance_diagnostics_enabled()) return;
        if (context.gpu_work == GpuWorkKind::none) {
            return;
        }
        const auto timestamp_base = context_index * timestamps_per_context;
        if (timestamp_results_ != nullptr && context.timestamp_count >= 2U) {
            const auto* const timestamps = timestamp_results_ + timestamp_base;
            if (context.gpu_work == GpuWorkKind::copy) {
                const auto sample = ticks_to_microseconds(
                    timestamps[0],
                    timestamps[1]
                );
                gpu_telemetry_.copy_microseconds = rolling_average(
                    gpu_telemetry_.copy_microseconds,
                    sample
                );
                ++gpu_telemetry_.copy_sample_count;
            } else if (context.timestamp_count >= 3U) {
                const auto projection = ticks_to_microseconds(
                    timestamps[0],
                    timestamps[1]
                );
                const auto render = ticks_to_microseconds(
                    timestamps[0],
                    timestamps[2]
                );
                const auto hud = context.hud_draw_count == 0U
                    ? 0U
                    : ticks_to_microseconds(
                        timestamps[1],
                        timestamps[2]
                    );
                gpu_telemetry_.projection_microseconds = rolling_average(
                    gpu_telemetry_.projection_microseconds,
                    projection
                );
                gpu_telemetry_.render_microseconds = rolling_average(
                    gpu_telemetry_.render_microseconds,
                    render
                );
                gpu_telemetry_.hud_microseconds = context.hud_draw_count == 0U
                    ? 0U
                    : rolling_average(gpu_telemetry_.hud_microseconds, hud);
                ++gpu_telemetry_.render_sample_count;
            }
        }
        if (pipeline_statistics_results_ != nullptr &&
            context.gpu_work == GpuWorkKind::render) {
            const auto statistics_base =
                context_index * pipeline_queries_per_context;
            if (context.projection_statistics_resolved) {
                gpu_telemetry_.projection_pixel_shader_invocations =
                    rolling_average(
                        gpu_telemetry_.projection_pixel_shader_invocations,
                        pipeline_statistics_results_[statistics_base].PSInvocations
                    );
            }
            if (context.hud_statistics_resolved) {
                gpu_telemetry_.hud_pixel_shader_invocations = rolling_average(
                    gpu_telemetry_.hud_pixel_shader_invocations,
                    pipeline_statistics_results_[statistics_base + 1U]
                        .PSInvocations
                );
            } else if (context.hud_draw_count == 0U) {
                gpu_telemetry_.hud_pixel_shader_invocations = 0U;
            }
        }
        gpu_telemetry_.projection_draw_count = context.projection_draw_count;
        gpu_telemetry_.hud_draw_count = context.hud_draw_count;
        context.gpu_work = GpuWorkKind::none;
        context.timestamp_count = 0U;
        context.projection_statistics_resolved = false;
        context.hud_statistics_resolved = false;
        context.projection_draw_count = 0U;
        context.hud_draw_count = 0U;
    }

    void reset_command_list() {
        active_command_context_ = next_command_context_;
        next_command_context_ =
            (next_command_context_ + 1U) % command_context_count;
        auto& context = command_contexts_[active_command_context_];
        wait_for_completion(context.completion_value);
        if (trace_owner_) trace_owner_->capture_gpu_completion(context.transport_trace);
        context.transport_trace.reset();
        collect_gpu_telemetry(context, active_command_context_);
        allocator_ = context.allocator;
        command_list_ = context.command_list;
        command_list5_ = context.command_list5;
        check_hr(
            allocator_->Reset(),
            "ID3D12CommandAllocator::Reset"
        );
        check_hr(
            command_list_->Reset(allocator_.Get(), nullptr),
            "ID3D12GraphicsCommandList::Reset"
        );
    }

    void execute() {
        check_hr(
            command_list_->Close(),
            "ID3D12GraphicsCommandList::Close"
        );
        auto& context = command_contexts_[active_command_context_];
        if (trace_owner_ && context.transport_trace) {
            const auto now = GetTickCount64();
            if (now - trace_calibration_tick_ >= 1000U || !trace_calibration_valid_) {
                trace_calibration_tick_ = now;
                trace_calibration_valid_ = SUCCEEDED(queue_->GetClockCalibration(
                    &trace_calibration_gpu_, &trace_calibration_cpu_));
            }
            const auto* ticks = timestamp_results_ && context.timestamp_count >= 2U
                ? timestamp_results_ + active_command_context_ * timestamps_per_context : nullptr;
            trace_owner_->trace_copy(context.transport_trace, transport_qpc(), completion_fence_.Get(),
                completion_value_ + 1U, ticks, gpu_telemetry_.timestamp_frequency,
                trace_calibration_gpu_, trace_calibration_valid_ ? trace_calibration_cpu_ : 0U);
        }
        ID3D12CommandList* lists[] = {command_list_.Get()};
        queue_->ExecuteCommandLists(1, lists);
        ++completion_value_;
        check_hr(
            queue_->Signal(completion_fence_.Get(), completion_value_),
            "ID3D12CommandQueue::Signal"
        );
        command_contexts_[active_command_context_].completion_value =
            completion_value_;
    }

    void wait_for_completion(const std::uint64_t value) {
        if (value == 0U || completion_fence_->GetCompletedValue() >= value) {
            return;
        }
        check_hr(
            completion_fence_->SetEventOnCompletion(
                value,
                completion_event_
            ),
            "ID3D12Fence::SetEventOnCompletion"
        );
        if (WaitForSingleObject(completion_event_, 5000U) != WAIT_OBJECT_0) {
            throw std::runtime_error("D3D12 completion wait timed out");
        }
    }

    void wait_gpu() {
        wait_for_completion(completion_value_);
    }

    void wait_gpu_noexcept() noexcept {
        try {
            wait_gpu();
        } catch (...) {
        }
    }

    FrameTransportReader* trace_owner_{}; // Reader outlives renderer and its mapped timestamps.
    std::array<std::shared_ptr<TransportFrameTiming>, frame_transport_slot_capacity> transport_traces_{};
    std::uint64_t trace_calibration_tick_{}, trace_calibration_gpu_{}, trace_calibration_cpu_{};
    bool trace_calibration_valid_{};
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    std::uint32_t target_width_{};
    std::uint32_t target_height_{};
    std::uint32_t target_array_size_{1U};
    std::vector<XrSwapchainImageD3D12KHR> images_;
    std::vector<XrSwapchainImageD3D12KHR> hud_images_;
    struct UnmapHudBlock {
        void operator()(HudLayerBlock* const block) const noexcept { UnmapViewOfFile(block); }
    };
    std::unique_ptr<HudLayerBlock, UnmapHudBlock> hud_block_;
    std::array<ComPtr<ID3D12Resource>, hud_layer_slot_count> hud_textures_;
    ComPtr<ID3D12Fence> hud_fence_;
    std::uint32_t hud_producer_pid_{}, hud_swapchain_id_{};
    // Cursor height as a fraction of the source image height.
    static constexpr float menu_cursor_height = 0.035F;
    std::optional<std::array<float, 2>> menu_cursor_uv_;
    std::uint64_t hud_generation_{}, hud_last_generation_{}, hud_next_open_ms_{};
    std::optional<std::uint32_t> hud_slot_, hud_last_slot_;
    std::array<CommandContext, command_context_count> command_contexts_{};
    std::size_t active_command_context_{};
    std::size_t next_command_context_{};
    ComPtr<ID3D12CommandAllocator> allocator_;
    ComPtr<ID3D12GraphicsCommandList> command_list_;
    ComPtr<ID3D12GraphicsCommandList5> command_list5_;
    ComPtr<ID3D12Fence> completion_fence_;
    std::unique_ptr<FlashCapture> flash_capture_;
    DXGI_FORMAT target_format_{};
    HANDLE completion_event_{};
    std::uint64_t completion_value_{};
    ComPtr<ID3D12QueryHeap> timestamp_query_heap_;
    ComPtr<ID3D12Resource> timestamp_readback_;
    std::uint64_t* timestamp_results_{};
    ComPtr<ID3D12QueryHeap> pipeline_statistics_query_heap_;
    ComPtr<ID3D12Resource> pipeline_statistics_readback_;
    D3D12_QUERY_DATA_PIPELINE_STATISTICS* pipeline_statistics_results_{};
    HostGpuTelemetrySnapshot gpu_telemetry_{};
    HostResourceTelemetrySnapshot resource_telemetry_{};
    ComPtr<ID3D12DescriptorHeap> rtv_heap_;
    UINT rtv_increment_{};
    ComPtr<ID3D12DescriptorHeap> srv_heap_;
    UINT srv_increment_{};
    ComPtr<ID3D12RootSignature> root_signature_;
    ComPtr<ID3D12PipelineState> projection_pipeline_;
    ComPtr<ID3D12PipelineState> mono_projection_pipeline_;
    ComPtr<ID3D12PipelineState> hud_pipeline_;
    ComPtr<ID3D12Fence> producer_fence_;
    ComPtr<ID3D12Resource> shading_rate_image_;
    std::array<ComPtr<ID3D12Resource>, frame_transport_slot_capacity>
        source_textures_{};
    std::array<ComPtr<ID3D12Resource>, 2> active_eye_textures_{};
    std::array<ComPtr<ID3D12Resource>, 2> pending_eye_textures_{};
    std::array<FrameOutputRegion, 2> pending_output_regions_{}, active_output_regions_{};
    std::array<std::uint64_t, frame_transport_slot_capacity>
        processed_slot_frame_ids_{};
    std::array<std::uint64_t, 2> pending_pair_ids_{};
    std::array<bool, 2> pending_afw_pairs_{};
    std::array<std::uint64_t, 2> pending_eye_frame_ids_{};
    std::array<std::uint64_t, 2> pending_eye_capture_qpc_{};
    std::array<std::uint64_t, 2> pending_eye_camera_refresh_qpc_{};
    std::array<std::uint64_t, 2> pending_eye_published_qpc_{};
    std::array<FrameEye, 2> pending_camera_eyes_{};
    std::array<std::uint64_t, 2> pending_camera_sequences_{};
    std::array<std::uint64_t, 2> pending_camera_render_ids_{};
    std::array<std::uint32_t, 2> pending_camera_transformed_{};
    std::array<std::uint64_t, 2> active_eye_frame_ids_{};
    std::array<std::uint64_t, 2> active_eye_capture_qpc_{};
    std::array<std::uint64_t, 2> active_eye_camera_refresh_qpc_{};
    std::array<std::uint64_t, 2> active_eye_published_qpc_{};
    std::array<FrameEye, 2> active_camera_eyes_{};
    std::array<std::uint64_t, 2> active_camera_sequences_{};
    std::array<std::uint64_t, 2> active_camera_render_ids_{};
    std::array<std::uint32_t, 2> active_camera_transformed_{};
    std::array<bool, 2> pending_eye_valid_{};
    std::array<bool, 2> active_eye_valid_{};
    std::array<bool, 2> staged_eye_valid_{};
    FoveatedOutputLayout output_layout_{};
    std::uint64_t generation_{};
    std::uint64_t last_frame_id_{};
    struct PendingAcknowledgement {
        std::uint64_t frame_id{};
        std::uint64_t completion{};
    };
    // Up to six transport slots bound outstanding source frames; leave additional
    // space for a mono-to-stereo prefix during live transitions. No allocation
    // or blocking GPU wait is needed to publish completed prefixes.
    std::array<PendingAcknowledgement, frame_transport_slot_capacity * 2U>
        pending_acknowledgements_{};
    std::size_t pending_acknowledgement_count_{};
    std::uint64_t obsolete_transport_frames_{}, transport_catchups_{}, last_transport_catchup_log_{};
    std::uint64_t active_pair_id_{};
    std::uint64_t active_transport_pair_id_{};
    std::uint64_t active_pair_promotion_qpc_{};
    std::uint64_t active_cache_revision_{};
    std::uint64_t camera_identity_traces_{};
    std::uint64_t camera_identity_faults_{};
    std::uint64_t camera_pair_promotions_{};
    std::uint32_t active_direct_slot_{};
    std::uint64_t active_direct_frame_id_{};
    std::uint64_t active_direct_last_use_completion_{};
    std::uint64_t source_release_fence_{};
    std::uint32_t source_slot_count_{};
    std::uint32_t source_width_{};
    std::uint32_t source_height_{};
    std::uint32_t source_format_{};
    std::uint32_t source_color_space_{};
    bool cache_has_frame_{};
    bool active_stereo_pair_{};
    bool active_direct_mono_{};
    bool mono_zero_copy_logged_{};
    ColorGradingSettings color_grading_{};
    VrsMode vrs_mode_{VrsMode::off};
    bool vrs_tier2_supported_{};
    QuaternionXyzw current_orientation_{0.0F, 0.0F, 0.0F, 1.0F};
    std::array<std::array<float, 4>, 2> current_fov_{};
    std::array<QuaternionXyzw, 2> pending_eye_render_orientations_{};
    std::array<QuaternionXyzw, 2> active_eye_render_orientations_{};
    std::array<QuaternionXyzw, 2>
        pending_eye_full_reprojection_orientations_{};
    std::array<QuaternionXyzw, 2>
        active_eye_full_reprojection_orientations_{};
    bool projection_mapping_enabled_{true};
    bool shared_mono_projection_{};
    Cadence stereo_cadence_{Cadence::full};
    bool afw_mode_{};
    bool dlss_fg_mode_{};
    std::array<bool,2> pending_fg_pairs_{},pending_fg_generated_{};
    bool fg_last_pair_generated_{};
    std::uint64_t fg_received_pairs_{};
};

[[nodiscard]] DXGI_FORMAT select_swapchain_format(
    const std::vector<std::int64_t>& formats
) {
    const auto first_supported = [&formats](const bool eight_bit_only) {
        for (const auto raw_format : formats) {
            const auto format = static_cast<DXGI_FORMAT>(raw_format);
            switch (format) {
            case DXGI_FORMAT_R8G8B8A8_UNORM:
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            case DXGI_FORMAT_B8G8R8A8_UNORM:
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
                return format;
            case DXGI_FORMAT_R10G10B10A2_UNORM:
            case DXGI_FORMAT_R16G16B16A16_FLOAT:
                if (!eight_bit_only) {
                    return format;
                }
                break;
            default:
                break;
            }
        }
        return DXGI_FORMAT_UNKNOWN;
    };
    if (const auto format = first_supported(true);
        format != DXGI_FORMAT_UNKNOWN) {
        return format;
    }
    if (const auto format = first_supported(false);
        format != DXGI_FORMAT_UNKNOWN) {
        return format;
    }
    throw std::runtime_error(
        "the OpenXR runtime exposes no supported D3D12 color format"
    );
}

[[nodiscard]] constexpr const char* swapchain_format_name(
    const DXGI_FORMAT format
) noexcept {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return "R8G8B8A8_UNORM_SRGB";
    case DXGI_FORMAT_B8G8R8A8_UNORM:
        return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return "B8G8R8A8_UNORM_SRGB";
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return "R10G10B10A2_UNORM";
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return "R16G16B16A16_FLOAT";
    default:
        return "other";
    }
}

[[nodiscard]] XrEnvironmentBlendMode select_blend_mode(
    const XrInstance instance,
    const XrSystemId system
) {
    std::uint32_t count{};
    check_xr(
        xrEnumerateEnvironmentBlendModes(
            instance,
            system,
            XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
            0,
            &count,
            nullptr
        ),
        "xrEnumerateEnvironmentBlendModes(count)"
    );
    std::vector<XrEnvironmentBlendMode> modes(count);
    check_xr(
        xrEnumerateEnvironmentBlendModes(
            instance,
            system,
            XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
            count,
            &count,
            modes.data()
        ),
        "xrEnumerateEnvironmentBlendModes"
    );
    const auto opaque = std::find(
        modes.begin(),
        modes.end(),
        XR_ENVIRONMENT_BLEND_MODE_OPAQUE
    );
    if (opaque != modes.end()) {
        return *opaque;
    }
    if (modes.empty()) {
        throw std::runtime_error("OpenXR returned no environment blend mode");
    }
    return modes.front();
}

[[nodiscard]] ResolutionExtent recommended_view_resolution(
    const XrInstance instance,
    const XrSystemId system
) {
    std::uint32_t count{};
    check_xr(
        xrEnumerateViewConfigurationViews(
            instance,
            system,
            XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
            0U,
            &count,
            nullptr
        ),
        "xrEnumerateViewConfigurationViews(count)"
    );
    if (count < 2U) {
        throw std::runtime_error(
            "OpenXR runtime did not expose two stereo views"
        );
    }

    std::vector<XrViewConfigurationView> views(
        count,
        XrViewConfigurationView{XR_TYPE_VIEW_CONFIGURATION_VIEW}
    );
    check_xr(
        xrEnumerateViewConfigurationViews(
            instance,
            system,
            XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
            count,
            &count,
            views.data()
        ),
        "xrEnumerateViewConfigurationViews"
    );
    return {
        views[0].recommendedImageRectWidth,
        views[0].recommendedImageRectHeight,
    };
}

}  // namespace

class OpenXrQuadCompositor::Implementation {
public:
    Implementation(
        FrameTransportReader& transport,
        const FrameTransportBlockV1& initial_frame
    )
        : transport_(transport),
          source_width_(initial_frame.width),
          source_height_(initial_frame.height) {
        // Separate optional live readout: no ControlBlock ABI change, and no
        // filesystem polling by the launcher. Only the XR thread writes it.
        if (performance_diagnostics_enabled())
            display_age_mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
            PAGE_READWRITE, 0U, sizeof(DisplayAgeLiveStatus),
            display_age_live_mapping_name);
        if (display_age_mapping_) {
            display_age_shared_ = static_cast<DisplayAgeLiveStatus*>(
                MapViewOfFile(display_age_mapping_, FILE_MAP_WRITE, 0, 0,
                    sizeof(DisplayAgeLiveStatus)));
            if (!display_age_shared_) {
                CloseHandle(display_age_mapping_);
                display_age_mapping_ = nullptr;
            } else {
                // No other valid writer is expected for this host lifetime.
                display_age_shared_->magic = display_age_live_magic;
                display_age_shared_->version = display_age_live_version;
                display_age_shared_->size = sizeof(DisplayAgeLiveStatus);
                display_age_shared_->sequence = 0;
                display_age_shared_->host_pid = GetCurrentProcessId();
                display_age_shared_->flags = 0;
                display_age_shared_->write_qpc = 0;
            }
        }
        {
            // Pair telemetry belongs to one host/compositor lifetime.  Do
            // not display the previous session's last pair while a cold
            // launch is still waiting for its first usable frame.
            ControlWriteGuard update{control_.control()};
            control_.control().submitted_pair_id = 0U;
            control_.control().left_frame_id = 0U;
            control_.control().right_frame_id = 0U;
            control_.control().left_frame_age_microseconds = 0U;
            control_.control().right_frame_age_microseconds = 0U;
            control_.control().stale_eye_reuse_count = 0U;
            control_.control().render_width = source_width_;
            control_.control().render_height = source_height_;
        }
        instance_ = create_instance(&win32_time_extension_enabled_);
        if (win32_time_extension_enabled_) {
            PFN_xrVoidFunction proc{};
            const auto result = xrGetInstanceProcAddr(instance_,
                "xrConvertTimeToWin32PerformanceCounterKHR", &proc);
            if (XR_SUCCEEDED(result) && proc) {
                xr_time_to_qpc_ = reinterpret_cast<
                    PFN_xrConvertTimeToWin32PerformanceCounterKHR>(proc);
            }
        }
        std::cout << "OpenXR XrTime/QPC conversion: "
                  << (xr_time_to_qpc_ ? "enabled" : "unavailable")
                  << " (predicted display age omitted when unavailable)\n" << std::flush;
        XrInstanceProperties properties{XR_TYPE_INSTANCE_PROPERTIES};
        check_xr(
            xrGetInstanceProperties(instance_, &properties),
            "xrGetInstanceProperties"
        );
        std::cout << "OpenXR runtime: " << properties.runtimeName << " "
                  << XR_VERSION_MAJOR(properties.runtimeVersion) << "."
                  << XR_VERSION_MINOR(properties.runtimeVersion) << "."
                  << XR_VERSION_PATCH(properties.runtimeVersion) << "\n";

        system_ = get_hmd_system(instance_);
        XrSystemProperties system_properties{XR_TYPE_SYSTEM_PROPERTIES};
        check_xr(
            xrGetSystemProperties(instance_, system_, &system_properties),
            "xrGetSystemProperties"
        );
        system_properties_ = system_properties;
        std::cout << "OpenXR system:  " << system_properties.systemName
                  << "\n";

        const auto requirements = get_requirements(instance_, system_);
        const auto producer_adapter = transport_luid(initial_frame);
        if (!luid_equal(requirements.adapterLuid, producer_adapter)) {
            throw std::runtime_error(
                "FH6 renders on adapter " + luid_text(producer_adapter) +
                " but the OpenXR runtime requires " +
                luid_text(requirements.adapterLuid)
            );
        }
        adapter_luid_ = requirements.adapterLuid;
        create_device(requirements);
        create_session();
        create_space();
        blend_mode_ = select_blend_mode(instance_, system_);
        frame_token_ = CreateSemaphoreW(
            nullptr,
            0,
            4,
            default_frame_token_name
        );
        if (frame_token_ == nullptr) {
            std::cout << "frame pacing:  named token unavailable (error="
                      << GetLastError() << "); timer fallback remains active\n";
        } else {
            drain_frame_tokens();
            std::cout << "frame pacing:  OpenXR frame-token synchronization ready\n";
        }
        static_cast<void>(initial_frame);
        create_swapchain(system_properties_);
    }

    ~Implementation() {
        mod_menu_.reset();
        profile_overlay_.reset();
        if (display_age_shared_) {
            UnmapViewOfFile(display_age_shared_);
            display_age_shared_ = nullptr;
        }
        if (display_age_mapping_) {
            CloseHandle(display_age_mapping_);
            display_age_mapping_ = nullptr;
        }
        {
            ControlWriteGuard update{control_.control()};
            control_.control().runtime_state = static_cast<std::uint32_t>(
                RuntimeState::stopped
            );
        }
        renderer_.reset();
        if (hud_swapchain_ != XR_NULL_HANDLE) {
            xrDestroySwapchain(hud_swapchain_);
        }
        if (swapchain_ != XR_NULL_HANDLE) {
            xrDestroySwapchain(swapchain_);
        }
        if (view_space_ != XR_NULL_HANDLE) {
            xrDestroySpace(view_space_);
        }
        if (local_space_ != XR_NULL_HANDLE) {
            xrDestroySpace(local_space_);
        }
        if (session_ != XR_NULL_HANDLE) {
            xrDestroySession(session_);
        }
        if (instance_ != XR_NULL_HANDLE) {
            xrDestroyInstance(instance_);
        }
        if (frame_token_ != nullptr) {
            CloseHandle(frame_token_);
        }
    }

    void run(const CompositorOptions& options) {
        // FH6 raises its render workers above ordinary foreground priority.
        // Keep the xrWaitFrame/token-release loop in Windows' multimedia
        // scheduler so those workers cannot delay the HMD presentation clock.
        const FrameThreadScheduling frame_thread_scheduling;
        std::cout
            << "camera keys:   hold Shift+Alt with W/S forward/back, "
               "A/D left/right, Q/E down/up\n";
        if (options.camera_test_yaw_sweep_degrees > 0.0F) {
            std::cout
                << "camera test:   +/-"
                << options.camera_test_yaw_sweep_degrees
                << " degree yaw sweep for "
                << options.camera_test_yaw_sweep_seconds
                << " seconds\n"
                << std::flush;
        }
        std::uint64_t rendered_frames{};
        std::uint64_t fg_phase_tick{}, fg_phase_last_producer_pair{};
        wchar_t fg_phase_setting[8]{};
        const auto fg_phase_setting_len = GetEnvironmentVariableW(
            L"XRFB_FG_PHASE_DIAG", fg_phase_setting,
            static_cast<DWORD>(std::size(fg_phase_setting)));
        const bool fg_phase_enabled = performance_diagnostics_enabled() && (fg_phase_setting_len == 0U ||
            (fg_phase_setting_len < std::size(fg_phase_setting) &&
             fg_phase_setting[0] != L'0'));
        std::cout << "OpenXR all-mode display-age instrumentation: "
                  << (fg_phase_enabled ? "enabled" : "disabled")
                  << " (capture and camera-refresh are distinct; neither is confirmed world sample)\n"
                  << std::flush;
        const bool fg_late_latch_enabled =
            GetEnvironmentVariableW(L"XRFB_DISABLE_FG_LATE_LATCH", nullptr, 0) == 0U;
        std::uint64_t fg_late_latch_checks{}, fg_late_latch_promotions{};
        std::uint64_t fg_late_latch_after_swapchain_promotions{};
        std::uint64_t fg_late_latch_event_hits{}, fg_late_latch_last_report{};
        std::cout << "AFR DLSS-FG push/late-latch: "
                  << (fg_late_latch_enabled ? "enabled" : "disabled by environment")
                  << "; frame ingestion remains renderer-queue owned\n" << std::flush;
        std::optional<std::chrono::steady_clock::time_point>
            camera_test_started;
        std::optional<std::chrono::steady_clock::time_point>
            previous_frame_started;
        bool camera_test_completed{};
        while (!exit_requested_) {
            if (transport_.producer_exited()) {
                std::cout << "FH6 exited; closing the OpenXR session\n" << std::flush;
                exit_requested_ = true;
                break;
            }
            const auto loop_started = (performance_diagnostics_enabled() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{});
            poll_events();
            ControlBlockV1 requested_control{};
            const auto has_requested_control = try_read_control_snapshot(
                control_.control(),
                requested_control
            );
            if (has_requested_control &&
                (requested_control.flags & static_cast<std::uint32_t>(
                    ControlFlags::shutdown_requested
                )) != 0U) {
                exit_requested_ = true;
                break;
            }
            const auto source_resolution_changed =
                refresh_source_resolution();
            if (source_resolution_changed ||
                (has_requested_control &&
                 swapchain_settings_changed(requested_control))) {
                recreate_swapchain();
            }
            if (has_requested_control) {
                update_hud_toggle(requested_control.hud_layer != 0U);
                renderer_->set_color_controls(requested_control);
            }
            if (!session_running_) {
                std::this_thread::sleep_for(
                    std::chrono::milliseconds{10}
                );
                continue;
            }

            XrFrameWaitInfo wait_info{XR_TYPE_FRAME_WAIT_INFO};
            XrFrameState frame_state{XR_TYPE_FRAME_STATE};
            const auto wait_frame_started = (performance_diagnostics_enabled() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{});
            const auto pre_wait_microseconds = elapsed_microseconds(
                loop_started
            );
            check_xr(
                xrWaitFrame(session_, &wait_info, &frame_state),
                "xrWaitFrame"
            );
            const auto frame_cpu_started = std::chrono::steady_clock::now();
            HostFgPhaseRow fg_phase{};
            const bool fg_host_delay_active =
                current_game_state_ == GameState::driving &&
                requested_control.render_mode == static_cast<std::uint32_t>(
                    RenderMode::alternate_stereo_dlss_fg) &&
                frame_state.shouldRender != XR_FALSE &&
                (requested_control.runtime_setting_flags & static_cast<std::uint32_t>(
                    RuntimeSettingFlags::sync_fps)) != 0U &&
                fg_late_latch_enabled;
            const bool mfg4=requested_control.abi_minor>=68U &&
                requested_control.render_mode==static_cast<std::uint32_t>(
                    RenderMode::alternate_stereo_dlss_fg) &&
                requested_control.dlss_fg_multiplier==4U;
            const auto host_max_wait_ms = fg_host_delay_active && !mfg4
                ? fg_host_max_wait_ms
                : 0U;
            bool early_token_released = false;
            // Detailed display-age collection is startup-only, including live status.
            const bool trace_display_phase =
                performance_diagnostics_enabled() && current_game_state_ == GameState::driving;
            const bool trace_fg_phase = trace_display_phase &&
                requested_control.render_mode == static_cast<std::uint32_t>(
                    RenderMode::alternate_stereo_dlss_fg);
            if (trace_display_phase) {
                fg_phase.xr_tick = ++fg_phase_tick;
                fg_phase.render_mode = requested_control.render_mode;
                fg_phase.frame_should_render = frame_state.shouldRender != XR_FALSE ? 1U : 0U;
                fg_phase.configured_host_delay_ms = host_max_wait_ms;
                fg_phase.wait_return_qpc = transport_qpc();
                fg_phase.predicted_display_time = static_cast<std::uint64_t>(
                    frame_state.predictedDisplayTime);
                fg_phase.predicted_period_xrtime = static_cast<std::uint64_t>(
                    frame_state.predictedDisplayPeriod);
                if (xr_time_to_qpc_) {
                    LARGE_INTEGER predicted{};
                    if (XR_SUCCEEDED(xr_time_to_qpc_(instance_,
                            frame_state.predictedDisplayTime, &predicted)) &&
                        predicted.QuadPart > 0) {
                        fg_phase.xr_time_conversion_valid = 1U;
                        fg_phase.predicted_display_qpc =
                            static_cast<std::uint64_t>(predicted.QuadPart);
                    }
                }
            }
            const auto wait_frame_microseconds = elapsed_microseconds(
                wait_frame_started
            );
            const auto frame_interval_microseconds =
                previous_frame_started.has_value()
                    ? elapsed_microseconds(*previous_frame_started)
                    : 0U;
            previous_frame_started = frame_cpu_started;
            if (frame_state.predictedDisplayPeriod > 0) {
                const auto refresh_millihz = static_cast<std::uint32_t>(
                    std::llround(
                        1.0e12 /
                        static_cast<double>(
                            frame_state.predictedDisplayPeriod
                        )
                    )
                );
                const auto full_afr = is_alternate_stereo(requested_control.render_mode) &&
                    requested_control.cadence == static_cast<std::uint32_t>(
                        Cadence::full
                    );
                ControlWriteGuard timing_update{control_.control()};
                control_.control().hmd_refresh_millihz = refresh_millihz;
                control_.control().target_app_fps_millihz = full_afr
                    ? refresh_millihz * 2U
                    : (mfg4 ? refresh_millihz / 2U : refresh_millihz);
            }
            if (options.camera_test_yaw_sweep_degrees > 0.0F &&
                !camera_test_started.has_value()) {
                camera_test_started = std::chrono::steady_clock::now();
            }
            auto test_yaw = options.camera_test_yaw_sweep_degrees;
            if (camera_test_started.has_value()) {
                const auto elapsed = std::chrono::steady_clock::now() -
                    *camera_test_started;
                if (elapsed >= std::chrono::seconds{
                        options.camera_test_yaw_sweep_seconds
                    }) {
                    test_yaw = 0.0F;
                    if (!camera_test_completed) {
                        std::cout
                            << "camera test:   complete; live 6DoF active\n"
                            << std::flush;
                        camera_test_completed = true;
                    }
                }
            }
            const auto tracking_started = (performance_diagnostics_enabled() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{});
            publish_tracking(
                frame_state.predictedDisplayTime,
                test_yaw
            );
            const auto tracking_microseconds = elapsed_microseconds(
                tracking_started
            );
            renderer_->acknowledge_completed_transport(transport_);
            std::array<std::array<float, 4>, 2> current_fov{};
            for (std::size_t eye{}; eye < current_fov.size(); ++eye) {
                current_fov[eye] = {
                    located_views_[eye].fov.angleLeft,
                    located_views_[eye].fov.angleRight,
                    located_views_[eye].fov.angleUp,
                    located_views_[eye].fov.angleDown,
                };
            }
            const auto shared_mono_projection =
                current_game_state_ == GameState::driving &&
                requested_control.render_mode == static_cast<std::uint32_t>(
                    RenderMode::mono
                );
            renderer_->set_render_options(
                // The DXGI proxy applies VRS to FH6's expensive render passes.
                // Applying it again to this final copy/reprojection pass saves
                // almost no time and compounds the visible coarse shading.
                VrsMode::off,
                current_relative_orientation_,
                current_fov,
                current_game_state_ == GameState::driving,
                shared_mono_projection,
                static_cast<Cadence>(requested_control.cadence),
                requested_control.render_mode == static_cast<std::uint32_t>(
                    RenderMode::alternate_frame_warping),
                requested_control.render_mode == static_cast<std::uint32_t>(
                    RenderMode::alternate_stereo_dlss_fg) && current_game_state_ == GameState::driving
            );
            XrFrameBeginInfo begin_info{XR_TYPE_FRAME_BEGIN_INFO};
            const auto begin_frame_started = (performance_diagnostics_enabled() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{});
            check_xr(
                xrBeginFrame(session_, &begin_info),
                "xrBeginFrame"
            );
            const auto begin_frame_microseconds = elapsed_microseconds(
                begin_frame_started
            );

            FrameTransportBlockV1 transport_frame{};
            const auto has_transport_frame = transport_.try_snapshot(transport_frame);
            const auto transport_snapshot_qpc = transport_qpc();
            if (trace_display_phase) {
                fg_phase.snapshot_qpc = transport_snapshot_qpc;
                if (has_transport_frame) {
                    fg_phase.generation = transport_frame.resource_generation;
                }
            }
            if (trace_fg_phase) {
                if (has_transport_frame) {
                    const auto initial = latest_published_fg_pair(transport_frame);
                    fg_phase.initial_available_pair = initial.pair;
                    fg_phase.initial_published_qpc = initial.published_qpc;
                    if (transport_frame.latest_slot < transport_frame.slot_count) {
                        const auto slot = transport_frame.latest_slot;
                        fg_phase.initial_latest_capture_qpc = transport_frame.slot_capture_qpc[slot];
                        fg_phase.initial_latest_slot_pair = transport_frame.slot_pair_ids[slot];
                    }
                }
            }
            if (has_transport_frame && transport_frame.state == static_cast<std::uint32_t>(
                    FrameTransportState::configuring)) {
                renderer_->retire_source_generation(transport_frame, transport_);
            }
            const auto active_mfg_pair_at_frame_start=renderer_->active_pair_id();
            if (has_transport_frame &&
                transport_frame.state == static_cast<std::uint32_t>(
                    FrameTransportState::ready
                )) {
                if (!luid_equal(
                        adapter_luid_,
                        transport_luid(transport_frame)
                    )) {
                    throw std::runtime_error(
                        "FH6 changed to a GPU that does not match OpenXR"
                    );
                }
                const auto transport_started =
                    (performance_diagnostics_enabled() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{});
                renderer_->update_frame(
                    transport_frame, transport_,
                    frame_buffering_enabled(requested_control), transport_snapshot_qpc
                );
                if (performance_diagnostics_enabled()) {
                    ControlWriteGuard timing_update{control_.control()};
                    control_.control().transport_copy_microseconds =
                        elapsed_microseconds(transport_started);
                }
                publish_frame_telemetry(transport_frame);
            }

            // FG-only late selection. The producer's event-driven receiver
            // observes publication while xrWaitFrame is blocked. The D3D12
            // source copy STILL occurs on this thread: renderer and its
            // command allocators are deliberately not shared across threads.
            // Always re-read the seqlock transport immediately before a copy,
            // since a receiver snapshot alone does not pin a shared slot.
            const bool fg_late_latch = fg_late_latch_enabled &&
                current_game_state_ == GameState::driving &&
                requested_control.render_mode == static_cast<std::uint32_t>(
                    RenderMode::alternate_stereo_dlss_fg);
            const auto select_late_fg_pair = [&] (
                const bool after_swapchain_wait, const bool force_snapshot = false) {
                if (!fg_late_latch || (mfg4 &&
                    renderer_->active_pair_id()!=active_mfg_pair_at_frame_start)) return;
                ++fg_late_latch_checks;
                FrameTransportBlockV1 pushed{};
                std::uint64_t push_observed_qpc{};
                const bool pushed_ahead =
                    transport_.try_push_snapshot(pushed, push_observed_qpc) &&
                    pushed.produced_frame_id > transport_frame.produced_frame_id;
                if (pushed_ahead) ++fg_late_latch_event_hits;
                // The receiver mailbox drives the pre-render readiness check.
                // The second check after the swapchain wait deliberately polls
                // as a fallback for coalesced or late Windows notifications.
                if (!after_swapchain_wait && !force_snapshot && !pushed_ahead &&
                    renderer_->has_stereo_pair()) return;
                FrameTransportBlockV1 current{};
                // Snapshot is authoritative, not the auto-reset event. This
                // direct read also covers events coalesced by Windows.
                if (!transport_.try_snapshot(current) ||
                    current.state != static_cast<std::uint32_t>(FrameTransportState::ready) ||
                    current.produced_frame_id == 0U ||
                    !luid_equal(adapter_luid_, transport_luid(current)) ||
                    (transport_frame.resource_generation != 0U &&
                     current.resource_generation != transport_frame.resource_generation))
                    return;
                const auto before = renderer_->active_pair_id();
                const auto selected_qpc = transport_qpc();
                renderer_->update_frame(current, transport_,
                    frame_buffering_enabled(requested_control), selected_qpc);
                if (before != renderer_->active_pair_id()) {
                    ++fg_late_latch_promotions;
                    if (after_swapchain_wait) ++fg_late_latch_after_swapchain_promotions;
                    publish_frame_telemetry(current);
                }
                transport_frame = current;
                const auto now = GetTickCount64();
                if (performance_diagnostics_enabled() && now - fg_late_latch_last_report >= 5000U) {
                    fg_late_latch_last_report = now;
                    std::cout << "AFR DLSS-FG late-latch checks=" << fg_late_latch_checks
                              << " promotions=" << fg_late_latch_promotions
                              << " afterSwapchain=" << fg_late_latch_after_swapchain_promotions
                              << " eventAhead=" << fg_late_latch_event_hits
                              << " pushWorker=" << transport_.push_receiver_active()
                              << '\n' << std::flush;
                }
            };
            // Adaptive host selection: snapshot the latest COMPLETE published
            // stereo pair *before* releasing the next FH6 token. The previous
            // comparison to the last-submitted pair allowed an already-available
            // pair to satisfy the wait immediately, trapping the host one frame
            // behind. Zero remains the original token-release/render path.
            if (host_max_wait_ms != 0U) {
                FrameTransportBlockV1 wait_start{};
                const auto has_wait_start = transport_.try_snapshot(wait_start);
                const auto baseline_snapshot_qpc = transport_qpc();
                const bool valid_wait_start = has_wait_start &&
                    wait_start.resource_generation != 0U &&
                    wait_start.state == static_cast<std::uint32_t>(
                        FrameTransportState::ready) &&
                    luid_equal(adapter_luid_, transport_luid(wait_start)) &&
                    (transport_frame.resource_generation == 0U ||
                     wait_start.resource_generation == transport_frame.resource_generation);
                const auto baseline_published = valid_wait_start
                    ? latest_published_fg_pair(wait_start) : FgPublishedPair{};
                const auto generation = valid_wait_start
                    ? wait_start.resource_generation : 0U;
                const auto baseline = baseline_published.pair;
                if (trace_fg_phase) {
                    fg_phase.adaptive_baseline_pair = baseline;
                    fg_phase.adaptive_baseline_snapshot_qpc = baseline_snapshot_qpc;
                    fg_phase.adaptive_baseline_published_qpc = baseline_published.published_qpc;
                }
                // Capture the receiver revision before waking FH6. Any
                // publication racing with the snapshot is still caught by the
                // authoritative snapshot checked at the top of the loop.
                auto revision = transport_.push_revision();
                release_frame_tokens(requested_control);
                early_token_released = true;
                if (trace_fg_phase) {
                    fg_phase.early_token_release_qpc = transport_qpc();
                    fg_phase.delay_begin_qpc = transport_qpc();
                    fg_phase.adaptive_wait_begin_qpc = fg_phase.delay_begin_qpc;
                }
                // XR frame period is nanoseconds. Reserve at least 4ms after
                // the wait for host rendering, copies and runtime submission.
                // This is a safety HEURISTIC, not a measured XR GPU deadline.
                auto deadline = frame_cpu_started +
                    std::chrono::milliseconds{host_max_wait_ms};
                if (frame_state.predictedDisplayPeriod > 0) {
                    const auto period = std::chrono::nanoseconds{
                        frame_state.predictedDisplayPeriod};
                    const auto safe_duration = period > std::chrono::milliseconds{4}
                        ? period - std::chrono::milliseconds{4}
                        : std::chrono::nanoseconds{0};
                    deadline = (std::min)(deadline,
                        frame_cpu_started + safe_duration);
                }
                bool found_new_pair{};
                bool generation_changed{};
                bool waited_for_event{};
                std::uint64_t arrived_pair{};
                std::uint32_t wakeups{};
                // An unreadable or changed generation must not start a wait
                // with baseline=0: that reproduces the premature-exit bug.
                // The ordinary late-latch selection below still runs.
                if (valid_wait_start) {
                    // The authoritative shared-memory snapshot is rechecked
                    // on every wake; the mailbox is only a notification source.
                    for (;;) {
                        FrameTransportBlockV1 current{};
                        if (transport_.try_snapshot(current)) {
                            if (current.resource_generation != generation) {
                                generation_changed = true;
                                break;
                            }
                            if (current.state == static_cast<std::uint32_t>(
                                    FrameTransportState::ready) &&
                                luid_equal(adapter_luid_, transport_luid(current))) {
                                const auto published = latest_published_fg_pair(current);
                                if (published.pair > baseline) {
                                    found_new_pair = true;
                                    arrived_pair = published.pair;
                                    break;
                                }
                            }
                        }
                        if (std::chrono::steady_clock::now() >= deadline) break;
                        waited_for_event = true;
                        if (transport_.wait_for_push_update(revision, deadline))
                            ++wakeups;
                    }
                }
                if (trace_fg_phase) {
                    fg_phase.adaptive_arrived_pair = arrived_pair;
                    fg_phase.adaptive_wakeups = wakeups;
                    fg_phase.adaptive_wait_result = !valid_wait_start ? 4U :
                        generation_changed ? 5U :
                        found_new_pair ? (waited_for_event ? 2U : 1U) : 3U;
                    fg_phase.delay_end_qpc = transport_qpc();
                    fg_phase.adaptive_wait_end_qpc = fg_phase.delay_end_qpc;
                }
            }
            // Force a fresh authoritative snapshot after adaptive wake. The
            // normal no-push fast path could otherwise skip an arrived pair.
            select_late_fg_pair(false, host_max_wait_ms != 0U);

            XrCompositionLayerProjection projection{
                XR_TYPE_COMPOSITION_LAYER_PROJECTION,
            };
            XrCompositionLayerQuad menu_quad{
                XR_TYPE_COMPOSITION_LAYER_QUAD,
            };
            XrCompositionLayerQuad hud_quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
            std::array<XrCompositionLayerProjectionView, 2>
                projection_views{
                    XrCompositionLayerProjectionView{
                        XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW,
                    },
                    XrCompositionLayerProjectionView{
                        XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW,
                    },
                };
            std::array<
                const XrCompositionLayerBaseHeader*,
                5U
            > layers{};
            std::uint32_t layer_count{};
            std::uint32_t swapchain_wait_microseconds{};
            const auto stereo_required = current_game_state_ ==
                    GameState::driving &&
                is_alternating_stereo(requested_control.render_mode);
            const bool hud_shown = requested_control.hud_layer != 0U && hud_visible_ && hud_pose_valid_ &&
                current_game_state_ == GameState::driving &&
                renderer_->update_hud_layer(transport_frame.producer_pid, transport_frame.swapchain_id);
            if (frame_state.shouldRender != XR_FALSE &&
                (stereo_required
                    ? renderer_->has_stereo_pair()
                    : renderer_->has_frame()) &&
                views_valid_) {
                std::uint32_t image_index{};
                const auto swapchain_wait_started =
                    (performance_diagnostics_enabled() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{});
                XrSwapchainImageAcquireInfo acquire{
                    XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO,
                };
                check_xr(
                    xrAcquireSwapchainImage(
                        swapchain_,
                        &acquire,
                        &image_index
                    ),
                    "xrAcquireSwapchainImage"
                );
                XrSwapchainImageWaitInfo image_wait{
                    XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO,
                };
                image_wait.timeout = XR_INFINITE_DURATION;
                check_xr(
                    xrWaitSwapchainImage(swapchain_, &image_wait),
                    "xrWaitSwapchainImage"
                );
                std::optional<std::uint32_t> hud_image_index;
                if (hud_shown) {
                    check_xr(
                        xrAcquireSwapchainImage(hud_swapchain_, &acquire, &hud_image_index.emplace()),
                        "xrAcquireSwapchainImage(HUD)"
                    );
                    check_xr(
                        xrWaitSwapchainImage(hud_swapchain_, &image_wait),
                        "xrWaitSwapchainImage(HUD)"
                    );
                }
                swapchain_wait_microseconds = elapsed_microseconds(
                    swapchain_wait_started
                );
                // xrAcquire/WaitSwapchainImage can block while a newer FG
                // pair completes. Latch again immediately before submitting
                // the projection, rather than waiting for the next XR tick.
                select_late_fg_pair(true);
                if (trace_fg_phase) {
                    FrameTransportBlockV1 at_commit{};
                    if (transport_.try_snapshot(at_commit) &&
                        at_commit.resource_generation == fg_phase.generation) {
                        fg_phase.commit_snapshot_qpc = transport_qpc();
                        const auto ready = latest_published_fg_pair(at_commit);
                        fg_phase.commit_available_pair = ready.pair;
                        fg_phase.commit_published_qpc = ready.published_qpc;
                    }
                }
                if (trace_display_phase) {
                    fg_phase.selected_qpc = transport_qpc();
                    fg_phase.selected_producer_pair = renderer_->active_transport_pair_id();
                    fg_phase.selected_cache_revision = renderer_->active_pair_id();
                    fg_phase.selected_left_frame = renderer_->active_eye_frame_id(0U);
                    fg_phase.selected_right_frame = renderer_->active_eye_frame_id(1U);
                    fg_phase.selected_left_capture_qpc = renderer_->active_eye_capture_qpc(0U);
                    fg_phase.selected_right_capture_qpc = renderer_->active_eye_capture_qpc(1U);
                    fg_phase.selected_left_camera_refresh_qpc =
                        renderer_->active_eye_camera_refresh_qpc(0U);
                    fg_phase.selected_right_camera_refresh_qpc =
                        renderer_->active_eye_camera_refresh_qpc(1U);
                    fg_phase.selected_published_qpc = renderer_->active_pair_published_qpc();
                    if (trace_fg_phase) {
                        fg_phase.newest_pair_missed = fg_phase.commit_available_pair >
                            fg_phase.selected_producer_pair ? 1U : 0U;
                        fg_phase.producer_pair_reused =
                            fg_phase.selected_producer_pair != 0U &&
                            fg_phase.selected_producer_pair == fg_phase_last_producer_pair ? 1U : 0U;
                    }
                }
                const auto render_started = (performance_diagnostics_enabled() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{});
                auto submitted_views = located_views_;
                if (shared_mono_projection) {
                    for (auto& view : submitted_views) view.fov = renderer_->shared_mono_fov();
                }
                renderer_->set_menu_cursor(
                    current_game_state_ != GameState::driving &&
                            !(mod_menu_ && mod_menu_->is_open())
                        ? menu_cursor_.query(transport_frame.producer_pid)
                        : std::nullopt
                );
                renderer_->render(image_index, submitted_views,
                    frame_state.predictedDisplayTime, hud_image_index);
                if (trace_display_phase) {
                    fg_phase.render_return_qpc = transport_qpc();
                    fg_phase.projection_submit_qpc = fg_phase.render_return_qpc;
                    fg_phase.projection_fence_value = renderer_->projection_completion_value();
                    fg_phase.submitted = fg_phase.selected_left_frame != 0U ? 1U : 0U;
                    fg_phase.stereo = shared_mono_projection ? 0U : 1U;
                    if (fg_phase.submitted) {
                        ProjectionFenceTimingRow fence_row{};
                        fence_row.fence = renderer_->projection_completion_fence();
                        fence_row.completion = fg_phase.projection_fence_value;
                        fence_row.xr_tick = fg_phase.xr_tick;
                        fence_row.render_mode = fg_phase.render_mode;
                        fence_row.predicted_display_qpc = fg_phase.predicted_display_qpc;
                        fence_row.projection_submit_qpc = fg_phase.projection_submit_qpc;
                        const auto l = fg_phase.selected_left_capture_qpc;
                        const auto r = fg_phase.selected_right_capture_qpc;
                        fence_row.source_capture_qpc = l && r ? (std::min)(l, r) : 0U;
                        const auto lc = fg_phase.selected_left_camera_refresh_qpc;
                        const auto rc = fg_phase.selected_right_camera_refresh_qpc;
                        fence_row.source_camera_qpc = lc && rc ? (std::min)(lc, rc) : 0U;
                        transport_.trace_projection_completion(std::move(fence_row));
                    }
                }
                if (performance_diagnostics_enabled()) {
                    ControlWriteGuard timing_update{control_.control()};
                    control_.control().compositor_render_microseconds =
                        elapsed_microseconds(render_started);
                }
                XrSwapchainImageReleaseInfo release{
                    XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO,
                };
                check_xr(
                    xrReleaseSwapchainImage(swapchain_, &release),
                    "xrReleaseSwapchainImage"
                );
                if (trace_display_phase) fg_phase.release_swapchain_qpc = transport_qpc();
                if (hud_image_index) {
                    check_xr(
                        xrReleaseSwapchainImage(hud_swapchain_, &release),
                        "xrReleaseSwapchainImage(HUD)"
                    );
                }

                if (current_game_state_ == GameState::driving) {
                    const auto mono_fov = shared_mono_projection
                        ? renderer_->shared_mono_fov()
                        : XrFovf{};
                    for (std::size_t eye{};
                         eye < projection_views.size();
                         ++eye) {
                        auto& view = projection_views[eye];
                        view.pose = located_views_[eye].pose;
                        view.fov = shared_mono_projection
                            ? mono_fov
                            : located_views_[eye].fov;
                        view.subImage.swapchain = swapchain_;
                        view.subImage.imageRect.extent = {
                            static_cast<std::int32_t>(swapchain_width_),
                            static_cast<std::int32_t>(swapchain_height_),
                        };
                        view.subImage.imageArrayIndex =
                            applied_projection_array_size_ == 1U
                            ? 0U
                            : static_cast<std::uint32_t>(eye);
                    }
                    projection.space = local_space_;
                    projection.viewCount = static_cast<std::uint32_t>(
                        projection_views.size()
                    );
                    projection.views = projection_views.data();
                    layers[layer_count++] = reinterpret_cast<
                        const XrCompositionLayerBaseHeader*
                    >(&projection);
                    if (hud_image_index) {
                        hud_quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                            XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
                        hud_quad.space = local_space_;
                        hud_quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                        hud_quad.subImage.swapchain = hud_swapchain_;
                        hud_quad.subImage.imageRect.extent = {
                            static_cast<std::int32_t>(hud_texture_size),
                            static_cast<std::int32_t>(hud_texture_size),
                        };
                        hud_quad.pose = hud_pose_;
                        hud_quad.size = {
                            requested_control.hud_layer_width_m,
                            requested_control.hud_layer_width_m / std::max(0.1F, renderer_->source_aspect()),
                        };
                        layers[layer_count++] = reinterpret_cast<
                            const XrCompositionLayerBaseHeader*
                        >(&hud_quad);
                    }
                } else {
                    const auto width_m =
                        2.8F * current_menu_scale_ / 0.5F;
                    const auto height_m =
                        width_m / renderer_->source_aspect();
                    menu_quad.space = local_space_;
                    menu_quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                    menu_quad.subImage.swapchain = swapchain_;
                    menu_quad.subImage.imageRect.extent = {
                        static_cast<std::int32_t>(swapchain_width_),
                        static_cast<std::int32_t>(swapchain_height_),
                    };
                    menu_quad.subImage.imageArrayIndex = 0U;
                    menu_quad.pose = menu_screen_pose_;
                    menu_quad.size = {width_m, height_m};
                    layers[layer_count++] = reinterpret_cast<
                        const XrCompositionLayerBaseHeader*
                    >(&menu_quad);
                }
                ++rendered_frames;
            }

            // Publish copies that finished while the compositor was prepared,
            // before waking the producer to reuse their transport slots.
            renderer_->acknowledge_completed_transport(transport_);
            // Keep FH6 asleep until the transport copy and compositor pass have
            // been submitted.  FH6 uses a high-priority D3D12 queue; waking
            // it before renderer_->render() lets its next frame jump ahead
            // of the XR work and makes the runtime miss otherwise idle GPU
            // deadlines.  The transport acknowledgement remains fence-based,
            // so the producer still cannot overwrite an in-flight source.
            if (!early_token_released) {
                release_frame_tokens(requested_control);
                if (trace_fg_phase) fg_phase.end_token_release_qpc = transport_qpc();
            }
            publish_submission_telemetry(
                layer_count != 0U,
                stereo_required
            );
            publish_renderer_telemetry();

            if (frame_state.shouldRender != XR_FALSE &&
                has_requested_control && !profile_overlay_disabled_) {
                const auto instructions = profile_instruction_text(requested_control);
                if (!instructions.empty()) {
                    try {
                        if (!profile_overlay_) {
                            profile_overlay_ = std::make_unique<ProfileInstructionOverlay>(
                                session_, device_.Get(), queue_.Get());
                        }
                        const auto* overlay_layer = profile_overlay_->layer(instructions, view_space_);
                        layers[layer_count++] = overlay_layer;
                    } catch (const std::exception& error) {
                        profile_overlay_disabled_ = true;
                        std::cout << "Profile instructions unavailable in headset: "
                            << error.what() << "; use launcher instructions\n" << std::flush;
                    }
                }
            }

            if (frame_state.shouldRender != XR_FALSE && !mod_menu_disabled_) {
                try {
                    if (!mod_menu_) {
                        mod_menu_ = std::make_unique<mod_menu::VrModMenu>();
                        std::cout << "VR mod menu: press the key left of 1 (` / ~) in game to open" << std::endl;
                    }
                    mod_menu_->frame(session_, device_.Get(), queue_.Get(), local_space_,
                        last_head_pose_, layers.data(), layer_count,
                        static_cast<std::uint32_t>(layers.size()));
                } catch (const std::exception& error) {
                    mod_menu_disabled_ = true;
                    mod_menu_.reset();
                    std::cout << "VR mod menu disabled: " << error.what() << std::endl;
                }
            }

            XrFrameEndInfo end_info{XR_TYPE_FRAME_END_INFO};
            end_info.displayTime = frame_state.predictedDisplayTime;
            end_info.environmentBlendMode = blend_mode_;
            end_info.layerCount = layer_count;
            end_info.layers = layer_count == 0U ? nullptr : layers.data();
            if (trace_display_phase) fg_phase.end_frame_begin_qpc = transport_qpc();
            const auto end_frame_started = (performance_diagnostics_enabled() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{});
            check_xr(
                xrEndFrame(session_, &end_info),
                "xrEndFrame"
            );
            const auto end_frame_microseconds = elapsed_microseconds(
                end_frame_started
            );
            if (trace_display_phase) {
                fg_phase.end_frame_return_qpc = transport_qpc();
                if (fg_phase_enabled) transport_.trace_fg_phase(fg_phase);
                publish_display_age_live(fg_phase);
                if (trace_fg_phase && fg_phase.submitted && fg_phase.selected_producer_pair)
                    fg_phase_last_producer_pair = fg_phase.selected_producer_pair;
            }
            // xrEndFrame can give submitted GPU work time to complete. Publish
            // now rather than retaining slots across the next xrWaitFrame.
            renderer_->acknowledge_completed_transport(transport_);
            if (performance_diagnostics_enabled()) {
                ControlWriteGuard timing_update{control_.control()};
                control_.control().openxr_frame_cpu_microseconds =
                    elapsed_microseconds(frame_cpu_started);
                control_.control().openxr_pre_wait_cpu_microseconds =
                    pre_wait_microseconds;
                control_.control().openxr_wait_frame_cpu_microseconds =
                    wait_frame_microseconds;
                control_.control().openxr_tracking_cpu_microseconds =
                    tracking_microseconds;
                control_.control().openxr_begin_frame_cpu_microseconds =
                    begin_frame_microseconds;
                control_.control().openxr_swapchain_wait_cpu_microseconds =
                    swapchain_wait_microseconds;
                control_.control().openxr_end_frame_cpu_microseconds =
                    end_frame_microseconds;
                control_.control().openxr_frame_interval_microseconds =
                    frame_interval_microseconds;
            }

            if (options.max_frames != 0U &&
                rendered_frames >= options.max_frames) {
                exit_requested_ = true;
            }
        }
        print_tracking_summary();
    }

private:
    void publish_display_age_live(const HostFgPhaseRow& phase) noexcept {
        if (!display_age_shared_) return;
        LARGE_INTEGER freq{};
        if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) return;
        const auto delta_us = [&](const std::uint64_t source,
                                  const std::uint64_t destination) -> std::uint32_t {
            if (!source || !destination || source > destination) return 0U;
            const auto elapsed = static_cast<double>(destination - source) *
                1000000.0 / static_cast<double>(freq.QuadPart);
            return static_cast<std::uint32_t>((std::min)(elapsed, 60000000.0));
        };
        const auto capture = phase.selected_left_capture_qpc &&
            phase.selected_right_capture_qpc
            ? (std::min)(phase.selected_left_capture_qpc,
                         phase.selected_right_capture_qpc) : 0U;
        const auto camera = phase.selected_left_camera_refresh_qpc &&
            phase.selected_right_camera_refresh_qpc
            ? (std::min)(phase.selected_left_camera_refresh_qpc,
                         phase.selected_right_camera_refresh_qpc) : 0U;
        std::uint32_t flags = phase.submitted ? display_age_submitted : 0U;
        if (capture && capture <= phase.end_frame_begin_qpc)
            flags |= display_age_capture_valid;
        if (camera && camera <= phase.end_frame_begin_qpc)
            flags |= display_age_camera_valid;
        if (phase.xr_time_conversion_valid && phase.predicted_display_qpc &&
            (!capture || capture <= phase.predicted_display_qpc) &&
            (!camera || camera <= phase.predicted_display_qpc))
            flags |= display_age_predicted_valid;

        // A paired InterlockedIncrement supplies full release barriers for the
        // reader's seqlock snapshot. Never block the OpenXR frame loop.
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(
            &display_age_shared_->sequence));
        display_age_shared_->host_pid = GetCurrentProcessId();
        display_age_shared_->render_mode = phase.render_mode;
        display_age_shared_->flags = flags;
        display_age_shared_->write_qpc = transport_qpc();
        display_age_shared_->xr_tick = phase.xr_tick;
        display_age_shared_->selected_frame_id = phase.selected_left_frame;
        display_age_shared_->capture_to_predicted_display_us =
            (flags & (display_age_capture_valid | display_age_predicted_valid)) ==
                    (display_age_capture_valid | display_age_predicted_valid)
                ? delta_us(capture, phase.predicted_display_qpc) : 0U;
        display_age_shared_->camera_to_predicted_display_us =
            (flags & (display_age_camera_valid | display_age_predicted_valid)) ==
                    (display_age_camera_valid | display_age_predicted_valid)
                ? delta_us(camera, phase.predicted_display_qpc) : 0U;
        display_age_shared_->capture_to_xr_end_begin_us =
            (flags & display_age_capture_valid)
                ? delta_us(capture, phase.end_frame_begin_qpc) : 0U;
        display_age_shared_->camera_to_xr_end_begin_us =
            (flags & display_age_camera_valid)
                ? delta_us(camera, phase.end_frame_begin_qpc) : 0U;
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(
            &display_age_shared_->sequence));
    }

    void publish_renderer_telemetry() noexcept {
        if (renderer_ == nullptr) {
            return;
        }
        if (!performance_diagnostics_enabled()) return;
        const auto gpu = renderer_->gpu_telemetry();
        const auto resources = renderer_->resource_telemetry();
        const auto accounted = std::min<std::uint64_t>(
            static_cast<std::uint64_t>(gpu.copy_microseconds) +
                gpu.render_microseconds,
            std::numeric_limits<std::uint32_t>::max()
        );
        auto& control = control_.control();
        ControlWriteGuard update{control};
        control.openxr_gpu_copy_microseconds = gpu.copy_microseconds;
        control.openxr_gpu_projection_microseconds =
            gpu.projection_microseconds;
        control.openxr_gpu_hud_microseconds = gpu.hud_microseconds;
        control.openxr_gpu_render_microseconds = gpu.render_microseconds;
        control.openxr_gpu_accounted_microseconds =
            static_cast<std::uint32_t>(accounted);
        control.openxr_gpu_copy_sample_count = gpu.copy_sample_count;
        control.openxr_gpu_render_sample_count = gpu.render_sample_count;
        control.openxr_gpu_timing_flags = gpu.timing_flags;
        control.openxr_projection_draw_count = gpu.projection_draw_count;
        control.openxr_hud_draw_count = gpu.hud_draw_count;
        control.openxr_projection_swapchain_image_count =
            resources.projection_swapchain_image_count;
        control.openxr_hud_swapchain_image_count =
            resources.hud_swapchain_image_count;
        control.openxr_projection_pixel_shader_invocations =
            gpu.projection_pixel_shader_invocations;
        control.openxr_hud_pixel_shader_invocations =
            gpu.hud_pixel_shader_invocations;
        control.openxr_transport_texture_bytes =
            resources.transport_texture_bytes;
        control.openxr_eye_cache_texture_bytes =
            resources.eye_cache_texture_bytes;
        control.openxr_projection_swapchain_bytes =
            resources.projection_swapchain_bytes;
        control.openxr_hud_swapchain_bytes = resources.hud_swapchain_bytes;
        control.openxr_identified_texture_bytes =
            resources.identified_texture_bytes;
        control.openxr_gpu_timestamp_frequency = gpu.timestamp_frequency;
        const auto& output = renderer_->output_layout();
        control.output_applied_foveation = output.enabled() ? 1U : 0U;
        control.output_texture_width = output.width;
        control.output_texture_height = output.height;
        control.transport_applied_slot_count = renderer_->transport_slot_count();
    }

    void update_keyboard_camera_translation(
        const ControlBlockV1& settings
    ) noexcept {
        const auto now = std::chrono::steady_clock::now();
        const auto previous = keyboard_camera_update_time_.value_or(now);
        keyboard_camera_update_time_ = now;
        const auto elapsed_seconds = std::clamp(
            std::chrono::duration<float>(now - previous).count(),
            0.0F,
            0.05F
        );
        const auto modifiers_down =
            (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0 &&
            (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
        if (!modifiers_down || elapsed_seconds <= 0.0F) {
            return;
        }
        const std::array<float, 3> direction{
            static_cast<float>(
                ((GetAsyncKeyState('D') & 0x8000) != 0) -
                ((GetAsyncKeyState('A') & 0x8000) != 0)
            ),
            static_cast<float>(
                ((GetAsyncKeyState('E') & 0x8000) != 0) -
                ((GetAsyncKeyState('Q') & 0x8000) != 0)
            ),
            static_cast<float>(
                ((GetAsyncKeyState('S') & 0x8000) != 0) -
                ((GetAsyncKeyState('W') & 0x8000) != 0)
            ),
        };
        const auto length = std::sqrt(
            direction[0] * direction[0] +
            direction[1] * direction[1] +
            direction[2] * direction[2]
        );
        if (length <= 0.0F) {
            return;
        }
        const auto step = keyboard_camera_speed_m_per_second *
            elapsed_seconds / length;
        const auto chase_active = settings.supported_camera_kind ==
            static_cast<std::uint32_t>(SupportedCameraKind::far_chase);
        auto& camera_offset = chase_active
            ? far_chase_keyboard_offset_m_
            : driver_keyboard_offset_m_;
        const std::array<float, 3> limits = chase_active
            ? std::array<float, 3>{10.0F, 10.0F, 20.0F}
            : std::array<float, 3>{1.0F, 1.0F, 2.0F};
        for (std::size_t axis{}; axis < direction.size(); ++axis) {
            camera_offset[axis] = std::clamp(
                camera_offset[axis] + direction[axis] * step,
                -limits[axis],
                limits[axis]
            );
        }
    }

    void update_hud_toggle(const bool enabled) {
        const auto key_down =
            (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0 &&
            (GetAsyncKeyState(VK_MENU) & 0x8000) != 0 &&
            (GetAsyncKeyState('H') & 0x8000) != 0;
        // Enabling the floating HUD in the launcher starts it visible.
        // Track the key while disabled so a held chord cannot hide it on enable.
        if (!enabled) {
            hud_visible_ = true;
        } else if (key_down && !hud_toggle_key_down_) {
            hud_visible_ = !hud_visible_;
            std::cout << "floating HUD " << (hud_visible_ ? "shown" : "hidden") << " (Alt+Shift+H)\n";
        }
        hud_toggle_key_down_ = key_down;
    }

    [[nodiscard]] bool frame_buffering_enabled(
        const ControlBlockV1& settings
    ) const noexcept {
        const auto required = static_cast<std::uint32_t>(
            RuntimeSettingFlags::sync_fps
        ) | static_cast<std::uint32_t>(RuntimeSettingFlags::frame_buffering);
        return current_game_state_ == GameState::driving &&
            is_alternating_stereo(settings.render_mode) &&
            (settings.runtime_setting_flags & required) == required;
    }

    LONG drain_frame_tokens() noexcept {
        if (frame_token_ == nullptr) {
            return 0;
        }
        LONG count{};
        while (WaitForSingleObject(frame_token_, 0U) == WAIT_OBJECT_0) {
            ++count;
        }
        return count;
    }

    void release_frame_tokens(
        const ControlBlockV1& settings
    ) noexcept {
        if (frame_token_ == nullptr) {
            return;
        }
        const auto sync_enabled =
            (settings.runtime_setting_flags & static_cast<std::uint32_t>(
                RuntimeSettingFlags::sync_fps
            )) != 0U;
        if (!sync_enabled) {
            if (frame_token_sync_active_) {
                drain_frame_tokens();
                frame_token_sync_active_ = false;
                frame_buffering_active_ = false;
                std::cout << "frame pacing:  timer synchronization disabled\n"
                          << std::flush;
            }
            return;
        }

        const auto full_afr = is_alternate_stereo(settings.render_mode) &&
            settings.cadence == static_cast<std::uint32_t>(Cadence::full);
        const auto token_count = full_afr ? 2L : 1L;
        const bool mfg4=settings.abi_minor>=68U &&
            settings.render_mode==static_cast<std::uint32_t>(RenderMode::alternate_stereo_dlss_fg) &&
            settings.dlss_fg_multiplier==4U;
        const auto buffered = frame_buffering_enabled(settings);
        // One native render every other headset tick (36Hz at 72Hz).
        if(mfg4 && ((++mfg_display_tick_ & 1U)!=0U)) return;
        const auto remaining = drain_frame_tokens();
        // Prime one extra display interval on entry. Afterwards retain unused
        // credits, bounded to two display intervals, to absorb short stalls.
        // Texture ownership remains protected by transport/GPU acknowledgements.
        const auto prime = buffered && (!frame_buffering_active_ ||
            token_count != frame_token_count_);
        const auto release_count = buffered
            ? (prime ? 2L * token_count
                     : (std::min)(2L * token_count, remaining + token_count))
            : token_count;
        if (ReleaseSemaphore(frame_token_, release_count, nullptr) == FALSE) {
            ++frame_token_release_failures_;
            if (frame_token_release_failures_ == 1U ||
                frame_token_release_failures_ % 120U == 0U) {
                std::cout << "frame pacing:  token release failed error="
                          << GetLastError() << " failures="
                          << frame_token_release_failures_ << "\n"
                          << std::flush;
            }
            return;
        }
        ++frame_token_release_batches_;
        if (!frame_token_sync_active_ ||
            token_count != frame_token_count_ ||
            buffered != frame_buffering_active_) {
            frame_token_sync_active_ = true;
            frame_token_count_ = token_count;
            frame_buffering_active_ = buffered;
            std::cout << "frame pacing:  OpenXR token active ("
                      << token_count << " game frame"
                      << (token_count == 1 ? "" : "s")
                      << " per display frame; frame buffering "
                      << (buffered ? "on" : "off") << ")\n"
                      << std::flush;
        }
    }

    void create_device(
        const XrGraphicsRequirementsD3D12KHR& requirements
    ) {
        ComPtr<IDXGIFactory4> factory;
        check_hr(
            CreateDXGIFactory1(IID_PPV_ARGS(&factory)),
            "CreateDXGIFactory1"
        );
        ComPtr<IDXGIAdapter4> adapter;
        check_hr(
            factory->EnumAdapterByLuid(
                requirements.adapterLuid,
                IID_PPV_ARGS(&adapter)
            ),
            "IDXGIFactory4::EnumAdapterByLuid"
        );
        check_hr(
            D3D12CreateDevice(
                adapter.Get(),
                requirements.minFeatureLevel,
                IID_PPV_ARGS(&device_)
            ),
            "D3D12CreateDevice"
        );
        D3D12_COMMAND_QUEUE_DESC queue{};
        queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        queue.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
        auto queue_result = device_->CreateCommandQueue(
            &queue,
            IID_PPV_ARGS(&queue_)
        );
        if (FAILED(queue_result)) {
            std::cout
                << "frame pacing:  high-priority GPU queue unavailable; "
                   "using normal priority\n"
                << std::flush;
            queue.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
            queue_result = device_->CreateCommandQueue(
                &queue,
                IID_PPV_ARGS(&queue_)
            );
        } else {
            std::cout << "frame pacing:  high-priority GPU queue active\n"
                      << std::flush;
        }
        check_hr(queue_result, "ID3D12Device::CreateCommandQueue");
    }

    void create_session() {
        XrGraphicsBindingD3D12KHR binding{
            XR_TYPE_GRAPHICS_BINDING_D3D12_KHR,
        };
        binding.device = device_.Get();
        binding.queue = queue_.Get();
        XrSessionCreateInfo create_info{XR_TYPE_SESSION_CREATE_INFO};
        create_info.next = &binding;
        create_info.systemId = system_;
        check_xr(
            xrCreateSession(instance_, &create_info, &session_),
            "xrCreateSession"
        );
    }

    void create_space() {
        XrReferenceSpaceCreateInfo create_info{
            XR_TYPE_REFERENCE_SPACE_CREATE_INFO,
        };
        create_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        create_info.poseInReferenceSpace.orientation.w = 1.0F;
        check_xr(
            xrCreateReferenceSpace(session_, &create_info, &view_space_),
            "xrCreateReferenceSpace(VIEW)"
        );
        create_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        check_xr(
            xrCreateReferenceSpace(session_, &create_info, &local_space_),
            "xrCreateReferenceSpace(LOCAL)"
        );
    }

    void publish_tracking(
        const XrTime display_time,
        const float camera_test_yaw_sweep_degrees
    ) {
        ControlBlockV1 settings{};
        if (!try_read_control_snapshot(control_.control(), settings)) {
            return;
        }
        update_keyboard_camera_translation(settings);
        XrSpaceLocation head{XR_TYPE_SPACE_LOCATION};
        check_xr(
            xrLocateSpace(
                view_space_,
                local_space_,
                display_time,
                &head
            ),
            "xrLocateSpace(VIEW, LOCAL)"
        );

        views_valid_ = false;
        XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
        locate.viewConfigurationType =
            XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        locate.displayTime = display_time;
        locate.space = local_space_;
        XrViewState view_state{XR_TYPE_VIEW_STATE};
        std::array<XrView, 2> views{
            XrView{XR_TYPE_VIEW},
            XrView{XR_TYPE_VIEW},
        };
        std::uint32_t view_count{};
        check_xr(
            xrLocateViews(
                session_,
                &locate,
                &view_state,
                static_cast<std::uint32_t>(views.size()),
                &view_count,
                views.data()
            ),
            "xrLocateViews"
        );

        const auto orientation_valid =
            (head.locationFlags &
             XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0U;
        const auto position_valid =
            (head.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) !=
            0U;
        std::optional<TrackedPose> relative_pose;
        if (orientation_valid && position_valid) {
            last_head_pose_ = head.pose;
            observe_tracking_pose(head.pose);
            const TrackedPose absolute_pose{
                {
                    head.pose.orientation.x,
                    head.pose.orientation.y,
                    head.pose.orientation.z,
                    head.pose.orientation.w,
                },
                {
                    head.pose.position.x,
                    head.pose.position.y,
                    head.pose.position.z,
                },
            };
            const auto ctrl_space_down =
                (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 &&
                (GetAsyncKeyState(VK_SPACE) & 0x8000) != 0;
            const auto shift_alt_r_down =
                (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0 &&
                (GetAsyncKeyState(VK_MENU) & 0x8000) != 0 &&
                (GetAsyncKeyState('R') & 0x8000) != 0;
            const auto recenter_key_down =
                ctrl_space_down || shift_alt_r_down;
            const auto menu_recenter_requested =
                mod_menu_ && mod_menu_->take_recenter_request();
            const auto recenter_requested = recenter_key_down &&
                !recenter_key_down_ ||
                (settings.flags & static_cast<std::uint32_t>(
                    ControlFlags::recenter_requested
                )) != 0U || menu_recenter_requested;
            recenter_key_down_ = recenter_key_down;
            // A valid pose can arrive while a runtime is only synchronized or
            // visible.  Wait until the session is focused before choosing the
            // automatic startup origin so the first visible frame is centered
            // the same way as an explicit Ctrl+Space recenter.
            const auto initial_recenter = !tracking_origin_.has_value() &&
                session_state_ == XR_SESSION_STATE_FOCUSED;
            if (initial_recenter || recenter_requested) {
                tracking_origin_ = absolute_pose;
                std::cout << (recenter_requested
                    ? "tracking recentered\n"
                    : "tracking origin captured; press Ctrl+Space or "
                        "Shift+Alt+R to recenter\n");
            }
            const auto menu_distance_m = std::clamp(
                settings.menu_distance_m,
                1.0F,
                10.0F
            );
            const auto menu_distance_changed = std::abs(
                menu_distance_m - current_menu_distance_m_
            ) > 0.0001F;
            if (tracking_origin_.has_value() &&
                (!menu_screen_pose_valid_ || recenter_requested ||
                 menu_distance_changed)) {
                const auto screen = anchored_screen_pose(
                    *tracking_origin_,
                    menu_distance_m
                );
                if (screen.has_value()) {
                    menu_screen_pose_.orientation = {
                        screen->orientation_xyzw[0],
                        screen->orientation_xyzw[1],
                        screen->orientation_xyzw[2],
                        screen->orientation_xyzw[3],
                    };
                    menu_screen_pose_.position = {
                        screen->position_xyz[0],
                        screen->position_xyz[1],
                        screen->position_xyz[2],
                    };
                    menu_screen_pose_valid_ = true;
                }
            }
            current_menu_distance_m_ = menu_distance_m;
            const std::array<float, 2> hud_placement{
                std::clamp(settings.hud_layer_vertical_m, -1.0F, 1.0F),
                std::clamp(settings.hud_layer_distance_m, 0.5F, 4.0F),
            };
            if (tracking_origin_.has_value() &&
                (!hud_anchor_pose_.has_value() || recenter_requested)) {
                hud_anchor_pose_ = *tracking_origin_;
            }
            if (hud_anchor_pose_.has_value() &&
                (!hud_pose_valid_ || recenter_requested || hud_placement != hud_placement_)) {
                const auto pose = anchored_panel_pose(*hud_anchor_pose_, 0.0F, hud_placement[0], hud_placement[1]);
                hud_pose_valid_ = pose.has_value();
                if (pose) {
                    const auto& q = pose->orientation_xyzw;
                    const auto& position = pose->position_xyz;
                    hud_pose_ = {{q[0], q[1], q[2], q[3]}, {position[0], position[1], position[2]}};
                }
                hud_placement_ = hud_placement;
            }
            if (tracking_origin_.has_value()) {
                relative_pose = relative_tracked_pose_yaw_aligned(
                    *tracking_origin_,
                    absolute_pose
                );
            }
            if (relative_pose.has_value()) {
                const auto chase_active = settings.supported_camera_kind ==
                    static_cast<std::uint32_t>(
                        SupportedCameraKind::far_chase
                    );
                const std::array<float, 3> profile_position = chase_active
                    ? std::array<float, 3>{}
                    : std::array<float, 3>{
                        settings.seat_offset_xyz[0],
                        settings.seat_offset_xyz[1],
                        settings.seat_offset_xyz[2],
                    };
                const auto& keyboard_offset = chase_active
                    ? far_chase_keyboard_offset_m_
                    : driver_keyboard_offset_m_;
                for (std::size_t axis{};
                     axis < relative_pose->position_xyz.size();
                     ++axis) {
                    relative_pose->position_xyz[axis] +=
                        profile_position[axis] + keyboard_offset[axis];
                }
                constexpr float pi = 3.14159265358979323846F;
                const auto pitch_degrees = chase_active
                    ? 0.0F
                    : settings.pitch_offset_degrees;
                const auto half_pitch = pitch_degrees *
                    pi / 360.0F;
                const std::array<float, 4> pitch{
                    std::sin(half_pitch),
                    0.0F,
                    0.0F,
                    std::cos(half_pitch),
                };
                const auto current = relative_pose->orientation_xyzw;
                relative_pose->orientation_xyzw = {
                    current[3] * pitch[0] + current[0] * pitch[3] +
                        current[1] * pitch[2] - current[2] * pitch[1],
                    current[3] * pitch[1] - current[0] * pitch[2] +
                        current[1] * pitch[3] + current[2] * pitch[0],
                    current[3] * pitch[2] + current[0] * pitch[1] -
                        current[1] * pitch[0] + current[2] * pitch[3],
                    current[3] * pitch[3] - current[0] * pitch[0] -
                        current[1] * pitch[1] - current[2] * pitch[2],
                };
            }
            if (relative_pose.has_value() &&
                camera_test_yaw_sweep_degrees > 0.0F) {
                constexpr double pi = 3.14159265358979323846;
                const auto elapsed = std::chrono::duration<double>(
                    std::chrono::steady_clock::now().time_since_epoch()
                ).count();
                const auto angle =
                    static_cast<double>(camera_test_yaw_sweep_degrees) *
                    pi / 180.0 * std::sin(elapsed * pi / 2.0);
                relative_pose->orientation_xyzw = {
                    0.0F,
                    static_cast<float>(std::sin(angle * 0.5)),
                    0.0F,
                    static_cast<float>(std::cos(angle * 0.5)),
                };
                relative_pose->position_xyz = {};
            }
            if (relative_pose.has_value()) {
                current_relative_orientation_ =
                    relative_pose->orientation_xyzw;
            }
        }
        auto& control = control_.control();
        ControlWriteGuard update{control};
        current_game_state_ = static_cast<GameState>(settings.game_state);
        current_menu_scale_ = std::clamp(settings.menu_scale, 0.1F, 2.0F);
        control.flags &= ~static_cast<std::uint32_t>(
            ControlFlags::recenter_requested
        );
        ++control.host_heartbeat;
        control.flags |= static_cast<std::uint32_t>(ControlFlags::host_diagnostics_reported);
        const auto diagnostics_flag = static_cast<std::uint32_t>(ControlFlags::host_diagnostics_enabled);
        control.flags = performance_diagnostics_enabled()
            ? control.flags | diagnostics_flag : control.flags & ~diagnostics_flag;
        const auto runtime_state = !relative_pose.has_value()
            ? RuntimeState::waiting_for_game
            : current_game_state_ == GameState::driving
                ? RuntimeState::rendering
                : RuntimeState::menu;
        control.runtime_state = static_cast<std::uint32_t>(runtime_state);
        auto tracking_flags = TrackingStateFlags::none;
        const auto add_tracking_flag = [&](const TrackingStateFlags flag) {
            tracking_flags = static_cast<TrackingStateFlags>(
                static_cast<std::uint32_t>(tracking_flags) |
                static_cast<std::uint32_t>(flag)
            );
        };
        if (orientation_valid) {
            add_tracking_flag(TrackingStateFlags::orientation_valid);
        }
        if (position_valid) {
            add_tracking_flag(TrackingStateFlags::position_valid);
        }
        if (relative_pose.has_value()) {
            add_tracking_flag(TrackingStateFlags::fresh);
        }
        control.tracking_state_flags = static_cast<std::uint32_t>(
            tracking_flags
        );
        if (relative_pose.has_value()) {
            std::copy(
                relative_pose->orientation_xyzw.begin(),
                relative_pose->orientation_xyzw.end(),
                control.pose_orientation_xyzw
            );
            std::copy(
                relative_pose->position_xyz.begin(),
                relative_pose->position_xyz.end(),
                control.pose_position_xyz
            );
        }
        if (view_count == static_cast<std::uint32_t>(views.size()) &&
            (view_state.viewStateFlags &
             XR_VIEW_STATE_ORIENTATION_VALID_BIT) != 0U) {
            located_views_ = views;
            views_valid_ = true;
            const auto eye = std::min<std::uint32_t>(
                control.next_eye,
                static_cast<std::uint32_t>(views.size() - 1U)
            );
            control.fov_left_right_up_down[0] = views[eye].fov.angleLeft;
            control.fov_left_right_up_down[1] = views[eye].fov.angleRight;
            control.fov_left_right_up_down[2] = views[eye].fov.angleUp;
            control.fov_left_right_up_down[3] = views[eye].fov.angleDown;
            if ((view_state.viewStateFlags &
                 XR_VIEW_STATE_POSITION_VALID_BIT) != 0U) {
                const auto dx = views[1].pose.position.x -
                    views[0].pose.position.x;
                const auto dy = views[1].pose.position.y -
                    views[0].pose.position.y;
                const auto dz = views[1].pose.position.z -
                    views[0].pose.position.z;
                control.hmd_ipd_m = std::sqrt(dx * dx + dy * dy + dz * dz);
            }
            control.effective_ipd_m = std::clamp(
                control.hmd_ipd_m + settings.ipd_offset_m,
                0.0F,
                0.2F
            );
        }
    }

    void publish_frame_telemetry(
        const FrameTransportBlockV1& frame
    ) noexcept {
        if (!performance_diagnostics_enabled()) return;
        if (frame.latest_slot >= frame.slot_count ||
            frame.latest_slot >= frame_transport_slot_capacity) {
            return;
        }
        const auto slot = frame.latest_slot;
        LARGE_INTEGER now{};
        LARGE_INTEGER frequency{};
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&frequency);
        const auto capture_qpc = frame.slot_capture_qpc[slot];
        const auto age_microseconds = [&](const std::uint64_t sample_qpc) {
            if (sample_qpc == 0U || frequency.QuadPart <= 0 ||
                now.QuadPart < static_cast<LONGLONG>(sample_qpc)) {
                return 0U;
            }
            const auto age = static_cast<std::uint64_t>(
                now.QuadPart - static_cast<LONGLONG>(sample_qpc)
            ) * 1'000'000ULL / static_cast<std::uint64_t>(
                frequency.QuadPart
            );
            return static_cast<std::uint32_t>(std::min<std::uint64_t>(
                age,
                UINT32_MAX
            ));
        };
        auto& control = control_.control();
        ControlWriteGuard update{control};
        control.latest_capture_qpc = capture_qpc;
        // Legacy source age is intentionally based on the latest transport
        // slot (not necessarily the selected stereo pair).
        control.frame_age_microseconds = age_microseconds(capture_qpc);
        control.selected_pair_published_age_microseconds = age_microseconds(
            renderer_->active_pair_published_qpc()
        );
        control.active_pair_age_microseconds = age_microseconds(
            renderer_->active_pair_promotion_qpc()
        );
        control.consumed_render_id = frame.produced_frame_id;
        control.submitted_pair_id = renderer_->active_pair_id();
        control.left_frame_id = renderer_->active_eye_frame_id(0U);
        control.right_frame_id = renderer_->active_eye_frame_id(1U);
        control.left_frame_age_microseconds = age_microseconds(
            renderer_->active_eye_capture_qpc(0U)
        );
        control.right_frame_age_microseconds = age_microseconds(
            renderer_->active_eye_capture_qpc(1U)
        );
    }

    void publish_submission_telemetry(
        const bool submitted,
        const bool stereo
    ) noexcept {
        if (!performance_diagnostics_enabled()) return;
        if (!submitted || !stereo) {
            last_submitted_pair_id_ = 0U;
            return;
        }
        const auto pair = renderer_->active_pair_id();
        if (pair == 0U) {
            return;
        }
        const auto fresh = pair != last_submitted_pair_id_;
        if (fresh) {
            ++afr_fresh_submissions_;
            if (afr_fresh_submissions_ <= 8U ||
                afr_fresh_submissions_ % 120U == 0U) {
                std::cout
                    << "AFR submit pair=" << pair
                    << " left=" << renderer_->active_eye_frame_id(0U)
                    << " right=" << renderer_->active_eye_frame_id(1U)
                    << " fresh=" << afr_fresh_submissions_ << "\n"
                    << std::flush;
            }
        } else {
            ++afr_stale_submissions_;
            if (afr_stale_submissions_ <= 8U ||
                afr_stale_submissions_ % 120U == 0U) {
                std::cout
                    << "AFR stale pair=" << pair
                    << " left=" << renderer_->active_eye_frame_id(0U)
                    << " right=" << renderer_->active_eye_frame_id(1U)
                    << " stale=" << afr_stale_submissions_ << "\n"
                    << std::flush;
            }
        }
        auto& control = control_.control();
        ControlWriteGuard update{control};
        if (!fresh) {
            ++control.stale_eye_reuse_count;
        }
        control.submitted_pair_id = pair;
        last_submitted_pair_id_ = pair;
    }

    void observe_tracking_pose(const XrPosef& pose) noexcept {
        if (!performance_diagnostics_enabled()) return;
        const std::array<float, 4> orientation{
            pose.orientation.x,
            pose.orientation.y,
            pose.orientation.z,
            pose.orientation.w,
        };
        const std::array<float, 3> position{
            pose.position.x,
            pose.position.y,
            pose.position.z,
        };
        if (tracking_samples_ == 0U) {
            first_orientation_ = orientation;
        }
        for (std::size_t axis{}; axis < position.size(); ++axis) {
            minimum_position_[axis] = std::min(
                minimum_position_[axis],
                position[axis]
            );
            maximum_position_[axis] = std::max(
                maximum_position_[axis],
                position[axis]
            );
        }
        auto dot = 0.0F;
        for (std::size_t component{};
             component < orientation.size();
             ++component) {
            dot += first_orientation_[component] * orientation[component];
        }
        dot = std::clamp(std::abs(dot), 0.0F, 1.0F);
        maximum_orientation_delta_radians_ = std::max(
            maximum_orientation_delta_radians_,
            2.0F * std::acos(dot)
        );
        ++tracking_samples_;
    }

    void print_tracking_summary() const {
        if (!performance_diagnostics_enabled()) return;
        std::cout << "tracking samples: " << tracking_samples_ << "\n";
        if (tracking_samples_ == 0U) {
            return;
        }
        constexpr float radians_to_degrees = 57.2957795F;
        std::cout << std::fixed << std::setprecision(4)
                  << "position span m: "
                  << maximum_position_[0] - minimum_position_[0] << ", "
                  << maximum_position_[1] - minimum_position_[1] << ", "
                  << maximum_position_[2] - minimum_position_[2] << "\n"
                  << "orientation delta deg: "
                  << maximum_orientation_delta_radians_ *
                         radians_to_degrees
                  << "\n";
    }

    [[nodiscard]] static std::uint32_t projection_array_size(
        const ControlBlockV1& settings
    ) noexcept {
        return settings.render_mode == static_cast<std::uint32_t>(
            RenderMode::mono
        ) ? 1U : 2U;
    }

    [[nodiscard]] bool swapchain_settings_changed(
        const ControlBlockV1& settings
    ) const noexcept {
        const auto resolution_changed = std::abs(
            std::clamp(settings.resolution_scale, 0.25F, 2.0F) -
                applied_resolution_scale_
        ) > 0.0001F;
        return resolution_changed ||
            projection_array_size(settings) !=
                applied_projection_array_size_;
    }

    [[nodiscard]] bool refresh_source_resolution() noexcept {
        FrameTransportBlockV1 frame{};
        if (!transport_.try_snapshot(frame) ||
            frame.state != static_cast<std::uint32_t>(
                FrameTransportState::ready
            ) || frame.width == 0U || frame.height == 0U ||
            (frame.width == source_width_ &&
             frame.height == source_height_)) {
            return false;
        }
        source_width_ = frame.width;
        source_height_ = frame.height;
        ControlWriteGuard update{control_.control()};
        control_.control().render_width = source_width_;
        control_.control().render_height = source_height_;
        return true;
    }

    void recreate_swapchain() {
        renderer_.reset();
        if (hud_swapchain_ != XR_NULL_HANDLE) {
            check_xr(
                xrDestroySwapchain(hud_swapchain_),
                "xrDestroySwapchain(HUD resolution change)"
            );
            hud_swapchain_ = XR_NULL_HANDLE;
        }
        if (swapchain_ != XR_NULL_HANDLE) {
            check_xr(
                xrDestroySwapchain(swapchain_),
                "xrDestroySwapchain(resolution change)"
            );
            swapchain_ = XR_NULL_HANDLE;
        }
        create_swapchain(system_properties_);
        std::cout << "OpenXR projection swapchain recreated for live resolution settings\n"
                  << std::flush;
    }

    void create_swapchain(const XrSystemProperties& system_properties) {
        std::uint32_t view_configuration_count{};
        check_xr(
            xrEnumerateViewConfigurationViews(
                instance_,
                system_,
                XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                0U,
                &view_configuration_count,
                nullptr
            ),
            "xrEnumerateViewConfigurationViews(count)"
        );
        if (view_configuration_count < 2U) {
            throw std::runtime_error(
                "OpenXR runtime did not expose two stereo views"
            );
        }
        std::vector<XrViewConfigurationView> view_configuration(
            view_configuration_count,
            XrViewConfigurationView{XR_TYPE_VIEW_CONFIGURATION_VIEW}
        );
        check_xr(
            xrEnumerateViewConfigurationViews(
                instance_,
                system_,
                XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                view_configuration_count,
                &view_configuration_count,
                view_configuration.data()
            ),
            "xrEnumerateViewConfigurationViews"
        );
        std::uint32_t format_count{};
        check_xr(
            xrEnumerateSwapchainFormats(
                session_,
                0,
                &format_count,
                nullptr
            ),
            "xrEnumerateSwapchainFormats(count)"
        );
        std::vector<std::int64_t> formats(format_count);
        check_xr(
            xrEnumerateSwapchainFormats(
                session_,
                format_count,
                &format_count,
                formats.data()
            ),
            "xrEnumerateSwapchainFormats"
        );
        std::cout << "OpenXR swapchain formats (runtime order):";
        for (const auto raw_format : formats) {
            const auto candidate = static_cast<DXGI_FORMAT>(raw_format);
            std::cout << " " << raw_format << "("
                      << swapchain_format_name(candidate) << ")";
        }
        std::cout << "\n" << std::flush;
        const auto format = select_swapchain_format(formats);
        ControlBlockV1 settings{};
        const auto has_settings = try_read_control_snapshot(
            control_.control(),
            settings
        );
        if (!has_settings) {
            initialize_control_block(settings);
        }
        const auto resolution_scale = has_settings
            ? std::clamp(settings.resolution_scale, 0.25F, 2.0F)
            : 1.0F;
        const auto array_size = projection_array_size(settings);
        std::cout << "OpenXR selected runtime-preferred compatible format: "
                  << static_cast<std::int64_t>(format) << " ("
                  << swapchain_format_name(format) << ")\n"
                  << std::flush;
        const auto& recommended_view = view_configuration[0];
        const auto extent = resolve_openxr_resolution(
            recommended_view.recommendedImageRectWidth,
            recommended_view.recommendedImageRectHeight,
            system_properties.graphicsProperties.maxSwapchainImageWidth,
            system_properties.graphicsProperties.maxSwapchainImageHeight,
            resolution_scale
        );
        swapchain_width_ = extent.width;
        swapchain_height_ = extent.height;
        if (swapchain_width_ == 0U || swapchain_height_ == 0U) {
            throw std::runtime_error("invalid OpenXR swapchain size");
        }

        XrSwapchainCreateInfo create_info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        create_info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        if (!FlashCapture::requested_directory().empty()) {
            create_info.usageFlags |= XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        }
        create_info.format = static_cast<std::int64_t>(format);
        create_info.sampleCount = 1U;
        create_info.width = swapchain_width_;
        create_info.height = swapchain_height_;
        create_info.faceCount = 1U;
        create_info.arraySize = array_size;
        create_info.mipCount = 1U;
        std::cout << "OpenXR projection swapchain request: "
                  << create_info.width << "x" << create_info.height
                  << " array=" << create_info.arraySize
                  << " format=" << create_info.format
                  << " recommended="
                  << recommended_view.recommendedImageRectWidth << "x"
                  << recommended_view.recommendedImageRectHeight
                  << " max="
                  << system_properties.graphicsProperties.maxSwapchainImageWidth
                  << "x"
                  << system_properties.graphicsProperties.maxSwapchainImageHeight
                  << "\n" << std::flush;
        constexpr std::uint32_t runtime_failure_retry_count = 40U;
        XrResult create_result{XR_ERROR_RUNTIME_FAILURE};
        for (std::uint32_t attempt{};
             attempt < runtime_failure_retry_count;
             ++attempt) {
            create_result = xrCreateSwapchain(
                session_,
                &create_info,
                &swapchain_
            );
            if (XR_FAILED(create_result) &&
                (create_info.usageFlags & XR_SWAPCHAIN_USAGE_SAMPLED_BIT) != 0) {
                std::cout << "Flash capture: sampled swapchain rejected; disabling capture\n" << std::flush;
                create_info.usageFlags &= ~XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
                create_result = xrCreateSwapchain(session_, &create_info, &swapchain_);
            }
            if (XR_SUCCEEDED(create_result)) {
                if (attempt != 0U) {
                    std::cout << "OpenXR projection swapchain recovered after "
                              << attempt + 1U << " attempts\n" << std::flush;
                }
                break;
            }
            if (create_result != XR_ERROR_RUNTIME_FAILURE ||
                attempt + 1U == runtime_failure_retry_count) {
                break;
            }
            if (attempt == 0U || (attempt + 1U) % 8U == 0U) {
                std::cout
                    << "OpenXR runtime not ready for projection swapchain; "
                    << "retry " << attempt + 1U << "/"
                    << runtime_failure_retry_count << "\n" << std::flush;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{250});
        }
        check_xr(create_result, "xrCreateSwapchain");

        std::uint32_t image_count{};
        check_xr(
            xrEnumerateSwapchainImages(
                swapchain_,
                0,
                &image_count,
                nullptr
            ),
            "xrEnumerateSwapchainImages(count)"
        );
        std::vector<XrSwapchainImageD3D12KHR> images(
            image_count,
            XrSwapchainImageD3D12KHR{
                XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR,
            }
        );
        check_xr(
            xrEnumerateSwapchainImages(
                swapchain_,
                image_count,
                &image_count,
                reinterpret_cast<XrSwapchainImageBaseHeader*>(
                    images.data()
                )
            ),
            "xrEnumerateSwapchainImages"
        );

        auto hud_create_info = create_info;
        hud_create_info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        hud_create_info.width = hud_create_info.height = hud_texture_size;
        hud_create_info.arraySize = 1U;
        check_xr(xrCreateSwapchain(session_, &hud_create_info, &hud_swapchain_), "xrCreateSwapchain(HUD)");
        std::uint32_t hud_image_count{};
        check_xr(
            xrEnumerateSwapchainImages(hud_swapchain_, 0, &hud_image_count, nullptr),
            "xrEnumerateSwapchainImages(HUD count)"
        );
        std::vector<XrSwapchainImageD3D12KHR> hud_images(
            hud_image_count, XrSwapchainImageD3D12KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
        check_xr(
            xrEnumerateSwapchainImages(hud_swapchain_, hud_image_count, &hud_image_count,
                reinterpret_cast<XrSwapchainImageBaseHeader*>(hud_images.data())),
            "xrEnumerateSwapchainImages(HUD)"
        );
        renderer_ = std::make_unique<D3D12QuadRenderer>(
            device_.Get(),
            queue_.Get(),
            format,
            swapchain_width_,
            swapchain_height_,
            array_size,
            images,
            hud_images,
            (create_info.usageFlags & XR_SWAPCHAIN_USAGE_SAMPLED_BIT) != 0
        );
        applied_resolution_scale_ = resolution_scale;
        applied_projection_array_size_ = array_size;
        {
            ControlWriteGuard update{control_.control()};
            control_.control().target_width = swapchain_width_;
            control_.control().target_height = swapchain_height_;
        }
        std::cout << "OpenXR projection swapchain: " << swapchain_width_
                  << "x" << swapchain_height_ << " per eye, format="
                  << static_cast<unsigned>(format) << " array="
                  << array_size << "\n";
    }

    void poll_events() {
        for (;;) {
            XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
            const auto result = xrPollEvent(instance_, &event);
            if (result == XR_EVENT_UNAVAILABLE) {
                return;
            }
            check_xr(result, "xrPollEvent");

            if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
                exit_requested_ = true;
                return;
            }
            if (event.type != XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                continue;
            }
            const auto& changed = reinterpret_cast<
                const XrEventDataSessionStateChanged&
            >(event);
            session_state_ = changed.state;
            if (session_state_ == XR_SESSION_STATE_READY &&
                !session_running_) {
                XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
                begin.primaryViewConfigurationType =
                    XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                check_xr(
                    xrBeginSession(session_, &begin),
                    "xrBeginSession"
                );
                session_running_ = true;
            } else if (session_state_ == XR_SESSION_STATE_STOPPING &&
                       session_running_) {
                check_xr(xrEndSession(session_), "xrEndSession");
                session_running_ = false;
            } else if (
                session_state_ == XR_SESSION_STATE_EXITING ||
                session_state_ == XR_SESSION_STATE_LOSS_PENDING
            ) {
                exit_requested_ = true;
            }
        }
    }

    FrameTransportReader& transport_;
    SharedControlRegion control_{};
    HANDLE display_age_mapping_{};
    DisplayAgeLiveStatus* display_age_shared_{};
    XrInstance instance_{XR_NULL_HANDLE};
    bool win32_time_extension_enabled_{};
    PFN_xrConvertTimeToWin32PerformanceCounterKHR xr_time_to_qpc_{};
    XrSystemId system_{XR_NULL_SYSTEM_ID};
    XrSession session_{XR_NULL_HANDLE};
    XrSpace view_space_{XR_NULL_HANDLE};
    XrSpace local_space_{XR_NULL_HANDLE};
    XrSwapchain swapchain_{XR_NULL_HANDLE};
    std::unique_ptr<ProfileInstructionOverlay> profile_overlay_;
    bool profile_overlay_disabled_{};
    std::unique_ptr<mod_menu::VrModMenu> mod_menu_;
    bool mod_menu_disabled_{};
    std::optional<XrPosef> last_head_pose_;
    XrSwapchain hud_swapchain_{XR_NULL_HANDLE};
    XrEnvironmentBlendMode blend_mode_{XR_ENVIRONMENT_BLEND_MODE_OPAQUE};
    XrSystemProperties system_properties_{XR_TYPE_SYSTEM_PROPERTIES};
    XrSessionState session_state_{XR_SESSION_STATE_UNKNOWN};
    bool session_running_{};
    bool exit_requested_{};
    HANDLE frame_token_{};
    bool frame_token_sync_active_{};
    bool frame_buffering_active_{};
    LONG frame_token_count_{};
    std::uint64_t mfg_display_tick_{};
    std::uint64_t frame_token_release_batches_{};
    std::uint64_t frame_token_release_failures_{};
    LUID adapter_luid_{};
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    std::uint32_t swapchain_width_{};
    std::uint32_t swapchain_height_{};
    std::uint32_t source_width_{};
    std::uint32_t source_height_{};
    float applied_resolution_scale_{1.0F};
    std::uint32_t applied_projection_array_size_{1U};
    std::unique_ptr<D3D12QuadRenderer> renderer_;
    std::uint64_t tracking_samples_{};
    std::array<float, 4> first_orientation_{};
    std::array<float, 3> minimum_position_{
        std::numeric_limits<float>::infinity(),
        std::numeric_limits<float>::infinity(),
        std::numeric_limits<float>::infinity(),
    };
    std::array<float, 3> maximum_position_{
        -std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity(),
    };
    float maximum_orientation_delta_radians_{};
    std::optional<TrackedPose> tracking_origin_;
    QuaternionXyzw current_relative_orientation_{0.0F, 0.0F, 0.0F, 1.0F};
    bool recenter_key_down_{};
    std::array<float, 3> driver_keyboard_offset_m_{};
    std::array<float, 3> far_chase_keyboard_offset_m_{};
    std::optional<std::chrono::steady_clock::time_point>
        keyboard_camera_update_time_;
    XrPosef menu_screen_pose_{{0.0F, 0.0F, 0.0F, 1.0F},
                              {0.0F, 0.0F, -2.0F}};
    bool menu_screen_pose_valid_{};
    std::optional<TrackedPose> hud_anchor_pose_;
    XrPosef hud_pose_{};
    bool hud_pose_valid_{};
    std::array<float, 2> hud_placement_{};
    bool hud_visible_{true};
    bool hud_toggle_key_down_{};
    std::array<XrView, 2> located_views_{
        XrView{XR_TYPE_VIEW},
        XrView{XR_TYPE_VIEW},
    };
    bool views_valid_{};
    GameState current_game_state_{GameState::unknown};
    float current_menu_scale_{0.5F};
    GameCursorTracker menu_cursor_;
    float current_menu_distance_m_{3.0F};
    std::uint64_t last_submitted_pair_id_{};
    std::uint64_t afr_fresh_submissions_{};
    std::uint64_t afr_stale_submissions_{};
};

OpenXrQuadCompositor::OpenXrQuadCompositor(
    FrameTransportReader& transport,
    const FrameTransportBlockV1& initial_frame
)
    : implementation_(new Implementation{transport, initial_frame}) {}

OpenXrQuadCompositor::~OpenXrQuadCompositor() {
    delete implementation_;
}

void OpenXrQuadCompositor::run(const CompositorOptions& options) {
    implementation_->run(options);
}

void OpenXrQuadCompositor::probe_runtime() {
    const auto instance = create_instance();
    try {
        XrInstanceProperties properties{XR_TYPE_INSTANCE_PROPERTIES};
        check_xr(
            xrGetInstanceProperties(instance, &properties),
            "xrGetInstanceProperties"
        );
        std::cout
            << "runtime:       " << properties.runtimeName << " "
            << XR_VERSION_MAJOR(properties.runtimeVersion) << "."
            << XR_VERSION_MINOR(properties.runtimeVersion) << "."
            << XR_VERSION_PATCH(properties.runtimeVersion) << "\n";

        XrSystemGetInfo system_info{XR_TYPE_SYSTEM_GET_INFO};
        system_info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        XrSystemId system{XR_NULL_SYSTEM_ID};
        const auto system_result = xrGetSystem(
            instance,
            &system_info,
            &system
        );
        if (system_result == XR_ERROR_FORM_FACTOR_UNAVAILABLE) {
            std::cout
                << "system:        unavailable (connect and start the "
                << "headset to probe its GPU requirements)\n";
            xrDestroyInstance(instance);
            return;
        }
        check_xr(system_result, "xrGetSystem(HMD)");
        XrSystemProperties system_properties{XR_TYPE_SYSTEM_PROPERTIES};
        check_xr(
            xrGetSystemProperties(instance, system, &system_properties),
            "xrGetSystemProperties"
        );
        const auto requirements = get_requirements(instance, system);
        std::cout
            << "system:        " << system_properties.systemName << "\n"
            << "adapter LUID:  "
            << luid_text(requirements.adapterLuid) << "\n"
            << "feature level: 0x" << std::hex
            << static_cast<unsigned>(requirements.minFeatureLevel)
            << std::dec << "\n";
    } catch (...) {
        xrDestroyInstance(instance);
        throw;
    }
    xrDestroyInstance(instance);
}

ResolutionExtent OpenXrQuadCompositor::probe_render_resolution() {
    const auto instance = create_instance();
    try {
        const auto system = get_hmd_system(instance);
        const auto resolution = recommended_view_resolution(
            instance,
            system
        );
        xrDestroyInstance(instance);
        return resolution;
    } catch (...) {
        xrDestroyInstance(instance);
        throw;
    }
}

void OpenXrQuadCompositor::prepare_render_resolution() {
    auto settings = load_runtime_settings(default_runtime_settings_path());
    const auto exact = settings.exact_width != 0U &&
        settings.exact_height != 0U;
    ResolutionExtent reference{
        settings.render_reference_width,
        settings.render_reference_height,
    };
    if (!exact) {
        reference = probe_render_resolution();
        settings.render_reference_width = reference.width;
        settings.render_reference_height = reference.height;
        save_runtime_settings(default_runtime_settings_path(), settings);
    }
    const auto render = resolve_render_resolution(
        reference.width,
        reference.height,
        settings.render_resolution_scale,
        exact,
        settings.exact_width,
        settings.exact_height
    );
    const auto config_paths = existing_fh6_user_config_paths();
    if (config_paths.empty()) {
        throw std::runtime_error("FH6 user configuration was not found");
    }
    for (const auto& config_path : config_paths) {
        set_fh6_render_resolution(
            config_path,
            render.width,
            render.height
        );
        std::cout << "Updated FH6 config: " << config_path.string() << "\n";
    }
    std::cout << "FH6 render resolution: " << render.width << "x"
              << render.height;
    if (exact) {
        std::cout << " (manual)\n";
    } else {
        std::cout << " (" << settings.render_resolution_scale
                  << "x of OpenXR recommended " << reference.width << "x"
                  << reference.height << ")\n";
    }
}

}  // namespace xrfb::openxr_host

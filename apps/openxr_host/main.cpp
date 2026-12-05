#include "frame_transport_reader.hpp"
#include "openxr_quad_compositor.hpp"
#include "xrfb/shared_control_region.hpp"

#include <Windows.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

class HostActiveSignal {
public:
    HostActiveSignal() {
        event_ = CreateEventW(
            nullptr,
            TRUE,
            TRUE,
            xrfb::default_host_active_event_name
        );
        if (event_ == nullptr) {
            throw std::runtime_error(
                "unable to create the OpenXR host-active signal"
            );
        }
    }

    ~HostActiveSignal() {
        if (event_ != nullptr) {
            ResetEvent(event_);
            CloseHandle(event_);
        }
    }

    HostActiveSignal(const HostActiveSignal&) = delete;
    HostActiveSignal& operator=(const HostActiveSignal&) = delete;

private:
    HANDLE event_{};
};

void publish_host_fault(const char* const message) noexcept {
    try {
        xrfb::SharedControlRegion control{
            xrfb::default_control_mapping_name,
            xrfb::SharedControlRegion::OpenMode::open_existing,
        };
        xrfb::ControlWriteGuard update{control.control()};
        control.control().runtime_state = static_cast<std::uint32_t>(
            xrfb::RuntimeState::faulted
        );
        std::snprintf(
            control.control().fault_status,
            sizeof(control.control().fault_status),
            "%s",
            message != nullptr ? message : "unknown OpenXR host failure"
        );
    } catch (...) {
        // The launcher/control mapping is optional for direct CLI use.
    }
}

struct Options {
    std::optional<std::uint32_t> producer_pid;
    std::uint32_t swapchain_id{1U};
    std::uint32_t wait_ms{60000U};
    std::uint64_t max_frames{};
    float camera_test_yaw_sweep_degrees{};
    std::uint32_t camera_test_yaw_sweep_seconds{8U};
    bool runtime_probe{};
    bool render_resolution_probe{};
    bool prepare_render_resolution{};
};

template <typename Value>
[[nodiscard]] Value parse_unsigned(
    const std::string_view text,
    const char* const label
) {
    std::size_t consumed{};
    const auto value = std::stoull(std::string{text}, &consumed);
    if (consumed != text.size() ||
        value > static_cast<std::uint64_t>(
            std::numeric_limits<Value>::max()
        )) {
        throw std::invalid_argument(std::string{"invalid "} + label);
    }
    return static_cast<Value>(value);
}

[[nodiscard]] float parse_test_degrees(
    const std::string_view text
) {
    std::size_t consumed{};
    const auto value = std::stof(std::string{text}, &consumed);
    if (consumed != text.size() || !std::isfinite(value) || value < 0.0F ||
        value > 45.0F) {
        throw std::invalid_argument(
            "camera test yaw must be between 0 and 45 degrees"
        );
    }
    return value;
}

[[nodiscard]] Options parse_options(const int argc, char** const argv) {
    Options options;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument{argv[index]};
        const auto require_value = [&](const char* const name) {
            if (++index >= argc) {
                throw std::invalid_argument(
                    std::string{name} + " requires a value"
                );
            }
            return std::string_view{argv[index]};
        };

        if (argument == "--producer-pid") {
            options.producer_pid = parse_unsigned<std::uint32_t>(
                require_value("--producer-pid"),
                "producer PID"
            );
        } else if (argument == "--swapchain") {
            options.swapchain_id = parse_unsigned<std::uint32_t>(
                require_value("--swapchain"),
                "swapchain ID"
            );
        } else if (argument == "--wait-ms") {
            options.wait_ms = parse_unsigned<std::uint32_t>(
                require_value("--wait-ms"),
                "wait duration"
            );
        } else if (argument == "--max-frames") {
            options.max_frames = parse_unsigned<std::uint64_t>(
                require_value("--max-frames"),
                "maximum frame count"
            );
        } else if (argument == "--camera-test-yaw-sweep") {
            options.camera_test_yaw_sweep_degrees = parse_test_degrees(
                require_value("--camera-test-yaw-sweep")
            );
        } else if (argument == "--camera-test-yaw-seconds") {
            options.camera_test_yaw_sweep_seconds =
                parse_unsigned<std::uint32_t>(
                    require_value("--camera-test-yaw-seconds"),
                    "camera test duration"
                );
            if (options.camera_test_yaw_sweep_seconds == 0U ||
                options.camera_test_yaw_sweep_seconds > 30U) {
                throw std::invalid_argument(
                    "camera test duration must be between 1 and 30 seconds"
                );
            }
        } else if (argument == "--runtime-probe") {
            options.runtime_probe = true;
        } else if (argument == "--probe-render-resolution") {
            options.render_resolution_probe = true;
        } else if (argument == "--prepare-render-resolution") {
            options.prepare_render_resolution = true;
        } else if (argument == "--help" || argument == "-h") {
            std::cout
                << "Usage: xrfb-openxr-host [options]\n"
                << "  --producer-pid PID  FH6 process; auto-detected by default\n"
                << "  --swapchain ID      transport swapchain (default 1)\n"
                << "  --wait-ms MS        process/transport wait (default 60000)\n"
                << "  --max-frames N      exit after N submitted frames\n"
                << "  --camera-test-yaw-sweep DEG\n"
                << "                      begin with a slow forced yaw sweep\n"
                << "  --camera-test-yaw-seconds N\n"
                << "                      sweep duration (default 8, maximum 30)\n"
                << "  --runtime-probe     report active OpenXR runtime and exit\n"
                << "  --probe-render-resolution\n"
                << "                      report recommended per-eye size and exit\n"
                << "  --prepare-render-resolution\n"
                << "                      set FH6 render size and exit\n";
            std::exit(0);
        } else {
            throw std::invalid_argument(
                "unknown argument: " + std::string{argument}
            );
        }
    }
    return options;
}

}  // namespace

int main(const int argc, char** const argv) {
    bool publish_fault = true;
    try {
        const auto options = parse_options(argc, argv);
        publish_fault = !options.render_resolution_probe;
        if (options.runtime_probe) {
            xrfb::openxr_host::OpenXrQuadCompositor::probe_runtime();
            return 0;
        }
        if (options.render_resolution_probe) {
            const auto resolution = xrfb::openxr_host::
                OpenXrQuadCompositor::probe_render_resolution();
            std::cout << resolution.width << ' ' << resolution.height
                      << '\n';
            return 0;
        }
        if (options.prepare_render_resolution) {
            xrfb::openxr_host::OpenXrQuadCompositor::
                prepare_render_resolution();
            return 0;
        }
        const HostActiveSignal host_active;

        const auto wait = std::chrono::milliseconds{options.wait_ms};
        const auto producer_pid = options.producer_pid.has_value()
            ? *options.producer_pid
            : xrfb::openxr_host::wait_for_process_id(
                L"forzahorizon6.exe",
                wait
            );
        std::cout << "FH6 process:    " << producer_pid << "\n";
        xrfb::openxr_host::FrameTransportReader transport{
            producer_pid,
            options.swapchain_id,
            wait,
        };
        // Start OpenXR from FH6's title/bootstrap surface.  The compositor
        // observes ResizeBuffers and recreates its source-dependent resources
        // when the game switches to the configured render resolution.
        const auto first_frame = transport.wait_for_ready_frame(wait);
        std::cout
            << "frame source:   " << first_frame.width << "x"
            << first_frame.height << " format=" << first_frame.format
            << " generation=" << first_frame.resource_generation << "\n";

        xrfb::openxr_host::OpenXrQuadCompositor compositor{
            transport,
            first_frame,
        };
        compositor.run({
            .max_frames = options.max_frames,
            .camera_test_yaw_sweep_degrees =
                options.camera_test_yaw_sweep_degrees,
            .camera_test_yaw_sweep_seconds =
                options.camera_test_yaw_sweep_seconds,
        });
        return 0;
    } catch (const std::exception& error) {
        if (publish_fault) {
            publish_host_fault(error.what());
        }
        std::cerr << "xrfb-openxr-host: " << error.what() << "\n";
        return 1;
    }
}

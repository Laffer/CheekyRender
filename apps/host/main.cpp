#include "xrfb/adapter_loader.hpp"
#include "xrfb/control_protocol.hpp"
#include "xrfb/frame_scheduler.hpp"
#include "xrfb/shared_control_region.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace {

struct Options {
    xrfb::RenderMode mode{xrfb::RenderMode::alternate_stereo};
    xrfb::Cadence cadence{xrfb::Cadence::full};
    double refresh_hz{72.0};
    double measured_limit_hz{0.0};
    std::optional<std::filesystem::path> adapter_path;
    std::optional<std::wstring> mapping_name;
    std::uint32_t hold_ms{};
    float camera_test_yaw_degrees{};
    std::uint32_t camera_test_seconds{8U};
};

[[nodiscard]] double parse_rate(
    const std::string_view text,
    const char* label
) {
    std::size_t consumed{};
    const auto value = std::stod(std::string{text}, &consumed);
    if (consumed != text.size() || !std::isfinite(value) || value <= 0.0) {
        throw std::invalid_argument(std::string{"invalid "} + label);
    }
    return value;
}

[[nodiscard]] std::uint32_t parse_u32(
    const std::string_view text,
    const char* label
) {
    std::size_t consumed{};
    const auto value = std::stoul(std::string{text}, &consumed);
    if (consumed != text.size() || value > UINT32_MAX) {
        throw std::invalid_argument(std::string{"invalid "} + label);
    }
    return static_cast<std::uint32_t>(value);
}

[[nodiscard]] float parse_camera_test_degrees(const std::string_view text) {
    const auto value = parse_rate(text, "camera test yaw");
    if (value > 45.0) {
        throw std::invalid_argument(
            "camera test yaw must be greater than 0 and at most 45 degrees"
        );
    }
    return static_cast<float>(value);
}

[[nodiscard]] Options parse_options(const int argc, char** argv) {
    Options options;

    for (int index = 1; index < argc; ++index) {
        const std::string_view argument{argv[index]};
        const auto require_value = [&](const char* name) -> std::string_view {
            if (++index >= argc) {
                throw std::invalid_argument(
                    std::string{name} + " requires a value"
                );
            }
            return argv[index];
        };

        if (argument == "--mode") {
            const auto value = require_value("--mode");
            if (value == "afr") {
                options.mode = xrfb::RenderMode::alternate_stereo;
            } else if (value == "afr-v2" || value == "aer-v2") {
                options.mode = xrfb::RenderMode::alternate_stereo_v2;
            } else if (value == "afr-dlss-fg") {
                options.mode = xrfb::RenderMode::alternate_stereo_dlss_fg;
            } else if (value == "afw") {
                options.mode = xrfb::RenderMode::alternate_frame_warping;
            } else if (value == "dibr") {
                options.mode = xrfb::RenderMode::depth_reconstruction;
            } else if (value == "mono") {
                options.mode = xrfb::RenderMode::mono;
            } else {
                throw std::invalid_argument(
                    "--mode must be afr, afr-v2, afr-dlss-fg, afw, dibr, or mono"
                );
            }
        } else if (argument == "--cadence") {
            const auto value = require_value("--cadence");
            if (value == "full") {
                options.cadence = xrfb::Cadence::full;
            } else if (value == "half") {
                options.cadence = xrfb::Cadence::half_interpolated;
            } else {
                throw std::invalid_argument(
                    "--cadence must be full or half"
                );
            }
        } else if (argument == "--refresh") {
            options.refresh_hz =
                parse_rate(require_value("--refresh"), "refresh rate");
        } else if (argument == "--measured-limit") {
            options.measured_limit_hz = parse_rate(
                require_value("--measured-limit"),
                "measured native limit"
            );
        } else if (argument == "--adapter") {
            options.adapter_path =
                std::filesystem::path{require_value("--adapter")};
        } else if (argument == "--mapping") {
            const auto value = std::string{require_value("--mapping")};
            options.mapping_name = std::wstring{value.begin(), value.end()};
        } else if (argument == "--hold-ms") {
            options.hold_ms =
                parse_u32(require_value("--hold-ms"), "hold duration");
        } else if (argument == "--camera-test-yaw-sweep") {
            options.camera_test_yaw_degrees = parse_camera_test_degrees(
                require_value("--camera-test-yaw-sweep")
            );
        } else if (argument == "--camera-test-seconds") {
            options.camera_test_seconds = parse_u32(
                require_value("--camera-test-seconds"),
                "camera test duration"
            );
            if (options.camera_test_seconds == 0U ||
                options.camera_test_seconds > 30U) {
                throw std::invalid_argument(
                    "camera test duration must be between 1 and 30 seconds"
                );
            }
        } else if (argument == "--help" || argument == "-h") {
            std::cout
                << "Usage: xrfb-host [options]\n"
                << "  --mode afr|afr-v2|afr-dlss-fg|afw|dibr|mono\n"
                << "  --cadence full|half\n"
                << "  --refresh HZ\n"
                << "  --measured-limit HZ\n"
                << "  --adapter PATH\n"
                << "  --mapping NAME\n"
                << "  --hold-ms MILLISECONDS\n"
                << "  --camera-test-yaw-sweep DEGREES\n"
                << "  --camera-test-seconds SECONDS\n";
            std::exit(0);
        } else {
            throw std::invalid_argument(
                "unknown argument: " + std::string{argument}
            );
        }
    }

    if (options.camera_test_yaw_degrees > 0.0F &&
        !options.mapping_name.has_value()) {
        options.mapping_name = xrfb::default_control_mapping_name;
    }

    return options;
}

[[nodiscard]] const char* mode_name(const xrfb::RenderMode mode) {
    switch (mode) {
    case xrfb::RenderMode::alternate_stereo_dlss_fg:
        return "AFR v3 DLSS-FG (synchronized native/generated stereo)";
    case xrfb::RenderMode::alternate_stereo_v2:
        return "AFR v2 with native same-eye history repair";
    case xrfb::RenderMode::alternate_frame_warping:
        return "alternate frame warping";
    case xrfb::RenderMode::alternate_stereo:
        return "full stereo via AFR";
    case xrfb::RenderMode::depth_reconstruction:
        return "depth reconstruction";
    case xrfb::RenderMode::mono:
        return "mono";
    default:
        return "unknown";
    }
}

void print_adapter(const xrfb_game_adapter_v1& adapter) {
    std::cout
        << "adapter:              " << adapter.display_name
        << " (" << adapter.adapter_id << ")\n"
        << "adapter status:       " << adapter.implementation_status << "\n"
        << "executables:          ";
    for (std::uint32_t index = 0;
         index < adapter.executable_name_count;
         ++index) {
        if (index != 0U) {
            std::cout << ", ";
        }
        std::cout << adapter.executable_names[index];
    }
    std::cout << "\n";
}

[[nodiscard]] std::uint32_t to_millihz(const double hz) {
    return static_cast<std::uint32_t>(std::llround(hz * 1000.0));
}

}  // namespace

int main(const int argc, char** argv) {
    try {
        const auto options = parse_options(argc, argv);
        const auto schedule = xrfb::make_frame_schedule(
            {
                .mode = options.mode,
                .cadence = options.cadence,
                .headset_refresh_hz = options.refresh_hz,
                .measured_native_limit_hz = options.measured_limit_hz,
            }
        );

        std::unique_ptr<xrfb::AdapterModule> adapter;
        if (options.adapter_path.has_value()) {
            adapter = std::make_unique<xrfb::AdapterModule>(
                *options.adapter_path
            );
            print_adapter(adapter->descriptor());
            if (const auto* const camera =
                    adapter->camera_descriptor();
                camera != nullptr) {
                std::cout
                    << "camera adapter:        "
                    << camera->implementation_status << "\n"
                    << "camera capabilities:   0x" << std::hex
                    << camera->capabilities << std::dec << "\n";
            }
        }

        std::cout << std::fixed << std::setprecision(3)
                  << "render mode:          " << mode_name(options.mode) << "\n"
                  << "headset presentation: "
                  << schedule.headset_presentation_hz << " Hz\n"
                  << "native game target:   "
                  << schedule.native_game_target_hz << " Hz\n"
                  << "unique rate per eye:  "
                  << schedule.unique_rate_per_eye_hz << " Hz\n"
                  << "renders/presentation: "
                  << schedule.game_renders_per_present << "\n"
                  << "interpolation:        "
                  << (schedule.interpolation_required ? "required" : "off")
                  << "\n"
                  << "native target:        "
                  << (schedule.native_target_is_achievable
                          ? "achievable or unmeasured"
                          : "above measured limit")
                  << "\n";

        std::optional<xrfb::SharedControlRegion> region;
        if (options.mapping_name.has_value()) {
            region.emplace(
                *options.mapping_name,
                xrfb::SharedControlRegion::OpenMode::create
            );
            {
                xrfb::ControlWriteGuard update{region->control()};
                auto& control = region->control();
                control.render_mode =
                    static_cast<std::uint32_t>(options.mode);
                control.cadence =
                    static_cast<std::uint32_t>(options.cadence);
                control.hmd_refresh_millihz =
                    to_millihz(schedule.headset_presentation_hz);
                control.target_app_fps_millihz =
                    to_millihz(schedule.native_game_target_hz);
                control.runtime_state = static_cast<std::uint32_t>(
                    xrfb::RuntimeState::waiting_for_game
                );
                if (adapter != nullptr) {
                    xrfb::set_adapter_id(
                        control,
                        adapter->descriptor().adapter_id
                    );
                }
            }
            std::cout
                << "shared mapping:        created/opened\n";
        }

        if (options.hold_ms != 0U) {
            std::this_thread::sleep_for(
                std::chrono::milliseconds{options.hold_ms}
            );
        }
        if (options.camera_test_yaw_degrees > 0.0F && region.has_value()) {
            constexpr double pi = 3.14159265358979323846;
            const auto duration = std::chrono::seconds{
                options.camera_test_seconds
            };
            const auto started = std::chrono::steady_clock::now();
            std::cout
                << "desktop camera test: +/-"
                << options.camera_test_yaw_degrees << " degrees for "
                << options.camera_test_seconds
                << " seconds; no headset required\n"
                << std::flush;
            while (std::chrono::steady_clock::now() - started < duration) {
                const auto elapsed = std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - started
                ).count();
                const auto angle =
                    static_cast<double>(options.camera_test_yaw_degrees) *
                    pi / 180.0 * std::sin(elapsed * pi);
                {
                    xrfb::ControlWriteGuard update{region->control()};
                    auto& control = region->control();
                    ++control.host_heartbeat;
                    control.runtime_state = static_cast<std::uint32_t>(
                        xrfb::RuntimeState::rendering
                    );
                    control.pose_orientation_xyzw[0U] = 0.0F;
                    control.pose_orientation_xyzw[1U] = static_cast<float>(
                        std::sin(angle * 0.5)
                    );
                    control.pose_orientation_xyzw[2U] = 0.0F;
                    control.pose_orientation_xyzw[3U] = static_cast<float>(
                        std::cos(angle * 0.5)
                    );
                    control.pose_position_xyz[0U] = static_cast<float>(
                        std::sin(elapsed * pi) * 0.35
                    );
                    control.pose_position_xyz[1U] = 0.0F;
                    control.pose_position_xyz[2U] = 0.0F;
                    control.world_scale = 1.0F;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{4});
            }
            {
                xrfb::ControlWriteGuard update{region->control()};
                auto& control = region->control();
                ++control.host_heartbeat;
                control.runtime_state = static_cast<std::uint32_t>(
                    xrfb::RuntimeState::stopped
                );
                control.pose_orientation_xyzw[0U] = 0.0F;
                control.pose_orientation_xyzw[1U] = 0.0F;
                control.pose_orientation_xyzw[2U] = 0.0F;
                control.pose_orientation_xyzw[3U] = 1.0F;
                std::fill_n(control.pose_position_xyz, 3U, 0.0F);
            }
            std::cout << "desktop camera test: complete\n";
        }
        return schedule.native_target_is_achievable ? 0 : 2;
    } catch (const std::exception& error) {
        std::cerr << "xrfb-host: " << error.what() << "\n";
        return 1;
    }
}

#include "xrfb/matrix_telemetry.hpp"
#include "xrfb/packed_camera.hpp"

#include <Windows.h>
#include <TlHelp32.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

struct Options {
    std::optional<std::uint32_t> process_id;
    std::uint32_t wait_ms{60000U};
    std::uint32_t duration_seconds{20U};
    std::uint64_t max_bytes{2ULL * 1024ULL * 1024ULL * 1024ULL};
    std::size_t max_candidates{1024U};
    std::vector<std::uintptr_t> watch_addresses;
    std::vector<std::uintptr_t> near_addresses;
    std::optional<std::uintptr_t> pointer_target;
    std::optional<std::uintptr_t> raw_address;
    std::optional<std::uintptr_t> packed_camera_address;
    std::optional<std::uintptr_t> controller_transform_address;
    std::optional<std::uintptr_t> range_start;
    std::optional<std::uint64_t> range_bytes;
    std::optional<float> aspect_ratio;
    std::uint32_t radius_bytes{4096U};
    std::uint32_t camera_test_seconds{8U};
    float camera_test_yaw_degrees{20.0F};
    bool projection_only{};
    bool rigid_only{};
    bool wvp_blocks{};
    bool dump_values{};
};

struct CandidateObservation {
    std::uintptr_t address{};
    std::uintptr_t view_address{};
    std::uintptr_t projection_address{};
    xrfb::CameraMatrixPairMatch match{};
    std::array<float, 16> last_view{};
    std::array<float, 16> last_projection{};
    std::uint32_t observations{};
    std::uint32_t changes{};
    bool has_view{true};
    bool has_projection{true};
};

void observe_candidate(
    std::uintptr_t address,
    const std::array<float, 32>& values,
    const xrfb::CameraMatrixPairMatch& match,
    std::unordered_map<std::uintptr_t, CandidateObservation>& candidates,
    std::size_t max_candidates,
    std::uint64_t& dropped
);

void observe_projection(
    std::uintptr_t address,
    const std::array<float, 16>& values,
    const xrfb::PerspectiveMatrixMatch& match,
    std::unordered_map<std::uintptr_t, CandidateObservation>& candidates,
    std::size_t max_candidates,
    std::uint64_t& dropped
);

void observe_rigid(
    std::uintptr_t address,
    std::uintptr_t near_projection,
    const std::array<float, 16>& values,
    xrfb::MatrixConvention convention,
    std::unordered_map<std::uintptr_t, CandidateObservation>& candidates,
    std::size_t max_candidates,
    std::uint64_t& dropped
);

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

[[nodiscard]] std::uintptr_t parse_address(
    const std::string_view text
) {
    std::size_t consumed{};
    const auto value = std::stoull(std::string{text}, &consumed, 0);
    if (consumed != text.size() ||
        value > static_cast<std::uint64_t>(
            std::numeric_limits<std::uintptr_t>::max()
        )) {
        throw std::invalid_argument("invalid watch address");
    }
    return static_cast<std::uintptr_t>(value);
}

[[nodiscard]] float parse_float(
    const std::string_view text,
    const char* const label
) {
    std::size_t consumed{};
    const auto value = std::stof(std::string{text}, &consumed);
    if (consumed != text.size() || !std::isfinite(value) || value <= 0.0F) {
        throw std::invalid_argument(std::string{"invalid "} + label);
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

        if (argument == "--process-id") {
            options.process_id = parse_unsigned<std::uint32_t>(
                require_value("--process-id"),
                "process ID"
            );
        } else if (argument == "--wait-ms") {
            options.wait_ms = parse_unsigned<std::uint32_t>(
                require_value("--wait-ms"),
                "wait duration"
            );
        } else if (argument == "--duration-seconds") {
            options.duration_seconds = parse_unsigned<std::uint32_t>(
                require_value("--duration-seconds"),
                "duration"
            );
        } else if (argument == "--max-megabytes") {
            options.max_bytes = parse_unsigned<std::uint64_t>(
                require_value("--max-megabytes"),
                "maximum megabytes"
            ) * 1024ULL * 1024ULL;
        } else if (argument == "--max-candidates") {
            options.max_candidates = parse_unsigned<std::size_t>(
                require_value("--max-candidates"),
                "maximum candidates"
            );
        } else if (argument == "--watch-address") {
            options.watch_addresses.push_back(
                parse_address(require_value("--watch-address"))
            );
        } else if (argument == "--projection-only") {
            options.projection_only = true;
        } else if (argument == "--rigid-only") {
            options.rigid_only = true;
        } else if (argument == "--wvp-blocks") {
            options.wvp_blocks = true;
        } else if (argument == "--dump-values") {
            options.dump_values = true;
        } else if (argument == "--pointer-target") {
            options.pointer_target = parse_address(
                require_value("--pointer-target")
            );
        } else if (argument == "--raw-address") {
            options.raw_address = parse_address(
                require_value("--raw-address")
            );
        } else if (argument == "--packed-camera-address") {
            options.packed_camera_address = parse_address(
                require_value("--packed-camera-address")
            );
        } else if (argument == "--controller-transform-address") {
            options.controller_transform_address = parse_address(
                require_value("--controller-transform-address")
            );
        } else if (argument == "--camera-test-yaw") {
            options.camera_test_yaw_degrees = parse_float(
                require_value("--camera-test-yaw"),
                "camera test yaw"
            );
        } else if (argument == "--camera-test-seconds") {
            options.camera_test_seconds = parse_unsigned<std::uint32_t>(
                require_value("--camera-test-seconds"),
                "camera test seconds"
            );
        } else if (argument == "--range-start") {
            options.range_start = parse_address(
                require_value("--range-start")
            );
        } else if (argument == "--range-bytes") {
            options.range_bytes = parse_unsigned<std::uint64_t>(
                require_value("--range-bytes"),
                "range bytes"
            );
        } else if (argument == "--aspect-ratio") {
            options.aspect_ratio = parse_float(
                require_value("--aspect-ratio"),
                "aspect ratio"
            );
        } else if (argument == "--near-address") {
            options.near_addresses.push_back(
                parse_address(require_value("--near-address"))
            );
        } else if (argument == "--radius-bytes") {
            options.radius_bytes = parse_unsigned<std::uint32_t>(
                require_value("--radius-bytes"),
                "radius"
            );
        } else if (argument == "--help" || argument == "-h") {
            std::cout
                << "Usage: xrfb-camera-probe [options]\n"
                << "  --process-id PID       FH6 process; auto-detect by default\n"
                << "  --wait-ms MS           process wait (default 60000)\n"
                << "  --duration-seconds N   scan window (default 20)\n"
                << "  --max-megabytes N      read budget per pass (default 2048)\n"
                << "  --max-candidates N     retained matches (default 1024)\n"
                << "  --watch-address ADDR   repeatedly sample a found address\n"
                << "  --projection-only      find/watch projection matrices\n"
                << "  --rigid-only           watch rigid view matrices\n"
                << "  --wvp-blocks           scan 256-byte CBVs with projection at +0x40\n"
                << "  --dump-values          print the final matrix values\n"
                << "  --pointer-target ADDR  find read-only references to ADDR\n"
                << "  --raw-address ADDR     dump one 256-byte constant block\n"
                << "  --packed-camera-address ADDR  guarded packed-camera yaw test\n"
                << "  --controller-transform-address ADDR  guarded padded-transform yaw test\n"
                << "  --camera-test-yaw DEG          packed-camera sweep magnitude\n"
                << "  --camera-test-seconds N        packed-camera sweep duration\n"
                << "  --range-start ADDR     restrict scans to this address range\n"
                << "  --range-bytes N        byte length for --range-start\n"
                << "  --aspect-ratio VALUE   filter printed projection matches\n"
                << "  --near-address ADDR    watch rigid matrices near projection\n"
                << "  --radius-bytes N       near-address radius (default 4096)\n";
            std::exit(0);
        } else {
            throw std::invalid_argument(
                "unknown argument: " + std::string{argument}
            );
        }
    }
    if (options.duration_seconds == 0U || options.max_bytes == 0U ||
        options.max_candidates == 0U || options.radius_bytes < 64U ||
        options.radius_bytes > 16U * 1024U * 1024U ||
        options.camera_test_seconds == 0U ||
        options.camera_test_seconds > 30U) {
        throw std::invalid_argument("probe limits must be non-zero");
    }
    if (static_cast<unsigned>(options.projection_only) +
            static_cast<unsigned>(options.rigid_only) +
            static_cast<unsigned>(options.wvp_blocks) > 1U) {
        throw std::invalid_argument(
            "projection-only, rigid-only, and wvp-blocks are mutually exclusive"
        );
    }
    if (options.rigid_only && options.watch_addresses.empty() &&
        !options.range_start.has_value()) {
        throw std::invalid_argument(
            "rigid-only requires watch-address or range-start"
        );
    }
    if (options.pointer_target.has_value() &&
        (!options.watch_addresses.empty() ||
         !options.near_addresses.empty() ||
         options.projection_only || options.rigid_only ||
         options.wvp_blocks)) {
        throw std::invalid_argument(
            "pointer-target cannot be combined with matrix scan modes"
        );
    }
    if (options.raw_address.has_value() &&
        (options.pointer_target.has_value() ||
         !options.watch_addresses.empty() ||
         !options.near_addresses.empty() || options.projection_only ||
         options.rigid_only || options.wvp_blocks)) {
        throw std::invalid_argument(
            "raw-address cannot be combined with scan modes"
        );
    }
    if (options.packed_camera_address.has_value() &&
        (options.raw_address.has_value() ||
         options.pointer_target.has_value() ||
         !options.watch_addresses.empty() ||
         !options.near_addresses.empty() || options.projection_only ||
         options.rigid_only || options.wvp_blocks ||
         options.range_start.has_value())) {
        throw std::invalid_argument(
            "packed-camera-address cannot be combined with scan modes"
        );
    }
    if (options.controller_transform_address.has_value() &&
        (options.raw_address.has_value() ||
         options.pointer_target.has_value() ||
         !options.watch_addresses.empty() ||
         !options.near_addresses.empty() || options.projection_only ||
         options.rigid_only || options.wvp_blocks ||
         options.range_start.has_value() ||
         options.packed_camera_address.has_value())) {
        throw std::invalid_argument(
            "controller-transform-address cannot be combined with scan modes"
        );
    }
    if (options.range_start.has_value() != options.range_bytes.has_value() ||
        (options.range_bytes.has_value() && *options.range_bytes == 0U)) {
        throw std::invalid_argument(
            "range-start and non-zero range-bytes must be provided together"
        );
    }
    return options;
}

void dump_raw_constant_block(
    HANDLE const process,
    const std::uintptr_t address
) {
    std::array<std::byte, 256> bytes{};
    SIZE_T received{};
    if (ReadProcessMemory(
            process,
            reinterpret_cast<const void*>(address),
            bytes.data(),
            bytes.size(),
            &received
        ) == FALSE || received != bytes.size()) {
        throw std::runtime_error(
            "ReadProcessMemory(raw block) failed with Windows error " +
            std::to_string(GetLastError())
        );
    }

    std::array<float, 64> values{};
    std::memcpy(values.data(), bytes.data(), bytes.size());
    std::cout << std::fixed << std::setprecision(6);
    for (std::size_t matrix{}; matrix < 4U; ++matrix) {
        std::cout << "matrix +0x" << std::hex << matrix * 64U
                  << std::dec << "\n";
        for (std::size_t row{}; row < 4U; ++row) {
            std::cout << "  [";
            for (std::size_t column{}; column < 4U; ++column) {
                if (column != 0U) {
                    std::cout << ", ";
                }
                std::cout << values[
                    matrix * 16U + row * 4U + column
                ];
            }
            std::cout << "]\n";
        }
    }

    std::cout << "qwords\n";
    for (std::size_t offset{}; offset < bytes.size(); offset += 16U) {
        std::uintptr_t first{};
        std::uintptr_t second{};
        std::memcpy(&first, bytes.data() + offset, sizeof(first));
        std::memcpy(
            &second,
            bytes.data() + offset + sizeof(first),
            sizeof(second)
        );
        std::cout << "  +0x" << std::hex << std::setw(3)
                  << std::setfill('0') << offset << ": 0x"
                  << std::setw(16) << first << " 0x"
                  << std::setw(16) << second << std::dec
                  << std::setfill(' ') << "\n";
    }
}

[[nodiscard]] bool valid_packed_camera(
    const std::array<float, 16>& values
) noexcept {
    return xrfb::detect_packed_camera_record(values).has_value();
}

void run_packed_camera_yaw_test(
    HANDLE const process,
    const std::uintptr_t address,
    const float yaw_degrees,
    const std::uint32_t duration_seconds
) {
    std::array<float, 16> record{};
    SIZE_T received{};
    if (ReadProcessMemory(
            process,
            reinterpret_cast<const void*>(address),
            record.data(),
            sizeof(record),
            &received
        ) == FALSE || received != sizeof(record) ||
        !valid_packed_camera(record)) {
        throw std::runtime_error(
            "packed camera semantic validation failed; nothing was written"
        );
    }

    std::array<float, 9> original_basis{};
    std::copy_n(record.begin() + 3U, original_basis.size(),
                original_basis.begin());
    const auto basis_address = address + 3U * sizeof(float);
    struct RestoreGuard {
        HANDLE process{};
        std::uintptr_t address{};
        const std::array<float, 9>* basis{};
        ~RestoreGuard() {
            if (process != nullptr && basis != nullptr) {
                SIZE_T written{};
                (void)WriteProcessMemory(
                    process,
                    reinterpret_cast<void*>(address),
                    basis->data(),
                    sizeof(*basis),
                    &written
                );
            }
        }
    } restore{process, basis_address, &original_basis};

    std::cout
        << "packed camera: position=(" << record[0] << ", "
        << record[1] << ", " << record[2] << ") fov=" << record[14]
        << " aspect=" << record[15] << "\n"
        << "camera test: +/-" << yaw_degrees
        << " degree guarded yaw sweep for " << duration_seconds
        << " seconds\n";

    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + std::chrono::seconds{duration_seconds};
    constexpr float pi = 3.14159265358979323846F;
    std::uint64_t writes{};
    while (std::chrono::steady_clock::now() < deadline) {
        const auto elapsed = std::chrono::duration<float>(
            std::chrono::steady_clock::now() - start
        ).count();
        const auto angle = yaw_degrees * pi / 180.0F *
            std::sin(elapsed * pi * 0.5F);
        const auto sine = std::sin(angle);
        const auto cosine = std::cos(angle);
        auto basis = original_basis;
        for (std::size_t component{}; component < 3U; ++component) {
            const auto horizontal = original_basis[3U + component];
            const auto forward = original_basis[6U + component];
            basis[3U + component] = cosine * horizontal - sine * forward;
            basis[6U + component] = sine * horizontal + cosine * forward;
        }
        SIZE_T written{};
        if (WriteProcessMemory(
                process,
                reinterpret_cast<void*>(basis_address),
                basis.data(),
                sizeof(basis),
                &written
            ) == FALSE || written != sizeof(basis)) {
            throw std::runtime_error(
                "packed camera write failed; backup restoration attempted"
            );
        }
        ++writes;
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }

    SIZE_T restored{};
    if (WriteProcessMemory(
            process,
            reinterpret_cast<void*>(basis_address),
            original_basis.data(),
            sizeof(original_basis),
            &restored
        ) == FALSE || restored != sizeof(original_basis)) {
        throw std::runtime_error(
            "packed camera restore failed; cleanup must be retried"
        );
    }
    restore.basis = nullptr;
    std::array<float, 9> verification{};
    if (ReadProcessMemory(
            process,
            reinterpret_cast<const void*>(basis_address),
            verification.data(),
            sizeof(verification),
            &received
        ) == FALSE || received != sizeof(verification)) {
        throw std::runtime_error("packed camera restore verification failed");
    }
    std::cout << "camera test: writes=" << writes
              << " backup restored and verified\n";
}

[[nodiscard]] bool valid_controller_transform(
    const std::array<float, 16>& transform
) noexcept {
    if (!std::all_of(transform.begin(), transform.end(), [](const float value) {
            return std::isfinite(value);
        }) || std::abs(transform[3U] - 1.0F) > 0.05F ||
        std::abs(transform[7U]) > 0.05F ||
        std::abs(transform[11U]) > 0.05F ||
        std::abs(transform[15U]) > 0.05F) {
        return false;
    }
    const auto dot = [&](const std::size_t left, const std::size_t right) {
        float value{};
        for (std::size_t component{}; component < 3U; ++component) {
            value += transform[left + component] *
                transform[right + component];
        }
        return value;
    };
    return std::abs(dot(4U, 4U) - 1.0F) < 0.03F &&
        std::abs(dot(8U, 8U) - 1.0F) < 0.03F &&
        std::abs(dot(12U, 12U) - 1.0F) < 0.03F &&
        std::abs(dot(4U, 8U)) < 0.03F &&
        std::abs(dot(4U, 12U)) < 0.03F &&
        std::abs(dot(8U, 12U)) < 0.03F;
}

void run_controller_transform_yaw_test(
    HANDLE const process,
    const std::uintptr_t address,
    const float yaw_degrees,
    const std::uint32_t duration_seconds
) {
    std::array<float, 16> transform{};
    SIZE_T received{};
    if (ReadProcessMemory(
            process,
            reinterpret_cast<const void*>(address),
            transform.data(),
            sizeof(transform),
            &received
        ) == FALSE || received != sizeof(transform) ||
        !valid_controller_transform(transform)) {
        throw std::runtime_error(
            "controller transform semantic validation failed; nothing was written"
        );
    }

    std::array<float, 12> original_basis{};
    std::copy_n(transform.begin() + 4U, original_basis.size(),
                original_basis.begin());
    const auto basis_address = address + 4U * sizeof(float);
    struct RestoreGuard {
        HANDLE process{};
        std::uintptr_t address{};
        const std::array<float, 12>* basis{};
        ~RestoreGuard() {
            if (process != nullptr && basis != nullptr) {
                SIZE_T written{};
                (void)WriteProcessMemory(
                    process,
                    reinterpret_cast<void*>(address),
                    basis->data(),
                    sizeof(*basis),
                    &written
                );
            }
        }
    } restore{process, basis_address, &original_basis};

    std::cout << "controller transform: position=(" << transform[0U]
              << ", " << transform[1U] << ", " << transform[2U] << ")\n"
              << "camera test: +/-" << yaw_degrees
              << " degree guarded yaw sweep for " << duration_seconds
              << " seconds\n";

    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + std::chrono::seconds{duration_seconds};
    constexpr float pi = 3.14159265358979323846F;
    std::uint64_t writes{};
    while (std::chrono::steady_clock::now() < deadline) {
        const auto elapsed = std::chrono::duration<float>(
            std::chrono::steady_clock::now() - start
        ).count();
        const auto angle = yaw_degrees * pi / 180.0F *
            std::sin(elapsed * pi * 0.5F);
        const auto sine = std::sin(angle);
        const auto cosine = std::cos(angle);
        auto basis = original_basis;
        for (std::size_t component{}; component < 3U; ++component) {
            const auto right = original_basis[component];
            const auto forward = original_basis[8U + component];
            basis[component] = cosine * right - sine * forward;
            basis[8U + component] = sine * right + cosine * forward;
        }
        SIZE_T written{};
        if (WriteProcessMemory(
                process,
                reinterpret_cast<void*>(basis_address),
                basis.data(),
                sizeof(basis),
                &written
            ) == FALSE || written != sizeof(basis)) {
            throw std::runtime_error(
                "controller transform write failed; backup restoration attempted"
            );
        }
        ++writes;
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }

    SIZE_T restored{};
    if (WriteProcessMemory(
            process,
            reinterpret_cast<void*>(basis_address),
            original_basis.data(),
            sizeof(original_basis),
            &restored
        ) == FALSE || restored != sizeof(original_basis)) {
        throw std::runtime_error(
            "controller transform restore failed; cleanup must be retried"
        );
    }
    restore.basis = nullptr;
    std::cout << "camera test: writes=" << writes
              << " backup restored\n";
}

void watch_nearby_rigid_matrices(
    HANDLE const process,
    const Options& options,
    const std::chrono::steady_clock::time_point deadline,
    std::unordered_map<std::uintptr_t, CandidateObservation>& candidates,
    std::uint64_t& dropped,
    std::uint64_t& scanned,
    std::uint32_t& samples
) {
    const auto radius = static_cast<std::uintptr_t>(options.radius_bytes);
    std::vector<std::byte> bytes(
        static_cast<std::size_t>(radius * 2U + 64U)
    );
    while (std::chrono::steady_clock::now() < deadline) {
        for (const auto center : options.near_addresses) {
            const auto base = center > radius ? center - radius : 0U;
            SIZE_T received{};
            if (ReadProcessMemory(
                    process,
                    reinterpret_cast<const void*>(base),
                    bytes.data(),
                    bytes.size(),
                    &received
                ) == FALSE ||
                received < sizeof(float) * 16U) {
                continue;
            }
            scanned += received;
            const auto aligned = (base + 15U) & ~std::uintptr_t{15U};
            auto offset = static_cast<std::size_t>(aligned - base);
            for (; offset + sizeof(float) * 16U <= received;
                 offset += 16U) {
                std::array<float, 16> matrix{};
                std::memcpy(
                    matrix.data(),
                    bytes.data() + offset,
                    sizeof(matrix)
                );
                if (const auto convention =
                        xrfb::detect_rigid_matrix(matrix)) {
                    observe_rigid(
                        base + offset,
                        center,
                        matrix,
                        *convention,
                        candidates,
                        options.max_candidates,
                        dropped
                    );
                }
            }
        }
        ++samples;
        std::this_thread::sleep_for(std::chrono::milliseconds{16});
    }
}

void watch_candidates(
    HANDLE const process,
    const Options& options,
    const std::chrono::steady_clock::time_point deadline,
    std::unordered_map<std::uintptr_t, CandidateObservation>& candidates,
    std::uint64_t& dropped,
    std::uint64_t& scanned,
    std::uint32_t& samples
) {
    while (std::chrono::steady_clock::now() < deadline) {
        for (const auto address : options.watch_addresses) {
            std::array<float, 32> values{};
            const auto wanted =
                (options.projection_only || options.rigid_only)
                ? sizeof(float) * 16U
                : sizeof(values);
            SIZE_T received{};
            if (ReadProcessMemory(
                    process,
                    reinterpret_cast<const void*>(address),
                    values.data(),
                    wanted,
                    &received
                ) != FALSE &&
                received == wanted) {
                scanned += received;
                if (options.projection_only || options.rigid_only) {
                    std::array<float, 16> matrix{};
                    std::copy_n(
                        values.begin(),
                        matrix.size(),
                        matrix.begin()
                    );
                    if (options.projection_only) {
                        if (const auto match =
                                xrfb::detect_perspective_matrix(matrix)) {
                            observe_projection(
                                address,
                                matrix,
                                *match,
                                candidates,
                                options.max_candidates,
                                dropped
                            );
                        }
                    } else if (const auto convention =
                                   xrfb::detect_rigid_matrix(matrix)) {
                        observe_rigid(
                            address,
                            0U,
                            matrix,
                            *convention,
                            candidates,
                            options.max_candidates,
                            dropped
                        );
                    }
                } else if (const auto match =
                               xrfb::detect_camera_matrix_pair(values)) {
                    observe_candidate(
                        address,
                        values,
                        *match,
                        candidates,
                        options.max_candidates,
                        dropped
                    );
                }
            }
        }
        ++samples;
        std::this_thread::sleep_for(std::chrono::milliseconds{16});
    }
}

[[nodiscard]] std::uint32_t find_process_id(
    const wchar_t* const executable
) noexcept {
    const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return 0U;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    std::uint32_t process_id{};
    if (Process32FirstW(snapshot, &entry) != FALSE) {
        do {
            if (_wcsicmp(entry.szExeFile, executable) == 0) {
                process_id = entry.th32ProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry) != FALSE);
    }
    CloseHandle(snapshot);
    return process_id;
}

[[nodiscard]] std::uint32_t wait_for_fh6(
    const std::chrono::milliseconds timeout
) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    do {
        if (const auto process_id = find_process_id(L"forzahorizon6.exe");
            process_id != 0U) {
            return process_id;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
    } while (std::chrono::steady_clock::now() < deadline);
    throw std::runtime_error("timed out waiting for Forza Horizon 6");
}

[[nodiscard]] bool readable_writable_page(const DWORD protection) noexcept {
    if ((protection & (PAGE_GUARD | PAGE_NOACCESS)) != 0U) {
        return false;
    }
    switch (protection & 0xFFU) {
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] bool readable_page(const DWORD protection) noexcept {
    if ((protection & (PAGE_GUARD | PAGE_NOACCESS)) != 0U) {
        return false;
    }
    switch (protection & 0xFFU) {
    case PAGE_READONLY:
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

struct PointerReference {
    std::uintptr_t address{};
    std::uintptr_t allocation_base{};
    std::uintptr_t region_base{};
    std::uint64_t region_size{};
    DWORD protection{};
    DWORD type{};
};

[[nodiscard]] std::vector<PointerReference> scan_pointer_references(
    HANDLE const process,
    const Options& options,
    const std::chrono::steady_clock::time_point deadline,
    std::uint64_t& scanned,
    std::uint64_t& dropped
) {
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    const auto system_minimum = reinterpret_cast<std::uintptr_t>(
        system.lpMinimumApplicationAddress
    );
    const auto system_maximum = reinterpret_cast<std::uintptr_t>(
        system.lpMaximumApplicationAddress
    );
    auto address = options.range_start.value_or(system_minimum);
    auto maximum = system_maximum;
    if (options.range_start.has_value()) {
        const auto bytes = *options.range_bytes;
        maximum = bytes > system_maximum - address
            ? system_maximum
            : address + static_cast<std::uintptr_t>(bytes);
    }
    constexpr SIZE_T chunk_size = 4U * 1024U * 1024U;
    std::vector<std::byte> bytes(chunk_size);
    std::vector<PointerReference> references;
    const auto target = *options.pointer_target;

    while (address < maximum && scanned < options.max_bytes &&
           std::chrono::steady_clock::now() < deadline) {
        MEMORY_BASIC_INFORMATION region{};
        if (VirtualQueryEx(
                process,
                reinterpret_cast<const void*>(address),
                &region,
                sizeof(region)
            ) != sizeof(region)) {
            break;
        }
        const auto region_base = reinterpret_cast<std::uintptr_t>(
            region.BaseAddress
        );
        const auto allocation_base = reinterpret_cast<std::uintptr_t>(
            region.AllocationBase
        );
        const auto region_size = static_cast<std::uint64_t>(region.RegionSize);
        const auto region_end = region_base > maximum - region_size
            ? maximum
            : region_base + region_size;

        if (region.State == MEM_COMMIT && readable_page(region.Protect)) {
            for (auto chunk_address = std::max(region_base, address);
                 chunk_address < region_end && scanned < options.max_bytes &&
                 std::chrono::steady_clock::now() < deadline;) {
                const auto wanted = static_cast<SIZE_T>(std::min<
                    std::uint64_t
                >(chunk_size, region_end - chunk_address));
                SIZE_T received{};
                if (ReadProcessMemory(
                        process,
                        reinterpret_cast<const void*>(chunk_address),
                        bytes.data(),
                        wanted,
                        &received
                    ) != FALSE) {
                    const auto aligned =
                        (chunk_address + sizeof(std::uintptr_t) - 1U) &
                        ~std::uintptr_t{sizeof(std::uintptr_t) - 1U};
                    auto offset = static_cast<std::size_t>(
                        aligned - chunk_address
                    );
                    for (; offset + sizeof(std::uintptr_t) <= received;
                         offset += sizeof(std::uintptr_t)) {
                        std::uintptr_t value{};
                        std::memcpy(
                            &value,
                            bytes.data() + offset,
                            sizeof(value)
                        );
                        if (value != target) {
                            continue;
                        }
                        if (references.size() >= options.max_candidates) {
                            ++dropped;
                            continue;
                        }
                        references.push_back(PointerReference{
                            chunk_address + offset,
                            allocation_base,
                            region_base,
                            region_size,
                            region.Protect,
                            region.Type,
                        });
                    }
                    scanned += received;
                }
                chunk_address += wanted;
            }
        }
        address = region_end > address ? region_end : address + 4096U;
    }
    return references;
}

void print_pointer_results(
    HANDLE const process,
    const std::uintptr_t target,
    const std::vector<PointerReference>& references,
    const std::uint64_t scanned,
    const std::uint64_t dropped
) {
    MEMORY_BASIC_INFORMATION target_region{};
    if (VirtualQueryEx(
            process,
            reinterpret_cast<const void*>(target),
            &target_region,
            sizeof(target_region)
        ) == sizeof(target_region)) {
        const auto region_base = reinterpret_cast<std::uintptr_t>(
            target_region.BaseAddress
        );
        const auto allocation_base = reinterpret_cast<std::uintptr_t>(
            target_region.AllocationBase
        );
        std::cout
            << "target:         0x" << std::hex << target << "\n"
            << "allocation:     0x" << allocation_base << "\n"
            << "region:         0x" << region_base << "\n"
            << "target offset:  0x" << (target - allocation_base) << "\n"
            << "region size:    0x" << target_region.RegionSize << "\n"
            << "protection:     0x" << target_region.Protect << "\n"
            << "type:           0x" << target_region.Type << "\n";
    }
    std::cout << std::dec
              << "bytes scanned:  " << scanned << "\n"
              << "references:     " << references.size() << "\n"
              << "dropped:        " << dropped << "\n";
    for (std::size_t index = 0; index < references.size(); ++index) {
        const auto& reference = references[index];
        std::cout
            << "reference " << index
            << " address=0x" << std::hex << reference.address
            << " allocation=0x" << reference.allocation_base
            << " region=0x" << reference.region_base
            << " region-size=0x" << reference.region_size
            << " protection=0x" << reference.protection
            << " type=0x" << reference.type << std::dec << "\n";
    }
}

[[nodiscard]] bool matrices_differ(
    const std::array<float, 16>& left,
    const std::array<float, 16>& right
) noexcept {
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (std::abs(left[index] - right[index]) > 0.0001F) {
            return true;
        }
    }
    return false;
}

void observe_candidate(
    const std::uintptr_t address,
    const std::array<float, 32>& values,
    const xrfb::CameraMatrixPairMatch& match,
    std::unordered_map<std::uintptr_t, CandidateObservation>& candidates,
    const std::size_t max_candidates,
    std::uint64_t& dropped
) {
    std::array<float, 16> first{};
    std::array<float, 16> second{};
    std::copy_n(values.begin(), first.size(), first.begin());
    std::copy_n(values.begin() + first.size(), second.size(), second.begin());
    const auto& view = match.view_first ? first : second;
    const auto& projection = match.view_first ? second : first;

    const auto found = candidates.find(address);
    if (found == candidates.end()) {
        if (candidates.size() >= max_candidates) {
            ++dropped;
            return;
        }
        CandidateObservation observation{};
        observation.address = address;
        observation.view_address = address + (match.view_first ? 0U : 64U);
        observation.projection_address =
            address + (match.view_first ? 64U : 0U);
        observation.match = match;
        observation.last_view = view;
        observation.last_projection = projection;
        observation.observations = 1U;
        candidates.emplace(address, observation);
        return;
    }

    auto& observation = found->second;
    if (matrices_differ(observation.last_view, view) ||
        matrices_differ(observation.last_projection, projection)) {
        ++observation.changes;
    }
    observation.last_view = view;
    observation.last_projection = projection;
    ++observation.observations;
}

void observe_projection(
    const std::uintptr_t address,
    const std::array<float, 16>& values,
    const xrfb::PerspectiveMatrixMatch& match,
    std::unordered_map<std::uintptr_t, CandidateObservation>& candidates,
    const std::size_t max_candidates,
    std::uint64_t& dropped
) {
    const auto found = candidates.find(address);
    if (found == candidates.end()) {
        if (candidates.size() >= max_candidates) {
            ++dropped;
            return;
        }
        CandidateObservation observation{};
        observation.address = address;
        observation.view_address = 0U;
        observation.projection_address = address;
        observation.match.projection = match;
        observation.last_projection = values;
        observation.observations = 1U;
        observation.has_view = false;
        candidates.emplace(address, observation);
        return;
    }

    auto& observation = found->second;
    if (matrices_differ(observation.last_projection, values)) {
        ++observation.changes;
    }
    observation.last_projection = values;
    ++observation.observations;
}

void observe_rigid(
    const std::uintptr_t address,
    const std::uintptr_t near_projection,
    const std::array<float, 16>& values,
    const xrfb::MatrixConvention convention,
    std::unordered_map<std::uintptr_t, CandidateObservation>& candidates,
    const std::size_t max_candidates,
    std::uint64_t& dropped
) {
    const auto found = candidates.find(address);
    if (found == candidates.end()) {
        if (candidates.size() >= max_candidates) {
            ++dropped;
            return;
        }
        CandidateObservation observation{};
        observation.address = address;
        observation.view_address = address;
        observation.projection_address = near_projection;
        observation.match.view_convention = convention;
        observation.last_view = values;
        observation.observations = 1U;
        observation.has_projection = false;
        candidates.emplace(address, observation);
        return;
    }

    auto& observation = found->second;
    if (matrices_differ(observation.last_view, values)) {
        ++observation.changes;
    }
    observation.last_view = values;
    ++observation.observations;
}

[[nodiscard]] std::uint64_t scan_pass(
    HANDLE const process,
    const Options& options,
    const std::chrono::steady_clock::time_point deadline,
    std::unordered_map<std::uintptr_t, CandidateObservation>& candidates,
    std::uint64_t& dropped
) {
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    const auto system_minimum = reinterpret_cast<std::uintptr_t>(
        system.lpMinimumApplicationAddress
    );
    const auto system_maximum = reinterpret_cast<std::uintptr_t>(
        system.lpMaximumApplicationAddress
    );
    auto address = options.range_start.value_or(system_minimum);
    auto maximum = system_maximum;
    if (options.range_start.has_value()) {
        const auto bytes = *options.range_bytes;
        maximum = bytes > system_maximum - address
            ? system_maximum
            : address + static_cast<std::uintptr_t>(bytes);
    }
    constexpr SIZE_T chunk_size = 1024U * 1024U;
    std::vector<std::byte> bytes(chunk_size);
    std::uint64_t scanned{};

    while (address < maximum && scanned < options.max_bytes &&
           std::chrono::steady_clock::now() < deadline) {
        MEMORY_BASIC_INFORMATION region{};
        if (VirtualQueryEx(
                process,
                reinterpret_cast<const void*>(address),
                &region,
                sizeof(region)
            ) != sizeof(region)) {
            break;
        }
        const auto region_base = reinterpret_cast<std::uintptr_t>(
            region.BaseAddress
        );
        const auto region_size = static_cast<std::uint64_t>(region.RegionSize);
        const auto region_end = region_base > maximum - region_size
            ? maximum
            : region_base + region_size;

        if (region.State == MEM_COMMIT &&
            readable_writable_page(region.Protect)) {
            for (auto chunk_address = std::max(region_base, address);
                 chunk_address < region_end && scanned < options.max_bytes &&
                 std::chrono::steady_clock::now() < deadline;) {
                const auto wanted = static_cast<SIZE_T>(std::min<
                    std::uint64_t
                >(chunk_size, region_end - chunk_address));
                const auto required =
                    (options.projection_only || options.rigid_only)
                    ? sizeof(float) * 16U
                    : sizeof(float) * 32U;
                SIZE_T received{};
                if (ReadProcessMemory(
                        process,
                        reinterpret_cast<const void*>(chunk_address),
                        bytes.data(),
                        wanted,
                        &received
                    ) != FALSE &&
                    received >= required) {
                    const auto alignment = options.wvp_blocks
                        ? std::uintptr_t{256U}
                        : std::uintptr_t{16U};
                    const auto aligned_address =
                        (chunk_address + alignment - 1U) & ~(alignment - 1U);
                    auto offset = static_cast<std::size_t>(
                        aligned_address - chunk_address
                    );
                    for (; offset + required <= received;
                         offset += static_cast<std::size_t>(alignment)) {
                        if (options.projection_only) {
                            std::array<float, 16> projection{};
                            std::memcpy(
                                projection.data(),
                                bytes.data() + offset,
                                sizeof(projection)
                            );
                            if (const auto match =
                                    xrfb::detect_perspective_matrix(
                                        projection
                                    )) {
                                observe_projection(
                                    chunk_address + offset,
                                    projection,
                                    *match,
                                    candidates,
                                    options.max_candidates,
                                    dropped
                                );
                            }
                        } else if (options.rigid_only) {
                            std::array<float, 16> matrix{};
                            std::memcpy(
                                matrix.data(),
                                bytes.data() + offset,
                                sizeof(matrix)
                            );
                            if (const auto convention =
                                    xrfb::detect_rigid_matrix(matrix)) {
                                observe_rigid(
                                    chunk_address + offset,
                                    0U,
                                    matrix,
                                    *convention,
                                    candidates,
                                    options.max_candidates,
                                    dropped
                                );
                            }
                        } else if (options.wvp_blocks) {
                            std::array<float, 32> values{};
                            std::memcpy(
                                values.data(),
                                bytes.data() + offset,
                                sizeof(values)
                            );
                            std::array<float, 16> projection{};
                            std::copy_n(
                                values.begin() + 16U,
                                projection.size(),
                                projection.begin()
                            );
                            if (const auto match =
                                    xrfb::detect_perspective_matrix(
                                        projection
                                    )) {
                                observe_candidate(
                                    chunk_address + offset,
                                    values,
                                    xrfb::CameraMatrixPairMatch{
                                        true,
                                        xrfb::MatrixConvention::row_vector,
                                        *match,
                                    },
                                    candidates,
                                    options.max_candidates,
                                    dropped
                                );
                            }
                        } else {
                            std::array<float, 32> values{};
                            std::memcpy(
                                values.data(),
                                bytes.data() + offset,
                                sizeof(values)
                            );
                            if (const auto match =
                                    xrfb::detect_camera_matrix_pair(values)) {
                                observe_candidate(
                                    chunk_address + offset,
                                    values,
                                    *match,
                                    candidates,
                                    options.max_candidates,
                                    dropped
                                );
                            }
                        }
                    }
                    scanned += received;
                }
                chunk_address += wanted;
            }
        }
        address = region_end > address ? region_end : address + 4096U;
    }
    return scanned;
}

void print_results(
    const std::unordered_map<std::uintptr_t, CandidateObservation>& candidates,
    const std::uint64_t dropped,
    const std::uint32_t passes,
    const std::uint64_t scanned,
    const bool dump_values,
    const std::optional<float> aspect_ratio
) {
    std::vector<CandidateObservation> sorted;
    sorted.reserve(candidates.size());
    for (const auto& [address, observation] : candidates) {
        (void)address;
        if (aspect_ratio.has_value() &&
            (!observation.has_projection ||
             std::abs(
                 observation.match.projection.aspect_ratio - *aspect_ratio
             ) > 0.01F)) {
            continue;
        }
        sorted.push_back(observation);
    }
    std::sort(
        sorted.begin(),
        sorted.end(),
        [](const auto& left, const auto& right) {
            if (left.changes != right.changes) {
                return left.changes > right.changes;
            }
            return left.observations > right.observations;
        }
    );

    std::cout
        << "passes:         " << passes << "\n"
        << "bytes scanned:  " << scanned << "\n"
        << "candidates:     " << sorted.size() << "\n"
        << "dropped:        " << dropped << "\n";
    const auto count = std::min<std::size_t>(sorted.size(), 64U);
    for (std::size_t index = 0; index < count; ++index) {
        const auto& candidate = sorted[index];
        std::cout
            << "candidate " << index;
        if (candidate.has_view) {
            std::cout << " view=0x" << std::hex
                      << candidate.view_address;
        }
        if (candidate.has_projection) {
            std::cout
                << " projection=0x" << std::hex
                << candidate.projection_address
                << std::dec
                << " aspect=" << std::fixed << std::setprecision(4)
                << candidate.match.projection.aspect_ratio
                << " convention="
                << (candidate.match.projection.convention ==
                            xrfb::MatrixConvention::row_vector
                        ? "row"
                        : "column");
        } else {
            if (candidate.projection_address != 0U) {
                std::cout
                    << " near-projection=0x" << std::hex
                    << candidate.projection_address << std::dec;
            }
            std::cout << " convention="
                << (candidate.match.view_convention ==
                            xrfb::MatrixConvention::row_vector
                        ? "row"
                        : "column");
        }
        std::cout << std::dec
                  << " observations=" << candidate.observations
                  << " changes=" << candidate.changes << "\n";
        if (dump_values) {
            const auto& values = candidate.has_view
                ? candidate.last_view
                : candidate.last_projection;
            std::cout << std::fixed << std::setprecision(6);
            for (std::size_t row = 0; row < 4U; ++row) {
                std::cout << "  [";
                for (std::size_t column = 0; column < 4U; ++column) {
                    if (column != 0U) {
                        std::cout << ", ";
                    }
                    std::cout << values[row * 4U + column];
                }
                std::cout << "]\n";
            }
        }
    }
}

}  // namespace

int main(const int argc, char** const argv) {
    try {
        const auto options = parse_options(argc, argv);
        const auto process_id = options.process_id.has_value()
            ? *options.process_id
            : wait_for_fh6(std::chrono::milliseconds{options.wait_ms});
        auto process_access = PROCESS_QUERY_INFORMATION | PROCESS_VM_READ;
        if (options.packed_camera_address.has_value() ||
            options.controller_transform_address.has_value()) {
            process_access |= PROCESS_VM_OPERATION | PROCESS_VM_WRITE;
        }
        const auto process = OpenProcess(
            process_access,
            FALSE,
            process_id
        );
        if (process == nullptr) {
            throw std::runtime_error(
                "OpenProcess(read-only) failed with Windows error " +
                std::to_string(GetLastError())
            );
        }

        std::cout << "FH6 process:    " << process_id << "\n";
        if (options.packed_camera_address.has_value()) {
            run_packed_camera_yaw_test(
                process,
                *options.packed_camera_address,
                options.camera_test_yaw_degrees,
                options.camera_test_seconds
            );
            CloseHandle(process);
            return 0;
        }
        if (options.controller_transform_address.has_value()) {
            run_controller_transform_yaw_test(
                process,
                *options.controller_transform_address,
                options.camera_test_yaw_degrees,
                options.camera_test_seconds
            );
            CloseHandle(process);
            return 0;
        }
        if (options.raw_address.has_value()) {
            dump_raw_constant_block(process, *options.raw_address);
            CloseHandle(process);
            return 0;
        }
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::seconds{options.duration_seconds};
        if (options.pointer_target.has_value()) {
            std::uint64_t scanned{};
            std::uint64_t dropped{};
            const auto references = scan_pointer_references(
                process,
                options,
                deadline,
                scanned,
                dropped
            );
            print_pointer_results(
                process,
                *options.pointer_target,
                references,
                scanned,
                dropped
            );
            CloseHandle(process);
            return 0;
        }
        std::unordered_map<std::uintptr_t, CandidateObservation> candidates;
        std::uint64_t dropped{};
        std::uint64_t scanned{};
        std::uint32_t passes{};
        if (!options.near_addresses.empty()) {
            watch_nearby_rigid_matrices(
                process,
                options,
                deadline,
                candidates,
                dropped,
                scanned,
                passes
            );
        } else if (!options.watch_addresses.empty()) {
            watch_candidates(
                process,
                options,
                deadline,
                candidates,
                dropped,
                scanned,
                passes
            );
        } else {
            do {
                scanned += scan_pass(
                    process,
                    options,
                    deadline,
                    candidates,
                    dropped
                );
                ++passes;
            } while (std::chrono::steady_clock::now() < deadline);
        }
        CloseHandle(process);
        print_results(
            candidates,
            dropped,
            passes,
            scanned,
            options.dump_values,
            options.aspect_ratio
        );
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "xrfb-camera-probe: " << error.what() << "\n";
        return 1;
    }
}

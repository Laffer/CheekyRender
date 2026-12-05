#pragma once

#include <cstdint>

namespace xrfb {

struct DlssSrWatchdogConfig {
    std::uint32_t warmup_samples{180U};
    std::uint32_t sustained_slow_samples{30U};
    std::uint32_t cooldown_samples{3600U};
    double slowdown_ratio{1.55};
    std::uint32_t minimum_slowdown_microseconds{900U};
};

struct DlssSrWatchdogObservation {
    bool recovery_requested{};
    std::uint32_t sample_microseconds{};
    std::uint32_t smoothed_microseconds{};
    std::uint32_t baseline_microseconds{};
    std::uint32_t threshold_microseconds{};
    std::uint32_t sustained_slow_samples{};
    std::uint64_t signature{};
};

// Learns the normal DLSS-SR cost for one fixed crop configuration and requests
// recovery only after a large, persistent regression. Configuration changes
// discard the old baseline rather than comparing unlike workloads.
class DlssSrWatchdog {
public:
    explicit DlssSrWatchdog(
        DlssSrWatchdogConfig config = {}
    ) noexcept;

    [[nodiscard]] DlssSrWatchdogObservation observe(
        std::uint64_t signature,
        std::uint32_t sample_microseconds
    ) noexcept;

    void reset() noexcept;

private:
    void reset_for_signature(std::uint64_t signature) noexcept;

    DlssSrWatchdogConfig config_{};
    std::uint64_t signature_{};
    std::uint64_t smoothed_microseconds_times_16_{};
    std::uint32_t baseline_microseconds_{};
    std::uint32_t sample_count_{};
    std::uint32_t sustained_slow_samples_{};
    std::uint32_t cooldown_samples_remaining_{};
};

}  // namespace xrfb

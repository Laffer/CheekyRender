#include "xrfb/dlss_sr_watchdog.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace xrfb {
namespace {

[[nodiscard]] std::uint32_t saturating_u32(
    const std::uint64_t value
) noexcept {
    return static_cast<std::uint32_t>((std::min)(
        value,
        static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max())
    ));
}

}  // namespace

DlssSrWatchdog::DlssSrWatchdog(DlssSrWatchdogConfig config) noexcept
    : config_{config} {
    config_.warmup_samples = (std::max)(config_.warmup_samples, 1U);
    config_.sustained_slow_samples =
        (std::max)(config_.sustained_slow_samples, 1U);
    config_.slowdown_ratio = (std::max)(config_.slowdown_ratio, 1.01);
}

void DlssSrWatchdog::reset_for_signature(
    const std::uint64_t signature
) noexcept {
    signature_ = signature;
    smoothed_microseconds_times_16_ = 0U;
    baseline_microseconds_ = 0U;
    sample_count_ = 0U;
    sustained_slow_samples_ = 0U;
    cooldown_samples_remaining_ = 0U;
}

void DlssSrWatchdog::reset() noexcept {
    reset_for_signature(0U);
}

DlssSrWatchdogObservation DlssSrWatchdog::observe(
    const std::uint64_t signature,
    const std::uint32_t sample_microseconds
) noexcept {
    DlssSrWatchdogObservation observation{};
    observation.signature = signature;
    observation.sample_microseconds = sample_microseconds;
    if (signature == 0U || sample_microseconds == 0U) {
        return observation;
    }
    if (signature_ != signature) {
        reset_for_signature(signature);
    }

    ++sample_count_;
    const auto scaled_sample = static_cast<std::uint64_t>(
        sample_microseconds
    ) * 16U;
    if (smoothed_microseconds_times_16_ == 0U) {
        smoothed_microseconds_times_16_ = scaled_sample;
    } else {
        smoothed_microseconds_times_16_ =
            (smoothed_microseconds_times_16_ * 15U + scaled_sample) / 16U;
    }
    const auto smoothed = saturating_u32(
        (smoothed_microseconds_times_16_ + 8U) / 16U
    );

    if (sample_count_ <= config_.warmup_samples) {
        baseline_microseconds_ = smoothed;
    } else if (smoothed < baseline_microseconds_) {
        // Follow genuine improvements gradually. A single unusually fast
        // sample cannot make the detector hypersensitive.
        baseline_microseconds_ = saturating_u32(
            (static_cast<std::uint64_t>(baseline_microseconds_) * 31U +
             smoothed) / 32U
        );
    }

    const auto ratio_threshold = saturating_u32(
        static_cast<std::uint64_t>(std::ceil(
            static_cast<double>(baseline_microseconds_) *
            config_.slowdown_ratio
        ))
    );
    const auto delta_threshold = saturating_u32(
        static_cast<std::uint64_t>(baseline_microseconds_) +
        config_.minimum_slowdown_microseconds
    );
    const auto threshold = (std::max)(ratio_threshold, delta_threshold);

    if (cooldown_samples_remaining_ != 0U) {
        --cooldown_samples_remaining_;
        sustained_slow_samples_ = 0U;
    } else if (sample_count_ > config_.warmup_samples) {
        if (smoothed >= threshold) {
            ++sustained_slow_samples_;
        } else {
            sustained_slow_samples_ = 0U;
        }
        if (sustained_slow_samples_ >= config_.sustained_slow_samples) {
            observation.recovery_requested = true;
            cooldown_samples_remaining_ = config_.cooldown_samples;
        }
    }

    observation.smoothed_microseconds = smoothed;
    observation.baseline_microseconds = baseline_microseconds_;
    observation.threshold_microseconds = threshold;
    observation.sustained_slow_samples = sustained_slow_samples_;
    if (observation.recovery_requested) {
        sustained_slow_samples_ = 0U;
    }
    return observation;
}

}  // namespace xrfb

#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace xrfb::fh6 {

struct WeatherFieldDefinition {
    const wchar_t* label{};
    int minimum_tick{};
    int maximum_tick{};
    float units_per_tick{1.0F};
    int precision{2};
    const wchar_t* suffix{L""};
};

inline constexpr std::size_t weather_field_count = 33U;

[[nodiscard]] std::span<const WeatherFieldDefinition>
weather_field_definitions() noexcept;

class WeatherTunerSession {
public:
    WeatherTunerSession();
    WeatherTunerSession(const WeatherTunerSession&) = delete;
    WeatherTunerSession& operator=(const WeatherTunerSession&) = delete;
    ~WeatherTunerSession();

    [[nodiscard]] bool attach(std::wstring& status);
    void detach(bool restore_overrides = true) noexcept;

    [[nodiscard]] bool attached() const noexcept;
    [[nodiscard]] std::wstring profile_name() const;
    [[nodiscard]] std::wstring status() const;
    [[nodiscard]] bool healthy() const noexcept;
    [[nodiscard]] bool overridden(std::size_t field_index) const noexcept;
    [[nodiscard]] bool time_overridden() const noexcept;

    [[nodiscard]] std::optional<float> current_hour(
        std::wstring& error
    ) const;
    [[nodiscard]] bool set_hour(float hour, std::wstring& error);

    [[nodiscard]] std::optional<float> current_value(
        std::size_t field_index,
        std::wstring& error
    ) const;
    [[nodiscard]] bool set_value(
        std::size_t field_index,
        float value,
        std::wstring& error
    );
    [[nodiscard]] bool restore_all(std::wstring& status) noexcept;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace xrfb::fh6

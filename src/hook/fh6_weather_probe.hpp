#pragma once

#include "fh6_driver_hook.hpp"

#include <Windows.h>

namespace xrfb::fh6 {

[[nodiscard]] bool start_weather_probe(
    HMODULE game_module,
    LogSink log_sink
) noexcept;

void stop_weather_probe() noexcept;

}  // namespace xrfb::fh6

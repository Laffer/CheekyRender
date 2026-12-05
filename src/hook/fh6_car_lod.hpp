#pragma once

#include "xrfb/control_protocol.hpp"

#include <Windows.h>

namespace xrfb::fh6 {

using CarLodControlProvider = ControlBlockV1* (*)() noexcept;
using CarLodLogSink = void (*)(const char* message) noexcept;

[[nodiscard]] bool start_car_lod_controller(
    HMODULE game_module,
    CarLodControlProvider control_provider,
    CarLodLogSink log_sink
) noexcept;

void stop_car_lod_controller() noexcept;

}  // namespace xrfb::fh6

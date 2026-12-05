#pragma once

#include "xrfb/control_protocol.hpp"

namespace xrfb::fh6 {

void update_time_control(ControlBlockV1* control) noexcept;
void stop_time_control() noexcept;

}  // namespace xrfb::fh6

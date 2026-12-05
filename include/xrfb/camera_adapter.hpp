#pragma once

#include "xrfb/camera_adapter_abi.h"

namespace xrfb {

enum class CameraAdapterValidation {
    valid,
    struct_too_small,
    incompatible_abi,
    missing_identity,
    missing_status,
    missing_callbacks,
    unsafe_capabilities,
};

[[nodiscard]] CameraAdapterValidation validate_camera_adapter(
    const xrfb_camera_adapter_v1& adapter
) noexcept;

}  // namespace xrfb

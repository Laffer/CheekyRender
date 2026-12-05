#include "xrfb/camera_adapter.hpp"

namespace xrfb {

CameraAdapterValidation validate_camera_adapter(
    const xrfb_camera_adapter_v1& adapter
) noexcept {
    if (adapter.struct_size < sizeof(xrfb_camera_adapter_v1)) {
        return CameraAdapterValidation::struct_too_small;
    }
    if (adapter.abi_major != XRFB_CAMERA_ADAPTER_ABI_MAJOR) {
        return CameraAdapterValidation::incompatible_abi;
    }
    if (adapter.adapter_id == nullptr || adapter.display_name == nullptr) {
        return CameraAdapterValidation::missing_identity;
    }
    if (adapter.implementation_status == nullptr) {
        return CameraAdapterValidation::missing_status;
    }
    if (adapter.probe == nullptr || adapter.begin_view == nullptr ||
        adapter.end_view == nullptr || adapter.shutdown == nullptr) {
        return CameraAdapterValidation::missing_callbacks;
    }
    constexpr auto write_capabilities =
        XRFB_CAMERA_CAP_MONO_POSE |
        XRFB_CAMERA_CAP_STEREO_POSE |
        XRFB_CAMERA_CAP_PROJECTION;
    if ((adapter.capabilities & write_capabilities) != 0U &&
        (adapter.capabilities & XRFB_CAMERA_CAP_REVERSIBLE) == 0U) {
        return CameraAdapterValidation::unsafe_capabilities;
    }
    return CameraAdapterValidation::valid;
}

}  // namespace xrfb

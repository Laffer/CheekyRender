#include "test_support.hpp"

#include "xrfb/camera_adapter.hpp"

#include <cstdint>

namespace {

xrfb_camera_result probe(
    const xrfb_game_image_v1*,
    xrfb_camera_session_v1*,
    char*,
    std::uint32_t
) {
    return XRFB_CAMERA_PROFILE_INCOMPLETE;
}

xrfb_camera_result begin_view(
    xrfb_camera_session_v1*,
    const xrfb_camera_view_v1*,
    char*,
    std::uint32_t
) {
    return XRFB_CAMERA_NOT_READY;
}

xrfb_camera_result end_view(
    xrfb_camera_session_v1*,
    char*,
    std::uint32_t
) {
    return XRFB_CAMERA_OK;
}

void shutdown(xrfb_camera_session_v1*) {}

[[nodiscard]] xrfb_camera_adapter_v1 valid_adapter() {
    xrfb_camera_adapter_v1 adapter{};
    adapter.struct_size = sizeof(adapter);
    adapter.abi_major = XRFB_CAMERA_ADAPTER_ABI_MAJOR;
    adapter.abi_minor = XRFB_CAMERA_ADAPTER_ABI_MINOR;
    adapter.adapter_id = "test";
    adapter.display_name = "Test adapter";
    adapter.implementation_status = "test only";
    adapter.capabilities = XRFB_CAMERA_CAP_NONE;
    adapter.probe = &probe;
    adapter.begin_view = &begin_view;
    adapter.end_view = &end_view;
    adapter.shutdown = &shutdown;
    return adapter;
}

}  // namespace

XRFB_TEST(camera_adapter_accepts_complete_read_only_contract) {
    const auto adapter = valid_adapter();
    XRFB_REQUIRE(
        xrfb::validate_camera_adapter(adapter) ==
        xrfb::CameraAdapterValidation::valid
    );
}

XRFB_TEST(camera_adapter_requires_restore_for_write_capabilities) {
    auto adapter = valid_adapter();
    adapter.capabilities = XRFB_CAMERA_CAP_MONO_POSE;
    XRFB_REQUIRE(
        xrfb::validate_camera_adapter(adapter) ==
        xrfb::CameraAdapterValidation::unsafe_capabilities
    );

    adapter.capabilities |= XRFB_CAMERA_CAP_REVERSIBLE;
    XRFB_REQUIRE(
        xrfb::validate_camera_adapter(adapter) ==
        xrfb::CameraAdapterValidation::valid
    );
}

XRFB_TEST(camera_adapter_rejects_missing_callbacks_and_wrong_abi) {
    auto adapter = valid_adapter();
    adapter.end_view = nullptr;
    XRFB_REQUIRE(
        xrfb::validate_camera_adapter(adapter) ==
        xrfb::CameraAdapterValidation::missing_callbacks
    );

    adapter = valid_adapter();
    ++adapter.abi_major;
    XRFB_REQUIRE(
        xrfb::validate_camera_adapter(adapter) ==
        xrfb::CameraAdapterValidation::incompatible_abi
    );
}

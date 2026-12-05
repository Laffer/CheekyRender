#include "xrfb/game_adapter_abi.h"
#include "xrfb/camera_adapter_abi.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>

namespace {

const char* const executable_names[] = {
    "forzahorizon6.exe",
};

const char* const package_families[] = {
    "Microsoft.ForteBaseGame_8wekyb3d8bbwe",
};

constexpr char validated_package[] =
    "Microsoft.ForteBaseGame_3.403.798.0_x64__8wekyb3d8bbwe";
constexpr std::uint64_t validated_image_size = 183543296U;

void set_diagnostic(
    char* const diagnostic,
    const std::uint32_t capacity,
    const char* const message
) {
    if (diagnostic != nullptr && capacity != 0U) {
        strncpy_s(diagnostic, capacity, message, _TRUNCATE);
    }
}

xrfb_camera_result probe_camera(
    const xrfb_game_image_v1* const image,
    xrfb_camera_session_v1* const session,
    char* const diagnostic,
    const std::uint32_t diagnostic_capacity
) {
    if (image == nullptr || session == nullptr ||
        image->struct_size < sizeof(xrfb_game_image_v1) ||
        session->struct_size < sizeof(xrfb_camera_session_v1) ||
        image->executable_name == nullptr ||
        image->package_full_name == nullptr) {
        set_diagnostic(
            diagnostic,
            diagnostic_capacity,
            "invalid FH6 camera probe arguments"
        );
        return XRFB_CAMERA_INVALID_ARGUMENT;
    }
    if (_stricmp(image->executable_name, "forzahorizon6.exe") != 0 ||
        std::strcmp(image->package_full_name, validated_package) != 0 ||
        image->image_size != validated_image_size) {
        set_diagnostic(
            diagnostic,
            diagnostic_capacity,
            "unsupported FH6 build; camera writes remain disabled"
        );
        return XRFB_CAMERA_UNSUPPORTED_BUILD;
    }

    session->capabilities = XRFB_CAMERA_CAP_NONE;
    session->binding_generation = 0U;
    session->context = nullptr;
    session->profile_id = "fh6-3.403.798.0-discovery";
    set_diagnostic(
        diagnostic,
        diagnostic_capacity,
        "FH6 build recognized; camera signatures are not validated yet"
    );
    return XRFB_CAMERA_PROFILE_INCOMPLETE;
}

xrfb_camera_result begin_camera_view(
    xrfb_camera_session_v1*,
    const xrfb_camera_view_v1*,
    char* const diagnostic,
    const std::uint32_t diagnostic_capacity
) {
    set_diagnostic(
        diagnostic,
        diagnostic_capacity,
        "FH6 camera binding is not active"
    );
    return XRFB_CAMERA_NOT_READY;
}

xrfb_camera_result end_camera_view(
    xrfb_camera_session_v1*,
    char*,
    std::uint32_t
) {
    return XRFB_CAMERA_OK;
}

void shutdown_camera(xrfb_camera_session_v1* const session) {
    if (session != nullptr) {
        session->capabilities = XRFB_CAMERA_CAP_NONE;
        session->binding_generation = 0U;
        session->context = nullptr;
        session->profile_id = nullptr;
    }
}

}  // namespace

extern "C" XRFB_ADAPTER_EXPORT int xrfb_adapter_query(
    const uint16_t requested_major,
    xrfb_game_adapter_v1* const adapter
) {
    if (requested_major != XRFB_ADAPTER_ABI_MAJOR || adapter == nullptr ||
        adapter->struct_size < sizeof(xrfb_game_adapter_v1)) {
        return 0;
    }

    adapter->struct_size = sizeof(xrfb_game_adapter_v1);
    adapter->abi_major = XRFB_ADAPTER_ABI_MAJOR;
    adapter->abi_minor = XRFB_ADAPTER_ABI_MINOR;
    adapter->adapter_id = "fh6";
    adapter->display_name = "Forza Horizon 6";
    adapter->graphics_api = XRFB_GRAPHICS_D3D12;
    adapter->capabilities = XRFB_CAP_DISCOVERY;
    adapter->executable_name_count =
        static_cast<uint32_t>(std::size(executable_names));
    adapter->executable_names = executable_names;
    adapter->package_family_count =
        static_cast<uint32_t>(std::size(package_families));
    adapter->package_families = package_families;
    adapter->implementation_status =
        "Capture validated; camera profile is fail-closed pending signatures";
    return 1;
}

extern "C" XRFB_ADAPTER_EXPORT int xrfb_camera_adapter_query(
    const uint16_t requested_major,
    xrfb_camera_adapter_v1* const adapter
) {
    if (requested_major != XRFB_CAMERA_ADAPTER_ABI_MAJOR ||
        adapter == nullptr ||
        adapter->struct_size < sizeof(xrfb_camera_adapter_v1)) {
        return 0;
    }

    adapter->struct_size = sizeof(xrfb_camera_adapter_v1);
    adapter->abi_major = XRFB_CAMERA_ADAPTER_ABI_MAJOR;
    adapter->abi_minor = XRFB_CAMERA_ADAPTER_ABI_MINOR;
    adapter->adapter_id = "fh6";
    adapter->display_name = "Forza Horizon 6 camera";
    adapter->implementation_status =
        "Build fingerprint recognized; camera signatures pending";
    adapter->capabilities = XRFB_CAMERA_CAP_NONE;
    adapter->probe = &probe_camera;
    adapter->begin_view = &begin_camera_view;
    adapter->end_view = &end_camera_view;
    adapter->shutdown = &shutdown_camera;
    return 1;
}

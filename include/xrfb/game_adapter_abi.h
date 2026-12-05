#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XRFB_ADAPTER_ABI_MAJOR 1U
#define XRFB_ADAPTER_ABI_MINOR 0U

#if defined(_WIN32) && defined(XRFB_ADAPTER_BUILD)
#define XRFB_ADAPTER_EXPORT __declspec(dllexport)
#elif defined(_WIN32)
#define XRFB_ADAPTER_EXPORT __declspec(dllimport)
#else
#define XRFB_ADAPTER_EXPORT
#endif

typedef enum xrfb_graphics_api {
    XRFB_GRAPHICS_UNKNOWN = 0,
    XRFB_GRAPHICS_D3D11 = 1,
    XRFB_GRAPHICS_D3D12 = 2
} xrfb_graphics_api;

typedef enum xrfb_adapter_capability {
    XRFB_CAP_NONE = 0,
    XRFB_CAP_DISCOVERY = 1U << 0U,
    XRFB_CAP_CAMERA_POSE = 1U << 1U,
    XRFB_CAP_PROJECTION = 1U << 2U,
    XRFB_CAP_DEPTH_CAPTURE = 1U << 3U,
    XRFB_CAP_GAME_STATE = 1U << 4U
} xrfb_adapter_capability;

typedef struct xrfb_game_adapter_v1 {
    uint32_t struct_size;
    uint16_t abi_major;
    uint16_t abi_minor;
    const char* adapter_id;
    const char* display_name;
    xrfb_graphics_api graphics_api;
    uint32_t capabilities;
    uint32_t executable_name_count;
    const char* const* executable_names;
    uint32_t package_family_count;
    const char* const* package_families;
    const char* implementation_status;
} xrfb_game_adapter_v1;

typedef int (*xrfb_adapter_query_fn)(
    uint16_t requested_major,
    xrfb_game_adapter_v1* adapter
);

XRFB_ADAPTER_EXPORT int xrfb_adapter_query(
    uint16_t requested_major,
    xrfb_game_adapter_v1* adapter
);

#ifdef __cplusplus
}
#endif


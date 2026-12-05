#pragma once

#include "xrfb/game_adapter_abi.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XRFB_CAMERA_ADAPTER_ABI_MAJOR 1U
#define XRFB_CAMERA_ADAPTER_ABI_MINOR 0U

typedef enum xrfb_camera_result {
    XRFB_CAMERA_OK = 1,
    XRFB_CAMERA_NOT_READY = 0,
    XRFB_CAMERA_INVALID_ARGUMENT = -1,
    XRFB_CAMERA_UNSUPPORTED_BUILD = -2,
    XRFB_CAMERA_PROFILE_INCOMPLETE = -3,
    XRFB_CAMERA_BINDING_LOST = -4,
    XRFB_CAMERA_APPLY_FAILED = -5
} xrfb_camera_result;

typedef enum xrfb_image_fingerprint_flag {
    XRFB_IMAGE_FINGERPRINT_NONE = 0,
    XRFB_IMAGE_FINGERPRINT_SHA256_VALID = 1U << 0U,
    XRFB_IMAGE_FINGERPRINT_PACKAGE_VALID = 1U << 1U,
    XRFB_IMAGE_FINGERPRINT_PE_VALID = 1U << 2U
} xrfb_image_fingerprint_flag;

typedef enum xrfb_camera_capability {
    XRFB_CAMERA_CAP_NONE = 0,
    XRFB_CAMERA_CAP_MONO_POSE = 1U << 0U,
    XRFB_CAMERA_CAP_STEREO_POSE = 1U << 1U,
    XRFB_CAMERA_CAP_PROJECTION = 1U << 2U,
    XRFB_CAMERA_CAP_REVERSIBLE = 1U << 3U
} xrfb_camera_capability;

typedef enum xrfb_camera_eye {
    XRFB_CAMERA_EYE_MONO = 0,
    XRFB_CAMERA_EYE_LEFT = 1,
    XRFB_CAMERA_EYE_RIGHT = 2
} xrfb_camera_eye;

typedef struct xrfb_game_image_v1 {
    uint32_t struct_size;
    uint32_t process_id;
    uint64_t module_base;
    uint64_t image_size;
    uint64_t pe_timestamp;
    uint64_t file_write_time;
    uint32_t fingerprint_flags;
    uint8_t image_sha256[32];
    const char* executable_name;
    const char* package_full_name;
} xrfb_game_image_v1;

typedef struct xrfb_camera_session_v1 {
    uint32_t struct_size;
    uint32_t capabilities;
    uint64_t binding_generation;
    void* context;
    const char* profile_id;
} xrfb_camera_session_v1;

typedef struct xrfb_camera_view_v1 {
    uint32_t struct_size;
    uint32_t eye;
    uint64_t render_id;
    uint32_t view_index;
    uint32_t view_count;
    float orientation_xyzw[4];
    float position_xyz[3];
    float world_scale;
    float fov_left_right_up_down[4];
    float near_z;
    float far_z;
    float ipd_offset_m;
    float convergence_m;
} xrfb_camera_view_v1;

typedef xrfb_camera_result (*xrfb_camera_probe_fn)(
    const xrfb_game_image_v1* image,
    xrfb_camera_session_v1* session,
    char* diagnostic,
    uint32_t diagnostic_capacity
);

typedef xrfb_camera_result (*xrfb_camera_begin_view_fn)(
    xrfb_camera_session_v1* session,
    const xrfb_camera_view_v1* view,
    char* diagnostic,
    uint32_t diagnostic_capacity
);

typedef xrfb_camera_result (*xrfb_camera_end_view_fn)(
    xrfb_camera_session_v1* session,
    char* diagnostic,
    uint32_t diagnostic_capacity
);

typedef void (*xrfb_camera_shutdown_fn)(
    xrfb_camera_session_v1* session
);

typedef struct xrfb_camera_adapter_v1 {
    uint32_t struct_size;
    uint16_t abi_major;
    uint16_t abi_minor;
    const char* adapter_id;
    const char* display_name;
    const char* implementation_status;
    uint32_t capabilities;
    xrfb_camera_probe_fn probe;
    xrfb_camera_begin_view_fn begin_view;
    xrfb_camera_end_view_fn end_view;
    xrfb_camera_shutdown_fn shutdown;
} xrfb_camera_adapter_v1;

typedef int (*xrfb_camera_adapter_query_fn)(
    uint16_t requested_major,
    xrfb_camera_adapter_v1* adapter
);

XRFB_ADAPTER_EXPORT int xrfb_camera_adapter_query(
    uint16_t requested_major,
    xrfb_camera_adapter_v1* adapter
);

#ifdef __cplusplus
}
#endif

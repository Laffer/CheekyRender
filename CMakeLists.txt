cmake_minimum_required(VERSION 3.24)

project(
    CheekyRender
    VERSION 0.2.3
    DESCRIPTION "Game-agnostic flat-to-XR rendering bridge"
    LANGUAGES C CXX
)

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/openxr/xrfb_quad.hlsl" XRFB_QUAD_HLSL)
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/openxr/xrfb_quad_shader.hpp.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/xrfb_quad_shader.hpp"
    @ONLY
)

if(NOT WIN32)
    message(FATAL_ERROR "CheekyRender currently supports Windows only")
endif()

enable_language(ASM_MASM)

option(XRFB_BUILD_TESTS "Build CheekyRender tests" ON)
option(XRFB_NATIVE_HISTORY_TRACE "Build the bounded FH6 native camera-history trace" OFF)
option(XRFB_OBJECT_HISTORY_TRACE "Build the bounded FH6 object-transform observer" OFF)
option(XRFB_NATIVE_MOTION_TRACE "Build the bounded AFW native depth/velocity readback" OFF)
option(XRFB_AFW_HISTORY_TRACE "Build the bounded AFW history shader-selection observer" OFF)
unset(XRFB_AFW_QUALITY_CAPTURE CACHE) # Retired: production history repair is always included.
option(XRFB_GPU_CRASH_DIAGNOSTICS "Build the explicitly approved D3D12/DRED crash diagnostics" OFF)
option(
    XRFB_BUILD_DXGI_PROXY
    "Build the deployable DXGI proxy used by the FH6 adapter"
    ON
)
option(
    XRFB_BUILD_DXGI_DIAGNOSTICS
    "Build isolated DXGI proxy smoke-test applications"
    ON
)
option(
    XRFB_DIAGNOSTIC_SKIP_D3D12_IAT_PROBE
    "Log DXGI process attach and skip the early D3D12 IAT probe"
    OFF
)
option(
    XRFB_ENABLE_FH6_DEPLOYMENT
    "Enable automatic deployment of the current hook into FH6"
    ON
)
option(
    XRFB_BUILD_FH6_DIAGNOSTICS
    "Build the obsolete FH6 camera probe/lab investigation tools"
    OFF
)
option(
    XRFB_BUILD_OPENXR_HOST
    "Build the minimal OpenXR D3D12 quad compositor"
    ON
)
set(XRFB_AFW_RUNTIME_DLL "" CACHE FILEPATH
    "Optional user-provided PDAFWPlugin.dll for local builds")
set(XRFB_DLSS_SDK_ROOT "${CMAKE_BINARY_DIR}/_deps/dlss-sdk" CACHE PATH
    "NVIDIA DLSS SDK root for host-side AFR DLSS-FG")
option(XRFB_ENABLE_DLSS_FG "Enable native DLSS frame generation when the SDK is present" ON)

if(XRFB_BUILD_OPENXR_HOST)
    include(FetchContent)
    set(BUILD_FORCE_GENERATION OFF CACHE BOOL "" FORCE)
    set(BUILD_LOADER ON CACHE BOOL "" FORCE)
    set(BUILD_WITH_SYSTEM_JSONCPP OFF CACHE BOOL "" FORCE)
    set(DYNAMIC_LOADER OFF CACHE BOOL "" FORCE)
    set(INSTALL_SYMBOLS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        openxr_sdk
        URL
            "https://github.com/KhronosGroup/OpenXR-SDK/archive/refs/tags/release-1.1.61.tar.gz"
        URL_HASH
            "SHA256=d5e2773d282642e6e250bd10266f316fc3ff3b8602c83db009a1f434205998e6"
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        EXCLUDE_FROM_ALL
    )
    FetchContent_MakeAvailable(openxr_sdk)
endif()

add_library(
    xrfb_core
    STATIC
    src/core/adapter_loader.cpp
    src/core/camera_adapter.cpp
    src/core/camera_transform.cpp
    src/core/color_grading.cpp
    src/core/control_protocol.cpp
    src/core/deployment.cpp
    src/core/dlss_sr_watchdog.cpp
    src/core/fh6_driver_profile.cpp
    src/core/fh6_user_config.cpp
    src/core/frame_transport_protocol.cpp
    src/core/frame_scheduler.cpp
    src/core/fh6_discovered_profile.cpp
    src/core/hdr_color.cpp
    src/core/matrix_telemetry.cpp
    src/core/packed_camera.cpp
    src/core/resolution.cpp
    src/core/reprojection.cpp
    src/core/runtime_settings.cpp
    src/core/sdr_color.cpp
    src/platform/windows/shared_control_region.cpp
)

target_include_directories(
    xrfb_core
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_compile_features(xrfb_core PUBLIC cxx_std_20)

target_compile_definitions(
    xrfb_core
    PUBLIC
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        UNICODE
        _UNICODE
)
target_link_libraries(xrfb_core PUBLIC bcrypt)

if(MSVC)
    target_compile_options(xrfb_core PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(xrfb-host apps/host/main.cpp)
target_link_libraries(xrfb-host PRIVATE xrfb_core)
if(XRFB_BUILD_FH6_DIAGNOSTICS)
    add_custom_command(
        TARGET xrfb-host
        POST_BUILD
        COMMAND
            "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_fh6_camera_test.cmd"
            "$<TARGET_FILE_DIR:xrfb-host>/xrfb-camera-test.cmd"
        VERBATIM
    )
endif()

if(MSVC)
    target_compile_options(xrfb-host PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(xrfb-lod-probe apps/lod_probe/main.cpp)
target_link_libraries(xrfb-lod-probe PRIVATE psapi)
target_compile_features(xrfb-lod-probe PRIVATE cxx_std_20)
target_compile_definitions(
    xrfb-lod-probe
    PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        UNICODE
        _UNICODE
)
if(MSVC)
    target_compile_options(
        xrfb-lod-probe
        PRIVATE
            /W4
            /permissive-
            /utf-8
    )
endif()

if(XRFB_BUILD_FH6_DIAGNOSTICS)
    add_executable(xrfb-camera-probe apps/camera_probe/main.cpp)
    target_link_libraries(xrfb-camera-probe PRIVATE xrfb_core)
    target_compile_features(xrfb-camera-probe PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(
            xrfb-camera-probe
            PRIVATE
                /W4
                /permissive-
                /utf-8
        )
    endif()

    add_executable(xrfb-camera-lab WIN32 apps/camera_lab/main.cpp)
    target_link_libraries(xrfb-camera-lab PRIVATE xrfb_core comctl32)
    target_compile_features(xrfb-camera-lab PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(
            xrfb-camera-lab
            PRIVATE
                /W4
                /permissive-
                /utf-8
        )
    endif()
endif()

if(XRFB_BUILD_OPENXR_HOST)
    add_executable(
        xrfb-openxr-host
        apps/openxr_host/main.cpp
        src/openxr/frame_transport_reader.cpp
        src/openxr/openxr_quad_compositor.cpp
    )
    target_include_directories(
        xrfb-openxr-host
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src/openxr"
            "${CMAKE_CURRENT_BINARY_DIR}/generated"
    )
    target_compile_features(xrfb-openxr-host PRIVATE cxx_std_20)
    target_compile_definitions(
        xrfb-openxr-host
        PRIVATE
            WIN32_LEAN_AND_MEAN
            NOMINMAX
            UNICODE
            _UNICODE
            XR_USE_PLATFORM_WIN32
            XR_USE_GRAPHICS_API_D3D12
    )
    target_link_libraries(
        xrfb-openxr-host
        PRIVATE
            xrfb_core
            OpenXR::openxr_loader
            avrt
            gdi32
            user32
            d3d12
            d3dcompiler
            dxgi
    )
    # Keep the OpenXR host out of the directory containing the deployable
    # dxgi.dll.  Otherwise Windows loads the FH6 proxy into the compositor
    # itself before the system DXGI runtime.
    set_target_properties(
        xrfb-openxr-host
        PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/host"
    )
    foreach(configuration Debug Release RelWithDebInfo MinSizeRel)
        string(TOUPPER "${configuration}" configuration_upper)
        set_target_properties(
            xrfb-openxr-host
            PROPERTIES
                "RUNTIME_OUTPUT_DIRECTORY_${configuration_upper}"
                "${CMAKE_BINARY_DIR}/${configuration}/host"
        )
    endforeach()
    if(MSVC)
        target_compile_options(
            xrfb-openxr-host
            PRIVATE
                /W4
                /permissive-
                /utf-8
        )
    endif()
endif()

add_library(
    xrfb-controller
    SHARED
    apps/launcher/main.cpp
    apps/launcher/fh6_weather_tuner.cpp
)
target_link_libraries(
    xrfb-controller PRIVATE xrfb_core shell32 comctl32 pdh
)
target_compile_features(xrfb-controller PRIVATE cxx_std_20)
set_target_properties(
    xrfb-controller
    PROPERTIES
        OUTPUT_NAME "CheekyRender.Native"
)
if(XRFB_AFW_RUNTIME_DLL)
    if(NOT EXISTS "${XRFB_AFW_RUNTIME_DLL}")
        message(FATAL_ERROR "XRFB_AFW_RUNTIME_DLL does not exist")
    endif()
    add_custom_command(TARGET xrfb-controller POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${XRFB_AFW_RUNTIME_DLL}"
            "$<TARGET_FILE_DIR:xrfb-controller>/PDAFWPlugin.dll"
        VERBATIM)
endif()
target_compile_definitions(
    xrfb-controller
    PRIVATE
        XRFB_ENABLE_GAME_DEPLOYMENT=$<BOOL:${XRFB_ENABLE_FH6_DEPLOYMENT}>

)
if(MSVC)
    target_compile_options(
        xrfb-controller
        PRIVATE
            /W4
            /permissive-
            /utf-8
    )
endif()

add_library(xrfb-adapter-fh6 SHARED adapters/fh6/adapter.cpp)
target_include_directories(
    xrfb-adapter-fh6
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_compile_features(xrfb-adapter-fh6 PRIVATE cxx_std_20)
target_compile_definitions(
    xrfb-adapter-fh6
    PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        XRFB_ADAPTER_BUILD
)
set_target_properties(
    xrfb-adapter-fh6
    PROPERTIES
        OUTPUT_NAME "xrfb-adapter-fh6"
        PREFIX ""
)

if(MSVC)
    target_compile_options(xrfb-adapter-fh6 PRIVATE /W4 /permissive- /utf-8)
endif()

if(XRFB_BUILD_DXGI_PROXY)
    enable_language(RC)
    file(GLOB XRFB_FXC_DIRS "C:/Program Files (x86)/Windows Kits/10/bin/*/x64")
    list(SORT XRFB_FXC_DIRS ORDER DESCENDING)
    find_program(XRFB_FXC fxc HINTS ${XRFB_FXC_DIRS} REQUIRED)
    set(XRFB_TEMPORAL_SHADER_HEADERS)
    foreach(shader stereo_dlss peripheral_dlaa afw_traffic afr_fg_guides afr_fg_select afr_fg_resize afr_fg_peripheral)
        set(header "${CMAKE_CURRENT_BINARY_DIR}/generated/${shader}_shader.hpp")
        add_custom_command(OUTPUT "${header}"
            COMMAND "${XRFB_FXC}" /nologo /O3 /T cs_5_0 /E Main
                /Vn "xrfb_${shader}_shader" /Fh "${header}"
                /Fo "${CMAKE_CURRENT_BINARY_DIR}/generated/${shader}.cso"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/hook/${shader}.hlsl"
            DEPENDS "src/hook/${shader}.hlsl" VERBATIM)
        list(APPEND XRFB_TEMPORAL_SHADER_HEADERS "${header}")
    endforeach()
    foreach(stage vertex pixel)
        if(stage STREQUAL "vertex")
            set(profile vs_5_0)
            set(entry VertexMain)
        else()
            set(profile ps_5_0)
            set(entry PixelMain)
        endif()
        set(header "${CMAKE_CURRENT_BINARY_DIR}/generated/foveated_output_${stage}_shader.hpp")
        add_custom_command(OUTPUT "${header}"
            COMMAND "${XRFB_FXC}" /nologo /O3 /T ${profile} /E ${entry}
                /Vn "xrfb_foveated_output_${stage}_shader" /Fh "${header}"
                /Fo "${CMAKE_CURRENT_BINARY_DIR}/generated/foveated_output_${stage}.cso"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/hook/foveated_output.hlsl"
            DEPENDS "src/hook/foveated_output.hlsl" VERBATIM)
        list(APPEND XRFB_TEMPORAL_SHADER_HEADERS "${header}")
    endforeach()
    set(header "${CMAKE_CURRENT_BINARY_DIR}/generated/afw_traffic_search_shader.hpp")
    add_custom_command(OUTPUT "${header}"
        COMMAND "${XRFB_FXC}" /nologo /O3 /T cs_5_0 /E Search
            /Vn xrfb_afw_traffic_search_shader /Fh "${header}"
            /Fo "${CMAKE_CURRENT_BINARY_DIR}/generated/afw_traffic_search.cso"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/hook/afw_traffic.hlsl"
        DEPENDS "src/hook/afw_traffic.hlsl" VERBATIM)
    list(APPEND XRFB_TEMPORAL_SHADER_HEADERS "${header}")
    configure_file(src/hook/afw_history.rc.in generated/afw_history.rc @ONLY)
    add_library(
        xrfb-dxgi-proxy
        SHARED
        src/hook/dxgi_forwarders.asm
        src/hook/d3d12_command_owner.hpp
        src/hook/dlss_nr_interop.cpp
        src/hook/fh6_rva_map.cpp
        src/hook/hud_layer.cpp
        src/hook/afw_bridge.cpp
        src/hook/afr_dlss_fg.cpp
        src/hook/foveated_output.cpp
        src/hook/afr_fg_guides.cpp
        src/hook/afw_traffic.cpp
        src/hook/afw_history.cpp
        src/hook/afw_motion_trace.cpp
        src/hook/afw_quality_capture.cpp
        src/hook/pipeline_capture.cpp
        src/hook/native_shadow_capture.cpp
        src/hook/native_command_metadata.inl
        src/hook/native_resource_states.inl
        src/hook/native_lighting_history.inl
        src/hook/native_shadow_history.inl
        src/hook/native_shadow_history.inl
        src/hook/gpu_crash_diagnostics.cpp
        "${CMAKE_CURRENT_BINARY_DIR}/generated/afw_history.rc"
        ${XRFB_TEMPORAL_SHADER_HEADERS}
        src/hook/fh6_car_lod.cpp
        src/hook/fh6_driver_hook.cpp
        src/hook/fh6_native_history_trace.cpp
        src/hook/fh6_object_history_trace.cpp
        src/hook/fh6_object_history.cpp
        src/hook/fh6_packed_motion.cpp
        src/hook/fh6_view_history.cpp
        src/hook/fh6_time_control.cpp
        src/hook/fh6_weather_probe.cpp
        src/hook/fh6_profile_discovery.cpp
        src/hook/dxgi_proxy.cpp
        src/hook/dxgi_proxy.def
    )
    target_compile_features(xrfb-dxgi-proxy PRIVATE cxx_std_20)
    target_include_directories(xrfb-dxgi-proxy PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
    target_compile_definitions(
        xrfb-dxgi-proxy
        PRIVATE
            WIN32_LEAN_AND_MEAN
            NOMINMAX
            UNICODE
            _UNICODE
            XRFB_DIAGNOSTIC_SKIP_D3D12_IAT_PROBE=$<BOOL:${XRFB_DIAGNOSTIC_SKIP_D3D12_IAT_PROBE}>
            XRFB_NATIVE_HISTORY_TRACE=$<BOOL:${XRFB_NATIVE_HISTORY_TRACE}>
            XRFB_OBJECT_HISTORY_TRACE=$<BOOL:${XRFB_OBJECT_HISTORY_TRACE}>
            XRFB_NATIVE_MOTION_TRACE=$<BOOL:${XRFB_NATIVE_MOTION_TRACE}>
            XRFB_AFW_HISTORY_TRACE=$<BOOL:${XRFB_AFW_HISTORY_TRACE}>

            XRFB_GPU_CRASH_DIAGNOSTICS=$<BOOL:${XRFB_GPU_CRASH_DIAGNOSTICS}>
    )
    target_link_libraries(
        xrfb-dxgi-proxy
        PRIVATE
            xrfb_core
            d3d12
            d3dcompiler
            dxguid
            version
    )
    set_target_properties(
        xrfb-dxgi-proxy
        PROPERTIES
            OUTPUT_NAME "dxgi"
            PREFIX ""
            ARCHIVE_OUTPUT_NAME "xrfb-dxgi-proxy"
    )

    if(XRFB_ENABLE_DLSS_FG AND EXISTS "${XRFB_DLSS_SDK_ROOT}/include/nvsdk_ngx_helpers_dlssg_d3d.h"
       AND EXISTS "${XRFB_DLSS_SDK_ROOT}/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib"
       AND EXISTS "${XRFB_DLSS_SDK_ROOT}/lib/Windows_x86_64/rel/nvngx_dlssg.dll")
        target_compile_definitions(xrfb-dxgi-proxy PRIVATE XRFB_HAS_DLSS_FG=1)
        target_include_directories(xrfb-dxgi-proxy PRIVATE "${XRFB_DLSS_SDK_ROOT}/include")
        target_link_libraries(xrfb-dxgi-proxy PRIVATE "${XRFB_DLSS_SDK_ROOT}/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib")
        add_custom_command(TARGET xrfb-dxgi-proxy POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:xrfb-dxgi-proxy>/host"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${XRFB_DLSS_SDK_ROOT}/lib/Windows_x86_64/rel/nvngx_dlssg.dll" "$<TARGET_FILE_DIR:xrfb-dxgi-proxy>/host/nvngx_dlssg.dll"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:xrfb-dxgi-proxy>/host/licenses"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${XRFB_DLSS_SDK_ROOT}/LICENSE.txt" "$<TARGET_FILE_DIR:xrfb-dxgi-proxy>/host/licenses/NVIDIA-DLSS.txt"
            VERBATIM)
        message(STATUS "AFR DLSS-FG: NVIDIA SDK enabled")
    else()
        target_compile_definitions(xrfb-dxgi-proxy PRIVATE XRFB_HAS_DLSS_FG=0)
        message(STATUS "AFR DLSS-FG: SDK absent or disabled; other modes remain available")
    endif()

    if(MSVC)
        target_compile_options(
            xrfb-dxgi-proxy
            PRIVATE
                "$<$<COMPILE_LANGUAGE:CXX>:/W4>"
                "$<$<COMPILE_LANGUAGE:CXX>:/permissive->"
                "$<$<COMPILE_LANGUAGE:CXX>:/utf-8>"
                "$<$<COMPILE_LANGUAGE:CXX>:/guard:xfg>"
        )
        target_link_options(xrfb-dxgi-proxy PRIVATE /guard:xfg)
    endif()

    if(XRFB_BUILD_DXGI_DIAGNOSTICS)
    add_executable(xrfb-dxgi-smoke WIN32 tests/dxgi_smoke.cpp)
    target_compile_features(xrfb-dxgi-smoke PRIVATE cxx_std_20)
    target_compile_definitions(
        xrfb-dxgi-smoke
        PRIVATE
            WIN32_LEAN_AND_MEAN
            NOMINMAX
            UNICODE
            _UNICODE
    )
    target_link_libraries(xrfb-dxgi-smoke PRIVATE d3d11 dxgi)

    add_executable(
        xrfb-dxgi-d3d12-smoke
        WIN32
        tests/dxgi_d3d12_smoke.cpp
    )
    target_compile_features(xrfb-dxgi-d3d12-smoke PRIVATE cxx_std_20)
    target_compile_definitions(
        xrfb-dxgi-d3d12-smoke
        PRIVATE
            WIN32_LEAN_AND_MEAN
            NOMINMAX
            UNICODE
            _UNICODE
    )
    target_link_libraries(
        xrfb-dxgi-d3d12-smoke
        PRIVATE
            xrfb_core
            d3d12
            dxgi
    )

    add_executable(
        xrfb-shared-frame-consumer
        tests/shared_frame_consumer.cpp
    )
    target_compile_features(
        xrfb-shared-frame-consumer
        PRIVATE
            cxx_std_20
    )
    target_compile_definitions(
        xrfb-shared-frame-consumer
        PRIVATE
            WIN32_LEAN_AND_MEAN
            NOMINMAX
            UNICODE
            _UNICODE
    )
    target_link_libraries(
        xrfb-shared-frame-consumer
        PRIVATE
            xrfb_core
            d3d12
            dxgi
    )

    set(XRFB_SMOKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/proxy-smoke")
    set_target_properties(
        xrfb-dxgi-smoke
        PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${XRFB_SMOKE_DIRECTORY}"
    )
    set_target_properties(
        xrfb-dxgi-d3d12-smoke
        PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${XRFB_SMOKE_DIRECTORY}"
    )
    set_target_properties(
        xrfb-shared-frame-consumer
        PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${XRFB_SMOKE_DIRECTORY}"
    )
    foreach(configuration Debug Release RelWithDebInfo MinSizeRel)
        string(TOUPPER "${configuration}" configuration_upper)
        set_target_properties(
            xrfb-dxgi-smoke
            PROPERTIES
                "RUNTIME_OUTPUT_DIRECTORY_${configuration_upper}"
                "${XRFB_SMOKE_DIRECTORY}/${configuration}"
        )
        set_target_properties(
            xrfb-dxgi-d3d12-smoke
            PROPERTIES
                "RUNTIME_OUTPUT_DIRECTORY_${configuration_upper}"
                "${XRFB_SMOKE_DIRECTORY}/${configuration}"
        )
        set_target_properties(
            xrfb-shared-frame-consumer
            PROPERTIES
                "RUNTIME_OUTPUT_DIRECTORY_${configuration_upper}"
                "${XRFB_SMOKE_DIRECTORY}/${configuration}"
        )
    endforeach()

    add_dependencies(
        xrfb-dxgi-d3d12-smoke
        xrfb-shared-frame-consumer
    )

    add_custom_command(
        TARGET xrfb-dxgi-smoke
        POST_BUILD
        COMMAND
            "${CMAKE_COMMAND}" -E copy_if_different
            "$<TARGET_FILE:xrfb-dxgi-proxy>"
            "$<TARGET_FILE_DIR:xrfb-dxgi-smoke>/dxgi.dll"
        VERBATIM
    )
    add_custom_command(
        TARGET xrfb-dxgi-d3d12-smoke
        POST_BUILD
        COMMAND
            "${CMAKE_COMMAND}" -E copy_if_different
            "$<TARGET_FILE:xrfb-dxgi-proxy>"
            "$<TARGET_FILE_DIR:xrfb-dxgi-d3d12-smoke>/dxgi.dll"
        VERBATIM
    )
    endif()
endif()

if(XRFB_BUILD_TESTS)
    include(CTest)
    enable_testing()

    add_executable(
        xrfb-tests
        tests/camera_adapter_tests.cpp
        tests/camera_transform_tests.cpp
        tests/color_grading_tests.cpp
        tests/deployment_tests.cpp
        tests/fh6_driver_profile_tests.cpp
        tests/fh6_user_config_tests.cpp
        tests/frame_transport_protocol_tests.cpp
        tests/frame_scheduler_tests.cpp
        tests/fh6_discovered_profile_tests.cpp
        tests/hdr_color_tests.cpp
        tests/matrix_telemetry_tests.cpp
        tests/packed_camera_tests.cpp
        tests/resolution_tests.cpp
        tests/reprojection_tests.cpp
        tests/sdr_color_tests.cpp
        tests/shared_control_region_tests.cpp
        tests/test_main.cpp
    )
    target_link_libraries(xrfb-tests PRIVATE xrfb_core)

    if(MSVC)
        target_compile_options(xrfb-tests PRIVATE /W4 /permissive- /utf-8)
    endif()

    add_test(NAME xrfb-tests COMMAND xrfb-tests)

    add_test(
        NAME xrfb-fh6-adapter-contract
        COMMAND
            "$<TARGET_FILE:xrfb-host>"
            --adapter "$<TARGET_FILE:xrfb-adapter-fh6>"
            --mode mono
            --refresh 72
    )

    if(XRFB_BUILD_DXGI_PROXY AND XRFB_BUILD_DXGI_DIAGNOSTICS)
        set(XRFB_SMOKE_LOCAL_APP_DATA "${CMAKE_CURRENT_BINARY_DIR}/test-local-appdata")
        file(CONFIGURE
            OUTPUT "${XRFB_SMOKE_LOCAL_APP_DATA}/CheekyRender/settings.ini"
            CONTENT "[Settings]\nperformanceDiagnostics=1\n"
        )
        add_test(
            NAME xrfb-dxgi-smoke
            COMMAND "$<TARGET_FILE:xrfb-dxgi-smoke>"
        )
        set_tests_properties(
            xrfb-dxgi-smoke
            PROPERTIES
                WORKING_DIRECTORY "$<TARGET_FILE_DIR:xrfb-dxgi-smoke>"
                TIMEOUT 15
        )
        add_test(
            NAME xrfb-dxgi-d3d12-smoke
            COMMAND "$<TARGET_FILE:xrfb-dxgi-d3d12-smoke>"
        )
        set_tests_properties(
            xrfb-dxgi-d3d12-smoke
            PROPERTIES
                WORKING_DIRECTORY
                    "$<TARGET_FILE_DIR:xrfb-dxgi-d3d12-smoke>"
                TIMEOUT 15
        )
        set_tests_properties(xrfb-dxgi-smoke xrfb-dxgi-d3d12-smoke PROPERTIES
            ENVIRONMENT "LOCALAPPDATA=${XRFB_SMOKE_LOCAL_APP_DATA}"
            RESOURCE_LOCK xrfb_dxgi_smoke_log
        )
    endif()
endif()

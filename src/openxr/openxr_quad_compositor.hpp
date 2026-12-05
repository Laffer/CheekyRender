#pragma once

#include "frame_transport_reader.hpp"
#include "xrfb/resolution.hpp"

#include <cstdint>

namespace xrfb::openxr_host {

struct CompositorOptions {
    std::uint64_t max_frames{};
    float camera_test_yaw_sweep_degrees{};
    std::uint32_t camera_test_yaw_sweep_seconds{8U};
};

class OpenXrQuadCompositor {
public:
    OpenXrQuadCompositor(
        FrameTransportReader& transport,
        const FrameTransportBlockV1& initial_frame
    );
    ~OpenXrQuadCompositor();

    OpenXrQuadCompositor(const OpenXrQuadCompositor&) = delete;
    OpenXrQuadCompositor& operator=(
        const OpenXrQuadCompositor&
    ) = delete;

    void run(const CompositorOptions& options);

    static void probe_runtime();
    [[nodiscard]] static ResolutionExtent probe_render_resolution();
    static void prepare_render_resolution();

private:
    class Implementation;
    Implementation* implementation_{};
};

}  // namespace xrfb::openxr_host

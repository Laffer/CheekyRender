#include "test_support.hpp"

#include "xrfb/frame_transport_protocol.hpp"

#include <string>

XRFB_TEST(frame_transport_block_initializes_with_v1_identity) {
    xrfb::FrameTransportBlockV1 block{};
    xrfb::initialize_frame_transport_block(block);

    XRFB_REQUIRE(xrfb::validate_frame_transport_block(block));
    XRFB_REQUIRE(
        block.state ==
        static_cast<std::uint32_t>(
            xrfb::FrameTransportState::unavailable
        )
    );
    XRFB_REQUIRE(
        block.slot_count == xrfb::frame_transport_slot_count
    );
    XRFB_REQUIRE(block.slot_count == 4U);
    for (std::uint32_t slot{}; slot < block.slot_count; ++slot) {
        XRFB_REQUIRE(
            block.slot_eyes[slot] ==
            static_cast<std::uint32_t>(xrfb::FrameEye::mono)
        );
        XRFB_REQUIRE(
            block.slot_render_orientation_xyzw[slot][3] == 1.0F
        );
        XRFB_REQUIRE(
            block.slot_full_reprojection_orientation_xyzw[slot][3] == 1.0F
        );
    }
}

XRFB_TEST(frame_transport_snapshot_and_ack_are_independent) {
    xrfb::FrameTransportBlockV1 shared{};
    xrfb::initialize_frame_transport_block(shared);
    {
        xrfb::FrameTransportWriteGuard update{shared};
        shared.state = static_cast<std::uint32_t>(
            xrfb::FrameTransportState::ready
        );
        shared.resource_generation = 7;
        shared.produced_frame_id = 11;
        shared.fence_value = 11;
        shared.latest_slot = 3;
        shared.color_space = 12;
        shared.slot_eyes[3] = static_cast<std::uint32_t>(
            xrfb::FrameEye::right
        );
        shared.slot_pair_ids[3] = 5;
        shared.slot_capture_qpc[3] = 123456;
        shared.slot_render_position_xyz[3][0] = 0.032F;
        shared.slot_color_spaces[3] = 12;
    }

    xrfb::acknowledge_consumed_frame(shared, 10);

    xrfb::FrameTransportBlockV1 snapshot{};
    XRFB_REQUIRE(
        xrfb::try_read_frame_transport_snapshot(shared, snapshot)
    );
    XRFB_REQUIRE(snapshot.resource_generation == 7);
    XRFB_REQUIRE(snapshot.produced_frame_id == 11);
    XRFB_REQUIRE(snapshot.consumed_frame_id == 10);
    XRFB_REQUIRE(snapshot.color_space == 12);
    XRFB_REQUIRE(
        snapshot.slot_eyes[3] ==
        static_cast<std::uint32_t>(xrfb::FrameEye::right)
    );
    XRFB_REQUIRE(snapshot.slot_pair_ids[3] == 5);
    XRFB_REQUIRE(snapshot.slot_capture_qpc[3] == 123456);
    XRFB_REQUIRE(snapshot.slot_render_position_xyz[3][0] == 0.032F);
    XRFB_REQUIRE(snapshot.slot_color_spaces[3] == 12);
    XRFB_REQUIRE(xrfb::consumed_frame_id(shared) == 10);
}

XRFB_TEST(frame_transport_names_are_generation_and_slot_scoped) {
    XRFB_REQUIRE(
        xrfb::frame_transport_mapping_name(123, 4) ==
        L"Local\\XRFrameBridge.Frames.123.4"
    );
    XRFB_REQUIRE(
        xrfb::frame_transport_texture_name(123, 4, 9, 3) ==
        L"Local\\XRFrameBridge.Frame.123.4.9.3"
    );
    XRFB_REQUIRE(
        xrfb::frame_transport_fence_name(123, 4, 9) ==
        L"Local\\XRFrameBridge.Fence.123.4.9"
    );
}

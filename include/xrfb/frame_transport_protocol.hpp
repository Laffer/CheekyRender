#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include "xrfb/foveated_output.hpp"

namespace xrfb {

inline constexpr std::uint32_t frame_transport_magic =
    0x54465258U;  // "XRFT"
inline constexpr std::uint16_t frame_transport_abi_major = 11;
inline constexpr std::uint16_t frame_transport_abi_minor = 0;
inline constexpr std::size_t frame_transport_block_size = 3200;
// Ordinary modes allocate two/three pairs. MFG needs two complete four-slot
// batches so producer GPU work can overlap host consumption of the prior batch.
inline constexpr std::uint32_t frame_transport_slot_count = 4;
inline constexpr std::uint32_t frame_transport_triple_slot_count = 6;
inline constexpr std::uint32_t frame_transport_slot_capacity = 8;

enum class FrameTransportState : std::uint32_t {
    unavailable = 0,
    configuring = 1,
    ready = 2,
    faulted = 3,
};

enum class FrameEye : std::uint32_t {
    mono = 0,
    left = 1,
    right = 2,
};

enum class FrameCameraFlags : std::uint32_t {
    none = 0,
    pose_valid = 1U << 0U,
    stereo = 1U << 1U,
    capture_eye_matches_camera = 1U << 2U,
    transformed_binding_present = 1U << 3U,
    full_reprojection_pose_valid = 1U << 4U,
    afw_pair = 1U << 5U,
    dlss_fg_pair = 1U << 6U,
    dlss_fg_generated = 1U << 7U,
    dlss_fg_mfg4 = 1U << 8U,
};

enum DlssGuideFlags : std::uint32_t {
    dlss_guide_valid = 1U << 0U,
    dlss_guide_reset = 1U << 1U,
    dlss_guide_depth_inverted = 1U << 2U,
    dlss_guide_camera_motion = 1U << 3U,
    dlss_guide_dilated = 1U << 4U,
};

// Guides are normalized UV motion and native [0,1] device depth. Their copies
// share the color slot's producer fence and consumer acknowledgement lifetime.
struct FrameDlssGuide {
    std::uint64_t resource_generation{}, history_generation{}, render_id{};
    std::uint32_t token_index{}, flags{}, width{}, height{};
    float jitter[2]{};
    float view_to_clip[16]{}, clip_to_previous[16]{};
    float position[3]{}, right[3]{}, up[3]{}, forward[3]{};
    float camera_near{}, camera_far{};
};

// Stored pixels can differ between the native and generated eyes. Logical
// focus bounds and allocation size remain in output_layout. Zero context size
// means the generation-wide legacy layout applies.
struct FrameOutputRegion {
    std::uint32_t focus_width{}, focus_height{}, context_width{}, context_height{}, context_y{};
    float feather_pixels{8.0F};
};

struct alignas(64) FrameTransportBlockV1 {
    std::uint32_t magic{};
    std::uint16_t abi_major{};
    std::uint16_t abi_minor{};
    std::uint32_t byte_size{};
    std::uint32_t state{};

    alignas(8) std::uint64_t sequence{};
    std::uint64_t producer_heartbeat{};
    std::uint64_t resource_generation{};
    std::uint64_t produced_frame_id{};
    std::uint64_t fence_value{};

    alignas(8) std::uint64_t consumed_frame_id{};
    std::uint64_t slot_frame_ids[frame_transport_slot_capacity]{};

    std::uint32_t producer_pid{};
    std::uint32_t swapchain_id{};
    std::int32_t adapter_luid_high{};
    std::uint32_t adapter_luid_low{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t format{};
    std::uint32_t color_space{};
    std::uint32_t slot_count{};
    std::uint32_t latest_slot{};
    std::uint32_t reserved_word{};

    std::uint32_t slot_eyes[frame_transport_slot_capacity]{};
    alignas(8) std::uint64_t slot_pair_ids[frame_transport_slot_capacity]{};
    // When each output slot was made visible in the shared transport block.
    // Unlike slot_capture_qpc, this timestamp is NOT inherited from the
    // native/temporal source of a generated FG eye.
    std::uint64_t slot_capture_qpc[frame_transport_slot_capacity]{};

    float slot_render_orientation_xyzw[frame_transport_slot_capacity][4]{};
    float
        slot_full_reprojection_orientation_xyzw[frame_transport_slot_capacity][4]{};
    float slot_render_position_xyz[frame_transport_slot_capacity][3]{};
    std::uint32_t slot_color_spaces[frame_transport_slot_capacity]{};

    // Clean-room AFR diagnostics. These describe the camera state last read
    // by the game hook before each captured backbuffer was tagged. They let
    // the host distinguish an upstream camera/tag mismatch from a transport
    // or compositor eye-routing fault without changing render behavior.
    std::uint32_t slot_camera_eyes[frame_transport_slot_capacity]{};
    float slot_camera_eye_offsets_m[frame_transport_slot_capacity]{};
    alignas(8) std::uint64_t
        slot_camera_sequences[frame_transport_slot_capacity]{};
    std::uint64_t slot_camera_render_ids[frame_transport_slot_capacity]{};
    std::uint32_t
        slot_camera_transformed_bindings[frame_transport_slot_capacity]{};
    std::uint64_t slot_camera_refresh_qpc[frame_transport_slot_capacity]{};
    std::uint32_t slot_camera_flags[frame_transport_slot_capacity]{};
    FrameDlssGuide slot_dlss_guides[frame_transport_slot_capacity]{};
    FoveatedOutputLayout output_layout{};
    // Consumer releases every reference to a generation before the producer
    // replaces its named objects during a live layout change.
    alignas(8) std::uint64_t retired_resource_generation{};
    // Append diagnostics so existing texture, camera and acknowledgement offsets stay stable.
    std::uint64_t slot_published_qpc[frame_transport_slot_capacity]{};
    FrameOutputRegion slot_output_regions[frame_transport_slot_capacity]{};
};

static_assert(std::is_standard_layout_v<FrameTransportBlockV1>);
static_assert(std::is_trivially_copyable_v<FrameTransportBlockV1>);
static_assert(
    sizeof(FrameTransportBlockV1) == frame_transport_block_size
);
static_assert(offsetof(FrameTransportBlockV1, sequence) == 16);
static_assert(
    offsetof(FrameTransportBlockV1, consumed_frame_id) == 56
);
static_assert(offsetof(FrameTransportBlockV1, slot_eyes) == 172);

void initialize_frame_transport_block(
    FrameTransportBlockV1& block
) noexcept;

[[nodiscard]] bool validate_frame_transport_block(
    const FrameTransportBlockV1& block
) noexcept;

class FrameTransportWriteGuard {
public:
    explicit FrameTransportWriteGuard(
        FrameTransportBlockV1& block
    ) noexcept;
    ~FrameTransportWriteGuard();

    FrameTransportWriteGuard(const FrameTransportWriteGuard&) = delete;
    FrameTransportWriteGuard& operator=(
        const FrameTransportWriteGuard&
    ) = delete;

private:
    FrameTransportBlockV1& block_;
};

[[nodiscard]] bool try_read_frame_transport_snapshot(
    const FrameTransportBlockV1& shared,
    FrameTransportBlockV1& snapshot,
    std::uint32_t attempts = 64
) noexcept;

void acknowledge_consumed_frame(
    FrameTransportBlockV1& shared,
    std::uint64_t frame_id
) noexcept;

[[nodiscard]] std::uint64_t consumed_frame_id(
    FrameTransportBlockV1& shared
) noexcept;

void acknowledge_retired_resource_generation(FrameTransportBlockV1& shared,
                                             std::uint64_t generation) noexcept;
[[nodiscard]] std::uint64_t retired_resource_generation(FrameTransportBlockV1& shared) noexcept;

[[nodiscard]] std::wstring frame_transport_mapping_name(
    std::uint32_t producer_pid,
    std::uint32_t swapchain_id
);

// Auto-reset notification only. The seqlock shared block remains authoritative;
// Windows events may coalesce and carry no ownership/ACK semantics.
[[nodiscard]] std::wstring frame_transport_ready_event_name(
    std::uint32_t producer_pid,
    std::uint32_t swapchain_id
);

[[nodiscard]] std::wstring frame_transport_texture_name(
    std::uint32_t producer_pid,
    std::uint32_t swapchain_id,
    std::uint64_t generation,
    std::uint32_t slot
);

[[nodiscard]] std::wstring frame_transport_fence_name(
    std::uint32_t producer_pid,
    std::uint32_t swapchain_id,
    std::uint64_t generation
);

[[nodiscard]] std::wstring frame_transport_guide_name(
    std::uint32_t producer_pid, std::uint32_t swapchain_id,
    std::uint64_t generation, std::uint32_t slot, bool motion
);

}  // namespace xrfb

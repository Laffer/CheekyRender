#include "xrfb/frame_transport_protocol.hpp"

#include <atomic>
#include <cstring>
#include <thread>

namespace xrfb {

namespace {

[[nodiscard]] std::atomic_ref<std::uint64_t> sequence_ref(
    FrameTransportBlockV1& block
) noexcept {
    return std::atomic_ref<std::uint64_t>(block.sequence);
}

[[nodiscard]] std::wstring object_prefix(
    const wchar_t* const kind,
    const std::uint32_t producer_pid,
    const std::uint32_t swapchain_id
) {
    std::wstring result{L"Local\\XRFrameBridge."};
    result += kind;
    result += L".";
    result += std::to_wstring(producer_pid);
    result += L".";
    result += std::to_wstring(swapchain_id);
    return result;
}

}  // namespace

void initialize_frame_transport_block(
    FrameTransportBlockV1& block
) noexcept {
    std::memset(&block, 0, sizeof(block));
    block.magic = frame_transport_magic;
    block.abi_major = frame_transport_abi_major;
    block.abi_minor = frame_transport_abi_minor;
    block.byte_size = static_cast<std::uint32_t>(sizeof(block));
    block.state = static_cast<std::uint32_t>(
        FrameTransportState::unavailable
    );
    block.slot_count = frame_transport_slot_count;
    for (std::uint32_t slot{}; slot < frame_transport_slot_capacity; ++slot) {
        block.slot_eyes[slot] = static_cast<std::uint32_t>(FrameEye::mono);
        block.slot_render_orientation_xyzw[slot][3] = 1.0F;
        block.slot_full_reprojection_orientation_xyzw[slot][3] = 1.0F;
    }
}

void acknowledge_retired_resource_generation(FrameTransportBlockV1& shared,
                                             std::uint64_t generation) noexcept {
    std::atomic_ref<std::uint64_t>(shared.retired_resource_generation).store(
        generation, std::memory_order_release);
}

std::uint64_t retired_resource_generation(FrameTransportBlockV1& shared) noexcept {
    return std::atomic_ref<std::uint64_t>(shared.retired_resource_generation).load(
        std::memory_order_acquire);
}

bool validate_frame_transport_block(
    const FrameTransportBlockV1& block
) noexcept {
    return block.magic == frame_transport_magic &&
        block.abi_major == frame_transport_abi_major && block.byte_size == sizeof(FrameTransportBlockV1) &&
        (block.slot_count == frame_transport_slot_count ||
         block.slot_count == frame_transport_triple_slot_count ||
         block.slot_count == frame_transport_slot_capacity);
}

FrameTransportWriteGuard::FrameTransportWriteGuard(
    FrameTransportBlockV1& block
) noexcept
    : block_(block) {
    auto sequence = sequence_ref(block_);
    auto expected = sequence.load(std::memory_order_acquire);
    for (;;) {
        if ((expected & 1U) != 0U) {
            std::this_thread::yield();
            expected = sequence.load(std::memory_order_acquire);
            continue;
        }
        if (sequence.compare_exchange_weak(
                expected,
                expected + 1U,
                std::memory_order_acq_rel,
                std::memory_order_acquire
            )) {
            break;
        }
    }
}

FrameTransportWriteGuard::~FrameTransportWriteGuard() {
    auto sequence = sequence_ref(block_);
    sequence.fetch_add(1U, std::memory_order_release);
}

bool try_read_frame_transport_snapshot(
    const FrameTransportBlockV1& shared,
    FrameTransportBlockV1& snapshot,
    const std::uint32_t attempts
) noexcept {
    auto& mutable_shared = const_cast<FrameTransportBlockV1&>(shared);
    auto sequence = sequence_ref(mutable_shared);

    for (std::uint32_t attempt = 0; attempt < attempts; ++attempt) {
        const auto before = sequence.load(std::memory_order_acquire);
        if ((before & 1U) != 0U) {
            continue;
        }
        if (!validate_frame_transport_block(shared)) return false;
        // ABI 11 changes array offsets; older producer layouts must be rejected.
        std::memcpy(&snapshot, &shared, sizeof(snapshot));
        std::atomic_thread_fence(std::memory_order_acquire);
        const auto after = sequence.load(std::memory_order_acquire);
        if (before == after && (after & 1U) == 0U) {
            return validate_frame_transport_block(snapshot);
        }
    }
    return false;
}

void acknowledge_consumed_frame(
    FrameTransportBlockV1& shared,
    const std::uint64_t frame_id
) noexcept {
    // GPU completion workers and the XR loop can observe completed prefixes
    // concurrently. A late acknowledgement must never move ownership backwards.
    auto consumed = std::atomic_ref<std::uint64_t>{shared.consumed_frame_id};
    auto previous = consumed.load(std::memory_order_acquire);
    while (previous < frame_id && !consumed.compare_exchange_weak(
        previous, frame_id, std::memory_order_acq_rel, std::memory_order_acquire)) {}
}

std::uint64_t consumed_frame_id(
    FrameTransportBlockV1& shared
) noexcept {
    return std::atomic_ref<std::uint64_t>{
        shared.consumed_frame_id
    }.load(std::memory_order_acquire);
}

std::wstring frame_transport_mapping_name(
    const std::uint32_t producer_pid,
    const std::uint32_t swapchain_id
) {
    return object_prefix(L"Frames", producer_pid, swapchain_id);
}

std::wstring frame_transport_ready_event_name(
    const std::uint32_t producer_pid,
    const std::uint32_t swapchain_id
) {
    return object_prefix(L"FrameReady", producer_pid, swapchain_id);
}

std::wstring frame_transport_texture_name(
    const std::uint32_t producer_pid,
    const std::uint32_t swapchain_id,
    const std::uint64_t generation,
    const std::uint32_t slot
) {
    auto result = object_prefix(
        L"Frame",
        producer_pid,
        swapchain_id
    );
    result += L".";
    result += std::to_wstring(generation);
    result += L".";
    result += std::to_wstring(slot);
    return result;
}

std::wstring frame_transport_fence_name(
    const std::uint32_t producer_pid,
    const std::uint32_t swapchain_id,
    const std::uint64_t generation
) {
    auto result = object_prefix(
        L"Fence",
        producer_pid,
        swapchain_id
    );
    result += L".";
    result += std::to_wstring(generation);
    return result;
}

std::wstring frame_transport_guide_name(
    const std::uint32_t pid, const std::uint32_t swapchain,
    const std::uint64_t generation, const std::uint32_t slot, const bool motion
) {
    auto result = object_prefix(motion ? L"Motion" : L"Depth", pid, swapchain);
    return result + L"." + std::to_wstring(generation) + L"." + std::to_wstring(slot);
}

}  // namespace xrfb

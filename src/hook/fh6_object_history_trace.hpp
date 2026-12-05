#pragma once

#include "fh6_view_history.hpp"

namespace xrfb::fh6::object_trace {
enum class RepairReason : std::uint32_t {
    submitted, no_owner, payload_changed, not_regenerated, invalid_vectors, cache_short,
    missing_destination, selection_failed, unchanged, context_changed, alternate_pose,
    inactive_geometry, unsupported_descriptor, revision_mismatch, metadata_invalid,
    scratch_busy, scratch_read_failed
};
enum class SelectionReason : std::uint32_t {
    selected, invalid_transform, key_changed, repeated_changed, reset,
    previous_not_adjacent, frame_gap, cache_full
};
void start(view_history::RequestReader, dlss::LogSink) noexcept;
void drain(bool stopping = false) noexcept;
void constants(view_history::Identity, std::uint32_t viewport, const float* clip_to_previous,
               const float* jitter, bool reset) noexcept;
#if XRFB_OBJECT_HISTORY_TRACE
std::uint32_t sampled_instance(std::uintptr_t object) noexcept;
void gate(std::uintptr_t object, const view_history::UploadDiagnostic&) noexcept;
// observes CPU packets passed to a native uploader, not GPU texture readback.
void repair(bool world, std::uintptr_t object, view_history::GuideOwnership,
            RepairReason, std::uint32_t instance = 0, std::uint32_t count = 0,
            std::uint32_t limit = 0, std::uint32_t selection = 0,
            const unsigned char* native_packet = nullptr,
            const unsigned char* submitted_packet = nullptr) noexcept;
#endif
} // namespace xrfb::fh6::object_trace

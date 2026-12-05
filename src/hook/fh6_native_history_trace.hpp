#pragma once

#include "fh6_view_history.hpp"

namespace xrfb::fh6::native_trace {

using Identity = view_history::Identity;

using IdentityLookup = Identity (*)(dlss::FrameTokenIdentity) noexcept;
using CaptureRequested = bool (*)() noexcept;

// Worker-thread lifecycle. Disabled entirely in normal builds. The trace build
// only supports the verified 3.461.691.0 native ABI and never edits camera data.
void start(IdentityLookup lookup, CaptureRequested requested, dlss::LogSink log) noexcept;
void drain(bool stopping = false) noexcept;
[[nodiscard]] bool recording() noexcept;

#if XRFB_NATIVE_HISTORY_TRACE
// Approved eight-second read-only observation of the active geometry repair.
// Candidate/applied identities are kept distinct from boundary and cache owners.
struct GeometryObservation {
    Identity boundary{}, scope{}, cached{}, selected{};
    std::uintptr_t presentation{}, parameters{}, vtable_rva{}, record{}, view_record{};
    std::uintptr_t camera{}, parameter_camera{}, scope_presentation{};
    std::uint64_t generation{}, scope_generation{}, cached_generation{}, selected_generation{}, sampler_frame{};
    std::uint32_t stage{}, reason{}, checks{}, flags{}, reads{}, render_thread{}, view_type{0xFFFFFFFFU};
    std::array<unsigned char, 0xA0> selected_camera{}, output_previous{}, native_cache{};
};
void geometry(Identity applied, const GeometryObservation&) noexcept;
[[nodiscard]] bool geometry_recording() noexcept;
#endif

void constants(Identity identity, std::uint32_t viewport,
               const float* clip_to_previous, std::uint32_t reset,
               const float* jitter = nullptr, std::uint32_t motion_jittered = 0xFFFFFFFFU) noexcept;
void resource(Identity identity, bool explicit_frame, std::uint32_t viewport,
              std::uint32_t type, const void* texture, const void* command_list) noexcept;
void evaluation(Identity identity, std::uint32_t viewport,
                std::uint32_t feature, const void* command_list) noexcept;

}  // namespace xrfb::fh6::native_trace

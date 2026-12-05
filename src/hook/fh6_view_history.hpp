#pragma once
#include <array>

#include "dlss_nr_interop.hpp"

namespace xrfb::fh6::view_history {

struct Identity {
    dlss::FrameTokenIdentity token{};
    std::uint64_t render_id{}, camera_sequence{};
    std::uint32_t eye{0xFFFFFFFFU}, flags{};
    bool found{};
};
struct Request {
    std::uint64_t settings_generation{};
    std::uint32_t adapter_generation{};
    bool enabled{}; // AFW/AFR v2/AFR DLSS-FG native same-eye history repair.
    bool stereo_jitter{}; // Per-eye raster sampling for AFR and AFW.
};
enum class MotionInterval : std::uint32_t { adjacent, same_eye, unavailable };
struct GuideOwnership {
    Identity camera{};
    std::uint64_t generation{};
    MotionInterval interval{MotionInterval::adjacent};
    bool reset{};
};
// Optional data for the authorized object-output trace; never an eye tag.
struct UploadDiagnostic {
    Identity camera{};
    std::uint64_t generation{};
    std::uintptr_t record{};
    std::uint32_t reason{}, previous_mismatch{0xFFFFFFFFU};
    bool constants_seen{}, committed{};
    std::array<unsigned char, 0x60> previous{}, selected_previous{};
};
using IdentityLookup = Identity (*)(dlss::FrameTokenIdentity) noexcept;
using RequestReader = Request (*)() noexcept;

// Installs verified camera publication/application, render preparation and geometry history. Unsupported
// executables retain their original rendering path. No render-call parity.
void start(IdentityLookup, RequestReader, dlss::LogSink) noexcept;
// Bounded retries allow the live sampler to initialize after VR starts.
[[nodiscard]] bool active() noexcept;
// Read-only address from this session's validated active or newly saved profile.
// Reuse it after hook installation; reloading the disk profile would reject our
// own already-replaced pointer slots.
[[nodiscard]] std::uintptr_t validated_sampler_address() noexcept;
// Found bits 0..19, checked bits 20..39, from the last discovery attempt.
[[nodiscard]] std::uint64_t discovery_locations() noexcept;
[[nodiscard]] bool restart_required() noexcept;
void retry(IdentityLookup, RequestReader, dlss::LogSink) noexcept;
void stop() noexcept;
#if XRFB_NATIVE_HISTORY_TRACE
// Allow the authorized observer to wrap our verified camera/render hooks and restore
// them when its bounded recording ends. Never accept an arbitrary slot owner.
[[nodiscard]] void* installed_camera_hook(std::uintptr_t slot_rva) noexcept;
#endif
#if XRFB_OBJECT_HISTORY_TRACE
// Read-only observation of the currently applied camera. This is a candidate
// for object-upload correlation, not proof that a worker's upload belongs to it.
[[nodiscard]] Identity observed_camera() noexcept;
#endif

// Called at the game's original SetConstants boundary, after its native
// temporal update. Records exact ownership and verifies the selected interval.
void commit_constants(Identity, std::uint32_t viewport, bool reset) noexcept;
[[nodiscard]] GuideOwnership guides(Identity) noexcept;
// Verified applied current/previous camera for object GPU uploads, which run
// before the SL constants commit. Once constants are checked, a failed commit
// is rejected. guides() retains its later validation for DLSS/AFW consumers.
// Reads a separately published snapshot; numeric cameras, native ordinal and
// application epoch are checked again before returning ownership.
// This does not assign ownership to arbitrary deferred object jobs.
[[nodiscard]] GuideOwnership upload_history(UploadDiagnostic* diagnostic = nullptr) noexcept;
// Qualify a native motion producer against the prepared main presentation.
// Auxiliary/reflection views cannot inherit the latest main-eye tag.
[[nodiscard]] GuideOwnership presentation_history(std::uintptr_t presentation) noexcept;

}  // namespace xrfb::fh6::view_history

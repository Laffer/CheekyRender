#pragma once
#include "dlss_nr_interop.hpp"
#include "fh6_view_history.hpp"
#include <array>
#include <vector>
namespace xrfb::fh6::object_history {
// Rigid packet history retains both intervals. The AFW Normal guide still
// describes N -> N-2; historical opposite-eye color needs N-1 -> N instead.
struct RigidTransform {
    std::array<float, 16> matrix{}; // Native transposed matrix, translation 3/7/11.
    std::array<float, 3> origin{};
};
struct RigidGuide {
    std::uintptr_t buffer{}, allocation{};
    std::uint32_t instance{};
    RigidTransform current{}, adjacent_previous{}, same_eye_previous{};
};
struct RigidSnapshot {
    view_history::GuideOwnership owner{};
    std::vector<RigidGuide> guides;
    std::uint32_t count{};
    bool complete{}; // Candidate enumeration succeeded; not universal object coverage.
};
// Export retained, numerically verified packets from this exact tagged frame.
// These are candidate transform owners, not a per-pixel object-ID texture.
void snapshot(view_history::GuideOwnership, RigidSnapshot&) noexcept;
void start(dlss::LogSink) noexcept;
[[nodiscard]] bool active() noexcept;
[[nodiscard]] bool restart_required() noexcept;
#if XRFB_OBJECT_HISTORY_TRACE
[[nodiscard]] void* installed_visitor_hook(std::uintptr_t slot_rva) noexcept;
#endif
} // namespace xrfb::fh6::object_history

#pragma once
#include <cstdint>

namespace xrfb {
enum class FgPeripheralMethod : std::uint32_t {
    previous_frame = 0,
    motion_vector_warp = 1,
    bidirectional = 2,
    dlss = 3,
};
[[nodiscard]] inline constexpr const wchar_t* fg_peripheral_method_name(std::uint32_t method) noexcept {
    switch (static_cast<FgPeripheralMethod>(method)) {
    case FgPeripheralMethod::previous_frame: return L"None (previous frame)";
    case FgPeripheralMethod::motion_vector_warp: return L"Simple motion-vector warping";
    case FgPeripheralMethod::bidirectional: return L"Bidirectional motion-vector interpolation";
    default: return L"DLSS";
    }
}
} // namespace xrfb

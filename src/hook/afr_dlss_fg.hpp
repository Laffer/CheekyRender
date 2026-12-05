#pragma once
#include "xrfb/frame_transport_protocol.hpp"
#include "xrfb/fg_peripheral_method.hpp"
#include <d3d12.h>
#include <array>
#include <memory>

namespace xrfb::afr_fg {
struct AfrFgEyeMetadata {
    std::uint64_t frame{}, render{}, sequence{}, capture_qpc{}, camera_refresh_qpc{};
    std::uint32_t transformed{};
    std::array<float,4> orientation{}, full_orientation{};
};
struct FoveatedFgSettings {
    UINT multiplier{2};
    UINT percent{50};
    UINT center_percent{100};
    UINT peripheral_method{static_cast<UINT>(FgPeripheralMethod::bidirectional)};
    bool sharp_center{true};
    float center_width{0.5F},center_height{0.4F},transition_width{};
    float height_offset{};
    UINT depth_bits{32},motion_bits{32};
};
struct AfrFgPair {
    std::array<ID3D12Resource*,2> textures{};
    std::array<AfrFgEyeMetadata,2> eyes{};
    // Native metadata tags the GPU-selected fallback when NGX disables interpolation.
    std::array<ID3D12Resource*,2> native_textures{};
    std::array<AfrFgEyeMetadata,2> native_eyes{};
    bool candidate{}, ready{}, evaluated{},center_evaluated{},center_candidate{};
    UINT center_width{},center_height{};
    std::array<FrameOutputRegion,2> native_regions{}, output_regions{};
    bool direct_output{};
    bool custom_peripheral{};
    // Non-owning per-phase views; lifetime belongs to AfrDlssFg state.
    std::uint32_t interpolation_index{1};
};
class AfrDlssFg {
public:
    AfrDlssFg();
    ~AfrDlssFg();
    // Record the color copy and one temporal sample of the per-eye evaluation
    // on the ordered game queue. In 4x, call indices 1,2,3 in that order.
    AfrFgPair record(ID3D12Device*,ID3D12GraphicsCommandList*,ID3D12Resource*,
                     ID3D12Resource* depth, ID3D12Resource* motion,
                     const FrameTransportBlockV1&,std::uint32_t slot,
                     ID3D12Resource* decision_readback, const wchar_t* runtime_path,
                     const FoveatedFgSettings& settings, ID3D12DescriptorHeap* resize_heap,
                     ID3D12Resource* transport_output, const FoveatedOutputLayout& layout,
                     ID3D12DescriptorHeap* selection_heap,
                     ID3D12DescriptorHeap* peripheral_heap,
                     ID3D12QueryHeap* timestamps=nullptr, UINT first_query=0,
                     UINT interpolation_index=1, UINT decision_offset=0);
    [[nodiscard]] bool needs_reset(UINT width, UINT height, UINT guide_width, UINT guide_height, const FoveatedFgSettings&) const noexcept;
    void set_log_sink(void (*sink)(const char*) noexcept);
    void invalidate() noexcept;
    [[nodiscard]] std::uint64_t private_output_bytes() const noexcept;
    [[nodiscard]] std::uint64_t peripheral_history_bytes() const noexcept;
    // GPU must be idle before releasing features or eye images.
    void reset() noexcept;
private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace xrfb::afr_fg

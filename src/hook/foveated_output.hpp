#pragma once

#include "xrfb/foveated_output.hpp"
#include "xrfb/frame_transport_protocol.hpp"
#include <d3d12.h>
#include <wrl/client.h>

namespace xrfb {

class FoveatedOutputPacker {
public:
    HRESULT configure(ID3D12Device* device, DXGI_FORMAT format,
                      ID3D12Resource* const* targets, std::uint32_t slot_count) noexcept;
    // Slot descriptors may only be rewritten once its producer work and host
    // acknowledgement have retired. The producer already enforces this.
    void record(ID3D12GraphicsCommandList* commands, ID3D12Resource* source,
                D3D12_RESOURCE_STATES source_state, ID3D12Resource* target,
                std::uint32_t slot, const FoveatedOutputLayout& layout) noexcept;
    void reset() noexcept;

private:
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> sources_, targets_;
    DXGI_FORMAT format_{};
    UINT srv_increment_{}, rtv_increment_{};
};

} // namespace xrfb

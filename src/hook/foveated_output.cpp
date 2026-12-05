#include "foveated_output.hpp"
#include "foveated_output_vertex_shader.hpp"
#include "foveated_output_pixel_shader.hpp"
#include <array>

namespace xrfb {
namespace {
void transition(ID3D12GraphicsCommandList* commands, ID3D12Resource* resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept {
    if (before == after) return;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    commands->ResourceBarrier(1U, &barrier);
}
DXGI_FORMAT encoded_view(DXGI_FORMAT format) noexcept {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return format;
    }
}
}

HRESULT FoveatedOutputPacker::configure(ID3D12Device* device, DXGI_FORMAT format,
                                       ID3D12Resource* const* targets, std::uint32_t slot_count) noexcept {
    reset();
    device_ = device;
    format_ = encoded_view(format);
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1U;
    std::array<D3D12_ROOT_PARAMETER, 2> parameters{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].DescriptorTable = {1U, &range};
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[1].Constants = {0U, 0U, 10U};
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC root{2U, parameters.data(), 1U, &sampler,
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    Microsoft::WRL::ComPtr<ID3DBlob> serialized, errors;
    auto result = D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1,
                                            &serialized, &errors);
    if (FAILED(result)) return result;
    result = device->CreateRootSignature(0U, serialized->GetBufferPointer(),
        serialized->GetBufferSize(), IID_PPV_ARGS(&root_));
    if (FAILED(result)) return result;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = root_.Get();
    pipeline.VS = {xrfb_foveated_output_vertex_shader, sizeof(xrfb_foveated_output_vertex_shader)};
    pipeline.PS = {xrfb_foveated_output_pixel_shader, sizeof(xrfb_foveated_output_pixel_shader)};
    pipeline.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pipeline.SampleMask = UINT_MAX;
    pipeline.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pipeline.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pipeline.RasterizerState.DepthClipEnable = TRUE;
    pipeline.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pipeline.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipeline.NumRenderTargets = 1U;
    pipeline.RTVFormats[0] = format_;
    pipeline.SampleDesc.Count = 1U;
    result = device->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(&pipeline_));
    if (FAILED(result)) return result;
    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
        slot_count, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0U};
    result = device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&sources_));
    if (FAILED(result)) return result;
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    result = device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&targets_));
    if (FAILED(result)) return result;
    srv_increment_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    rtv_increment_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_RENDER_TARGET_VIEW_DESC view{};
    view.Format = format_;
    view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    auto handle = targets_->GetCPUDescriptorHandleForHeapStart();
    for (std::uint32_t slot{}; slot < slot_count; ++slot) {
        device->CreateRenderTargetView(targets[slot], &view, handle);
        handle.ptr += rtv_increment_;
    }
    return S_OK;
}

void FoveatedOutputPacker::record(ID3D12GraphicsCommandList* commands,
    ID3D12Resource* source, D3D12_RESOURCE_STATES source_state,
    ID3D12Resource* target, std::uint32_t slot, const FoveatedOutputLayout& layout) noexcept {
    const auto description = source->GetDesc();
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = format_;
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.Texture2D.MipLevels = 1U;
    auto cpu = sources_->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += slot * srv_increment_;
    device_->CreateShaderResourceView(source, &view, cpu);
    transition(commands, source, source_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(commands, target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12DescriptorHeap* heaps[]{sources_.Get()};
    commands->SetDescriptorHeaps(1U, heaps);
    commands->SetGraphicsRootSignature(root_.Get());
    commands->SetPipelineState(pipeline_.Get());
    commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    auto gpu = sources_->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += slot * srv_increment_;
    commands->SetGraphicsRootDescriptorTable(0U, gpu);
    auto rtv = targets_->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += slot * rtv_increment_;
    commands->OMSetRenderTargets(1U, &rtv, FALSE, nullptr);
    const auto draw = [&](UINT y, UINT width, UINT height, UINT x, UINT crop_y,
                          UINT crop_width, UINT crop_height) {
        const float constants[]{static_cast<float>(description.Width), static_cast<float>(description.Height),
            static_cast<float>(x), static_cast<float>(crop_y),
            static_cast<float>(crop_width), static_cast<float>(crop_height),
            0.0F, static_cast<float>(y), static_cast<float>(width), static_cast<float>(height)};
        commands->SetGraphicsRoot32BitConstants(1U, 10U, constants, 0U);
        D3D12_VIEWPORT viewport{0.0F, static_cast<float>(y), static_cast<float>(width),
            static_cast<float>(height), 0.0F, 1.0F};
        D3D12_RECT scissor{0, static_cast<LONG>(y), static_cast<LONG>(width), static_cast<LONG>(y + height)};
        commands->RSSetViewports(1U, &viewport);
        commands->RSSetScissorRects(1U, &scissor);
        commands->DrawInstanced(3U, 1U, 0U, 0U);
    };
    draw(0U, layout.focus_width, layout.focus_height, layout.focus_x, layout.focus_y,
         layout.focus_width, layout.focus_height);
    draw(layout.focus_height, layout.context_width, layout.context_height, 0U, 0U,
         static_cast<UINT>(description.Width), description.Height);
    transition(commands, target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
    transition(commands, source, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, source_state);
}

void FoveatedOutputPacker::reset() noexcept {
    pipeline_.Reset(); root_.Reset(); sources_.Reset(); targets_.Reset(); device_.Reset();
}
} // namespace xrfb

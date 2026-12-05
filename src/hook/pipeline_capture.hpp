#pragma once
#include "afw_bridge.hpp"
#include "afw_runtime_abi.hpp"
#include "fh6_view_history.hpp"

namespace xrfb::afw::pipeline_capture {
// F5 selects the next exactly tagged main-camera application in any render mode. Every GPU copy
// retires on the command list's own queue; CPU packet collection does no I/O.
void initialize(ID3D12Device*, dlss::LogSink) noexcept;
void frame(fh6::view_history::Identity, bool enabled, bool camera_boundary = true) noexcept;
bool matches(std::uint64_t render) noexcept;
// Diagnostic window only; this is never ownership for a worker's GPU inputs.
std::uint64_t active_render() noexcept;
void bytes(std::uint64_t render, const char* label, const void*, std::size_t) noexcept;
void missing(std::uint64_t render, const char* reason) noexcept;
void shader(std::uint64_t render, const void*, std::size_t) noexcept;
void buffer(ID3D12GraphicsCommandList*, std::uint64_t render, const char* label,
            ID3D12Resource*, UINT64 offset, UINT size, D3D12_RESOURCE_STATES) noexcept;
void packet(std::uint64_t render, const char* label, std::uint64_t key, const void* original, const void* selected, std::size_t size) noexcept;
void texture(ID3D12GraphicsCommandList*, std::uint64_t render, const char* label,
             ID3D12Resource*, D3D12_RESOURCE_STATES, D3D12_BOX region = {}) noexcept;
void configure(std::uint64_t render, unsigned width, unsigned height) noexcept;
void install_device(ID3D12Device*, HMODULE, dlss::LogSink) noexcept;
// Notifications from the single command-list hook owner; never patch slots.
void on_barriers(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*, const void* caller) noexcept;
void on_signature(ID3D12GraphicsCommandList*, ID3D12RootSignature*) noexcept;
void on_table(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE) noexcept;
void pipeline(ID3D12PipelineState*, const D3D12_COMPUTE_PIPELINE_STATE_DESC&, bool native_only = true) noexcept;
void bind(ID3D12GraphicsCommandList*, ID3D12PipelineState* original,
          ID3D12PipelineState* selected, bool traffic) noexcept;
void before_dispatch(ID3D12GraphicsCommandList*) noexcept;
void after_dispatch(ID3D12GraphicsCommandList*) noexcept;
void begin_afw(ID3D12GraphicsCommandList*, ID3D12DescriptorHeap*, const Input&, const abi::Camera&,
               std::uint32_t options) noexcept;
void end_afw(ID3D12GraphicsCommandList*, std::uint64_t render) noexcept;
void end_frame(std::uint64_t render) noexcept;
void submitted(ID3D12CommandQueue*, UINT count, ID3D12CommandList* const*) noexcept;
void drain() noexcept;
}

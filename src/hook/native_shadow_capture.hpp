#pragma once
#include "pipeline_capture.hpp"

namespace xrfb::afw::shadow_capture {
void initialize(ID3D12Device*, dlss::LogSink) noexcept;
void start_temporal_experiment(dlss::LogSink) noexcept;
// Bits 0-1: 0 not started, 1 searching, 2 active, 3 unavailable.
// Bits 2-14: which of the 13 FH6 binding addresses were located.
std::uint32_t address_report() noexcept;
void resource(ID3D12Resource*) noexcept;
// Central D3D12 hook owner registers command lists and dispatches observation.
// No shadow code is allowed to replace command-list vtable entries.
unsigned command_hook_mask() noexcept;
void register_command(ID3D12GraphicsCommandList*) noexcept;
ID3D12DescriptorHeap* descriptor_heap(D3D12_GPU_DESCRIPTOR_HANDLE) noexcept;
void on_reset(ID3D12GraphicsCommandList*,ID3D12PipelineState*) noexcept;
void on_clear(ID3D12GraphicsCommandList*,ID3D12PipelineState*) noexcept;
void on_pipeline(ID3D12GraphicsCommandList*,ID3D12PipelineState*) noexcept;
void on_heaps(ID3D12GraphicsCommandList*,UINT,ID3D12DescriptorHeap* const*) noexcept;
void on_signature(ID3D12GraphicsCommandList*,bool,ID3D12RootSignature*) noexcept;
void on_table(ID3D12GraphicsCommandList*,bool,UINT,D3D12_GPU_DESCRIPTOR_HANDLE) noexcept;
void on_cbv(ID3D12GraphicsCommandList*,bool,UINT,UINT64) noexcept;
void on_constants(ID3D12GraphicsCommandList*,bool,UINT,UINT,const void*,UINT) noexcept;
void on_targets(ID3D12GraphicsCommandList*,UINT,const D3D12_CPU_DESCRIPTOR_HANDLE*,BOOL) noexcept;
void on_barriers(ID3D12GraphicsCommandList*,UINT,const D3D12_RESOURCE_BARRIER*) noexcept;
void on_enhanced(ID3D12GraphicsCommandList*,UINT,const D3D12_BARRIER_GROUP*) noexcept;
void prepare_submission(ID3D12CommandQueue*,UINT,ID3D12CommandList* const*) noexcept;
void submitted(ID3D12CommandQueue*,UINT,ID3D12CommandList* const*) noexcept;
void on_before(ID3D12GraphicsCommandList*,bool) noexcept;
void on_after(ID3D12GraphicsCommandList*) noexcept;
void on_indirect(ID3D12GraphicsCommandList*,ID3D12CommandSignature*) noexcept;
void finish(std::uint64_t render) noexcept;
// Only the verified main presentation Render scope may supply an eye identity.
// Deferred worker lists and nested auxiliary views are not assigned its tag.
class Scope {
    fh6::view_history::Identity previous_{};
    std::uintptr_t previous_presentation_{};
public:
    explicit Scope(fh6::view_history::Identity, std::uintptr_t presentation = 0, UINT qualification = 0) noexcept;
    ~Scope();
};
}

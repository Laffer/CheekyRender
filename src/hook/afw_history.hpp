#pragma once
#include "dlss_nr_interop.hpp"
#include <d3d12.h>
#if XRFB_AFW_HISTORY_TRACE
#include <array>
#endif

namespace xrfb::afw::history {
// Optional exact-bytecode replacements adapted from the supplied
// ClarkCheekyKent/UEVR-ACR-AFW backend. No Unreal or Rally native hooks.
void install_device(ID3D12Device*, dlss::LogSink) noexcept;
ID3D12PipelineState* select_pipeline(ID3D12GraphicsCommandList*, ID3D12PipelineState*) noexcept;
void before_dispatch(ID3D12GraphicsCommandList*, UINT, UINT, UINT) noexcept;
void after_dispatch(ID3D12GraphicsCommandList*) noexcept;
bool corrections_ready(std::uint32_t options) noexcept;
bool traffic_binding_ready(ID3D12GraphicsCommandList*) noexcept;
#if XRFB_AFW_HISTORY_TRACE
// Shader order: 42 (mask), 47 (depth), 50/51 (color), 52 (color/depth).
struct Bindings {
    std::array<unsigned, 5> original{}, replacement{}, other_list{};
    unsigned calls{}, unmatched{}, ready{};
};
#endif
class Scope {
public:
    Scope(ID3D12GraphicsCommandList*, std::uint32_t options, bool observe = false,
        D3D12_GPU_DESCRIPTOR_HANDLE traffic = {}) noexcept;
    ~Scope();
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
#if XRFB_AFW_HISTORY_TRACE
    const Bindings& bindings() const noexcept { return observed; }
#endif
private:
    ID3D12GraphicsCommandList* previous_list{};
    std::uint32_t previous_options{};
    D3D12_GPU_DESCRIPTOR_HANDLE previous_traffic{};
    bool previous_traffic_pipeline{};
#if XRFB_GPU_CRASH_DIAGNOSTICS
    unsigned previous_shader{};
#endif
#if XRFB_AFW_HISTORY_TRACE
    Bindings observed{};
    Bindings* previous_bindings{};
#endif
};
} // namespace xrfb::afw::history

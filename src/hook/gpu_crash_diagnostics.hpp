#pragma once
#include <d3d12.h>

namespace xrfb::gpu_crash {
using LogSink = void (*)(const char*);
#if XRFB_GPU_CRASH_DIAGNOSTICS
// Must run before the first intercepted D3D12CreateDevice, never on an
// already-created device. The removal event works without Present succeeding.
void prepare(LogSink) noexcept;
void attach(ID3D12Device*) noexcept;
void name(ID3D12Object*, const wchar_t*) noexcept;
void marker(ID3D12GraphicsCommandList*, const char*) noexcept;
void report_if_removed(ID3D12Device*) noexcept;
void record(const char* format, ...) noexcept;
#else
inline void prepare(LogSink) noexcept {}
inline void attach(ID3D12Device*) noexcept {}
inline void name(ID3D12Object*, const wchar_t*) noexcept {}
inline void marker(ID3D12GraphicsCommandList*, const char*) noexcept {}
inline void report_if_removed(ID3D12Device*) noexcept {}
inline void record(const char*, ...) noexcept {}
#endif
} // namespace xrfb::gpu_crash

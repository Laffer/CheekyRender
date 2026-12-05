#pragma once
#include "afw_bridge.hpp"

namespace xrfb::afw::motion_trace {
#if XRFB_NATIVE_MOTION_TRACE
// Called with the AFW state mutex held. Never waits for GPU completion.
// Guide copies enter and leave COMMON; resources and descriptors are private.
void record(ID3D12GraphicsCommandList*, ID3D12Resource* depth,
            ID3D12Resource* motion, const Input&, ID3D12Fence*, dlss::LogSink) noexcept;
void submitted(std::uint64_t fence_value) noexcept;
void drain() noexcept;
#endif
}

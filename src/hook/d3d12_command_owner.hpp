#pragma once
#include <d3d12.h>

namespace xrfb::d3d12_commands {
// Only dxgi_proxy installs or forwards command-list vtable hooks. Consumers
// select resources or observe calls through notifications from that owner.
bool ensure(ID3D12GraphicsCommandList*) noexcept;
bool ready(ID3D12GraphicsCommandList*) noexcept;
}

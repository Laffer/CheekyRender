#pragma once
#include "afw_bridge.hpp"
#include "afw_runtime_abi.hpp"
#include "fh6_object_history.hpp"
#include <DirectXMath.h>

namespace xrfb::afw::traffic {
struct Model { DirectX::XMFLOAT4X4 past{}, present{}; };
struct Frame {
    const Input* input{};
    const fh6::object_history::RigidSnapshot* objects{};
    ID3D12Resource* depth{};
    ID3D12Resource* motion{};
    ID3D12Resource* packed{};
};
// Uploads and descriptors belong to an AFW input slot and share its retirement
// fence. The output is read immediately on the ordered presentation queue.
struct Context {
    Microsoft::WRL::ComPtr<ID3D12Resource> upload;
    std::vector<Model> models;
    std::vector<const fh6::object_history::RigidGuide*> present_objects;
};
bool record(ID3D12Device*, ID3D12GraphicsCommandList*, unsigned slot,
    Context&, const Frame& current, const Frame& historical, const Frame& reference,
    const abi::Camera&, unsigned width, unsigned height, float visibility_tolerance, std::uint32_t options, bool may_resize,
    abi::Texture& output) noexcept;
} // namespace xrfb::afw::traffic

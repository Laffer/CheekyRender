// Exact-format, zero-origin SR motion copies. A slot remains reserved from
// recording until the submission fence completes, including the DLSS reader.
struct DlssMotionCropSlot {
    Microsoft::WRL::ComPtr<ID3D12Resource> texture;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    ID3D12CommandList* recorded_on{};
    std::uint64_t signal{};
};
struct DlssMotionCropPool {
    std::mutex mutex;
    std::array<DlssMotionCropSlot, 16U> slots;
    bool fatal{};
} dlss_motion_crop_pool;

ID3D12Resource* prepare_dlss_motion_crop(ID3D12GraphicsCommandList* commands,
    ID3D12Resource* source, std::uint32_t x, std::uint32_t y,
    std::uint32_t width, std::uint32_t height, D3D12_RESOURCE_STATES state) noexcept {
    if (!commands || !source || !width || !height ||
        static_cast<UINT>(state) == 0xFFFFFFFFU) return nullptr;
    auto desc = source->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        desc.SampleDesc.Count != 1U || desc.DepthOrArraySize != 1U ||
        (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0U ||
        static_cast<std::uint64_t>(x) + width > desc.Width ||
        static_cast<std::uint64_t>(y) + height > desc.Height) return nullptr;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(commands->GetDevice(IID_PPV_ARGS(&device)))) return nullptr;
    auto& pool = dlss_motion_crop_pool;
    std::lock_guard lock{pool.mutex};
    if (pool.fatal) return nullptr;
    for (auto& slot : pool.slots) {
        if (slot.recorded_on) continue;
        if (slot.fence) {
            const auto completed = slot.fence->GetCompletedValue();
            if (completed == UINT64_MAX || completed < slot.signal) continue;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> owner;
        if (slot.fence && (FAILED(slot.fence->GetDevice(IID_PPV_ARGS(&owner))) ||
            owner.Get() != device.Get())) continue;
        if (!slot.fence && FAILED(device->CreateFence(0U, D3D12_FENCE_FLAG_NONE,
                IID_PPV_ARGS(&slot.fence)))) return nullptr;
        const auto old = slot.texture ? slot.texture->GetDesc() : D3D12_RESOURCE_DESC{};
        if (!slot.texture || old.Width != width || old.Height != height || old.Format != desc.Format) {
            desc.Width = width; desc.Height = height;
            desc.MipLevels = 1U; desc.Alignment = 0U;
            desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            Microsoft::WRL::ComPtr<ID3D12Resource> texture;
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
                    &desc, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                    IID_PPV_ARGS(&texture)))) return nullptr;
            slot.texture = std::move(texture);
        }
        transition_resource(commands, source, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition_resource(commands, slot.texture.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.pResource = source; from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.pResource = slot.texture.Get(); to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        const D3D12_BOX box{x, y, 0U, x + width, y + height, 1U};
        commands->CopyTextureRegion(&to, 0U, 0U, 0U, &from, &box);
        transition_resource(commands, source, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
        transition_resource(commands, slot.texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        slot.recorded_on = commands;
        return slot.texture.Get();
    }
    return nullptr;
}

void notify_dlss_motion_crop_submission(ID3D12CommandQueue* queue, UINT count,
    ID3D12CommandList* const* lists) noexcept {
    if (!queue || !lists) return;
    auto& pool = dlss_motion_crop_pool;
    std::lock_guard lock{pool.mutex};
    if (pool.fatal) return;
    for (auto& slot : pool.slots) {
        if (!slot.recorded_on) continue;
        for (UINT index{}; index < count; ++index) {
            if (slot.recorded_on != lists[index]) continue;
            if (FAILED(queue->Signal(slot.fence.Get(), ++slot.signal))) {
                pool.fatal = true;
                emit_essential("DLSS motion blur fix retirement signal failed");
                return;
            }
            slot.recorded_on = nullptr;
            break;
        }
    }
}

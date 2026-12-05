// Normal rendering needs state observations only for textures accepted by the
// temporal contracts. F5 continues to use the full resource map while active.
// Registry entries are immutable and remain valid for recording-thread caches.
bool temporal_state_texture(const D3D12_RESOURCE_DESC& d) noexcept {
    if(d.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize!=1 ||
       d.SampleDesc.Count!=1 || !d.MipLevels || d.MipLevels>16 ||
       (d.Flags&D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))return false;
    switch(d.Format) {
    case DXGI_FORMAT_R32_TYPELESS:case DXGI_FORMAT_R32_FLOAT:case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_UINT:case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8_TYPELESS:case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:case DXGI_FORMAT_R8_SNORM:case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:case DXGI_FORMAT_R10G10B10A2_UNORM:case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R11G11B10_FLOAT:return true;
    default:return false;
    }
}
struct TemporalStateResource {
    ID3D12Resource* resource{};
    Life life;
    D3D12_RESOURCE_DESC desc{};
};
constexpr UINT temporal_state_resource_capacity=32768;
std::array<std::atomic<TemporalStateResource*>,temporal_state_resource_capacity> temporal_state_resources;
std::vector<std::unique_ptr<TemporalStateResource>> temporal_state_resource_entries;
std::atomic<bool> temporal_state_resources_full{};
UINT temporal_state_resource_bucket(ID3D12Resource* ptr) noexcept {
    const auto value=reinterpret_cast<UINT64>(ptr);
    return static_cast<UINT>(((value>>4)^(value>>12))&(temporal_state_resource_capacity-1));
}
void publish_temporal_state_resource_locked(ID3D12Resource* ptr,const Resource& resource) {
    if(!temporal_state_texture(resource.desc))return;
    auto entry=std::make_unique<TemporalStateResource>();
    entry->resource=ptr;entry->life=resource.life;entry->desc=resource.desc;
    auto bucket=temporal_state_resource_bucket(ptr);
    for(UINT i=0;i<temporal_state_resource_capacity;++i,bucket=(bucket+1)&(temporal_state_resource_capacity-1)) {
        const auto previous=temporal_state_resources[bucket].load(std::memory_order_relaxed);
        if(!previous || previous->resource==ptr) {
            auto* published=entry.get();temporal_state_resource_entries.push_back(std::move(entry));
            temporal_state_resources[bucket].store(published,std::memory_order_release);return;
        }
    }
    // Capacity pressure retains the full, synchronized observation path.
    temporal_state_resources_full.store(true,std::memory_order_release);
}
const TemporalStateResource* temporal_state_resource(ID3D12Resource* ptr) noexcept {
    if(!ptr)return nullptr;
    thread_local std::array<TemporalStateResource*,4> cache{};
    thread_local UINT next{};
    for(auto* entry:cache)if(entry && entry->resource==ptr && live(entry->life))return entry;
    auto bucket=temporal_state_resource_bucket(ptr);
    for(UINT i=0;i<temporal_state_resource_capacity;++i,bucket=(bucket+1)&(temporal_state_resource_capacity-1)) {
        auto* entry=temporal_state_resources[bucket].load(std::memory_order_acquire);if(!entry)return nullptr;
        if(entry->resource==ptr) {
            if(!live(entry->life))return nullptr;
            cache[next++%cache.size()]=entry;return entry;
        }
    }
    return nullptr;
}

void record_legacy_texture_state(List& local,ID3D12Resource* ptr,const Life& life,
    const D3D12_RESOURCE_DESC& desc,const D3D12_RESOURCE_BARRIER& barrier) {
    if(colour_chain(desc)) {
        auto& mips=local.colour_mips[ptr];
        for(UINT mip=0;mip<desc.MipLevels;++mip)
            if(barrier.Transition.Subresource==D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES || barrier.Transition.Subresource==mip) {
                auto& m=mips[mip];m={};m.life=life;m.state=barrier.Transition.StateAfter;
                m.known=local.states_supported && barrier.Flags!=D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
                local.state_updates=true;
            }
    }
    if(barrier.Transition.Subresource!=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && barrier.Transition.Subresource!=0)return;
    if(local.states.size()>=2048 && !local.states.contains(ptr))return;
    auto& s=local.states[ptr];s.life=life;
    s.known=local.states_supported && barrier.Flags!=D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY &&
        (barrier.Transition.Subresource==D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
         (barrier.Transition.Subresource==0 && desc.DepthOrArraySize==1));
    s.state=barrier.Transition.StateAfter;s.enhanced=false;local.state_updates=true;
}
void record_enhanced_texture_state(List& local,ID3D12Resource* ptr,const Life& life,
    const D3D12_RESOURCE_DESC& desc,const D3D12_TEXTURE_BARRIER& barrier) {
    const auto& range=barrier.Subresources;
    if(colour_chain(desc)) {
        auto& mips=local.colour_mips[ptr];
        for(UINT mip=0;mip<desc.MipLevels;++mip) {
            const bool all=range.IndexOrFirstMipLevel==D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            const bool single=!range.NumMipLevels && range.IndexOrFirstMipLevel==mip;
            const bool span=range.NumMipLevels && !range.FirstArraySlice && !range.FirstPlane &&
                range.NumArraySlices==1 && range.NumPlanes==1 && mip>=range.IndexOrFirstMipLevel &&
                mip-range.IndexOrFirstMipLevel<range.NumMipLevels;
            if(!all && !single && !span)continue;
            auto& m=mips[mip];m={};m.life=life;m.enhanced=true;
            m.known=local.states_supported && barrier.SyncAfter!=D3D12_BARRIER_SYNC_SPLIT;
            m.layout=barrier.LayoutAfter;m.access=barrier.AccessAfter;m.sync=barrier.SyncAfter;
            local.state_updates=true;
        }
    }
    if(range.IndexOrFirstMipLevel!=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES &&
       (range.IndexOrFirstMipLevel!=0 || (range.NumMipLevels!=0 && (range.FirstArraySlice!=0 || range.FirstPlane!=0))))return;
    if(local.states.size()>=2048 && !local.states.contains(ptr))return;
    auto& s=local.states[ptr];s.life=life;s.enhanced=true;
    s.known=local.states_supported && barrier.SyncAfter!=D3D12_BARRIER_SYNC_SPLIT &&
        (range.IndexOrFirstMipLevel==D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
         (desc.DepthOrArraySize==1 && range.IndexOrFirstMipLevel==0 &&
          (range.NumMipLevels==0 || (range.FirstArraySlice==0 && range.FirstPlane==0 && range.NumArraySlices==1 && range.NumPlanes==1))));
    s.layout=barrier.LayoutAfter;s.access=barrier.AccessAfter;s.sync=barrier.SyncAfter;local.state_updates=true;
}

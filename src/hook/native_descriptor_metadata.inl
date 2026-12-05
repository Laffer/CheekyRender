// Descriptor contents follow the same synchronization as the native descriptors:
// different slots can be written concurrently; copying/reading a source requires
// the application to finish writing it first. Copy callbacks do not acquire the
// renderer-wide state mutex, allocate map nodes, or copy shared_ptrs per slot.
struct DescriptorValue {UINT64 payload{},tag{};};
static_assert(sizeof(DescriptorValue)==16);
constexpr UINT64 descriptor_valid=UINT64{1}<<62;
struct DescriptorStore {
    SIZE_T cpu{},end{},mirror_cpu{};
    UINT64 gpu{},gpu_end{};
    UINT stride{},count{};
    UINT stride_shift{},stride_mask{};
    bool power_of_two_stride{};
    D3D12_DESCRIPTOR_HEAP_TYPE type{};
    ID3D12DescriptorHeap* heap{};
    Life life;
    ComPtr<ID3D12DescriptorHeap> mirror;
    std::unique_ptr<DescriptorValue[]> values;
    SIZE_T slot_index(UINT64 offset) const noexcept {
        return static_cast<SIZE_T>(power_of_two_stride ? offset >> stride_shift : offset / stride);
    }
};
struct DescriptorIndex {std::vector<DescriptorStore*> cpu,gpu;};
std::mutex descriptor_registry_mutex;
std::vector<std::unique_ptr<DescriptorStore>> descriptor_stores;
std::atomic<std::shared_ptr<const DescriptorIndex>> descriptor_index;

DescriptorStore* descriptor_store(UINT64 handle,UINT count=1,bool gpu=false) {
    struct Cache {std::array<DescriptorStore*,4> cpu{},gpu{};UINT next_cpu{},next_gpu{};};
    thread_local Cache cache;
    const auto contains=[&](DescriptorStore* s) {
        if(!s)return false;
        const UINT64 begin=gpu?s->gpu:s->cpu,end=gpu?s->gpu_end:s->end;
        if(!begin || handle<begin || handle>=end || UINT64(count)*s->stride>end-handle)return false;
        const auto offset=handle-begin;
        const bool aligned=s->power_of_two_stride ? (offset&s->stride_mask)==0 : offset%s->stride==0;
        return aligned && live(s->life);
    };
    auto& entries=gpu?cache.gpu:cache.cpu;
    for(auto* entry:entries)if(contains(entry))return entry;
    const auto index=descriptor_index.load(std::memory_order_acquire);if(!index)return nullptr;
    const auto& ranges=gpu?index->gpu:index->cpu;
    auto it=std::upper_bound(ranges.begin(),ranges.end(),handle,[&](UINT64 value,const auto* item){
        return value<(gpu?item->gpu:item->cpu);});
    if(it==ranges.begin() || !contains(*--it))return nullptr;
    auto& next=gpu?cache.next_gpu:cache.next_cpu;entries[next++%entries.size()]=*it;return *it;
}

void register_descriptor_store(ID3D12DescriptorHeap* heap,const D3D12_DESCRIPTOR_HEAP_DESC& desc,
    const Life& life,ID3D12DescriptorHeap* mirror) {
    if(desc.Type==D3D12_DESCRIPTOR_HEAP_TYPE_DSV)return;
    auto record=std::make_unique<DescriptorStore>();record->heap=heap;record->life=life;
    record->stride=state.device->GetDescriptorHandleIncrementSize(desc.Type);record->count=desc.NumDescriptors;
    record->type=desc.Type;record->cpu=heap->GetCPUDescriptorHandleForHeapStart().ptr;
    if(!record->stride || !record->cpu || UINT64(desc.NumDescriptors)*record->stride>SIZE_MAX-record->cpu)return;
    record->power_of_two_stride=std::has_single_bit(record->stride);
    record->stride_shift=std::countr_zero(record->stride);record->stride_mask=record->stride-1;
    record->end=record->cpu+SIZE_T(desc.NumDescriptors)*record->stride;
    if(desc.Flags&D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
        record->gpu=heap->GetGPUDescriptorHandleForHeapStart().ptr;
        record->gpu_end=record->gpu+UINT64(desc.NumDescriptors)*record->stride;
    }
    record->mirror=mirror;
    if(mirror)record->mirror_cpu=mirror->GetCPUDescriptorHandleForHeapStart().ptr;
    if(desc.Type!=D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)record->values=std::make_unique<DescriptorValue[]>(desc.NumDescriptors);
    std::lock_guard lock{descriptor_registry_mutex};
    // Records and their lifetime tokens remain stable for thread-local caches.
    // A dead native heap cannot legally have an active descriptor operation.
    for(const auto& old:descriptor_stores)if(!live(old->life)){old->values.reset();old->mirror.Reset();}
    descriptor_stores.push_back(std::move(record));
    auto index=std::make_shared<DescriptorIndex>();
    for(const auto& entry:descriptor_stores)if(live(entry->life)) {
        index->cpu.push_back(entry.get());if(entry->gpu)index->gpu.push_back(entry.get());
    }
    std::sort(index->cpu.begin(),index->cpu.end(),[](const auto* a,const auto* b){return a->cpu<b->cpu;});
    std::sort(index->gpu.begin(),index->gpu.end(),[](const auto* a,const auto* b){return a->gpu<b->gpu;});
    descriptor_index.store(std::move(index),std::memory_order_release);
}

void descriptor_write(SIZE_T handle,DescriptorValue value) {
    if(auto* store=descriptor_store(handle);store && store->values)
        store->values[store->slot_index(handle-store->cpu)]=value;
}
std::optional<View> view_at_locked(SIZE_T handle) {
    const auto* store=descriptor_store(handle);if(!store || !store->values)return {};
    const auto value=store->values[store->slot_index(handle-store->cpu)];
    if(!(value.tag&descriptor_valid))return {};
    const auto kind=static_cast<Kind>((value.tag>>60)&3U);
    if(kind==Kind::cbv)return View{nullptr,{},kind,value.payload,UINT((value.tag>>48)&4095U)*256U,true};
    auto* ptr=reinterpret_cast<ID3D12Resource*>(value.payload);
    const auto r=state.resources.find(ptr);
    // Heap and resource addresses may be reused. A copied slot never acquires
    // the replacement resource's identity just because its COM pointer matches.
    if(r==state.resources.end() || !live(r->second.life) || r->second.descriptor_generation!=UINT(value.tag))return {};
    return View{ptr,r->second.life,kind,0,0,true,static_cast<DXGI_FORMAT>((value.tag>>32)&65535U)};
}
D3D12_CPU_DESCRIPTOR_HANDLE mirror_descriptor_locked(D3D12_CPU_DESCRIPTOR_HANDLE h,UINT count=1) {
    const auto* store=descriptor_store(h.ptr,count);
    return store && store->mirror_cpu?D3D12_CPU_DESCRIPTOR_HANDLE{store->mirror_cpu+h.ptr-store->cpu}:D3D12_CPU_DESCRIPTOR_HANDLE{};
}

void descriptor_copy_span(SIZE_T destination,SIZE_T source,UINT count) {
    auto* dst=descriptor_store(destination,count);if(!dst || !dst->values)return;
    auto* values=dst->values.get()+dst->slot_index(destination-dst->cpu);
    const auto* src=descriptor_store(source,count);
    if(src && src->values)
        std::memmove(values,src->values.get()+src->slot_index(source-src->cpu),SIZE_T(count)*sizeof(DescriptorValue));
    else std::fill_n(values,count,DescriptorValue{}); // An unknown overwrite invalidates old metadata.
}

void copy_views(ID3D12Device* device,UINT nd,const D3D12_CPU_DESCRIPTOR_HANDLE* dest,const UINT* ds,
    UINT ns,const D3D12_CPU_DESCRIPTOR_HANDLE* source,const UINT* ss,D3D12_DESCRIPTOR_HEAP_TYPE type) {
    if(copying || !nd || !ns || !dest || !source ||
       (type!=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && type!=D3D12_DESCRIPTOR_HEAP_TYPE_RTV))return;
    const auto sequence=temporal_perf.descriptor_batches.fetch_add(1,std::memory_order_relaxed);
    TemporalSample timer{temporal_perf.copy_samples,temporal_perf.copy_qpc_ticks,sequence};
    const auto stride=device->GetDescriptorHandleIncrementSize(type);
    UINT di{},si{},d_offset{},s_offset{};UINT64 total{};
    while(di<nd && si<ns) {
        const auto dn=ds?ds[di]:1U,sn=ss?ss[si]:1U;
        if(d_offset==dn){++di;d_offset=0;continue;}
        if(s_offset==sn){++si;s_offset=0;continue;}
        const UINT n=std::min(dn-d_offset,sn-s_offset);
        descriptor_copy_span(dest[di].ptr+SIZE_T(d_offset)*stride,source[si].ptr+SIZE_T(s_offset)*stride,n);
        d_offset+=n;s_offset+=n;total+=n;
    }
    temporal_perf.descriptors.fetch_add(total,std::memory_order_relaxed);
    if(type!=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)return;
    // Native source ranges stay ranges: no expansion into one source per slot.
    // Scratch storage belongs to this recording thread, not the global mutex.
    struct Scratch {std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> sources;std::vector<UINT> sizes;};
    thread_local Scratch scratch;
    UINT source_index{},source_offset{};
    for(UINT destination_index=0;destination_index<nd;++destination_index) {
        UINT remaining=ds?ds[destination_index]:1U;const UINT count=remaining;
        const auto mirror=mirror_descriptor_locked(dest[destination_index],count);
        scratch.sources.clear();scratch.sizes.clear();
        while(remaining && source_index<ns) {
            const UINT size=ss?ss[source_index]:1U;
            if(source_offset==size){++source_index;source_offset=0;continue;}
            const UINT n=std::min(remaining,size-source_offset);
            if(mirror.ptr) {
                D3D12_CPU_DESCRIPTOR_HANDLE src{source[source_index].ptr+SIZE_T(source_offset)*stride};
                const auto mapped=mirror_descriptor_locked(src,n);
                scratch.sources.push_back(mapped.ptr?mapped:src);scratch.sizes.push_back(n);
            }
            remaining-=n;source_offset+=n;
        }
        if(mirror.ptr && count && !remaining) {
            copy_original(device,1,&mirror,&count,static_cast<UINT>(scratch.sources.size()),
                scratch.sources.data(),scratch.sizes.data(),type);
            temporal_perf.mirror_driver_calls.fetch_add(1,std::memory_order_relaxed);
        }
    }
}

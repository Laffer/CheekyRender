// Included in the observer's private namespace. This is the production native
// history path; it does not depend on F5. PSO discovery, when enabled, only
// excludes unrelated draws; exact native table/constant bindings grant ownership.
// The binding ABI below is restricted to the verified FH6 package version.
ParameterUpdate common_original{};

// Always-on, throttled reasons for why the per-eye shadow history did or did
// not engage. Every early return below is otherwise silent, which hides
// build-specific layout mismatches (for example a Steam executable).
enum ShadowDiag : unsigned {
    sd_calls, sd_identity, sd_guide_missing, sd_guide_reset, sd_guide_interval, sd_guide_owner,
    sd_bad_handle, sd_bad_stride_start, sd_bad_packet, sd_param, sd_param_forward,
    sd_presentation, sd_processor, sd_common, sd_common_table, sd_common_count,
    sd_input_pointer, sd_input_table, sd_input_fields, sd_input_registry, sd_input_retain,
    sd_input_changed, sd_input_view, sd_input_desc, sd_input_size, sd_pending,
    sd_cu_producer, sd_cu_handles, sd_cu_source, sd_cu_table, sd_cu_no_pairs, sd_cu_no_match,
    sd_cu_fresh_rejected, sd_cu_pending_full, sd_cu_write_failed, sd_selected,
    sd_bound, sd_outputs_missing, sd_copied, sd_budget, sd_count
};
inline constexpr const char* shadow_diag_names[sd_count]{
    "calls", "noIdentity", "guideMissing", "guideReset", "guideNotSameEye", "guideOwner",
    "badHandle", "badStrideStart", "badPacket", "historyParam", "forwardSkipped",
    "noPresentation", "noProcessor", "noCommon", "commonTableMismatch", "commonCountMismatch",
    "inputPointer", "inputViewTable", "inputFields", "inputRegistry", "inputRetain",
    "inputChanged", "inputView", "inputDesc", "inputSizeMismatch", "pendingCommon",
    "updNoProducer", "updHandles", "updSourceMismatch", "updTableMissing", "updNoPairs", "updNoMatch",
    "updFreshRejected", "updPendingFull", "updWriteFailed", "SELECTED",
    "bound", "outputsMissing", "copiedPairs", "budgetRejected"};
std::array<std::atomic<unsigned long long>, sd_count> shadow_diag_counts{};
std::array<unsigned long long, sd_count> shadow_diag_reported{};
std::atomic<ULONGLONG> shadow_diag_next{};
std::atomic<unsigned> shadow_diag_lines{};
std::mutex shadow_diag_mutex;
void shadow_diag(ShadowDiag reason) noexcept {
    shadow_diag_counts[reason].fetch_add(1, std::memory_order_relaxed);
    const auto now = GetTickCount64();
    auto next = shadow_diag_next.load(std::memory_order_relaxed);
    if (now < next || !shadow_diag_next.compare_exchange_strong(next, now + 5000)) return;
    if (!temporal_log || shadow_diag_lines.load() >= 240U) return;
    std::unique_lock lock{shadow_diag_mutex, std::try_to_lock};
    if (!lock) return;
    std::string line = "Shadow history diag (5 s):";
    bool changed = false;
    for (unsigned i = 0; i < sd_count; ++i) {
        const auto value = shadow_diag_counts[i].load(std::memory_order_relaxed);
        const auto delta = value - shadow_diag_reported[i];
        shadow_diag_reported[i] = value;
        if (!delta) continue;
        changed = true;
        line += ' ';
        line += shadow_diag_names[i];
        line += '=';
        line += std::to_string(delta);
    }
    if (!changed) return;
    ++shadow_diag_lines;
    temporal_log(line.c_str());
}
struct HistoryInput {
    ComPtr<ID3D12Resource> resource;
    D3D12_RESOURCE_DESC desc{};
    DXGI_FORMAT format{};
    UINT64 source{};
};
struct HistoryPair {
    Identity producer{};
    UINT64 generation{},presentation{},bytes{};
    std::array<ComPtr<ID3D12Resource>,2> images;
    std::array<UINT64,2> descriptors{};
    ComPtr<ID3D12Fence> ready;
    bool submitted{};
    bool shader_read{};
    UINT family{};
    ~HistoryPair();
};
struct HistoryBinding {
    Identity current{},producer{};
    UINT64 generation{},presentation{},common{},native_table{},selected_table{};
    std::array<HistoryInput,2> inputs;
    std::shared_ptr<HistoryPair> reader;
    UINT64 shadow_gpu{},bound_gpu{};
    UINT root_index{};
    bool graphics{};
    bool pixel_output{};
    UINT family{};
    bool depth_is_read{};
};
struct HistoryProduction {
    Identity producer{};
    UINT64 generation{},presentation{};
    ComPtr<ID3D12Resource> shadow;
    Life life;
    ComPtr<ID3D12Fence> ready;
    bool submitted{};
};
struct LightingTable {ComPtr<ID3D12DescriptorHeap> heap;};
struct HistoryBatch {
    ComPtr<ID3D12Fence> fence;
    std::vector<std::shared_ptr<HistoryPair>> readers,writers;
    std::vector<HistoryBinding> bindings;
    std::vector<HistoryBinding> after_draw;
    std::vector<ComPtr<ID3D12Resource>> sources;
    std::vector<ComPtr<ID3D12DescriptorHeap>> descriptor_heaps;
    std::vector<std::shared_ptr<LightingTable>> lighting_tables;
    std::vector<std::shared_ptr<HistoryProduction>> productions,predecessors;
    bool submitted{},failed{};
};
struct HistoryState {
    struct Restore {UINT64 native_table{},selected_table{};};
    Identity latest{};
    std::map<UINT64,HistoryBinding> pending_common,pending_tables;
    std::map<UINT64,Restore> restores;
    std::map<ID3D12GraphicsCommandList*,std::shared_ptr<HistoryBatch>> batches;
    std::vector<std::shared_ptr<HistoryBatch>> retiring;
    std::vector<std::shared_ptr<HistoryPair>> pairs;
    std::map<ID3D12Resource*,std::shared_ptr<HistoryProduction>> productions;
    UINT64 callbacks{},input_rejected{},copies{},selected{},bound{},state_missing{},table_missing{},budget_rejected{},report_time{};
};
// Process lifetime allocation avoids calling the game's allocator during DLL
// shutdown. Normal retirement releases resources/descriptors after GPU fences.
HistoryState& history_state() {static auto* h=new HistoryState;return *h;}
constexpr UINT64 history_budget=768ULL*1024*1024;
constexpr std::size_t history_pair_limit=32;

// Draws on unrelated lists must not contend on the global descriptor mutex.
// Published keys are never removed, so readers need no lock or pointer lease.
struct HistoryWork {std::atomic<ID3D12GraphicsCommandList*> list{};std::atomic<unsigned> bits{};};
std::array<HistoryWork,8192> history_work;
std::atomic<bool> history_work_full{};
std::atomic<bool> history_pending_tables{};
bool history_has_work(ID3D12GraphicsCommandList* list,unsigned bits) noexcept {
    auto index=(reinterpret_cast<UINT64>(list)>>4)&8191U;
    for(UINT i=0;i<8192;++i,index=(index+1)&8191U) {
        auto& entry=history_work[index];const auto key=entry.list.load(std::memory_order_acquire);
        if(key==list)return (entry.bits.load(std::memory_order_acquire)&bits)!=0;
        if(!key)break;
    }
    return history_work_full.load(std::memory_order_acquire);
}
void history_set_work_locked(ID3D12GraphicsCommandList* list,unsigned bits,bool preserve_batch=true) noexcept {
    auto index=(reinterpret_cast<UINT64>(list)>>4)&8191U;
    for(UINT i=0;i<8192;++i,index=(index+1)&8191U) {
        auto& entry=history_work[index];const auto key=entry.list.load(std::memory_order_relaxed);
        if(key==list || (!key && bits)) {
            if(preserve_batch)bits|=entry.bits.load(std::memory_order_relaxed)&4U;
            entry.bits.store(bits,std::memory_order_release);
            if(!key)entry.list.store(list,std::memory_order_release);
            return;
        }
        if(!key)return;
    }
    if(bits)history_work_full.store(true,std::memory_order_release);
}

bool native_cpu_descriptor(UINT64 handle,D3D12_CPU_DESCRIPTOR_HANDLE& cpu) noexcept {
    const auto kind=handle&7U;UINT64 stride{},start{};
    if(!kind || kind>7 || !native_ready.load(std::memory_order_acquire) ||
       !guarded_read(native_abi.strides+kind*8,&stride,8) ||
       stride!=32 || !guarded_read(native_abi.starts+kind*8,&start,8) || !start)return false;
    const auto index=((handle&0xFFFFFFFFU)>>8)+((handle>>32)>>15);
    if(index>(UINT64_MAX-start)/stride)return false;
    cpu.ptr=static_cast<SIZE_T>(start+index*stride);return true;
}
UINT64 native_gpu_descriptor_locked(UINT64 handle) {
    D3D12_CPU_DESCRIPTOR_HANDLE cpu{};if(!native_cpu_descriptor(handle,cpu))return 0;
    for(const auto& [gpu,range]:state.shader_visible_heaps) if(live(range.life)) {
        const auto start=range.heap->GetCPUDescriptorHandleForHeapStart().ptr;
        const auto bytes=range.end-gpu;
        if(cpu.ptr>=start && cpu.ptr-start<bytes && (cpu.ptr-start)%32==0)return gpu+(cpu.ptr-start);
    }
    return 0;
}
__declspec(guard(nocf)) UINT64 native_descriptor_allocate() noexcept {
    using Allocate=UINT64*(__fastcall*)(UINT64*,UINT,UINT);
    UINT64 handle{};if(!native_ready.load(std::memory_order_acquire))return 0;
    __try {reinterpret_cast<Allocate>(native_abi.allocate)(&handle,1U,1U);}
    __except(EXCEPTION_EXECUTE_HANDLER){return 0;}
    return handle;
}
__declspec(guard(nocf)) void native_descriptor_free(UINT64 handle) noexcept {
    if(!handle)return;
    using Free=void(__fastcall*)(UINT64);
    __try {reinterpret_cast<Free>(native_abi.release)(handle);}
    __except(EXCEPTION_EXECUTE_HANDLER){}
}
HistoryPair::~HistoryPair() {for(auto descriptor:descriptors)native_descriptor_free(descriptor);}
bool write_native_table(UINT64 common,UINT64 expected,UINT64 replacement) noexcept {
    // This is a CPU reference to a table, not a write into shader-visible GPU
    // descriptors. The replacement was freshly allocated by the native pool.
    __try {
        auto* slot=reinterpret_cast<UINT64*>(common+0x10);
        if(*slot!=expected)return false;*slot=replacement;return true;
    } __except(EXCEPTION_EXECUTE_HANDLER){return false;}
}
__declspec(guard(nocf)) UINT64 fresh_native_table(UINT64 common,const UINT64* handles) noexcept {
    using Cache=UINT64*(__fastcall*)(void*,UINT64*,const UINT64*,UINT64);
    alignas(8) std::array<unsigned char,24> cache{};UINT64 result{};
    if(!guarded_read(common+0xF0,cache.data(),cache.size()))return 0;
    // Preserve the native descriptor type/count. Do not reuse the game's cache
    // handle or epoch: its normal table must remain available to other passes.
    std::memset(cache.data(),0,8);std::memset(cache.data()+16,0,4);
    __try {reinterpret_cast<Cache>(native_abi.cache)(cache.data(),&result,handles,23U);}
    __except(EXCEPTION_EXECUTE_HANDLER){return 0;}
    return result;
}
__declspec(guard(nocf)) bool retain_native_resource(UINT64 pointer,ID3D12Resource** output) noexcept {
    __try {return SUCCEEDED(reinterpret_cast<IUnknown*>(pointer)->QueryInterface(__uuidof(ID3D12Resource),reinterpret_cast<void**>(output)));}
    __except(EXCEPTION_EXECUTE_HANDLER){return false;}
}
bool native_input(UINT64 common,UINT index,DXGI_FORMAT expected,HistoryInput& input) {
    struct Source {UINT64 table,refs,descriptor;UINT first,second,format,dimension;};
    UINT64 pointer{},registry{},resource{};Source source{};
    if(!guarded_read(common+0x30+index*8,&pointer,8) ||
       !guarded_read(pointer,&source,sizeof(source))){shadow_diag(sd_input_pointer);return false;}
    if(source.table!=native_abi.view_table){shadow_diag(sd_input_table);return false;}
    if(source.first || !source.second || source.format!=expected || source.dimension!=D3D12_SRV_DIMENSION_TEXTURE2D) {
        shadow_diag(sd_input_fields);
        // One-time detail: which field differs from the inspected layout.
        static std::atomic<unsigned> detail{};
        if(temporal_log && detail.fetch_add(1)<4) {
            char line[200]{};std::snprintf(line,sizeof(line),
                "Shadow history diag: input t%u first=%u second=0x%X format=%u (expected %u) dimension=%u",
                index,source.first,source.second,source.format,static_cast<unsigned>(expected),source.dimension);
            temporal_log(line);
        }
        return false;
    }
    if(!guarded_read(native_abi.registry,&registry,8) || !registry ||
       !guarded_read(registry+(source.second&0xFFFFFU)*8,&resource,8) || !resource){shadow_diag(sd_input_registry);return false;}
    // This callback owns the native view. Retain the COM resource, then verify
    // the view/registry still refer to it before using its descriptor layout.
    ID3D12Resource* retained{};
    if(!retain_native_resource(resource,&retained)){shadow_diag(sd_input_retain);return false;}
    input.resource.Attach(retained);
    Source current{};UINT64 current_resource{};
    if(!guarded_read(pointer,&current,sizeof(current)) || std::memcmp(&source,&current,sizeof(source)) ||
       !guarded_read(registry+(source.second&0xFFFFFU)*8,&current_resource,8) || current_resource!=resource){shadow_diag(sd_input_changed);return false;}
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    if(!guarded_read(pointer+0x20,&view,sizeof(view)) || view.Format!=expected ||
       view.ViewDimension!=D3D12_SRV_DIMENSION_TEXTURE2D || view.Texture2D.MostDetailedMip!=0 ||
       view.Texture2D.PlaneSlice!=0 || view.Texture2D.ResourceMinLODClamp!=0 ||
       view.Shader4ComponentMapping!=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING){shadow_diag(sd_input_view);return false;}
    input.desc=input.resource->GetDesc();input.source=pointer;input.format=expected;
    // FH6's R32 depth history has a mip chain (eight levels in the inspected
    // run). The temporal shader explicitly samples t2 at LOD 0, so retain only
    // the base level, with a mip-zero SRV and subresource-specific barriers.
    const bool ok=input.desc.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D && input.desc.MipLevels>=1 &&
        input.desc.DepthOrArraySize==1 && input.desc.SampleDesc.Count==1 &&
        !(input.desc.Flags&D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    if(!ok)shadow_diag(sd_input_desc);
    return ok;
}
bool same_base_level_layout(const D3D12_RESOURCE_DESC& a,const D3D12_RESOURCE_DESC& b) {
    return a.Width==b.Width && a.Height==b.Height && a.Format==b.Format &&
        a.Dimension==b.Dimension && a.DepthOrArraySize==b.DepthOrArraySize &&
        a.SampleDesc.Count==b.SampleDesc.Count && a.SampleDesc.Quality==b.SampleDesc.Quality;
}
void history_retire_locked() {
    auto& h=history_state();
    std::erase_if(h.retiring,[](const auto& batch){return batch->submitted && !batch->failed &&
        batch->fence->GetCompletedValue()==1;});
    // A selected table and every recorded/submitted reader retain their pair.
    // Thus no descriptor/texture is retired before its last reader finishes.
    // Keep completed images for reuse. Allocating two committed textures and
    // native descriptors on every frame would introduce a new performance cost.
    std::erase_if(h.productions,[&](const auto& item) {
        const auto& p=item.second;
        return !live(p->life) || (p.use_count()==1 && p->submitted && p->ready->GetCompletedValue()==1 &&
            h.latest.render_id>p->producer.render_id+4);
    });
}
void history_report_locked() {
    if (!performance_diagnostics_enabled()) return;
    auto& h=history_state();const auto now=GetTickCount64();if(now-h.report_time<5000)return;h.report_time=now;
    if(!temporal_log)return;char line[384]{};
    std::snprintf(line,sizeof(line),"Native shadow per-eye history callbacks=%llu inputRejected=%llu copiedPairs=%llu selectedN2=%llu boundTables=%llu stateOrOutputMissing=%llu tableMissing=%llu budgetRejected=%llu heldPairs=%zu pendingTables=%zu",
        h.callbacks,h.input_rejected,h.copies,h.selected,h.bound,h.state_missing,h.table_missing,h.budget_rejected,h.pairs.size(),h.pending_tables.size());
    temporal_log(line);lighting_report_locked();
}
void history_parameter(bool forward,UINT64 shadow_gpu,const fh6::view_history::GuideOwnership& guide) {
    // The inspected ForwardPlus shader does not sample the normal t2/t6 pair.
    // Never apply that layout to a different native parameter family.
    if(forward){shadow_diag(sd_param_forward);return;}
    if(!history_installed.load() || !dlss::native_shadow_same_eye_history())return;
    shadow_diag(sd_param);
    UINT64 processor{},common{},table{};UINT count{};
    if(!owner_presentation){shadow_diag(sd_presentation);return;}
    if(!guarded_read(owner_presentation+0x40,&processor,8) || !processor){shadow_diag(sd_processor);return;}
    if(!guarded_read(processor+0x30,&common,8) || !guarded_read(common,&table,8)){shadow_diag(sd_common);return;}
    if(table!=native_abi.common_table){shadow_diag(sd_common_table);return;}
    if(!guarded_read(common+0x20,&count,4) || count!=23){shadow_diag(sd_common_count);return;}
    HistoryBinding binding;
    binding.current=owner;binding.generation=guide.generation;binding.presentation=owner_presentation;binding.common=common;
    binding.producer=owner;binding.shadow_gpu=shadow_gpu;
    {std::lock_guard lock{state.mutex};++history_state().callbacks;}
    if(!native_input(common,2,DXGI_FORMAT_R32_FLOAT,binding.inputs[0]) ||
       !native_input(common,6,DXGI_FORMAT_R10G10B10A2_UNORM,binding.inputs[1]) ||
       ((binding.inputs[0].desc.Width!=binding.inputs[1].desc.Width ||
         binding.inputs[0].desc.Height!=binding.inputs[1].desc.Height) && (shadow_diag(sd_input_size),true))) {
        std::lock_guard lock{state.mutex};++history_state().input_rejected;history_report_locked();return;
    }
    for(auto& input:binding.inputs)resource(input.resource.Get());
    std::lock_guard lock{state.mutex};auto& h=history_state();history_retire_locked();
    h.latest=owner;
    if(h.pending_common.size()<16 || h.pending_common.contains(common)){h.pending_common[common]=std::move(binding);shadow_diag(sd_pending);}
    history_report_locked();
}
void history_restore_common_locked(UINT64 common) {
    auto& restores=history_state().restores;const auto it=restores.find(common);if(it==restores.end())return;
    write_native_table(common,it->second.selected_table,it->second.native_table);restores.erase(it);
}
void history_common_updated(UINT64 common) {
    std::unique_lock lock{state.mutex};auto& h=history_state();
    const auto pending=h.pending_common.find(common);if(pending==h.pending_common.end())return;
    auto binding=std::move(pending->second);h.pending_common.erase(pending);
    if(!dlss::native_shadow_same_eye_history() || !binding.producer.found){shadow_diag(sd_cu_producer);return;}
    // Original updater has now copied the fresh source views into the native
    // cache. Validate it against the typed callback before selecting anything.
    std::array<UINT64,23> handles{};UINT64 native{};
    if(!guarded_read(common+0x120,handles.data(),sizeof(handles)) || !guarded_read(common+0x10,&native,8)){shadow_diag(sd_cu_handles);return;}
    for(UINT i=0;i<2;++i) {
        UINT64 source{},descriptor{};const auto index=i?6U:2U;
        if(!guarded_read(common+0x30+index*8,&source,8) || source!=binding.inputs[i].source ||
           !guarded_read(source+0x10,&descriptor,8) || descriptor!=handles[index]){shadow_diag(sd_cu_source);return;}
    }
    const auto native_gpu=native_gpu_descriptor_locked(native);if(!native_gpu){++h.table_missing;shadow_diag(sd_cu_table);return;}
    binding.native_table=native;binding.selected_table=native;
    for(const auto& pair:h.pairs) if(pair->family==binding.family && pair->submitted && pair->producer.eye==binding.current.eye &&
        pair->generation==binding.generation && pair->presentation==binding.presentation &&
        pair->producer.token.index+2U==binding.current.token.index &&
        pair->producer.render_id+2U==binding.current.render_id &&
        same_base_level_layout(pair->images[0]->GetDesc(),binding.inputs[0].desc) &&
        same_base_level_layout(pair->images[1]->GetDesc(),binding.inputs[1].desc)) {
        binding.reader=pair;break;
    }
    if(!binding.reader)shadow_diag(h.pairs.empty()?sd_cu_no_pairs:sd_cu_no_match);
    UINT64 selected_gpu=native_gpu;
    if(binding.reader) {
        handles[2]=binding.reader->descriptors[0];handles[6]=binding.reader->descriptors[1];
        // Native copying can enter the descriptor observer. It must run outside
        // our metadata mutex, including when the frame allocator grows a heap.
        lock.unlock();
        const auto selected=fresh_native_table(common,handles.data());
        lock.lock();
        const auto gpu=native_gpu_descriptor_locked(selected);
        if(!gpu || selected==native || h.pending_tables.contains(gpu)){binding.reader.reset();shadow_diag(sd_cu_fresh_rejected);}
        else {binding.selected_table=selected;selected_gpu=gpu;}
    }
    // Unmatched native-only tables can be forgotten. A replaced table is pinned
    // until its exact root-table binding has provided a fenced GPU reader.
    for(auto it=h.pending_tables.begin();it!=h.pending_tables.end();)
        if(!it->second.reader && it->second.current.render_id+2<binding.current.render_id)it=h.pending_tables.erase(it);else ++it;
    if(h.pending_tables.size()>=64 || h.pending_tables.contains(selected_gpu)){shadow_diag(sd_cu_pending_full);return;}
    h.pending_tables.emplace(selected_gpu,binding);
    history_pending_tables.store(true,std::memory_order_release);
    if(binding.reader) {
        h.restores[common]={native,binding.selected_table};
        if(write_native_table(common,native,binding.selected_table)) {
            ++h.selected;shadow_diag(sd_selected);
            if(h.selected==1 && temporal_log)temporal_log("Native shadow per-eye history SELECTED: fresh t2 depth + t6 shadow table, same-eye N-2, native blend retained");
        } else {h.restores.erase(common);h.pending_tables.erase(selected_gpu);shadow_diag(sd_cu_write_failed);}
    }
}
__declspec(guard(nocf)) void __fastcall history_common(void* self) {
    const auto common=reinterpret_cast<UINT64>(self);
    try {std::lock_guard lock{state.mutex};history_restore_common_locked(common);}catch(...){}
    common_original(self); // Exactly one original call, even when disabled.
    try {history_common_updated(common);}catch(...){}
}
std::shared_ptr<HistoryBatch> history_batch_locked(ID3D12GraphicsCommandList* list) {
    auto& h=history_state();const auto it=h.batches.find(list);if(it!=h.batches.end())return it->second;
    if(h.batches.size()+h.retiring.size()>=64 || !state.device)return {};
    auto batch=std::make_shared<HistoryBatch>();
    if(FAILED(state.device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&batch->fence))))return {};
    h.batches.emplace(list,batch);history_set_work_locked(list,4U);return batch;
}
void history_bind(ID3D12GraphicsCommandList* list,bool graphics,UINT root_index,D3D12_GPU_DESCRIPTOR_HANDLE table) {
    if(copying || !history_installed.load() || !history_pending_tables.load(std::memory_order_acquire))return;
    std::lock_guard lock{state.mutex};auto& h=history_state();history_retire_locked();
    const auto it=h.pending_tables.find(table.ptr);if(it==h.pending_tables.end())return;
    auto batch=history_batch_locked(list);if(!batch)return;
    // The unique fresh table carries the callback's camera identity even when
    // a deferred worker records it. No worker inherits a thread's latest eye.
    auto binding=it->second;binding.graphics=graphics;binding.root_index=root_index;binding.bound_gpu=table.ptr;
    if(binding.reader)batch->readers.push_back(binding.reader);
    batch->bindings.push_back(binding);h.pending_tables.erase(it);++h.bound;shadow_diag(sd_bound);
    history_pending_tables.store(!h.pending_tables.empty(),std::memory_order_release);
    history_set_work_locked(list,1U | (batch->after_draw.empty()?0U:2U));
}
bool history_outputs_locked(List& local,const HistoryBinding& binding,HistoryBinding& output) {
    if(!local.heap || !live(local.heap_life))return false;
    const auto& bindings=binding.graphics?local.graphics:local.compute;
    if(binding.root_index>=bindings.tables.size() || bindings.tables[binding.root_index].ptr!=binding.bound_gpu)return false;
    const auto root=state.roots.find(bindings.root);if(root==state.roots.end() || !live(root->second.life))return false;
    const auto gpu=local.heap->GetGPUDescriptorHandleForHeapStart().ptr;
    const auto cpu=local.heap->GetCPUDescriptorHandleForHeapStart().ptr;
    const UINT64 bytes=UINT64(local.heap->GetDesc().NumDescriptors)*32U;
    std::array<View,2> views{};std::array<bool,2> found{},ambiguous{};bool constants_match{};
    const auto choose=[&](const View& view,UINT index) {
        if(!view.supported || !live(view.life) || view.format!=binding.inputs[index].format)return;
        const auto resource=state.resources.find(view.resource);
        if(resource==state.resources.end() || resource->second.life!=view.life ||
           !same_base_level_layout(resource->second.desc,binding.inputs[index].desc))return;
        if(!found[index]){views[index]=view;found[index]=true;}
        else if(views[index].resource!=view.resource)ambiguous[index]=true;
    };
    for(UINT p=0;p<root->second.parameters.size();++p) {
        const auto& param=root->second.parameters[p];
        if(param.type==D3D12_ROOT_PARAMETER_TYPE_CBV && param.reg==2 && !param.space && bindings.cbvs[p]==binding.shadow_gpu)
            constants_match=true;
        if(param.type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)continue;
        const auto start=bindings.tables[p].ptr;if(start<gpu || start-gpu>=bytes || (start-gpu)%32)continue;
        for(const auto& range:param.ranges) {
            if(range.RegisterSpace || !range.NumDescriptors)continue;
            if(range.RangeType==D3D12_DESCRIPTOR_RANGE_TYPE_CBV && range.BaseShaderRegister<=2 &&
               UINT64(range.BaseShaderRegister)+range.NumDescriptors>2) {
                const UINT64 offset=start-gpu+(UINT64(range.OffsetInDescriptorsFromTableStart)+2-range.BaseShaderRegister)*32;
                if(offset<bytes) {
                    const auto view=view_at_locked(cpu+static_cast<SIZE_T>(offset));
                    if(view && view->kind==Kind::cbv && view->address==binding.shadow_gpu)
                        constants_match=true;
                }
            }
            if(range.RangeType!=D3D12_DESCRIPTOR_RANGE_TYPE_UAV)continue;
            for(UINT reg=0;reg<2;++reg)if(reg>=range.BaseShaderRegister && UINT64(reg)<UINT64(range.BaseShaderRegister)+range.NumDescriptors) {
                const UINT64 offset=start-gpu+(UINT64(range.OffsetInDescriptorsFromTableStart)+reg-range.BaseShaderRegister)*32;
                if(offset<bytes) {
                    const auto view=view_at_locked(cpu+static_cast<SIZE_T>(offset));
                    if(view && view->kind==Kind::uav)choose(*view,reg==1?0U:1U);
                }
            }
        }
    }
    if(!constants_match)return false;
    // The inspected pixel variant writes only SV_Target0. Its depth history
    // is produced elsewhere by FH6; it is not a second render target here.
    if(binding.graphics)for(UINT i=0;i<local.rtv_count;++i) {
        const auto view=view_at_locked(local.rtvs[i].ptr);if(!view || view->kind!=Kind::rtv)continue;
        for(UINT target=0;target<2;++target)choose(*view,target);
    }
    if(!found[1] || ambiguous[1] || (!binding.graphics && (!found[0] || ambiguous[0] || views[0].resource==views[1].resource)))return false;
    output=binding;
    output.pixel_output=binding.graphics;
    for(UINT i=0;i<2;++i) {
        if(binding.graphics && i==0)continue;
        output.inputs[i].resource=views[i].resource;output.inputs[i].format=views[i].format;
        output.inputs[i].desc=state.resources.at(views[i].resource).desc;
    }
    return true;
}
void history_copy_locked(ID3D12GraphicsCommandList*,List*,HistoryBatch&,std::vector<HistoryBinding>&,bool);
void history_before(ID3D12GraphicsCommandList* list,int compute) {
    if(copying || !history_installed.load() || !history_has_work(list,1U) || list->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT)return;
    std::lock_guard lock{state.mutex};auto& h=history_state();const auto it=h.batches.find(list);
    auto* local=list_locked(list);if(it==h.batches.end() || !local)return;
    const auto pipeline=state.pipelines.find(local->pipeline);
    if(observer_level() && (pipeline==state.pipelines.end() || !live(pipeline->second.life)))return;
    auto& batch=*it->second;
    std::vector<HistoryBinding> incoming;
    for(auto binding=batch.bindings.begin();binding!=batch.bindings.end();) {
        if(compute>=0 && binding->graphics==(compute!=0)){++binding;continue;}
        HistoryBinding output;
        if(!history_outputs_locked(*local,*binding,output)){++h.state_missing;shadow_diag(sd_outputs_missing);++binding;continue;}
        if(output.pixel_output) {
            // The incoming pair is still FH6's original pair even if the GPU
            // table was replaced with our N-2 selection. Verify t6 against an
            // actually submitted shadow target before assigning its producer.
            const auto previous=h.productions.find(binding->inputs[1].resource.Get());
            if(previous!=h.productions.end()) {
                const auto& p=previous->second;
                if(p->submitted && live(p->life) && p->generation==binding->generation &&
                   p->presentation==binding->presentation && p->producer.render_id+1==binding->current.render_id &&
                   p->producer.token.index+1U==binding->current.token.index) {
                    auto source=*binding;source.producer=p->producer;source.reader.reset();source.pixel_output=false;
                    incoming.push_back(std::move(source));batch.predecessors.push_back(p);
                }
            }
        }
        batch.after_draw.push_back(std::move(output));binding=batch.bindings.erase(binding);
    }
    if(!incoming.empty())history_copy_locked(list,local,batch,incoming,true);
    history_set_work_locked(list,(batch.bindings.empty()?0U:1U)|(batch.after_draw.empty()?0U:2U));
}
std::shared_ptr<HistoryPair> history_allocate_locked(const HistoryBinding& binding) {
    auto& h=history_state();history_retire_locked();UINT64 retained{};for(const auto& p:h.pairs)retained+=p->bytes;
    for(const auto& cached:h.pairs)if(cached->family==binding.family && cached.use_count()==1 && cached->submitted &&
        cached->ready->GetCompletedValue()==1 && h.latest.render_id>cached->producer.render_id+2 &&
        same_base_level_layout(cached->images[0]->GetDesc(),binding.inputs[0].desc) &&
        same_base_level_layout(cached->images[1]->GetDesc(),binding.inputs[1].desc) &&
        (binding.family!=3 || cached->images[1]->GetDesc().MipLevels==binding.inputs[1].desc.MipLevels)) {
        cached->producer=binding.producer;cached->generation=binding.generation;cached->presentation=binding.presentation;
        cached->submitted=false;cached->ready.Reset();return cached;
    }
    std::erase_if(h.pairs,[&](const auto& cached) {
        const bool removable=cached.use_count()==1 && cached->submitted && cached->ready->GetCompletedValue()==1 &&
            h.latest.render_id>cached->producer.render_id+2;
        if(removable)retained-=cached->bytes;
        return removable;
    });
    if(h.pairs.size()>=history_pair_limit){++h.budget_rejected;shadow_diag(sd_budget);return {};}
    std::array<D3D12_RESOURCE_DESC,2> descs{};UINT64 bytes{};
    for(UINT i=0;i<2;++i) {
        descs[i]=binding.inputs[i].desc;
        if(binding.family!=3 || i==0)descs[i].MipLevels=1;
        descs[i].Flags=D3D12_RESOURCE_FLAG_NONE;descs[i].Layout=D3D12_TEXTURE_LAYOUT_UNKNOWN;
        const auto allocation=state.device->GetResourceAllocationInfo(0,1,&descs[i]);
        if(allocation.SizeInBytes==UINT64_MAX || allocation.SizeInBytes>history_budget || bytes>history_budget-allocation.SizeInBytes)return {};
        bytes+=allocation.SizeInBytes;
    }
    if(retained>history_budget-bytes){++h.budget_rejected;shadow_diag(sd_budget);return {};}
    auto pair=std::make_shared<HistoryPair>();pair->producer=binding.producer;pair->generation=binding.generation;
    pair->presentation=binding.presentation;pair->bytes=bytes;pair->family=binding.family;
    D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
    for(UINT i=0;i<2;++i) {
        if(FAILED(state.device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&descs[i],D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr,IID_PPV_ARGS(&pair->images[i]))))return {};
        pair->descriptors[i]=native_descriptor_allocate();D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
        if(!pair->descriptors[i] || (pair->descriptors[i]&7U)!=1 || !native_cpu_descriptor(pair->descriptors[i],cpu))return {};
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Format=binding.inputs[i].format;srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;srv.Texture2D.MipLevels=descs[i].MipLevels;
        state.device->CreateShaderResourceView(pair->images[i].Get(),&srv,cpu);
    }
    return pair;
}
void history_copy_locked(ID3D12GraphicsCommandList* list,List* local,HistoryBatch& batch,std::vector<HistoryBinding>& work,bool inputs) {
    auto& h=history_state();
    if(temporal_perf_mode()>=9) {
        temporal_perf.history_copy_jobs.fetch_add(work.size(),std::memory_order_relaxed);
        if(temporal_perf_mode()==11) {
            // Skip snapshot allocations, transitions, barriers, and copies;
            // don't enqueue invalid writers or expose uninitialized history.
            temporal_perf.history_copy_skipped.fetch_add(work.size(),std::memory_order_relaxed);
            work.clear();
            return;
        }
    }
    for(auto it=work.begin();it!=work.end();) {
        const auto& binding=*it;std::array<ColourMipStates,2> sources{};bool valid=true;
        const std::array<UINT,2> mip_counts{1U,binding.family==3?UINT(binding.inputs[1].desc.MipLevels):1U};
        if(binding.pixel_output) {
            const auto resource=state.resources.find(binding.inputs[1].resource.Get());
            if(resource!=state.resources.end() && live(resource->second.life) &&
               (h.productions.size()<16 || h.productions.contains(resource->first))) {
                auto production=std::make_shared<HistoryProduction>();production->producer=binding.current;
                production->generation=binding.generation;production->presentation=binding.presentation;
                production->shadow=binding.inputs[1].resource;production->life=resource->second.life;production->ready=batch.fence;
                auto* target=production->shadow.Get();batch.productions.push_back(production);
                h.productions[target]=std::move(production);
            }
            it=work.erase(it);continue;
        }
        bool needs_enhanced{};
        for(UINT i=0;i<2 && valid;++i) {
            const auto pointer=binding.inputs[i].resource.Get();const auto resource=state.resources.find(pointer);
            if(resource==state.resources.end() || mip_counts[i]>16){valid=false;break;}
            for(UINT mip=0;mip<mip_counts[i];++mip) {
                auto& source=sources[i][mip];
                if(mip_counts[i]>1) {
                    const auto submitted=state.submitted_colour_mips.find(pointer);
                    if(submitted!=state.submitted_colour_mips.end())source=submitted->second[mip];
                    const auto observed=local->colour_mips.find(pointer);
                    if(observed!=local->colour_mips.end() && observed->second[mip].life)source=observed->second[mip];
                } else {
                    const auto observed=local->states.find(pointer);
                    if(observed!=local->states.end())source=observed->second;
                    else if(inputs || (binding.depth_is_read && i==0)) {
                        const auto submitted=state.submitted_states.find(pointer);
                        if(submitted!=state.submitted_states.end())source=submitted->second;
                    }
                }
                if(!source.known || !live(source.life) || source.life!=resource->second.life){valid=false;break;}
                const bool read_source=inputs || (binding.depth_is_read && i==0);
                const auto allowed=read_source?D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE:
                    (D3D12_RESOURCE_STATE_UNORDERED_ACCESS|D3D12_RESOURCE_STATE_RENDER_TARGET);
                if(!source.enhanced && !(source.state&allowed)){valid=false;break;}
                if(read_source && source.enhanced && !(source.access&D3D12_BARRIER_ACCESS_SHADER_RESOURCE)){valid=false;break;}
                if(!read_source && source.enhanced && source.layout!=D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS &&
                   source.layout!=D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS &&
                   source.layout!=D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS &&
                   source.layout!=D3D12_BARRIER_LAYOUT_RENDER_TARGET){valid=false;break;}
                needs_enhanced|=source.enhanced;
            }
        }
        if(!valid){++h.state_missing;shadow_diag(sd_outputs_missing);it=work.erase(it);continue;}
        ComPtr<ID3D12GraphicsCommandList7> enhanced;
        if(needs_enhanced && FAILED(list->QueryInterface(IID_PPV_ARGS(&enhanced)))){it=work.erase(it);continue;}
        copying=true;struct EndCopy {~EndCopy(){copying=false;}} end_copy;
        auto pair=history_allocate_locked(binding);if(!pair){it=work.erase(it);continue;}
        // Compute outputs are copied after dispatch. The pixel path retains
        // the verified producer's original native pair before its next use.
        for(UINT i=0;i<2;++i) {
            auto* source=binding.inputs[i].resource.Get();auto* destination=pair->images[i].Get();
            D3D12_RESOURCE_BARRIER transition{};transition.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            if(pair->shader_read) {
                transition.Transition={destination,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_DEST};
                list->ResourceBarrier(1,&transition);
            }
            for(UINT mip=0;mip<mip_counts[i];++mip) {
                const auto& observed=sources[i][mip];
                transition.Transition={source,mip,observed.state,D3D12_RESOURCE_STATE_COPY_SOURCE};
                D3D12_TEXTURE_BARRIER texture{};D3D12_BARRIER_GROUP group{};
                if(observed.enhanced) {
                    texture.SyncBefore=observed.sync;texture.SyncAfter=D3D12_BARRIER_SYNC_COPY;
                    texture.AccessBefore=observed.access;texture.AccessAfter=D3D12_BARRIER_ACCESS_COPY_SOURCE;
                    texture.LayoutBefore=observed.layout;texture.LayoutAfter=D3D12_BARRIER_LAYOUT_COPY_SOURCE;
                    texture.pResource=source;texture.Subresources.IndexOrFirstMipLevel=mip;
                    group.Type=D3D12_BARRIER_TYPE_TEXTURE;group.NumBarriers=1;group.pTextureBarriers=&texture;
                    enhanced->Barrier(1,&group);
                } else list->ResourceBarrier(1,&transition);
                D3D12_TEXTURE_COPY_LOCATION src{},dst{};
                src.pResource=source;src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;src.SubresourceIndex=mip;
                dst.pResource=destination;dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;dst.SubresourceIndex=mip;
                list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
                if(observed.enhanced) {
                    std::swap(texture.SyncBefore,texture.SyncAfter);std::swap(texture.AccessBefore,texture.AccessAfter);
                    std::swap(texture.LayoutBefore,texture.LayoutAfter);enhanced->Barrier(1,&group);
                } else {std::swap(transition.Transition.StateBefore,transition.Transition.StateAfter);list->ResourceBarrier(1,&transition);}
            }
            transition.Transition={destination,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE};
            list->ResourceBarrier(1,&transition);
        }
        pair->shader_read=true;pair->ready=batch.fence;batch.writers.push_back(pair);
        if(std::find(h.pairs.begin(),h.pairs.end(),pair)==h.pairs.end())h.pairs.push_back(pair);
        ++h.copies;shadow_diag(sd_copied);
        for(const auto& input:binding.inputs)batch.sources.push_back(input.resource);
        // Retain native sources through the copy's actual queue completion.
        // Remove only from the work list; the batch's retained input list stays.
        it=work.erase(it);
    }
}
void history_after(ID3D12GraphicsCommandList* list) {
    if(copying || !history_installed.load() || !history_has_work(list,2U) || list->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT)return;
    std::lock_guard lock{state.mutex};auto& h=history_state();const auto batch_it=h.batches.find(list);
    auto* local=list_locked(list);if(batch_it==h.batches.end() || !local)return;
    auto& batch=*batch_it->second;
    history_copy_locked(list,local,batch,batch.after_draw,false);
    history_set_work_locked(list,(batch.bindings.empty()?0U:1U)|(batch.after_draw.empty()?0U:2U));
    history_report_locked();
}
void history_reset(ID3D12GraphicsCommandList* list) {
    std::lock_guard lock{state.mutex};auto& h=history_state();const auto it=h.batches.find(list);
    history_set_work_locked(list,0,false);
    if(it==h.batches.end())return;
    // Reset discards an unsubmitted recording; none of its private copies can
    // be selected because submitted remains false.
    for(const auto& pair:it->second->writers)std::erase(h.pairs,pair);
    for(const auto& production:it->second->productions) {
        const auto found=h.productions.find(production->shadow.Get());
        if(found!=h.productions.end() && found->second==production)h.productions.erase(found);
    }
    h.batches.erase(it);history_retire_locked();
}

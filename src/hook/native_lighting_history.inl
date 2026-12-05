// Contracts verified against FH6 frame 10196: AO EID 41178, bounce EID
// 41184 and colour reprojection 41124 use a 27-descriptor compute table.
// Colour producer 42814 uses its separately validated 18-descriptor layout.
// Included after native_shadow_history.inl; shares its queue retirement and
// texture pool. No CPU waits and no modification of native temporal weights.
struct LightingContract {
    UINT family, previous, output;
    DXGI_FORMAT format;
    const char* shader;
};
constexpr std::array<LightingContract,3> lighting_contracts{{
    {1,5,0,DXGI_FORMAT_R8_UNORM,"IndirectLight_ScreenSpaceBilateralBlurV_Occlusion_Temporal_"},
    {2,10,1,DXGI_FORMAT_R11G11B10_FLOAT,"IndirectLight_ScreenSpaceBilateralBlurV_Bounce_Temporal_"},
    {3,3,0,DXGI_FORMAT_R11G11B10_FLOAT,"IndirectLight_ScreenSpaceColour_Reproject"}
}};
struct LightingRestore {
    ComPtr<ID3D12DescriptorHeap> native_heap,sampler;
    BindingState graphics,compute;
};
std::map<ID3D12GraphicsCommandList*,LightingRestore> lighting_restores;
thread_local ID3D12GraphicsCommandList* lighting_switched_list{};
std::map<ID3D12Resource*,HistoryBinding> lighting_colour_pending;
std::vector<std::shared_ptr<LightingTable>> lighting_table_pool;
std::array<UINT64,4> lighting_selected{},lighting_recorded{},lighting_rejected{};
// XRFB_LIGHTING_HEAP_AB_V1. All counters update under state.mutex.
std::array<UINT64,4> lighting_heap_ab_count_7{},lighting_heap_ab_count_8{};
void lighting_heap_ab_report(UINT family, UINT mode) {
    auto& counter=(mode==7?lighting_heap_ab_count_7:lighting_heap_ab_count_8)[family];
    ++counter;
    // A successful hit proves this command list would have rebound a temporal
    // descriptor table. Log first hit and every 1024th thereafter.
    if(temporal_log && (counter==1 || (counter % 1024)==0)) {
        char msg[230]{};
        std::snprintf(msg,sizeof(msg),
            "XRFB_LIGHTING_AB mode=%u family=%u matchedNminus2=%llu nativeShaderTable=unchanged producerCopies=enabled",
            mode,family,static_cast<unsigned long long>(counter));
        temporal_log(msg);
    }
}

void lighting_report_locked() {
    if(!temporal_log)return;char line[300]{};
    std::snprintf(line,sizeof(line),"Native per-eye lighting selected/recorded/rejected AO=%llu/%llu/%llu bounce=%llu/%llu/%llu sceneColour=%llu/%llu/%llu",
        lighting_selected[1],lighting_recorded[1],lighting_rejected[1],
        lighting_selected[2],lighting_recorded[2],lighting_rejected[2],
        lighting_selected[3],lighting_recorded[3],lighting_rejected[3]);temporal_log(line);
}

bool lighting_layout(const Root& root) {
    if(root.parameters.size()!=2)return false;
    const auto& p=root.parameters[0];const auto& sampler=root.parameters[1];
    if(p.type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || p.ranges.size()!=3 ||
       sampler.type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || sampler.ranges.size()!=1)return false;
    constexpr std::array<D3D12_DESCRIPTOR_RANGE_TYPE,3> kinds{
        D3D12_DESCRIPTOR_RANGE_TYPE_CBV,D3D12_DESCRIPTOR_RANGE_TYPE_SRV,D3D12_DESCRIPTOR_RANGE_TYPE_UAV};
    constexpr std::array<UINT,3> counts{3,18,6},offsets{0,3,21};
    for(UINT i=0;i<3;++i) {
        const auto& r=p.ranges[i];
        if(r.RangeType!=kinds[i] || r.RegisterSpace || r.BaseShaderRegister ||
           r.NumDescriptors!=counts[i] || r.OffsetInDescriptorsFromTableStart!=offsets[i])return false;
    }
    const auto& r=sampler.ranges[0];
    return r.RangeType==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER && !r.RegisterSpace &&
        !r.BaseShaderRegister && r.NumDescriptors==4 && !r.OffsetInDescriptorsFromTableStart;
}

bool lighting_input(SIZE_T table,UINT index,Kind kind,DXGI_FORMAT format,HistoryInput& input) {
    const auto step=state.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto v=view_at_locked(table+SIZE_T(index)*step);
    if(!v || !v->supported || v->kind!=kind ||
       v->format!=format || !live(v->life))return false;
    const auto r=state.resources.find(v->resource);
    if(r==state.resources.end() || r->second.life!=v->life)return false;
    const auto& d=r->second.desc;
    if(d.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || !d.MipLevels ||
       d.DepthOrArraySize!=1 || d.SampleDesc.Count!=1 || (d.Flags&D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))return false;
    input.resource=v->resource;input.desc=d;input.format=format;return true;
}

std::shared_ptr<LightingTable> lighting_table() {
    // A batch holds the table until its submission fence completes. Reuse only
    // after every recorded/submitted reader has released that lease.
    for(const auto& item:lighting_table_pool)if(item.use_count()==1)return item;
    if(lighting_table_pool.size()>=32)return {};
    auto item=std::make_shared<LightingTable>();
    D3D12_DESCRIPTOR_HEAP_DESC desc{};desc.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    desc.NumDescriptors=27;desc.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if(FAILED(create_heap_original(state.device.Get(),&desc,IID_PPV_ARGS(&item->heap))))return {};
    lighting_table_pool.push_back(item);return item;
}

void lighting_colour_producer(ID3D12GraphicsCommandList* list,List& local,
    const fh6::view_history::GuideOwnership& guide) {
    // EID 42814 produces the previous-scene-colour chain, later mipmapped on
    // the same submitted command list. Its destination must be the exact t3
    // requested by this qualified main presentation's colour-reproject pass.
    const auto root=state.roots.find(local.compute.root);
    if(root==state.roots.end() || !live(root->second.life) || root->second.parameters.size()!=1)return;
    const auto& p=root->second.parameters[0];
    if(p.type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || p.ranges.size()!=3)return;
    constexpr std::array<UINT,3> counts{2,13,3},offsets{0,2,15};
    constexpr std::array<D3D12_DESCRIPTOR_RANGE_TYPE,3> kinds{
        D3D12_DESCRIPTOR_RANGE_TYPE_CBV,D3D12_DESCRIPTOR_RANGE_TYPE_SRV,D3D12_DESCRIPTOR_RANGE_TYPE_UAV};
    for(UINT i=0;i<3;++i)if(p.ranges[i].RangeType!=kinds[i] || p.ranges[i].RegisterSpace ||
        p.ranges[i].BaseShaderRegister || p.ranges[i].NumDescriptors!=counts[i] ||
        p.ranges[i].OffsetInDescriptorsFromTableStart!=offsets[i])return;
    const auto gpu=local.compute.tables[0].ptr;auto heap=state.shader_visible_heaps.upper_bound(gpu);
    if(heap==state.shader_visible_heaps.begin())return;--heap;
    const auto step=state.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if(!live(heap->second.life) || gpu>=heap->second.end || (gpu-heap->first)%step || 18ULL*step>heap->second.end-gpu)return;
    const auto cpu=heap->second.heap->GetCPUDescriptorHandleForHeapStart().ptr+SIZE_T(gpu-heap->first);
    for(UINT u=0;u<3;++u) {
        HistoryInput input;if(!lighting_input(cpu,15+u,Kind::uav,DXGI_FORMAT_R11G11B10_FLOAT,input))continue;
        const auto pending=lighting_colour_pending.find(input.resource.Get());if(pending==lighting_colour_pending.end())continue;
        auto output=pending->second;
        if(output.current.render_id!=guide.camera.render_id || output.current.eye!=guide.camera.eye ||
           output.current.token.index!=guide.camera.token.index || output.current.token.pointer!=guide.camera.token.pointer ||
           output.generation!=guide.generation)continue;
        auto batch=history_batch_locked(list);if(!batch)return;
        output.inputs[1]=std::move(input);output.pixel_output=true;
        batch->after_draw.push_back(std::move(output));
        history_set_work_locked(list,(batch->bindings.empty()?0U:1U)|2U);
        lighting_colour_pending.erase(pending);
    }
}

void lighting_before(ID3D12GraphicsCommandList* list,bool compute) {
    if(copying || !compute || !history_installed.load() || !native_ready.load(std::memory_order_acquire))return;
    auto* local=list_fast(list);
    // Almost all dispatches can return without consulting shared history,
    // reading the control block, or taking the global descriptor mutex.
    if(!local || !local->temporal_candidate || !dlss::native_shadow_same_eye_history() ||
       list->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT)return;
    std::unique_lock lock{state.mutex};
    if(lighting_restores.contains(list))return;
    const auto pipeline=state.pipelines.find(local->pipeline);
    if(pipeline==state.pipelines.end() || !live(pipeline->second.life) || !pipeline->second.compute)return;
    const LightingContract* contract{};
    for(const auto& c:lighting_contracts)if(pipeline->second.shader.name==c.shader){contract=&c;break;}
    const bool producer=pipeline->second.shader.name=="Bloom_DownsamplePlusWorldDownsampleOptimised";
    if(!contract && !producer)return;
    if(!producer && (!owner.found || !owner_presentation))return;
    lock.unlock();
    const auto guide=producer?fh6::view_history::upload_history():fh6::view_history::presentation_history(owner_presentation);
    if(!guide.camera.found || guide.reset || guide.interval!=fh6::view_history::MotionInterval::same_eye)return;
    if(!producer && (guide.camera.render_id!=owner.render_id || guide.camera.eye!=owner.eye ||
       guide.camera.token.index!=owner.token.index || guide.camera.token.pointer!=owner.token.pointer))return;
    lock.lock();
    if(producer){lighting_colour_producer(list,*local,guide);return;}
    const auto reject=[&]{++lighting_rejected[contract->family];};
    const auto root=state.roots.find(local->compute.root);
    if(root==state.roots.end() || !live(root->second.life) || !lighting_layout(root->second)) {reject();return;}
    const auto gpu=local->compute.tables[0].ptr;
    auto heap=state.shader_visible_heaps.upper_bound(gpu);
    if(heap==state.shader_visible_heaps.begin()){reject();return;}--heap;
    const auto step=state.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if(!live(heap->second.life) || !heap->second.mirror || gpu<heap->first ||
       gpu>=heap->second.end || (gpu-heap->first)%step || 27ULL*step>heap->second.end-gpu){reject();return;}
    const SIZE_T cpu=heap->second.heap->GetCPUDescriptorHandleForHeapStart().ptr+SIZE_T(gpu-heap->first);
    HistoryBinding output;output.current=output.producer=owner;output.generation=guide.generation;
    output.presentation=owner_presentation;output.family=contract->family;output.depth_is_read=true;
    std::array<HistoryInput,2> previous;
    if(!lighting_input(cpu,3,Kind::srv,DXGI_FORMAT_R32_FLOAT,output.inputs[0]) ||
       !(contract->family==3?lighting_input(cpu,3+contract->previous,Kind::srv,contract->format,output.inputs[1]):
           lighting_input(cpu,21+contract->output,Kind::uav,contract->format,output.inputs[1])) ||
       !lighting_input(cpu,3+7,Kind::srv,DXGI_FORMAT_R32_FLOAT,previous[0]) ||
       !lighting_input(cpu,3+contract->previous,Kind::srv,contract->format,previous[1]) ||
       !same_base_level_layout(output.inputs[0].desc,previous[0].desc) ||
       !same_base_level_layout(output.inputs[1].desc,previous[1].desc)){reject();return;}
    auto& h=history_state();h.latest=owner;history_retire_locked();
    for(const auto& pair:h.pairs)if(pair->family==contract->family && pair->producer.render_id==owner.render_id &&
        pair->generation==guide.generation && pair->presentation==owner_presentation)return;
    auto batch=history_batch_locked(list);if(!batch){reject();return;}
    // Always retain the native current result with its current depth. The AO
    // and bounce shaders each have one output; depth is t0, not another UAV.
    if(contract->family==3) {
        // Retain the complete incoming mip chain only after observing its actual
        // preceding-frame post-processing producer. The reprojected output is
        // a different texture and cannot stand in for this history.
        std::erase_if(lighting_colour_pending,[&](const auto& item){return item.second.current.render_id<owner.render_id;});
        if(lighting_colour_pending.size()<16)lighting_colour_pending[previous[1].resource.Get()]=output;
        const auto production=h.productions.find(previous[1].resource.Get());
        if(production!=h.productions.end()) {
            const auto& p=production->second;
            if(p->submitted && live(p->life) && p->generation==guide.generation && p->presentation==owner_presentation &&
               p->producer.render_id+1==owner.render_id && p->producer.token.index+1U==owner.token.index) {
                auto incoming=output;incoming.inputs=previous;incoming.producer=p->producer;
                batch->predecessors.push_back(p);
                std::vector<HistoryBinding> work{std::move(incoming)};
                history_copy_locked(list,local,*batch,work,true);
                ++lighting_recorded[contract->family];
            }
        }
    } else {
        batch->after_draw.push_back(output);++lighting_recorded[contract->family];
        history_set_work_locked(list,(batch->bindings.empty()?0U:1U)|2U);
    }
    std::shared_ptr<HistoryPair> reader;
    for(const auto& pair:h.pairs)if(pair->family==contract->family && pair->submitted &&
        pair->generation==guide.generation && pair->presentation==owner_presentation &&
        pair->producer.eye==owner.eye && pair->producer.render_id+2==owner.render_id &&
        pair->producer.token.index+2U==owner.token.index &&
        same_base_level_layout(pair->images[0]->GetDesc(),previous[0].desc) &&
        same_base_level_layout(pair->images[1]->GetDesc(),previous[1].desc) &&
        (contract->family!=3 || pair->images[1]->GetDesc().MipLevels==previous[1].desc.MipLevels)){reader=pair;break;}
    if(!reader)return; // Warm-up/reset: never use an unmatched eye or stale size.
    // Mode 8: preserve native AO/bounce/colour producer history capture and
    // copy work above, but do not allocate a replacement descriptor table or
    // add a history-reader fence dependency. FH6 samples its ORIGINAL native
    // history, so temporal correction is intentionally NOT active in this test.
    if(temporal_perf_mode()==8) {
        lighting_heap_ab_report(contract->family,8);
        return;
    }
    // Modes 9/12 disable mirror contents; do not install invalid replacement
    // shader descriptors. Mode 10/11 keep normal selection logic, with their
    // respective state-propagation or producer-copy paths disabled.
    if(temporal_perf_mode()==9 || temporal_perf_mode()==12) return;
    const auto sampler_gpu=local->compute.tables[1].ptr;
    auto sampler=state.sampler_heaps.upper_bound(sampler_gpu);
    if(sampler==state.sampler_heaps.begin()){reject();return;}--sampler;
    const auto sampler_step=state.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    if(!live(sampler->second.life) || sampler_gpu>=sampler->second.end ||
       (sampler_gpu-sampler->first)%sampler_step || 4ULL*sampler_step>sampler->second.end-sampler_gpu){reject();return;}
    auto table=lighting_table();if(!table){reject();return;}
    const auto destination=table->heap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_CPU_DESCRIPTOR_HANDLE source{heap->second.mirror->GetCPUDescriptorHandleForHeapStart().ptr+SIZE_T(gpu-heap->first)};
    simple_original(state.device.Get(),27,destination,source,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for(UINT i=0;i<2;++i) {
        D3D12_CPU_DESCRIPTOR_HANDLE source_view{};
        if(!native_cpu_descriptor(reader->descriptors[i],source_view)){reject();return;}
        const UINT offset=3+(i?contract->previous:7U);
        simple_original(state.device.Get(),1,{destination.ptr+SIZE_T(offset)*step},source_view,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    LightingRestore restore;restore.native_heap=heap->second.heap;restore.sampler=sampler->second.heap;
    restore.graphics=local->graphics;restore.compute=local->compute;
    // Complete all allocations/leases before changing the command list.
    batch->readers.push_back(reader);batch->lighting_tables.push_back(table);
    batch->descriptor_heaps.push_back(restore.native_heap);batch->descriptor_heaps.push_back(restore.sampler);
    // Mode 7: keep ALL table construction, mirror descriptor copies and reader
    // GPU fence waits. Only suppress the SetDescriptorHeaps/SetRootDescriptorTable
    // and its compensating restore after the dispatch. This isolates the cost
    // of GPU-visible heap switches and their command-list state restoration.
    // Temporal correction is intentionally disabled: FH6 reads native history.
    if(temporal_perf_mode()==7) {
        lighting_heap_ab_report(contract->family,7);
        return;
    }
    lighting_restores.emplace(list,std::move(restore));
    lighting_switched_list=list;
    copying=true;
    ID3D12DescriptorHeap* heaps[]{table->heap.Get(),sampler->second.heap};
    list->SetDescriptorHeaps(2,heaps);
    list->SetComputeRootDescriptorTable(0,table->heap->GetGPUDescriptorHandleForHeapStart());
    list->SetComputeRootDescriptorTable(1,{sampler_gpu});
    copying=false;
    if(++lighting_selected[contract->family]==1 && temporal_log) {
        char line[220]{};std::snprintf(line,sizeof(line),"Native per-eye lighting SELECTED family=%u previousDepth=t7 previousImage=t%u same-eye=N-2 mips=%u native blend retained",
            contract->family,contract->previous,reader->images[1]->GetDesc().MipLevels);temporal_log(line);
    }
}

void lighting_after(ID3D12GraphicsCommandList* list) {
    if(copying || lighting_switched_list!=list)return;
    lighting_switched_list=nullptr;
    std::lock_guard lock{state.mutex};const auto found=lighting_restores.find(list);
    if(found==lighting_restores.end())return;
    const auto& restore=found->second;
    copying=true;
    ID3D12DescriptorHeap* heaps[]{restore.native_heap.Get(),restore.sampler.Get()};
    list->SetDescriptorHeaps(2,heaps);
    // Heap switches invalidate both graphics and compute descriptor tables.
    // Restore every recorded table, including native global/bindless tables.
    const auto valid_table=[&](D3D12_GPU_DESCRIPTOR_HANDLE table) {
        if(!table.ptr)return false;
        for(auto* heap:heaps) {
            const auto start=heap->GetGPUDescriptorHandleForHeapStart().ptr;
            const auto desc=heap->GetDesc();
            const auto step=state.device->GetDescriptorHandleIncrementSize(desc.Type);
            if(table.ptr>=start && table.ptr-start<UINT64(desc.NumDescriptors)*step && (table.ptr-start)%step==0)return true;
        }
        return false;
    };
    for(UINT i=0;i<32;++i) {
        if(valid_table(restore.graphics.tables[i]))list->SetGraphicsRootDescriptorTable(i,restore.graphics.tables[i]);
        if(valid_table(restore.compute.tables[i]))list->SetComputeRootDescriptorTable(i,restore.compute.tables[i]);
    }
    copying=false;lighting_restores.erase(found);
}

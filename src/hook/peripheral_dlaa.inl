// Included inside dlss_nr_interop.cpp's private namespace.
// Stereo consumes the center's corrected same-eye temporal contract.
DXGI_FORMAT dlss_depth_srv_format(DXGI_FORMAT f) noexcept {
    switch(f) {
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    default: return f;
    }
}
bool initialize_peripheral_dlaa(ID3D12GraphicsCommandList* commands) noexcept {
    auto& gpu = peripheral_dlaa_gpu;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(commands->GetDevice(IID_PPV_ARGS(&device)))) return false;
    if (gpu.pipeline) return gpu.device.Get()==device.Get();

    Microsoft::WRL::ComPtr<ID3DBlob> signature;

    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[1].RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    for(auto& r:ranges) r.NumDescriptors=3U;
    D3D12_ROOT_PARAMETER p[3]{};
    for(unsigned i{};i<2U;++i) {
        p[i].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[i].DescriptorTable.NumDescriptorRanges=1U; p[i].DescriptorTable.pDescriptorRanges=&ranges[i];
    }
    p[2].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; p[2].Constants.Num32BitValues=18U;
    D3D12_ROOT_SIGNATURE_DESC root{}; root.NumParameters=3U; root.pParameters=p;
    if(FAILED(D3D12SerializeRootSignature(&root,D3D_ROOT_SIGNATURE_VERSION_1,&signature,nullptr)) ||
        FAILED(device->CreateRootSignature(0U,signature->GetBufferPointer(),signature->GetBufferSize(),
            IID_PPV_ARGS(&gpu.root_signature)))) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature=gpu.root_signature.Get(); pipeline.CS={xrfb_peripheral_dlaa_shader,sizeof(xrfb_peripheral_dlaa_shader)};
    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap.NumDescriptors=6U*static_cast<UINT>(gpu.slots.size()); heap.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if(FAILED(device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&gpu.descriptors))) ||
        FAILED(device->CreateComputePipelineState(&pipeline,IID_PPV_ARGS(&gpu.pipeline)))) return false;
    gpu.device=device; gpu.descriptor_size=device->GetDescriptorHandleIncrementSize(heap.Type);
    return true;
}
void dispatch_peripheral_dlaa(ID3D12GraphicsCommandList* commands,const void* frame,
    SlFoveatedDlssEvaluation& evaluation,const SlConstants& temporal,float scale,
    ID3D12Resource* same_eye_motion=nullptr,bool temporal_reset=false) noexcept {
    auto& gpu=peripheral_dlaa_gpu;
    std::lock_guard lock{gpu.mutex};
    const auto identity=peripheral_dlaa_frame_identity(frame);
    const auto token=frame_identity(frame);
    const auto set_options=real_sl_dlss_set_options.load(std::memory_order_acquire);
    const auto set_constants=real_sl_set_constants.load(std::memory_order_acquire);
    const auto set_tags=real_sl_set_tag_for_frame.load(std::memory_order_acquire);
    const auto evaluate=real_sl_evaluate_feature.load(std::memory_order_acquire);
    if(!commands || !frame || !token.valid || !set_options || !set_constants || !set_tags || !evaluate ||
        gpu.fatal || (token_camera_authority_active.load(std::memory_order_acquire) && !identity.token_correlated) ||
        temporal.motion_vectors_3d!=0 || temporal.camera_motion_included!=1 || (identity.stereo && !same_eye_motion)) {
        invalidate_peripheral_dlaa_history(); return;
    }
    SlDlssOptions options{};
    AcquireSRWLockShared(&sl_dlss_options_lock);
    const bool captured=has_captured_dlss_options;
    if(captured) options=captured_dlss_options;
    ReleaseSRWLockShared(&sl_dlss_options_lock);
    if(!captured || !initialize_peripheral_dlaa(commands)) { invalidate_peripheral_dlaa_history(); return; }
    auto resources=same_eye_motion ? evaluation.original_resources : evaluation.resources;
    auto tags=same_eye_motion ? evaluation.original_tags : evaluation.tags;
    std::array<ID3D12Resource*,3U> inputs{};
    std::array<SlExtent,3U> extents{};
    for(std::size_t i{};i<3U;++i) {
        inputs[i]=static_cast<ID3D12Resource*>(resources[i].native);
        if(!inputs[i]) { invalidate_peripheral_dlaa_history(); return; }
        const auto d=inputs[i]->GetDesc(); extents[i]=tags[i].extent;
        if(!extents[i].width) extents[i].width=static_cast<UINT>(d.Width);
        if(!extents[i].height) extents[i].height=d.Height;
        if(d.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count!=1U || d.DepthOrArraySize!=1U ||
            (d.Flags&D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)!=0U ||
            static_cast<std::uint64_t>(extents[i].left)+extents[i].width>d.Width ||
            static_cast<std::uint64_t>(extents[i].top)+extents[i].height>d.Height || resources[i].state==0xFFFFFFFFU) {
            invalidate_peripheral_dlaa_history(); return;
        }
    }
    if(same_eye_motion) {
        inputs[2]=same_eye_motion; const auto d=same_eye_motion->GetDesc();
        extents[2]={0U,0U,static_cast<UINT>(d.Width),d.Height}; resources[2].state=D3D12_RESOURCE_STATE_COMMON;
    }
    const UINT width=std::max(1U,static_cast<UINT>(std::lround(extents[0].width*scale)));
    const UINT height=std::max(1U,static_cast<UINT>(std::lround(extents[0].height*scale)));
    const auto format=evaluation.gpu.original_output->GetDesc().Format;
    PeripheralDlaaGpuResources::Slot* slot{}; std::size_t index{};
    // Private NGX history is ordered across queues as well as our own resources.
    if(gpu.previous && gpu.previous->recorded_on) { invalidate_peripheral_dlaa_history(); return; }
    for(std::size_t i{};i<gpu.slots.size();++i) {
        auto& s=gpu.slots[i];
        if(&s==gpu.previous || s.recorded_on) continue;
        if(s.fence && (s.fence->GetCompletedValue()==UINT64_MAX || s.fence->GetCompletedValue()<s.ready)) continue;
        slot=&s; index=i; break;
    }
    if(!slot) { invalidate_peripheral_dlaa_history(); return; }
    if(!slot->fence && FAILED(gpu.device->CreateFence(0U,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&slot->fence)))) return;
    if(!slot->textures[0] || slot->width!=width || slot->height!=height || slot->format!=format) {
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>,4U> replacement;
        D3D12_HEAP_PROPERTIES heap{}; heap.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width=width; d.Height=height;
        d.DepthOrArraySize=d.MipLevels=1U; d.SampleDesc.Count=1U; d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        for(std::size_t i{};i<replacement.size();++i) {
            d.Format=i==1U ? DXGI_FORMAT_R32_FLOAT : i==2U ? DXGI_FORMAT_R32G32_FLOAT : format;
            if(FAILED(gpu.device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_COMMON,
                nullptr,IID_PPV_ARGS(&replacement[i])))) { invalidate_peripheral_dlaa_history(); return; }
        }
        slot->textures=std::move(replacement); slot->width=width; slot->height=height; slot->format=format;
    }
    const auto eye=identity.stereo ? identity.eye_index : 2U;
    const auto age=identity.stereo ? 2U : 1U;
    const std::array<UINT,7U> shape{width,height,extents[0].width,extents[0].height,static_cast<UINT>(format),
        static_cast<UINT>(options.color_buffers_hdr),evaluation.viewport.value};
    const auto signature=fnv1a64(shape.data(),sizeof(shape));
    auto& history=gpu.eyes[eye];
    const bool reset=temporal_reset || temporal.reset!=0 || !history.valid || signature!=history.signature ||
        token.index!=history.token+age || (identity.token_correlated && identity.render_id!=history.render+age);
    slot->wait_fence=gpu.previous ? gpu.previous->fence : nullptr;
    slot->wait_value=gpu.previous ? gpu.previous->ready : 0U;
    slot->recorded_on=commands; slot->ready=0U; gpu.previous=slot;
    const auto offset=index*6U*gpu.descriptor_size;
    auto cpu=gpu.descriptors->GetCPUDescriptorHandleForHeapStart(); cpu.ptr+=offset;
    for(std::size_t i{};i<3U;++i) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{}; srv.Format=inputs[i]->GetDesc().Format;
        if(i==1U) srv.Format=dlss_depth_srv_format(srv.Format);
        if(srv.Format==DXGI_FORMAT_R16G16_TYPELESS) srv.Format=DXGI_FORMAT_R16G16_FLOAT;
        if(srv.Format==DXGI_FORMAT_R32G32_TYPELESS) srv.Format=DXGI_FORMAT_R32G32_FLOAT;
        srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srv.Texture2D.MipLevels=1U;
        gpu.device->CreateShaderResourceView(inputs[i],&srv,cpu); cpu.ptr+=gpu.descriptor_size;
        transition_resource(commands,inputs[i],static_cast<D3D12_RESOURCE_STATES>(resources[i].state),
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    for(std::size_t i{};i<3U;++i) {
        auto* r=slot->textures[i].Get(); D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format=r->GetDesc().Format; uav.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
        gpu.device->CreateUnorderedAccessView(r,nullptr,&uav,cpu); cpu.ptr+=gpu.descriptor_size;
        transition_resource(commands,r,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    struct Constants { UINT size[2],cb[2],cs[2],db[2],ds[2],mb[2],ms[2]; float scale[2],invalid; UINT padding; };
    const Constants c{{width,height},{extents[0].left,extents[0].top},{extents[0].width,extents[0].height},
        {extents[1].left,extents[1].top},{extents[1].width,extents[1].height},
        {extents[2].left,extents[2].top},{extents[2].width,extents[2].height},
        {same_eye_motion ? 1.0F : temporal.motion_vector_scale.x,same_eye_motion ? 1.0F : temporal.motion_vector_scale.y},
        same_eye_motion ? 3.402823466e+38F : temporal.motion_vectors_invalid_value,0U};
    static_assert(sizeof(Constants)==18U*sizeof(float));
    ID3D12DescriptorHeap* heaps[]{gpu.descriptors.Get()}; commands->SetDescriptorHeaps(1U,heaps);
    commands->SetComputeRootSignature(gpu.root_signature.Get()); commands->SetPipelineState(gpu.pipeline.Get());
    auto h=gpu.descriptors->GetGPUDescriptorHandleForHeapStart(); h.ptr+=offset;
    commands->SetComputeRootDescriptorTable(0U,h); h.ptr+=3U*gpu.descriptor_size;
    commands->SetComputeRootDescriptorTable(1U,h); commands->SetComputeRoot32BitConstants(2U,18U,&c,0U);
    commands->Dispatch((width+15U)/16U,(height+15U)/16U,1U);
    for(std::size_t i{};i<3U;++i) {
        insert_uav_barrier(commands,slot->textures[i].Get());
        transition_resource(commands,slot->textures[i].Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON);
        transition_resource(commands,inputs[i],D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            static_cast<D3D12_RESOURCE_STATES>(resources[i].state));
    }
    auto viewport=evaluation.viewport; viewport.next=nullptr; viewport.value=0xCFD10000U+eye;
    options.next=nullptr; options.mode=6U; options.output_width=width; options.output_height=height;
    options.dlaa_preset=5U; options.use_auto_exposure=1;
    auto dc=temporal; dc.next=nullptr; dc.reset=reset ? 1 : 0;
    dc.motion_vector_scale={1.0F/width,1.0F/height}; dc.motion_vectors_invalid_value=3.402823466e+38F;
    dc.jitter_offset={temporal.jitter_offset.x*width/extents[0].width,temporal.jitter_offset.y*height/extents[0].height};
    for(std::size_t i{};i<4U;++i) {
        resources[i].next=nullptr; resources[i].native=slot->textures[i].Get();
        resources[i].memory=resources[i].view=nullptr; resources[i].width=width; resources[i].height=height;
        resources[i].state=D3D12_RESOURCE_STATE_COMMON; resources[i].native_format=slot->textures[i]->GetDesc().Format;
        tags[i].next=nullptr; tags[i].resource=&resources[i]; tags[i].extent={0U,0U,width,height};
    }
    struct Scope { Scope(){peripheral_dlaa_evaluating=true;} ~Scope(){peripheral_dlaa_evaluating=false;} } scope;
    auto result=set_options(&viewport,&options);
    if(result==0U) result=set_constants(&dc,frame,&viewport);
    if(result==0U) result=set_tags(frame,&viewport,tags.data(),4U,commands);
    const void* eval_inputs[]{&viewport};
    if(result==0U) result=evaluate(0U,frame,eval_inputs,1U,commands);
    history={result==0U,token.index,identity.render_id,signature};
    if(result==0U) {
        evaluation.gpu.composite_color=slot->textures[3].Get();
        evaluation.gpu.composite_color_x=evaluation.gpu.composite_color_y=0U;
        evaluation.gpu.composite_width=width; evaluation.gpu.composite_height=height;
        evaluation.peripheral_output=slot->textures[3].Get();
        transition_resource(commands,evaluation.peripheral_output,D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if(!gpu.active_logged) emit("peripheral DLAA shared stereo history, fenced working=%ux%u",width,height);
        gpu.active_logged=true; gpu.failure_logged=false;
    } else {
        invalidate_peripheral_dlaa_history();
        if(!gpu.failure_logged) emit_essential("peripheral DLAA evaluation failed result=0x%08X",result);
        gpu.failure_logged=true;
    }
}
void prepare_peripheral_dlaa_submission(ID3D12CommandQueue* queue,UINT count,ID3D12CommandList* const* lists) noexcept {
    if(!queue || !lists) return;
    std::lock_guard lock{peripheral_dlaa_gpu.mutex};
    for(auto& s:peripheral_dlaa_gpu.slots) for(UINT i{};s.recorded_on && i<count;++i)
        if(s.recorded_on==lists[i] && s.wait_fence && FAILED(queue->Wait(s.wait_fence.Get(),s.wait_value))) {
            peripheral_dlaa_gpu.fatal=true; emit_essential("peripheral DLAA queue dependency wait failed");
        }
}
void notify_peripheral_dlaa_submission(ID3D12CommandQueue* queue,UINT count,ID3D12CommandList* const* lists) noexcept {
    if(!queue || !lists) return;
    std::lock_guard lock{peripheral_dlaa_gpu.mutex};
    for(auto& s:peripheral_dlaa_gpu.slots) for(UINT i{};s.recorded_on && i<count;++i) if(s.recorded_on==lists[i]) {
        if(FAILED(queue->Signal(s.fence.Get(),++s.signal))) {
            peripheral_dlaa_gpu.fatal=true; emit_essential("peripheral DLAA retirement signal failed"); return;
        }
        s.ready=s.signal; s.recorded_on=nullptr; s.wait_fence.Reset(); break;
    }
}

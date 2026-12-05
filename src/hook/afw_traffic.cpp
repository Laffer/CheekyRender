#include "pipeline_capture.hpp"
#include "afw_traffic.hpp"
#include "afw_traffic_shader.hpp"
#include "afw_traffic_search_shader.hpp"
#include "gpu_crash_diagnostics.hpp"
#include <DirectXMath.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <vector>
#include <tuple>

namespace xrfb::afw::traffic {
namespace {
using namespace DirectX;
using Microsoft::WRL::ComPtr;
constexpr unsigned model_batch=64, descriptors=8, dispatch_rows=64;
struct Constants {
    XMFLOAT4X4 old_clip{}, reference_clip{}, target_clip{};
    XMFLOAT4 sizes{}, motion{}, output_size{};
    unsigned count{}; float visibility_tolerance{0.003F}; unsigned search_size[2]{};
    XMFLOAT4 motion_thresholds{}, depth_thresholds{};
};
static_assert(sizeof(Constants)==288 && sizeof(Model)==128);
constexpr unsigned model_offset=512; // Constant block and structured models cannot overlap.
struct Pipeline {
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> shader, search;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Resource> output, candidates;
    UINT increment{};
    D3D12_RESOURCE_STATES output_state{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES candidate_state{D3D12_RESOURCE_STATE_COMMON};
} pipeline;
bool initialize(ID3D12Device* device) noexcept {
    if(pipeline.shader && pipeline.search) return true;
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0]={D3D12_DESCRIPTOR_RANGE_TYPE_SRV,6,0,0,0};
    ranges[1]={D3D12_DESCRIPTOR_RANGE_TYPE_UAV,2,0,0,0};
    D3D12_ROOT_PARAMETER roots[4]{};
    roots[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_CBV;
    roots[0].Descriptor={0,0};
    roots[1].ParameterType=roots[2].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    roots[1].DescriptorTable={1,&ranges[0]}; roots[2].DescriptorTable={1,&ranges[1]};
    roots[3].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    roots[3].Constants={1,0,2}; // b1: immutable row and model-batch offsets.
    D3D12_ROOT_SIGNATURE_DESC desc{4,roots,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob, error;
    if(FAILED(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&blob,&error))) return false;
    if(FAILED(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),
        IID_PPV_ARGS(&pipeline.root)))) return false;
    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,8*descriptors,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
    if(FAILED(device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&pipeline.heap)))) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature=pipeline.root.Get(); pso.CS={xrfb_afw_traffic_shader,sizeof(xrfb_afw_traffic_shader)};
    if(FAILED(device->CreateComputePipelineState(&pso,IID_PPV_ARGS(&pipeline.shader)))) return false;
    pso.CS={xrfb_afw_traffic_search_shader,sizeof(xrfb_afw_traffic_search_shader)};
    if(FAILED(device->CreateComputePipelineState(&pso,IID_PPV_ARGS(&pipeline.search)))) return false;
    pipeline.increment=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    gpu_crash::name(pipeline.root.Get(),L"AFW traffic compute root signature");
    gpu_crash::name(pipeline.heap.Get(),L"AFW traffic compute descriptor heap");
    gpu_crash::name(pipeline.shader.Get(),L"AFW traffic full-resolution guide compute");
    gpu_crash::name(pipeline.search.Get(),L"AFW traffic coarse model search compute");
    return true;
}
bool equal(const fh6::object_history::RigidTransform& a,const fh6::object_history::RigidTransform& b) noexcept {
    for(unsigned r=0;r<3;++r) {
        for(unsigned c=0;c<3;++c) if(!std::isfinite(a.matrix[r*4+c]) || !std::isfinite(b.matrix[r*4+c]) ||
            std::abs(a.matrix[r*4+c]-b.matrix[r*4+c])>1e-6F) return false;
        const auto delta=double(a.matrix[r*4+3])+a.origin[r]-double(b.matrix[r*4+3])-b.origin[r];
        if(!std::isfinite(delta) || std::abs(delta)>1e-4) return false;
    }
    return true;
}
XMMATRIX pose(const fh6::object_history::RigidTransform& transform,const Input& origin) noexcept {
    XMFLOAT4X4 rows{};
    for(unsigned r=0;r<4;++r) for(unsigned c=0;c<4;++c) rows.m[r][c]=transform.matrix[c*4+r];
    // Native geometry consumes the first three float4 rows as an affine pose.
    // The fourth packet row is not used for vertex position or motion.
    rows._14=rows._24=rows._34=0.F; rows._44=1.F;
    for(unsigned i=0;i<3;++i) rows.m[3][i]=static_cast<float>(
        double(rows.m[3][i])+double(transform.origin[i])-double(origin.position[i]));
    return XMLoadFloat4x4(&rows);
}
XMMATRIX camera_pose(const Input& input,const Input& origin) noexcept {
    const auto sign=input.view_to_clip[11]<0 ? -1.F : 1.F;
    XMFLOAT4X4 rows{input.right[0],input.right[1],input.right[2],0,
        input.up[0],input.up[1],input.up[2],0,
        sign*input.forward[0],sign*input.forward[1],sign*input.forward[2],0,
        input.position[0]-origin.position[0],input.position[1]-origin.position[1],
        input.position[2]-origin.position[2],1};
    return XMLoadFloat4x4(&rows);
}
XMMATRIX projection(const Input& input) noexcept {
    XMFLOAT4X4 rows; std::memcpy(&rows,input.view_to_clip.data(),sizeof(rows));
    return XMLoadFloat4x4(&rows);
}
bool finite(FXMMATRIX matrix) noexcept {
    return !XMMatrixIsNaN(matrix) && !XMMatrixIsInfinite(matrix);
}
void barrier(ID3D12GraphicsCommandList* list,ID3D12Resource* resource,
    D3D12_RESOURCE_STATES before,D3D12_RESOURCE_STATES after) noexcept {
    if(before==after) return;
    D3D12_RESOURCE_BARRIER b{}; b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition={resource,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,before,after};
    list->ResourceBarrier(1,&b);
}
bool same(const Model& a,const Model& b) noexcept {
    const auto* x=reinterpret_cast<const float*>(&a);
    const auto* y=reinterpret_cast<const float*>(&b);
    for(unsigned i=0;i<32;++i) if(std::abs(x[i]-y[i])>1e-5F) return false;
    return true;
}
DXGI_FORMAT depth_srv_format(DXGI_FORMAT format) noexcept {
    // Keep the private copy's native depth/stencil layout. Reading plane zero
    // requires a depth-view format, not the resource's typeless storage format.
    // This matches the AFW runtime's existing CreateSRV conversion (19 -> 21).
    switch(format) {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}
DXGI_FORMAT motion_srv_format(DXGI_FORMAT format) noexcept {
    switch(format) {
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}
DXGI_FORMAT packed_srv_format(ID3D12Resource* resource) noexcept {
    if(!resource) return DXGI_FORMAT_R32G32B32A32_FLOAT; // Valid null descriptor.
    switch(const auto format=resource->GetDesc().Format;format) {
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return format;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}
} // namespace
bool record(ID3D12Device* device,ID3D12GraphicsCommandList* list,unsigned slot,
    Context& context,const Frame& current,const Frame& historical,const Frame& reference,
    const abi::Camera& camera,unsigned width,unsigned height,float visibility_tolerance,std::uint32_t options,bool may_resize,abi::Texture& output) noexcept {
    if(slot>=8 || !current.input || !historical.input || !reference.input ||
        !current.objects || !historical.objects || !current.objects->complete || !historical.objects->complete ||
        !historical.depth || !historical.motion || !reference.depth) return false;
    const auto desc=historical.depth->GetDesc(), reference_desc=reference.depth->GetDesc();
    const std::array<DXGI_FORMAT,4> srv_formats{
        depth_srv_format(desc.Format),motion_srv_format(historical.motion->GetDesc().Format),
        depth_srv_format(reference_desc.Format),packed_srv_format(historical.packed)};
    // Reject unsupported storage before making any descriptors. The void
    // CreateShaderResourceView API cannot return a recoverable invalid-view HR.
    for(const auto format:srv_formats) if(format==DXGI_FORMAT_UNKNOWN) return false;
    const auto& now=*current.input; const auto& old=*historical.input; const auto& ref=*reference.input;
    if(now.reset || old.reset || ref.reset || !old.same_eye_motion || !old.camera_motion_included ||
        now.render_id!=old.render_id+1 || old.render_id!=ref.render_id+2 || old.eye!=ref.eye || now.eye==old.eye ||
        now.history_generation!=old.history_generation || old.history_generation!=ref.history_generation) return false;
    auto& models=context.models; models.clear();
    // Snapshot storage is bounded by the native cache, not a scene-dependent
    // 256-packet limit. Join exact allocation owners without an O(N^2) scan.
    using Guide=fh6::object_history::RigidGuide;
    auto& present_objects=context.present_objects; present_objects.clear();
    const auto key=[](const Guide& guide) noexcept { return std::tuple{guide.buffer,guide.allocation,guide.instance}; };
    try {
        present_objects.reserve(current.objects->count);
        for(unsigned j=0;j<current.objects->count;++j) present_objects.push_back(&current.objects->guides[j]);
        std::sort(present_objects.begin(),present_objects.end(),[&](const Guide* a,const Guide* b) { return key(*a)<key(*b); });
        models.reserve(historical.objects->count);
        for(unsigned i=0;i<historical.objects->count;++i) {
            const auto& a=historical.objects->guides[i];
            const auto found=std::lower_bound(present_objects.begin(),present_objects.end(),key(a),
                [&](const Guide* b,const auto& identity) { return key(*b)<identity; });
            if(found==present_objects.end() || key(**found)!=key(a)) continue;
            const auto& b=**found;
            if(!equal(a.current,b.adjacent_previous)) continue;
            const auto inverse=XMMatrixInverse(nullptr,pose(a.current,now));
            const auto past=inverse*pose(a.same_eye_previous,now);
            const auto present=inverse*pose(b.current,now);
            if(!finite(past) || !finite(present)) continue;
            Model model; XMStoreFloat4x4(&model.past,past); XMStoreFloat4x4(&model.present,present);
            bool duplicate{}; for(const auto& saved:models) if(same(saved,model)) { duplicate=true; break; }
            if(duplicate) continue;
            models.push_back(model);
        }
    } catch (...) { return false; }
    const auto count=static_cast<unsigned>(models.size());
    if(!count || !initialize(device)) return false;
    if(!desc.Width || !desc.Height || !reference_desc.Width || !reference_desc.Height || !width || !height) return false;
    if(!pipeline.output || !pipeline.candidates || pipeline.output->GetDesc().Width!=width ||
        pipeline.output->GetDesc().Height!=height || pipeline.candidates->GetDesc().Width!=desc.Width ||
        pipeline.candidates->GetDesc().Height!=desc.Height) {
        if(pipeline.output && !may_resize) return false;
        // One presentation-queue output, not eight full-resolution guide textures.
        auto texture=desc; texture.Format=DXGI_FORMAT_R32G32B32A32_FLOAT;
        texture.Width=width; texture.Height=height;
        texture.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES heap{}; heap.Type=D3D12_HEAP_TYPE_DEFAULT;
        ComPtr<ID3D12Resource> replacement;
        if(FAILED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&texture,
            D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&replacement)))) return false;
        // Discover on every native depth/motion texel. A single coarse sample
        // per 4x4 output block can miss a wheel or housing silhouette entirely.
        texture.Width=desc.Width; texture.Height=desc.Height;
        texture.Format=DXGI_FORMAT_R32_UINT;
        ComPtr<ID3D12Resource> candidates;
        if(FAILED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&texture,
            D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&candidates)))) return false;
        pipeline.output=std::move(replacement); pipeline.output_state=D3D12_RESOURCE_STATE_COMMON;
        pipeline.candidates=std::move(candidates); pipeline.candidate_state=D3D12_RESOURCE_STATE_COMMON;
        gpu_crash::name(pipeline.output.Get(),L"AFW traffic destination NDC guide");
        gpu_crash::name(pipeline.candidates.Get(),L"AFW traffic coarse candidate identities");
        const auto descriptor=output.srv; output={}; output.srv=descriptor;
    }
    const auto upload_size=model_offset+std::uint64_t(count)*sizeof(Model);
    if(!context.upload || context.upload->GetDesc().Width<upload_size) {
        D3D12_HEAP_PROPERTIES heap{}; heap.Type=D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC buffer{}; buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;
        // Retired slots keep capacity across frames; small model-count growth
        // must not cause repeated GPU resource allocation during driving.
        buffer.Width=(std::max)(upload_size,std::uint64_t(model_offset)+model_batch*sizeof(Model));
        if(context.upload) buffer.Width=(std::max)(buffer.Width,context.upload->GetDesc().Width*2);
        buffer.Height=1; buffer.DepthOrArraySize=1; buffer.MipLevels=1;
        buffer.SampleDesc.Count=1; buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> replacement;
        if(FAILED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,
            D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&replacement)))) return false;
        context.upload=std::move(replacement);
#if XRFB_GPU_CRASH_DIAGNOSTICS
        wchar_t label[96]{};
        _snwprintf_s(label,std::size(label),_TRUNCATE,L"AFW traffic constants/models slot %u",slot);
        gpu_crash::name(context.upload.Get(),label);
#endif
    }
    Constants constants{};
    XMStoreFloat4x4(&constants.old_clip,XMMatrixInverse(nullptr,projection(old))*camera_pose(old,now));
    XMStoreFloat4x4(&constants.reference_clip,XMMatrixInverse(nullptr,camera_pose(ref,now))*projection(ref));
    XMFLOAT4X4 target_pose, target_projection;
    std::memcpy(&target_pose,camera.dest_view_to_world.values,sizeof(target_pose));
    std::memcpy(&target_projection,camera.dest_view_to_clip.values,sizeof(target_projection));
    for(unsigned i=0;i<3;++i) target_pose.m[3][i]-=now.position[i];
    XMStoreFloat4x4(&constants.target_clip,XMMatrixInverse(nullptr,XMLoadFloat4x4(&target_pose))*XMLoadFloat4x4(&target_projection));
    constants.sizes={float(desc.Width),float(desc.Height),float(reference_desc.Width),float(reference_desc.Height)};
    float depth_tolerance=2e-6F;
    if(historical.packed) {
        const auto format=historical.packed->GetDesc().Format;
        depth_tolerance=format==DXGI_FORMAT_R10G10B10A2_UNORM ? 1.F/(1023.F*32.F) :
            format==DXGI_FORMAT_R16G16B16A16_FLOAT ? 1.F/(1024.F*32.F) : 2e-6F;
    }
    constants.motion={old.motion_scale[0],old.motion_scale[1],depth_tolerance,historical.packed ? 1.F : 0.F};
    constants.output_size={float(width),float(height),1.F/width,1.F/height};
    constants.count=count;
    constants.visibility_tolerance=visibility_tolerance;
    constants.motion_thresholds={
        1.25F*afw_threshold_multiplier(options,AfwThreshold::moving_detection),
        1.25F*afw_threshold_multiplier(options,AfwThreshold::motion_match),
        0.5F*afw_threshold_multiplier(options,AfwThreshold::position_ambiguity),0.F};
    const auto ambiguity_scale=afw_threshold_multiplier(options,AfwThreshold::depth_ambiguity);
    constants.depth_thresholds={0.001F*ambiguity_scale,2e-6F*ambiguity_scale,0.F,0.F};
    constants.motion.z*=afw_threshold_multiplier(options,AfwThreshold::packed_depth_motion);
    constants.search_size[0]=static_cast<unsigned>(desc.Width); constants.search_size[1]=desc.Height;
    // Compose the historical clip ray directly to both camera clips. Avoid
    // unprojecting/normalizing world position separately at every pixel.
    for(unsigned i=0;i<count;++i) {
        const auto past=XMLoadFloat4x4(&constants.old_clip)*XMLoadFloat4x4(&models[i].past)*XMLoadFloat4x4(&constants.reference_clip);
        const auto present=XMLoadFloat4x4(&constants.old_clip)*XMLoadFloat4x4(&models[i].present)*XMLoadFloat4x4(&constants.target_clip);
        if(!finite(past) || !finite(present)) return false;
        XMStoreFloat4x4(&models[i].past,past); XMStoreFloat4x4(&models[i].present,present);
    }
    XMStoreFloat4x4(&constants.reference_clip,XMLoadFloat4x4(&constants.old_clip)*XMLoadFloat4x4(&constants.reference_clip));
    pipeline_capture::bytes(now.render_id,"traffic-constants",&constants,sizeof(constants));
    pipeline_capture::bytes(now.render_id,"traffic-models",models.data(),count*sizeof(Model));
    const std::uint64_t source_ids[]{now.render_id,old.render_id,ref.render_id};
    pipeline_capture::bytes(now.render_id,"traffic-frame-intervals",source_ids,sizeof(source_ids));
    pipeline_capture::texture(list,now.render_id,"traffic-historical-depth",historical.depth,D3D12_RESOURCE_STATE_COMMON);
    pipeline_capture::texture(list,now.render_id,"traffic-historical-motion",historical.motion,D3D12_RESOURCE_STATE_COMMON);
    pipeline_capture::texture(list,now.render_id,"traffic-reference-depth",reference.depth,D3D12_RESOURCE_STATE_COMMON);
    if(historical.packed)pipeline_capture::texture(list,now.render_id,"traffic-historical-packed",historical.packed,D3D12_RESOURCE_STATE_COMMON);
    void* mapped{}; D3D12_RANGE empty{0,0};
    if(FAILED(context.upload->Map(0,&empty,&mapped))) return false;
    std::memcpy(mapped,&constants,sizeof(constants));
    std::memcpy(static_cast<unsigned char*>(mapped)+model_offset,models.data(),count*sizeof(Model));
    context.upload->Unmap(0,nullptr);
#if XRFB_GPU_CRASH_DIAGNOSTICS
    char frame_label[192]{};
    std::snprintf(frame_label,sizeof(frame_label),"AFW traffic begin render=%llu eye=%u slot=%u models=%u reference=%llu",
        now.render_id,now.eye,slot,count,ref.render_id);
    gpu_crash::marker(list,frame_label);
    static unsigned logged{};
    if(logged++<32) {
        gpu_crash::record("Traffic RECORD list=%p render=%llu old=%llu reference=%llu eye=%u slot=%u models=%u dimensions=%ux%u upload=%p gpu=0x%llX",
            list,now.render_id,old.render_id,ref.render_id,now.eye,slot,count,width,height,
            context.upload.Get(),context.upload->GetGPUVirtualAddress());
        gpu_crash::record("Traffic resources oldDepth=%p oldMotion=%p referenceDepth=%p packed=%p candidates=%p output=%p",
            historical.depth,historical.motion,reference.depth,historical.packed,pipeline.candidates.Get(),pipeline.output.Get());
        const auto depth_desc=historical.depth->GetDesc(), motion_desc=historical.motion->GetDesc();
        gpu_crash::record("Traffic formats depth=%u depthView=%u referenceDepth=%u referenceView=%u flags=0x%X motion=%u motionView=%u flags=0x%X packedView=%u outputBefore=0x%X candidateBefore=0x%X",
            depth_desc.Format,srv_formats[0],reference_desc.Format,srv_formats[2],depth_desc.Flags,
            motion_desc.Format,srv_formats[1],motion_desc.Flags,srv_formats[3],pipeline.output_state,pipeline.candidate_state);
    }
#endif
    const std::array<ID3D12Resource*,4> inputs{historical.depth,historical.motion,reference.depth,historical.packed};
    auto cpu=pipeline.heap->GetCPUDescriptorHandleForHeapStart(); cpu.ptr+=slot*descriptors*pipeline.increment;
    for(unsigned i=0;i<4;++i) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{}; srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srv.Texture2D.MipLevels=1;
        srv.Format=srv_formats[i]; srv.Texture2D.PlaneSlice=0;
        device->CreateShaderResourceView(inputs[i],&srv,cpu); cpu.ptr+=pipeline.increment;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC models_srv{};
    models_srv.Format=DXGI_FORMAT_UNKNOWN; models_srv.ViewDimension=D3D12_SRV_DIMENSION_BUFFER;
    models_srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    models_srv.Buffer.FirstElement=model_offset/sizeof(Model);
    models_srv.Buffer.NumElements=count; models_srv.Buffer.StructureByteStride=sizeof(Model);
    device->CreateShaderResourceView(context.upload.Get(),&models_srv,cpu); cpu.ptr+=pipeline.increment;
    D3D12_SHADER_RESOURCE_VIEW_DESC candidate_srv{};
    candidate_srv.Format=DXGI_FORMAT_R32_UINT; candidate_srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    candidate_srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    candidate_srv.Texture2D.MipLevels=1;
    device->CreateShaderResourceView(pipeline.candidates.Get(),&candidate_srv,cpu); cpu.ptr+=pipeline.increment;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{}; uav.Format=DXGI_FORMAT_R32G32B32A32_FLOAT;
    uav.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(pipeline.output.Get(),nullptr,&uav,cpu);
    cpu.ptr+=pipeline.increment; uav.Format=DXGI_FORMAT_R32_UINT;
    device->CreateUnorderedAccessView(pipeline.candidates.Get(),nullptr,&uav,cpu);
    for(auto* input:inputs) if(input) barrier(list,input,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(list,pipeline.output.Get(),pipeline.output_state,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(list,pipeline.candidates.Get(),pipeline.candidate_state,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto* heap=pipeline.heap.Get(); list->SetDescriptorHeaps(1,&heap);
    list->SetComputeRootSignature(pipeline.root.Get());
    list->SetComputeRootConstantBufferView(0,context.upload->GetGPUVirtualAddress());
    auto gpu=pipeline.heap->GetGPUDescriptorHandleForHeapStart(); gpu.ptr+=slot*descriptors*pipeline.increment;
    list->SetComputeRootDescriptorTable(1,gpu); gpu.ptr+=6*pipeline.increment;
    list->SetComputeRootDescriptorTable(2,gpu);
    const auto dispatch=[&](ID3D12PipelineState* shader,unsigned w,unsigned h,unsigned first_model) noexcept {
        list->SetPipelineState(shader);
        list->SetComputeRoot32BitConstant(3,first_model,1);
        for(unsigned row=0;row<h;row+=dispatch_rows) {
#if XRFB_GPU_CRASH_DIAGNOSTICS
            char label[128]{};
            std::snprintf(label,sizeof(label),"AFW traffic %s rows=%u..%u models=%u",
                shader==pipeline.search.Get() ? "coarse search" : "full guide",row,(std::min)(h,row+dispatch_rows),count);
            gpu_crash::marker(list,label);
#endif
            list->SetComputeRoot32BitConstant(3,row,0);
            list->Dispatch((w+7)/8,((std::min)(dispatch_rows,h-row)+7)/8,1);
        }
    };
    for(unsigned first=0;first<count;first+=model_batch) {
        dispatch(pipeline.search.Get(),static_cast<unsigned>(desc.Width),desc.Height,first);
        if(first+model_batch<count) {
            D3D12_RESOURCE_BARRIER ordering{}; ordering.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;
            ordering.UAV.pResource=pipeline.candidates.Get(); list->ResourceBarrier(1,&ordering);
        }
    }
    barrier(list,pipeline.candidates.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    pipeline.candidate_state=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    pipeline_capture::texture(list,now.render_id,"traffic-coarse-candidates",pipeline.candidates.Get(),pipeline.candidate_state);
    dispatch(pipeline.shader.Get(),width,height,0);
    barrier(list,pipeline.output.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    pipeline.output_state=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    pipeline_capture::texture(list,now.render_id,"traffic-destination-guide",pipeline.output.Get(),pipeline.output_state);
    for(auto* input:inputs) if(input) barrier(list,input,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
    gpu_crash::marker(list,"AFW traffic compute finished; guide shader-readable");
    output.resource=pipeline.output.Get(); output.state=pipeline.output_state;
    return true;
}
} // namespace xrfb::afw::traffic

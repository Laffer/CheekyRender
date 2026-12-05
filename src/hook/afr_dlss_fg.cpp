#include "afr_dlss_fg.hpp"
#include "afr_fg_select_shader.hpp"
#include "afr_fg_resize_shader.hpp"
#include "afr_fg_peripheral_shader.hpp"
#include "xrfb/camera_transform.hpp"
#include "xrfb/foveated_region.hpp"
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <d3dcompiler.h>
#include <limits>
#include <stdexcept>
#include <string>
#include <sstream>
#if XRFB_HAS_DLSS_FG
#include <nvsdk_ngx_helpers_dlssg_d3d.h>
#endif

namespace xrfb::afr_fg {
namespace {
using Microsoft::WRL::ComPtr;
void hr(HRESULT result,const char* text) {
    if(FAILED(result)) {
        std::ostringstream message;message<<text<<" HRESULT=0x"<<std::hex<<static_cast<unsigned>(result);
        throw std::runtime_error(message.str());
    }
}
enum Rejection : unsigned {
    missing_guides=1U<<0,guide_frame_mismatch=1U<<1,invalid_guide_size=1U<<2,
    unsupported_color=1U<<3,guide_resource_mismatch=1U<<4,
    same_eye_warmup=1U<<5,native_history_reset=1U<<6,history_generation_changed=1U<<7,
    same_eye_render_gap=1U<<8,same_eye_token_gap=1U<<9,guide_size_changed=1U<<10,
    opposite_eye_warmup=1U<<11,opposite_render_gap=1U<<12,opposite_token_gap=1U<<13,
    opposite_generation_mismatch=1U<<14,timestamp_order=1U<<15,generated_timing_worse_than_native=1U<<16,
    noninvertible_camera_matrix=1U<<17,ngx_evaluation_failure=1U<<18,
    resource_exception=1U<<19,ngx_unavailable=1U<<20,ngx_feature_unavailable=1U<<21,
    ngx_retry_backoff=1U<<22,
};
constexpr std::array<const char*,23> rejection_names{
    "missing-guides","guide-frame-mismatch","invalid-guide-size","unsupported-color",
    "guide-resource-mismatch","same-eye-warmup","native-history-reset","history-generation-changed",
    "same-eye-render-gap","same-eye-token-gap","guide-size-changed","opposite-eye-warmup",
    "opposite-render-gap","opposite-token-gap","opposite-generation-mismatch","timestamp-order",
    "generated-timing-worse-than-native","noninvertible-camera-matrix","ngx-evaluation-failure","resource-exception",
    "ngx-unavailable","ngx-feature-unavailable","ngx-retry-backoff"};
void transition(ID3D12GraphicsCommandList* c,ID3D12Resource* r,D3D12_RESOURCE_STATES a,D3D12_RESOURCE_STATES b) {
    if(a==b) return;
    D3D12_RESOURCE_BARRIER x{};x.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition={r,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,a,b};c->ResourceBarrier(1,&x);
}
std::array<float,4> interpolate_orientation(const std::array<float,4>& a,const std::array<float,4>& b,float alpha) {
    float dot{};for(unsigned i=0;i<4;++i) dot+=a[i]*b[i];
    std::array<float,4> q{};float length{};
    for(unsigned i=0;i<4;++i) {q[i]=(1.0F-alpha)*a[i]+alpha*(dot<0?-b[i]:b[i]);length+=q[i]*q[i];}
    if(length<1e-10F) return b;
    for(auto& x:q) x/=std::sqrt(length);
    return q; // Normalized quaternion interpolation at the requested temporal phase.
}
AfrFgEyeMetadata metadata(const FrameTransportBlockV1& f,unsigned s) {
    AfrFgEyeMetadata m{};m.frame=f.slot_frame_ids[s];m.render=f.slot_camera_render_ids[s];
    m.sequence=f.slot_camera_sequences[s];m.capture_qpc=f.slot_capture_qpc[s];m.camera_refresh_qpc=f.slot_camera_refresh_qpc[s];m.transformed=f.slot_camera_transformed_bindings[s];
    std::copy_n(f.slot_render_orientation_xyzw[s],4,m.orientation.begin());
    std::copy_n(f.slot_full_reprojection_orientation_xyzw[s],4,m.full_orientation.begin());return m;
}
}
struct AfrDlssFg::State {
    struct Center {
        ComPtr<ID3D12Resource> color,depth,motion,generated,disable;
        bool history{};std::uint64_t retry_after_ms{};
#if XRFB_HAS_DLSS_FG
        NVSDK_NGX_Handle* handle{};NVSDK_NGX_Parameter* params{};
#endif
    };
    struct Eye {
        Center center;
        ComPtr<ID3D12Resource> color,generated,disable;
        std::array<ComPtr<ID3D12Resource>,3> mfg_atlas{};
        ComPtr<ID3D12Resource> reduced_color,reduced_depth,reduced_motion;
        ComPtr<ID3D12Resource> previous_context,previous_depth;
        FrameDlssGuide guide{};AfrFgEyeMetadata metadata{};
        std::uint64_t camera_qpc{};
        bool history{};
#if XRFB_HAS_DLSS_FG
        NVSDK_NGX_Handle* handle{};NVSDK_NGX_Parameter* params{};
#endif
    };
    std::array<Eye,2> eyes{};
    ComPtr<ID3D12RootSignature> selection_root;
    ComPtr<ID3D12PipelineState> selection_pipeline;
    ComPtr<ID3D12RootSignature> resize_root;
    ComPtr<ID3D12PipelineState> resize_pipeline;
    ComPtr<ID3D12RootSignature> peripheral_root;
    ComPtr<ID3D12PipelineState> peripheral_pipeline;
    void (*log_sink)(const char*) noexcept{};
    void emit(const std::string& message) { if(log_sink) log_sink(message.c_str()); }
    ComPtr<ID3D12Device> device;
    UINT width{},height{},fg_width{},fg_height{},guide_width{},guide_height{},percent{100};
    UINT source_guide_width{},source_guide_height{};DXGI_FORMAT format{};
    FoveatedFgSettings options{};
    UINT center_x{},center_y{},center_width{},center_height{},center_guide_width{},center_guide_height{};
    UINT center_output_width{},center_output_height{};
    bool direct_rejected{},center_direct_rejected{};
    bool center_enabled{},resample{};
    DXGI_FORMAT depth_format{DXGI_FORMAT_R32_FLOAT},motion_format{DXGI_FORMAT_R32G32_FLOAT};
    bool attempted{},available{},failure_logged{};
    std::string last_failure;
    unsigned last_failure_code{};
    std::uint64_t pairs{},retry_after{};
    std::uint64_t rejection_count{},last_rejection_log_ms{};
    unsigned seen_rejections{};
    std::array<std::uint64_t,rejection_names.size()> rejection_counts{};
    void rejected(unsigned reasons,const FrameTransportBlockV1& frame,unsigned slot) {
        if(!reasons) return;
        ++rejection_count;
        for(unsigned i=0;i<rejection_counts.size();++i) if(reasons&(1U<<i)) ++rejection_counts[i];
        const auto now_ms=GetTickCount64();
        const bool new_reason=(reasons&~seen_rejections)!=0;
        seen_rejections|=reasons;
        // Count every rejection; bound I/O to early samples, new reasons, and
        // one sample per second. Cumulative totals keep suppressed events visible.
        if(rejection_count>8 && !new_reason && now_ms-last_rejection_log_ms<1000) return;
        last_rejection_log_ms=now_ms;
        const unsigned eye=frame.slot_eyes[slot]==static_cast<unsigned>(FrameEye::right)?1:0;
        const auto& previous=eyes[eye];const auto& opposite=eyes[1-eye];
        const auto& g=frame.slot_dlss_guides[slot];
        const auto now_qpc=frame.slot_camera_refresh_qpc[slot];
        LARGE_INTEGER frequency{};QueryPerformanceFrequency(&frequency);
        const auto delta_ms=[&](std::uint64_t a,std::uint64_t b) {
            return frequency.QuadPart>0?(static_cast<double>(a)-static_cast<double>(b))*1000.0/
                static_cast<double>(frequency.QuadPart):0.0;
        };
        const double before=delta_ms(opposite.camera_qpc,previous.camera_qpc);
        const double after=delta_ms(now_qpc,opposite.camera_qpc);
        const bool ordered=previous.camera_qpc<opposite.camera_qpc&&opposite.camera_qpc<now_qpc;
        const double generated_skew_ms=ordered?0.5*std::abs(before-after):-1.0;
        const double native_skew_ms=ordered?after:-1.0;
        SYSTEMTIME time{};GetLocalTime(&time);
        std::ostringstream output;
        output<<"AFR DLSS-FG rejected time="<<time.wHour<<":"<<time.wMinute<<":"<<time.wSecond<<"."<<time.wMilliseconds
            <<" reasons=";
        bool separator=false;
        for(unsigned i=0;i<rejection_names.size();++i) if(reasons&(1U<<i)) {
            if(separator) output<<"|";output<<rejection_names[i];separator=true;
        }
        output<<" frame="<<frame.slot_frame_ids[slot]<<" slot="<<slot<<" eye="<<(eye?"right":"left")
            <<" render="<<g.render_id<<" colorRender="<<frame.slot_camera_render_ids[slot]
            <<" previousSameRender="<<previous.guide.render_id<<" oppositeRender="<<opposite.guide.render_id
            <<" token="<<g.token_index<<" previousSameToken="<<previous.guide.token_index
            <<" oppositeToken="<<opposite.guide.token_index<<" generation="<<g.history_generation
            <<" previousSameGeneration="<<previous.guide.history_generation<<" oppositeGeneration="<<opposite.guide.history_generation
            <<" guideResourceGeneration="<<g.resource_generation<<" guideFlags=0x"<<std::hex<<g.flags<<std::dec
            <<" guideSize="<<g.width<<"x"<<g.height<<" previousSameSize="<<previous.guide.width<<"x"<<previous.guide.height
            <<" previousSameHistory="<<previous.history<<" oppositeHistory="<<opposite.history
            <<" cameraQpc="<<now_qpc<<" previousSameQpc="<<previous.camera_qpc<<" oppositeQpc="<<opposite.camera_qpc
            <<" beforeMs="<<before<<" afterMs="<<after<<" generatedSkewMs="<<generated_skew_ms
            <<" nativeSkewMs="<<native_skew_ms<<" timingRule=generated-no-worse-than-native"
            <<" rejectedTotal="<<rejection_count<<" totals=";
        separator=false;
        for(unsigned i=0;i<rejection_counts.size();++i) if(rejection_counts[i]) {
            if(separator) output<<",";output<<rejection_names[i]<<":"<<rejection_counts[i];separator=true;
        }
        emit(output.str());
    }
    void report(const char* text,unsigned code=0) {
        if(!failure_logged || last_failure!=text || last_failure_code!=code) {
            std::ostringstream output;output<<"AFR DLSS-FG: "<<text<<" result=0x"<<std::hex<<code;
            emit(output.str());failure_logged=true;last_failure=text;last_failure_code=code;
        }
    }
    ComPtr<ID3D12Resource> texture(DXGI_FORMAT f,bool uav,UINT w=0,UINT h=0) {
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC r{};r.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        r.Width=w?w:width;r.Height=h?h:height;r.DepthOrArraySize=1;r.MipLevels=1;r.Format=f;r.SampleDesc.Count=1;
        r.Flags=uav?D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS:D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> result;hr(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&r,
            D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&result)),"AFR DLSS-FG color allocation failed");return result;
    }
    ComPtr<ID3D12Resource> buffer(bool readback) {
        D3D12_HEAP_PROPERTIES heap{};heap.Type=readback?D3D12_HEAP_TYPE_READBACK:D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC r{};r.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;r.Width=8;r.Height=1;
        r.DepthOrArraySize=1;r.MipLevels=1;r.SampleDesc.Count=1;r.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        r.Flags=readback?D3D12_RESOURCE_FLAG_NONE:D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ComPtr<ID3D12Resource> result;hr(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&r,
            readback?D3D12_RESOURCE_STATE_COPY_DEST:D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&result)),
            "AFR DLSS-FG decision allocation failed");return result;
    }
    void create_selection_pipeline() {
        // GPU selection avoids waiting on the CPU for NGX's decision.
        ComPtr<ID3DBlob> errors;
        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0]={D3D12_DESCRIPTOR_RANGE_TYPE_SRV,5,0,0,0};
        ranges[1]={D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,0,0,5};
        D3D12_ROOT_PARAMETER parameters[2]{};
        parameters[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[0].DescriptorTable={2,ranges};
        parameters[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[1].Constants={0,0,12};
        D3D12_ROOT_SIGNATURE_DESC desc{};desc.NumParameters=2;desc.pParameters=parameters;
        ComPtr<ID3DBlob> serialized;
        hr(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&serialized,&errors),"FG selection root serialization failed");
        hr(device->CreateRootSignature(0,serialized->GetBufferPointer(),serialized->GetBufferSize(),
            IID_PPV_ARGS(&selection_root)),"FG selection root creation failed");
        D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};pipeline.pRootSignature=selection_root.Get();
        pipeline.CS={xrfb_afr_fg_select_shader,sizeof(xrfb_afr_fg_select_shader)};
        hr(device->CreateComputePipelineState(&pipeline,IID_PPV_ARGS(&selection_pipeline)),"FG selection pipeline failed");
        ranges[0].NumDescriptors=3;ranges[1].NumDescriptors=3;ranges[1].OffsetInDescriptorsFromTableStart=3;
        desc.NumParameters=2;parameters[1].Constants.Num32BitValues=8;
        serialized.Reset(); errors.Reset();
        hr(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&serialized,&errors),"FG resize root serialization failed");
        hr(device->CreateRootSignature(0,serialized->GetBufferPointer(),serialized->GetBufferSize(),
            IID_PPV_ARGS(&resize_root)),"FG resize root creation failed");
        pipeline.pRootSignature=resize_root.Get();
        pipeline.CS={xrfb_afr_fg_resize_shader,sizeof(xrfb_afr_fg_resize_shader)};
        hr(device->CreateComputePipelineState(&pipeline,IID_PPV_ARGS(&resize_pipeline)),"FG resize pipeline failed");
        ranges[0].NumDescriptors=5;ranges[1].NumDescriptors=2;ranges[1].OffsetInDescriptorsFromTableStart=5;
        parameters[1].Constants.Num32BitValues=24;
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter=D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU=sampler.AddressV=sampler.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD=D3D12_FLOAT32_MAX;sampler.ShaderVisibility=D3D12_SHADER_VISIBILITY_ALL;
        desc.NumStaticSamplers=1;desc.pStaticSamplers=&sampler;
        serialized.Reset();errors.Reset();
        hr(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&serialized,&errors),"FG periphery root serialization failed");
        hr(device->CreateRootSignature(0,serialized->GetBufferPointer(),serialized->GetBufferSize(),
            IID_PPV_ARGS(&peripheral_root)),"FG periphery root creation failed");
        pipeline.pRootSignature=peripheral_root.Get();
        pipeline.CS={xrfb_afr_fg_peripheral_shader,sizeof(xrfb_afr_fg_peripheral_shader)};
        hr(device->CreateComputePipelineState(&pipeline,IID_PPV_ARGS(&peripheral_pipeline)),"FG periphery pipeline failed");
    }
    void select_output(ID3D12GraphicsCommandList* commands,Eye& e,ID3D12Resource* target,
                       ID3D12DescriptorHeap* heap,const FoveatedOutputLayout& layout,
                       bool candidate,bool center_candidate,bool direct,bool center_direct) {
        // Descriptors belong to a retired command context, not the temporal eye.
        // Direct outputs are never bound as SRVs while the atlas is a UAV.
        auto cpu=heap->GetCPUDescriptorHandleForHeapStart();
        const auto increment=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};view.Format=format;view.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;view.Texture2D.MipLevels=1;
        device->CreateShaderResourceView(e.color.Get(),&view,cpu);cpu.ptr+=increment;
        view={};view.Format=DXGI_FORMAT_R32_TYPELESS;view.ViewDimension=D3D12_SRV_DIMENSION_BUFFER;
        view.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Buffer.NumElements=2;view.Buffer.Flags=D3D12_BUFFER_SRV_FLAG_RAW;
        device->CreateShaderResourceView(e.disable.Get(),&view,cpu);cpu.ptr+=increment;
        view={};view.Format=format;view.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;view.Texture2D.MipLevels=1;
        device->CreateShaderResourceView(direct?nullptr:e.generated.Get(),&view,cpu);cpu.ptr+=increment;
        device->CreateShaderResourceView(center_direct?nullptr:e.center.generated.Get(),&view,cpu);cpu.ptr+=increment;
        view={};view.Format=DXGI_FORMAT_R32_TYPELESS;view.ViewDimension=D3D12_SRV_DIMENSION_BUFFER;
        view.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Buffer.NumElements=2;view.Buffer.Flags=D3D12_BUFFER_SRV_FLAG_RAW;
        device->CreateShaderResourceView(center_enabled?e.center.disable.Get():e.disable.Get(),&view,cpu);cpu.ptr+=increment;
        D3D12_UNORDERED_ACCESS_VIEW_DESC output{};output.Format=format;output.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(target,nullptr,&output,cpu);
        D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource=target;commands->ResourceBarrier(1,&barrier);
        if(!direct) {
            transition(commands,e.generated.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        transition(commands,e.disable.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ID3D12DescriptorHeap* heaps[]={heap};commands->SetDescriptorHeaps(1,heaps);
        commands->SetComputeRootSignature(selection_root.Get());commands->SetPipelineState(selection_pipeline.Get());
        commands->SetComputeRootDescriptorTable(0,heap->GetGPUDescriptorHandleForHeapStart());
        struct SelectConstants {UINT flags,x,y,w,h,cw,ch,pw,ph,py,packed,padding;};
        const SelectConstants constants{(direct?1U:0U)|(center_direct?2U:0U)|
            (candidate?4U:0U)|(center_candidate?8U:0U),layout.focus_x,layout.focus_y,
            layout.focus_width,layout.focus_height,center_output_width,center_output_height,
            layout.enabled()?layout.context_width:fg_width,layout.enabled()?layout.context_height:fg_height,
            layout.enabled()?layout.focus_height:0U,layout.enabled()?1U:0U,0U};
        if(center_enabled) {
            if(!center_direct && e.center.generated) transition(commands,e.center.generated.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(commands,e.center.disable.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        commands->SetComputeRoot32BitConstants(1,12,&constants,0);
        commands->Dispatch((layout.width+7)/8,(layout.height+7)/8,1);
        if(center_enabled) {
            if(!center_direct && e.center.generated) transition(commands,e.center.generated.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
            transition(commands,e.center.disable.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
        }
        if(!direct) {
            transition(commands,e.generated.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
    }
    void generate_periphery(ID3D12GraphicsCommandList* commands,Eye& e,
        ID3D12Resource* color,ID3D12Resource* depth,ID3D12Resource* motion,
        ID3D12Resource* target,ID3D12DescriptorHeap* heap,
        const FoveatedOutputLayout& layout,const FrameDlssGuide& guide,bool candidate,float alpha) {
        auto cpu=heap->GetCPUDescriptorHandleForHeapStart();
        const auto increment=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        ID3D12Resource* inputs[]{e.previous_context.Get(),color,motion,depth,e.previous_depth.Get()};
        const DXGI_FORMAT formats[]{format,format,motion->GetDesc().Format,depth->GetDesc().Format,
            e.previous_depth?e.previous_depth->GetDesc().Format:DXGI_FORMAT_R32_FLOAT};
        for(unsigned i=0;i<5;++i) {
            D3D12_SHADER_RESOURCE_VIEW_DESC view{};view.Format=formats[i];
            view.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;view.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            view.Texture2D.MipLevels=1;device->CreateShaderResourceView(inputs[i],&view,cpu);cpu.ptr+=increment;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC output{};output.Format=format;output.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(target,nullptr,&output,cpu);cpu.ptr+=increment;
        output={};output.Format=DXGI_FORMAT_R32_TYPELESS;output.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;
        output.Buffer.NumElements=2;output.Buffer.Flags=D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(e.disable.Get(),nullptr,&output,cpu);
        transition(commands,e.previous_context.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if(e.previous_depth) transition(commands,e.previous_depth.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        struct Params {UINT width,height,y,method,valid,camera;float interpolation_alpha;UINT padding1;float previous[16];};
        Params constants{fg_width,fg_height,layout.enabled()?layout.focus_height:0U,options.peripheral_method,
            candidate?1U:0U,(guide.flags&dlss_guide_camera_motion)?1U:0U,alpha,0U,{}};
        std::copy_n(guide.clip_to_previous,16,constants.previous);
        ID3D12DescriptorHeap* heaps[]{heap};commands->SetDescriptorHeaps(1,heaps);
        commands->SetComputeRootSignature(peripheral_root.Get());commands->SetPipelineState(peripheral_pipeline.Get());
        commands->SetComputeRootDescriptorTable(0,heap->GetGPUDescriptorHandleForHeapStart());
        commands->SetComputeRoot32BitConstants(1,24,&constants,0);
        commands->Dispatch((fg_width+7)/8,(fg_height+7)/8,1);
        transition(commands,e.previous_context.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
        if(e.previous_depth) transition(commands,e.previous_depth.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
    }
    void save_peripheral_history(ID3D12GraphicsCommandList* commands,Eye& e,ID3D12Resource* color,ID3D12Resource* depth) {
        const auto copy=[&](ID3D12Resource* source,ID3D12Resource* target) {
            transition(commands,source,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(commands,target,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
            commands->CopyResource(target,source);
            transition(commands,target,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COMMON);
            transition(commands,source,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        };
        copy(color,e.previous_context.Get());
        if(e.previous_depth) copy(depth,e.previous_depth.Get());
    }
    void resize_inputs(ID3D12GraphicsCommandList* commands,Eye& e,ID3D12Resource* depth,
                       ID3D12Resource* motion,ID3D12DescriptorHeap* heap,bool center=false) {
        auto cpu=heap->GetCPUDescriptorHandleForHeapStart();
        auto gpu=heap->GetGPUDescriptorHandleForHeapStart();
        const auto increment=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if(center) {cpu.ptr+=6U*increment;gpu.ptr+=6U*increment;}
        ID3D12Resource* inputs[]={e.color.Get(),depth,motion};
        ID3D12Resource* outputs[]={center?e.center.color.Get():e.reduced_color.Get(),
            center?e.center.depth.Get():e.reduced_depth.Get(),center?e.center.motion.Get():e.reduced_motion.Get()};
        const DXGI_FORMAT input_formats[]={format,DXGI_FORMAT_R32_FLOAT,DXGI_FORMAT_R32G32_FLOAT};
        const DXGI_FORMAT output_formats[]={format,center?DXGI_FORMAT_R32_FLOAT:depth_format,
            center?DXGI_FORMAT_R32G32_FLOAT:motion_format};
        for(unsigned i=0;i<3;++i) {
            D3D12_SHADER_RESOURCE_VIEW_DESC view{};view.Format=input_formats[i];
            view.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
            view.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;view.Texture2D.MipLevels=1;
            device->CreateShaderResourceView(inputs[i],&view,cpu);cpu.ptr+=increment;
        }
        for(unsigned i=0;i<3;++i) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};view.Format=output_formats[i];view.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(outputs[i],nullptr,&view,cpu);cpu.ptr+=increment;
            transition(commands,outputs[i],D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        struct ResizeConstants {float x,y,w,h,mx,my,invalid;UINT half_motion;};
        const float rw=center?static_cast<float>(center_width)/width:1.0F;
        const float rh=center?static_cast<float>(center_height)/height:1.0F;
        const ResizeConstants constants{center?static_cast<float>(center_x)/width:0.0F,
            center?static_cast<float>(center_y)/height:0.0F,rw,rh,1/rw,1/rh,
            !center&&options.motion_bits==16?65504.0F:(std::numeric_limits<float>::max)(),
            !center&&options.motion_bits==16?1U:0U};
        ID3D12DescriptorHeap* heaps[]={heap};commands->SetDescriptorHeaps(1,heaps);
        commands->SetComputeRootSignature(resize_root.Get());commands->SetPipelineState(resize_pipeline.Get());
        commands->SetComputeRootDescriptorTable(0,gpu);commands->SetComputeRoot32BitConstants(1,8,&constants,0);
        const auto w=center?(std::max)(center_output_width,center_guide_width):(std::max)(fg_width,guide_width);
        const auto h=center?(std::max)(center_output_height,center_guide_height):(std::max)(fg_height,guide_height);
        commands->Dispatch((w+7)/8,(h+7)/8,1);
        for(auto* output:outputs) transition(commands,output,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    bool initialize(ID3D12Device* d,const wchar_t* runtime_path) {
        if(attempted) return available;
        attempted=true;device=d;
#if XRFB_HAS_DLSS_FG
        const std::filesystem::path runtime_file{runtime_path ? runtime_path : L""};
        if(runtime_file.empty() || !std::filesystem::is_regular_file(runtime_file)) {
            report("NVIDIA FG runtime unavailable; restart with the matching launcher");return false;
        }
        const auto directory=runtime_file.parent_path();
        wchar_t local[32768]{};GetEnvironmentVariableW(L"LOCALAPPDATA",local,32768);
        const auto logs=std::filesystem::path(local)/L"CheekyRender"/L"Logs"/L"ngx-cache";
        std::filesystem::create_directories(logs);
        const auto runtime=directory.wstring();const wchar_t* paths[]={runtime.c_str()};
        NVSDK_NGX_FeatureCommonInfo info{};info.PathListInfo={paths,1};
        // Only our feature handles are owned here; never shut down the game's NGX context.
        const auto result=NVSDK_NGX_D3D12_Init_with_ProjectID("eec05a21-0120-42fa-a51a-eafae09e4cdc",
            NVSDK_NGX_ENGINE_TYPE_CUSTOM,"CheekyRender",logs.c_str(),d,&info);
        if(NVSDK_NGX_FAILED(result)) {report("NGX initialization failed",result);return false;}
        NVSDK_NGX_Parameter* caps{};const auto queried=NVSDK_NGX_D3D12_GetCapabilityParameters(&caps);
        if(NVSDK_NGX_FAILED(queried)||!caps) {report("NGX capability query failed",queried);return false;}
        int fg{};caps->Get(NVSDK_NGX_Parameter_FrameGeneration_Available,&fg);
        NVSDK_NGX_D3D12_DestroyParameters(caps);
        if(!fg) {report("frame generation unavailable on this GPU/driver");return false;}
        create_selection_pipeline();
        available=true;emit("AFR DLSS-FG: in-game NGX available; independent eye histories, 2x midpoint interpolation");
#else
        report("proxy built without NVIDIA DLSS SDK support");
#endif
        return available;
    }
    void release_eyes() noexcept {
        for(auto& e:eyes) {
#if XRFB_HAS_DLSS_FG
            if(e.handle) NVSDK_NGX_D3D12_ReleaseFeature(e.handle);
            if(e.params) NVSDK_NGX_D3D12_DestroyParameters(e.params);
            if(e.center.handle) NVSDK_NGX_D3D12_ReleaseFeature(e.center.handle);
            if(e.center.params) NVSDK_NGX_D3D12_DestroyParameters(e.center.params);
#endif
            e={};
        }
    }
};
AfrDlssFg::AfrDlssFg():state_(std::make_unique<State>()) {}
AfrDlssFg::~AfrDlssFg() {reset();}
void AfrDlssFg::invalidate() noexcept {for(auto& e:state_->eyes) {e.history=false;e.center.history=false;}}
void AfrDlssFg::reset() noexcept {
    state_->release_eyes();
    state_->width=0;state_->height=0;state_->format=DXGI_FORMAT_UNKNOWN;
    state_->direct_rejected=false;state_->center_direct_rejected=false;
    // Keep NGX initialized. Do not shut down the game's NGX context.
}
AfrFgPair AfrDlssFg::record(ID3D12Device* device,ID3D12GraphicsCommandList* commands,
    ID3D12Resource* source,ID3D12Resource* depth,ID3D12Resource* motion,
    const FrameTransportBlockV1& frame,std::uint32_t slot,
    ID3D12Resource* decision_readback,const wchar_t* runtime_path,
    const FoveatedFgSettings& settings,ID3D12DescriptorHeap* resize_heap,
    ID3D12Resource* transport_output,const FoveatedOutputLayout& layout,ID3D12DescriptorHeap* selection_heap,
    ID3D12DescriptorHeap* peripheral_heap,
    ID3D12QueryHeap* timestamps,UINT first_query,UINT interpolation_index,UINT decision_offset) {
    AfrFgPair pair{};auto& s=*state_;
    const bool mfg4=settings.multiplier==4U;
    const bool last_phase=!mfg4 || interpolation_index==3U;
    const float alpha=mfg4?static_cast<float>(interpolation_index)*0.25F:0.5F;
    pair.interpolation_index=interpolation_index;
    bool target_uav=false;
    const auto& g=frame.slot_dlss_guides[slot];
    unsigned rejected{};
    if(!(g.flags&dlss_guide_valid)) rejected|=missing_guides;
    if(g.render_id!=frame.slot_camera_render_ids[slot]) rejected|=guide_frame_mismatch;
    if(!g.width||!g.height||g.width>16384||g.height>16384) rejected|=invalid_guide_size;
    if(rejected) {s.rejected(rejected,frame,slot);invalidate();s.report("waiting for exact-frame same-eye depth/motion guides");return pair;}
    try {
        if(!s.initialize(device,runtime_path)) {s.rejected(ngx_unavailable,frame,slot);return pair;}
    } catch(const std::exception& error) {
        s.rejected(resource_exception,frame,slot);invalidate();s.report(error.what());return pair;
    }
#if XRFB_HAS_DLSS_FG
    try {
        const unsigned eye=frame.slot_eyes[slot]==static_cast<unsigned>(FrameEye::right)?1:0,other=1-eye;
        const bool dlss_peripheral=settings.peripheral_method==static_cast<UINT>(FgPeripheralMethod::dlss);
        pair.custom_peripheral=!dlss_peripheral;
        auto format=static_cast<DXGI_FORMAT>(frame.format);
        if(format==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) format=DXGI_FORMAT_R8G8B8A8_UNORM;
        // BGRA has no typed UAV writes. The existing FH6 SDR path uses RGBA8
        // or RGB10; unsupported formats retain the last native stereo pair.
        if(format!=DXGI_FORMAT_R8G8B8A8_UNORM&&format!=DXGI_FORMAT_R10G10B10A2_UNORM) {
            s.rejected(unsupported_color,frame,slot);s.report("FG requires RGBA8 or RGB10 transport color");invalidate();return pair;
        }
        if(s.width!=frame.width||s.height!=frame.height||s.format!=format) {
            s.release_eyes();s.width=frame.width;s.height=frame.height;s.format=format;
            s.options=settings;s.percent=settings.percent;
            s.center_enabled=settings.sharp_center && layout.enabled();
            s.resample=s.percent<100 || settings.depth_bits==16 || settings.motion_bits==16;
            s.depth_format=settings.depth_bits==16?DXGI_FORMAT_R16_FLOAT:DXGI_FORMAT_R32_FLOAT;
            s.motion_format=settings.motion_bits==16?DXGI_FORMAT_R16G16_FLOAT:DXGI_FORMAT_R32G32_FLOAT;
            s.center_width=(std::max)(1U,static_cast<UINT>(std::round(s.width*settings.center_width)));
            s.center_height=(std::max)(1U,static_cast<UINT>(std::round(s.height*settings.center_height)));
            s.center_x=(s.width-s.center_width)/2;
            s.center_y=foveated_vertical_origin(s.height,s.center_height,settings.height_offset);
            s.center_output_width=(std::max)(1U,(s.center_width*settings.center_percent+50U)/100U);
            s.center_output_height=(std::max)(1U,(s.center_height*settings.center_percent+50U)/100U);
            s.center_guide_width=(std::max)(1U,static_cast<UINT>(std::round(g.width*static_cast<double>(s.center_width)/s.width*settings.center_percent/100.0)));
            s.center_guide_height=(std::max)(1U,static_cast<UINT>(std::round(g.height*static_cast<double>(s.center_height)/s.height*settings.center_percent/100.0)));
            s.fg_width=(std::max)(1U,(s.width*s.percent+50U)/100U);
            s.fg_height=(std::max)(1U,(s.height*s.percent+50U)/100U);
            s.source_guide_width=g.width;s.source_guide_height=g.height;
            s.guide_width=(std::max)(1U,(g.width*s.percent+50U)/100U);
            s.guide_height=(std::max)(1U,(g.height*s.percent+50U)/100U);
            std::ostringstream message;message<<"resolution "<<s.percent<<"% color="<<s.fg_width<<"x"<<s.fg_height
                <<" guides="<<s.guide_width<<"x"<<s.guide_height<<" output="<<s.width<<"x"<<s.height
                <<" center="<<s.center_enabled<<" centerSize="<<s.center_width<<"x"<<s.center_height
                <<" peripheralMethod="<<settings.peripheral_method
                <<" peripheralDepthBits="<<settings.depth_bits<<" peripheralMotionBits="<<settings.motion_bits;
            s.emit("AFR DLSS-FG: "+message.str());
        }
        s.options.transition_width=settings.transition_width;
        if(!depth||!motion) {s.rejected(missing_guides,frame,slot);invalidate();return pair;}
        const auto dd=depth->GetDesc(),md=motion->GetDesc();
        if(dd.Width!=g.width||dd.Height!=g.height||dd.Format!=DXGI_FORMAT_R32_FLOAT||
           md.Width!=g.width||md.Height!=g.height||md.Format!=DXGI_FORMAT_R32G32_FLOAT) {
            s.rejected(guide_resource_mismatch,frame,slot);invalidate();return pair;
        }
        auto& e=s.eyes[eye];auto& opposite=s.eyes[other];
        if(e.handle && (e.guide.width!=g.width||e.guide.height!=g.height)) {
            // Dynamic guide sizes are accepted by the feature, but force a
            // temporal reset so the previous image cannot use another grid.
            e.history=false;
            rejected|=guide_size_changed;
        }
        if(!e.color || !e.disable) {
            auto color=s.texture(format,false);
            auto disable=s.buffer(false);
            e.color=std::move(color);
            e.disable=std::move(disable);
            if(s.resample) {
                e.reduced_color=s.texture(format,true,s.fg_width,s.fg_height);
                e.reduced_depth=s.texture(s.depth_format,true,s.guide_width,s.guide_height);
                e.reduced_motion=s.texture(s.motion_format,true,s.guide_width,s.guide_height);
            }
            if(s.center_enabled) {
                auto& c=e.center;
                c.color=s.texture(format,true,s.center_output_width,s.center_output_height);
                c.depth=s.texture(DXGI_FORMAT_R32_FLOAT,true,s.center_guide_width,s.center_guide_height);
                c.motion=s.texture(DXGI_FORMAT_R32G32_FLOAT,true,s.center_guide_width,s.center_guide_height);
                c.disable=s.buffer(false);
            }
            if(!dlss_peripheral) {
                e.previous_context=s.texture(format,false,s.fg_width,s.fg_height);
                if(settings.peripheral_method==static_cast<UINT>(FgPeripheralMethod::bidirectional))
                    e.previous_depth=s.texture(s.depth_format,false,s.guide_width,s.guide_height);
            }
        }
        if(mfg4) {
            if(interpolation_index<1U || interpolation_index>3U) {invalidate();return pair;}
            // These images remain stable across the opposite-eye native render.
            // Each is a complete packed atlas, not an NGX scratch buffer.
            if(!e.mfg_atlas[0]) for(auto& image:e.mfg_atlas) {
                image=s.texture(format,true,layout.enabled()?layout.width:s.width,
                    layout.enabled()?layout.height:s.height);
                transition(commands,image.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
            }
            transport_output=e.mfg_atlas[interpolation_index-1U].Get();
        }
        if(dlss_peripheral && !e.handle) {
            if(++s.pairs<s.retry_after) {s.rejected(ngx_retry_backoff,frame,slot);return pair;}
            auto result=NVSDK_NGX_D3D12_AllocateParameters(&e.params);
            if(NVSDK_NGX_FAILED(result)) {s.rejected(ngx_feature_unavailable,frame,slot);s.report("NGX parameters unavailable",result);invalidate();return pair;}
            NVSDK_NGX_DLSSG_Create_Params create{};create.Width=s.fg_width;create.Height=s.fg_height;create.NativeBackbufferFormat=format;
            create.RenderWidth=s.guide_width;create.RenderHeight=s.guide_height;create.DynamicResolutionScaling=true;
            result=NGX_D3D12_CREATE_DLSSG(commands,1,1,&e.handle,e.params,&create);
            if(NVSDK_NGX_FAILED(result)||!e.handle) {
                s.rejected(ngx_feature_unavailable,frame,slot);s.report("NGX feature creation failed",result);s.retry_after=s.pairs+120;
                if(e.params) NVSDK_NGX_D3D12_DestroyParameters(e.params);e.params=nullptr;invalidate();return pair;
            }
        }
        auto& center=e.center;
        if(s.center_enabled && !center.handle && GetTickCount64()>=center.retry_after_ms) {
            auto result=NVSDK_NGX_D3D12_AllocateParameters(&center.params);
            if(!NVSDK_NGX_FAILED(result)) {
                NVSDK_NGX_DLSSG_Create_Params create{};create.Width=s.center_output_width;create.Height=s.center_output_height;
                create.NativeBackbufferFormat=format;create.RenderWidth=s.center_guide_width;create.RenderHeight=s.center_guide_height;
                create.DynamicResolutionScaling=true;
                result=NGX_D3D12_CREATE_DLSSG(commands,1,1,&center.handle,center.params,&create);
            }
            if(NVSDK_NGX_FAILED(result)||!center.handle) {
                s.report("center NGX feature creation failed; periphery retained",result);
                if(center.params) NVSDK_NGX_D3D12_DestroyParameters(center.params);center.params=nullptr;
                center.retry_after_ms=GetTickCount64()+2000;
            }
        }
        const auto old=e.metadata;const auto old_camera_qpc=e.camera_qpc;
        const bool continuous=e.history && !(g.flags&dlss_guide_reset) &&
            e.guide.history_generation==g.history_generation && e.guide.render_id+2==g.render_id &&
            e.guide.token_index+2==g.token_index && e.guide.width==g.width && e.guide.height==g.height;
        if(!e.history) rejected|=same_eye_warmup;
        else {
            if(e.guide.history_generation!=g.history_generation) rejected|=history_generation_changed;
            if(e.guide.render_id+2!=g.render_id) rejected|=same_eye_render_gap;
            if(e.guide.token_index+2!=g.token_index) rejected|=same_eye_token_gap;
            if(e.guide.width!=g.width||e.guide.height!=g.height) rejected|=guide_size_changed;
        }
        if(g.flags&dlss_guide_reset) rejected|=native_history_reset;
        // Native opposite eye is the intervening frame, never the next frame.
        bool middle=continuous&&opposite.history&&opposite.guide.render_id+1==g.render_id&&
            opposite.guide.token_index+1==g.token_index&&opposite.guide.history_generation==g.history_generation;
        if(continuous) {
            if(!opposite.history) rejected|=opposite_eye_warmup;
            else {
                if(opposite.guide.render_id+1!=g.render_id) rejected|=opposite_render_gap;
                if(opposite.guide.token_index+1!=g.token_index) rejected|=opposite_token_gap;
                if(opposite.guide.history_generation!=g.history_generation) rejected|=opposite_generation_mismatch;
            }
        }
        const auto now=frame.slot_camera_refresh_qpc[slot];
        if(middle && !mfg4) {
            // 2x NGX generates the midpoint of the same-eye endpoints. Compare
            // its skew from the intervening opposite eye with the actual native
            // fallback (current eye + opposite eye), rather than rejecting jitter
            // that still aligns the generated pair better than native AFR.
            if(!(old_camera_qpc<opposite.camera_qpc&&opposite.camera_qpc<now)) {middle=false;rejected|=timestamp_order;}
            else {
                const auto before=opposite.camera_qpc-old_camera_qpc,after=now-opposite.camera_qpc;
                const double generated_skew=0.5*std::abs(static_cast<double>(before)-static_cast<double>(after));
                middle=generated_skew<=static_cast<double>(after);
                if(!middle) rejected|=generated_timing_worse_than_native;
            }
        }
        transition(commands,source,D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(commands,e.color.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
        commands->CopyResource(e.color.Get(),source);
        transition(commands,source,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_PRESENT);
        transition(commands,e.color.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(commands,depth,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(commands,motion,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        bool direct=!dlss_peripheral || (transport_output && !s.direct_rejected && !mfg4);
        bool center_direct=transport_output && !s.center_direct_rejected && !mfg4;
        if(transport_output) {
            transition(commands,transport_output,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            target_uav=true;
        }
        if(dlss_peripheral && !direct && !e.generated) e.generated=s.texture(format,true,s.fg_width,s.fg_height);
        if(dlss_peripheral && !direct) transition(commands,e.generated.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transition(commands,e.disable.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if(s.resample) s.resize_inputs(commands,e,depth,motion,resize_heap);
        if(s.center_enabled && center.handle) s.resize_inputs(commands,e,depth,motion,resize_heap,true);
        NVSDK_NGX_D3D12_DLSSG_Eval_Params input{};
        input.pBackbuffer=s.resample?e.reduced_color.Get():e.color.Get();
        input.pDepth=s.resample?e.reduced_depth.Get():depth;
        input.pMVecs=s.resample?e.reduced_motion.Get():motion;
        input.pOutputInterpFrame=direct?transport_output:e.generated.Get();input.pOutputDisableInterpolation=e.disable.Get();
        NVSDK_NGX_DLSSG_Opt_Eval_Params opt{};
        opt.multiFrameCount=mfg4?3U:1U;
        opt.multiFrameIndex=mfg4?interpolation_index:1U;
        std::copy_n(g.view_to_clip,16,&opt.cameraViewToClip[0][0]);std::copy_n(g.clip_to_previous,16,&opt.clipToPrevClip[0][0]);
        Matrix4x4 projection{},previous{};std::copy_n(g.view_to_clip,16,projection.begin());std::copy_n(g.clip_to_previous,16,previous.begin());
        const auto inv_projection=invert_matrix4x4(projection),inv_previous=invert_matrix4x4(previous);
        if(!inv_projection||!inv_previous) {opt.reset=true;middle=false;rejected|=noninvertible_camera_matrix;}
        else {std::copy(inv_projection->begin(),inv_projection->end(),&opt.clipToCameraView[0][0]);
            std::copy(inv_previous->begin(),inv_previous->end(),&opt.prevClipToClip[0][0]);}
        for(unsigned i=0;i<4;++i) opt.clipToLensClip[i][i]=1;
        std::copy_n(g.position,3,opt.cameraPos);std::copy_n(g.right,3,opt.cameraRight);
        std::copy_n(g.up,3,opt.cameraUp);std::copy_n(g.forward,3,opt.cameraFwd);
        opt.cameraNear=g.camera_near;opt.cameraFar=g.camera_far;
        opt.cameraFOV=2*std::atan(1/std::abs(g.view_to_clip[5]));opt.cameraAspectRatio=std::abs(g.view_to_clip[5]/g.view_to_clip[0]);
        opt.mvecScale[0]=static_cast<float>(s.guide_width);opt.mvecScale[1]=static_cast<float>(s.guide_height);
        opt.jitterOffset[0]=g.jitter[0]*static_cast<float>(s.guide_width)/g.width;
        opt.jitterOffset[1]=g.jitter[1]*static_cast<float>(s.guide_height)/g.height;
        opt.depthInverted=(g.flags&dlss_guide_depth_inverted)!=0;opt.cameraMotionIncluded=(g.flags&dlss_guide_camera_motion)!=0;
        opt.motionVectorsDilated=(g.flags&dlss_guide_dilated)!=0;opt.motionVectorsInvalidValue=s.options.motion_bits==16?65504.0F:(std::numeric_limits<float>::max)();
        opt.reset=opt.reset||!continuous;opt.backbufferSubrectSize={s.fg_width,s.fg_height};
        opt.mvecsSubrectSize=opt.depthSubrectSize={s.guide_width,s.guide_height};opt.outputInterpSubrectSize={s.fg_width,s.fg_height};
        opt.outputInterpSubrectBase={0U,direct && layout.enabled()?layout.focus_height:0U};
        if(timestamps) commands->EndQuery(timestamps,D3D12_QUERY_TYPE_TIMESTAMP,first_query+1);
        auto result=NVSDK_NGX_Result_Success;
        if(dlss_peripheral) result=NGX_D3D12_EVALUATE_DLSSG(commands,e.handle,e.params,&input,&opt);
        else if(transport_output) s.generate_periphery(commands,e,input.pBackbuffer,input.pDepth,input.pMVecs,
            transport_output,peripheral_heap,layout,g,middle,alpha);
        if(dlss_peripheral && direct && NVSDK_NGX_FAILED(result)) {
            s.direct_rejected=true;direct=false;middle=false;
            s.report("shared atlas output rejected; retaining compact scratch selection",result);
            if(!e.generated) e.generated=s.texture(format,true,s.fg_width,s.fg_height);
            transition(commands,e.generated.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;
            barrier.UAV.pResource=transport_output;commands->ResourceBarrier(1,&barrier);
            barrier.UAV.pResource=e.disable.Get();commands->ResourceBarrier(1,&barrier);
            input.pOutputInterpFrame=e.generated.Get();opt.outputInterpSubrectBase={0U,0U};opt.reset=true;
            result=NGX_D3D12_EVALUATE_DLSSG(commands,e.handle,e.params,&input,&opt);
        }
        if(timestamps) commands->EndQuery(timestamps,D3D12_QUERY_TYPE_TIMESTAMP,first_query+2);
        pair.evaluated=true;
        if(NVSDK_NGX_FAILED(result)) rejected|=ngx_evaluation_failure;
        s.rejected(rejected,frame,slot);
        bool center_candidate=false;
        if(s.center_enabled && center.handle) {
            // Row-vector clip transform: center clip -> full clip -> previous full clip -> previous center clip.
            Matrix4x4 crop{};crop[0]=static_cast<float>(s.width)/s.center_width;
            crop[5]=static_cast<float>(s.height)/s.center_height;crop[10]=crop[15]=1;
            crop[12]=(static_cast<float>(s.width)-2.0F*s.center_x-s.center_width)/s.center_width;
            crop[13]=-(static_cast<float>(s.height)-2.0F*s.center_y-s.center_height)/s.center_height;
            const auto inverse_crop=invert_matrix4x4(crop);
            const auto center_projection=multiply_matrix4x4(projection,crop);
            const auto center_previous=multiply_matrix4x4(multiply_matrix4x4(*inverse_crop,previous),crop);
            const auto inverse_center_projection=invert_matrix4x4(center_projection);
            const auto inverse_center_previous=invert_matrix4x4(center_previous);
            if(inverse_center_projection && inverse_center_previous) {
                auto center_opt=opt;
                std::copy(center_projection.begin(),center_projection.end(),&center_opt.cameraViewToClip[0][0]);
                std::copy(inverse_center_projection->begin(),inverse_center_projection->end(),&center_opt.clipToCameraView[0][0]);
                std::copy(center_previous.begin(),center_previous.end(),&center_opt.clipToPrevClip[0][0]);
                std::copy(inverse_center_previous->begin(),inverse_center_previous->end(),&center_opt.prevClipToClip[0][0]);
                center_opt.cameraFOV=2*std::atan(1/std::abs(center_projection[5]));
                center_opt.cameraAspectRatio=std::abs(center_projection[5]/center_projection[0]);
                center_opt.mvecScale[0]=static_cast<float>(s.center_guide_width);
                center_opt.mvecScale[1]=static_cast<float>(s.center_guide_height);
                center_opt.jitterOffset[0]=g.jitter[0]*s.center_guide_width*s.width/(static_cast<float>(g.width)*s.center_width);
                center_opt.jitterOffset[1]=g.jitter[1]*s.center_guide_height*s.height/(static_cast<float>(g.height)*s.center_height);
                center_opt.motionVectorsInvalidValue=(std::numeric_limits<float>::max)();
                center_opt.backbufferSubrectSize=center_opt.outputInterpSubrectSize={s.center_output_width,s.center_output_height};
                center_opt.outputInterpSubrectBase={0U,0U};
                center_opt.mvecsSubrectSize=center_opt.depthSubrectSize={s.center_guide_width,s.center_guide_height};
                center_opt.reset=opt.reset||!center.history;
                NVSDK_NGX_D3D12_DLSSG_Eval_Params center_input{};
                center_input.pBackbuffer=center.color.Get();center_input.pDepth=center.depth.Get();center_input.pMVecs=center.motion.Get();
                if(!center_direct && !center.generated) center.generated=s.texture(format,true,s.center_output_width,s.center_output_height);
                center_input.pOutputInterpFrame=center_direct?transport_output:center.generated.Get();center_input.pOutputDisableInterpolation=center.disable.Get();
                if(!center_direct) transition(commands,center.generated.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                if(transport_output) {
                    D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    barrier.UAV.pResource=transport_output;commands->ResourceBarrier(1,&barrier);
                }
                transition(commands,center.disable.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                if(timestamps) commands->EndQuery(timestamps,D3D12_QUERY_TYPE_TIMESTAMP,first_query+3);
                auto center_result=NGX_D3D12_EVALUATE_DLSSG(commands,center.handle,center.params,&center_input,&center_opt);
                if(center_direct && NVSDK_NGX_FAILED(center_result)) {
                    s.center_direct_rejected=true;center_direct=false;center.history=false;
                    s.report("shared center output rejected; retaining compact center scratch",center_result);
                    if(!center.generated) center.generated=s.texture(format,true,s.center_output_width,s.center_output_height);
                    transition(commands,center.generated.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    barrier.UAV.pResource=transport_output;commands->ResourceBarrier(1,&barrier);
                    barrier.UAV.pResource=center.disable.Get();commands->ResourceBarrier(1,&barrier);
                    center_input.pOutputInterpFrame=center.generated.Get();center_opt.reset=true;
                    center_result=NGX_D3D12_EVALUATE_DLSSG(commands,center.handle,center.params,&center_input,&center_opt);
                }
                if(timestamps) commands->EndQuery(timestamps,D3D12_QUERY_TYPE_TIMESTAMP,first_query+4);
                pair.center_evaluated=true;
                center_candidate=middle && center.history && !NVSDK_NGX_FAILED(center_result);
                center.history=!NVSDK_NGX_FAILED(center_result);
                if(!center.history) s.report("center NGX evaluation failed; periphery retained",center_result);
                if(!center_direct) transition(commands,center.generated.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON);
                transition(commands,center.disable.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
                if(decision_readback) commands->CopyBufferRegion(decision_readback,decision_offset+4,center.disable.Get(),0,4);
                transition(commands,center.disable.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
            } else {center.history=false;s.report("center camera matrix invalid; periphery retained");}
            for(auto* resource:{center.color.Get(),center.depth.Get(),center.motion.Get()})
                transition(commands,resource,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
        }
        pair.center_candidate=center_candidate;
        if(s.center_enabled) {pair.center_width=s.center_output_width;pair.center_height=s.center_output_height;}
        // The current endpoint becomes the next same-eye history only after
        // interpolation has finished reading the old context. Busy transport
        // slots still advance this history, exactly like the NGX histories.
        if(!dlss_peripheral && last_phase) s.save_peripheral_history(commands,e,input.pBackbuffer,input.pDepth);
        if(s.resample) for(auto* resource:{e.reduced_color.Get(),e.reduced_depth.Get(),e.reduced_motion.Get()})
            transition(commands,resource,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
        transition(commands,depth,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
        transition(commands,motion,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
        if(transport_output) s.select_output(commands,e,transport_output,selection_heap,layout,
            middle && !NVSDK_NGX_FAILED(result),center_candidate,direct,center_direct);
        if(!direct) transition(commands,e.generated.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON);
        transition(commands,e.disable.Get(),transport_output ?
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        if(decision_readback) commands->CopyBufferRegion(decision_readback,decision_offset,e.disable.Get(),0,4);
        transition(commands,e.disable.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
        transition(commands,e.color.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
        if(transport_output) {
            transition(commands,transport_output,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_DEST);
            target_uav=false;
        }
        if(last_phase) {e.guide=g;e.metadata=metadata(frame,slot);e.camera_qpc=now;e.history=!NVSDK_NGX_FAILED(result);}
        if(NVSDK_NGX_FAILED(result)) {invalidate();s.report("NGX evaluation failed",result);middle=false;}
        pair.ready=opposite.color && opposite.metadata.render!=0 &&
            (std::max)(frame.slot_camera_render_ids[slot],opposite.metadata.render)-(std::min)(frame.slot_camera_render_ids[slot],opposite.metadata.render)==1;
        if(pair.ready) {
            pair.native_textures={s.eyes[0].color.Get(),s.eyes[1].color.Get()};
            pair.native_eyes={s.eyes[0].metadata,s.eyes[1].metadata};
            pair.native_eyes[eye]=metadata(frame,slot);
            pair.textures=pair.native_textures;pair.eyes=pair.native_eyes;
            const float feather=(std::min)(settings.transition_width*static_cast<float>((std::min)(s.width,s.height)),
                static_cast<float>((std::min)(s.center_width,s.center_height))*0.5F);
            const FrameOutputRegion native{layout.focus_width,layout.focus_height,
                layout.enabled()?layout.context_width:s.width,layout.enabled()?layout.context_height:s.height,
                layout.enabled()?layout.focus_height:0U,feather};
            pair.native_regions={native,native};pair.output_regions=pair.native_regions;
        }
        pair.direct_output=direct && (!center_candidate || center_direct);
        pair.candidate=middle;
        if(middle) {
            s.failure_logged=false;
            pair.textures[eye]=transport_output;pair.textures[other]=opposite.color.Get();
            pair.output_regions[eye]={center_candidate?s.center_output_width:0U,center_candidate?s.center_output_height:0U,
                s.fg_width,s.fg_height,layout.enabled()?layout.focus_height:0U,pair.native_regions[eye].feather_pixels};
            pair.eyes[other]=opposite.metadata;pair.eyes[eye]=metadata(frame,slot);
            pair.native_textures[eye]=e.color.Get();pair.native_textures[other]=opposite.color.Get();
            pair.native_eyes[eye]=metadata(frame,slot);pair.native_eyes[other]=opposite.metadata;
            pair.eyes[eye].render=opposite.metadata.render;pair.eyes[eye].capture_qpc=opposite.metadata.capture_qpc;
            pair.eyes[eye].camera_refresh_qpc=opposite.metadata.camera_refresh_qpc;
            pair.eyes[eye].orientation=interpolate_orientation(old.orientation,pair.native_eyes[eye].orientation,alpha);
            pair.eyes[eye].full_orientation=interpolate_orientation(old.full_orientation,pair.native_eyes[eye].full_orientation,alpha);
        }
    } catch(const std::exception& error) {
        if(target_uav) transition(commands,transport_output,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_DEST);
        s.rejected(resource_exception,frame,slot);invalidate();s.report(error.what());
    }
#else
    (void)settings;(void)resize_heap;
    (void)transport_output;(void)layout;(void)selection_heap;(void)peripheral_heap;(void)target_uav;
    (void)commands;(void)source;(void)depth;(void)motion;(void)decision_readback;(void)timestamps;(void)first_query;
#endif
    return pair;
}
bool AfrDlssFg::needs_reset(UINT width,UINT height,UINT guide_width,UINT guide_height,const FoveatedFgSettings& options) const noexcept {
    const auto& s=*state_;
    return s.width && (s.width!=width || s.height!=height || s.source_guide_width!=guide_width ||
        s.source_guide_height!=guide_height || s.percent!=options.percent ||
        s.options.center_percent!=options.center_percent || s.options.sharp_center!=options.sharp_center || s.options.center_width!=options.center_width ||
        s.options.peripheral_method!=options.peripheral_method || s.options.multiplier!=options.multiplier ||
        s.options.center_height!=options.center_height || s.options.height_offset!=options.height_offset ||
        s.options.depth_bits!=options.depth_bits || s.options.motion_bits!=options.motion_bits);
}
std::uint64_t AfrDlssFg::private_output_bytes() const noexcept {
    if(!state_->device) return 0;
    std::uint64_t bytes{};
    for(const auto& eye:state_->eyes) for(auto* resource:{eye.generated.Get(),eye.center.generated.Get(),
        eye.mfg_atlas[0].Get(),eye.mfg_atlas[1].Get(),eye.mfg_atlas[2].Get()}) {
        if(resource) {
            const auto desc=resource->GetDesc();
            bytes+=state_->device->GetResourceAllocationInfo(0,1,&desc).SizeInBytes;
        }
    }
    return bytes;
}
void AfrDlssFg::set_log_sink(void (*sink)(const char*) noexcept) {state_->log_sink=sink;}
std::uint64_t AfrDlssFg::peripheral_history_bytes() const noexcept {
    if(!state_->device) return 0;
    std::uint64_t bytes{};
    for(const auto& eye:state_->eyes) for(auto* resource:{eye.previous_context.Get(),eye.previous_depth.Get()}) {
        if(resource) {
            const auto desc=resource->GetDesc();
            bytes+=state_->device->GetResourceAllocationInfo(0,1,&desc).SizeInBytes;
        }
    }
    return bytes;
}
} // namespace xrfb::afr_fg

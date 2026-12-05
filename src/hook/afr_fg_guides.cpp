#include "afr_fg_guides.hpp"
#include "xrfb/runtime_settings.hpp"
#include "afr_fg_guides_shader.hpp"
#include <d3dcompiler.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

namespace xrfb::afr_fg {
namespace {
using Microsoft::WRL::ComPtr;
std::uint64_t guide_qpc() noexcept {
    LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
    return static_cast<std::uint64_t>(now.QuadPart);
}
struct Capture {
    Input input{};
    ComPtr<ID3D12Resource> depth, motion, source_depth, source_motion;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Fence> ready_fence, retired_fence;
    ID3D12CommandList* recorded{};
    std::uint64_t signal{}, ready{}, retired{}, signal_submit_qpc{};
    ID3D12CommandQueue* signal_queue{}; // identity only; never dereferenced after callback
    unsigned signal_queue_type{};
    bool valid{}, publishing{};
};
struct State {
    std::mutex mutex;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    std::array<Capture,4> captures{};
    std::array<Input,2> previous{};
    std::size_t next{};
} state;
void transition(ID3D12GraphicsCommandList* commands, ID3D12Resource* resource,
                D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    if(from == to) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition={resource,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,from,to};
    commands->ResourceBarrier(1,&b);
}
bool texture(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format,
             bool shared, ComPtr<ID3D12Resource>& output) {
    D3D12_HEAP_PROPERTIES heap{}; heap.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width=width; d.Height=height;
    d.DepthOrArraySize=1; d.MipLevels=1; d.Format=format; d.SampleDesc.Count=1;
    d.Flags=shared ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return SUCCEEDED(device->CreateCommittedResource(&heap,shared ? D3D12_HEAP_FLAG_SHARED : D3D12_HEAP_FLAG_NONE,
        &d,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&output)));
}
bool initialize(ID3D12Device* device) {
    if(state.device) return state.device.Get()==device && state.pipeline;
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0]={D3D12_DESCRIPTOR_RANGE_TYPE_SRV,2,0,0,0};
    ranges[1]={D3D12_DESCRIPTOR_RANGE_TYPE_UAV,2,0,0,0};
    D3D12_ROOT_PARAMETER p[3]{};
    for(unsigned i=0;i<2;++i) { p[i].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[i].DescriptorTable={1,&ranges[i]}; }
    p[2].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; p[2].Constants={0,0,13};
    D3D12_ROOT_SIGNATURE_DESC desc{3,p,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob,error;
    if(FAILED(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&blob,&error)) ||
       FAILED(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&state.root)))) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC ps{};
    ps.pRootSignature=state.root.Get(); ps.CS={xrfb_afr_fg_guides_shader,sizeof(xrfb_afr_fg_guides_shader)};
    if(FAILED(device->CreateComputePipelineState(&ps,IID_PPV_ARGS(&state.pipeline)))) return false;
    state.device=device;
    return true;
}
DXGI_FORMAT depth_format(DXGI_FORMAT f) {
    // Match the native stereo DLSS depth SRV. FH6 uses R32G8X24_TYPELESS;
    // exposing only plane 0 makes Texture2D<float> read depth, never stencil.
    switch(f) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    default: return f;
    }
}
bool supported(const afw::Input& g) {
    const auto valid=[](ID3D12Resource* r,const D3D12_BOX& b) {
        if(!r) return false;
        const auto d=r->GetDesc();
        return d.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.SampleDesc.Count==1 &&
            d.DepthOrArraySize==1 && b.front==0 && b.back==1 && b.right>b.left &&
            b.bottom>b.top && b.right<=d.Width && b.bottom<=d.Height &&
            (d.Flags&D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)==0;
    };
    if(!valid(g.depth,g.depth_region)||!valid(g.motion,g.motion_region)) return false;
    const auto d=depth_format(g.depth->GetDesc().Format), m=g.motion->GetDesc().Format;
    return (d==DXGI_FORMAT_R32_FLOAT||d==DXGI_FORMAT_R16_UNORM||
            d==DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS||d==DXGI_FORMAT_R24_UNORM_X8_TYPELESS) &&
        (m==DXGI_FORMAT_R16G16_FLOAT||m==DXGI_FORMAT_R32G32_FLOAT||m==DXGI_FORMAT_R16G16_TYPELESS||m==DXGI_FORMAT_R32G32_TYPELESS);
}
}

bool capture(ID3D12GraphicsCommandList* commands,const Input& in,
             ID3D12QueryHeap* timestamp_heap, UINT timestamp_index) noexcept {
    try {
        std::lock_guard lock(state.mutex);
        const auto& g=in.guides;
        if(!commands||!g.token.valid||g.eye>1||!g.same_eye_motion||!supported(g)) return false;
        if(!std::isfinite(g.motion_scale[0])||!std::isfinite(g.motion_scale[1])) return false;
        ComPtr<ID3D12Device> device;
        if(FAILED(commands->GetDevice(IID_PPV_ARGS(&device)))||!initialize(device.Get())) return false;
        for(std::size_t attempt=0;attempt<state.captures.size();++attempt) {
            auto& c=state.captures[state.next++%state.captures.size()];
            if(c.recorded || c.publishing) continue;
            if(c.ready_fence && (c.ready_fence->GetCompletedValue()==UINT64_MAX || c.ready_fence->GetCompletedValue()<c.ready)) continue;
            if(c.retired_fence && (c.retired_fence->GetCompletedValue()==UINT64_MAX || c.retired_fence->GetCompletedValue()<c.retired)) continue;
            const UINT w=g.depth_region.right-g.depth_region.left,h=g.depth_region.bottom-g.depth_region.top;
            if(!c.depth || !c.motion || c.depth->GetDesc().Width!=w || c.depth->GetDesc().Height!=h) {
                ComPtr<ID3D12Resource> depth,motion;
                if(!texture(device.Get(),w,h,DXGI_FORMAT_R32_FLOAT,false,depth)||
                   !texture(device.Get(),w,h,DXGI_FORMAT_R32G32_FLOAT,false,motion)) return false;
                c.depth=std::move(depth);c.motion=std::move(motion);
            }
            if(!c.ready_fence && FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&c.ready_fence)))) return false;
            if(!c.heap) {
                D3D12_DESCRIPTOR_HEAP_DESC d{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,4,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
                if(FAILED(device->CreateDescriptorHeap(&d,IID_PPV_ARGS(&c.heap)))) return false;
            }
            const auto increment=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            auto cpu=c.heap->GetCPUDescriptorHandleForHeapStart();
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{}; srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srv.Texture2D.MipLevels=1;
            srv.Format=depth_format(g.depth->GetDesc().Format); device->CreateShaderResourceView(g.depth,&srv,cpu);
            cpu.ptr+=increment; srv.Format=g.motion->GetDesc().Format;
            if(srv.Format==DXGI_FORMAT_R16G16_TYPELESS) srv.Format=DXGI_FORMAT_R16G16_FLOAT;
            if(srv.Format==DXGI_FORMAT_R32G32_TYPELESS) srv.Format=DXGI_FORMAT_R32G32_FLOAT;
            device->CreateShaderResourceView(g.motion,&srv,cpu);
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{}; uav.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
            cpu.ptr+=increment; uav.Format=DXGI_FORMAT_R32_FLOAT; device->CreateUnorderedAccessView(c.depth.Get(),nullptr,&uav,cpu);
            cpu.ptr+=increment; uav.Format=DXGI_FORMAT_R32G32_FLOAT; device->CreateUnorderedAccessView(c.motion.Get(),nullptr,&uav,cpu);
            struct Params { UINT size[2],depth_origin[2],motion_origin[2],motion_size[2]; float scale[2],correction[2],invalid; } p{};
            p.size[0]=w;p.size[1]=h;p.depth_origin[0]=g.depth_region.left;p.depth_origin[1]=g.depth_region.top;
            p.motion_origin[0]=g.motion_region.left;p.motion_origin[1]=g.motion_region.top;
            p.motion_size[0]=g.motion_region.right-g.motion_region.left;p.motion_size[1]=g.motion_region.bottom-g.motion_region.top;
            std::copy(g.motion_scale.begin(),g.motion_scale.end(),p.scale); p.invalid=in.invalid_motion;
            const auto& previous=state.previous[g.eye].guides;
            const bool continuous=previous.token.valid && previous.render_id+2==g.render_id &&
                previous.token.index+2==g.token.index && previous.history_generation==g.history_generation && !g.reset;
            if(in.motion_jittered && continuous) for(unsigned i=0;i<2;++i)
                p.correction[i]=(previous.jitter[i]-g.jitter[i])/static_cast<float>(p.motion_size[i]);
            c.input=in; c.input.guides.reset=g.reset||!continuous;
            state.previous[g.eye]=in;
            transition(commands,g.depth,g.depth_state,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(commands,g.motion,g.motion_state,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(commands,c.depth.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            transition(commands,c.motion.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ID3D12DescriptorHeap* heaps[]={c.heap.Get()}; commands->SetDescriptorHeaps(1,heaps);
            commands->SetComputeRootSignature(state.root.Get());commands->SetPipelineState(state.pipeline.Get());
            auto gpu=c.heap->GetGPUDescriptorHandleForHeapStart();commands->SetComputeRootDescriptorTable(0,gpu);
            gpu.ptr+=2ULL*increment;commands->SetComputeRootDescriptorTable(1,gpu);
            commands->SetComputeRoot32BitConstants(2,13,&p,0); commands->Dispatch((w+7)/8,(h+7)/8,1);
            transition(commands,c.depth.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON);
            transition(commands,c.motion.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON);
            transition(commands,g.depth,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,g.depth_state);
            transition(commands,g.motion,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,g.motion_state);
            if (timestamp_heap) commands->EndQuery(
                timestamp_heap, D3D12_QUERY_TYPE_TIMESTAMP, timestamp_index);
            c.source_depth=g.depth;c.source_motion=g.motion;
            c.recorded=commands;c.ready=0;c.retired=0;c.retired_fence.Reset();c.valid=true;
            return true;
        }
    } catch(...) {}
    return false;
}
void notify_submission(ID3D12CommandQueue* queue,UINT count,ID3D12CommandList* const* lists) noexcept {
    std::lock_guard lock(state.mutex);
    if(!queue||!lists) return;
    for(auto& c:state.captures) for(UINT i=0;c.recorded&&i<count;++i) if(c.recorded==lists[i]) {
        const auto value=++c.signal;
        const bool signaled=SUCCEEDED(queue->Signal(c.ready_fence.Get(),value));
        c.valid=c.valid&&signaled;
        if(performance_diagnostics_enabled()) {
            c.signal_submit_qpc=guide_qpc();
            c.signal_queue=queue;
            c.signal_queue_type=static_cast<unsigned>(queue->GetDesc().Type);
        }
        c.ready=value;c.recorded=nullptr;break;
    }
}
void retire_completed() noexcept {
    std::lock_guard lock(state.mutex);
    state.previous={};
    for(auto& c:state.captures) {
        if(c.recorded || c.publishing) continue;
        const auto complete=[](ID3D12Fence* fence,std::uint64_t value) {
            if(!fence) return true;
            const auto done=fence->GetCompletedValue();
            return done!=UINT64_MAX && done>=value;
        };
        if(complete(c.ready_fence.Get(),c.ready) && complete(c.retired_fence.Get(),c.retired)) c={};
    }
}
bool acquire(ID3D12CommandQueue* queue,dlss::FrameTokenIdentity token,
    std::uint64_t render,std::uint64_t sequence,std::uint32_t eye,GuideLease& lease) noexcept {
    lease={};
    std::lock_guard lock(state.mutex);
    if(!queue||!token.valid) return false;
    for(std::size_t i=0;i<state.captures.size();++i) {
        auto& c=state.captures[i];const auto& g=c.input.guides;
        if(!c.valid||c.recorded||c.publishing||!c.ready||g.token.pointer!=token.pointer||g.token.index!=token.index||
            g.render_id!=render||g.camera_sequence!=sequence||g.eye!=eye) continue;
        // Queue::Wait only enqueues a GPU dependency. Check its state at
        // enqueue time; when producer == consumer queue and the earlier Signal
        // was queued successfully, this dependency cannot create an extra
        // cross-queue stall (the producer work itself can still be backlogged).
        auto& timing=lease.wait_timing;
        if(performance_diagnostics_enabled()) {
        timing.ready_value=c.ready;
        timing.signal_submit_qpc=c.signal_submit_qpc;
        timing.completed_at_wait=c.ready_fence->GetCompletedValue();
        timing.fence_invalid=timing.completed_at_wait==UINT64_MAX;
        timing.fence_pending=!timing.fence_invalid && timing.completed_at_wait<c.ready;
        timing.same_queue=c.signal_queue==queue;
        timing.producer_queue_type=c.signal_queue_type;
        timing.consumer_queue_type=static_cast<unsigned>(queue->GetDesc().Type);
        timing.wait_request_qpc=guide_qpc();
        }
        if(FAILED(queue->Wait(c.ready_fence.Get(),c.ready))) return false;
        if(performance_diagnostics_enabled()) timing.wait_return_qpc=guide_qpc();
        lease.ready_fence=c.ready_fence;
        lease.index=i;lease.depth=c.depth;lease.motion=c.motion;
        auto& metadata=lease.metadata;const auto d=c.depth->GetDesc();
        metadata.history_generation=g.history_generation;metadata.render_id=g.render_id;
        metadata.token_index=g.token.index;metadata.width=static_cast<UINT>(d.Width);metadata.height=d.Height;
        metadata.flags=dlss_guide_valid|(g.reset?dlss_guide_reset:0)|(g.depth_inverted?dlss_guide_depth_inverted:0)|
            (g.camera_motion_included?dlss_guide_camera_motion:0)|(c.input.motion_dilated?dlss_guide_dilated:0);
        std::copy(g.jitter.begin(),g.jitter.end(),metadata.jitter);
        std::copy(g.view_to_clip.begin(),g.view_to_clip.end(),metadata.view_to_clip);
        std::copy(c.input.clip_to_previous.begin(),c.input.clip_to_previous.end(),metadata.clip_to_previous);
        std::copy(g.position.begin(),g.position.end(),metadata.position);std::copy(g.right.begin(),g.right.end(),metadata.right);
        std::copy(g.up.begin(),g.up.end(),metadata.up);std::copy(g.forward.begin(),g.forward.end(),metadata.forward);
        metadata.camera_near=c.input.camera_near;metadata.camera_far=c.input.camera_far;
        c.publishing=true;return true;
    }
    return false;
}
void finish(GuideLease& lease,ID3D12Fence* fence,std::uint64_t value) noexcept {
    std::lock_guard lock(state.mutex);
    if(lease.index<state.captures.size()) {
        auto& c=state.captures[lease.index];c.retired_fence=fence;c.retired=value;c.publishing=false;
    }
    lease={};
}
void cancel(GuideLease& lease) noexcept {
    std::lock_guard lock(state.mutex);
    if(lease.index<state.captures.size()) state.captures[lease.index].publishing=false;
    lease={};
}
} // namespace xrfb::afr_fg

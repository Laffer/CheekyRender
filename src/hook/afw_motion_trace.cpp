#include "afw_motion_trace.hpp"
#if XRFB_NATIVE_MOTION_TRACE
#include <DirectXMath.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace xrfb::afw::motion_trace {
namespace {
using Microsoft::WRL::ComPtr;
using namespace DirectX;
constexpr UINT columns = 32, rows = 18, samples = columns * rows;
struct Sample { float u, v, depth, raw_x, raw_y; };
constexpr UINT bytes = samples * sizeof(Sample);
DXGI_FORMAT depth_view_format(const DXGI_FORMAT resource_format) noexcept {
    // FH6's native depth is R32G8X24_TYPELESS (19), with separate depth and
    // stencil planes. AFW's private copy retains that format. Read only plane
    // zero through its compatible depth SRV; never reinterpret it as R32_FLOAT.
    switch (resource_format) {
    case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}
struct Camera { Input input{}; XMFLOAT4X4 vp{}; bool valid{}; };
struct Slot {
    ComPtr<ID3D12Resource> output, readback;
    Camera camera{}, previous{}, same_eye{};
    std::uint64_t sequence{}, qpc{}, ready{};
    bool pending{}, busy{};
    UINT depth_width{}, depth_height{}, motion_width{}, motion_height{};
};
struct State {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12DescriptorHeap> heap;
    std::array<Slot, 8> slots{};
    std::array<Camera, 2> eyes{};
    Camera last{};
    Slot* pending{};
    HANDLE file{INVALID_HANDLE_VALUE}, frames{INVALID_HANDLE_VALUE};
    UINT stride{};
    std::uint64_t start{}, frequency{}, sequence{}, visits{}, skipped{}, written{};
    bool attempted{}, ended{}, failed{};
    dlss::LogSink log{};
} state;

constexpr char shader[] = R"(
Texture2D<float> Depth : register(t0);
Texture2D<float2> Motion : register(t1);
struct Sample { float u; float v; float depth; float raw_x; float raw_y; };
RWStructuredBuffer<Sample> Output : register(u0);
[numthreads(32,1,1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= 576) return;
    uint dw, dh, mw, mh;
    Depth.GetDimensions(dw,dh); Motion.GetDimensions(mw,mh);
    uint2 grid = uint2(tid.x % 32,tid.x / 32);
    float2 center = (float2(grid)+0.5)/float2(32,18);
    uint2 dp = min(uint2(center*float2(dw,dh)),uint2(dw-1,dh-1));
    float2 uv = (float2(dp)+0.5)/float2(dw,dh);
    uint2 mp = min(uint2(uv*float2(mw,mh)),uint2(mw-1,mh-1));
    float2 motion = Motion.Load(int3(mp,0));
    Sample s; s.u=uv.x; s.v=uv.y; s.depth=Depth.Load(int3(dp,0));
    s.raw_x=motion.x; s.raw_y=motion.y; Output[tid.x]=s;
})";

std::uint64_t ticks() noexcept {
    LARGE_INTEGER q{}; QueryPerformanceCounter(&q); return static_cast<std::uint64_t>(q.QuadPart);
}
void write(HANDLE file, const std::string& text) noexcept {
    if (file == INVALID_HANDLE_VALUE || state.failed) return;
    DWORD done{};
    if (!WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &done, nullptr) || done != text.size())
        state.failed = true;
}
void barrier(ID3D12GraphicsCommandList* commands, ID3D12Resource* resource,
             D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    commands->ResourceBarrier(1, &b);
}
Camera camera(const Input& input) noexcept {
    Camera result{}; result.input = input;
    const float z = input.view_to_clip[11] < 0 ? -1.0F : 1.0F;
    const XMFLOAT4X4 pose{
        input.right[0], input.right[1], input.right[2], 0,
        input.up[0], input.up[1], input.up[2], 0,
        z*input.forward[0], z*input.forward[1], z*input.forward[2], 0,
        input.position[0], input.position[1], input.position[2], 1};
    XMFLOAT4X4 projection{}; std::memcpy(&projection, input.view_to_clip.data(), 64);
    XMStoreFloat4x4(&result.vp, XMMatrixMultiply(XMMatrixInverse(nullptr, XMLoadFloat4x4(&pose)),
                                               XMLoadFloat4x4(&projection)));
    result.valid = true; return result;
}
bool predecessor(const Camera& previous, const Input& input, const unsigned interval) noexcept {
    return previous.valid && !input.reset && !previous.input.reset &&
        previous.input.history_generation == input.history_generation &&
        previous.input.render_id + interval == input.render_id &&
        previous.input.token.valid && input.token.valid &&
        previous.input.token.index + interval == input.token.index &&
        previous.input.eye == (interval == 2 ? input.eye : 1U-input.eye);
}
std::array<float, 2> prediction(FXMVECTOR world, const Camera& target, const Sample& sample) noexcept {
    if (!target.valid) return {NAN, NAN};
    XMFLOAT4 clip{}; XMStoreFloat4(&clip, XMVector4Transform(world, XMLoadFloat4x4(&target.vp)));
    if (!std::isfinite(clip.w) || clip.w <= 1.0e-6F) return {NAN, NAN};
    return {0.5F*clip.x/clip.w+0.5F-sample.u, 0.5F-0.5F*clip.y/clip.w-sample.v};
}
void frame(const Slot& slot) {
    const auto& input = slot.camera.input;
    char line[768]{};
    std::snprintf(line, sizeof(line), "%llu,%llu,%llX,%u,%llu,%llu,%u,%llu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%.9g,%.9g,%.9g,%.9g",
        slot.sequence,slot.qpc,input.token.pointer,input.token.index,input.render_id,input.camera_sequence,
        input.eye,input.history_generation,input.reset?1U:0U,input.same_eye_motion?1U:0U,
        input.camera_motion_included?1U:0U,slot.previous.valid?1U:0U,slot.same_eye.valid?1U:0U,
        slot.depth_width,slot.depth_height,slot.motion_width,slot.motion_height,
        input.motion_scale[0],input.motion_scale[1],input.jitter[0],input.jitter[1]);
    std::string text{line};
    // Camera matrices permit independent offline checks. Predictions below use
    // nominal unjittered UV; raw depth/jitter remain available to refine them.
    for (const auto* c : {&slot.camera, &slot.previous, &slot.same_eye}) {
        const float* values = &c->vp._11;
        for (UINT i=0; i<16; ++i) { std::snprintf(line,sizeof(line),",%.9g",values[i]); text += line; }
    }
    text += '\n'; write(state.frames,text);
}
bool initialize(ID3D12GraphicsCommandList* commands, ID3D12Fence* fence, dlss::LogSink log) {
    if (state.attempted) return state.pipeline && !state.failed;
    state.attempted = true; state.log = log;
    if (FAILED(commands->GetDevice(IID_PPV_ARGS(&state.device)))) return false;
    state.fence = fence;
    ComPtr<ID3DBlob> code, error, signature;
    if (FAILED(D3DCompile(shader,sizeof(shader)-1,nullptr,nullptr,nullptr,"main","cs_5_1",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&error))) return false;
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,2,0,0,0};
    ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,0,0,0};
    D3D12_ROOT_PARAMETER parameters[2]{};
    for (UINT i=0; i<2; ++i) {
        parameters[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[i].DescriptorTable = {1,&ranges[i]};
        parameters[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_ROOT_SIGNATURE_DESC root{2,parameters,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&root,D3D_ROOT_SIGNATURE_VERSION_1,&signature,&error)) ||
        FAILED(state.device->CreateRootSignature(0,signature->GetBufferPointer(),signature->GetBufferSize(),
                                                 IID_PPV_ARGS(&state.root)))) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso{}; pso.pRootSignature = state.root.Get();
    pso.CS = {code->GetBufferPointer(),code->GetBufferSize()};
    if (FAILED(state.device->CreateComputePipelineState(&pso,IID_PPV_ARGS(&state.pipeline)))) return false;
    D3D12_DESCRIPTOR_HEAP_DESC heap{}; heap.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap.NumDescriptors=3*static_cast<UINT>(state.slots.size()); heap.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(state.device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&state.heap)))) return false;
    state.stride=state.device->GetDescriptorHandleIncrementSize(heap.Type);
    D3D12_RESOURCE_DESC buffer{}; buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width=bytes; buffer.Height=buffer.DepthOrArraySize=buffer.MipLevels=1;
    buffer.SampleDesc.Count=1; buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for (auto& slot:state.slots) {
        D3D12_HEAP_PROPERTIES props{}; props.Type=D3D12_HEAP_TYPE_DEFAULT;
        buffer.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(state.device->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&buffer,
            D3D12_RESOURCE_STATE_COPY_SOURCE,nullptr,IID_PPV_ARGS(&slot.output)))) return false;
        props.Type=D3D12_HEAP_TYPE_READBACK; buffer.Flags=D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(state.device->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&buffer,
            D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&slot.readback)))) return false;
    }
    wchar_t directory[32768]{}, path[32768]{};
    const auto length=GetEnvironmentVariableW(L"LOCALAPPDATA",directory,static_cast<DWORD>(std::size(directory)));
    if (!length || length >= std::size(directory)) return false;
    swprintf_s(path,L"%s\\CheekyRender\\Logs\\fh6-%lu-native-motion.csv",directory,GetCurrentProcessId());
    state.file=CreateFileW(path,GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    swprintf_s(path,L"%s\\CheekyRender\\Logs\\fh6-%lu-native-motion-frames.csv",directory,GetCurrentProcessId());
    state.frames=CreateFileW(path,GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (state.file==INVALID_HANDLE_VALUE || state.frames==INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER frequency{}; QueryPerformanceFrequency(&frequency); state.frequency=frequency.QuadPart;
    state.start=ticks();
    write(state.file,"# AFW native-motion v2; 8 seconds; 32x18 grid every third AFW output; nominal unjittered camera predictions\nsequence,cell,u,v,depth,raw_x,raw_y,motion_u,motion_v,camera_n1_u,camera_n1_v,camera_n2_u,camera_n2_v\n");
    std::string header="# AFW native-motion frames v2; qpcFrequency="+std::to_string(state.frequency)+"\nsequence,qpc,token_pointer,token,render,camera_sequence,eye,generation,reset,same_eye_motion,camera_motion_included,n1_valid,n2_valid,depth_width,depth_height,motion_width,motion_height,scale_x,scale_y,jitter_x,jitter_y";
    for (const char* prefix:{"current","n1","n2"}) for (UINT i=0;i<16;++i)
        header+=","+std::string(prefix)+"_vp"+std::to_string(i);
    write(state.frames,header+"\n");
    if (log) log("Native-motion trace armed: 8 seconds, sparse GPU guide readback, repair unchanged");
    return true;
}
} // namespace

static void drain_impl() {
    if (!state.fence || state.failed) return;
    const auto completed=state.fence->GetCompletedValue();
    if (completed==UINT64_MAX) { state.failed=true; return; }
    bool busy{};
    for (auto& slot:state.slots) {
        if (!slot.busy) continue;
        if (slot.pending || !slot.ready || completed < slot.ready) { busy=true; continue; }
        void* mapped{}; const D3D12_RANGE range{0,bytes};
        if (FAILED(slot.readback->Map(0,&range,&mapped))) {
            state.failed=true; return;
        }
        const auto* data=static_cast<const Sample*>(mapped);
        const auto inverse=XMMatrixInverse(nullptr,XMLoadFloat4x4(&slot.camera.vp));
        std::string text; text.reserve(samples*180);
        char line[512]{};
        for (UINT i=0;i<samples;++i) {
            const auto& s=data[i];
            const auto world=XMVector4Transform(XMVectorSet(s.u*2-1,1-s.v*2,s.depth,1),inverse);
            const auto n1=prediction(world,slot.previous,s), n2=prediction(world,slot.same_eye,s);
            std::snprintf(line,sizeof(line),"%llu,%u,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g\n",
                slot.sequence,i,s.u,s.v,s.depth,s.raw_x,s.raw_y,
                s.raw_x*slot.camera.input.motion_scale[0],s.raw_y*slot.camera.input.motion_scale[1],
                n1[0],n1[1],n2[0],n2[1]);
            text+=line;
        }
        const D3D12_RANGE no_write{0,0}; slot.readback->Unmap(0,&no_write);
        frame(slot); write(state.file,text); ++state.written;
        slot.busy=false; slot.ready=0;
    }
    if (state.start && ticks()-state.start>=state.frequency*8 && !busy && !state.ended) {
        write(state.file,"# finished frames="+std::to_string(state.written)+" skipped="+std::to_string(state.skipped)+"\n");
        FlushFileBuffers(state.file); FlushFileBuffers(state.frames);
        CloseHandle(state.file); CloseHandle(state.frames);
        state.file=state.frames=INVALID_HANDLE_VALUE; state.ended=true;
        if (state.log) state.log("Native-motion trace finished; native-motion.csv and native-motion-frames.csv saved");
    }
}

void drain() noexcept {
    try { drain_impl(); } catch (...) { state.failed=true; }
}

void record(ID3D12GraphicsCommandList* commands, ID3D12Resource* depth, ID3D12Resource* motion,
            const Input& input, ID3D12Fence* fence, dlss::LogSink log) noexcept {
    try {
        drain();
        if (state.ended || state.failed || !commands || !depth || !motion || !fence) return;
        if (!initialize(commands,fence,log)) {
            state.failed=true; if (log) log("Native-motion trace unavailable; AFW remains unchanged"); return;
        }
        if (ticks()-state.start>=state.frequency*8) return;
        auto current=camera(input);
        auto previous=state.last, same_eye=state.eyes[input.eye];
        previous.valid=predecessor(previous,input,1); same_eye.valid=predecessor(same_eye,input,2);
        state.last=current; state.eyes[input.eye]=current;
        // An odd sampling interval covers both eyes. Keep camera histories on
        // every frame even when this frame has no GPU readback.
        if ((state.visits++ % 3)!=0) return;
        if (state.pending) { ++state.skipped; return; }
        Slot* slot{}; UINT index{};
        for (UINT i=0;i<state.slots.size();++i) if (!state.slots[i].busy) { slot=&state.slots[i]; index=i; break; }
        if (!slot) { ++state.skipped; return; }
        const auto dd=depth->GetDesc(), md=motion->GetDesc();
        const auto depth_format=depth_view_format(dd.Format);
        if (state.sequence==0 && log) {
            char message[160]{};
            std::snprintf(message,sizeof(message),"Native-motion guide formats: depth resource=%u depth SRV=%u plane=0 motion=%u",
                static_cast<UINT>(dd.Format),static_cast<UINT>(depth_format),static_cast<UINT>(md.Format));
            log(message);
        }
        if (depth_format==DXGI_FORMAT_UNKNOWN ||
            (md.Format!=DXGI_FORMAT_R16G16_FLOAT && md.Format!=DXGI_FORMAT_R32G32_FLOAT)) {
            write(state.file,"# aborted: unsupported private guide format; see game log for format values\n");
            CloseHandle(state.file); CloseHandle(state.frames);
            state.file=state.frames=INVALID_HANDLE_VALUE;
            state.failed=true; if(log)log("Native-motion trace skipped: unsupported private guide format"); return;
        }
        auto cpu=state.heap->GetCPUDescriptorHandleForHeapStart(); cpu.ptr+=index*3*state.stride;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{}; srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srv.Texture2D.MipLevels=1;
        srv.Format=depth_format; srv.Texture2D.PlaneSlice=0;
        state.device->CreateShaderResourceView(depth,&srv,cpu); cpu.ptr+=state.stride;
        srv.Format=md.Format; state.device->CreateShaderResourceView(motion,&srv,cpu); cpu.ptr+=state.stride;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{}; uav.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.NumElements=samples; uav.Buffer.StructureByteStride=sizeof(Sample);
        state.device->CreateUnorderedAccessView(slot->output.Get(),nullptr,&uav,cpu);
        barrier(commands,depth,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        barrier(commands,motion,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        barrier(commands,slot->output.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        auto* heap=state.heap.Get(); commands->SetDescriptorHeaps(1,&heap);
        commands->SetComputeRootSignature(state.root.Get()); commands->SetPipelineState(state.pipeline.Get());
        auto gpu=state.heap->GetGPUDescriptorHandleForHeapStart(); gpu.ptr+=index*3*state.stride;
        commands->SetComputeRootDescriptorTable(0,gpu); gpu.ptr+=2*state.stride;
        commands->SetComputeRootDescriptorTable(1,gpu); commands->Dispatch(samples/32,1,1);
        barrier(commands,slot->output.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
        commands->CopyBufferRegion(slot->readback.Get(),0,slot->output.Get(),0,bytes);
        barrier(commands,depth,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
        barrier(commands,motion,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
        slot->camera=current; slot->previous=previous; slot->same_eye=same_eye;
        slot->sequence=++state.sequence; slot->qpc=ticks(); slot->busy=slot->pending=true;
        slot->depth_width=static_cast<UINT>(dd.Width); slot->depth_height=dd.Height;
        slot->motion_width=static_cast<UINT>(md.Width); slot->motion_height=md.Height;
        state.pending=slot;
    } catch (...) { state.failed=true; if(log)log("Native-motion trace stopped; allocation failure"); }
}
void submitted(std::uint64_t fence_value) noexcept {
    if (state.pending) {
        state.pending->ready=fence_value; state.pending->pending=false; state.pending=nullptr;
    }
    try { drain(); } catch (...) { state.failed=true; }
}
} // namespace xrfb::afw::motion_trace
#endif

#include "native_shadow_capture.hpp"
#include "xrfb/runtime_settings.hpp"
#include "fh6_rva_map.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <appmodel.h>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace xrfb::afw::shadow_capture {
namespace {
using Microsoft::WRL::ComPtr;
using Identity = fh6::view_history::Identity;
thread_local Identity owner{};
thread_local std::uintptr_t owner_presentation{};
thread_local bool copying{};
constexpr GUID lifetime_key{0xb99b0e9b,0x8bbc,0x461a,{0x81,0xc4,0x76,0x38,0xcb,0xc3,0x8e,0x18}};
using Life = std::shared_ptr<std::atomic<bool>>;
// Object-owned cookie marks cached raw pointers dead without taking our mutex
// or retaining the game resource. Release of a captured resource may run here.
class Lifetime final : public IUnknown {
    std::atomic<ULONG> refs_{1};
    Life life_;
public:
    explicit Lifetime(Life life) : life_(std::move(life)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id,void** out) override {
        if(!out)return E_POINTER;*out=nullptr;
        if(id!=__uuidof(IUnknown))return E_NOINTERFACE;
        *out=this;AddRef();return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {return ++refs_;}
    ULONG STDMETHODCALLTYPE Release() override {
        const auto n=--refs_;if(!n){life_->store(false,std::memory_order_release);delete this;}return n;
    }
};
Life lifetime(ID3D12Object* object) {
    auto life=std::make_shared<std::atomic<bool>>(true);
    auto* tag=new Lifetime(life);
    const auto hr=object->SetPrivateDataInterface(lifetime_key,tag);tag->Release();
    if(FAILED(hr))return {};return life;
}
bool live(const Life& life) {return life && life->load(std::memory_order_acquire);}
struct Resource {Life life; D3D12_RESOURCE_DESC desc{}; UINT64 address{}; bool upload{};Identity last_shadow_writer{};UINT descriptor_generation{};};
enum class Kind {srv,uav,cbv,rtv};
struct View {ID3D12Resource* resource{}; Life life; Kind kind{}; UINT64 address{}; UINT size{}; bool supported{};DXGI_FORMAT format{};};
struct Parameter {
    D3D12_ROOT_PARAMETER_TYPE type{};
    UINT reg{},space{},count{};
    std::vector<D3D12_DESCRIPTOR_RANGE> ranges;
};
struct Root {Life life;std::vector<Parameter> parameters;};
struct Binding {D3D12_DESCRIPTOR_RANGE_TYPE type{};UINT space{},first{},last{};};
struct Shader {std::vector<unsigned char> bytes;std::vector<Binding> bindings;std::string name;UINT64 hash{};bool reflected{},unbounded{};};
struct Pipeline {Life life;Shader shader,vertex;bool compute{};};
struct BindingState {
    ID3D12RootSignature* root{};
    std::array<D3D12_GPU_DESCRIPTOR_HANDLE,32> tables{};
    std::array<UINT64,32> cbvs{};
    std::array<std::array<UINT,64>,32> constants{};
    std::array<UINT,32> constant_counts{};
    std::array<UINT64,32> constant_valid{};
};
struct LocalState {
    // State/layout of subresource zero. The native shadow depth resource has
    // more mips, which must not be transitioned together by the history copy.
    Life life;D3D12_RESOURCE_STATES state{};bool known{},enhanced{};
    D3D12_BARRIER_LAYOUT layout{};
    D3D12_BARRIER_ACCESS access{};
    D3D12_BARRIER_SYNC sync{};
};
using ColourMipStates = std::array<LocalState,16>;
bool colour_chain(const D3D12_RESOURCE_DESC& d) {
    return d.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Format==DXGI_FORMAT_R11G11B10_FLOAT &&
        d.DepthOrArraySize==1 && d.MipLevels>1 && d.MipLevels<=16;
}
struct HeapRange {
    ID3D12DescriptorHeap* heap{}; // Weak pointer, protected by object-owned life cookie.
    Life life;
    UINT64 end{}; // Exclusive GPU descriptor address; map key is start.
    ComPtr<ID3D12DescriptorHeap> mirror; // CPU-readable descriptors for temporal table copies.
};
struct List {
    ID3D12PipelineState* pipeline{};
    bool temporal_candidate{};
    ID3D12DescriptorHeap* heap{};
    Life heap_life;
    BindingState graphics,compute;
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE,8> rtvs{};
    UINT rtv_count{};
    std::map<ID3D12Resource*,LocalState> states;
    std::map<ID3D12Resource*,ColourMipStates> colour_mips;
    Life life;
    std::uint64_t draw_render{};
    bool draw_selected{};
    bool draw_capture{};
    bool states_supported{true};
    bool state_updates{};
    UINT shadow_pass{};
    Identity draw_owner{};
};
struct State {
    std::mutex mutex;
    ComPtr<ID3D12Device> device;
    dlss::LogSink log{};
    bool installed{};
    std::map<ID3D12Resource*,Resource> resources;
    struct Upload {Resource resource;UINT64 touched{};};
    std::map<ID3D12Resource*,Upload> experiment_uploads;
    UINT64 experiment_clock{},experiment_capture{};
    UINT descriptor_generation{};
    std::map<ID3D12RootSignature*,Root> roots;
    std::map<ID3D12PipelineState*,Pipeline> pipelines;
    std::map<ID3D12GraphicsCommandList*,List> lists;
    std::map<ID3D12Resource*,LocalState> submitted_states;
    std::map<ID3D12Resource*,ColourMipStates> submitted_colour_mips;
    std::map<ID3D12DescriptorHeap*,Life> heaps;
    std::map<UINT64,HeapRange> shader_visible_heaps;
    std::map<UINT64,HeapRange> sampler_heaps;
    std::uint64_t observed_heaps{};
    std::uint64_t render{};
    UINT passes{},unowned{},candidates{},overflows{},pipelines_seen{};
    std::array<UINT,2> pipeline_rejections{};
    UINT64 binding_capture_render{};
    UINT binding_capture_count{};
    struct Event {
        UINT64 qpc{},capture_render{},command_list{},pipeline{},shader{},context{};
        Identity scope_owner{};
        UINT kind{},thread{},reason{},compute{};
    };
    static_assert(sizeof(Event)==112);
    std::uint64_t trace_render{};
    std::array<Event,128> events{};
    UINT event_count{},event_overflow{};
    std::array<UINT,8> calls{};
    std::array<UINT,7> sampled{};
    // CPU-only evidence retained across F5 windows; never grants GPU ownership.
    std::array<UINT64,6> lifetime_calls{};
    std::array<Event,64> recent_candidates{};
    UINT recent_count{},recent_next{};
};
State state;
#include "native_command_metadata.inl"
#include "native_resource_states.inl"
constexpr std::size_t maximum_tracked_resources=32768U;
// The previous diagnostic modes can disable visual correctness. Production
// uses indexed descriptors regardless of a leftover TEMP isolation INI.
int temporal_perf_mode() noexcept {return 0;}
std::optional<View> view_at_locked(SIZE_T handle);

struct TemporalPerfCounters {
    std::atomic<UINT64> descriptor_batches{},descriptors{},mirror_driver_calls{};
    std::atomic<UINT64> fast_mirror_lookups{},fast_mirror_hits{},reused_copy_buffers{},saved_queue_waits{};
    std::atomic<UINT64> submitted_state_entries{},queue_wait_calls{},queue_signals{};
    // XRFB_TEMPORAL_ISOLATE_V2: independent CPU/GPU pipeline isolation, modes 9-12.
    std::atomic<UINT64> history_copy_jobs{},history_copy_skipped{}; // Source-binding attempts, not GPU timestamps.
    std::atomic<UINT64> sparse_ranges{},sparse_snapshots{},sparse_erasures{},fast_range_mirrors{};
    std::atomic<UINT64> copy_samples{},copy_qpc_ticks{},submit_samples{},submit_qpc_ticks{};
    std::atomic<UINT64> last_report_ms{};
};
TemporalPerfCounters temporal_perf{};
void temporal_perf_report() noexcept;
struct TemporalSample {
    std::atomic<UINT64>& samples;
    std::atomic<UINT64>& ticks;
    bool sample{};
    LARGE_INTEGER start{};
    TemporalSample(std::atomic<UINT64>& samples_,std::atomic<UINT64>& ticks_,UINT64 sequence)
        :samples(samples_),ticks(ticks_) {
        sample=(sequence & 127U)==0;
        if(sample)QueryPerformanceCounter(&start);
    }
    ~TemporalSample() {
        if(!sample)return;
        LARGE_INTEGER end{};QueryPerformanceCounter(&end);
        if(end.QuadPart>=start.QuadPart)ticks.fetch_add(end.QuadPart-start.QuadPart,std::memory_order_relaxed);
        samples.fetch_add(1,std::memory_order_relaxed);
    }
};
std::atomic<bool> history_installed{};
void history_reset(ID3D12GraphicsCommandList*);
void history_bind(ID3D12GraphicsCommandList*,bool,UINT,D3D12_GPU_DESCRIPTOR_HANDLE);
void history_before(ID3D12GraphicsCommandList*,int);
void history_after(ID3D12GraphicsCommandList*);
void lighting_report_locked();
// This observer is deliberately opt-in: unlike the established F5 capture it
// modifies process-wide D3D12 device/command-list vtables during startup.
// Level 1: PSO/root-signature discovery only.
// Level 2: also track device descriptors and resource lifetime.
// Level 3: also observe command lists and copy matching shadow passes.
unsigned observer_level() noexcept {
    static const unsigned level=[]() noexcept {
        wchar_t value[4]{};
        const DWORD length=GetEnvironmentVariableW(L"XRFB_SHADOW_OBSERVER_LEVEL",value,4);
        if(length!=1 || value[0]<L'1' || value[0]>L'3')return 0U;
        return static_cast<unsigned>(value[0]-L'0');
    }();
    return level;
}
// Diagnostic only: select independently testable command-list hook groups.
// Default 15 preserves the existing level-3 behavior exactly.
// 0=install no method hooks; 1=Reset/PSO; 2=bindings/OM;
// 4=legacy/enhanced barriers; 8=draw/indexed/dispatch. Add masks to combine.
unsigned command_mask() noexcept {
    static const unsigned mask=[]() noexcept {
        wchar_t value[8]{};
        const DWORD length=GetEnvironmentVariableW(L"XRFB_SHADOW_COMMAND_MASK",value,8);
        if(!length || length>=8)return 15U;
        unsigned result{};
        for(DWORD i=0;i<length;++i) {
            if(value[i]<L'0' || value[i]>L'9')return 15U;
            result=result*10U+static_cast<unsigned>(value[i]-L'0');
            if(result>15U)return 15U;
        }
        return result;
    }();
    return mask;
}
// Diagnostic: leave the vtable hooks installed but forward without updating
// the observer's command-list state. This distinguishes forwarding failures
// from failures in the observer's state tracking.
bool command_passthrough() noexcept {
    static const bool enabled=[]() noexcept {
        wchar_t value[4]{};
        return GetEnvironmentVariableW(L"XRFB_SHADOW_PASSTHROUGH",value,4)==1 && value[0]==L'1';
    }();
    return enabled;
}
bool temporal_experiment_requested() noexcept {
    // The launcher checkbox is authoritative, including OFF. An old process
    // or user environment value must not force the live checkbox back on.
    return dlss::native_shadow_temporal_bypass();
}
void emit(const char* s) {if(state.log)state.log(s);}
bool patch(void** slot,void* value) {
    DWORD before{};if(!VirtualProtect(slot,sizeof(void*),PAGE_READWRITE,&before))return false;
    InterlockedExchangePointer(slot,value);DWORD ignored{};VirtualProtect(slot,sizeof(void*),before,&ignored);return true;
}
UINT64 hash(const void* data,std::size_t size) {
    UINT64 h=14695981039346656037ULL;auto* b=static_cast<const unsigned char*>(data);
    for(std::size_t i=0;i<size;++i)h=(h^b[i])*1099511628211ULL;return h;
}
Shader shader(D3D12_SHADER_BYTECODE code,bool candidate) {
    Shader result;
    if(!code.pShaderBytecode || code.BytecodeLength<32 || code.BytecodeLength>4U*1024U*1024U)return result;
    auto* b=static_cast<const unsigned char*>(code.pShaderBytecode);
    if(std::memcmp(b,"DXBC",4))return result;
    for(const auto* name:{"CSMShadowReproject","CloseContactShadows",
            "ImageProcessor_ShadowMaskTemporal","ImageProcessor_ShadowMaskAttenuationTemporal",
            "ImageProcessor_ShadowMask_ForwardPlusTemporal","ImageProcessor_ShadowMask_ForwardPlusAttenuationTemporal",
            "IndirectLight_ScreenSpaceBilateralBlurV_Occlusion_Temporal_",
            "IndirectLight_ScreenSpaceBilateralBlurV_Bounce_Temporal_",
            "IndirectLight_ScreenSpaceColour_Reproject",
            "Bloom_DownsamplePlusWorldDownsampleOptimised"})
        if(std::search(b,b+code.BytecodeLength,name,name+std::strlen(name))!=b+code.BytecodeLength)result.name=name;
    if(candidate && result.name.empty())return result;
    result.bytes.assign(b,b+code.BytecodeLength);result.hash=hash(b,code.BytecodeLength);
    const auto u32=[&](std::size_t p){UINT v{};std::memcpy(&v,b+p,4);return v;};
    const auto n=u32(28);if(n>(code.BytecodeLength-32)/4)return result;
    for(UINT i=0;i<n;++i) {
        const auto p=u32(32+i*4);if(p>code.BytecodeLength-8 || std::memcmp(b+p,"PSV0",4))continue;
        const auto size=u32(p+4);if(size<8 || size>code.BytecodeLength-p-8)return result;
        const auto start=p+8;const auto runtime=u32(start);
        if(runtime>size-8)return result;
        const auto count=u32(start+4+runtime);if(!count){result.reflected=true;return result;}
        if(runtime>size-12)return result;
        const auto stride=u32(start+8+runtime),table=start+12+runtime;
        if(stride<16 || count>(p+8+size-table)/stride)return result;
        for(UINT j=0;j<count;++j) {
            const auto q=table+j*stride,kind=u32(q),space=u32(q+4),first=u32(q+8),last=u32(q+12);
            D3D12_DESCRIPTOR_RANGE_TYPE type{};
            if(kind==1)type=D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            else if(kind==2)type=D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
            else if(kind>=3 && kind<=5)type=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            else if(kind>=6 && kind<=9)type=D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            else return result;
            if(last<first)return result;
            // Native temporal shadow shaders also declare a bindless material
            // texture range. It cannot be enumerated for a bounded capture, but
            // it does not invalidate their finite t2/t6/b2/u0/u1 bindings.
            // Never put UINT_MAX into the register enumeration loops below.
            if(last==UINT_MAX){result.unbounded=true;continue;}
            if(last-first>=32)return result;
            result.bindings.push_back({type,space,first,last});
        }
        result.reflected=true;return result;
    }
    return result;
}
void remember_pipeline(void* output,D3D12_SHADER_BYTECODE main,D3D12_SHADER_BYTECODE vertex,bool compute) {
    if(!output)return;
    ComPtr<ID3D12PipelineState> p;
    if(FAILED(static_cast<IUnknown*>(output)->QueryInterface(IID_PPV_ARGS(&p))))return;
    auto selected=shader(main,true);
    std::lock_guard lock{state.mutex};
    ++state.pipelines_seen;
    state.pipelines.erase(p.Get());
    if(selected.name.empty())return;
    // Pixel variants previously filled all 64 slots before FH6 created its
    // compute variants. Give each stage its own bounded quota so discovering
    // the former cannot exclude the latter.
    constexpr UINT stage_limit=512;
    if(state.pipelines.size()>=stage_limit)
        for(auto it=state.pipelines.begin();it!=state.pipelines.end();)
            if(!live(it->second.life))it=state.pipelines.erase(it);else ++it;
    UINT stage_count{};
    for(const auto& [ptr,pipeline]:state.pipelines)if(pipeline.compute==compute)++stage_count;
    if(stage_count>=stage_limit){++state.pipeline_rejections[compute?1:0];++state.overflows;return;}
    auto life=lifetime(p.Get());if(!live(life))return;
    state.pipelines[p.Get()]={life,std::move(selected),shader(vertex,false),compute};++state.candidates;
    if(compute)publish_temporal_pipeline_locked(p.Get());
}
void remember_root(void* output,const void* bytes,SIZE_T size) {
    ComPtr<ID3D12RootSignature> root;
    if(!output || FAILED(static_cast<IUnknown*>(output)->QueryInterface(IID_PPV_ARGS(&root))))return;
    ComPtr<ID3D12VersionedRootSignatureDeserializer> parsed;
    if(FAILED(D3D12CreateVersionedRootSignatureDeserializer(bytes,size,IID_PPV_ARGS(&parsed))))return;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc{};
    if(FAILED(parsed->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_0,&desc)) || desc->Desc_1_0.NumParameters>32)return;
    Root entry;entry.life=lifetime(root.Get());if(!live(entry.life))return;
    for(UINT i=0;i<desc->Desc_1_0.NumParameters;++i) {
        const auto& p=desc->Desc_1_0.pParameters[i];Parameter param;param.type=p.ParameterType;
        if(p.ParameterType==D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
            if(p.DescriptorTable.NumDescriptorRanges>32)return;
            UINT64 end{};
            for(UINT j=0;j<p.DescriptorTable.NumDescriptorRanges;++j) {
                auto r=p.DescriptorTable.pDescriptorRanges[j];
                if(r.OffsetInDescriptorsFromTableStart==D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND) {
                    if(end>UINT_MAX)return;r.OffsetInDescriptorsFromTableStart=static_cast<UINT>(end);
                }
                end=UINT64(r.OffsetInDescriptorsFromTableStart)+r.NumDescriptors;param.ranges.push_back(r);
            }
        } else if(p.ParameterType==D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            param.reg=p.Constants.ShaderRegister;param.space=p.Constants.RegisterSpace;param.count=p.Constants.Num32BitValues;
        } else {param.reg=p.Descriptor.ShaderRegister;param.space=p.Descriptor.RegisterSpace;}
        entry.parameters.push_back(std::move(param));
    }
    std::lock_guard lock{state.mutex};if(state.roots.size()<2048 || state.roots.contains(root.Get()))state.roots[root.Get()]=std::move(entry);
}
using Graphics=HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*,const D3D12_GRAPHICS_PIPELINE_STATE_DESC*,REFIID,void**);
using Compute=HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*,const D3D12_COMPUTE_PIPELINE_STATE_DESC*,REFIID,void**);
using Stream=HRESULT(STDMETHODCALLTYPE*)(ID3D12Device2*,const D3D12_PIPELINE_STATE_STREAM_DESC*,REFIID,void**);
using CreateRoot=HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*,UINT,const void*,SIZE_T,REFIID,void**);
using CreateHeap=HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*,const D3D12_DESCRIPTOR_HEAP_DESC*,REFIID,void**);
using Srv=void(STDMETHODCALLTYPE*)(ID3D12Device*,ID3D12Resource*,const D3D12_SHADER_RESOURCE_VIEW_DESC*,D3D12_CPU_DESCRIPTOR_HANDLE);
using Uav=void(STDMETHODCALLTYPE*)(ID3D12Device*,ID3D12Resource*,ID3D12Resource*,const D3D12_UNORDERED_ACCESS_VIEW_DESC*,D3D12_CPU_DESCRIPTOR_HANDLE);
using Cbv=void(STDMETHODCALLTYPE*)(ID3D12Device*,const D3D12_CONSTANT_BUFFER_VIEW_DESC*,D3D12_CPU_DESCRIPTOR_HANDLE);
using Rtv=void(STDMETHODCALLTYPE*)(ID3D12Device*,ID3D12Resource*,const D3D12_RENDER_TARGET_VIEW_DESC*,D3D12_CPU_DESCRIPTOR_HANDLE);
using Copy=void(STDMETHODCALLTYPE*)(ID3D12Device*,UINT,const D3D12_CPU_DESCRIPTOR_HANDLE*,const UINT*,UINT,const D3D12_CPU_DESCRIPTOR_HANDLE*,const UINT*,D3D12_DESCRIPTOR_HEAP_TYPE);
using CopySimple=void(STDMETHODCALLTYPE*)(ID3D12Device*,UINT,D3D12_CPU_DESCRIPTOR_HANDLE,D3D12_CPU_DESCRIPTOR_HANDLE,D3D12_DESCRIPTOR_HEAP_TYPE);
Graphics graphics_original{};Compute compute_original{};Stream stream_original{};CreateRoot root_original{};
Srv srv_original{};Uav uav_original{};Cbv cbv_original{};Rtv rtv_original{};Copy copy_original{};CopySimple simple_original{};
CreateHeap create_heap_original{};
__declspec(guard(nocf)) HRESULT STDMETHODCALLTYPE graphics(ID3D12Device* d,const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,REFIID id,void** out) {
    const auto hr=graphics_original(d,desc,id,out);
    if(SUCCEEDED(hr) && desc && out)try{remember_pipeline(*out,desc->PS,desc->VS,false);}catch(...){}return hr;
}
__declspec(guard(nocf)) HRESULT STDMETHODCALLTYPE compute(ID3D12Device* d,const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,REFIID id,void** out) {
    const auto hr=compute_original(d,desc,id,out);
    if(SUCCEEDED(hr) && desc && out)try{remember_pipeline(*out,desc->CS,{},true);}catch(...){}return hr;
}
template<class T> struct alignas(void*) Subobject {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;T data;};
template<class T> bool skip(const unsigned char*& p,const unsigned char* end,T* data=nullptr) {
    if(static_cast<std::size_t>(end-p)<sizeof(Subobject<T>))return false;
    if(data)std::memcpy(data,p+offsetof(Subobject<T>,data),sizeof(T));p+=sizeof(Subobject<T>);return true;
}
__declspec(guard(nocf)) HRESULT STDMETHODCALLTYPE stream(ID3D12Device2* d,const D3D12_PIPELINE_STATE_STREAM_DESC* desc,REFIID id,void** out) {
    const auto hr=stream_original(d,desc,id,out);
    if(FAILED(hr) || !desc || !out || !desc->pPipelineStateSubobjectStream)return hr;
    try {
        auto* p=static_cast<const unsigned char*>(desc->pPipelineStateSubobjectStream);const auto* end=p+desc->SizeInBytes;
        D3D12_SHADER_BYTECODE ps{},vs{},cs{};bool ok=true;
        while(ok && p<end) {
            if(end-p<4){ok=false;break;}D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type{};std::memcpy(&type,p,4);
            switch(type) {
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:ok=skip(p,end,&ps);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:ok=skip(p,end,&vs);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:ok=skip(p,end,&cs);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:ok=skip<D3D12_SHADER_BYTECODE>(p,end);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:ok=skip<ID3D12RootSignature*>(p,end);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:ok=skip<D3D12_STREAM_OUTPUT_DESC>(p,end);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:ok=skip<D3D12_BLEND_DESC>(p,end);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:ok=skip<D3D12_RASTERIZER_DESC>(p,end);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1:ok=skip<D3D12_RASTERIZER_DESC1>(p,end);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2:ok=skip<D3D12_RASTERIZER_DESC2>(p,end);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:ok=skip<D3D12_DEPTH_STENCIL_DESC>(p,end);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:ok=skip<D3D12_DEPTH_STENCIL_DESC1>(p,end);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2:ok=skip<D3D12_DEPTH_STENCIL_DESC2>(p,end);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:ok=skip<D3D12_INPUT_LAYOUT_DESC>(p,end);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:ok=skip<D3D12_RT_FORMAT_ARRAY>(p,end);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:ok=skip<DXGI_SAMPLE_DESC>(p,end);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:ok=skip<D3D12_CACHED_PIPELINE_STATE>(p,end);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:ok=skip<D3D12_VIEW_INSTANCING_DESC>(p,end);break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:ok=skip<UINT>(p,end);break;
            default:ok=false;break;
            }
        }
        if(ok)remember_pipeline(*out,cs.pShaderBytecode?cs:ps,vs,cs.pShaderBytecode!=nullptr);
    }catch(...){}return hr;
}
__declspec(guard(nocf)) HRESULT STDMETHODCALLTYPE create_root(ID3D12Device* d,UINT mask,const void* bytes,SIZE_T size,REFIID id,void** out) {
    const auto hr=root_original(d,mask,bytes,size,id,out);
    if(SUCCEEDED(hr) && out)try{remember_root(*out,bytes,size);}catch(...){}return hr;
}
#include "native_descriptor_metadata.inl"
void remember_shader_visible_heap(void* output,const D3D12_DESCRIPTOR_HEAP_DESC* desc) {
    if(!output || !desc || !desc->NumDescriptors || desc->Type==D3D12_DESCRIPTOR_HEAP_TYPE_DSV)return;
    ComPtr<ID3D12DescriptorHeap> heap;
    if(FAILED(static_cast<IUnknown*>(output)->QueryInterface(IID_PPV_ARGS(&heap))))return;
    const auto life=lifetime(heap.Get());if(!live(life))return;
    const bool visible=(desc->Flags&D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)!=0;
    const auto step=state.device->GetDescriptorHandleIncrementSize(desc->Type);
    const UINT64 start=visible?heap->GetGPUDescriptorHandleForHeapStart().ptr:0;
    HeapRange range{heap.Get(),life,start+UINT64(desc->NumDescriptors)*step};
    if(visible && desc->Type==D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        auto cpu=*desc;cpu.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if(FAILED(create_heap_original(state.device.Get(),&cpu,IID_PPV_ARGS(&range.mirror))))
            emit("Native per-eye lighting unavailable for descriptor heap: CPU mirror allocation failed");
    }
    register_descriptor_store(heap.Get(),*desc,life,range.mirror.Get());
    if(!visible)return;
    std::lock_guard lock{state.mutex};
    auto& ranges=desc->Type==D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER?state.sampler_heaps:state.shader_visible_heaps;
    std::erase_if(ranges,[](const auto& item){return !live(item.second.life);});
    if(ranges.size()>=1024){++state.overflows;return;}
    ranges[start]=std::move(range);++state.observed_heaps;
}
__declspec(guard(nocf)) HRESULT STDMETHODCALLTYPE create_descriptor_heap(
    ID3D12Device* d,const D3D12_DESCRIPTOR_HEAP_DESC* desc,REFIID id,void** out) {
    const auto hr=create_heap_original(d,desc,id,out);
    if(SUCCEEDED(hr) && out)try{remember_shader_visible_heap(*out,desc);}catch(...){}
    return hr;
}
void view(ID3D12Resource* resource,D3D12_CPU_DESCRIPTOR_HANDLE h,Kind kind,bool supported,DXGI_FORMAT format) {
    if(copying)return;
    DescriptorValue value{};
    if(supported) {
        std::lock_guard lock{state.mutex};const auto r=state.resources.find(resource);
        if(r!=state.resources.end() && live(r->second.life)) {
            if(format==DXGI_FORMAT_UNKNOWN)format=r->second.desc.Format;
            value={reinterpret_cast<UINT64>(resource),descriptor_valid|(UINT64(kind)<<60)|
                (UINT64(format)<<32)|r->second.descriptor_generation};
        }
    }
    descriptor_write(h.ptr,value);
}
__declspec(guard(nocf)) void STDMETHODCALLTYPE srv(ID3D12Device* d,ID3D12Resource* r,const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,D3D12_CPU_DESCRIPTOR_HANDLE h) {
    srv_original(d,r,desc,h);
    try {if(!copying){auto m=mirror_descriptor_locked(h);if(m.ptr){temporal_perf.mirror_driver_calls.fetch_add(1,std::memory_order_relaxed);srv_original(d,r,desc,m);}}}catch(...){}
    try {view(r,h,Kind::srv,!desc || (desc->ViewDimension==D3D12_SRV_DIMENSION_TEXTURE2D && desc->Texture2D.MostDetailedMip==0 && desc->Texture2D.PlaneSlice==0 &&
        desc->Texture2D.MipLevels!=0 && desc->Texture2D.ResourceMinLODClamp==0 &&
         desc->Shader4ComponentMapping==D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING),desc?desc->Format:DXGI_FORMAT_UNKNOWN);}catch(...){}
}
__declspec(guard(nocf)) void STDMETHODCALLTYPE uav(ID3D12Device* d,ID3D12Resource* r,ID3D12Resource* counter,const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,D3D12_CPU_DESCRIPTOR_HANDLE h) {
    uav_original(d,r,counter,desc,h);
    try {if(!copying){auto m=mirror_descriptor_locked(h);if(m.ptr){temporal_perf.mirror_driver_calls.fetch_add(1,std::memory_order_relaxed);uav_original(d,r,counter,desc,m);}}}catch(...){}
    try {view(r,h,Kind::uav,!desc || (desc->ViewDimension==D3D12_UAV_DIMENSION_TEXTURE2D && desc->Texture2D.MipSlice==0 && desc->Texture2D.PlaneSlice==0),desc?desc->Format:DXGI_FORMAT_UNKNOWN);}catch(...){}
}
__declspec(guard(nocf)) void STDMETHODCALLTYPE rtv(ID3D12Device* d,ID3D12Resource* r,const D3D12_RENDER_TARGET_VIEW_DESC* desc,D3D12_CPU_DESCRIPTOR_HANDLE h) {
    rtv_original(d,r,desc,h);
    try {view(r,h,Kind::rtv,!desc || (desc->ViewDimension==D3D12_RTV_DIMENSION_TEXTURE2D && desc->Texture2D.MipSlice==0 && desc->Texture2D.PlaneSlice==0),desc?desc->Format:DXGI_FORMAT_UNKNOWN);}catch(...){}
}
__declspec(guard(nocf)) void STDMETHODCALLTYPE cbv(ID3D12Device* d,const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,D3D12_CPU_DESCRIPTOR_HANDLE h) {
    cbv_original(d,desc,h);
    try {if(!copying){auto m=mirror_descriptor_locked(h);if(m.ptr){temporal_perf.mirror_driver_calls.fetch_add(1,std::memory_order_relaxed);cbv_original(d,desc,m);}}}catch(...){}
    if(copying)return;
    DescriptorValue value{};
    if(desc && !(desc->SizeInBytes&255U) && (desc->SizeInBytes>>8)<=4095U)
        value={desc->BufferLocation,descriptor_valid|(UINT64(Kind::cbv)<<60)|(UINT64(desc->SizeInBytes>>8)<<48)};
    descriptor_write(h.ptr,value);
}
__declspec(guard(nocf)) void STDMETHODCALLTYPE copy(ID3D12Device* d,UINT nd,const D3D12_CPU_DESCRIPTOR_HANDLE* dest,const UINT* ds,UINT ns,const D3D12_CPU_DESCRIPTOR_HANDLE* source,const UINT* ss,D3D12_DESCRIPTOR_HEAP_TYPE type) {
    copy_original(d,nd,dest,ds,ns,source,ss,type);try{copy_views(d,nd,dest,ds,ns,source,ss,type);}catch(...){}
}
__declspec(guard(nocf)) void STDMETHODCALLTYPE simple(ID3D12Device* d,UINT n,D3D12_CPU_DESCRIPTOR_HANDLE dest,D3D12_CPU_DESCRIPTOR_HANDLE source,D3D12_DESCRIPTOR_HEAP_TYPE type) {
    simple_original(d,n,dest,source,type);try{copy_views(d,1,&dest,&n,1,&source,&n,type);}catch(...){}
}
// Command-list API forwarding is owned by dxgi_proxy.cpp. This observer only
// receives notifications *after* the original D3D12 entry point was invoked.
List* list_locked(ID3D12GraphicsCommandList* list) {
    auto it=state.lists.find(list);if(it==state.lists.end() || !live(it->second.life))return nullptr;return &it->second;
}
// Records scheduling/ownership evidence even for unowned worker operations.
// The diagnostic window ID is kept separate from the operation's scope owner;
// no unowned GPU texture is copied or labelled as belonging to that eye.
void event_locked(UINT kind,ID3D12GraphicsCommandList* list,UINT64 context=0,bool compute=false,UINT qualification=0) {
    const auto render=pipeline_capture::active_render();
    if(!render)return;
    auto* l=list?list_locked(list):nullptr;
    const auto p=l?state.pipelines.find(l->pipeline):state.pipelines.end();
    const bool candidate=p!=state.pipelines.end() && live(p->second.life);
    if(kind>=3) {
        const UINT base=kind==3?0U:3U;
        ++state.lifetime_calls[base];
        if(l && l->pipeline)++state.lifetime_calls[base+1];
        if(candidate) {
            ++state.lifetime_calls[base+2];
            LARGE_INTEGER qpc{};QueryPerformanceCounter(&qpc);
            auto& recent=state.recent_candidates[state.recent_next];recent={};
            recent.qpc=qpc.QuadPart;recent.capture_render=render;
            recent.command_list=reinterpret_cast<UINT64>(list);
            recent.pipeline=reinterpret_cast<UINT64>(l->pipeline);recent.shader=p->second.shader.hash;
            recent.context=context;recent.scope_owner=owner;recent.kind=kind;
            recent.thread=GetCurrentThreadId();recent.compute=kind==6?2U:compute?1U:0U;
            recent.reason=!owner.found?3U:render && owner.render_id!=render?4U:
                kind==6?5U:(kind>=4 && p->second.compute!=compute)?6U:0U;
            state.recent_next=(state.recent_next+1U)%state.recent_candidates.size();
            state.recent_count=std::min<UINT>(state.recent_count+1U,state.recent_candidates.size());
        }
    }
    if(!render)return;
    if(state.trace_render!=render){state.trace_render=render;state.event_count=state.event_overflow=0;state.calls={};state.sampled={};}
    if(kind==1){++state.calls[0];if(owner.found && owner.render_id==render)++state.calls[1];}
    if(kind==3){++state.calls[2];if(candidate)++state.calls[3];}
    if(kind>=4){++state.calls[4];if(candidate){++state.calls[5];if(owner.found && owner.render_id==render)++state.calls[6];if(kind==6)++state.calls[7];}}
    // Keep candidate operations and scope boundaries; sample at most eight
    // ordinary operations per kind so unrelated early draws cannot fill it.
    if(!candidate && kind>=3 && state.sampled[kind]++>=8)return;
    if(state.event_count==state.events.size()){++state.event_overflow;return;}
    LARGE_INTEGER qpc{};QueryPerformanceCounter(&qpc);
    auto& e=state.events[state.event_count++];e={};
    e.qpc=qpc.QuadPart;e.capture_render=render;e.command_list=reinterpret_cast<UINT64>(list);
    e.pipeline=l?reinterpret_cast<UINT64>(l->pipeline):0;e.shader=candidate?p->second.shader.hash:0;
    e.context=context;e.scope_owner=owner;e.kind=kind;e.thread=GetCurrentThreadId();e.compute=kind==6?2U:compute?1U:0U;
    e.reason=kind==1?qualification:!list?0U:!l?1U:!candidate?2U:!owner.found?3U:owner.render_id!=render?4U:
        kind==6?5U:(kind>=4 && p->second.compute!=compute)?6U:0U;
    if(candidate){pipeline_capture::shader(render,p->second.shader.bytes.data(),p->second.shader.bytes.size());
        if(!p->second.vertex.bytes.empty())pipeline_capture::shader(render,p->second.vertex.bytes.data(),p->second.vertex.bytes.size());}
}
void command_event(UINT kind,ID3D12GraphicsCommandList* list,UINT64 context=0,bool compute=false,UINT qualification=0) {
    if(!pipeline_capture::active_render())return;
    std::lock_guard lock{state.mutex};event_locked(kind,list,context,compute,qualification);
}
void reset_state(ID3D12GraphicsCommandList* list,ID3D12PipelineState* pipeline) {
    if(copying || command_passthrough())return;
    // Reset and submission still synchronize state-map lifetime. Ordinary
    // binding notifications below modify only this list's recording fields.
    {std::lock_guard lock{state.mutex};if(auto* l=list_locked(list)) {
        auto life=l->life;const auto supported=l->states_supported;
        *l={};l->life=life;l->states_supported=supported;l->pipeline=pipeline;
        l->temporal_candidate=temporal_pipeline_candidate(pipeline);
    }}
    command_event(3,list,10);
}
void clear_state(ID3D12GraphicsCommandList* list,ID3D12PipelineState* pipeline) {
    if(copying || command_passthrough())return;
    if(auto* l=list_fast(list)) {
        for(auto* s:{&l->graphics,&l->compute}) {
            invalidate_bindings(*s);
        }
        l->pipeline=pipeline;l->temporal_candidate=temporal_pipeline_candidate(pipeline);
        l->heap=nullptr;l->heap_life={};l->rtvs={};l->rtv_count=0;
        l->draw_selected=l->draw_capture=false;
    }
    command_event(3,list,11);
}
void pipeline_state(ID3D12GraphicsCommandList* list,ID3D12PipelineState* pipeline) {
    if(copying || command_passthrough())return;
    if(auto* l=list_fast(list)){l->pipeline=pipeline;l->temporal_candidate=temporal_pipeline_candidate(pipeline);}
    command_event(3,list,25);
}
void heaps_state(ID3D12GraphicsCommandList* list,UINT n,ID3D12DescriptorHeap* const* heaps) {
    if(copying || command_passthrough())return;
    std::lock_guard lock{state.mutex};if(auto* l=list_locked(list)) {
        l->heap=nullptr;l->heap_life={};l->graphics.tables={};l->compute.tables={};
        for(UINT i=0;heaps && i<n;++i)if(heaps[i] && heaps[i]->GetDesc().Type==D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            auto it=state.heaps.find(heaps[i]);if(it==state.heaps.end() || !live(it->second)) {
                if(state.heaps.size()>=1024)break;it=state.heaps.insert_or_assign(heaps[i],lifetime(heaps[i])).first;
            }l->heap=heaps[i];l->heap_life=it->second;
        }
    }
}
void signature_state(ID3D12GraphicsCommandList* list,bool graphics,ID3D12RootSignature* root) {
    if(copying || command_passthrough())return;
    if(auto* l=list_fast(list)) {
        auto& s=graphics?l->graphics:l->compute;if(s.root!=root)invalidate_bindings(s,root);
    }
}
void table_state(ID3D12GraphicsCommandList* list,bool graphics,UINT p,D3D12_GPU_DESCRIPTOR_HANDLE handle) {
    if(copying || command_passthrough())return;
    auto* l=list_fast(list);if(!l || p>=32)return;
    // Resolve the heap through the immutable indexed heap registry. Sampler
    // tables do not change the inferred CBV/SRV/UAV heap.
    if(auto* heap=descriptor_store(handle.ptr,1,true);heap && heap->type==D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        if(l->heap!=heap->heap || l->heap_life!=heap->life) {
            l->heap=heap->heap;l->heap_life=heap->life;
            l->graphics.tables={};l->compute.tables={};
        }
    }
    (graphics?l->graphics:l->compute).tables[p]=handle;
}
void cbv_state(ID3D12GraphicsCommandList* list,bool graphics,UINT p,UINT64 address) {
    if(copying || command_passthrough())return;
    if(auto* l=list_fast(list))if(p<32)(graphics?l->graphics:l->compute).cbvs[p]=address;
}
void constants_state(ID3D12GraphicsCommandList* list,bool graphics,UINT p,UINT n,const void* data,UINT offset) {
    if(copying || command_passthrough())return;
    if(auto* l=list_fast(list))if(p<32 && data && offset<=64 && n<=64-offset) {
        auto& s=graphics?l->graphics:l->compute;
        std::memcpy(s.constants[p].data()+offset,data,n*4);
        s.constant_counts[p]=std::max(s.constant_counts[p],offset+n);
        if(n)s.constant_valid[p]|=(n==64?UINT64_MAX:((UINT64{1}<<n)-1))<<offset;
    }
}
void targets_state(ID3D12GraphicsCommandList* list,UINT n,const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs,BOOL contiguous) {
    if(copying || command_passthrough())return;
    if(auto* l=list_fast(list)) {
        l->rtv_count=std::min(n,8U);l->rtvs={};
        const auto stride=state.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        for(UINT i=0;rtvs && i<l->rtv_count;++i)
            l->rtvs[i]=contiguous?D3D12_CPU_DESCRIPTOR_HANDLE{rtvs[0].ptr+SIZE_T(i)*stride}:rtvs[i];
    }
}
void barriers_state(ID3D12GraphicsCommandList* list,UINT n,const D3D12_RESOURCE_BARRIER* barriers) {
    if(command_passthrough() || copying)return;
    auto* local=list_fast(list);if(!local)return;
    const bool full=pipeline_capture::active_render()!=0 || temporal_state_resources_full.load(std::memory_order_acquire);
    for(UINT i=0;barriers && i<n;++i) {
        const auto& b=barriers[i];
        if(b.Type==D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
            local->states.clear();local->colour_mips.clear();local->state_updates=true;
            std::lock_guard lock{state.mutex};state.submitted_states.clear();state.submitted_colour_mips.clear();continue;
        }
        if(b.Type!=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)continue;
        if(!full) {
            const auto* r=temporal_state_resource(b.Transition.pResource);
            if(r)record_legacy_texture_state(*local,r->resource,r->life,r->desc,b);
        } else {
            std::lock_guard lock{state.mutex};const auto r=state.resources.find(b.Transition.pResource);
            if(r!=state.resources.end() && live(r->second.life))
                record_legacy_texture_state(*local,r->first,r->second.life,r->second.desc,b);
        }
    }
}
void enhanced_state(ID3D12GraphicsCommandList* list,UINT count,const D3D12_BARRIER_GROUP* groups) {
    if(command_passthrough() || copying)return;
    auto* local=list_fast(list);if(!local)return;
    const bool full=pipeline_capture::active_render()!=0 || temporal_state_resources_full.load(std::memory_order_acquire);
    for(UINT i=0;groups && i<count;++i)if(groups[i].Type==D3D12_BARRIER_TYPE_TEXTURE)
        for(UINT j=0;j<groups[i].NumBarriers;++j) {
            const auto& b=groups[i].pTextureBarriers[j];
            if(!full) {
                const auto* r=temporal_state_resource(b.pResource);
                if(r)record_enhanced_texture_state(*local,r->resource,r->life,r->desc,b);
            } else {
                std::lock_guard lock{state.mutex};const auto r=state.resources.find(b.pResource);
                if(r!=state.resources.end() && live(r->second.life))
                    record_enhanced_texture_state(*local,r->first,r->second.life,r->second.desc,b);
            }
        }
}
void missing(const std::string& text) {pipeline_capture::missing(owner.render_id,text.c_str());}
void image_locked(ID3D12GraphicsCommandList* list,List& l,const View& view,const std::string& label) {
    const auto r=state.resources.find(view.resource);const auto s=l.states.find(view.resource);
    if(!view.supported || !live(view.life) || r==state.resources.end() || r->second.life!=view.life ||
       s==l.states.end() || s->second.life!=view.life || !s->second.known || s->second.enhanced) {missing(label+": unsupported view, enhanced layout or unknown local resource state");return;}
    const auto& desc=r->second.desc;
    if(desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.MipLevels!=1 || desc.DepthOrArraySize!=1 || desc.SampleDesc.Count!=1) {missing(label+": unsupported texture layout");return;}
    // Copy in place on the producer list, restore its observed state, and let
    // the common capture retain the resource/readback through queue completion.
    copying=true;pipeline_capture::texture(list,owner.render_id,label.c_str(),view.resource,s->second.state);copying=false;
    struct Info {UINT64 resource;UINT format,view_format,state,width,height;Identity last_observed_shadow_writer;};
    const Info info{reinterpret_cast<UINT64>(view.resource),static_cast<UINT>(desc.Format),static_cast<UINT>(view.format),static_cast<UINT>(s->second.state),static_cast<UINT>(desc.Width),desc.Height,r->second.last_shadow_writer};
    pipeline_capture::bytes(owner.render_id,(label+"-resource").c_str(),&info,sizeof(info));
}
void cbv_locked(ID3D12GraphicsCommandList* list,UINT64 address,UINT requested,const std::string& label) {
    for(const auto& [ptr,r]:state.resources)if(live(r.life) && r.upload && r.address && address>=r.address && address-r.address<r.desc.Width) {
        const auto remaining=r.desc.Width-(address-r.address);
        if(requested && requested>remaining)break;
        const auto size=static_cast<UINT>(std::min<UINT64>(requested?requested:16384,remaining));
        if(!size)break;
        copying=true;pipeline_capture::buffer(list,owner.render_id,label.c_str(),ptr,address-r.address,size,D3D12_RESOURCE_STATE_GENERIC_READ);copying=false;
        const std::array<UINT64,4> info{reinterpret_cast<UINT64>(ptr),address,address-r.address,size};
        pipeline_capture::bytes(owner.render_id,(label+"-address").c_str(),info.data(),sizeof(info));return;
    }
    missing(label+": unknown live upload address");
}
void snapshot_locked(ID3D12GraphicsCommandList* list,List& l,const Pipeline& p,const std::string& prefix,bool outputs) {
    auto& s=p.compute?l.compute:l.graphics;
    if(outputs && !p.compute)for(UINT i=0;i<l.rtv_count;++i) {
        const auto v=view_at_locked(l.rtvs[i].ptr);
        if(!v)missing(prefix+": unobserved RTV");
        else image_locked(list,l,*v,prefix+"-rtv"+std::to_string(i));
    }
    const auto root=state.roots.find(s.root);
    if(root==state.roots.end() || !live(root->second.life) || !p.shader.reflected || (!p.compute && !p.vertex.reflected)) {missing(prefix+": root or shader reflection unavailable");return;}
    auto used=p.shader.bindings;if(!p.compute)used.insert(used.end(),p.vertex.bindings.begin(),p.vertex.bindings.end());
    if(p.shader.unbounded || (!p.compute && p.vertex.unbounded))
        missing(prefix+": bindless range omitted; finite shadow/history bindings remain captured");
    const auto needed=[&](D3D12_DESCRIPTOR_RANGE_TYPE type,UINT reg,UINT space) {
        return std::any_of(used.begin(),used.end(),[&](const auto& b){return b.type==type && b.space==space && reg>=b.first && reg<=b.last;});
    };
    for(UINT index=0;index<root->second.parameters.size();++index) {
        const auto& param=root->second.parameters[index];
        const auto label=prefix+"-root"+std::to_string(index)+"-b"+std::to_string(param.reg)+"-space"+std::to_string(param.space);
        if(param.type==D3D12_ROOT_PARAMETER_TYPE_CBV && !outputs && needed(D3D12_DESCRIPTOR_RANGE_TYPE_CBV,param.reg,param.space))
            cbv_locked(list,s.cbvs[index],0,label+"-prefix");
        else if(param.type==D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && !outputs && needed(D3D12_DESCRIPTOR_RANGE_TYPE_CBV,param.reg,param.space)) {
            if(param.count>64 || s.constant_counts[index]<param.count ||
                (s.constant_valid[index]&(param.count==64?UINT64_MAX:((UINT64{1}<<param.count)-1)))!=
                (param.count==64?UINT64_MAX:((UINT64{1}<<param.count)-1)))missing(label+": incomplete root constants");
            else pipeline_capture::bytes(owner.render_id,label.c_str(),s.constants[index].data(),param.count*4);
        } else if(param.type==D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
            if(!l.heap || !live(l.heap_life)){missing(prefix+": no live descriptor heap");continue;}
            const auto gpu=l.heap->GetGPUDescriptorHandleForHeapStart().ptr,cpu=l.heap->GetCPUDescriptorHandleForHeapStart().ptr;
            const auto increment=state.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            const UINT64 limit=UINT64(l.heap->GetDesc().NumDescriptors)*increment;
            const auto start=s.tables[index].ptr;
            if(start<gpu || start-gpu>=limit || (start-gpu)%increment){missing(prefix+": invalid root table");continue;}
            for(const auto& range:param.ranges) {
                if(range.RangeType==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER || outputs!=(range.RangeType==D3D12_DESCRIPTOR_RANGE_TYPE_UAV))continue;
                for(const auto& b:used)if(b.type==range.RangeType && b.space==range.RegisterSpace) {
                    const UINT64 end=UINT64(range.BaseShaderRegister)+range.NumDescriptors;
                    for(UINT reg=b.first;reg<=b.last;++reg)if(reg>=range.BaseShaderRegister && reg<end) {
                        const UINT64 offset=start-gpu+(UINT64(range.OffsetInDescriptorsFromTableStart)+reg-range.BaseShaderRegister)*increment;
                        if(offset>=limit){missing(prefix+": table exceeds heap");continue;}
                        const auto v=view_at_locked(cpu+static_cast<SIZE_T>(offset));
                        const auto tag=prefix+"-"+(range.RangeType==D3D12_DESCRIPTOR_RANGE_TYPE_CBV?"b":range.RangeType==D3D12_DESCRIPTOR_RANGE_TYPE_UAV?"u":"t")+std::to_string(reg)+"-space"+std::to_string(range.RegisterSpace);
                        if(!v){missing(tag+": unobserved descriptor");continue;}
                        if(v->kind==Kind::cbv)cbv_locked(list,v->address,v->size,tag);
                        else image_locked(list,l,*v,tag);
                    }
                }
            }
        }
    }
}
void writers_locked(List& l,const Pipeline& p,const Identity& identity) {
    const auto mark=[&](SIZE_T handle) {
        const auto v=view_at_locked(handle);if(!v || !live(v->life))return;
        const auto r=state.resources.find(v->resource);
        if(r!=state.resources.end() && r->second.life==v->life)r->second.last_shadow_writer=identity;
    };
    if(!p.compute)for(UINT i=0;i<l.rtv_count;++i)mark(l.rtvs[i].ptr);
    auto& s=p.compute?l.compute:l.graphics;const auto root=state.roots.find(s.root);
    if(root==state.roots.end() || !live(root->second.life) || !l.heap || !live(l.heap_life) || !p.shader.reflected)return;
    const auto gpu=l.heap->GetGPUDescriptorHandleForHeapStart().ptr,cpu=l.heap->GetCPUDescriptorHandleForHeapStart().ptr;
    const auto increment=state.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT64 limit=UINT64(l.heap->GetDesc().NumDescriptors)*increment;
    for(UINT i=0;i<root->second.parameters.size();++i) {
        const auto& param=root->second.parameters[i];if(param.type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)continue;
        const auto start=s.tables[i].ptr;if(start<gpu || start-gpu>=limit || (start-gpu)%increment)continue;
        for(const auto& range:param.ranges)if(range.RangeType==D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
            for(const auto& b:p.shader.bindings)if(b.type==range.RangeType && b.space==range.RegisterSpace)
                for(UINT reg=b.first;reg<=b.last;++reg)if(reg>=range.BaseShaderRegister && UINT64(reg)<UINT64(range.BaseShaderRegister)+range.NumDescriptors) {
                    const UINT64 offset=start-gpu+(UINT64(range.OffsetInDescriptorsFromTableStart)+reg-range.BaseShaderRegister)*increment;
                    if(offset<limit)mark(cpu+static_cast<SIZE_T>(offset));
                }
    }
}
void before(ID3D12GraphicsCommandList* list,bool compute) noexcept {
    if(!pipeline_capture::active_render())return;
    try {std::lock_guard lock{state.mutex};event_locked(compute?5U:4U,list,0,compute);auto* l=list_locked(list);if(!l)return;l->draw_selected=false;
        const auto p=state.pipelines.find(l->pipeline);
        if(p==state.pipelines.end() || !live(p->second.life) || p->second.compute!=compute)return;
        l->draw_selected=true;l->draw_owner=owner;l->draw_capture=false;
        if(!owner.found || !pipeline_capture::matches(owner.render_id)){if(owner.render_id)++state.unowned;return;}
        if(state.render!=owner.render_id){state.render=owner.render_id;state.passes=0;state.unowned=0;}
        if(state.passes>=8){missing("native shadow pass limit (8)");return;}
        char label[160]{};std::snprintf(label,sizeof(label),"native-shadow%02u-%s-%016llX",++state.passes,p->second.shader.name.c_str(),p->second.shader.hash);
        l->draw_capture=true;l->shadow_pass=state.passes;l->draw_render=owner.render_id;
        pipeline_capture::bytes(owner.render_id,(std::string(label)+"-owner").c_str(),&owner,sizeof(owner));
        pipeline_capture::shader(owner.render_id,p->second.shader.bytes.data(),p->second.shader.bytes.size());
        if(!p->second.vertex.bytes.empty())pipeline_capture::shader(owner.render_id,p->second.vertex.bytes.data(),p->second.vertex.bytes.size());
        snapshot_locked(list,*l,p->second,std::string(label)+"-before",false);
    }catch(...){missing("native shadow before snapshot exception");}
}
void after(ID3D12GraphicsCommandList* list) noexcept {
    if(!pipeline_capture::active_render())return;
    try {std::lock_guard lock{state.mutex};auto* l=list_locked(list);
        if(!l || !l->draw_selected)return;
        l->draw_selected=false;const auto p=state.pipelines.find(l->pipeline);if(p==state.pipelines.end())return;
        if(l->draw_capture && l->draw_render==owner.render_id && pipeline_capture::matches(owner.render_id)) {
            char label[160]{};std::snprintf(label,sizeof(label),"native-shadow%02u-%s-%016llX-after",l->shadow_pass,p->second.shader.name.c_str(),p->second.shader.hash);
            snapshot_locked(list,*l,p->second,label,true);
        }
        writers_locked(*l,p->second,l->draw_owner);
    }catch(...){missing("native shadow after snapshot exception");}
}

// Opt-in isolation experiment. These are FH6 resource-binding methods, not
// D3D12 command-list entries. Their slot/ABI and both constant layouts were
// identified in 3.461.691.0 and are unchanged in 3.483.970.0 and 3.498.592.0.
using ParameterUpdate=void(__fastcall*)(void*);
ParameterUpdate temporal_original[2]{};
std::uintptr_t temporal_base{};
// Located by fh6_rva_map. Written once, before native_ready is published.
struct NativeAddresses {
    std::uintptr_t common_table{},strides{},starts{},allocate{},release{},cache{},view_table{},registry{};
};
NativeAddresses native_abi;
std::atomic<bool> native_ready{};
dlss::LogSink temporal_log{};
void temporal_perf_report() noexcept {
    const auto now=GetTickCount64();
    auto previous=temporal_perf.last_report_ms.load(std::memory_order_relaxed);
    if(now-previous<5000 || !temporal_perf.last_report_ms.compare_exchange_strong(previous,now))return;
    if(!temporal_log)return;
    LARGE_INTEGER frequency{};QueryPerformanceFrequency(&frequency);
    const double scale=frequency.QuadPart?1000.0/double(frequency.QuadPart):0.0;
    const auto copy_samples=temporal_perf.copy_samples.exchange(0);
    const auto copy_ticks=temporal_perf.copy_qpc_ticks.exchange(0);
    const auto submit_samples=temporal_perf.submit_samples.exchange(0);
    const auto submit_ticks=temporal_perf.submit_qpc_ticks.exchange(0);
    char line[620]{};
    std::snprintf(line,sizeof(line),
        "XRFB_TEMPORAL_PERF mode=%d copyCalls=%llu descriptors=%llu mirrorDriverCalls=%llu submitStateEntries=%llu gpuWaitCalls=%llu gpuSignals=%llu copySampleAvgUs=%.1f submitSampleAvgUs=%.1f fastMirrorLookups=%llu fastMirrorHits=%llu reusedBuffers=%llu savedWaits=%llu",
        temporal_perf_mode(),
        static_cast<unsigned long long>(temporal_perf.descriptor_batches.exchange(0)),
        static_cast<unsigned long long>(temporal_perf.descriptors.exchange(0)),
        static_cast<unsigned long long>(temporal_perf.mirror_driver_calls.exchange(0)),
        static_cast<unsigned long long>(temporal_perf.submitted_state_entries.exchange(0)),
        static_cast<unsigned long long>(temporal_perf.queue_wait_calls.exchange(0)),
        static_cast<unsigned long long>(temporal_perf.queue_signals.exchange(0)),
        copy_samples?double(copy_ticks)*scale*1000.0/double(copy_samples):0.0,
        submit_samples?double(submit_ticks)*scale*1000.0/double(submit_samples):0.0,
        static_cast<unsigned long long>(temporal_perf.fast_mirror_lookups.exchange(0)),
        static_cast<unsigned long long>(temporal_perf.fast_mirror_hits.exchange(0)),
        static_cast<unsigned long long>(temporal_perf.reused_copy_buffers.exchange(0)),
        static_cast<unsigned long long>(temporal_perf.saved_queue_waits.exchange(0)));
    temporal_log(line);
    if(temporal_perf_mode()>=9) {
        char extra[230]{};
        std::snprintf(extra,sizeof(extra),"XRFB_ISOLATE mode=%d historyCopyCandidates=%llu historyCopiesSkipped=%llu",
            temporal_perf_mode(),
            static_cast<unsigned long long>(temporal_perf.history_copy_jobs.exchange(0)),
            static_cast<unsigned long long>(temporal_perf.history_copy_skipped.exchange(0)));
        temporal_log(extra);
    }
    if(temporal_perf_mode()>=13) {
        char extra[270]{};
        std::snprintf(extra,sizeof(extra),
            "XRFB_SPARSE mode=%d ranges=%llu sourceViews=%llu clearedViews=%llu fastMirrorRanges=%llu",
            temporal_perf_mode(),
            static_cast<unsigned long long>(temporal_perf.sparse_ranges.exchange(0)),
            static_cast<unsigned long long>(temporal_perf.sparse_snapshots.exchange(0)),
            static_cast<unsigned long long>(temporal_perf.sparse_erasures.exchange(0)),
            static_cast<unsigned long long>(temporal_perf.fast_range_mirrors.exchange(0)));
        temporal_log(extra);
    }
}
std::array<std::atomic<UINT64>,7> temporal_results{};
std::atomic<ULONGLONG> temporal_report_time{};
std::atomic<bool> temporal_installed{};
std::atomic<int> temporal_switch_seen{-1};
enum TemporalResult : UINT {applied,already_zero,unowned,bad_descriptor,no_upload,bad_packet,exception};
bool guarded_read(std::uintptr_t address,void* out,std::size_t size) noexcept {
    if(!address)return false;
    __try {std::memcpy(out,reinterpret_cast<const void*>(address),size);return true;}
    __except(EXCEPTION_EXECUTE_HANDLER){return false;}
}
#include "native_shadow_history.inl"
#include "native_lighting_history.inl"
void capture_native_texture_bindings(void* self,bool forward,UINT64 shadow_gpu,
                                    const fh6::view_history::GuideOwnership& guide) {
    if(!pipeline_capture::matches(owner.render_id))return;
    // This is a CPU binding-callback snapshot. The command-list snapshots
    // separately establish the resources actually bound at the GPU operation;
    // cached handles here are not automatically labelled as history producers.
    struct Texture {
        UINT64 handle{},cpu{},resource{};
        UINT format{},flags{};
        Identity last_observed_shadow_writer{};
    };
    struct Snapshot {
        UINT version{1},forward{},flags{},count{23};
        Identity camera{};
        UINT64 generation{},parameter{},presentation{},processor{},common{},shader{},table{},shadow_gpu{};
        std::array<UINT64,23> sources{},handles{};
        std::array<Texture,3> candidate_textures{}; // Common t0, t2, t6.
    } snapshot;
    static_assert(sizeof(Snapshot)==736);
    snapshot.forward=forward?1U:0U;snapshot.camera=owner;snapshot.generation=guide.generation;
    snapshot.parameter=reinterpret_cast<std::uintptr_t>(self);
    snapshot.presentation=owner_presentation;snapshot.shadow_gpu=shadow_gpu;
    if(owner_presentation && guarded_read(owner_presentation+0x40,&snapshot.processor,8) && snapshot.processor &&
       guarded_read(snapshot.processor+0x30,&snapshot.common,8) && snapshot.common) {
        UINT64 table{};UINT count{};
        if(guarded_read(snapshot.common,&table,8) && table==native_abi.common_table &&
           guarded_read(snapshot.common+0x20,&count,4) && count==23) {
            snapshot.flags|=1U;
            if(guarded_read(snapshot.common+0x30,snapshot.sources.data(),sizeof(snapshot.sources)))snapshot.flags|=2U;
            if(guarded_read(snapshot.common+0x120,snapshot.handles.data(),sizeof(snapshot.handles)))snapshot.flags|=4U;
            if(guarded_read(snapshot.common+0x10,&snapshot.table,8))snapshot.flags|=8U;
            if(guarded_read(snapshot.processor+0x2C0,&snapshot.shader,8))snapshot.flags|=16U;
        }
    }
    std::lock_guard lock{state.mutex};
    if(state.binding_capture_render!=owner.render_id){state.binding_capture_render=owner.render_id;state.binding_capture_count=0;}
    if(state.binding_capture_count>=8)return;
    const UINT registers[]{0,2,6};
    if(snapshot.flags&4U)for(UINT i=0;i<3;++i) {
        auto& texture=snapshot.candidate_textures[i];texture.handle=snapshot.handles[registers[i]];
        const auto kind=texture.handle&7U;UINT64 stride{},start{};
        if(kind!=1 || !guarded_read(native_abi.strides+kind*8,&stride,8) || stride!=32 ||
           !guarded_read(native_abi.starts+kind*8,&start,8) || !start)continue;
        const auto index=((texture.handle&0xFFFFFFFFU)>>8)+((texture.handle>>32)>>15);
        if(index>(UINT64_MAX-start)/stride)continue;
        texture.cpu=start+index*stride;texture.flags|=1U;
        const auto view=view_at_locked(static_cast<SIZE_T>(texture.cpu));
        if(!view)continue;
        texture.flags|=2U;
        if(!live(view->life))continue;
        texture.flags|=4U;texture.resource=reinterpret_cast<UINT64>(view->resource);
        texture.format=static_cast<UINT>(view->format);
        if(view->supported)texture.flags|=8U;
        if(view->kind==Kind::srv)texture.flags|=16U;
        const auto resource=state.resources.find(view->resource);
        if(resource!=state.resources.end() && resource->second.life==view->life)
            texture.last_observed_shadow_writer=resource->second.last_shadow_writer;
    }
    char label[96]{};
    std::snprintf(label,sizeof(label),"native-shadow-binding-callback%02u-%s",++state.binding_capture_count,forward?"ForwardPlus":"main");
    pipeline_capture::bytes(owner.render_id,label,&snapshot,sizeof(snapshot));
}
// The binding callback still owns the active upload allocation and precedes
// shader resource binding/command submission. Never write a queued stale CBV.
UINT clear_temporal_weight(ID3D12Resource* resource,UINT64 offset,UINT bytes,
        UINT scales_offset,UINT weight_offset,float* previous,
        unsigned char* snapshot,bool bypass) noexcept {
    void* mapped{};const D3D12_RANGE reads{static_cast<SIZE_T>(offset),static_cast<SIZE_T>(offset+bytes)};
    __try {
        if(FAILED(resource->Map(0,&reads,&mapped)) || !mapped)return bad_packet;
        auto* packet=static_cast<unsigned char*>(mapped)+offset;
        float weight{},scales[4]{};
        std::memcpy(&weight,packet+weight_offset,4);
        std::memcpy(scales,packet+scales_offset,16);
        *previous=weight;std::memcpy(snapshot,packet,bytes);
        // A read-only capture records the packet verbatim. The stricter layout
        // checks below apply to the existing write experiment, not observation.
        if(!bypass){const D3D12_RANGE empty{};resource->Unmap(0,&empty);return applied;}
        bool valid=std::isfinite(weight) && weight>=0 && weight<=1;
        for(const auto scale:scales)valid=valid && std::isfinite(scale) && scale>=0 && scale<=16;
        if(!valid){const D3D12_RANGE empty{};resource->Unmap(0,&empty);return bad_packet;}
        const float zero=0;std::memcpy(packet+weight_offset,&zero,4);
        const D3D12_RANGE writes{static_cast<SIZE_T>(offset+weight_offset),static_cast<SIZE_T>(offset+weight_offset+4)};
        resource->Unmap(0,&writes);mapped=nullptr;
        return weight==0?already_zero:applied;
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        // The experiment never propagates an observer fault into rendering.
        return exception;
    }
}
void temporal_report(UINT result,bool forward,UINT64 gpu,float previous,Identity id) noexcept {
    if (!performance_diagnostics_enabled()) return;
    const auto count=temporal_results[result].fetch_add(1,std::memory_order_relaxed)+1;
    if(!temporal_log)return;
    if(result==applied && count==1) {
        char line[256]{};
        std::snprintf(line,sizeof(line),"Native shadow temporal bypass APPLIED variant=%s render=%llu eye=%u token=%u gpu=0x%llX historyWeight=%.6f->0",
            forward?"ForwardPlus":"main",id.render_id,id.eye,id.token.index,gpu,previous);
        temporal_log(line);
    }
    const auto now=GetTickCount64();auto last=temporal_report_time.load(std::memory_order_relaxed);
    if(now-last<5000 || !temporal_report_time.compare_exchange_strong(last,now,std::memory_order_relaxed))return;
    char line[320]{};
    std::snprintf(line,sizeof(line),"Native shadow temporal bypass counts applied=%llu alreadyZero=%llu unowned=%llu descriptorRejected=%llu uploadMissing=%llu packetRejected=%llu exceptions=%llu",
        temporal_results[0].load(),temporal_results[1].load(),temporal_results[2].load(),temporal_results[3].load(),
        temporal_results[4].load(),temporal_results[5].load(),temporal_results[6].load());
    temporal_log(line);
}
// The descriptor stride table is a qword array {0,32,32,32,32,32,8}, one entry
// per native descriptor kind. The reference build keeps it 116 bytes after the
// signature's flag byte; Steam 6.498.592.0 keeps it 84 bytes before. Find it by
// content near the starts table instead of trusting the fixed offset.
bool stride_table_at(std::uintptr_t address) noexcept {
    UINT64 table[7]{};
    if(!address || !guarded_read(address,table,sizeof(table)))return false;
    if(table[0]!=0 || table[6]!=8)return false;
    for(UINT i=1;i<6;++i) if(table[i]!=32)return false;
    return true;
}
// Returns true when native_abi.strides is a valid table, relocating it once.
bool locate_descriptor_strides() noexcept {
    static std::atomic<bool> relocated{};
    if(relocated.load(std::memory_order_acquire))return true;
    if(stride_table_at(native_abi.strides)){relocated.store(true,std::memory_order_release);return true;}
    // Rate-limited: the table is filled in by the game after startup.
    static std::atomic<ULONGLONG> next_try{};
    const auto now=GetTickCount64();
    if(now<next_try.load(std::memory_order_relaxed))return false;
    next_try.store(now+1000,std::memory_order_relaxed);
    std::uintptr_t found{};UINT matches{};
    for(std::uintptr_t a=native_abi.starts-0x200;a<=native_abi.starts+0x200;a+=8)
        if(stride_table_at(a)){found=a;++matches;}
    // The starts table (heap base per kind, entry 0 unused) always sits 112
    // bytes before the strides table, as in the reference build.
    const auto starts=found-112;
    UINT64 table[7]{};
    if(matches!=1 || !guarded_read(starts,table,sizeof(table)) || table[0])return false;
    for(UINT i=1;i<7;++i) if(!table[i])return false;
    const auto old_starts=native_abi.starts;
    std::atomic_ref<std::uintptr_t>{native_abi.starts}.store(starts,std::memory_order_release);
    std::atomic_ref<std::uintptr_t>{native_abi.strides}.store(found,std::memory_order_release);
    relocated.store(true,std::memory_order_release);
    if(temporal_log) {
        char line[200]{};
        std::snprintf(line,sizeof(line),"Native shadow descriptor tables relocated: strides rva=0x%llX starts rva=0x%llX (was 0x%llX)",
            static_cast<unsigned long long>(found-temporal_base),
            static_cast<unsigned long long>(starts-temporal_base),
            static_cast<unsigned long long>(old_starts-temporal_base));
        temporal_log(line);
    }
    return true;
}
void temporal_parameter(void* self,bool forward) noexcept {
    const bool requested=temporal_experiment_requested();
    const int previous_switch=temporal_switch_seen.exchange(requested?1:0,std::memory_order_relaxed);
    if(previous_switch!=(requested?1:0) && temporal_log)
        temporal_log(requested?"Native shadow temporal bypass toggle=ON":"Native shadow temporal bypass toggle=OFF (native blending enabled)");
    const bool capture_requested=pipeline_capture::matches(owner.render_id);
    const bool history_requested=dlss::native_shadow_same_eye_history();
    if(!requested && !capture_requested && !history_requested)return;
    UINT result=unowned;UINT64 gpu{};float previous{};const auto id=owner;
    const auto reject=[&](UINT reason) {
        if(requested)temporal_report(reason,forward,0,0,id);
        else pipeline_capture::missing(id.render_id,"native shadow binding callback: ownership or native CBV validation unavailable");
    };
    try {
        const auto guide=fh6::view_history::upload_history();
        if(history_requested)shadow_diag(sd_calls);
        const auto guide_reject=[&](ShadowDiag reason){if(history_requested)shadow_diag(reason);reject(result);};
        if(!id.found || !id.token.valid){guide_reject(sd_identity);return;}
        if(!guide.camera.found){guide_reject(sd_guide_missing);return;}
        if(guide.reset){guide_reject(sd_guide_reset);return;}
        if(guide.interval!=fh6::view_history::MotionInterval::same_eye){guide_reject(sd_guide_interval);return;}
        if(guide.camera.render_id!=id.render_id || guide.camera.eye!=id.eye ||
           guide.camera.token.index!=id.token.index || guide.camera.token.pointer!=id.token.pointer) {
            guide_reject(sd_guide_owner);return;
        }
        // Native handles encode descriptor type/index/offset. The tables and
        // NVIDIA CBV encoding below were verified in the inspected upload path.
        // Reject other descriptor encodings rather than interpreting them.
        UINT64 handle{},stride{},start{};
        const auto object=reinterpret_cast<std::uintptr_t>(self);
        if(!guarded_read(object+(forward?0xA8:0x80),&handle,8) || (handle&0xFF)!=9) {
            if(history_requested)shadow_diag(sd_bad_handle);
            reject(bad_descriptor);return;
        }
        if(!locate_descriptor_strides() ||
           !guarded_read(native_abi.strides+8,&stride,8) || stride!=32 ||
           !guarded_read(native_abi.starts+8,&start,8) || !start) {
            if(history_requested)shadow_diag(sd_bad_stride_start);
            reject(bad_descriptor);return;
        }
        const UINT64 index=((handle&0xFFFFFFFFU)>>8)+((handle>>32)>>15);
        if(index>(UINT64_MAX-start)/stride){reject(bad_descriptor);return;}
        struct Descriptor {UINT64 gpu;UINT size,encoding;};Descriptor descriptor{};
        const auto descriptor_address=start+stride*index;
        const UINT packet_size=forward?384U:832U;
        const UINT allocation_size=forward?512U:1024U;
        if(!guarded_read(descriptor_address,&descriptor,sizeof(descriptor)) ||
           descriptor.encoding!=0x1BCB6B7D || descriptor.size!=allocation_size ||
           !descriptor.gpu || (descriptor.gpu&255U)) {
            if(history_requested)shadow_diag(sd_bad_packet);
            static std::atomic<UINT> packet_detail{};
            if(temporal_log && packet_detail.fetch_add(1)<6) {
                char line[256]{};
                std::snprintf(line,sizeof(line),"Shadow history diag: packet %s handle=0x%llX index=%llu gpu=0x%llX size=%u encoding=0x%X (expected size %u)",
                    forward?"forward":"main",static_cast<unsigned long long>(handle),static_cast<unsigned long long>(index),
                    static_cast<unsigned long long>(descriptor.gpu),descriptor.size,descriptor.encoding,allocation_size);
                temporal_log(line);
            }
            reject(bad_descriptor);return;
        }
        gpu=descriptor.gpu;
        if(history_requested)history_parameter(forward,gpu,guide);
        if(!requested && !capture_requested)return;
        if(capture_requested)capture_native_texture_bindings(self,forward,gpu,guide);
        std::lock_guard lock{state.mutex};result=no_upload;
        for(auto& [ptr,upload]:state.experiment_uploads) {
            auto& r=upload.resource;
            if(!live(r.life) || !r.address || gpu<r.address || gpu-r.address>r.desc.Width ||
               allocation_size>r.desc.Width-(gpu-r.address))continue;
            Descriptor current{};UINT64 current_handle{};
            if(!guarded_read(descriptor_address,&current,sizeof(current)) ||
               std::memcmp(&current,&descriptor,sizeof(current)) ||
               !guarded_read(object+(forward?0xA8:0x80),&current_handle,8) || current_handle!=handle) {
                result=bad_descriptor;break;
            }
            std::array<unsigned char,832> native{};
            result=clear_temporal_weight(ptr,gpu-r.address,packet_size,forward?0x120:0x2C0,
                forward?0x130:0x2D0,&previous,native.data(),requested);
            upload.touched=++state.experiment_clock;
            if((result==applied || result==already_zero) && pipeline_capture::matches(id.render_id) && state.experiment_capture!=id.render_id) {
                state.experiment_capture=id.render_id;
                pipeline_capture::bytes(id.render_id,requested?"native-shadow-temporal-before":"native-shadow-temporal-native",native.data(),packet_size);
                if(requested) {
                    const float zero=0;std::memcpy(native.data()+(forward?0x130:0x2D0),&zero,4);
                    pipeline_capture::bytes(id.render_id,"native-shadow-temporal-submitted",native.data(),packet_size);
                }
            }
            break;
        }
    }catch(...){result=exception;}
    if(requested)temporal_report(result,forward,gpu,previous,id);
    else if(result!=applied && result!=already_zero)
        pipeline_capture::missing(id.render_id,"native shadow binding callback: native constant upload unavailable");
}
__declspec(guard(nocf)) void __fastcall temporal_main(void* self) {
    temporal_original[0](self);temporal_parameter(self,false);
}
__declspec(guard(nocf)) void __fastcall temporal_forward(void* self) {
    temporal_original[1](self);temporal_parameter(self,true);
}
void remember_experiment_upload(ID3D12Resource* ptr,const Resource& r) {
    if(!temporal_installed.load(std::memory_order_acquire) || !r.upload || !r.address ||
       r.desc.Dimension!=D3D12_RESOURCE_DIMENSION_BUFFER || r.desc.Width<512)return;
    // Weak metadata only: this cache does not keep scene/upload resources alive.
    if(state.experiment_uploads.size()>=256 && !state.experiment_uploads.contains(ptr)) {
        auto oldest=state.experiment_uploads.begin();
        for(auto it=state.experiment_uploads.begin();it!=state.experiment_uploads.end();++it)
            if(!live(it->second.resource.life) || it->second.touched<oldest->second.touched)oldest=it;
        state.experiment_uploads.erase(oldest);
    }
    state.experiment_uploads[ptr]={r,++state.experiment_clock};
}
} // namespace (private observer implementation)

// Notifications called by the single command-list hook owner. None forward a
// D3D12 API call or modify a vtable, and observer failures cannot skip a call.
unsigned command_hook_mask() noexcept {
    const auto history_mask=history_installed.load(std::memory_order_acquire) && state.installed?15U:0U;
    return history_mask | (observer_level()==3 && state.installed ? command_mask() : 0U);
}
ID3D12DescriptorHeap* descriptor_heap(D3D12_GPU_DESCRIPTOR_HANDLE handle) noexcept {
    try {
        const auto* entry=descriptor_store(handle.ptr,1,true);
        return entry && entry->type==D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ? entry->heap : nullptr;
    }catch(...){return nullptr;}
}
void on_reset(ID3D12GraphicsCommandList* l,ID3D12PipelineState* p) noexcept {try{history_reset(l);reset_state(l,p);}catch(...){}}
void on_clear(ID3D12GraphicsCommandList* l,ID3D12PipelineState* p) noexcept {try{clear_state(l,p);}catch(...){}}
void on_pipeline(ID3D12GraphicsCommandList* l,ID3D12PipelineState* p) noexcept {try{pipeline_state(l,p);}catch(...){}}
void on_heaps(ID3D12GraphicsCommandList* l,UINT n,ID3D12DescriptorHeap* const* h) noexcept {try{heaps_state(l,n,h);}catch(...){}}
void on_signature(ID3D12GraphicsCommandList* l,bool g,ID3D12RootSignature* r) noexcept {try{signature_state(l,g,r);}catch(...){}}
void on_table(ID3D12GraphicsCommandList* l,bool g,UINT p,D3D12_GPU_DESCRIPTOR_HANDLE h) noexcept {try{table_state(l,g,p,h);history_bind(l,g,p,h);}catch(...){}}
void on_cbv(ID3D12GraphicsCommandList* l,bool g,UINT p,UINT64 a) noexcept {try{cbv_state(l,g,p,a);}catch(...){}}
void on_constants(ID3D12GraphicsCommandList* l,bool g,UINT p,UINT n,const void* v,UINT o) noexcept {try{constants_state(l,g,p,n,v,o);}catch(...){}}
void on_targets(ID3D12GraphicsCommandList* l,UINT n,const D3D12_CPU_DESCRIPTOR_HANDLE* r,BOOL c) noexcept {try{targets_state(l,n,r,c);}catch(...){}}
void on_barriers(ID3D12GraphicsCommandList* l,UINT n,const D3D12_RESOURCE_BARRIER* b) noexcept {try{barriers_state(l,n,b);}catch(...){}}
void on_enhanced(ID3D12GraphicsCommandList* l,UINT n,const D3D12_BARRIER_GROUP* b) noexcept {try{enhanced_state(l,n,b);}catch(...){}}
void on_before(ID3D12GraphicsCommandList* l,bool c) noexcept {try{lighting_before(l,c);}catch(...){}try{history_before(l,c?1:0);}catch(...){}if(!command_passthrough())before(l,c);}
void on_after(ID3D12GraphicsCommandList* l) noexcept {try{lighting_after(l);}catch(...){}try{history_after(l);}catch(...){}if(!command_passthrough())after(l);}
void on_indirect(ID3D12GraphicsCommandList* list,ID3D12CommandSignature* signature) noexcept {
    if(copying || command_passthrough())return;
    try{history_before(list,-1);}catch(...){}
    try {
        command_event(6,list,reinterpret_cast<UINT64>(signature));
        // ExecuteIndirect invalidates affected root arguments. Preserve that
        // conservative invalidation without a renderer-wide lock per draw.
        if(auto* l=list_fast(list)){auto* gr=l->graphics.root;auto* cr=l->compute.root;
            invalidate_bindings(l->graphics,gr);invalidate_bindings(l->compute,cr);}
    }catch(...){}
}

bool submission_has_temporal_work(UINT count,ID3D12CommandList* const* lists,bool include_states) {
    for(UINT i=0;i<count;++i) {
        auto* command=reinterpret_cast<ID3D12GraphicsCommandList*>(lists[i]);
        if(history_has_work(command,4U))return true;
        if(include_states)if(const auto* local=list_fast(command);local && local->state_updates)return true;
    }
    return false;
}
void prepare_submission(ID3D12CommandQueue* queue,UINT count,ID3D12CommandList* const* lists) noexcept {
    if(!queue || !lists || !history_installed.load() || !submission_has_temporal_work(count,lists,false))return;
    try {
        std::lock_guard lock{state.mutex};auto& h=history_state();
        // Queue waits order the *subsequent* command lists. Waiting twice on
        // the same (fence, value=1) inside one ExecuteCommandLists submission
        // cannot add ordering. Cache failures too so each batch is marked.
        std::vector<std::pair<ID3D12Fence*,HRESULT>> waited;
        waited.reserve(16);
        const auto wait_for=[&](ID3D12Fence* fence)->HRESULT {
            if(fence->GetCompletedValue()==1)return S_OK;
            for(const auto& [previous,result]:waited)if(previous==fence) {
                    temporal_perf.saved_queue_waits.fetch_add(1,std::memory_order_relaxed);
                    return result;
                }
            temporal_perf.queue_wait_calls.fetch_add(1,std::memory_order_relaxed);
            const HRESULT result=queue->Wait(fence,1);
            waited.emplace_back(fence,result);
            return result;
        };
        for(UINT i=0;i<count;++i) {
            const auto it=h.batches.find(reinterpret_cast<ID3D12GraphicsCommandList*>(lists[i]));
            if(it==h.batches.end())continue;
            for(const auto& reader:it->second->readers)
                if(FAILED(wait_for(reader->ready.Get()))) {
                    it->second->failed=true;
                    if(temporal_log)temporal_log("Native shadow per-eye history queue wait failed; retaining GPU leases");
                }
            for(const auto& producer:it->second->predecessors)
                if(FAILED(wait_for(producer->ready.Get()))) {
                    it->second->failed=true;
                    if(temporal_log)temporal_log("Native shadow pixel history producer wait failed; retaining GPU leases");
                }
        }
    }catch(...){}
}
void submitted(ID3D12CommandQueue* queue,UINT count,ID3D12CommandList* const* lists) noexcept {
    if(!queue || !lists || !history_installed.load())return;
    if(!submission_has_temporal_work(count,lists,true)){temporal_perf_report();return;}
    try {
        static std::atomic<UINT64> submit_count{};
        TemporalSample timer{temporal_perf.submit_samples,temporal_perf.submit_qpc_ticks,
                             submit_count.fetch_add(1,std::memory_order_relaxed)};
        std::lock_guard lock{state.mutex};auto& h=history_state();
        for(UINT i=0;i<count;++i) {
            if(temporal_perf_mode()!=3 && temporal_perf_mode()!=10)if(auto* local=list_locked(reinterpret_cast<ID3D12GraphicsCommandList*>(lists[i]));local && local->state_updates) {
                for(const auto& [resource,mips]:local->colour_mips) {
                    if(state.submitted_colour_mips.size()>=256 && !state.submitted_colour_mips.contains(resource))
                        std::erase_if(state.submitted_colour_mips,[](const auto& item){
                            return std::none_of(item.second.begin(),item.second.end(),[](const auto& m){return live(m.life);});});
                    if(state.submitted_colour_mips.size()<256 || state.submitted_colour_mips.contains(resource)) {
                        auto& submitted=state.submitted_colour_mips[resource];
                        for(UINT mip=0;mip<16;++mip)if(mips[mip].life)submitted[mip]=mips[mip];
                    }
                }
                for(const auto& [resource,observed]:local->states) {
                    temporal_perf.submitted_state_entries.fetch_add(1,std::memory_order_relaxed);
                    if(!observed.known || !live(observed.life)){state.submitted_states.erase(resource);continue;}
                    if(state.submitted_states.size()<maximum_tracked_resources || state.submitted_states.contains(resource))
                        state.submitted_states[resource]=observed;
                }
            }
            const auto it=h.batches.find(reinterpret_cast<ID3D12GraphicsCommandList*>(lists[i]));
            if(it==h.batches.end())continue;
            auto batch=it->second;batch->submitted=true;
            temporal_perf.queue_signals.fetch_add(1,std::memory_order_relaxed);
            if(FAILED(queue->Signal(batch->fence.Get(),1)))batch->failed=true;
            for(const auto& writer:batch->writers)writer->submitted=!batch->failed;
            for(const auto& producer:batch->productions)producer->submitted=!batch->failed;
            if(!batch->readers.empty() && !batch->failed) {
                static bool reported{};
                if(!reported && temporal_log) {
                    reported=true;
                    temporal_log("Native shadow per-eye history ACTIVE: exact replacement table submitted; paired same-eye N-2 textures, producer waits and reader retirement fences enabled");
                }
            }
            history_set_work_locked(reinterpret_cast<ID3D12GraphicsCommandList*>(lists[i]),0,false);
            h.retiring.push_back(batch);h.batches.erase(it);
        }
        history_retire_locked();
    }catch(...){}
    temporal_perf_report();
}

void resource(ID3D12Resource* ptr) noexcept {
    if(!ptr || copying || (observer_level()<2 && !temporal_installed.load(std::memory_order_acquire)))return;
    try {std::lock_guard lock{state.mutex};const auto old=state.resources.find(ptr);
        if(old!=state.resources.end() && live(old->second.life)){remember_experiment_upload(ptr,old->second);return;}
        if(const auto upload=state.experiment_uploads.find(ptr);upload!=state.experiment_uploads.end() && live(upload->second.resource.life))return;
        if(state.resources.size()>=maximum_tracked_resources) {
            static UINT cleanup_attempts{};
            if((cleanup_attempts++ & 1023U)==0) {
                std::erase_if(state.resources,[](const auto& item){return !live(item.second.life);});
                std::erase_if(state.submitted_states,[](const auto& item){return !live(item.second.life);});
            }
        }
        const bool capture_room=state.resources.size()<maximum_tracked_resources;
        if(!capture_room && !temporal_installed.load(std::memory_order_acquire)){++state.overflows;return;}
        Resource r;r.desc=ptr->GetDesc();
        D3D12_HEAP_PROPERTIES heap{};D3D12_HEAP_FLAGS flags{};
        r.upload=SUCCEEDED(ptr->GetHeapProperties(&heap,&flags)) && heap.Type==D3D12_HEAP_TYPE_UPLOAD;
        if(r.desc.Dimension==D3D12_RESOURCE_DIMENSION_BUFFER)r.address=ptr->GetGPUVirtualAddress();
        if(observer_level()<2 && !history_installed.load() && (!r.upload || !r.address))return;
        if(!capture_room && (!r.upload || !r.address)){++state.overflows;return;}
        r.life=lifetime(ptr);if(!live(r.life))return;
        if(state.descriptor_generation==UINT_MAX){++state.overflows;return;}
        r.descriptor_generation=++state.descriptor_generation;
        remember_experiment_upload(ptr,r);
        if(observer_level()<2 && !history_installed.load())return;
        if(!capture_room){++state.overflows;return;}
        publish_temporal_state_resource_locked(ptr,r);
        state.resources[ptr]=std::move(r);
    }catch(...){}
}
// Order matches the launcher's address list (MainWindow.xaml.cs).
constexpr std::array<std::uintptr_t,13> binding_references{
    0x6ABC7C0,0x6ABC7E8,0x6ABC240,0x37FEFC0,0x3803F60,0x3804430,0xA9ACB50,0xA9ACAE0,
    0x29AA1A0,0x29ABBD0,0x359FBA0,0x640A030,0x8F6FD80};
std::atomic<std::uint32_t> binding_report{};
void report_bindings(const std::uint32_t phase) noexcept {
    std::uint32_t found{};
    for(std::size_t i=0;i<binding_references.size();++i)
        if(FH6_RVA(binding_references[i]))found|=1U<<i;
    binding_report.store(phase|(found<<2U),std::memory_order_release);
}
std::uint32_t address_report() noexcept {return binding_report.load(std::memory_order_acquire);}
void install_native_bindings() noexcept {
    const auto log=temporal_log;
    const auto give_up=[&](const char* reason) {
        // Tracking without the native bindings has no consumer.
        history_installed.store(false,std::memory_order_release);
        temporal_installed.store(false,std::memory_order_release);
        report_bindings(3U);
        if(log)log(reason);
    };
    // FH6 finishes preparing its code a little after launch. complete() paces
    // the actual image scans; this loop only waits for them.
    const auto deadline=GetTickCount64()+60'000;
    while(!fh6::rva_map::complete()) {
        if(GetTickCount64()>deadline) {
            fh6::rva_map::report(log);
            give_up("Native shadow per-eye history unavailable: FH6 binding addresses not found in this game version");return;
        }
        report_bindings(1U);
        Sleep(250);
    }
    fh6::rva_map::report(log);
    const auto at=[](std::uintptr_t rva){return rva?temporal_base+rva:0;};
    native_abi.common_table=at(FH6_RVA(0x6ABC240));
    native_abi.strides=at(FH6_RVA(0xA9ACB50));
    native_abi.starts=at(FH6_RVA(0xA9ACAE0));
    native_abi.allocate=at(FH6_RVA(0x29AA1A0));
    native_abi.release=at(FH6_RVA(0x29ABBD0));
    native_abi.cache=at(FH6_RVA(0x359FBA0));
    native_abi.view_table=at(FH6_RVA(0x640A030));
    native_abi.registry=at(FH6_RVA(0x8F6FD80));
    // Main, ForwardPlus and common parameter binding methods and their slots.
    const std::array<std::uintptr_t,3> slots{at(FH6_RVA(0x6ABC7C0)),at(FH6_RVA(0x6ABC7E8)),
        native_abi.common_table?native_abi.common_table+8:0};
    const std::array<std::uintptr_t,3> methods{at(FH6_RVA(0x37FEFC0)),at(FH6_RVA(0x3803F60)),at(FH6_RVA(0x3804430))};
    for(const auto address:{native_abi.strides,native_abi.starts,native_abi.allocate,native_abi.release,native_abi.cache,native_abi.view_table,native_abi.registry})
        if(!address){give_up("Native shadow per-eye history unavailable: an FH6 binding address is missing");return;}
    for(UINT i=0;i<3;++i) {
        std::uintptr_t method{};
        if(!slots[i] || !methods[i] || !guarded_read(slots[i],&method,8) || method!=methods[i]) {
            give_up("Native shadow per-eye history unavailable: native binding slot/method changed");return;
        }
    }
    temporal_original[0]=reinterpret_cast<ParameterUpdate>(methods[0]);
    temporal_original[1]=reinterpret_cast<ParameterUpdate>(methods[1]);
    common_original=reinterpret_cast<ParameterUpdate>(methods[2]);
    native_ready.store(true,std::memory_order_release);
    const std::array<void*,3> replacements{reinterpret_cast<void*>(&temporal_main),
        reinterpret_cast<void*>(&temporal_forward),reinterpret_cast<void*>(&history_common)};
    for(UINT i=0;i<3;++i) {
        if(patch(reinterpret_cast<void**>(slots[i]),replacements[i]))continue;
        while(i--)patch(reinterpret_cast<void**>(slots[i]),reinterpret_cast<void*>(methods[i]));
        native_ready.store(false,std::memory_order_release);
        give_up("Native shadow per-eye history unavailable: binding slot protection failed");return;
    }
    report_bindings(2U);
    if(log)log("Native shadow per-eye history READY: shadow, AO, bounce and scene-colour histories; N-2 guides and native blending retained; no F5 required");
}
void start_temporal_experiment(dlss::LogSink log) noexcept {
    static bool attempted{};if(attempted)return;attempted=true;temporal_log=log;
    if(log)log("Native temporal performance: indexed descriptors, local bindings/states, temporal PSO prefilter and selective submissions; legacy isolation INI ignored");
    if(temporal_perf_mode()==1) {
        if(log)log("XRFB_TEMPORAL_PERF mode=1: skipped all temporal callback/history hooks for A/B isolation");
        return;
    }
    if(log) {
        char diagnostic[260]{};std::snprintf(diagnostic,sizeof(diagnostic),
            "XRFB_TEMPORAL_PERF mode=%d 9=no-mirror-driver 10=no-submit-map 11=no-copy-work 12=no-descriptor-meta 13=sparse-metadata 14=sparse+contiguous-mirror",temporal_perf_mode());
        log(diagnostic);
    }
    // Production per-eye history repair is installed in every build. Optional
    // diagnostic captures and temporal bypass use separate runtime guards.
    // Resource tracking has to begin before FH6 creates its resources, but the
    // game's own code may not be readable yet. Enable tracking now; the native
    // binding hooks follow once every FH6 address has been located.
    temporal_base=reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    temporal_installed.store(true,std::memory_order_release);
    history_installed.store(true,std::memory_order_release);
    try {std::thread(&install_native_bindings).detach();}
    catch(...) {
        temporal_installed.store(false);history_installed.store(false);
        binding_report.store(3U,std::memory_order_release);
        if(log)log("Native shadow per-eye history unavailable: address worker could not start");
    }
}
void initialize(ID3D12Device* device,dlss::LogSink log) noexcept {
    const unsigned level=observer_level();
    if(!device)return;
    // Log the level from the actual hooked process. An environment variable set
    // only in the CheekyRender launcher shell might never reach the FH6 process.
    static std::atomic<bool> reported{false};
    if(!reported.exchange(true,std::memory_order_relaxed) && log) {
        char message[176]{};
        std::snprintf(message,sizeof(message),
            "F5 native shadow observer: process environment level=%u (%s)",
            level,level ? "experimental hooks requested" : "disabled; normal F5 capture only");
        log(message);
    }
    const bool history=history_installed.load(std::memory_order_acquire);
    if(!level && !history)return; // Keep the preexisting F5 pipeline capture intact.
    try {
        std::lock_guard lock{state.mutex};
        state.log=log;
        if(state.installed)return;
        state.device=device;
        pipeline_capture::initialize(device,log);
        auto** v=*reinterpret_cast<void***>(device);
        if(!v)return;
        bool ok=true;
        // Shader discovery remains independently controlled by the observer.
        if(level || history) {
            graphics_original=reinterpret_cast<Graphics>(v[10]);
            compute_original=reinterpret_cast<Compute>(v[11]);
            root_original=reinterpret_cast<CreateRoot>(v[16]);
            ok=patch(&v[10],reinterpret_cast<void*>(&graphics));
            ok=patch(&v[11],reinterpret_cast<void*>(&compute)) && ok;
            ok=patch(&v[16],reinterpret_cast<void*>(&create_root)) && ok;
            ComPtr<ID3D12Device2> d2;
            if(SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d2)))) {
                auto** table=*reinterpret_cast<void***>(d2.Get());
                // ID3D12Device2::CreatePipelineState is slot 47, NOT slot 50.
                // Slot 50 is ID3D12Device3::EnqueueMakeResident. Hooking it with
                // the Stream signature corrupts the call and can crash startup.
                stream_original=reinterpret_cast<Stream>(table[47]);
                ok=patch(&table[47],reinterpret_cast<void*>(&stream)) && ok;
            }
        }
        if(level>=3 || history) {
            create_heap_original=reinterpret_cast<CreateHeap>(v[14]);
            ok=patch(&v[14],reinterpret_cast<void*>(&create_descriptor_heap)) && ok;
        }
        if(level>=2 || history) {
            // ID3D12Device::CreateDescriptorHeap is slot 14. Register only
            // shader-visible heaps and resolve active heaps at root-table binds.
            // We deliberately never hook command-list SetDescriptorHeaps (28).
            cbv_original=reinterpret_cast<Cbv>(v[17]);
            srv_original=reinterpret_cast<Srv>(v[18]);
            uav_original=reinterpret_cast<Uav>(v[19]);
            rtv_original=reinterpret_cast<Rtv>(v[20]);
            copy_original=reinterpret_cast<Copy>(v[23]);
            simple_original=reinterpret_cast<CopySimple>(v[24]);
            ok=patch(&v[17],reinterpret_cast<void*>(&cbv)) && ok;
            ok=patch(&v[18],reinterpret_cast<void*>(&srv)) && ok;
            ok=patch(&v[19],reinterpret_cast<void*>(&uav)) && ok;
            ok=patch(&v[20],reinterpret_cast<void*>(&rtv)) && ok;
            ok=patch(&v[23],reinterpret_cast<void*>(&copy)) && ok;
            ok=patch(&v[24],reinterpret_cast<void*>(&simple)) && ok;
        }
        state.installed=true;
        char message[200]{};
        std::snprintf(message,sizeof(message),
            "F5 native shadow observer: stage %u of 3 device hooks installed, status=%s",level,ok?"ok":"partial");
        emit(message);
    }catch(...){emit("F5 native shadow observer: initialization threw C++ exception");}
}
void register_command(ID3D12GraphicsCommandList* list) noexcept {
    if(!list || command_hook_mask()==0U)return;
    try {
        ComPtr<ID3D12GraphicsCommandList7> l7;
        const bool enhanced=SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l7)));
        auto** table=*reinterpret_cast<void***>(list);
        const bool same=!enhanced || *reinterpret_cast<void***>(l7.Get())==table;
        std::lock_guard lock{state.mutex};
        // Published metadata pointers require stable map nodes. Reuse a dead
        // address in place; never erase a node behind a recording-thread cache.
        if(state.lists.size()>=4096 && !state.lists.contains(list)){++state.overflows;return;}
        if(auto it=state.lists.find(list);it!=state.lists.end() && live(it->second.life))return;
        List entry;entry.life=lifetime(list);entry.states_supported=same;
        if(!live(entry.life)){++state.overflows;return;}
        auto& local=state.lists[list];local=std::move(entry);
        publish_command_metadata_locked(list,local);
    }catch(...){emit("F5 native shadow observer: command-list registration threw");}
}
Scope::Scope(Identity id,std::uintptr_t presentation,UINT qualification) noexcept : previous_(owner),previous_presentation_(owner_presentation) {
    owner=id;owner_presentation=id.found?presentation:0;
    try{command_event(1,nullptr,presentation,false,qualification);}catch(...){}
}
Scope::~Scope() {try{command_event(2,nullptr);}catch(...){}owner=previous_;owner_presentation=previous_presentation_;}
void finish(std::uint64_t render) noexcept {
    if(!pipeline_capture::matches(render))return;
    try {
        const unsigned level=observer_level();
        std::lock_guard lock{state.mutex};
        // Preserve the original four-word summary format for existing readers.
        const std::array<UINT,4> info{
            state.render==render?state.passes:0,state.candidates,state.unowned,state.overflows};
        pipeline_capture::bytes(render,"native-shadow-observer-summary",info.data(),sizeof(info));
        // Versioned diagnostic metadata. It distinguishes an observer that was
        // OFF in the game's process from a running observer that saw no PSOs.
        const std::array<UINT,6> status{
            1U,level,state.installed?1U:0U,state.pipelines_seen,
            static_cast<UINT>(state.lists.size()),state.candidates};
        pipeline_capture::bytes(render,"native-shadow-observer-status",status.data(),sizeof(status));
        UINT graphics{},compute{};
        for(const auto& [ptr,pipeline]:state.pipelines)if(live(pipeline.life)) {
            if(pipeline.compute)++compute;else ++graphics;
        }
        const std::array<UINT,7> registry{1U,512U,512U,graphics,compute,state.pipeline_rejections[0],state.pipeline_rejections[1]};
        pipeline_capture::bytes(render,"native-shadow-pipeline-registry",registry.data(),sizeof(registry));
        std::array<UINT64,10> experiment{1U,temporal_experiment_requested()?1U:0U,temporal_installed.load(std::memory_order_acquire)?1U:0U};
        for(UINT i=0;i<temporal_results.size();++i)experiment[3+i]=temporal_results[i].load(std::memory_order_relaxed);
        pipeline_capture::bytes(render,"native-shadow-temporal-experiment-status",experiment.data(),sizeof(experiment));
        LARGE_INTEGER frequency{};QueryPerformanceFrequency(&frequency);
        const std::array<UINT64,9> lifetime_info{1U,static_cast<UINT64>(frequency.QuadPart),
            state.lifetime_calls[0],state.lifetime_calls[1],state.lifetime_calls[2],
            state.lifetime_calls[3],state.lifetime_calls[4],state.lifetime_calls[5],state.recent_count};
        pipeline_capture::bytes(render,"native-shadow-lifetime-counters",lifetime_info.data(),sizeof(lifetime_info));
        if(state.recent_count) {
            std::array<State::Event,64> recent{};
            const auto start=(state.recent_next+state.recent_candidates.size()-state.recent_count)%state.recent_candidates.size();
            for(UINT i=0;i<state.recent_count;++i)recent[i]=state.recent_candidates[(start+i)%state.recent_candidates.size()];
            pipeline_capture::bytes(render,"native-shadow-recent-candidate-events",recent.data(),state.recent_count*sizeof(State::Event));
        }
        const std::array<UINT,12> trace{1U,state.trace_render==render?state.event_count:0U,
            state.trace_render==render?state.event_overflow:0U,sizeof(State::Event),
            state.trace_render==render?state.calls[0]:0U,state.trace_render==render?state.calls[1]:0U,
            state.trace_render==render?state.calls[2]:0U,state.trace_render==render?state.calls[3]:0U,
            state.trace_render==render?state.calls[4]:0U,state.trace_render==render?state.calls[5]:0U,
            state.trace_render==render?state.calls[6]:0U,state.trace_render==render?state.calls[7]:0U};
        pipeline_capture::bytes(render,"native-shadow-selection-counters",trace.data(),sizeof(trace));
        if(trace[1])pipeline_capture::bytes(render,"native-shadow-selection-events",state.events.data(),trace[1]*sizeof(State::Event));
        if(info[0])return;
        const char* reason =
            level==0 ? "native shadow: observer disabled in this process (XRFB_SHADOW_OBSERVER_LEVEL=0/unset)" :
            !state.installed ? "native shadow: observer requested but device hooks not installed" :
            level<3 ? "native shadow: observer in discovery-only mode (level 3 required for pass captures)" :
            status[4]==0 ? "native shadow: no command lists registered with the single hook owner" :
            state.pipelines_seen==0 ? "native shadow: no pipeline creations seen after observer installed" :
            state.candidates==0 ? "native shadow: observed PSOs, but no shadow-mask temporal/CSM/close-contact shader names matched" :
            trace[11] ? "native shadow: candidate ExecuteIndirect observed; indirect argument bindings not captured" :
            trace[9]==0 ? "native shadow: candidate PSOs discovered but no candidate operation observed during this capture" :
            trace[10]==0 ? "native shadow: candidate operations observed but no matching owned main Render scope" :
            "native shadow: owned candidate operation observed; inspect selection events and binding eligibility";
        pipeline_capture::missing(render,reason);
    }catch(...){}
}
}

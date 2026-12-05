#include "pipeline_capture.hpp"
#include "afw_history.hpp"
#include "d3d12_command_owner.hpp"
#include "gpu_crash_diagnostics.hpp"
#include <Windows.h>
#include <wrl/client.h>
#include <array>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

// Adapted from ClarkCheekyKent/UEVR-ACR-AFW src/mods/vr/AFWCockpitFix.cpp.
// Original shader assets retain their supplied bytes and license attribution.
namespace xrfb::afw::history {
namespace {
using Microsoft::WRL::ComPtr;
#include "afw_shaders/original42.inc"
#include "afw_shaders/original47.inc"
#include "afw_shaders/original50.inc"
#include "afw_shaders/original51.inc"
#include "afw_shaders/original52.inc"
#include "afw_shaders/pd20260821/original43.inc"
#include "afw_shaders/pd20260821/original48.inc"
#include "afw_shaders/pd20260821/original51.inc"
#include "afw_shaders/pd20260821/original52.inc"
#include "afw_shaders/pd20260821/original53.inc"
using Create = HRESULT (STDMETHODCALLTYPE*)(ID3D12Device*,const D3D12_COMPUTE_PIPELINE_STATE_DESC*,REFIID,void**);
Create create_original{};
std::mutex mutex;
dlss::LogSink log{};
void** device_table{};
struct Bytes { const void* data{}; SIZE_T size{}; };
constexpr unsigned cutoff_count = 6U;
constexpr unsigned runtime_count = 2U; // Legacy combined CB / PureDark split CBs.
using RuntimeVariants = std::array<std::array<std::array<Bytes,cutoff_count>,4>,2>;
std::array<RuntimeVariants,runtime_count> variants;
std::array<std::array<Bytes,cutoff_count>,runtime_count> masks;
bool assets_ready{};
std::atomic<unsigned> ready{};
struct Pair {
    ComPtr<ID3D12PipelineState> original;
    std::array<ComPtr<ID3D12PipelineState>,cutoff_count> masks;
    std::array<ComPtr<ID3D12PipelineState>,cutoff_count> history;
    std::array<ComPtr<ID3D12PipelineState>,cutoff_count> traffic_history;
    unsigned shader{};
};
std::vector<Pair> pairs;
thread_local ID3D12GraphicsCommandList* active_list{};
thread_local std::uint32_t active_options{};
thread_local D3D12_GPU_DESCRIPTOR_HANDLE active_traffic{};
thread_local bool traffic_pipeline{};
#if XRFB_GPU_CRASH_DIAGNOSTICS
thread_local unsigned active_shader{};
#endif
#if XRFB_AFW_HISTORY_TRACE
thread_local Bindings* active_bindings{};
#endif

void emit(const char* message) noexcept { if(log) log(message); }
bool load_assets() noexcept {
    HMODULE module{};
    if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&load_assets),&module)) return false;
    const auto resource=FindResourceW(module,MAKEINTRESOURCEW(101),RT_RCDATA);
    if(!resource) return false;
    const auto size=SizeofResource(module,resource);
    const auto handle=LoadResource(module,resource);
    const auto* bytes=static_cast<const unsigned char*>(LockResource(handle));
    constexpr unsigned variants_per_runtime = 2U * 4U * cutoff_count;
    constexpr unsigned variant_count = runtime_count * variants_per_runtime;
    constexpr unsigned header_size = 12U + variant_count * 8U;
    if(!bytes || size<header_size || std::memcmp(bytes,"AFWHRNG3",8U)) return false;
    unsigned count{}; std::memcpy(&count,bytes+8U,4U);
    if(count!=variant_count) return false;
    for(unsigned i{};i<count;++i) {
        unsigned offset{},length{};
        std::memcpy(&offset,bytes+12U+i*8U,4U); std::memcpy(&length,bytes+16U+i*8U,4U);
        if(offset<header_size || length<4U || length>size || offset>size-length || std::memcmp(bytes+offset,"DXBC",4U)) return false;
        variants[i/variants_per_runtime][(i/(4U*cutoff_count))%2U]
            [(i/cutoff_count)%4U][i%cutoff_count]={bytes+offset,length};
    }
    const auto mask_resource=FindResourceW(module,MAKEINTRESOURCEW(102),RT_RCDATA);
    if(!mask_resource) return false;
    const auto mask_size=SizeofResource(module,mask_resource);
    const auto* mask_bytes=static_cast<const unsigned char*>(LockResource(LoadResource(module,mask_resource)));
    constexpr unsigned mask_count=runtime_count*cutoff_count;
    constexpr unsigned mask_header=12U+mask_count*8U;
    if(!mask_bytes || mask_size<mask_header || std::memcmp(mask_bytes,"AFWMASK1",8U)) return false;
    std::memcpy(&count,mask_bytes+8U,4U);
    if(count!=mask_count) return false;
    for(unsigned i=0;i<count;++i) {
        unsigned offset{},length{};
        std::memcpy(&offset,mask_bytes+12U+i*8U,4U); std::memcpy(&length,mask_bytes+16U+i*8U,4U);
        if(offset<mask_header || length<4U || length>mask_size || offset>mask_size-length || std::memcmp(mask_bytes+offset,"DXBC",4U)) return false;
        masks[i/cutoff_count][i%cutoff_count]={mask_bytes+offset,length};
    }
    return true;
}
__declspec(guard(nocf)) HRESULT STDMETHODCALLTYPE create_pipeline(ID3D12Device* device,
    const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,REFIID iid,void** output) {
    const auto hr=create_original(device,desc,iid,output);
    if(FAILED(hr) || !desc || !output || !*output || !desc->CS.pShaderBytecode) return hr;
    pipeline_capture::pipeline(static_cast<ID3D12PipelineState*>(*output),*desc);
    const std::array<Bytes,5> originals[] = {
        {{{original_shader42,sizeof(original_shader42)},
        {original_shader47,sizeof(original_shader47)},{original_shader50,sizeof(original_shader50)},
        {original_shader51,sizeof(original_shader51)},{original_shader52,sizeof(original_shader52)}}},
        {{{original_shader43_pd20260821,sizeof(original_shader43_pd20260821)},
        {original_shader48_pd20260821,sizeof(original_shader48_pd20260821)},
        {original_shader51_pd20260821,sizeof(original_shader51_pd20260821)},
        {original_shader52_pd20260821,sizeof(original_shader52_pd20260821)},
        {original_shader53_pd20260821,sizeof(original_shader53_pd20260821)}}}
    };
    unsigned shader=5U;
    unsigned runtime{};
    for(;runtime<runtime_count;++runtime) {
        for(unsigned i{};i<5U;++i) if(desc->CS.BytecodeLength==originals[runtime][i].size &&
            std::memcmp(desc->CS.pShaderBytecode,originals[runtime][i].data,
                originals[runtime][i].size)==0) { shader=i; break; }
        if(shader!=5U) break;
    }
    if(shader==5U) return hr;
    Pair pair; pair.shader=shader;
    auto status=static_cast<IUnknown*>(*output)->QueryInterface(IID_PPV_ARGS(&pair.original));
    auto replacement=*desc; replacement.CachedPSO={};
    if(shader==0U && SUCCEEDED(status)) {
        for(unsigned i=0;i<cutoff_count && SUCCEEDED(status);++i) {
            replacement.CS={masks[runtime][i].data,masks[runtime][i].size};
            status=create_original(device,&replacement,__uuidof(ID3D12PipelineState),
                reinterpret_cast<void**>(pair.masks[i].GetAddressOf()));
            if(SUCCEEDED(status))pipeline_capture::pipeline(pair.masks[i].Get(),replacement,false);
        }
    } else for(unsigned i{};i<cutoff_count && SUCCEEDED(status);++i) {
        replacement.CS={variants[runtime][0][shader-1U][i].data,
            variants[runtime][0][shader-1U][i].size};
        status=create_original(device,&replacement,__uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(pair.history[i].GetAddressOf()));
        if(SUCCEEDED(status))pipeline_capture::pipeline(pair.history[i].Get(),replacement,false);
        if(SUCCEEDED(status)) {
            replacement.CS={variants[runtime][1][shader-1U][i].data,
                variants[runtime][1][shader-1U][i].size};
            status=create_original(device,&replacement,__uuidof(ID3D12PipelineState),
                reinterpret_cast<void**>(pair.traffic_history[i].GetAddressOf()));
            if(SUCCEEDED(status))pipeline_capture::pipeline(pair.traffic_history[i].Get(),replacement,false);
        }
    }
    if(SUCCEEDED(status)) {
#if XRFB_GPU_CRASH_DIAGNOSTICS
        constexpr unsigned shader_ids[]{42,47,50,51,52};
        wchar_t label[96]{};
        _snwprintf_s(label,std::size(label),_TRUNCATE,L"AFW original history shader %u",shader_ids[shader]);
        gpu_crash::name(pair.original.Get(),label);
        for(unsigned i=0;i<cutoff_count;++i) {
            _snwprintf_s(label,std::size(label),_TRUNCATE,L"AFW moving-object classification cutoff %u",i);
            gpu_crash::name(pair.masks[i].Get(),label);
            _snwprintf_s(label,std::size(label),_TRUNCATE,L"AFW cockpit history shader %u cutoff %u",shader_ids[shader],i);
            gpu_crash::name(pair.history[i].Get(),label);
            _snwprintf_s(label,std::size(label),_TRUNCATE,L"AFW traffic history shader %u cutoff %u",shader_ids[shader],i);
            gpu_crash::name(pair.traffic_history[i].Get(),label);
        }
#endif
        std::lock_guard lock{mutex}; pairs.push_back(std::move(pair)); ready.fetch_or(1U<<shader);
        emit("AFW history: exact shader match; optional replacement pipelines ready");
    } else emit("AFW history: replacement pipeline creation failed; original retained");
    return hr;
}
ID3D12PipelineState* select_pipeline_impl(ID3D12GraphicsCommandList* commands,ID3D12PipelineState* state) noexcept {
    // Ordinary game PSO binds do no AFW lookup or locking.
    if(commands!=active_list) {
#if XRFB_AFW_HISTORY_TRACE
        if(!active_bindings)return state;
#else
        return state;
#endif
    }
    ID3D12PipelineState* selected=state;
    // Other lists recorded on this thread must not invalidate the active
    // list's selected PSO or suppress its required descriptor binding.
    if(commands==active_list) traffic_pipeline=false;
#if XRFB_GPU_CRASH_DIAGNOSTICS
    if(commands==active_list) active_shader=0;
#endif
    bool inspect=commands==active_list && (active_options&3U)!=0U;
#if XRFB_AFW_HISTORY_TRACE
    inspect=inspect || active_bindings!=nullptr;
    if(active_bindings) ++active_bindings->calls;
#endif
    if(inspect) {
        std::lock_guard lock{mutex};
        const auto available=ready.load();
#if XRFB_AFW_HISTORY_TRACE
        bool matched{};
#endif
        const bool paired=(available&((1U<<1U)|(1U<<4U)))!=0U &&
            (available&((1U<<2U)|(1U<<3U)|(1U<<4U)))!=0U;
        for(auto& pair:pairs) if(pair.original.Get()==state) {
#if XRFB_GPU_CRASH_DIAGNOSTICS
            constexpr unsigned shader_ids[]{42,47,50,51,52};
            if(commands==active_list) active_shader=shader_ids[pair.shader];
#endif
#if XRFB_AFW_HISTORY_TRACE
            matched=true;
#endif
            if(commands==active_list && pair.shader==0U && (active_options&1U)!=0U) {
                const auto encoded=(active_options>>26U)&7U;
                const auto cutoff=encoded>=1U && encoded<=5U ? encoded-1U : 5U;
                selected=pair.masks[cutoff].Get();
            }
            if(commands==active_list && pair.shader!=0U && paired && (active_options&2U)!=0U) {
                const auto cutoff=std::min(cutoff_count-1U,(active_options>>2U)&7U);
                traffic_pipeline=active_traffic.ptr!=0U;
                selected=traffic_pipeline ? pair.traffic_history[cutoff].Get() : pair.history[cutoff].Get();
            }
#if XRFB_AFW_HISTORY_TRACE
            if(active_bindings) {
                if(commands!=active_list) ++active_bindings->other_list[pair.shader];
                else if(selected==state) ++active_bindings->original[pair.shader];
                else ++active_bindings->replacement[pair.shader];
            }
#endif
            break;
        }
#if XRFB_AFW_HISTORY_TRACE
        if(active_bindings) {
            active_bindings->ready=available;
            if(!matched) ++active_bindings->unmatched;
        }
#endif
    }
    pipeline_capture::bind(commands,state,selected,traffic_pipeline);
    return selected;
}
__declspec(guard(nocf)) void before_dispatch_impl(ID3D12GraphicsCommandList* commands,UINT x,UINT y,UINT z) noexcept {
    // Bind after native table changes, immediately before the matching history
    // shader dispatch. Do not populate Evaluate::ui: that enables HUD overlay.
    if(commands==active_list && traffic_pipeline && active_traffic.ptr)
        commands->SetComputeRootDescriptorTable(1U,active_traffic);
#if XRFB_GPU_CRASH_DIAGNOSTICS
    if(commands==active_list) {
        char label[192]{};
        std::snprintf(label,sizeof(label),"AFW history dispatch shader=%u traffic=%u guide=0x%llX groups=%ux%ux%u",
            active_shader,traffic_pipeline ? 1U : 0U,active_traffic.ptr,x,y,z);
        gpu_crash::marker(commands,label);
    }
#endif
    pipeline_capture::before_dispatch(commands);
}
bool patch(void** slot,void* replacement) noexcept {
    DWORD protection{};
    if(!VirtualProtect(slot,sizeof(*slot),PAGE_READWRITE,&protection)) return false;
    InterlockedExchangePointer(slot,replacement);
    DWORD ignored{}; VirtualProtect(slot,sizeof(*slot),protection,&ignored);
    return true;
}
} // namespace

void install_device(ID3D12Device* device,dlss::LogSink sink) noexcept {
    std::lock_guard lock{mutex}; log=sink;
    if(!device || device_table) return;
    assets_ready=load_assets();
    if(!assets_ready) { emit("AFW history: embedded shader data invalid; corrections disabled"); return; }
    auto** table=*reinterpret_cast<void***>(device);
    create_original=reinterpret_cast<Create>(table[11]);
    if(patch(&table[11],reinterpret_cast<void*>(&create_pipeline))) device_table=table;
    else emit("AFW history: pipeline creation hook unavailable; corrections disabled");
}
ID3D12PipelineState* select_pipeline(ID3D12GraphicsCommandList* commands,ID3D12PipelineState* state) noexcept {
    return select_pipeline_impl(commands,state);
}
void before_dispatch(ID3D12GraphicsCommandList* commands,UINT x,UINT y,UINT z) noexcept {
    if(commands!=active_list)return;
    before_dispatch_impl(commands,x,y,z);
}
void after_dispatch(ID3D12GraphicsCommandList* commands) noexcept {
    if(commands!=active_list)return;
    pipeline_capture::after_dispatch(commands);
}
Scope::Scope(ID3D12GraphicsCommandList* commands,std::uint32_t options,bool observe,
    D3D12_GPU_DESCRIPTOR_HANDLE traffic) noexcept {
    previous_list=active_list; previous_options=active_options;
    active_list=commands; active_options=options;
    previous_traffic=active_traffic; previous_traffic_pipeline=traffic_pipeline;
    active_traffic=traffic; traffic_pipeline=false;
#if XRFB_GPU_CRASH_DIAGNOSTICS
    previous_shader=active_shader; active_shader=0;
#endif
#if XRFB_AFW_HISTORY_TRACE
    previous_bindings=active_bindings; active_bindings=observe ? &observed : nullptr;
    observed.ready=ready.load();
#else
    (void)observe;
#endif
}
Scope::~Scope() {
#if XRFB_AFW_HISTORY_TRACE
    active_bindings=previous_bindings;
#endif
    active_list=previous_list; active_options=previous_options;
    active_traffic=previous_traffic; traffic_pipeline=previous_traffic_pipeline;
#if XRFB_GPU_CRASH_DIAGNOSTICS
    active_shader=previous_shader;
#endif
}
bool traffic_binding_ready(ID3D12GraphicsCommandList* commands) noexcept {
    if(!commands || (ready.load(std::memory_order_acquire)&0x19U)!=0x19U) return false;
    return d3d12_commands::ready(commands);
}
bool corrections_ready(std::uint32_t options) noexcept {
    std::lock_guard lock{mutex};
    const auto available=ready.load();
    const bool mask=(options&1U)==0U || (available&1U)!=0U;
    const bool paired=(available&((1U<<1U)|(1U<<4U)))!=0U &&
        (available&((1U<<2U)|(1U<<3U)|(1U<<4U)))!=0U;
    const bool installed=d3d12_commands::ready(active_list);
    return installed && mask && ((options&2U)==0U || paired);
}
} // namespace xrfb::afw::history

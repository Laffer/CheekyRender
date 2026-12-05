#include "pipeline_capture.hpp"
#include "xrfb/runtime_settings.hpp"
#include "native_shadow_capture.hpp"
#include <wrl/client.h>
#include <intrin.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <climits>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <stdexcept>
#include <vector>

namespace xrfb::afw::pipeline_capture {
namespace {
using Microsoft::WRL::ComPtr;
constexpr std::size_t byte_limit=256U*1024U*1024U, shot_limit=256U;
struct Resource { ID3D12Resource* resource{}; D3D12_RESOURCE_STATES state{}; UINT64 address{}, size{}; bool native_owned{}; ComPtr<ID3D12Resource> upload; };
struct View { ID3D12Resource* resource{}; UINT64 address{}; UINT size{}; DXGI_FORMAT format{}; bool uav{}, cb{}; UINT subresource{}; };
struct Range { UINT parameter{}, offset{}, count{}, reg{}, space{}; D3D12_DESCRIPTOR_RANGE_TYPE type{}; };
struct Binding { D3D12_DESCRIPTOR_RANGE_TYPE type{}; UINT space{},first{},last{}; };
struct Pipeline { std::vector<unsigned char> code; UINT64 hash{}; std::vector<Binding> bindings; bool reflected{}; };
struct Batch { ID3D12CommandList* list{}; ComPtr<ID3D12Fence> fence; bool submitted{}; };
struct Shot {
    std::string label; ComPtr<ID3D12Resource> readback, source;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 size{}, row_bytes{}; UINT full_width{},full_height{},left{},top{};
    DXGI_FORMAT format{}; std::size_t batch{}; std::vector<unsigned char> cpu; bool buffer{}, saved{};
};
struct Capture {
    std::mutex mutex;
    std::atomic<std::uint64_t> render{};
    fh6::view_history::Identity identity{};
    bool key_down{}, requested{}, ended{}, reported{};
    std::atomic<bool> failed{};
    std::atomic<unsigned> reference_width{},reference_height{};
    unsigned width{},height{},dispatch{};
    ULONGLONG started{}; std::size_t allocated{}, dropped{};
    std::filesystem::path directory;
    std::vector<Shot> shots; std::vector<Batch> batches;
    std::map<std::string,std::vector<unsigned char>> packets;
    std::map<UINT64,std::vector<unsigned char>> shaders;
    std::map<std::string,std::size_t> missing;
    dlss::LogSink log{};
    ComPtr<ID3D12Device> device;
    std::uintptr_t module_begin{},module_end{};
    std::map<SIZE_T,View> views;
    std::map<ID3D12Resource*,Resource> resources;
    std::map<ID3D12RootSignature*,std::vector<Range>> roots;
    std::map<ID3D12PipelineState*,Pipeline> pipelines;
    unsigned retained_uploads{};
};
Capture state;
thread_local ID3D12GraphicsCommandList* active_list{};
thread_local ID3D12RootSignature* active_root{};
thread_local ID3D12DescriptorHeap* active_heap{};
thread_local std::array<D3D12_GPU_DESCRIPTOR_HANDLE,32> tables{};
thread_local std::string stage;
thread_local ID3D12PipelineState* active_pipeline{};
thread_local bool copying{};
thread_local bool dispatch_snapshot{};
void emit(const char* text) { if(state.log) state.log(text); }
bool native(const void* caller) { auto p=reinterpret_cast<std::uintptr_t>(caller);return p>=state.module_begin && p<state.module_end; }
bool patch(void** slot,void* value) {
    DWORD old{}; if(!VirtualProtect(slot,sizeof(void*),PAGE_READWRITE,&old)) return false;
    InterlockedExchangePointer(slot,value);DWORD ignored{};VirtualProtect(slot,sizeof(void*),old,&ignored);return true;
}
UINT64 hash(const void* p,SIZE_T size) { auto* b=static_cast<const unsigned char*>(p);UINT64 h=14695981039346656037ULL;for(SIZE_T i=0;i<size;++i)h=(h^b[i])*1099511628211ULL;return h; }
// DXIL's PSV0 resource table describes the exact register/space ranges used by
// this shader. Do not inspect unused root-table entries: they may be stale.
bool bindings(Pipeline& shader) {
    const auto& code=shader.code;
    const auto u32=[&](std::size_t offset){UINT result{};std::memcpy(&result,code.data()+offset,4);return result;};
    if(code.size()<32 || std::memcmp(code.data(),"DXBC",4))return false;
    const auto count=u32(28);if(count>(code.size()-32)/4)return false;
    for(UINT i=0;i<count;++i) {
        const auto chunk=u32(32+i*4);if(chunk>code.size()-8)continue;
        if(std::memcmp(code.data()+chunk,"PSV0",4))continue;
        const auto size=u32(chunk+4);if(size<4 || size>code.size()-chunk-8)return false;
        const std::size_t p=chunk+8,end=p+size;
        const auto runtime=u32(p);if(runtime>size-4 || p+4+runtime+4>end)return false;
        const auto n=u32(p+4+runtime);if(!n)return true;
        if(p+4+runtime+8>end)return false;
        const auto stride=u32(p+8+runtime);const auto start=p+12+runtime;
        if(stride<16 || start>end || n>(end-start)/stride)return false;
        for(UINT j=0;j<n;++j) {
            const auto offset=start+std::size_t(j)*stride;
            const auto kind=u32(offset),space=u32(offset+4),first=u32(offset+8),last=u32(offset+12);
            if(last<first)return false;
            D3D12_DESCRIPTOR_RANGE_TYPE type{};
            if(kind==1)type=D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            else if(kind==2)type=D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
            else if(kind>=3 && kind<=5)type=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            else if(kind>=6 && kind<=9)type=D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            else return false;
            shader.bindings.push_back({type,space,first,last});
        }
        return true;
    }
    return false;
}
std::size_t batch(ID3D12GraphicsCommandList* list) {
    for(std::size_t i=0;i<state.batches.size();++i) if(state.batches[i].list==list && !state.batches[i].submitted)return i;
    Batch b;b.list=list;
    if(FAILED(state.device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&b.fence))))return SIZE_MAX;
    state.batches.push_back(std::move(b));return state.batches.size()-1;
}
bool room(UINT64 size) {
    const auto limit=dispatch_snapshot?byte_limit-32U*1024U*1024U:byte_limit;
    const auto shots=dispatch_snapshot?shot_limit-8U:shot_limit;
    if(state.shots.size()>=shots || state.allocated>limit || size>limit-state.allocated) {++state.dropped;++state.missing[stage+": capture bound"];return false;}
    return true;
}
bool readback(Shot& shot) {
    D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;desc.Width=shot.size;
    desc.Height=1;desc.DepthOrArraySize=1;desc.MipLevels=1;desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return SUCCEEDED(state.device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&shot.readback)));
}
void transition(ID3D12GraphicsCommandList* list,ID3D12Resource* resource,UINT subresource,D3D12_RESOURCE_STATES before,D3D12_RESOURCE_STATES after) {
    if(before==after)return;
    D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition={resource,subresource,before,after};list->ResourceBarrier(1,&b);
}
void texture_locked(ID3D12GraphicsCommandList* list,const std::string& label,ID3D12Resource* resource,
                    D3D12_RESOURCE_STATES before,D3D12_BOX region,DXGI_FORMAT view_format=DXGI_FORMAT_UNKNOWN,UINT subresource=0) {
    if(!resource || !list || state.failed)return;
    auto desc=resource->GetDesc();
    if(desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count!=1 || desc.DepthOrArraySize!=1 || desc.MipLevels!=1) {++state.dropped;return;}
    if(!region.right || !region.bottom)region={0,0,0,static_cast<UINT>(desc.Width),desc.Height,1};
    if(region.right>desc.Width || region.bottom>desc.Height || region.right<=region.left || region.bottom<=region.top) {++state.dropped;return;}
    // All textures use the same normalized central comparison crop. A half-
    // resolution native motion texel covers the same scene as a DLSS pixel.
    const UINT full_w=region.right-region.left,full_h=region.bottom-region.top;
    const UINT base_w=state.width?state.width:full_w,base_h=state.height?state.height:full_h;
    const bool depth_stencil=(desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)!=0;
    const UINT cw=depth_stencil?static_cast<UINT>(desc.Width):std::max(1U,static_cast<UINT>(UINT64(std::min(1024U,base_w))*full_w/base_w));
    const UINT ch=depth_stencil?desc.Height:std::max(1U,static_cast<UINT>(UINT64(std::min(512U,base_h))*full_h/base_h));
    Shot shot;shot.label=label;shot.full_width=static_cast<UINT>(desc.Width);shot.full_height=desc.Height;
    shot.left=depth_stencil?0:region.left+(full_w-cw)/2;shot.top=depth_stencil?0:region.top+(full_h-ch)/2;
    auto cropped=desc;cropped.Width=cw;cropped.Height=ch;
    UINT rows{};state.device->GetCopyableFootprints(&cropped,subresource,1,0,&shot.footprint,&rows,&shot.row_bytes,&shot.size);
    if(shot.size==UINT64_MAX || !shot.size || !room(shot.size) || !readback(shot)) {++state.dropped;return;}
    // The footprint describes the resource's plane, never an invented format.
    shot.format=view_format==DXGI_FORMAT_UNKNOWN?shot.footprint.Footprint.Format:view_format;
    shot.batch=batch(list);if(shot.batch==SIZE_MAX){++state.dropped;return;}
    shot.source=resource;
    D3D12_TEXTURE_COPY_LOCATION src{};src.pResource=resource;src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;src.SubresourceIndex=subresource;
    D3D12_TEXTURE_COPY_LOCATION dst{};dst.pResource=shot.readback.Get();dst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;dst.PlacedFootprint=shot.footprint;
    D3D12_BOX crop{shot.left,shot.top,0,shot.left+cw,shot.top+ch,1};
    copying=true;transition(list,resource,subresource,before,D3D12_RESOURCE_STATE_COPY_SOURCE);
    // Depth/stencil planes require a complete subresource copy and a null box.
    list->CopyTextureRegion(&dst,0,0,0,&src,depth_stencil?nullptr:&crop);
    transition(list,resource,subresource,D3D12_RESOURCE_STATE_COPY_SOURCE,before);copying=false;
    state.allocated+=static_cast<std::size_t>(shot.size);state.shots.push_back(std::move(shot));
}
void buffer_locked(ID3D12GraphicsCommandList* list,const std::string& label,ID3D12Resource* resource,UINT64 offset,UINT size,D3D12_RESOURCE_STATES before=D3D12_RESOURCE_STATE_GENERIC_READ) {
    if(!resource || !size || !room(size))return;
    Shot shot;shot.label=label;shot.size=size;shot.buffer=true;shot.source=resource;
    if(!readback(shot)) {++state.dropped;return;}
    shot.batch=batch(list);if(shot.batch==SIZE_MAX){++state.dropped;return;}
    copying=true;
    if((before&D3D12_RESOURCE_STATE_COPY_SOURCE)==0)transition(list,resource,0,before,D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(shot.readback.Get(),0,resource,offset,size);
    if((before&D3D12_RESOURCE_STATE_COPY_SOURCE)==0)transition(list,resource,0,D3D12_RESOURCE_STATE_COPY_SOURCE,before);
    copying=false;
    state.allocated+=size;state.shots.push_back(std::move(shot));
}
using Root=HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*,UINT,const void*,SIZE_T,REFIID,void**);
using Srv=void(STDMETHODCALLTYPE*)(ID3D12Device*,ID3D12Resource*,const D3D12_SHADER_RESOURCE_VIEW_DESC*,D3D12_CPU_DESCRIPTOR_HANDLE);
using Uav=void(STDMETHODCALLTYPE*)(ID3D12Device*,ID3D12Resource*,ID3D12Resource*,const D3D12_UNORDERED_ACCESS_VIEW_DESC*,D3D12_CPU_DESCRIPTOR_HANDLE);
using Cbv=void(STDMETHODCALLTYPE*)(ID3D12Device*,const D3D12_CONSTANT_BUFFER_VIEW_DESC*,D3D12_CPU_DESCRIPTOR_HANDLE);
using Create=HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*,const D3D12_HEAP_PROPERTIES*,D3D12_HEAP_FLAGS,const D3D12_RESOURCE_DESC*,D3D12_RESOURCE_STATES,const D3D12_CLEAR_VALUE*,REFIID,void**);
Root root_original{};Srv srv_original{};Uav uav_original{};Cbv cbv_original{};Create resource_original{};
__declspec(guard(nocf)) HRESULT STDMETHODCALLTYPE create_root(ID3D12Device* d,UINT node,const void* blob,SIZE_T size,REFIID iid,void** out) {
    const auto hr=root_original(d,node,blob,size,iid,out);
    if(SUCCEEDED(hr) && out && *out && native(_ReturnAddress())) try {
        ComPtr<ID3D12VersionedRootSignatureDeserializer> parsed;
        if(SUCCEEDED(D3D12CreateVersionedRootSignatureDeserializer(blob,size,IID_PPV_ARGS(&parsed)))) {
            const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* version{};
            if(FAILED(parsed->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_0,&version))) return hr;
            std::vector<Range> ranges;const auto* desc=&version->Desc_1_0;
            for(UINT p=0;p<desc->NumParameters;++p) if(desc->pParameters[p].ParameterType==D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                UINT end{};const auto& t=desc->pParameters[p].DescriptorTable;
                for(UINT j=0;j<t.NumDescriptorRanges;++j) {const auto& r=t.pDescriptorRanges[j];
                    const auto offset=r.OffsetInDescriptorsFromTableStart==D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND?end:r.OffsetInDescriptorsFromTableStart;
                    if(r.NumDescriptors<=32)ranges.push_back({p,offset,r.NumDescriptors,r.BaseShaderRegister,r.RegisterSpace,r.RangeType});
                    end=offset+r.NumDescriptors;
                }
            }
            std::lock_guard lock{state.mutex};state.roots[static_cast<ID3D12RootSignature*>(*out)]=std::move(ranges);
        }
    } catch(...) {}
    return hr;
}
__declspec(guard(nocf)) void STDMETHODCALLTYPE create_srv(ID3D12Device* d,ID3D12Resource* r,const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    srv_original(d,r,desc,handle);
    if(native(_ReturnAddress())) try {std::lock_guard lock{state.mutex};if(state.views.size()<4096 || state.views.contains(handle.ptr))state.views[handle.ptr]={r,0,0,desc?desc->Format:DXGI_FORMAT_UNKNOWN,false,false,0};}catch(...){}
}
__declspec(guard(nocf)) void STDMETHODCALLTYPE create_uav(ID3D12Device* d,ID3D12Resource* r,ID3D12Resource* counter,const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    uav_original(d,r,counter,desc,handle);
    if(native(_ReturnAddress()))try {std::lock_guard lock{state.mutex};if(state.views.size()<4096 || state.views.contains(handle.ptr))state.views[handle.ptr]={r,0,0,desc?desc->Format:DXGI_FORMAT_UNKNOWN,true,false,0};}catch(...){}
}
__declspec(guard(nocf)) void STDMETHODCALLTYPE create_cbv(ID3D12Device* d,const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    cbv_original(d,desc,handle);
    if(desc && native(_ReturnAddress()))try {std::lock_guard lock{state.mutex};if(state.views.size()<4096 || state.views.contains(handle.ptr))state.views[handle.ptr]={nullptr,desc->BufferLocation,desc->SizeInBytes,DXGI_FORMAT_UNKNOWN,false,true,0};}catch(...){}
}
__declspec(guard(nocf)) HRESULT STDMETHODCALLTYPE create_resource(ID3D12Device* d,const D3D12_HEAP_PROPERTIES* heap,D3D12_HEAP_FLAGS flags,const D3D12_RESOURCE_DESC* desc,D3D12_RESOURCE_STATES initial,const D3D12_CLEAR_VALUE* clear,REFIID iid,void** out) {
    const auto hr=resource_original(d,heap,flags,desc,initial,clear,iid,out);
    if(SUCCEEDED(hr) && desc && out && *out && native(_ReturnAddress()))try {
        ComPtr<ID3D12Resource> r;if(SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&r)))) {
            std::lock_guard lock{state.mutex};if(state.resources.size()<4096) {
                Resource meta{r.Get(),initial,desc->Dimension==D3D12_RESOURCE_DIMENSION_BUFFER?r->GetGPUVirtualAddress():0,desc->Width,true,{}};
                // Keep only small native upload buffers alive so a recycled GPU
                // address cannot resolve to a destroyed CBV owner. At most 64
                // 64-KiB allocations; never retain obsolete history textures.
                if(heap && heap->Type==D3D12_HEAP_TYPE_UPLOAD && desc->Dimension==D3D12_RESOURCE_DIMENSION_BUFFER && desc->Width<=65536 && state.retained_uploads<64) {
                    meta.upload=r;++state.retained_uploads;
                }
                state.resources[r.Get()]=std::move(meta);
            }
        }
    }catch(...){}return hr;
}
void observe_barriers(ID3D12GraphicsCommandList* list,UINT count,const D3D12_RESOURCE_BARRIER* bs,const void* caller) noexcept {
    if(!copying && bs && (list==active_list || native(caller)))try {
        std::lock_guard lock{state.mutex};for(UINT i=0;i<count;++i)if(bs[i].Type==D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && bs[i].Flags!=D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) {
            const auto it=state.resources.find(bs[i].Transition.pResource);if(it!=state.resources.end())it->second.state=bs[i].Transition.StateAfter;
        }
    }catch(...){}
}
void descriptors_locked(ID3D12GraphicsCommandList* list,bool outputs) {
    struct Snapshot { Snapshot(){dispatch_snapshot=true;} ~Snapshot(){dispatch_snapshot=false;} } snapshot;
    if(!active_heap || !active_root){++state.dropped;++state.missing[stage+": no heap/root"];return;}
    const auto root=state.roots.find(active_root);if(root==state.roots.end()){++state.dropped;++state.missing[stage+": unknown root layout"];return;}
    const auto shader=state.pipelines.find(active_pipeline);
    if(shader==state.pipelines.end() || !shader->second.reflected){++state.dropped;++state.missing[stage+": shader reflection unavailable"];return;}
    const auto gpu=active_heap->GetGPUDescriptorHandleForHeapStart().ptr;
    const auto cpu=active_heap->GetCPUDescriptorHandleForHeapStart().ptr;
    const auto increment=state.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto heap_size=UINT64(active_heap->GetDesc().NumDescriptors)*increment;
    for(const auto& range:root->second) {
        if(range.parameter>=tables.size() || range.type==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)continue;
        if(outputs!=(range.type==D3D12_DESCRIPTOR_RANGE_TYPE_UAV))continue;
        const auto start=tables[range.parameter].ptr;
        if(start<gpu || start-gpu>=heap_size || (start-gpu)%increment)continue;
        for(UINT i=0;i<range.count;++i) {
            const auto& used=shader->second.bindings;
            if(std::none_of(used.begin(),used.end(),[&](const Binding& b){return b.type==range.type && b.space==range.space && range.reg+i>=b.first && range.reg+i<=b.last;}))continue;
            const auto offset=start-gpu+UINT64(range.offset+i)*increment;if(offset>=heap_size)continue;
            const auto v=state.views.find(cpu+static_cast<SIZE_T>(offset));if(v==state.views.end()){++state.dropped;++state.missing[stage+": unobserved descriptor"];continue;}
            char label[192]{};std::snprintf(label,sizeof(label),"%s-%s-%c%u-space%u",stage.c_str(),outputs?"after":"before",v->second.cb?'b':v->second.uav?'u':'t',range.reg+i,range.space);
            const auto& view=v->second;
            if(view.cb) {
                bool found{};for(const auto& entry:state.resources) {const auto& r=entry.second;
                    if(r.upload && r.address && view.address>=r.address && view.address-r.address<=r.size && view.size<=r.size-(view.address-r.address) && r.state==D3D12_RESOURCE_STATE_GENERIC_READ) {
                        buffer_locked(list,label,r.resource,view.address-r.address,view.size);found=true;break;
                    }
                }if(!found){++state.dropped;++state.missing[std::string(label)+": unknown upload address"];}
            } else if(view.resource) {
                const auto r=state.resources.find(view.resource);
                if(r!=state.resources.end()) {
                    if(view.resource->GetDesc().Dimension==D3D12_RESOURCE_DIMENSION_BUFFER && r->second.size<=UINT_MAX)
                        buffer_locked(list,label,view.resource,0,static_cast<UINT>(r->second.size),r->second.state);
                    else texture_locked(list,label,view.resource,r->second.state,{},view.format,view.subresource);
                }
                else {++state.dropped;++state.missing[std::string(label)+": unknown resource state"];}
            }
        }
    }
}
void write_binary(const std::filesystem::path& p,const void* bytes,std::size_t size) {
    std::ofstream f(p,std::ios::binary);f.write(static_cast<const char*>(bytes),static_cast<std::streamsize>(size));if(!f)throw std::runtime_error("capture write failed");
}
void color_preview(const std::filesystem::path& path,const Shot& shot,const std::vector<unsigned char>& rows) {
    const auto f=shot.format;
    const bool rgba=f==DXGI_FORMAT_R8G8B8A8_UNORM || f==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    const bool bgra=f==DXGI_FORMAT_B8G8R8A8_UNORM || f==DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    const bool packed=f==DXGI_FORMAT_R10G10B10A2_UNORM;
    if(!rgba && !bgra && !packed)return;
    const auto w=shot.footprint.Footprint.Width,h=shot.footprint.Footprint.Height;
    if(shot.row_bytes!=UINT64(w)*4 || rows.size()<shot.row_bytes*h)return;
    BITMAPFILEHEADER file{};BITMAPINFOHEADER info{};
    file.bfType=0x4D42;file.bfOffBits=sizeof(file)+sizeof(info);file.bfSize=file.bfOffBits+w*h*4;
    info.biSize=sizeof(info);info.biWidth=static_cast<LONG>(w);info.biHeight=-static_cast<LONG>(h);
    info.biPlanes=1;info.biBitCount=32;info.biSizeImage=w*h*4;
    std::vector<unsigned char> output(rows);
    for(std::size_t i=0;i<output.size();i+=4) {
        if(rgba)std::swap(output[i],output[i+2]);
        if(packed){UINT pixel{};std::memcpy(&pixel,rows.data()+i,4);output[i]=static_cast<unsigned char>(((pixel>>20)&1023)*255/1023);output[i+1]=static_cast<unsigned char>(((pixel>>10)&1023)*255/1023);output[i+2]=static_cast<unsigned char>((pixel&1023)*255/1023);}
        output[i+3]=255;
    }
    std::ofstream out(path,std::ios::binary);out.write(reinterpret_cast<const char*>(&file),sizeof(file));out.write(reinterpret_cast<const char*>(&info),sizeof(info));
    out.write(reinterpret_cast<const char*>(output.data()),static_cast<std::streamsize>(output.size()));if(!out)throw std::runtime_error("preview write failed");
}
} // namespace

void initialize(ID3D12Device* device,dlss::LogSink log) noexcept {
    if (!performance_diagnostics_enabled()) return;
    try {
        std::lock_guard lock{state.mutex};state.log=log;
        if(!state.device && device)state.device=device;
    }catch(...){}
}
void install_device(ID3D12Device* device,HMODULE module,dlss::LogSink log) noexcept {
    if (!performance_diagnostics_enabled()) return;
    try {
        std::lock_guard lock{state.mutex};state.log=log;
        if(state.module_begin || !device || !module || (state.device && state.device.Get()!=device))return;
        state.device=device;state.module_begin=reinterpret_cast<std::uintptr_t>(module);
        const auto* dos=reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
        const auto* nt=reinterpret_cast<const IMAGE_NT_HEADERS*>(state.module_begin+dos->e_lfanew);
        state.module_end=state.module_begin+nt->OptionalHeader.SizeOfImage;
        auto** v=*reinterpret_cast<void***>(device);
        root_original=reinterpret_cast<Root>(v[16]);cbv_original=reinterpret_cast<Cbv>(v[17]);srv_original=reinterpret_cast<Srv>(v[18]);uav_original=reinterpret_cast<Uav>(v[19]);resource_original=reinterpret_cast<Create>(v[27]);
        if(!patch(&v[16],reinterpret_cast<void*>(&create_root)) || !patch(&v[17],reinterpret_cast<void*>(&create_cbv)) ||
           !patch(&v[18],reinterpret_cast<void*>(&create_srv)) || !patch(&v[19],reinterpret_cast<void*>(&create_uav)) || !patch(&v[27],reinterpret_cast<void*>(&create_resource)))
            emit("F5 pipeline capture: descriptor observer unavailable; missing stages will be reported");
    }catch(...){}
}
void on_barriers(ID3D12GraphicsCommandList* list,UINT count,const D3D12_RESOURCE_BARRIER* bs,const void* caller) noexcept {
    observe_barriers(list,count,bs,caller);
}
void on_signature(ID3D12GraphicsCommandList* list,ID3D12RootSignature* root) noexcept {
    if(list==active_list && active_root!=root){active_root=root;tables={};}
}
void on_table(ID3D12GraphicsCommandList* list,UINT p,D3D12_GPU_DESCRIPTOR_HANDLE handle) noexcept {
    if(list!=active_list || p>=tables.size())return;
    // Infer the live heap from the bound GPU handle. SetDescriptorHeaps (28)
    // is intentionally never hooked, including by the F5 capture path.
    if(auto* heap=shadow_capture::descriptor_heap(handle);heap && heap!=active_heap) {
        active_heap=heap;tables={};
    }
    tables[p]=handle;
}
void pipeline(ID3D12PipelineState* p,const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc,bool native_only) noexcept {
    if (!performance_diagnostics_enabled()) return;
    if(!p || !desc.CS.pShaderBytecode || (native_only && !native(desc.CS.pShaderBytecode)))return;
    try {std::lock_guard lock{state.mutex};if(state.pipelines.size()>=128)return;
        auto* b=static_cast<const unsigned char*>(desc.CS.pShaderBytecode);
        Pipeline shader;shader.code.assign(b,b+desc.CS.BytecodeLength);shader.hash=hash(b,desc.CS.BytecodeLength);shader.reflected=bindings(shader);
        state.pipelines[p]=std::move(shader);
    }catch(...){}
}
void frame(fh6::view_history::Identity id,bool enabled,bool camera_boundary) noexcept {
    if (!performance_diagnostics_enabled()) return;
    try {
        const bool down=(GetAsyncKeyState(VK_F5)&0x8000)!=0;const bool edge=down && !state.key_down;state.key_down=down;
        if(!edge && !state.requested)return;
        DWORD pid{};GetWindowThreadProcessId(GetForegroundWindow(),&pid);if(pid!=GetCurrentProcessId())return;
        if(edge && enabled)state.requested=true;
        // A press detected after camera application waits for the next camera.
        // Otherwise its upstream shadow passes have already been recorded.
        if(!camera_boundary || !state.requested || !enabled || !id.found || !id.token.valid ||
           !id.render_id || !id.camera_sequence || id.eye>2)return;
        std::lock_guard lock{state.mutex};if(state.render.load() || !state.device){state.requested=false;return;}
        wchar_t local[MAX_PATH]{};if(!GetEnvironmentVariableW(L"LOCALAPPDATA",local,MAX_PATH))return;
        char name[120]{};std::snprintf(name,sizeof(name),"fh6-%lu-pipeline-render%llu-%llu",GetCurrentProcessId(),id.render_id,GetTickCount64());
        state.directory=std::filesystem::path(local)/L"CheekyRender"/L"Logs"/name;std::filesystem::create_directories(state.directory);
        state.requested=false;state.identity=id;state.ended=state.failed=state.reported=false;state.started=GetTickCount64();state.width=state.reference_width.load();state.height=state.reference_height.load();state.dispatch=0;
        state.allocated=state.dropped=0;state.shots.clear();state.batches.clear();state.packets.clear();state.shaders.clear();state.missing.clear();state.render.store(id.render_id,std::memory_order_release);
        emit("F5 pipeline capture armed for one exact frame; copies retire asynchronously on their own queues");
    }catch(...){}
}
bool matches(std::uint64_t render) noexcept {return render && state.render.load(std::memory_order_acquire)==render;}
std::uint64_t active_render() noexcept {return state.render.load(std::memory_order_acquire);}
void missing(std::uint64_t render,const char* reason) noexcept {
    if(!matches(render))return;
    try {std::lock_guard lock{state.mutex};if(matches(render)){++state.missing[reason];++state.dropped;}}catch(...){}
}
void shader(std::uint64_t render,const void* data,std::size_t size) noexcept {
    if(!matches(render) || !data || !size || size>4U*1024U*1024U)return;
    try {std::lock_guard lock{state.mutex};if(matches(render)) {
        auto* b=static_cast<const unsigned char*>(data);
        state.shaders.try_emplace(hash(data,size),b,b+size);
    }}catch(...){}
}
void buffer(ID3D12GraphicsCommandList* list,std::uint64_t render,const char* label,
            ID3D12Resource* resource,UINT64 offset,UINT size,D3D12_RESOURCE_STATES before) noexcept {
    if(!matches(render))return;
    try {std::lock_guard lock{state.mutex};if(matches(render))buffer_locked(list,label,resource,offset,size,before);}catch(...){state.failed=true;}
}
void configure(std::uint64_t render,unsigned w,unsigned h) noexcept {
    if(w && h){state.reference_width.store(w);state.reference_height.store(h);}
    if(matches(render)){std::lock_guard lock{state.mutex};state.width=w;state.height=h;}
}
void bytes(std::uint64_t render,const char* label,const void* data,std::size_t size) noexcept {
    if(!matches(render) || !data || !size)return;
    try {std::lock_guard lock{state.mutex};if(!matches(render) || !room(size))return;
        Shot shot;shot.label=label;shot.buffer=true;shot.size=size;auto* b=static_cast<const unsigned char*>(data);shot.cpu.assign(b,b+size);
        state.allocated+=size;state.shots.push_back(std::move(shot));
    }catch(...){}
}
void packet(std::uint64_t render,const char* label,std::uint64_t key,const void* original,const void* selected,std::size_t size) noexcept {
    if(!matches(render) || !original || !size)return;
    try {std::lock_guard lock{state.mutex};if(!matches(render))return;
        auto& out=state.packets[label];if(out.size()+24+2*size>8U*1024U*1024U || 24+2*size>byte_limit-state.allocated){++state.dropped;return;}
        const UINT64 header[]{key,size,selected?1ULL:0ULL};
        const auto append=[&](const void* p,std::size_t n){auto* b=static_cast<const unsigned char*>(p);out.insert(out.end(),b,b+n);};
        append(header,sizeof(header));append(original,size);append(selected?selected:original,size);state.allocated+=sizeof(header)+2*size;
    }catch(...){}
}
void texture(ID3D12GraphicsCommandList* list,std::uint64_t render,const char* label,ID3D12Resource* resource,D3D12_RESOURCE_STATES before,D3D12_BOX region) noexcept {
    if(!matches(render))return;
    try {std::lock_guard lock{state.mutex};if(!matches(render) || !state.device)return;
        if(resource) {
            const auto known=state.resources.find(resource);
            if(known!=state.resources.end() && known->second.native_owned)before=known->second.state;
            else if(state.resources.size()<4096)state.resources[resource]={resource,before,0,resource->GetDesc().Width,false};
        }
        texture_locked(list,label,resource,before,region);}catch(...){state.failed=true;}
}
void bind(ID3D12GraphicsCommandList* list,ID3D12PipelineState* original,ID3D12PipelineState* selected,bool traffic) noexcept {
    if(list!=active_list)return;
    try {std::lock_guard lock{state.mutex};active_pipeline=selected;const auto p=state.pipelines.find(original);char label[128]{};
        const auto chosen=state.pipelines.find(selected);
        std::snprintf(label,sizeof(label),"afw-pass%02u-shader%016llX-selected%016llX-%s%s",++state.dispatch,p==state.pipelines.end()?0:p->second.hash,chosen==state.pipelines.end()?0:chosen->second.hash,selected==original?"original":"corrected",traffic?"-traffic":"");stage=label;
        if(p!=state.pipelines.end())state.shaders.try_emplace(p->second.hash,p->second.code);
        if(chosen!=state.pipelines.end())state.shaders.try_emplace(chosen->second.hash,chosen->second.code);
    }catch(...){state.failed=true;}
}
void before_dispatch(ID3D12GraphicsCommandList* list) noexcept {if(list==active_list)try {std::lock_guard lock{state.mutex};descriptors_locked(list,false);}catch(...){state.failed=true;}}
void after_dispatch(ID3D12GraphicsCommandList* list) noexcept {if(list==active_list)try {std::lock_guard lock{state.mutex};descriptors_locked(list,true);}catch(...){state.failed=true;}}
void begin_afw(ID3D12GraphicsCommandList* list,ID3D12DescriptorHeap* heap,const Input& input,const abi::Camera& camera,std::uint32_t options) noexcept {
    if(!matches(input.render_id))return;
    active_list=list;active_root=nullptr;active_heap=heap;active_pipeline=nullptr;tables={};stage.clear();
    bytes(input.render_id,"afw-camera-abi",&camera,sizeof(camera));bytes(input.render_id,"afw-effective-options",&options,sizeof(options));
}
void end_afw(ID3D12GraphicsCommandList* list,std::uint64_t render) noexcept {
    if(list==active_list){active_list=nullptr;active_root=nullptr;active_heap=nullptr;active_pipeline=nullptr;tables={};}
    end_frame(render);
}
void end_frame(std::uint64_t render) noexcept {
    if(matches(render)){std::lock_guard lock{state.mutex};state.ended=true;}
}
void submitted(ID3D12CommandQueue* queue,UINT count,ID3D12CommandList* const* lists) noexcept {
    if(!queue || !lists || !state.render.load())return;
    try {std::lock_guard lock{state.mutex};for(auto& b:state.batches)if(!b.submitted)for(UINT i=0;i<count;++i)if(b.list==lists[i]) {
        if(SUCCEEDED(queue->Signal(b.fence.Get(),1)))b.submitted=true;else state.failed=true;break;
    }}catch(...){}
}
void drain() noexcept {
    if(!state.render.load())return;
    try {
        std::lock_guard lock{state.mutex};if(!state.ended && GetTickCount64()-state.started<10000)return;bool pending{};
        for(std::size_t i=0;i<state.shots.size();++i) {auto& shot=state.shots[i];if(shot.saved)continue;
            const void* data=shot.cpu.data();void* mapped{};
            if(shot.cpu.empty()) {const auto& b=state.batches[shot.batch];const auto complete=b.fence->GetCompletedValue();
                if(!b.submitted || complete==UINT64_MAX || complete<1){pending=true;continue;}
                D3D12_RANGE range{0,static_cast<SIZE_T>(shot.size)};if(FAILED(shot.readback->Map(0,&range,&mapped)) || !mapped){pending=true;continue;}data=mapped;
            }
            std::vector<unsigned char> packed;
            struct Unmap { ID3D12Resource* resource{}; ~Unmap(){if(resource){D3D12_RANGE empty{0,0};resource->Unmap(0,&empty);}} } unmap{mapped?shot.readback.Get():nullptr};
            if(mapped) {
                auto* b=static_cast<const unsigned char*>(data)+shot.footprint.Offset;
                if(shot.buffer) packed.assign(b,b+shot.size);
                else {packed.resize(static_cast<std::size_t>(shot.row_bytes)*shot.footprint.Footprint.Height);
                    for(UINT y=0;y<shot.footprint.Footprint.Height;++y)std::memcpy(packed.data()+y*shot.row_bytes,b+UINT64(y)*shot.footprint.Footprint.RowPitch,static_cast<std::size_t>(shot.row_bytes));}
                D3D12_RANGE written{0,0};shot.readback->Unmap(0,&written);unmap.resource=nullptr;mapped=nullptr;data=packed.data();
            }
            char name[280]{};std::snprintf(name,sizeof(name),"%03zu-%s.bin",i,shot.label.c_str());
            write_binary(state.directory/name,data,shot.buffer?static_cast<std::size_t>(shot.size):packed.size());
            if(!shot.buffer){auto preview=state.directory/name;preview.replace_extension(".bmp");color_preview(preview,shot,packed);}
            if(mapped){D3D12_RANGE written{0,0};shot.readback->Unmap(0,&written);}
            shot.saved=true;shot.readback.Reset();shot.source.Reset();shot.cpu.clear();
        }
        if(!state.ended && GetTickCount64()-state.started<10000)return;
        // Preserve unsignalled/in-flight allocations; never free them on timeout.
        if(pending && GetTickCount64()-state.started<10000)return;
        if(!state.ended){state.failed=true;state.missing["selected frame did not reach capture completion"]=1;}
        for(const auto& p:state.packets)write_binary(state.directory/(p.first+".packets"),p.second.data(),p.second.size());
        for(const auto& p:state.shaders){char file[64]{};std::snprintf(file,sizeof(file),"shader-%016llX.dxbc",p.first);write_binary(state.directory/file,p.second.data(),p.second.size());}
        std::ofstream manifest(state.directory/"stages.csv");manifest<<"# one exact frame; raw little-endian rows without row-pitch padding; central normalized comparison crop\n";
        manifest<<"# render="<<state.identity.render_id<<" eye="<<state.identity.eye<<" token="<<state.identity.token.index<<" token_pointer="<<state.identity.token.pointer<<" camera="<<state.identity.camera_sequence<<" dropped="<<state.dropped<<" pending="<<pending<<" failed="<<state.failed<<"\n";
        manifest<<"order,label,format,full_width,full_height,left,top,width,height,row_bytes,bytes,saved\n";
        for(std::size_t i=0;i<state.shots.size();++i){const auto& s=state.shots[i];manifest<<i<<','<<s.label<<','<<unsigned(s.format)<<','<<s.full_width<<','<<s.full_height<<','<<s.left<<','<<s.top<<','<<s.footprint.Footprint.Width<<','<<s.footprint.Footprint.Height<<','<<s.row_bytes<<','<<s.size<<','<<s.saved<<'\n';}
        if(!manifest)throw std::runtime_error("manifest write failed");
        std::ofstream missing(state.directory/"missing-stages.txt");
        for(const auto& item:state.missing)missing<<item.second<<" x "<<item.first<<'\n';
        if(!missing)throw std::runtime_error("missing-stage report write failed");
        if(!state.reported){emit(pending?"F5 pipeline capture incomplete; pending resources retained, see stages.csv":state.failed || state.dropped?"F5 pipeline capture saved with missing stages; see stages.csv and missing-stages.txt":"F5 pipeline capture saved; stages.csv records pass order, exact frame/eye and raw formats");state.reported=true;}
        if(!pending){state.render.store(0,std::memory_order_release);state.shots.clear();state.batches.clear();}
    }catch(...){state.failed=true;if(!state.reported){emit("F5 pipeline capture write failed; GPU resources retained");state.reported=true;}}
}
} // namespace xrfb::afw::pipeline_capture

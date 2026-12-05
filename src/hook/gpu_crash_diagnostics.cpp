#include "gpu_crash_diagnostics.hpp"
#if XRFB_GPU_CRASH_DIAGNOSTICS
#include <d3d12sdklayers.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <new>

namespace xrfb::gpu_crash {
namespace {
using Microsoft::WRL::ComPtr;
struct Device {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12InfoQueue1> info;
    HANDLE event{};
    HANDLE wait{};
    DWORD cookie{};
    std::atomic<bool> reported{};
};
struct State {
    std::once_flag prepared;
    std::mutex mutex;
    std::array<Device,4> devices;
    std::array<std::atomic<unsigned>,2048> messages{};
    SRWLOCK file_lock = SRWLOCK_INIT;
    HANDLE file{INVALID_HANDLE_VALUE};
    LogSink log{};
};
// The injected proxy and its callbacks live for the process. Avoid COM/wait
// teardown from DllMain, especially after device removal.
State* state() noexcept {
    static State* const instance = new (std::nothrow) State;
    return instance;
}
const char* op_name(D3D12_AUTO_BREADCRUMB_OP op) noexcept {
    switch(op) {
    case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: return "Marker";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: return "BeginEvent";
    case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: return "EndEvent";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: return "Dispatch";
    case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return "ResourceBarrier";
    case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return "CopyResource";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return "CopyTextureRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return "CopyBufferRegion";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return "Draw";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return "DrawIndexed";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: return "ExecuteIndirect";
    case D3D12_AUTO_BREADCRUMB_OP_WRITEBUFFERIMMEDIATE: return "WriteBufferImmediate";
    case D3D12_AUTO_BREADCRUMB_OP_PRESENT: return "Present";
    default: return "Other";
    }
}
bool afw_list(const D3D12_AUTO_BREADCRUMB_NODE1& node) noexcept {
    return (node.pCommandListDebugNameA && std::strstr(node.pCommandListDebugNameA,"CheekyRender AFW")) ||
        (node.pCommandListDebugNameW && std::wcsstr(node.pCommandListDebugNameW,L"CheekyRender AFW"));
}
void allocations(const char* kind,const D3D12_DRED_ALLOCATION_NODE1* node) noexcept {
    for(unsigned i=0;node && i<64;++i,node=node->pNext)
        record("DRED %s object=%p type=%u nameA=%s nameW=%ls",kind,node->pObject,
            static_cast<unsigned>(node->AllocationType),node->ObjectNameA ? node->ObjectNameA : "",
            node->ObjectNameW ? node->ObjectNameW : L"");
}
void report(Device& device,HRESULT reason) noexcept {
    if(device.reported.exchange(true)) return;
    record("DEVICE REMOVED device=%p reason=0x%08X",device.device.Get(),static_cast<unsigned>(reason));
    if(auto* s=state();s && s->log)
        s->log("GPU crash diagnostic: device removed; saving fh6-<pid>-gpu-crash.log");
    ComPtr<ID3D12DeviceRemovedExtendedData1> dred;
    const auto query=device.device.As(&dred);
    record("DRED interface hr=0x%08X",static_cast<unsigned>(query));
    if(SUCCEEDED(query)) {
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 output{};
        const auto hr=dred->GetAutoBreadcrumbsOutput1(&output);
        record("DRED breadcrumbs hr=0x%08X",static_cast<unsigned>(hr));
        unsigned visited{}, shown{};
        // Show our lists first, including completed ones: completion of the
        // traffic compute is evidence distinct from the later AFW consumer.
        for(unsigned pass=0;pass<2;++pass) {
            for(auto* node=output.pHeadAutoBreadcrumbNode;node && visited<32768;node=node->pNext,++visited) {
                const auto completed=node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0U;
                const bool own=afw_list(*node);
                if((pass==0)!=own || (!own && (completed==0 || completed>=node->BreadcrumbCount))) continue;
                if(shown++>=128) break;
                record("DRED list=%p queue=%p completed=%u/%u nameA=%s nameW=%ls queueName=%ls",
                    node->pCommandList,node->pCommandQueue,completed,node->BreadcrumbCount,
                    node->pCommandListDebugNameA ? node->pCommandListDebugNameA : "",
                    node->pCommandListDebugNameW ? node->pCommandListDebugNameW : L"",
                    node->pCommandQueueDebugNameW ? node->pCommandQueueDebugNameW : L"");
                const auto pivot=(std::min)(completed,node->BreadcrumbCount);
                const auto begin=pivot>12 ? pivot-12 : 0U;
                const auto end=static_cast<UINT>((std::min)(static_cast<UINT64>(node->BreadcrumbCount),static_cast<UINT64>(pivot)+12U));
                if(node->pCommandHistory) for(UINT i=begin;i<end;++i) {
                    const auto op=node->pCommandHistory[i%65536U];
                    record("DRED op[%u] %s %s (%u)",i,i<completed ? "completed" : "unfinished",
                        op_name(op),static_cast<unsigned>(op));
                }
                // Include the last context before the stalled op as well as
                // nearby contexts. Their indices are sorted by the runtime.
                unsigned previous{}; bool have_previous{};
                for(unsigned i=0;node->pBreadcrumbContexts && i<node->BreadcrumbContextsCount;++i) {
                    const auto index=node->pBreadcrumbContexts[i].BreadcrumbIndex;
                    if(index<begin) { previous=i; have_previous=true; }
                    else if(index<end) record("DRED context[%u]=%ls",index,
                        node->pBreadcrumbContexts[i].pContextString ? node->pBreadcrumbContexts[i].pContextString : L"");
                    else break;
                }
                if(have_previous) record("DRED preceding context[%u]=%ls",
                    node->pBreadcrumbContexts[previous].BreadcrumbIndex,
                    node->pBreadcrumbContexts[previous].pContextString ? node->pBreadcrumbContexts[previous].pContextString : L"");
            }
        }
        record("DRED lists shown=%u visited=%u",shown,visited);
        D3D12_DRED_PAGE_FAULT_OUTPUT1 fault{};
        const auto fault_hr=dred->GetPageFaultAllocationOutput1(&fault);
        record("DRED page fault hr=0x%08X address=0x%llX",static_cast<unsigned>(fault_hr),fault.PageFaultVA);
        if(SUCCEEDED(fault_hr)) {
            allocations("existing",fault.pHeadExistingAllocationNode);
            allocations("recently-freed",fault.pHeadRecentFreedAllocationNode);
        }
    }
    record("GPU crash report complete");
    if(auto* s=state();s && s->file!=INVALID_HANDLE_VALUE) FlushFileBuffers(s->file);
}
void CALLBACK removed(void* context,BOOLEAN) noexcept {
    auto& device=*static_cast<Device*>(context);
    const auto reason=device.device->GetDeviceRemovedReason();
    if(FAILED(reason)) report(device,reason);
}
void CALLBACK message(D3D12_MESSAGE_CATEGORY category,D3D12_MESSAGE_SEVERITY severity,
    D3D12_MESSAGE_ID id,LPCSTR description,void*) noexcept {
    if(severity>D3D12_MESSAGE_SEVERITY_WARNING) return;
    auto* s=state(); if(!s) return;
    const auto index=static_cast<unsigned>(id);
    if(index<s->messages.size()) {
        const auto occurrence=s->messages[index].fetch_add(1);
        const unsigned limit=severity<=D3D12_MESSAGE_SEVERITY_ERROR ? 16U : 4U;
        if(occurrence>=limit) return;
    }
    // Never call any D3D method from an InfoQueue callback.
    record("D3D12 validation severity=%u category=%u id=%u: %s",
        static_cast<unsigned>(severity),static_cast<unsigned>(category),index,
        description ? description : "");
}
} // namespace
void record(const char* format,...) noexcept {
    auto* s=state(); if(!s || s->file==INVALID_HANDLE_VALUE) return;
    std::array<char,8192> text{};
    va_list args; va_start(args,format);
    _vsnprintf_s(text.data(),text.size(),_TRUNCATE,format,args); va_end(args);
    SYSTEMTIME now{}; GetLocalTime(&now);
    std::array<char,8448> line{};
    _snprintf_s(line.data(),line.size(),_TRUNCATE,"[%02u:%02u:%02u.%03u] [tid=%lu] %s\r\n",
        now.wHour,now.wMinute,now.wSecond,now.wMilliseconds,GetCurrentThreadId(),text.data());
    AcquireSRWLockExclusive(&s->file_lock);
    DWORD bytes{}; WriteFile(s->file,line.data(),static_cast<DWORD>(std::strlen(line.data())),&bytes,nullptr);
    ReleaseSRWLockExclusive(&s->file_lock);
}
void prepare(LogSink log) noexcept {
    auto* s=state(); if(!s) return;
    std::call_once(s->prepared,[s,log] {
        s->log=log;
        std::array<wchar_t,32768> path{};
        const auto length=GetEnvironmentVariableW(L"LOCALAPPDATA",path.data(),static_cast<DWORD>(path.size()));
        if(length && length<path.size()-128) {
            _snwprintf_s(path.data()+length,path.size()-length,_TRUNCATE,
                L"\\CheekyRender\\Logs\\fh6-%lu-gpu-crash.log",GetCurrentProcessId());
            // The ordinary sink creates CheekyRender/Logs before opening ours.
            if(log) log("GPU crash diagnostics enabled: DRED and optional CPU validation; traffic repair stays active");
            s->file=CreateFileW(path.data(),FILE_APPEND_DATA,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
        }
        ComPtr<ID3D12DeviceRemovedExtendedDataSettings> settings;
        const auto dred_hr=D3D12GetDebugInterface(IID_PPV_ARGS(&settings));
        if(SUCCEEDED(dred_hr)) {
            settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> extended;
            if(SUCCEEDED(settings.As(&extended)))
                extended->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        }
        // CPU validation only; do not rewrite all of FH6's shaders with GBV.
        // Missing SDK Layers is logged and DRED remains usable independently.
        ComPtr<ID3D12Debug> debug;
        const auto debug_hr=D3D12GetDebugInterface(IID_PPV_ARGS(&debug));
        if(SUCCEEDED(debug_hr)) debug->EnableDebugLayer();
        record("Prepare BEFORE device creation: DRED=0x%08X CPU-debug-layer=0x%08X GPU-based-validation=off",
            static_cast<unsigned>(dred_hr),static_cast<unsigned>(debug_hr));
        if(log && FAILED(debug_hr)) log("GPU crash diagnostics: SDK Layers unavailable; DRED crash breadcrumbs remain enabled if supported");
    });
}
void attach(ID3D12Device* device) noexcept {
    auto* s=state(); if(!s || !device) return;
    std::lock_guard lock{s->mutex};
    for(auto& entry:s->devices) if(entry.device.Get()==device) return;
    for(auto& entry:s->devices) if(!entry.device) {
        entry.device=device;
        auto hr=device->QueryInterface(IID_PPV_ARGS(&entry.info));
        if(SUCCEEDED(hr)) hr=entry.info->RegisterMessageCallback(&message,
            D3D12_MESSAGE_CALLBACK_IGNORE_FILTERS,nullptr,&entry.cookie);
        record("Attach device=%p validation-callback=0x%08X",device,static_cast<unsigned>(hr));
        entry.event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        hr=device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&entry.fence));
        if(SUCCEEDED(hr) && entry.event) hr=entry.fence->SetEventOnCompletion(UINT64_MAX,entry.event);
        if(SUCCEEDED(hr) && entry.event && RegisterWaitForSingleObject(&entry.wait,entry.event,&removed,
            &entry,INFINITE,WT_EXECUTEONLYONCE)) record("Device-removal event armed device=%p",device);
        else record("Device-removal event unavailable hr=0x%08X win32=%lu",static_cast<unsigned>(hr),GetLastError());
        return;
    }
    record("GPU crash device capacity reached");
}
void name(ID3D12Object* object,const wchar_t* text) noexcept {
    if(object) static_cast<void>(object->SetName(text));
}
void marker(ID3D12GraphicsCommandList* list,const char* text) noexcept {
    // Legacy ANSI string metadata, understood by DRED without PIX runtime.
    if(list) list->SetMarker(1,text,static_cast<UINT>(std::strlen(text)+1));
}
void report_if_removed(ID3D12Device* device) noexcept {
    auto* s=state(); if(!s || !device) return;
    const auto reason=device->GetDeviceRemovedReason(); if(SUCCEEDED(reason)) return;
    // Entries are published on the creation thread before rendering begins.
    // Retain their COM resources until process exit for the asynchronous event.
    Device* found{};
    { std::lock_guard lock{s->mutex};
      for(auto& entry:s->devices) if(entry.device.Get()==device) { found=&entry; break; } }
    if(found) report(*found,reason);
}
} // namespace xrfb::gpu_crash
#endif

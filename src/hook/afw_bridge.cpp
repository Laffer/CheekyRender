#include "pipeline_capture.hpp"
#include "afw_bridge.hpp"
#include "afw_runtime_abi.hpp"
#include "afw_history.hpp"
#include "d3d12_command_owner.hpp"
#include "afw_motion_trace.hpp"
#include "afw_quality_capture.hpp"
#include "afw_traffic.hpp"
#include "gpu_crash_diagnostics.hpp"
#include "xrfb/runtime_settings.hpp"
#include "fh6_object_history.hpp"
#include "xrfb/frame_transport_protocol.hpp"
#include "xrfb/camera_transform.hpp"

#include <DirectXMath.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>

namespace xrfb::afw {
namespace {
using Microsoft::WRL::ComPtr;
using namespace DirectX;

struct Slot {
    Input input{};
    ComPtr<ID3D12Resource> depth, motion, packed_motion;
    // Rigid candidates and private guides retain the owning image's lifetime.
    fh6::object_history::RigidSnapshot rigid_guides{};
    bool packed_valid{};
    traffic::Context traffic_context;
    Slot* same_eye_reference{};
    // Each slot owns its input timeline. Independent game queues must not
    // signal the AFW retirement fence or overtake another slot's copies.
    ComPtr<ID3D12Fence> input_fence;
    std::uint64_t input_signal{};
    abi::Texture depth_view{}, motion_view{}, packed_view{};
    ID3D12CommandList* recorded_on{};
    std::uint64_t ready{}, retired{}, capture_sequence{};
    bool consumed{};
    // Timestamp slots follow this input's existing submission retirement.
    std::uint64_t timing_retired{};
    bool timing_recorded{};
};
struct GpuTimingSample {
    std::uint64_t retired{};
    double total_ms{}, warp_ms{};
};
struct State {
    std::recursive_mutex mutex;
    std::array<Slot, 8> slots{};
    std::size_t next_slot{};
    ComPtr<ID3D12Device> device;
    // Signalled only by the presentation queue after AFW submissions.
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12CommandQueue> presentation_queue;
    std::uint64_t signal{}, last_warp_signal{}, count{}, input_count{};
    Slot* pending_warp{};
    std::array<Slot*,2> pending_readers{}, native_slots{};
    Slot* previous_native{};
    abi::Texture traffic_view{};
    std::array<int,3> traffic_table_tail{-1,-1,-1};
    dlss::LogSink log{};
    dlss::ControlSource control{};
    HMODULE module{};
    std::wstring loaded_path;
    abi::Renderer* renderer{};
    abi::InitDevice init_device{};
    abi::InitFrameWarp init_warp{};
    abi::EvaluateFrameWarp evaluate{};
    abi::Eyes eyes{};
    std::uint32_t width{}, height{};
    DXGI_FORMAT format{};
    std::uint64_t previous_render{};
    std::uint32_t history_frames{};
    std::uint64_t previous_history_generation{};
    std::uint32_t previous_eye{};
    std::uint32_t previous_options{};
    float previous_ipd{}, previous_world_scale{}, previous_convergence{};
    bool history{}, fatal{};
    ComPtr<ID3D12QueryHeap> timing_queries;
    ComPtr<ID3D12Resource> timing_readback;
    std::uint64_t timestamp_frequency{};
    GpuTimingSample gpu_timing{};
    bool timing_attempted{};
    bool previous_same_eye_motion{};
    Matrix4x4 previous_head_view{};
    bool previous_head_view_valid{};
    AfwRuntimeState last_state{AfwRuntimeState::disabled};
    std::string last_message;
    bool status_published{};
    std::string fault_message;
    DWORD fault_error{};
    dlss::FrameTokenIdentity rejected_token{};
    std::uint64_t rejected_render{};
};
// The runtime has no destroy export. Retain its module and API for the life of
// the game, including while AFW is deselected; never unload live GPU objects.
State state;

constexpr unsigned timestamps_per_slot=4U;

void initialize_timings(ID3D12CommandQueue* queue) noexcept {
    if(!performance_diagnostics_enabled()) return;
    if(state.timing_attempted) return;
    state.timing_attempted=true;
    if(FAILED(queue->GetTimestampFrequency(&state.timestamp_frequency)) ||
       state.timestamp_frequency==0U) return;
    D3D12_QUERY_HEAP_DESC queries{};
    queries.Type=D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    queries.Count=static_cast<UINT>(state.slots.size())*timestamps_per_slot;
    if(FAILED(state.device->CreateQueryHeap(&queries,IID_PPV_ARGS(&state.timing_queries)))) return;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type=D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width=static_cast<UINT64>(queries.Count)*sizeof(std::uint64_t);
    buffer.Height=1U;
    buffer.DepthOrArraySize=1U;
    buffer.MipLevels=1U;
    buffer.SampleDesc.Count=1U;
    buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if(FAILED(state.device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,
        D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&state.timing_readback))))
        state.timing_queries.Reset();
}

void collect_timings() noexcept {
    if(!state.timing_readback || !state.fence || state.timestamp_frequency==0U) return;
    const auto completed=state.fence->GetCompletedValue();
    if(completed==UINT64_MAX) return;
    for(std::size_t i{};i<state.slots.size();++i) {
        auto& slot=state.slots[i];
        if(!slot.timing_recorded || !slot.timing_retired || slot.timing_retired>completed) continue;
        const auto offset=i*timestamps_per_slot*sizeof(std::uint64_t);
        D3D12_RANGE range{offset,offset+timestamps_per_slot*sizeof(std::uint64_t)};
        void* mapped{};
        if(FAILED(state.timing_readback->Map(0U,&range,&mapped)) || !mapped) continue;
        std::array<std::uint64_t,timestamps_per_slot> ticks{};
        std::memcpy(ticks.data(),static_cast<const unsigned char*>(mapped)+offset,sizeof(ticks));
        const D3D12_RANGE written{0U,0U};
        state.timing_readback->Unmap(0U,&written);
        auto& sample=state.gpu_timing;
        if(ticks[0]<=ticks[1] && ticks[1]<=ticks[2] && ticks[2]<=ticks[3] &&
           slot.timing_retired>sample.retired) {
            const auto milliseconds=1000.0/static_cast<double>(state.timestamp_frequency);
            sample={slot.timing_retired,static_cast<double>(ticks[3]-ticks[0])*milliseconds,
                static_cast<double>(ticks[2]-ticks[1])*milliseconds};
        }
        slot.timing_recorded=false;
        slot.timing_retired=0U;
    }
}

#if XRFB_AFW_HISTORY_TRACE
// Numeric observations only: no game hooks, GPU readbacks, retained resources,
// or worker thread. Eight seconds per requested-option change, at most 256 rows.
struct HistoryObservation {
    struct Previous {
        std::array<float,3> position{};
        std::uint64_t render{}, generation{};
        bool valid{};
    };
    std::array<Previous,2> eyes{};
    history::Bindings sum{};
    std::uint64_t started{}, last_row{};
    unsigned requested{}, rows{}, initial_rows{}, frames{};
    bool initialized{}, finished{};

    bool begin(unsigned value) noexcept {
        if(!initialized || requested!=value) {
            requested=value; initialized=true; finished=false;
            started=GetTickCount64(); last_row=0U; initial_rows=0U;
            frames=0U; sum={};
        }
        return !finished && rows<256U;
    }

    void record(const Input& input,unsigned effective,float cutoff,float world_scale,
                const abi::Evaluate& params,const history::Bindings& bindings) noexcept {
        if(input.eye>=eyes.size()) return;
        auto& previous=eyes[input.eye];
        const bool same_eye=previous.valid && !input.reset &&
            previous.generation==input.history_generation &&
            input.render_id==previous.render+2U;
        std::array<float,3> delta{};
        if(same_eye) for(unsigned i{};i<3U;++i) delta[i]=input.position[i]-previous.position[i];
        const auto old_render=previous.render;
        previous={input.position,input.render_id,input.history_generation,true};
        if(finished || rows>=256U) return;
        ++frames; sum.calls+=bindings.calls; sum.unmatched+=bindings.unmatched;
        sum.ready=bindings.ready;
        for(unsigned i{};i<5U;++i) {
            sum.original[i]+=bindings.original[i];
            sum.replacement[i]+=bindings.replacement[i];
            sum.other_list[i]+=bindings.other_list[i];
        }
        const auto now=GetTickCount64();
        const bool ending=now-started>=8000U;
        if(initial_rows>=4U && now-last_row<1000U && !ending) return;
        char text[1200]{};
        std::snprintf(text,sizeof(text),
            "AFW history selection: end=%u token=%u render=%llu eye=%u gen=%llu "
            "requested=0x%x effective=0x%x cutoff=%.3g worldScale=%.3g "
            "p10=%.9g p11=%.9g p14=%.9g inverted=%u clear=%u motionType=%d "
            "mvScale=%.6g,%.6g sameEye=%u prevRender=%llu delta=%.6g,%.6g,%.6g "
            "ready=0x%x frames=%u calls=%u unmatched=%u "
            "original42/47/50/51/52=%u,%u,%u,%u,%u "
            "replacement42/47/50/51/52=%u,%u,%u,%u,%u "
            "otherList42/47/50/51/52=%u,%u,%u,%u,%u",
            ending?1U:0U,input.token.index,
            static_cast<unsigned long long>(input.render_id),input.eye,
            static_cast<unsigned long long>(input.history_generation),requested,effective,
            cutoff,world_scale,input.view_to_clip[10],input.view_to_clip[11],
            input.view_to_clip[14],input.depth_inverted?1U:0U,params.clear?1U:0U,
            params.motion_type,params.motion_scale[0],params.motion_scale[1],same_eye?1U:0U,
            static_cast<unsigned long long>(old_render),delta[0],delta[1],delta[2],
            sum.ready,frames,sum.calls,sum.unmatched,
            sum.original[0],sum.original[1],sum.original[2],sum.original[3],sum.original[4],
            sum.replacement[0],sum.replacement[1],sum.replacement[2],sum.replacement[3],sum.replacement[4],
            sum.other_list[0],sum.other_list[1],sum.other_list[2],sum.other_list[3],sum.other_list[4]);
        if(state.log) state.log(text);
        ++rows; ++initial_rows; last_row=now; frames=0U; sum={}; finished=ending;
    }
} history_observation;
#endif

void status(const AfwRuntimeState value, const char* message,
            const DWORD error = 0U, const char* log_message = nullptr) noexcept {
    if (value == AfwRuntimeState::faulted) {
        state.fault_message = message;
        state.fault_error = error;
    }
    const auto* stable_message=log_message ? log_message : message;
    const bool changed = state.last_state != value || state.last_message != stable_message;
    if (changed) state.status_published = false;
    if (state.control != nullptr &&
        (performance_diagnostics_enabled() || !state.status_published || value == AfwRuntimeState::faulted)) {
        if (auto* shared = state.control(); shared != nullptr) {
            ControlWriteGuard update{*shared};
            shared->afw_runtime_state = static_cast<std::uint32_t>(value);
            shared->afw_last_error = error;
            if (performance_diagnostics_enabled()) shared->afw_evaluation_count = state.count;
            std::snprintf(shared->afw_status, std::size(shared->afw_status),
                          "%s", message);
            state.status_published = true;
        }
    }
    if (changed) {
        if (state.log != nullptr) {
            char text[192]{};
            std::snprintf(text, sizeof(text), "AFW: %s (error=0x%08lX)", stable_message, error);
            state.log(text);
        }
        state.last_state = value;
        state.last_message = stable_message;
    }
}

void transition(ID3D12GraphicsCommandList* commands, ID3D12Resource* resource,
                const D3D12_RESOURCE_STATES from,
                const D3D12_RESOURCE_STATES to) noexcept {
    if (from == to) return;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = from;
    barrier.Transition.StateAfter = to;
    commands->ResourceBarrier(1U, &barrier);
}

DXGI_FORMAT copy_format(const DXGI_FORMAT source) noexcept {
    switch (source) {
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    default: return source;
    }
}

bool copy_input(ID3D12GraphicsCommandList* commands, ID3D12Resource* source,
                D3D12_RESOURCE_STATES source_state, D3D12_BOX region,
                ComPtr<ID3D12Resource>& destination,
                abi::Texture& view) noexcept {
    if (source == nullptr) return false;
    auto desc = source->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        desc.SampleDesc.Count != 1U || desc.DepthOrArraySize != 1U ||
        desc.MipLevels != 1U || region.right <= region.left ||
        region.bottom <= region.top || region.right > desc.Width ||
        region.bottom > desc.Height) return false;
    if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0U &&
        (region.left != 0U || region.top != 0U ||
         region.right != desc.Width || region.bottom != desc.Height)) return false;
    desc.Width = region.right - region.left;
    desc.Height = region.bottom - region.top;
    desc.Format = copy_format(desc.Format);
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (destination == nullptr ||
        destination->GetDesc().Width != desc.Width ||
        destination->GetDesc().Height != desc.Height ||
        destination->GetDesc().Format != desc.Format) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        ComPtr<ID3D12Resource> replacement;
        if (FAILED(state.device->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(&replacement)))) return false;
        // Reuse a descriptor position only after this slot's retirement fence.
        const auto descriptor = view.srv;
        destination = std::move(replacement);
        view = {};
        view.srv = descriptor;
    }
    transition(commands, source, source_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(commands, destination.Get(), D3D12_RESOURCE_STATE_COMMON,
               D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = source;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = destination.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    const auto depth_stencil = (source->GetDesc().Flags &
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0U;
    commands->CopyTextureRegion(&dst, 0U, 0U, 0U, &src,
                               depth_stencil ? nullptr : &region);
    transition(commands, destination.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_COMMON);
    transition(commands, source, D3D12_RESOURCE_STATE_COPY_SOURCE, source_state);
    return true;
}

// Isolated SEH boundaries do not contain C++ objects requiring unwinding.
DWORD initialize_device(abi::InitDevice function, abi::Device* params,
                        abi::Renderer** output) noexcept {
    __try { *output = function(*params); return 0U; }
    __except(EXCEPTION_EXECUTE_HANDLER) { return GetExceptionCode(); }
}
DWORD initialize_warp(abi::InitFrameWarp function, abi::Init* params,
                      abi::Eyes* output) noexcept {
    __try { *output = function(*params); return 0U; }
    __except(EXCEPTION_EXECUTE_HANDLER) { return GetExceptionCode(); }
}
DWORD evaluate_warp(abi::EvaluateFrameWarp function, abi::Evaluate* params) noexcept {
    __try { function(*params); return 0U; }
    __except(EXCEPTION_EXECUTE_HANDLER) { return GetExceptionCode(); }
}

bool initialize(ID3D12CommandQueue* queue, const D3D12_RESOURCE_DESC& desc,
                const ControlBlockV1& settings) {
    if (state.fatal) return false;
    if (state.presentation_queue && state.presentation_queue.Get() != queue) {
        status(AfwRuntimeState::faulted, "AFW presentation queue changed; restart the game");
        return false;
    }
    const auto length = wcsnlen_s(settings.afw_runtime_path,
                                  std::size(settings.afw_runtime_path));
    const std::wstring path{settings.afw_runtime_path, length};
    if (path.empty() || length == std::size(settings.afw_runtime_path) ||
        (path.size() < 3U || (path[1] != L':' && path.substr(0, 2) != L"\\\\"))) {
        status(AfwRuntimeState::faulted, "AFW runtime path must be an absolute DLL path", ERROR_BAD_PATHNAME);
        return false;
    }
    if (state.module != nullptr && state.loaded_path != path) {
        status(AfwRuntimeState::faulted, "Restart the game to change the AFW runtime DLL");
        return false;
    }
    if (state.module == nullptr) {
        state.module = LoadLibraryExW(path.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (state.module == nullptr) {
            status(AfwRuntimeState::faulted, "Unable to load PDAFWPlugin.dll", GetLastError());
            return false;
        }
        state.loaded_path = path;
        state.init_device = reinterpret_cast<abi::InitDevice>(GetProcAddress(state.module, "InitDevice"));
        state.init_warp = reinterpret_cast<abi::InitFrameWarp>(GetProcAddress(state.module, "InitFrameWarp"));
        state.evaluate = reinterpret_cast<abi::EvaluateFrameWarp>(GetProcAddress(state.module, "EvaluateFrameWarp"));
        if (!state.init_device || !state.init_warp || !state.evaluate) {
            state.fatal = true;
            status(AfwRuntimeState::faulted, "AFW runtime is missing required exports", ERROR_PROC_NOT_FOUND);
            return false;
        }
    }
    if (state.renderer == nullptr) {
        pipeline_capture::install_device(state.device.Get(),state.module,state.log);
        history::install_device(state.device.Get(), state.log);
        abi::Device params{};
        params.d3d12_device = state.device.Get();
        params.queue = queue;
        const auto error = initialize_device(state.init_device, &params, &state.renderer);
        if (error != 0U || state.renderer == nullptr) {
            state.fatal = true;
            status(AfwRuntimeState::faulted, "AFW InitDevice failed; check the runtime DLL", error);
            return false;
        }
        state.presentation_queue = queue;
    }
    // InitFrameWarp depends only on texture dimensions and formats. Temporal
    // discontinuities warm up through spatial-only evaluations below;
    // reallocating here repeatedly discards the opposite eye.
    if (!state.eyes.eye[0].color.resource || !state.eyes.eye[1].color.resource ||
        state.width != desc.Width || state.height != desc.Height ||
        state.format != desc.Format) {
        if (state.fence->GetCompletedValue() < state.last_warp_signal) {
            status(AfwRuntimeState::waiting_for_inputs, "Waiting for AFW GPU history before reset");
            return false;
        }
        abi::Init params{static_cast<int>(desc.Width), static_cast<int>(desc.Height),
                         desc.Format, desc.Format};
        const auto error = initialize_warp(state.init_warp, &params, &state.eyes);
        if (error != 0U || !state.eyes.eye[0].color.resource || !state.eyes.eye[1].color.resource) {
            state.fatal = true;
            status(AfwRuntimeState::faulted, "AFW InitFrameWarp failed; runtime may be a dummy DLL", error);
            return false;
        }
        state.width = static_cast<std::uint32_t>(desc.Width);
        state.height = desc.Height;
        state.gpu_timing={};
        for(auto& slot:state.slots) { slot.timing_recorded=false; slot.timing_retired=0U; }
        state.format = desc.Format;
        for (auto& slot : state.slots) {
            slot.depth_view = {};
            slot.motion_view = {};
            slot.packed_view = {};
        }
        state.history = false;
        state.traffic_view = {};
        state.traffic_table_tail = {-1,-1,-1};
        state.previous_native = nullptr;
        state.native_slots = {};
    }
    return true;
}

abi::Matrix matrix(FXMMATRIX value) noexcept {
    XMFLOAT4X4 rows;
    XMStoreFloat4x4(&rows, value);
    abi::Matrix result;
    // A row-vector matrix in row-major memory has the same bytes as its
    // transpose used with column vectors in GLM's column-major memory.
    std::memcpy(result.values, &rows, sizeof(rows));
    return result;
}

void texture_view(abi::Texture& view, ID3D12Resource* resource) {
    if (view.resource == resource && view.shader_view.ptr != 0U) return;
    view.resource = resource;
    view.state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    view.srv = state.renderer->CreateSRV(resource, view.srv);
    view.shader_view = state.renderer->GetGPUDescriptorHandle(view.srv);
}
bool traffic_texture_view() {
    auto& view=state.traffic_view;
    if(!view.resource) return false;
    if(!view.shader_view.ptr) {
        // AFW root table 1 spans four SRVs. Give the entire range valid
        // descriptors, even though the patched shader only reads its first.
        view.srv=state.renderer->CreateSRV(view.resource,view.srv);
        for(auto& descriptor:state.traffic_table_tail)
            descriptor=state.renderer->CreateSRV(view.resource,descriptor);
        auto* heap=state.renderer->GetViewHeap();
        if(!heap || view.srv<0 || static_cast<UINT>(view.srv)+4U>heap->GetDesc().NumDescriptors) return false;
        for(unsigned i=0;i<state.traffic_table_tail.size();++i)
            if(state.traffic_table_tail[i]!=view.srv+static_cast<int>(i)+1) return false;
        view.shader_view=state.renderer->GetGPUDescriptorHandle(view.srv);
    }
    return view.shader_view.ptr!=0;
}
} // namespace

void configure(dlss::LogSink log, dlss::ControlSource control) noexcept {
    std::lock_guard lock{state.mutex};
    state.log = log;
    state.control = control;
}

void capture_inputs(ID3D12GraphicsCommandList* commands, const Input& input) noexcept {
    std::lock_guard lock{state.mutex};
    if (commands == nullptr || input.depth == nullptr || input.motion == nullptr) return;
    if (state.fatal) return;
    if (!input.depth_inverted) {
        state.rejected_token = input.token;
        state.rejected_render = input.render_id;
        status(AfwRuntimeState::faulted, "AFW requires reversed-Z depth in this integration");
        return;
    }
    ComPtr<ID3D12Device> device;
    if (FAILED(commands->GetDevice(IID_PPV_ARGS(&device)))) return;
    if (state.device != nullptr && state.device.Get() != device.Get()) {
        status(AfwRuntimeState::faulted, "AFW device changed; restart the game");
        return;
    }
    if (state.device == nullptr) {
        if (FAILED(device->CreateFence(0U, D3D12_FENCE_FLAG_NONE,
                                       IID_PPV_ARGS(&state.fence)))) return;
        state.device = device;
    }
    const auto completed = state.fence->GetCompletedValue();
    if (completed == UINT64_MAX) {
        state.fatal = true;
        status(AfwRuntimeState::faulted, "AFW device removed; restart the game");
        return;
    }
    for (std::size_t attempt{}; attempt < state.slots.size(); ++attempt) {
        auto& slot = state.slots[state.next_slot++ % state.slots.size()];
        const auto pinned_reference = state.previous_native ? state.previous_native->same_eye_reference : nullptr;
        if (slot.recorded_on != nullptr || &slot == state.pending_warp ||
            &slot == state.previous_native || &slot == pinned_reference ||
            &slot == state.native_slots[0] || &slot == state.native_slots[1] ||
            &slot == state.pending_readers[0] || &slot == state.pending_readers[1] ||
            completed < slot.retired) continue;
        if (slot.input_fence) {
            const auto input_completed = slot.input_fence->GetCompletedValue();
            if (input_completed == UINT64_MAX || input_completed < slot.ready) continue;
        } else {
            const auto result = device->CreateFence(0U, D3D12_FENCE_FLAG_NONE,
                                                    IID_PPV_ARGS(&slot.input_fence));
            if (FAILED(result)) {
                state.rejected_token = input.token;
                state.rejected_render = input.render_id;
                status(AfwRuntimeState::faulted, "AFW input fence creation failed",
                       static_cast<DWORD>(result));
                return;
            }
        }
        if (!copy_input(commands, input.depth, input.depth_state, input.depth_region,
                        slot.depth, slot.depth_view) ||
            !copy_input(commands, input.motion, input.motion_state, input.motion_region,
                        slot.motion, slot.motion_view)) {
            // Even a partial copy must retire before its resources are reused.
            slot.recorded_on = commands;
            slot.consumed = true;
            state.rejected_token = input.token;
            state.rejected_render = input.render_id;
            status(AfwRuntimeState::faulted, "Unsupported AFW depth/motion texture or region");
            return;
        }
        slot.input = input;
        slot.packed_valid = false;
        slot.same_eye_reference = nullptr;
        slot.rigid_guides.count = 0; slot.rigid_guides.complete = false;
        if (input.same_eye_motion && !input.reset) {
            fh6::view_history::Identity identity{};
            identity.token = input.token; identity.render_id = input.render_id;
            identity.camera_sequence = input.camera_sequence; identity.found = true;
            identity.eye = static_cast<std::uint32_t>(input.eye == 0 ? FrameEye::left : FrameEye::right);
            const auto owner = fh6::view_history::guides(identity);
            if (owner.generation == input.history_generation)
                fh6::object_history::snapshot(owner, slot.rigid_guides);
        }
        if (input.packed_motion && input.same_eye_motion && !input.reset) {
            const auto packed_desc = input.packed_motion->GetDesc();
            const auto pixel_bytes = packed_desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM ? 4ULL :
                packed_desc.Format == DXGI_FORMAT_R32G32B32A32_FLOAT ? 16ULL : 8ULL;
            // Bound optional staging to 128 MiB across eight input slots.
            // Missing guides must not prevent ordinary AFW rendering.
            constexpr std::uint64_t slot_budget = 16ULL * 1024 * 1024;
            if (packed_desc.Width && packed_desc.Height &&
                packed_desc.Width <= slot_budget / pixel_bytes / packed_desc.Height) {
                const D3D12_BOX region{0, 0, 0, static_cast<UINT>(packed_desc.Width), packed_desc.Height, 1};
                slot.packed_valid = copy_input(commands, input.packed_motion.Get(), input.packed_motion_state,
                    region, slot.packed_motion, slot.packed_view);
            }
        }
        pipeline_capture::texture(commands,input.render_id,"native-motion-afw-input",input.motion,input.motion_state,input.motion_region);
        pipeline_capture::texture(commands,input.render_id,"native-depth-afw-input",input.depth,input.depth_state,input.depth_region);
        pipeline_capture::texture(commands,input.render_id,"native-color-before-dlss",input.color,input.color_state,input.color_region);
        if(input.packed_motion)pipeline_capture::texture(commands,input.render_id,"native-packed-geometry-motion",input.packed_motion.Get(),input.packed_motion_state);
        pipeline_capture::bytes(input.render_id,"afw-native-motion-scale",input.motion_scale.data(),sizeof(input.motion_scale));
        pipeline_capture::bytes(input.render_id,"afw-native-clip-to-previous",input.clip_to_previous.data(),sizeof(input.clip_to_previous));
        quality_capture::record_input(commands, input, slot.input_fence.Get(),
                                      slot.input_signal + 1U);
        slot.capture_sequence = ++state.input_count;
        slot.recorded_on = commands;
        slot.ready = 0U;
        slot.retired = 0U;
        slot.consumed = false;
        return;
    }
    status(AfwRuntimeState::waiting_for_inputs, "Waiting for an available AFW input slot");
}

void notify_submission(ID3D12CommandQueue* queue, UINT count,
                       ID3D12CommandList* const* commands) noexcept {
    std::lock_guard lock{state.mutex};
    if (queue == nullptr || commands == nullptr || state.fatal) return;
    for (auto& slot : state.slots) {
        for (UINT index{}; slot.recorded_on != nullptr && index < count; ++index) {
            if (slot.recorded_on == commands[index]) {
                const auto signal = ++slot.input_signal;
                const auto result = queue->Signal(slot.input_fence.Get(), signal);
                if (FAILED(result)) {
                    state.fatal = true;
                    status(AfwRuntimeState::faulted, "AFW input fence signal failed",
                           static_cast<DWORD>(result));
                    return;
                }
                slot.ready = signal;
                slot.recorded_on = nullptr;
                break;
            }
        }
    }
}

bool warp(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* commands,
          ID3D12Resource* backbuffer, const std::array<ID3D12Resource*, 2>& targets,
          dlss::FrameTokenIdentity token, std::uint64_t render_id, std::uint32_t eye,
          std::uint64_t camera_sequence,
          const ControlBlockV1& settings) noexcept {
    std::lock_guard lock{state.mutex};
    if (state.fatal) {
        const auto message = state.fault_message;
        status(AfwRuntimeState::faulted, message.c_str(), state.fault_error);
        return false;
    }
    Slot* source{};
    for (auto& candidate : state.slots) {
        const auto matches = token.valid
            ? candidate.input.token.valid && candidate.input.token.index == token.index &&
                candidate.input.token.pointer == token.pointer
            : candidate.input.render_id == render_id;
        if (matches && candidate.input.render_id == render_id &&
            candidate.input.camera_sequence == camera_sequence && candidate.input.eye == eye && candidate.ready != 0U &&
            candidate.recorded_on == nullptr && !candidate.consumed) {
            if (!source || candidate.capture_sequence > source->capture_sequence)
                source = &candidate;
        }
    }
    if (source == nullptr) {
        const auto rejected = token.valid
            ? state.rejected_token.valid && state.rejected_token.index == token.index
            : state.rejected_render != 0U && state.rejected_render == render_id;
        if (rejected) return false;
        status(AfwRuntimeState::waiting_for_inputs, "Waiting for frame-matched DLSS depth, motion and camera data");
        return false;
    }
    auto& input = source->input;
    if (!std::all_of(input.view_to_clip.begin(), input.view_to_clip.end(),
            [](float value) { return std::isfinite(value); }) ||
        !std::isfinite(input.motion_scale[0]) || !std::isfinite(input.motion_scale[1])) {
        status(AfwRuntimeState::faulted, "Invalid AFW camera matrices or motion scale");
        return false;
    }
    if (std::abs(input.view_to_clip[0]) < 0.001F ||
        std::abs(input.view_to_clip[0]) > 100.0F ||
        std::abs(input.view_to_clip[5]) < 0.001F ||
        std::abs(input.view_to_clip[5]) > 100.0F ||
        std::abs(std::abs(input.view_to_clip[11]) - 1.0F) > 0.01F ||
        std::abs(input.view_to_clip[14]) < 1.0e-8F ||
        std::abs(input.view_to_clip[15]) > 0.0001F) {
        status(AfwRuntimeState::faulted, "Unsupported or singular AFW perspective projection");
        return false;
    }
    const auto basis_valid = [](const std::array<float, 3>& vector) noexcept {
        const auto length = vector[0] * vector[0] + vector[1] * vector[1] + vector[2] * vector[2];
        return std::isfinite(length) && std::abs(length - 1.0F) < 0.15F;
    };
    if (!basis_valid(input.right) || !basis_valid(input.up) || !basis_valid(input.forward) ||
        !std::all_of(input.position.begin(), input.position.end(),
                    [](float value) { return std::isfinite(value) && std::abs(value) < 1.0e8F; })) {
        status(AfwRuntimeState::faulted, "Invalid AFW camera basis or world position");
        return false;
    }
    const auto desc = backbuffer->GetDesc();
    if (!initialize(queue, desc, settings)) return false;
    if (!d3d12_commands::ensure(commands)) {
        status(AfwRuntimeState::faulted, "AFW command-list forwarding unavailable");
        return false;
    }
    pipeline_capture::drain();
    pipeline_capture::configure(render_id,static_cast<unsigned>(desc.Width),desc.Height);
    auto options = settings.afw_options;
    // The supplied nearby shaders reconstruct reversed-Z distance assuming
    // an approximately infinite far plane. Keep originals for other projections.
    if (std::abs(input.view_to_clip[10]) > 0.001F) options &= ~2U;
    initialize_timings(queue);
    collect_timings();
    constexpr float cutoffs[]{0.5F, 1.0F, 2.0F, 5.0F, 10.0F, 0.0F};
    const auto cutoff = std::min(5U, (options >> 2U) & 7U);
    const auto requested_cutoff = cutoffs[cutoff] * settings.world_scale;
    unsigned scaled_cutoff = cutoff == 5U ? 5U : 0U;
    if (cutoff != 5U) {
        for (unsigned i{1U}; i < 5U; ++i)
            if (std::abs(cutoffs[i] - requested_cutoff) < std::abs(cutoffs[scaled_cutoff] - requested_cutoff)) scaled_cutoff = i;
    }
    options = (options & ~0x1CU) | (scaled_cutoff << 2U);
    const auto moving_encoded=(options>>26U)&7U;
    unsigned scaled_moving=5U;
    if(moving_encoded>=1U && moving_encoded<=5U) {
        const auto requested=cutoffs[moving_encoded-1U]*settings.world_scale;
        scaled_moving=0U;
        for(unsigned i=1U;i<5U;++i)
            if(std::abs(cutoffs[i]-requested)<std::abs(cutoffs[scaled_moving]-requested)) scaled_moving=i;
    }
    // Finite cutoffs share the classifier's infinite-far reversed-Z depth model.
    if(std::abs(input.view_to_clip[10])>0.001F) scaled_moving=5U;
    options=(options & ~(7U<<26U)) | (((scaled_moving+1U)%6U)<<26U);
    const auto discontinuity = !state.history || input.reset ||
        input.history_generation != state.previous_history_generation ||
        input.same_eye_motion != state.previous_same_eye_motion ||
        options != state.previous_options ||
        std::abs(settings.effective_ipd_m - state.previous_ipd) > 0.0005F ||
        std::abs(settings.world_scale - state.previous_world_scale) > 0.0001F ||
        std::abs(settings.convergence_m - state.previous_convergence) > 0.001F ||
        state.previous_eye == eye || render_id != state.previous_render + 1U;
    // ClearBeforeWarping clears the destination color; it does not reset the
    // DLL's stored camera/depth/motion history. After a gap, refresh both eyes
    // without temporal warping before interpreting native N->N-2 motion again.
    const auto temporal_history_valid = !discontinuity && state.history_frames >= 2U;
    if (discontinuity) {
        state.previous_native = nullptr;
        state.native_slots = {};
    }
    const auto wait_result = queue->Wait(source->input_fence.Get(), source->ready);
    if (FAILED(wait_result)) {
        status(AfwRuntimeState::faulted, "AFW input queue wait failed",
               static_cast<DWORD>(wait_result));
        return false;
    }

#if XRFB_GPU_CRASH_DIAGNOSTICS
    char diagnostic_label[160]{};
    std::snprintf(diagnostic_label,sizeof(diagnostic_label),"AFW warp render=%llu eye=%u temporal=%u",
        render_id,eye,temporal_history_valid ? 1U : 0U);
    gpu_crash::marker(commands,diagnostic_label);
#endif

    texture_view(source->depth_view, source->depth.Get());
    texture_view(source->motion_view, source->motion.Get());
    auto* heap = state.renderer->GetViewHeap();
    if (heap == nullptr) {
        status(AfwRuntimeState::faulted, "AFW runtime did not provide a descriptor heap");
        return false;
    }
    commands->SetDescriptorHeaps(1U, &heap);
    const bool measure=state.timing_queries && state.timing_readback;
    const auto query_base=static_cast<UINT>(source-state.slots.data())*timestamps_per_slot;
    source->timing_recorded=false;
    source->timing_retired=0U;
    if(measure) commands->EndQuery(state.timing_queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,query_base);
    // COMMON is the handoff state for the private copies. The input command
    // list may run on a compute queue, where PIXEL_SHADER_RESOURCE is invalid.
    transition(commands, source->depth.Get(), D3D12_RESOURCE_STATE_COMMON,
               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(commands, source->motion.Get(), D3D12_RESOURCE_STATE_COMMON,
               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    auto& native = state.eyes.eye[eye];
    abi::Texture color{};
    color.resource = backbuffer;
    color.state = D3D12_RESOURCE_STATE_PRESENT;
    // Copy takes care of transitions and returns both resources to their
    // declared states. No game-side descriptor bindings are changed here.
    state.renderer->Copy(commands, native.color, color, {}, 0U, 0U);

    // Streamline's forward vector is a world direction. View-space +Z points
    // backwards for a right-handed projection, and forwards for LH FH6.
    const auto z_sign = input.view_to_clip[11] < 0.0F ? -1.0F : 1.0F;
    const XMFLOAT4X4 view_to_world{
        input.right[0], input.right[1], input.right[2], 0.0F,
        input.up[0], input.up[1], input.up[2], 0.0F,
        z_sign * input.forward[0], z_sign * input.forward[1], z_sign * input.forward[2], 0.0F,
        input.position[0], input.position[1], input.position[2], 1.0F};
    XMFLOAT4X4 projection;
    std::memcpy(&projection, input.view_to_clip.data(), sizeof(projection));
    const auto src_pose = XMLoadFloat4x4(&view_to_world);
    auto destination_pose = view_to_world;
    const auto offset = settings.effective_ipd_m * settings.world_scale *
        (eye == 0U ? 1.0F : -1.0F);
    destination_pose._41 += offset * input.right[0];
    destination_pose._42 += offset * input.right[1];
    destination_pose._43 += offset * input.right[2];
    auto destination_projection = projection;
    // FH6's convergence is a signed projection shift. Mirror the source-eye
    // shift instead of adding a physical toe-in rotation.
    destination_projection._31 = -projection._31;
    const auto dst_pose = XMLoadFloat4x4(&destination_pose);
    const auto src_proj = XMLoadFloat4x4(&projection);
    const auto dst_proj = XMLoadFloat4x4(&destination_projection);
    abi::Camera camera{};
    camera.src_view_to_world = matrix(src_pose);
    camera.src_world_to_view = matrix(XMMatrixInverse(nullptr, src_pose));
    camera.src_view_to_clip = matrix(src_proj);
    camera.src_clip_to_view = matrix(XMMatrixInverse(nullptr, src_proj));
    camera.dest_view_to_world = matrix(dst_pose);
    camera.dest_world_to_view = matrix(XMMatrixInverse(nullptr, dst_pose));
    camera.dest_view_to_clip = matrix(dst_proj);
    camera.dest_clip_to_view = matrix(XMMatrixInverse(nullptr, dst_proj));
    camera.ui_world_to_view = camera.dest_world_to_view;
    camera.ui_view_to_world = camera.dest_view_to_world;
    camera.ui_view_to_clip = camera.dest_view_to_clip;
    camera.ui_clip_to_view = camera.dest_clip_to_view;
    auto history_options = options;
    // In CombinedWarping, DestPrev is the opposite eye's last native image
    // (N-1), while SrcPrev is this eye's N-2 motion reference. Reuse only the
    // head delta belonging to the last successful AFW evaluation.
    const auto previous_eye_to_base = (options & 2U) != 0U && !discontinuity &&
        input.head_view_valid && state.previous_head_view_valid
        ? invert_matrix4x4(state.previous_head_view) : std::nullopt;
    if (previous_eye_to_base) {
        Matrix4x4 eye_pose{};
        std::memcpy(eye_pose.data(), &view_to_world, sizeof(view_to_world));
        // EyeToWorld = inverse(HeadView) * VehicleCameraToWorld. Move the old
        // eye with the current vehicle camera, retaining its old head pose:
        // inverse(HeadView[N-1]) * HeadView[N] * EyeToWorld[N]. This includes
        // vehicle rotation and translation without cancelling head parallax.
        const auto compensated_pose = multiply_matrix4x4(*previous_eye_to_base,
            multiply_matrix4x4(input.head_view, eye_pose));
        const auto compensated_view = invert_matrix4x4(compensated_pose);
        if (compensated_view) {
            // With hudless=true and ui=null, the runtime's Cam matrix block
            // is unused by ordinary eye warping. Our paired nearby shaders
            // read CamViewToWorld as their historical eye pose: cb124..127
            // in the legacy DLL, cb100..103 in PureDark's split-buffer DLL.
            std::memcpy(camera.ui_view_to_world.values, compensated_pose.data(),
                        sizeof(camera.ui_view_to_world));
            std::memcpy(camera.ui_world_to_view.values, compensated_view->data(),
                        sizeof(camera.ui_world_to_view));
        } else history_options &= ~2U;
    } else history_options &= ~2U;
    // Traffic uses its own N-1 -> N transform, validated by the historical
    // image's full N-1 -> N-3 motion and depth. Never reinterpret N -> N-2 as
    // the runtime's UE-specific adjacent-frame velocity codec.
    bool traffic_ready{};
    auto* historical = state.previous_native;
    auto* reference = historical ? historical->same_eye_reference : nullptr;
    if (temporal_history_valid && (history_options & 3U) == 3U && historical && reference &&
        history::traffic_binding_ready(commands)) {
        const auto frame = [](const Slot& slot) noexcept {
            return traffic::Frame{&slot.input, &slot.rigid_guides, slot.depth.Get(),
                slot.motion.Get(), slot.packed_valid ? slot.packed_motion.Get() : nullptr};
        };
        traffic_ready = traffic::record(state.device.Get(), commands,
            static_cast<unsigned>(source - state.slots.data()), source->traffic_context,
            frame(*source), frame(*historical), frame(*reference), camera,
            static_cast<unsigned>(desc.Width), desc.Height,
            afw_depth_visibility_tolerances[std::min(static_cast<unsigned>(std::size(afw_depth_visibility_tolerances)-1U),(history_options >> 5U) & 7U)],
            history_options,
            state.fence->GetCompletedValue() >= state.last_warp_signal, state.traffic_view);
        if (traffic_ready) {
            state.pending_readers = {historical, reference};
            // The shared root signature exposes t0,space1. Bind that table
            // during history dispatches while leaving Evaluate::ui null.
            traffic_ready=traffic_texture_view();
            state.traffic_view.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        }
        commands->SetDescriptorHeaps(1U, &heap);
    }
    abi::Framebuffer framebuffer{native.color, source->depth_view, source->motion_view};
    abi::Evaluate params{};
    params.commands = commands;
    params.input = &framebuffer;
    params.camera = &camera;
    params.eye = static_cast<int>(eye);
    params.mode = temporal_history_valid ? 3 : 1; // Combined / AlternateEyeWarping
    params.clear = !temporal_history_valid;
    params.motion_type = !input.camera_motion_included ? 2 : (input.same_eye_motion ? 0 : 1);
    params.motion_scale[0] = input.motion_scale[0] * static_cast<float>(desc.Width);
    params.motion_scale[1] = input.motion_scale[1] * static_cast<float>(desc.Height);
    params.ignore_motion_threshold=2.5F*afw_threshold_multiplier(history_options,AfwThreshold::dll_motion_ignore);
    bool observe_history{};
#if XRFB_AFW_HISTORY_TRACE
    observe_history=history_observation.begin(settings.afw_options);
#endif
    history::Scope history_scope{commands, history_options, observe_history,
        traffic_ready ? state.traffic_view.shader_view : D3D12_GPU_DESCRIPTOR_HANDLE{}};
    gpu_crash::marker(commands,traffic_ready ? "AFW native Evaluate with traffic history guide" : "AFW native Evaluate without traffic guide");
#if XRFB_GPU_CRASH_DIAGNOSTICS
    static unsigned logged_traffic{};
    if(traffic_ready && logged_traffic++<32)
        gpu_crash::record("AFW consumer RECORD list=%p render=%llu eye=%u options=0x%X guide=%p table=0x%llX srv=%d tails=%d,%d,%d heap=%p",
            commands,render_id,eye,history_options,state.traffic_view.resource,state.traffic_view.shader_view.ptr,
            state.traffic_view.srv,state.traffic_table_tail[0],state.traffic_table_tail[1],state.traffic_table_tail[2],heap);
#endif
    if(measure) commands->EndQuery(state.timing_queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,query_base+1U);
    pipeline_capture::texture(commands,render_id,"native-post-dlss-present",backbuffer,D3D12_RESOURCE_STATE_PRESENT);
    pipeline_capture::texture(commands,render_id,"afw-private-depth-input",source->depth.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    pipeline_capture::texture(commands,render_id,"afw-private-motion-input",source->motion.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    pipeline_capture::bytes(render_id,"afw-evaluate-parameters",&params,sizeof(params));
    pipeline_capture::begin_afw(commands,heap,input,camera,history_options);
    const auto error = evaluate_warp(state.evaluate, &params);
    if(error==0U)for(unsigned i=0;i<2;++i)pipeline_capture::texture(commands,render_id,
        i==eye?"afw-final-native-eye":"afw-final-reconstructed-eye",state.eyes.eye[i].color.resource,state.eyes.eye[i].color.state);
    pipeline_capture::end_afw(commands,render_id);
    if(measure) commands->EndQuery(state.timing_queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,query_base+2U);
    gpu_crash::marker(commands,"AFW native Evaluate finished; copying finished eyes");
#if XRFB_AFW_HISTORY_TRACE
    history_observation.record(input,history_options,cutoffs[scaled_cutoff],settings.world_scale,
                               params,history_scope.bindings());
#endif
    if (error != 0U) {
        state.fatal = true;
        status(AfwRuntimeState::faulted, "AFW evaluation failed; restart the game", error);
        return false;
    }
    for (std::size_t index{}; index < targets.size(); ++index) {
        if (targets[index] == nullptr) continue; // History-only evaluation.
        abi::Texture destination{};
        destination.resource = targets[index];
        destination.state = D3D12_RESOURCE_STATE_COPY_DEST;
        // The runtime's eye color outputs are left in shader-resource state.
        state.renderer->Copy(commands, destination, state.eyes.eye[index].color,
                              {}, 0U, 0U);
    }
    if(measure) {
        commands->EndQuery(state.timing_queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,query_base+3U);
        commands->ResolveQueryData(state.timing_queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,
            query_base,timestamps_per_slot,state.timing_readback.Get(),
            static_cast<UINT64>(query_base)*sizeof(std::uint64_t));
        source->timing_recorded=true;
    }
    quality_capture::record(commands, backbuffer, state.eyes.eye[1U-eye].color,
        source->depth.Get(), source->motion.Get(), input, camera, discontinuity,
        settings.afw_options, history_options,
        settings, state.fence.Get(), state.log);
    transition(commands, source->depth.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
               D3D12_RESOURCE_STATE_COMMON);
    transition(commands, source->motion.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
               D3D12_RESOURCE_STATE_COMMON);
#if XRFB_NATIVE_MOTION_TRACE
    // These are the exact pre-DLSS guide copies. Sample after AFW has finished
    // using them, on its private list, so probe bindings never reach game draws.
    motion_trace::record(commands, source->depth.Get(), source->motion.Get(),
                         input, state.fence.Get(), state.log);
#endif
    state.pending_warp = source;
    source->same_eye_reference = state.native_slots[eye];
    state.native_slots[eye] = source;
    state.previous_native = source;
    state.previous_render = render_id;
    state.previous_history_generation = input.history_generation;
    state.previous_same_eye_motion = input.same_eye_motion;
    state.previous_head_view = input.head_view;
    state.previous_head_view_valid = input.head_view_valid;
    state.previous_eye = eye;
    state.previous_options = options;
    state.previous_ipd = settings.effective_ipd_m;
    state.previous_world_scale = settings.world_scale;
    state.previous_convergence = settings.convergence_m;
    state.history = true;
    state.history_frames = discontinuity ? 1U : (std::min)(2U, state.history_frames + 1U);
    ++state.count;
    const char* corrections=(options&3U)==0U ? "" : history::corrections_ready(history_options) ?
        "; history ready" : "; history unavailable";
    const char* stable_message = corrections[0] == '\0' ? "Combined warping" :
        std::strcmp(corrections, "; history ready") == 0 ?
            "Combined warping; history ready" : "Combined warping; history unavailable";
    if (!performance_diagnostics_enabled()) {
        status(AfwRuntimeState::active, stable_message);
        return true;
    }
    const auto& timing=state.gpu_timing;
    char gpu[64]{};
    if(timing.retired) std::snprintf(gpu,sizeof(gpu),"GPU %.2f ms (warp %.2f)",timing.total_ms,timing.warp_ms);
    else std::snprintf(gpu,sizeof(gpu),"GPU %s",measure ? "pending" : "unavailable");
    char message[128]{};
    std::snprintf(message,sizeof(message),"Combined warping; %s%s",gpu,corrections);
    // Publish live timings without turning each numerical change into log I/O.
    status(AfwRuntimeState::active,message,0U,stable_message);
    return true;
}

void finish_submission(ID3D12CommandQueue* queue) noexcept {
    std::lock_guard lock{state.mutex};
    if (state.pending_warp == nullptr || state.fence == nullptr) return;
    const auto signal = ++state.signal;
    if (FAILED(queue->Signal(state.fence.Get(), signal))) {
        state.fatal = true;
        status(AfwRuntimeState::faulted, "AFW retirement fence signal failed");
        return;
    }
    state.pending_warp->retired = signal;
    if(state.pending_warp->timing_recorded) state.pending_warp->timing_retired=signal;
    for (auto* reader : state.pending_readers)
        if (reader) reader->retired = (std::max)(reader->retired, signal);
    state.pending_readers = {};
    quality_capture::submitted(signal);
#if XRFB_NATIVE_MOTION_TRACE
    motion_trace::submitted(signal);
#endif
    state.pending_warp->consumed = true;
    state.pending_warp = nullptr;
    state.last_warp_signal = signal;
}

void invalidate_history() noexcept {
    std::lock_guard lock{state.mutex};
    quality_capture::pause();
#if XRFB_NATIVE_MOTION_TRACE
    motion_trace::drain();
#endif
    state.history = false;
    state.previous_native = nullptr;
    state.native_slots = {};
    status(AfwRuntimeState::disabled, "Inactive");
}
bool inputs_available(dlss::FrameTokenIdentity token, std::uint64_t render, std::uint32_t eye,
                      std::uint64_t camera_sequence) noexcept {
    std::lock_guard lock{state.mutex};
    if (!state.fatal) for (const auto& slot : state.slots) {
        const bool matches = token.valid ? slot.input.token.valid &&
            slot.input.token.index == token.index && slot.input.token.pointer == token.pointer
            : slot.input.render_id == render;
        if (matches && slot.input.render_id == render && slot.input.eye == eye &&
            slot.input.camera_sequence == camera_sequence &&
            slot.ready != 0U && !slot.recorded_on && !slot.consumed) return true;
    }
    state.history = false;
    if (!state.fatal) status(AfwRuntimeState::waiting_for_inputs,
        "AFW guides unavailable; holding the last complete AFW pair");
    return false;
}
} // namespace xrfb::afw

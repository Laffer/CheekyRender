#include "hud_layer.hpp"

#include "xrfb/hud_layer_protocol.hpp"

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace xrfb::hud_layer {
namespace {
using Microsoft::WRL::ComPtr;

constexpr UINT maximum_buffers = 16U;

// Raw identities only; never dereferenced. Cleared before the buffers change.
std::array<std::atomic<ID3D12Resource*>, maximum_buffers> buffers{};
// What this frame's command lists copy, in any recording order. The copies run
// in execution order, so the one with tags and pins always lands last.
constexpr unsigned scene_recorded = 1U, world_ui_recorded = 2U;
std::array<std::atomic<unsigned>, maximum_buffers> captured{};
std::atomic<bool> active{};

SRWLOCK scene_lock = SRWLOCK_INIT;  // guards scene against recording threads
ComPtr<ID3D12Resource> scene;
D3D12_RESOURCE_DESC scene_description{};

struct RecordingTarget {
    ID3D12GraphicsCommandList* list{};
    int buffer{-1};
};
thread_local RecordingTarget recording;
struct RecordingConstants {
    ID3D12GraphicsCommandList* list{};
    D3D12_GPU_VIRTUAL_ADDRESS address{};
};
thread_local RecordingConstants constants;
// One log line every few seconds shows whether the HUD is being told apart.
std::atomic<unsigned> world_draws{}, unplaced_draws{}, other_target_draws{};
std::atomic<int> other_target_budget{20000};
std::atomic<float> last_distance{};

constexpr char shader_source[] = R"(
Texture2D<float4> Final : register(t0);
Texture2D<float4> Scene : register(t1);
SamplerState Linear : register(s0);
float4 VertexMain(uint id : SV_VertexID, out float2 uv : TEXCOORD0) : SV_Position {
    uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
// Final = Hud + Scene * (1 - alpha), in display space. Output premultiplied.
float4 PixelMain(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    const float4 final = Final.SampleLevel(Linear, uv, 0);
    const float4 scene = Scene.SampleLevel(Linear, uv, 0);
    float alpha = final.a;
    if (scene.a > 0 && final.a <= scene.a + 0.002) {
        // A gamertag or pin already wrote this alpha. Only count HUD drawn on
        // top of it, which shows as a change in color.
        const float3 difference = abs(final.rgb - scene.rgb);
        alpha *= saturate(max(difference.r, max(difference.g, difference.b)) * 8);
    }
    return float4(saturate(final.rgb - scene.rgb * (1 - alpha)), alpha);
}
)";

struct Producer {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12DescriptorHeap> views, targets;
    ComPtr<ID3D12Fence> fence;
    std::array<ComPtr<ID3D12Resource>, hud_layer_slot_count> textures;
    std::array<ComPtr<ID3D12CommandAllocator>, hud_layer_slot_count> allocators;
    std::array<ComPtr<ID3D12GraphicsCommandList>, hud_layer_slot_count> lists;
    std::array<HANDLE, hud_layer_slot_count + 1U> handles{};
    std::array<std::uint64_t, hud_layer_slot_count> used{};
    std::vector<ComPtr<IUnknown>> retired;  // few: only display mode changes
    HANDLE mapping{};
    HudLayerBlock* block{};
    UINT view_increment{}, target_increment{};
    UINT width{}, height{};
    std::uint64_t generation{}, value{};
    std::uint32_t next{};
    bool failed{};
};
// Process lifetime: the game may still reference recorded resources at exit.
Producer& producer() {
    static auto* const instance = new Producer;
    return *instance;
}

void transition(ID3D12GraphicsCommandList* const list, ID3D12Resource* const resource,
                const D3D12_RESOURCE_STATES before, const D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    list->ResourceBarrier(1U, &barrier);
}

// The HUD mask needs 8 bits of alpha.
bool supported(const D3D12_RESOURCE_DESC& description) noexcept {
    return description.SampleDesc.Count == 1U && description.MipLevels == 1U &&
        description.DepthOrArraySize == 1U &&
        (description.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0 &&
        (description.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
         description.Format == DXGI_FORMAT_B8G8R8A8_UNORM);
}

bool check(const HRESULT result, const char* const operation, const LogSink log) noexcept {
    if (SUCCEEDED(result)) return true;
    producer().failed = true;
    char line[160]{};
    std::snprintf(line, sizeof(line), "HUD layer unavailable: %s hr=0x%08lX", operation,
                  static_cast<unsigned long>(result));
    if (log) log(line);
    return false;
}

bool create_pipeline(Producer& p, const LogSink log) noexcept {
    ComPtr<ID3DBlob> vertex, pixel, errors, serialized;
    if (!check(D3DCompile(shader_source, sizeof(shader_source) - 1U, "hud-layer", nullptr, nullptr,
                          "VertexMain", "vs_5_0", 0, 0, &vertex, &errors), "vertex shader", log) ||
        !check(D3DCompile(shader_source, sizeof(shader_source) - 1U, "hud-layer", nullptr, nullptr,
                          "PixelMain", "ps_5_0", 0, 0, &pixel, &errors), "pixel shader", log)) return false;
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2U, 0U, 0U, 0U};
    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable = {1U, &range};
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    const D3D12_ROOT_SIGNATURE_DESC root{1U, &parameter, 1U, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (!check(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors),
               "root signature", log) ||
        !check(p.device->CreateRootSignature(0U, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                             IID_PPV_ARGS(&p.root)), "root signature", log)) return false;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = p.root.Get();
    pipeline.VS = {vertex->GetBufferPointer(), vertex->GetBufferSize()};
    pipeline.PS = {pixel->GetBufferPointer(), pixel->GetBufferSize()};
    pipeline.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pipeline.SampleMask = UINT_MAX;
    pipeline.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pipeline.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pipeline.RasterizerState.DepthClipEnable = TRUE;
    pipeline.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipeline.NumRenderTargets = 1U;
    pipeline.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pipeline.SampleDesc.Count = 1U;
    if (!check(p.device->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(&p.pipeline)), "pipeline", log))
        return false;
    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, hud_layer_slot_count * 2U,
                                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0U};
    if (!check(p.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&p.views)), "view heap", log)) return false;
    heap = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, hud_layer_slot_count, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0U};
    if (!check(p.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&p.targets)), "target heap", log)) return false;
    p.view_increment = p.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    p.target_increment = p.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return true;
}

bool create_transport(Producer& p, const std::uint32_t swapchain_id, const D3D12_RESOURCE_DESC& source,
                      const LogSink log) noexcept {
    const auto pid = GetCurrentProcessId();
    if (!p.block) {
        p.mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0U, sizeof(HudLayerBlock),
                                       hud_layer_name(L"Control", pid, swapchain_id).c_str());
        p.block = p.mapping ? static_cast<HudLayerBlock*>(
            MapViewOfFile(p.mapping, FILE_MAP_ALL_ACCESS, 0U, 0U, sizeof(HudLayerBlock))) : nullptr;
        if (!p.block) return check(HRESULT_FROM_WIN32(GetLastError()), "shared control block", log);
        std::memset(p.block, 0, sizeof(*p.block));
    }
    std::atomic_ref{p.block->generation}.store(0U, std::memory_order_release);
    for (auto& texture : p.textures) if (texture) p.retired.push_back(std::move(texture));
    for (auto& list : p.lists) if (list) p.retired.push_back(std::move(list));
    for (auto& allocator : p.allocators) if (allocator) p.retired.push_back(std::move(allocator));
    if (p.fence) p.retired.push_back(std::move(p.fence));
    for (auto& handle : p.handles) if (handle) { CloseHandle(handle); handle = nullptr; }
    p.used = {};
    p.value = 0U;

    p.width = static_cast<UINT>((std::min<std::uint64_t>)(source.Width, hud_layer_maximum_width));
    p.height = static_cast<UINT>(static_cast<std::uint64_t>(source.Height) * p.width / source.Width);
    const auto generation = ++p.generation;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    description.Width = p.width;
    description.Height = p.height;
    description.DepthOrArraySize = 1U;
    description.MipLevels = 1U;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1U;
    description.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    for (std::uint32_t slot{}; slot < hud_layer_slot_count; ++slot) {
        if (!check(p.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &description,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&p.textures[slot])), "HUD texture", log) ||
            !check(p.device->CreateSharedHandle(p.textures[slot].Get(), nullptr, GENERIC_ALL,
                hud_layer_name(L"Texture", pid, swapchain_id, generation, slot).c_str(), &p.handles[slot]),
                "HUD texture handle", log) ||
            !check(p.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(&p.allocators[slot])), "command allocator", log) ||
            !check(p.device->CreateCommandList(0U, D3D12_COMMAND_LIST_TYPE_DIRECT, p.allocators[slot].Get(), nullptr,
                IID_PPV_ARGS(&p.lists[slot])), "command list", log)) return false;
        p.lists[slot]->Close();
        auto target = p.targets->GetCPUDescriptorHandleForHeapStart();
        target.ptr += static_cast<SIZE_T>(slot) * p.target_increment;
        p.device->CreateRenderTargetView(p.textures[slot].Get(), nullptr, target);
    }
    if (!check(p.device->CreateFence(0U, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&p.fence)), "fence", log) ||
        !check(p.device->CreateSharedHandle(p.fence.Get(), nullptr, GENERIC_ALL,
            hud_layer_name(L"Fence", pid, swapchain_id, generation).c_str(), &p.handles[hud_layer_slot_count]),
            "fence handle", log)) return false;
    p.block->width = p.width;
    p.block->height = p.height;
    std::atomic_ref{p.block->latest}.store(0U, std::memory_order_relaxed);
    p.block->magic = hud_layer_magic;
    std::atomic_ref{p.block->generation}.store(generation, std::memory_order_release);
    char line[160]{};
    std::snprintf(line, sizeof(line), "HUD layer ready: scene %llux%u, HUD %ux%u",
                  static_cast<unsigned long long>(source.Width), source.Height, p.width, p.height);
    if (log) log(line);
    return true;
}

void extract(Producer& p, ID3D12CommandQueue* const queue, ID3D12Resource* const buffer, const LogSink log) noexcept {
    const auto slot = p.next;
    if (p.fence->GetCompletedValue() < p.used[slot]) return;
    auto* const list = p.lists[slot].Get();
    if (FAILED(p.allocators[slot]->Reset()) || FAILED(list->Reset(p.allocators[slot].Get(), p.pipeline.Get()))) return;
    auto cpu = p.views->GetCPUDescriptorHandleForHeapStart();
    auto gpu = p.views->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(slot) * 2U * p.view_increment;
    gpu.ptr += static_cast<UINT64>(slot) * 2U * p.view_increment;
    p.device->CreateShaderResourceView(buffer, nullptr, cpu);
    cpu.ptr += p.view_increment;
    p.device->CreateShaderResourceView(scene.Get(), nullptr, cpu);
    transition(list, buffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    ID3D12DescriptorHeap* const heaps[]{p.views.Get()};
    list->SetDescriptorHeaps(1U, heaps);
    list->SetGraphicsRootSignature(p.root.Get());
    list->SetGraphicsRootDescriptorTable(0U, gpu);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    auto target = p.targets->GetCPUDescriptorHandleForHeapStart();
    target.ptr += static_cast<SIZE_T>(slot) * p.target_increment;
    list->OMSetRenderTargets(1U, &target, FALSE, nullptr);
    const D3D12_VIEWPORT viewport{0.0F, 0.0F, static_cast<float>(p.width), static_cast<float>(p.height), 0.0F, 1.0F};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(p.width), static_cast<LONG>(p.height)};
    list->RSSetViewports(1U, &viewport);
    list->RSSetScissorRects(1U, &scissor);
    list->DrawInstanced(3U, 1U, 0U, 0U);
    transition(list, buffer, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PRESENT);
    if (!check(list->Close(), "command list close", log)) return;
    ID3D12CommandList* const lists[]{list};
    queue->ExecuteCommandLists(1U, lists);
    const auto value = ++p.value;
    if (!check(queue->Signal(p.fence.Get(), value), "fence signal", log)) return;
    p.used[slot] = value;
    p.next = (slot + 1U) % hud_layer_slot_count;
    std::atomic_ref{p.block->published_tick_ms}.store(GetTickCount64(), std::memory_order_relaxed);
    std::atomic_ref{p.block->latest}.store(value << 8U | slot, std::memory_order_release);
}
}  // namespace

bool observing() noexcept { return active.load(std::memory_order_relaxed); }

void on_render_targets(ID3D12GraphicsCommandList* const list, const UINT count, ID3D12Resource* const target) noexcept {
    recording = {list, -1};
    if (count != 1U || !target) return;
    for (UINT i{}; i < maximum_buffers; ++i)
        if (buffers[i].load(std::memory_order_relaxed) == target) { recording.buffer = static_cast<int>(i); return; }
}

void capture(ID3D12GraphicsCommandList* const list, const unsigned stage) noexcept {
    const auto index = static_cast<std::size_t>(recording.buffer);
    auto* const buffer = buffers[index].load(std::memory_order_acquire);
    if (!buffer) return;
    AcquireSRWLockShared(&scene_lock);
    if (scene && (captured[index].fetch_or(stage, std::memory_order_acq_rel) & stage) == 0U) {
        // The scene texture rests in COMMON, like a swap chain buffer at Present.
        transition(list, scene.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        transition(list, buffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyResource(scene.Get(), buffer);
        transition(list, buffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        transition(list, scene.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    }
    ReleaseSRWLockShared(&scene_lock);
}

bool read_matrix(const void* const source, float (&matrix)[16]) noexcept {
    __try {
        std::memcpy(matrix, source, sizeof(matrix));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The UI's vertex shaders read their placement matrix from root parameter 0.
void on_constants(ID3D12GraphicsCommandList* const list, const UINT parameter,
                  const D3D12_GPU_VIRTUAL_ADDRESS address) noexcept {
    if (parameter == 0U) constants = {list, address};
}

// Fixed HUD elements lie at a constant distance from the UI camera; tags and pins
// are at their real distance. Keep everything drawn before the first fixed one.
void before_draw(ID3D12GraphicsCommandList* const list, const ResolveConstants resolve) noexcept {
    if (recording.list != list || constants.list != list || !constants.address) return;
    const bool known = recording.buffer >= 0;
    if (known && (captured[static_cast<std::size_t>(recording.buffer)].load(std::memory_order_acquire) &
                  world_ui_recorded) != 0U) return;
    // Sample other targets only to explain in the log why nothing was found.
    if (!known && (other_target_budget.load(std::memory_order_relaxed) <= 0 ||
                   other_target_budget.fetch_sub(1, std::memory_order_relaxed) <= 0)) return;
    constexpr float hud_distance = 4.16667F;
    float m[16];
    const auto* const source = resolve(constants.address);
    const bool placed = source && read_matrix(source, m) && m[15] == 1.0F && m[3] == 0.0F && m[7] == 0.0F;
    const bool fixed = placed && std::abs(m[14] - hud_distance) < 0.02F;
    if (!known) {
        if (fixed) other_target_draws.fetch_add(1U, std::memory_order_relaxed);
        return;
    }
    if (placed) last_distance.store(m[14], std::memory_order_relaxed);
    if (fixed) capture(list, world_ui_recorded);
    else (placed ? world_draws : unplaced_draws).fetch_add(1U, std::memory_order_relaxed);
}

// The scene itself, in case the fixed HUD is not found this frame.
void after_draw(ID3D12GraphicsCommandList* const list, const UINT vertices, const UINT instances) noexcept {
    if (vertices != 3U || instances != 1U || recording.list != list || recording.buffer < 0) return;
    capture(list, scene_recorded);
}

ID3D12Resource* present(ID3D12CommandQueue* const queue, const UINT buffer_index, ID3D12Resource* const buffer,
                        const bool requested, const std::uint32_t swapchain_id, const LogSink log) noexcept {
    if (buffer_index >= maximum_buffers) return nullptr;
    const auto stage = captured[buffer_index].load(std::memory_order_acquire);
    const bool fresh = (stage & scene_recorded) != 0U;
    auto& p = producer();
    if (!requested || p.failed) {
        active.store(false, std::memory_order_relaxed);
        return nullptr;
    }
    try {
        const auto description = buffer->GetDesc();
        if (!supported(description)) {
            static bool reported{};
            if (!reported && log) {
                reported = true;
                char line[160]{};
                std::snprintf(line, sizeof(line), "HUD layer unavailable: swap chain format=%u flags=0x%X",
                              static_cast<unsigned>(description.Format), static_cast<unsigned>(description.Flags));
                log(line);
            }
            active.store(false, std::memory_order_relaxed);
            return nullptr;
        }
        if (!p.device) {
            if (!check(queue->GetDevice(IID_PPV_ARGS(&p.device)), "device", log) || !create_pipeline(p, log))
                return nullptr;
        }
        if (!scene || scene_description.Width != description.Width || scene_description.Height != description.Height ||
            scene_description.Format != description.Format) {
            auto copy = description;
            copy.Flags = D3D12_RESOURCE_FLAG_NONE;
            copy.Alignment = 0U;
            copy.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            ComPtr<ID3D12Resource> texture;
            if (!check(p.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &copy,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture)), "scene texture", log)) return nullptr;
            forget_buffers();
            AcquireSRWLockExclusive(&scene_lock);
            if (scene) p.retired.push_back(std::move(scene));
            scene = std::move(texture);
            scene_description = description;
            ReleaseSRWLockExclusive(&scene_lock);
            if (!create_transport(p, swapchain_id, description, log)) return nullptr;
            buffers[buffer_index].store(buffer, std::memory_order_release);
            active.store(true, std::memory_order_relaxed);
            return nullptr;  // This frame's copy, if any, went to the old texture.
        }
        buffers[buffer_index].store(buffer, std::memory_order_release);
        active.store(true, std::memory_order_relaxed);
        if (!fresh) {
            static unsigned missing{};
            if (++missing % 600U == 0U && log) log("HUD layer: scene composite not seen for 600 frames in total");
            return nullptr;
        }
        static unsigned frames{}, separated{};
        separated += (stage & world_ui_recorded) != 0U;
        if (++frames == 600U) {
            char line[260]{};
            std::snprintf(line, sizeof(line),
                "HUD layer: fixed HUD found in %u of %u frames; before it: %u tag/pin draws, %u without placement, "
                "last distance %.3f; fixed HUD draws into an unknown target: %u",
                separated, frames, world_draws.exchange(0U), unplaced_draws.exchange(0U), last_distance.load(),
                other_target_draws.exchange(0U));
            if (log) log(line);
            frames = separated = 0U;
            other_target_budget.store(20000, std::memory_order_relaxed);
        }
        extract(p, queue, buffer, log);
        return scene.Get();
    } catch (...) {
        p.failed = true;
        active.store(false, std::memory_order_relaxed);
        return nullptr;
    }
}

void finish_frame(const UINT buffer_index) noexcept {
    if (buffer_index < maximum_buffers) captured[buffer_index].store(0U, std::memory_order_release);
}

void forget_buffers() noexcept {
    for (auto& buffer : buffers) buffer.store(nullptr, std::memory_order_release);
    for (auto& stage : captured) stage.store(0U, std::memory_order_release);
}
}  // namespace xrfb::hud_layer

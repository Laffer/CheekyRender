#pragma once

#include <d3d12.h>
#include <dxgi.h>
#include <cstddef>
#include <cstdint>

// Binary layout adapter for the public PDAFWPlugin interface:
// https://github.com/ClarkCheekyKent/UEVR-ACR-AFW/blob/main/dependencies/pd-afwmod/include/PDAFWPlugin.h
// No warping implementation or shaders are included. Matrices are 64-byte,
// column-vector/column-major values matching the runtime's default glm::mat4.
namespace xrfb::afw::abi {
struct Matrix { float values[16]{}; };
struct Device {
    void* d3d11_device{};
    void* d3d11_context{};
    ID3D12Device* d3d12_device{};
    ID3D12CommandQueue* queue{};
    IDXGIAdapter* adapter{};
};
struct Init { int width{}, height{}; DXGI_FORMAT eye_format{}, backbuffer_format{}; };
struct Vertex {
    ID3D12Resource* resource{};
    D3D12_VERTEX_BUFFER_VIEW view{};
    D3D12_RESOURCE_STATES state{};
};
struct Texture {
    int type{};
    ID3D12Resource* resource{};
    int srv{-1}, uav{-1};
    D3D12_GPU_DESCRIPTOR_HANDLE shader_view{}, unordered_view{};
    D3D12_CPU_DESCRIPTOR_HANDLE target_view{};
    D3D12_RESOURCE_STATES state{D3D12_RESOURCE_STATE_COMMON};
};
struct Framebuffer { Texture color{}, depth{}, motion{}; };
struct Eyes { Framebuffer eye[2]{}; };
struct Camera {
    Matrix dest_world_to_view{}, dest_view_to_world{}, dest_view_to_clip{}, dest_clip_to_view{};
    Matrix src_world_to_view{}, src_view_to_world{}, src_view_to_clip{}, src_clip_to_view{};
    Matrix ui_world_to_view{}, ui_view_to_world{}, ui_view_to_clip{}, ui_clip_to_view{};
};
struct Evaluate {
    void* commands{};
    Framebuffer* input{};
    Framebuffer* output{};
    Texture* ui{};
    float ui_scale[2]{1.0F, 1.0F};
    float ui_position[3]{0.0F, 0.0F, -1.0F};
    float motion_scale[2]{};
    int mode{3}; // CombinedWarping
    int eye{};
    Camera* camera{};
    bool clear{};
    float ignore_motion_threshold{2.5F};
    bool hudless{true};
    int motion_type{1}; // FromOtherEye
    bool debug{}, foveated{};
    RECT foveated_region{};
    Texture* unreal_velocity{};
    bool use_uint64{};
    int shading_rate{9}; // 1x1
    float reserved[12]{};
};
// Vtable prefix, in the runtime's exact slot order. No virtual destructor.
struct Renderer {
    virtual ID3D12GraphicsCommandList* BeginCommandList(int) = 0;
    virtual void EndCommandList(int) = 0;
    virtual void WaitIdle(int) = 0;
    virtual ID3D12Device* GetDevice() = 0;
    virtual ID3D12CommandQueue* GetCommandQueue() = 0;
    virtual ID3D12DescriptorHeap* GetViewHeap() = 0;
    virtual D3D12_CPU_DESCRIPTOR_HANDLE GetRTV(ID3D12Resource*) = 0;
    virtual D3D12_CPU_DESCRIPTOR_HANDLE GetDSV(ID3D12Resource*) = 0;
    virtual int CreateSRV(ID3D12Resource*, int) = 0;
    virtual int CreateUAV(ID3D12Resource*, int) = 0;
    virtual int CreateCBV(ID3D12Resource*, int) = 0;
    virtual D3D12_CPU_DESCRIPTOR_HANDLE GetCPUDescriptorHandle(int) = 0;
    virtual D3D12_GPU_DESCRIPTOR_HANDLE GetGPUDescriptorHandle(int) = 0;
    virtual D3D12_GPU_DESCRIPTOR_HANDLE GetSamplerHandle(int) = 0;
    virtual void SetupTextureDesc(Texture&) = 0;
    virtual bool CreateVertexBuffer(ID3D12GraphicsCommandList*, Vertex&, std::uint32_t, std::uint32_t, float*) = 0;
    virtual bool CreateTexture(int, int, DXGI_FORMAT, D3D12_RESOURCE_STATES, Texture&, bool) = 0;
    virtual bool CreateFrameBuffer(int, int, Framebuffer&, D3D12_RESOURCE_STATES, bool) = 0;
    virtual void Clear(ID3D12GraphicsCommandList*, Texture&, const float[4]) = 0;
    virtual void Blit(ID3D12GraphicsCommandList*, Texture&, Texture&, D3D12_VIEWPORT, int, bool) = 0;
    virtual void Copy(ID3D12GraphicsCommandList*, Texture&, Texture&, D3D12_BOX, UINT, UINT) = 0;
};
using InitDevice = Renderer* (__stdcall *)(Device);
using InitFrameWarp = Eyes (__stdcall *)(Init);
using EvaluateFrameWarp = void (__stdcall *)(Evaluate&);
static_assert(sizeof(Matrix) == 64);
static_assert(sizeof(Device) == 40);
static_assert(sizeof(Texture) == 56);
static_assert(sizeof(Framebuffer) == 168);
static_assert(sizeof(Camera) == 768);
static_assert(sizeof(Evaluate) == 184);
static_assert(offsetof(Evaluate, camera) == 72);
static_assert(offsetof(Evaluate, reserved) == 136);
} // namespace xrfb::afw::abi

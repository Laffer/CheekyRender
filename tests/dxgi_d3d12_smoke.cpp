#include "xrfb/control_protocol.hpp"
#include "xrfb/shared_control_region.hpp"

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

namespace {

using Microsoft::WRL::ComPtr;

struct EventStateGuard {
    HANDLE event{};
    bool originally_signaled{};

    ~EventStateGuard() {
        if (event == nullptr) {
            return;
        }
        if (originally_signaled) {
            SetEvent(event);
        } else {
            ResetEvent(event);
        }
        CloseHandle(event);
    }
};

[[nodiscard]] std::filesystem::path executable_directory() {
    std::array<wchar_t, 32768> path{};
    const auto length = GetModuleFileNameW(
        nullptr,
        path.data(),
        static_cast<DWORD>(path.size())
    );
    if (length == 0U || length >= path.size()) {
        throw std::runtime_error("GetModuleFileNameW failed");
    }
    return std::filesystem::path{
        std::wstring_view{path.data(), length}
    }.parent_path();
}

[[nodiscard]] bool contains(
    const std::string& text,
    const std::string& expected
) {
    return text.find(expected) != std::string::npos;
}

[[nodiscard]] bool wait_for_queue(
    ID3D12Device* const device,
    ID3D12CommandQueue* const queue
) {
    ComPtr<ID3D12Fence> fence;
    auto result = device->CreateFence(
        0,
        D3D12_FENCE_FLAG_NONE,
        IID_PPV_ARGS(&fence)
    );
    if (FAILED(result)) {
        return false;
    }

    constexpr UINT64 value = 1;
    result = queue->Signal(fence.Get(), value);
    if (FAILED(result)) {
        return false;
    }

    const auto event_handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (event_handle == nullptr) {
        return false;
    }
    result = fence->SetEventOnCompletion(value, event_handle);
    const auto wait = SUCCEEDED(result)
        ? WaitForSingleObject(event_handle, 5000U)
        : WAIT_FAILED;
    CloseHandle(event_handle);
    return wait == WAIT_OBJECT_0;
}

[[nodiscard]] bool run_shared_frame_consumer() {
    const auto executable = executable_directory() /
        L"xrfb-shared-frame-consumer.exe";
    std::wstring command_line = L"\"";
    command_line += executable.wstring();
    command_line += L"\" --producer-pid ";
    command_line += std::to_wstring(GetCurrentProcessId());
    command_line += L" --swapchain 1";

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    const auto created = CreateProcessW(
        executable.c_str(),
        command_line.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW,
        nullptr,
        executable_directory().c_str(),
        &startup,
        &process
    );
    if (created == FALSE) {
        return false;
    }

    const auto wait = WaitForSingleObject(process.hProcess, 15000U);
    DWORD exit_code{1U};
    if (wait == WAIT_OBJECT_0) {
        GetExitCodeProcess(process.hProcess, &exit_code);
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return wait == WAIT_OBJECT_0 && exit_code == 0U;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    const auto log = executable_directory() /
        "cheekyrender-dxgi.log";
    DeleteFileW(log.c_str());

    std::wstring control_mapping_name =
        L"Local\\CheekyRender.D3D12Smoke.";
    control_mapping_name += std::to_wstring(GetCurrentProcessId());
    if (SetEnvironmentVariableW(
            L"XRFB_CONTROL_MAPPING",
            control_mapping_name.c_str()
        ) == FALSE) {
        return 42;
    }
    xrfb::SharedControlRegion control_region{control_mapping_name};
    const auto host_active_event = CreateEventW(
        nullptr,
        TRUE,
        TRUE,
        xrfb::default_host_active_event_name
    );
    if (host_active_event == nullptr) {
        return 46;
    }
    EventStateGuard host_event_state{
        host_active_event,
        WaitForSingleObject(host_active_event, 0U) == WAIT_OBJECT_0,
    };
    // CreateEvent returns an existing named event without applying the
    // requested initial state. Keep the smoke test deterministic when a
    // launcher or a previous test process still owns the event.
    if (SetEvent(host_active_event) == FALSE) {
        return 47;
    }

    const wchar_t class_name[] = L"CheekyRenderD3D12SmokeWindow";
    WNDCLASSW window_class{};
    window_class.lpfnWndProc = DefWindowProcW;
    window_class.hInstance = instance;
    window_class.lpszClassName = class_name;
    if (RegisterClassW(&window_class) == 0U) {
        return 20;
    }

    const auto window = CreateWindowExW(
        0,
        class_name,
        L"CheekyRender D3D12 smoke test",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        320,
        240,
        nullptr,
        nullptr,
        instance,
        nullptr
    );
    if (window == nullptr) {
        return 21;
    }

    ComPtr<ID3D12Device> device;
    auto result = D3D12CreateDevice(
        nullptr,
        D3D_FEATURE_LEVEL_11_0,
        IID_PPV_ARGS(&device)
    );
    if (FAILED(result)) {
        DestroyWindow(window);
        return 22;
    }

    D3D12_COMMAND_QUEUE_DESC queue_description{};
    queue_description.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queue_description.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    queue_description.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;

    ComPtr<ID3D12CommandQueue> queue;
    result = device->CreateCommandQueue(
        &queue_description,
        IID_PPV_ARGS(&queue)
    );
    if (FAILED(result)) {
        DestroyWindow(window);
        return 23;
    }

    D3D12_HEAP_PROPERTIES upload_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    upload_heap.CreationNodeMask = 1U;
    upload_heap.VisibleNodeMask = 1U;
    D3D12_RESOURCE_DESC upload_description{};
    upload_description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    upload_description.Width = 64U * 1024U;
    upload_description.Height = 1U;
    upload_description.DepthOrArraySize = 1U;
    upload_description.MipLevels = 1U;
    upload_description.SampleDesc.Count = 1U;
    upload_description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ComPtr<ID3D12Resource> upload;
    result = device->CreateCommittedResource(
        &upload_heap,
        D3D12_HEAP_FLAG_NONE,
        &upload_description,
        D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr,
        IID_PPV_ARGS(&upload)
    );
    if (FAILED(result)) {
        DestroyWindow(window);
        return 35;
    }
    void* upload_cpu{};
    result = upload->Map(0U, nullptr, &upload_cpu);
    if (FAILED(result) || upload_cpu == nullptr) {
        DestroyWindow(window);
        return 39;
    }
    std::memset(upload_cpu, 0, 256U);
    constexpr std::array<float, 16> projection{
        1.299038F, 0.0F, 0.0F, 0.0F,
        0.0F, 1.732051F, 0.0F, 0.0F,
        0.0F, 0.0F, 1.0001F, 1.0F,
        0.0F, 0.0F, -0.10001F, 0.0F,
    };
    std::memcpy(
        static_cast<std::byte*>(upload_cpu) + 64U,
        projection.data(),
        sizeof(projection)
    );

    ComPtr<ID3D12Device8> device8;
    result = device.As(&device8);
    if (FAILED(result)) {
        DestroyWindow(window);
        return 36;
    }
    D3D12_HEAP_DESC placed_heap_description{};
    placed_heap_description.SizeInBytes = 1024U * 1024U;
    placed_heap_description.Properties = upload_heap;
    placed_heap_description.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    placed_heap_description.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    ComPtr<ID3D12Heap> placed_heap;
    result = device->CreateHeap(
        &placed_heap_description,
        IID_PPV_ARGS(&placed_heap)
    );
    if (FAILED(result)) {
        DestroyWindow(window);
        return 37;
    }
    D3D12_RESOURCE_DESC1 placed_description{};
    placed_description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    placed_description.Width = 1024U * 1024U;
    placed_description.Height = 1U;
    placed_description.DepthOrArraySize = 1U;
    placed_description.MipLevels = 1U;
    placed_description.SampleDesc.Count = 1U;
    placed_description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> placed_upload;
    result = device8->CreatePlacedResource1(
        placed_heap.Get(),
        0U,
        &placed_description,
        D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr,
        IID_PPV_ARGS(&placed_upload)
    );
    if (FAILED(result)) {
        DestroyWindow(window);
        return 38;
    }

    ComPtr<IDXGIFactory2> factory;
    result = CreateDXGIFactory2(
        0,
        IID_PPV_ARGS(&factory)
    );
    if (FAILED(result)) {
        DestroyWindow(window);
        return 24;
    }

    DXGI_SWAP_CHAIN_DESC1 swapchain_description{};
    swapchain_description.Width = 320;
    swapchain_description.Height = 240;
    swapchain_description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swapchain_description.SampleDesc.Count = 1;
    swapchain_description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapchain_description.BufferCount = 2;
    swapchain_description.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    ComPtr<IDXGISwapChain1> swapchain1;
    result = factory->CreateSwapChainForHwnd(
        queue.Get(),
        window,
        &swapchain_description,
        nullptr,
        nullptr,
        &swapchain1
    );
    if (FAILED(result)) {
        DestroyWindow(window);
        return 25;
    }

    ComPtr<IDXGISwapChain3> swapchain;
    result = swapchain1.As(&swapchain);
    if (FAILED(result)) {
        DestroyWindow(window);
        return 26;
    }

    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_description{};
    rtv_heap_description.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_heap_description.NumDescriptors = 1;

    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    result = device->CreateDescriptorHeap(
        &rtv_heap_description,
        IID_PPV_ARGS(&rtv_heap)
    );
    if (FAILED(result)) {
        DestroyWindow(window);
        return 27;
    }

    ComPtr<ID3D12Resource> backbuffer;
    result = swapchain->GetBuffer(
        swapchain->GetCurrentBackBufferIndex(),
        IID_PPV_ARGS(&backbuffer)
    );
    if (FAILED(result)) {
        DestroyWindow(window);
        return 28;
    }
    const auto rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(backbuffer.Get(), nullptr, rtv);

    ComPtr<ID3D12CommandAllocator> allocator;
    result = device->CreateCommandAllocator(
        D3D12_COMMAND_LIST_TYPE_DIRECT,
        IID_PPV_ARGS(&allocator)
    );
    if (FAILED(result)) {
        DestroyWindow(window);
        return 29;
    }

    D3D12_ROOT_PARAMETER root_parameter{};
    root_parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    root_parameter.Descriptor.ShaderRegister = 0U;
    root_parameter.Descriptor.RegisterSpace = 0U;
    root_parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC root_signature_description{};
    root_signature_description.NumParameters = 1U;
    root_signature_description.pParameters = &root_parameter;
    root_signature_description.Flags =
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ComPtr<ID3DBlob> serialized_root_signature;
    ComPtr<ID3DBlob> root_signature_error;
    result = D3D12SerializeRootSignature(
        &root_signature_description,
        D3D_ROOT_SIGNATURE_VERSION_1,
        &serialized_root_signature,
        &root_signature_error
    );
    if (FAILED(result)) {
        DestroyWindow(window);
        return 40;
    }
    ComPtr<ID3D12RootSignature> root_signature;
    result = device->CreateRootSignature(
        0U,
        serialized_root_signature->GetBufferPointer(),
        serialized_root_signature->GetBufferSize(),
        IID_PPV_ARGS(&root_signature)
    );
    if (FAILED(result)) {
        DestroyWindow(window);
        return 41;
    }

    ComPtr<ID3D12GraphicsCommandList> command_list;
    result = device->CreateCommandList(
        0,
        D3D12_COMMAND_LIST_TYPE_DIRECT,
        allocator.Get(),
        nullptr,
        IID_PPV_ARGS(&command_list)
    );
    if (FAILED(result)) {
        DestroyWindow(window);
        return 30;
    }
    command_list->SetGraphicsRootSignature(root_signature.Get());
    command_list->SetGraphicsRootConstantBufferView(
        0U,
        upload->GetGPUVirtualAddress()
    );

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = backbuffer.Get();
    barrier.Transition.Subresource =
        D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    command_list->ResourceBarrier(1, &barrier);

    constexpr float clear_color[] = {0.125F, 0.375F, 0.75F, 1.0F};
    command_list->ClearRenderTargetView(
        rtv,
        clear_color,
        0,
        nullptr
    );

    std::swap(
        barrier.Transition.StateBefore,
        barrier.Transition.StateAfter
    );
    command_list->ResourceBarrier(1, &barrier);
    result = command_list->Close();
    if (FAILED(result)) {
        DestroyWindow(window);
        return 31;
    }

    // Tracking deliberately becomes live only after command recording. This
    // models FH6 reusing a command list that was recorded before the OpenXR
    // host started.
    {
        xrfb::ControlWriteGuard write{control_region.control()};
        auto& control = control_region.control();
        control.runtime_state = static_cast<std::uint32_t>(
            xrfb::RuntimeState::rendering
        );
        control.host_heartbeat = 1U;
        control.world_scale = 1.0F;
        control.pose_orientation_xyzw[3] = 1.0F;
        control.pose_position_xyz[0] = 0.05F;
    }

    ID3D12CommandList* lists[] = {command_list.Get()};
    queue->ExecuteCommandLists(1, lists);
    result = swapchain->Present(0, 0);
    if (FAILED(result) || !wait_for_queue(device.Get(), queue.Get())) {
        DestroyWindow(window);
        return 32;
    }
    result = allocator->Reset();
    if (FAILED(result)) {
        DestroyWindow(window);
        return 43;
    }
    result = command_list->Reset(allocator.Get(), nullptr);
    if (FAILED(result)) {
        DestroyWindow(window);
        return 44;
    }
    command_list->SetGraphicsRootSignature(root_signature.Get());
    command_list->SetGraphicsRootConstantBufferView(
        0U,
        upload->GetGPUVirtualAddress()
    );
    result = command_list->Close();
    if (FAILED(result)) {
        DestroyWindow(window);
        return 45;
    }
    if (!run_shared_frame_consumer()) {
        DestroyWindow(window);
        return 33;
    }

    backbuffer.Reset();
    swapchain.Reset();
    swapchain1.Reset();
    factory.Reset();
    queue.Reset();
    device.Reset();
    DestroyWindow(window);
    UnregisterClassW(class_name, instance);
    std::ifstream input{log, std::ios::binary};
    const std::string contents{
        std::istreambuf_iterator<char>{input},
        std::istreambuf_iterator<char>{},
    };
    if (!contains(contents, "CreateSwapChainForHwnd") ||
        !contains(contents, "d3d12 create-device IAT probe installed") ||
        !contains(contents, "d3d12 submission probe installed") ||
        !contains(contents, "d3d12 submission #1") ||
        !contains(contents, "d3d12 resource probe installed") ||
        !contains(contents, "d3d12 modern resource probe installed") ||
        !contains(contents, "d3d12 command-list root-cbv probe installed") ||
        !contains(contents, "d3d12 root-cbv projection") ||
        !contains(contents, "d3d12 upload resource kind=committed") ||
        !contains(contents, "d3d12 upload resource kind=placed1") ||
        !contains(contents, "camera control mapping connected") ||
        !contains(contents, "camera shadow buffer ready") ||
        !contains(contents, "camera CBV registered") ||
        !contains(contents, "camera bindings refreshed") ||
        !contains(contents, "camera bindings cleared") ||
        !contains(contents, "d3d12 capture ok") ||
        !contains(contents, "Present #1") ||
        !contains(contents, "shared transport ready") ||
        !contains(contents, "shared capture frame=1")) {
        std::cerr << contents;
        return 34;
    }

    std::cout << contents;
    return 0;
}

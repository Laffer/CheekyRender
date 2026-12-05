#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

namespace {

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

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    const auto log = executable_directory() /
        "cheekyrender-dxgi.log";
    DeleteFileW(log.c_str());

    const wchar_t class_name[] = L"CheekyRenderDxgiSmokeWindow";
    WNDCLASSW window_class{};
    window_class.lpfnWndProc = DefWindowProcW;
    window_class.hInstance = instance;
    window_class.lpszClassName = class_name;
    if (RegisterClassW(&window_class) == 0U) {
        return 10;
    }

    const auto window = CreateWindowExW(
        0,
        class_name,
        L"CheekyRender DXGI smoke test",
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
        return 11;
    }

    ID3D11Device* device{};
    ID3D11DeviceContext* context{};
    D3D_FEATURE_LEVEL acquired_level{};
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    auto result = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        0,
        levels,
        static_cast<UINT>(std::size(levels)),
        D3D11_SDK_VERSION,
        &device,
        &acquired_level,
        &context
    );
    if (FAILED(result)) {
        DestroyWindow(window);
        return 12;
    }

    IDXGIFactory2* factory{};
    result = CreateDXGIFactory2(
        0,
        __uuidof(IDXGIFactory2),
        reinterpret_cast<void**>(&factory)
    );
    if (FAILED(result)) {
        context->Release();
        device->Release();
        DestroyWindow(window);
        return 13;
    }

    DXGI_SWAP_CHAIN_DESC1 description{};
    description.Width = 320;
    description.Height = 240;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.BufferCount = 2;
    description.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    IDXGISwapChain1* swapchain{};
    result = factory->CreateSwapChainForHwnd(
        device,
        window,
        &description,
        nullptr,
        nullptr,
        &swapchain
    );
    if (SUCCEEDED(result)) {
        result = swapchain->Present(0, DXGI_PRESENT_TEST);
        swapchain->Release();
    }

    factory->Release();
    context->Release();
    device->Release();
    DestroyWindow(window);
    UnregisterClassW(class_name, instance);

    if (FAILED(result)) {
        return 14;
    }

    std::ifstream input{log, std::ios::binary};
    const std::string contents{
        std::istreambuf_iterator<char>{input},
        std::istreambuf_iterator<char>{},
    };
    if (!contains(contents, "CreateDXGIFactory2") ||
        !contains(contents, "CreateSwapChainForHwnd") ||
        !contains(contents, "Present #1")) {
        std::cerr << contents;
        return 15;
    }

    std::cout << contents;
    return 0;
}

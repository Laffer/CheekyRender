#pragma once

#include "xrfb/control_protocol.hpp"
#include <Windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace xrfb::openxr_host {

inline std::wstring profile_instruction_text(const ControlBlockV1& control) {
    const auto profile = static_cast<Fh6ProfileDiscoveryState>(control.fh6_profile_discovery_state);
    switch (profile) {
    case Fh6ProfileDiscoveryState::scanning_registry:
        return L"FH6 camera initialization...\nLoad into free roam while camera checks continue.\nThis can take a few minutes. Please wait.";
    case Fh6ProfileDiscoveryState::select_driver:
        return L"FH6 camera setup\nSelect Driver (cockpit) camera in free roam.\nStay unpaused while the camera is checked.";
    case Fh6ProfileDiscoveryState::select_far_chase:
        return L"FH6 camera setup\nSelect Far Chase (furthest behind the car).\nStay unpaused and drive briefly. Checking camera...";
    case Fh6ProfileDiscoveryState::validate_pause_cycles:
        return L"FH6 camera setup\nPause, then return to driving. Repeat five times.\nCompleted: " +
            std::to_wstring(std::min(control.fh6_profile_discovery_progress, 5U)) +
            L" / 5 - wait a moment between each change.";
    case Fh6ProfileDiscoveryState::restart_required:
        return L"Camera setup complete\nProfile saved. Close and restart FH6 to enable VR.";
    case Fh6ProfileDiscoveryState::faulted:
        return L"Camera setup could not complete\nError " +
            std::to_wstring(control.fh6_profile_discovery_error) +
            L". Open CheekyRender on your desktop.\nUse Open logs and send the FH6 log for help.";
    default:
        break;
    }
    // Do not show history warnings before the camera profile has been accepted,
    // including the initial unavailable/waiting state before setup starts.
    if (profile != Fh6ProfileDiscoveryState::compiled_profile &&
        profile != Fh6ProfileDiscoveryState::generated_profile) return {};
    // Setup instructions remain visible when optional warnings are muted.
    if (control.abi_minor < 64U ||
        (control.runtime_setting_flags & static_cast<std::uint32_t>(
            RuntimeSettingFlags::disable_warnings)) != 0U) return {};
    const auto now = GetTickCount64();
    if (!control.fh6_history_status_tick_ms || now < control.fh6_history_status_tick_ms ||
        now - control.fh6_history_status_tick_ms > 10000ULL) return {};
    const auto missing = control.fh6_history_missing_groups;
    constexpr auto warning_hint =
        L"\nYou can disable this warning with checkbox\n\"Disable Warnings\".";
    if ((missing & static_cast<std::uint32_t>(Fh6HistoryMissingFlags::restart_required)) != 0U)
        return std::wstring(L"History addresses saved.\nRestart FH6 to enable the newly discovered history groups.") + warning_hint;
    std::wstring modes;
    if ((missing & static_cast<std::uint32_t>(Fh6HistoryMissingFlags::view)) != 0U)
        modes = L"V2/V3/AFW";
    else if ((missing & (static_cast<std::uint32_t>(Fh6HistoryMissingFlags::object) |
                         static_cast<std::uint32_t>(Fh6HistoryMissingFlags::packed_motion))) != 0U)
        modes = L"AFW";
    if (modes.empty()) return {};
    return L"Unable to find addresses for " + modes +
        L".\nUse Open Logs in CheekyRender for details." + warning_hint;
}

// A separate, opaque OpenXR quad. Rasterize/upload only when instructions
// change; normal frames reuse the last released image without GPU work.
class ProfileInstructionOverlay {
    template<typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;
    static constexpr UINT width = 1024, height = 256;
    XrSwapchain swapchain_{XR_NULL_HANDLE};
    std::vector<XrSwapchainImageD3D12KHR> images_;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12CommandAllocator> allocator_;
    ComPtr<ID3D12GraphicsCommandList> commands_;
    ComPtr<ID3D12Resource> upload_;
    ComPtr<ID3D12Fence> fence_;
    UINT64 fence_value_{};
    HANDLE event_{};
    DXGI_FORMAT format_{};
    std::wstring text_;
    XrCompositionLayerQuad layer_{XR_TYPE_COMPOSITION_LAYER_QUAD};

    static void hr(HRESULT value) {
        if (FAILED(value)) throw std::runtime_error("instruction overlay graphics operation failed");
    }
    static void xr(XrResult value) {
        if (XR_FAILED(value)) throw std::runtime_error("instruction overlay OpenXR operation failed");
    }
    void cleanup() noexcept {
        if (event_) { CloseHandle(event_); event_ = nullptr; }
        if (swapchain_ != XR_NULL_HANDLE) {
            xrDestroySwapchain(swapchain_);
            swapchain_ = XR_NULL_HANDLE;
        }
    }

    static std::vector<unsigned char> rasterize(const std::wstring& text) {
        struct Canvas {
            HDC dc{CreateCompatibleDC(nullptr)};
            HBITMAP bitmap{};
            HFONT font{};
            HGDIOBJ old_bitmap{}, old_font{};
            ~Canvas() {
                if (old_font) SelectObject(dc, old_font);
                if (old_bitmap) SelectObject(dc, old_bitmap);
                if (font) DeleteObject(font);
                if (bitmap) DeleteObject(bitmap);
                if (dc) DeleteDC(dc);
            }
        } canvas;
        if (!canvas.dc) throw std::runtime_error("instruction overlay canvas unavailable");
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = width;
        info.bmiHeader.biHeight = -static_cast<LONG>(height);
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* pixels{};
        canvas.bitmap = CreateDIBSection(canvas.dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        if (!canvas.bitmap) throw std::runtime_error("instruction overlay bitmap unavailable");
        canvas.old_bitmap = SelectObject(canvas.dc, canvas.bitmap);
        canvas.font = CreateFontW(-34, 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        if (!canvas.font) throw std::runtime_error("instruction overlay font unavailable");
        canvas.old_font = SelectObject(canvas.dc, canvas.font);
        RECT background{0, 0, width, height};
        SetDCBrushColor(canvas.dc, RGB(20, 20, 20));
        FillRect(canvas.dc, &background, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        SetBkMode(canvas.dc, TRANSPARENT);
        SetTextColor(canvas.dc, RGB(245, 245, 245));
        RECT bounds{30, 40, width - 30, height - 20};
        if (!DrawTextW(canvas.dc, text.c_str(), static_cast<int>(text.size()), &bounds,
            DT_CENTER | DT_WORDBREAK | DT_NOPREFIX))
            throw std::runtime_error("instruction overlay text rendering failed");
        GdiFlush();
        const auto* bytes = static_cast<unsigned char*>(pixels);
        std::vector<unsigned char> result(bytes, bytes + width * height * 4U);
        // Grayscale colors make BGRA/RGBA interchangeable; use opaque alpha.
        for (std::size_t i = 3; i < result.size(); i += 4) result[i] = 255;
        return result;
    }

public:
    ProfileInstructionOverlay(XrSession session, ID3D12Device* device,
        ID3D12CommandQueue* queue) : device_(device), queue_(queue) {
        try {
            uint32_t count{};
            xr(xrEnumerateSwapchainFormats(session, 0, &count, nullptr));
            std::vector<int64_t> formats(count);
            xr(xrEnumerateSwapchainFormats(session, count, &count, formats.data()));
            for (auto candidate : {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
                DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM,
                DXGI_FORMAT_B8G8R8A8_UNORM}) {
                if (std::find(formats.begin(), formats.end(), candidate) != formats.end()) {
                    format_ = candidate;
                    break;
                }
            }
            if (!format_) throw std::runtime_error("instruction overlay format unavailable");
            XrSwapchainCreateInfo create{XR_TYPE_SWAPCHAIN_CREATE_INFO};
            create.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
            create.format = format_;
            create.sampleCount = 1; create.width = width; create.height = height;
            create.faceCount = 1; create.arraySize = 1; create.mipCount = 1;
            xr(xrCreateSwapchain(session, &create, &swapchain_));
            xr(xrEnumerateSwapchainImages(swapchain_, 0, &count, nullptr));
            images_.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
            xr(xrEnumerateSwapchainImages(swapchain_, count, &count,
                reinterpret_cast<XrSwapchainImageBaseHeader*>(images_.data())));
            hr(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator_)));
            hr(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                allocator_.Get(), nullptr, IID_PPV_ARGS(&commands_)));
            hr(commands_->Close());
            hr(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)));
            event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!event_) throw std::runtime_error("instruction overlay fence event unavailable");
            D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = width * height * 4U; desc.Height = 1;
            desc.DepthOrArraySize = 1; desc.MipLevels = 1;
            desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            hr(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload_)));
        } catch (...) { cleanup(); throw; }
    }
    ~ProfileInstructionOverlay() { cleanup(); }
    ProfileInstructionOverlay(const ProfileInstructionOverlay&) = delete;
    ProfileInstructionOverlay& operator=(const ProfileInstructionOverlay&) = delete;

    const XrCompositionLayerBaseHeader* layer(const std::wstring& text, XrSpace view_space) {
        if (text != text_) {
            const auto pixels = rasterize(text);
            void* mapped{};
            D3D12_RANGE no_read{0, 0};
            hr(upload_->Map(0, &no_read, &mapped));
            std::memcpy(mapped, pixels.data(), pixels.size());
            upload_->Unmap(0, nullptr);
            uint32_t index{};
            XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            xr(xrAcquireSwapchainImage(swapchain_, &acquire, &index));
            XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            wait.timeout = XR_INFINITE_DURATION;
            xr(xrWaitSwapchainImage(swapchain_, &wait));
            hr(allocator_->Reset()); hr(commands_->Reset(allocator_.Get(), nullptr));
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = images_[index].texture;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            // OpenXR color images enter and leave application ownership in
            // RENDER_TARGET state (XR_KHR_D3D12_enable).
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            commands_->ResourceBarrier(1, &barrier);
            D3D12_TEXTURE_COPY_LOCATION source{}, target{};
            source.pResource = upload_.Get(); source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            source.PlacedFootprint.Footprint = {format_, width, height, 1, width * 4U};
            target.pResource = images_[index].texture;
            target.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            commands_->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            commands_->ResourceBarrier(1, &barrier);
            hr(commands_->Close());
            ID3D12CommandList* lists[]{commands_.Get()};
            queue_->ExecuteCommandLists(1, lists);
            hr(queue_->Signal(fence_.Get(), ++fence_value_));
            hr(fence_->SetEventOnCompletion(fence_value_, event_));
            if (WaitForSingleObject(event_, INFINITE) != WAIT_OBJECT_0)
                throw std::runtime_error("instruction overlay GPU wait failed");
            XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            xr(xrReleaseSwapchainImage(swapchain_, &release));
            text_ = text;
        }
        layer_.space = view_space;
        layer_.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        layer_.subImage.swapchain = swapchain_;
        layer_.subImage.imageRect.extent = {width, height};
        layer_.pose.orientation.w = 1.0F;
        layer_.pose.position = {0.0F, -0.38F, -1.6F};
        layer_.size = {1.35F, 1.35F * height / width};
        return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&layer_);
    }
};
} // namespace xrfb::openxr_host

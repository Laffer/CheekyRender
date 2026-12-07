#pragma once

// In-headset mod menu. The key left of "1" toggles a world-locked panel; while it is
// open a low-level input hook keeps mouse input away from the game and drives a
// panel cursor instead. Edits go to the launcher controller through the same
// WM_COPYDATA "key=value" channel as the WPF launcher, so validation,
// persistence and runtime publication stay owned by the native launcher.

#include "xrfb/runtime_settings.hpp"
#include <Windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace xrfb::openxr_host::mod_menu {

// ---------------------------------------------------------------------------
// Opaque or alpha-blended quad whose contents are uploaded from CPU pixels.
class QuadImage {
    template<typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;
    UINT width_{}, height_{};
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
    bool uploaded_{};

    static void hr(HRESULT value) {
        if (FAILED(value)) throw std::runtime_error("VR menu graphics operation failed");
    }
    static void xr(XrResult value) {
        if (XR_FAILED(value)) throw std::runtime_error("VR menu OpenXR operation failed");
    }
    void cleanup() noexcept {
        if (event_) { CloseHandle(event_); event_ = nullptr; }
        if (swapchain_ != XR_NULL_HANDLE) { xrDestroySwapchain(swapchain_); swapchain_ = XR_NULL_HANDLE; }
    }

public:
    QuadImage(XrSession session, ID3D12Device* device, ID3D12CommandQueue* queue,
              UINT width, UINT height)
        : width_(width), height_(height), device_(device), queue_(queue) {
        try {
            uint32_t count{};
            xr(xrEnumerateSwapchainFormats(session, 0, &count, nullptr));
            std::vector<int64_t> formats(count);
            xr(xrEnumerateSwapchainFormats(session, count, &count, formats.data()));
            for (auto candidate : {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
                                   DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM}) {
                if (std::find(formats.begin(), formats.end(), candidate) != formats.end()) {
                    format_ = candidate;
                    break;
                }
            }
            if (!format_) throw std::runtime_error("VR menu swapchain format unavailable");
            XrSwapchainCreateInfo create{XR_TYPE_SWAPCHAIN_CREATE_INFO};
            create.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
            create.format = format_;
            create.sampleCount = 1; create.width = width_; create.height = height_;
            create.faceCount = 1; create.arraySize = 1; create.mipCount = 1;
            xr(xrCreateSwapchain(session, &create, &swapchain_));
            xr(xrEnumerateSwapchainImages(swapchain_, 0, &count, nullptr));
            images_.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
            xr(xrEnumerateSwapchainImages(swapchain_, count, &count,
                reinterpret_cast<XrSwapchainImageBaseHeader*>(images_.data())));
            hr(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator_)));
            hr(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator_.Get(), nullptr,
                IID_PPV_ARGS(&commands_)));
            hr(commands_->Close());
            hr(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)));
            event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!event_) throw std::runtime_error("VR menu fence event unavailable");
            D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = static_cast<UINT64>(width_) * height_ * 4U; desc.Height = 1;
            desc.DepthOrArraySize = 1; desc.MipLevels = 1;
            desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            hr(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload_)));
        } catch (...) { cleanup(); throw; }
    }
    ~QuadImage() { cleanup(); }
    QuadImage(const QuadImage&) = delete;
    QuadImage& operator=(const QuadImage&) = delete;

    [[nodiscard]] XrSwapchain swapchain() const noexcept { return swapchain_; }
    [[nodiscard]] bool uploaded() const noexcept { return uploaded_; }
    [[nodiscard]] UINT width() const noexcept { return width_; }
    [[nodiscard]] UINT height() const noexcept { return height_; }

    // pixels: width*height BGRA8 (sRGB-encoded, straight alpha).
    void upload(const std::vector<std::uint32_t>& pixels) {
        void* mapped{};
        D3D12_RANGE no_read{0, 0};
        hr(upload_->Map(0, &no_read, &mapped));
        const bool rgba = format_ == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || format_ == DXGI_FORMAT_R8G8B8A8_UNORM;
        auto* out = static_cast<std::uint32_t*>(mapped);
        for (std::size_t i = 0; i < pixels.size(); ++i) {
            const auto p = pixels[i];
            out[i] = rgba ? ((p & 0xFF00FF00U) | ((p & 0x00FF0000U) >> 16U) | ((p & 0x000000FFU) << 16U)) : p;
        }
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
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        commands_->ResourceBarrier(1, &barrier);
        D3D12_TEXTURE_COPY_LOCATION source{}, target{};
        source.pResource = upload_.Get(); source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        source.PlacedFootprint.Footprint = {format_, width_, height_, 1, width_ * 4U};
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
        if (WaitForSingleObject(event_, 5000) != WAIT_OBJECT_0)
            throw std::runtime_error("VR menu GPU upload timed out");
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xr(xrReleaseSwapchainImage(swapchain_, &release));
        uploaded_ = true;
    }
};

// ---------------------------------------------------------------------------
// Low-level keyboard/mouse hooks on a dedicated thread.
class MenuInput {
public:
    struct Event {
        enum class Type { down, up } type;
        float x, y;
    };
    struct Snapshot {
        bool open{};
        std::uint64_t open_generation{};
        float x{}, y{};
        bool left_down{};
        int wheel{};
        std::vector<Event> events;
    };

    MenuInput(float width, float height) : width_(width), height_(height) {
        instance().store(this);
        thread_ = std::thread([this] { run(); });
    }
    ~MenuInput() {
        open_.store(false);
        const auto id = thread_id_.load();
        if (id != 0U) PostThreadMessageW(id, WM_QUIT, 0, 0);
        if (thread_.joinable()) thread_.join();
        instance().store(nullptr);
    }
    MenuInput(const MenuInput&) = delete;
    MenuInput& operator=(const MenuInput&) = delete;

    [[nodiscard]] bool hooks_ready() const noexcept { return hooks_ready_.load(); }
    [[nodiscard]] bool is_open() const noexcept { return open_.load(); }

    // Called by the render thread every frame the menu can be shown.
    Snapshot poll() {
        last_poll_ms_.store(GetTickCount64());
        std::lock_guard lock{mutex_};
        Snapshot snapshot;
        snapshot.open = open_.load();
        snapshot.open_generation = open_generation_;
        snapshot.x = x_; snapshot.y = y_;
        snapshot.left_down = left_down_;
        snapshot.wheel = wheel_;
        snapshot.events.swap(events_);
        wheel_ = 0;
        return snapshot;
    }

    // Restoring the cursor must happen on the DPI-aware hook thread.
    void close() {
        const auto id = thread_id_.load();
        if (id != 0U) PostThreadMessageW(id, close_message, 0, 0);
    }

private:
    static constexpr UINT close_message = WM_APP + 0x4D;
    static constexpr DWORD toggle_scan_code = 0x29;
    static constexpr UINT park_message = WM_APP + 0x4E;
    static constexpr long max_event_delta = 300;
    static constexpr long repark_distance = 150;
    static constexpr long settle_jump = 100;

    static std::atomic<MenuInput*>& instance() {
        static std::atomic<MenuInput*> value{nullptr};
        return value;
    }

    void set_open(bool open) {
        if (open_.load() == open) return;
        if (open) {
            // Physical-pixel APIs match MSLLHOOKSTRUCT::pt under any display scaling.
            POINT cursor{};
            GetPhysicalCursorPos(&cursor);
            saved_cursor_ = cursor;
            moves_ = 0; sum_dx_ = 0; sum_dy_ = 0; capped_ = 0;
            park_cursor();
            {
                std::lock_guard lock{mutex_};
                x_ = width_ * 0.5F; y_ = height_ * 0.5F;
                left_down_ = false; wheel_ = 0; events_.clear();
                ++open_generation_;
            }
            last_poll_ms_.store(GetTickCount64());
            open_.store(true);
        } else {
            open_.store(false);
            {
                std::lock_guard lock{mutex_};
                if (left_down_) events_.push_back({Event::Type::up, x_, y_});
                left_down_ = false;
            }
            SetPhysicalCursorPos(saved_cursor_.x, saved_cursor_.y);
            std::cout << "VR mod menu closed: mouse moves=" << moves_ << " sum dx=" << sum_dx_
                      << " dy=" << sum_dy_ << " capped=" << capped_ << std::endl;
        }
    }

    // Moves the real cursor to the middle of its monitor so later moves are
    // never clamped at a screen edge. The next hook event becomes the new
    // baseline, so the coordinate space of the parked position never matters.
    void park_cursor() {
        POINT cursor{};
        GetPhysicalCursorPos(&cursor);
        MONITORINFO monitor{sizeof(MONITORINFO)};
        if (GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY), &monitor)) {
            SetPhysicalCursorPos((monitor.rcMonitor.left + monitor.rcMonitor.right) / 2,
                                 (monitor.rcMonitor.top + monitor.rcMonitor.bottom) / 2);
        }
        has_last_pt_ = false;
        settle_events_ = 3;
    }

    // A stalled render loop must never leave the user without a mouse.
    [[nodiscard]] bool capture_active() {
        if (!open_.load()) return false;
        if (GetTickCount64() - last_poll_ms_.load() > 2000U) {
            set_open(false);
            return false;
        }
        return true;
    }

    static LRESULT CALLBACK keyboard_proc(int code, WPARAM message, LPARAM data) {
        auto* self = instance().load();
        if (code == HC_ACTION && self) {
            const auto* key = reinterpret_cast<const KBDLLHOOKSTRUCT*>(data);
            const bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
            const bool up = message == WM_KEYUP || message == WM_SYSKEYUP;
            // Scan code 0x29 is the physical key left of "1" on every layout
            // (backtick/tilde on US, section sign on Nordic, caret on German).
            // Ctrl/Alt chords pass through to other applications.
            if (key->scanCode == toggle_scan_code &&
                (key->flags & (LLKHF_EXTENDED | LLKHF_INJECTED)) == 0U) {
                const bool modified = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 ||
                                      (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                if (down && (!modified || self->swallow_toggle_)) {
                    // Auto-repeat while held must not toggle again.
                    if (!self->swallow_toggle_) self->set_open(!self->open_.load());
                    self->swallow_toggle_ = true;
                    return 1;
                }
                if (up && self->swallow_toggle_) {
                    self->swallow_toggle_ = false;
                    return 1;
                }
            }
            if (key->vkCode == VK_ESCAPE && self->capture_active()) {
                if (down) self->set_open(false);
                return 1;
            }
        }
        return CallNextHookEx(nullptr, code, message, data);
    }

    static LRESULT CALLBACK mouse_proc(int code, WPARAM message, LPARAM data) {
        auto* self = instance().load();
        if (code == HC_ACTION && self && self->capture_active()) {
            const auto* mouse = reinterpret_cast<const MSLLHOOKSTRUCT*>(data);
            std::lock_guard lock{self->mutex_};
            switch (message) {
            case WM_MOUSEMOVE: {
                // Moves pass through so the real cursor really moves, and the
                // delta is the difference between consecutive hook points. Both
                // points come from the same coordinate space, so this holds at
                // any display scaling (the cursor APIs and pt disagree at 150%).
                if (!self->has_last_pt_) {
                    self->last_pt_ = mouse->pt; self->park_pt_ = mouse->pt;
                    self->has_last_pt_ = true;
                    return CallNextHookEx(nullptr, code, message, data);
                }
                long dx = mouse->pt.x - self->last_pt_.x, dy = mouse->pt.y - self->last_pt_.y;
                self->last_pt_ = mouse->pt;
                // An event generated before a re-park can arrive after it; its
                // jump across the screen is not user motion.
                if (self->settle_events_ > 0) {
                    --self->settle_events_;
                    if (std::labs(dx) > settle_jump || std::labs(dy) > settle_jump) {
                        self->park_pt_ = mouse->pt;
                        return CallNextHookEx(nullptr, code, message, data);
                    }
                }
                if (std::labs(dx) > max_event_delta || std::labs(dy) > max_event_delta) {
                    ++self->capped_;
                    dx = std::clamp(dx, -max_event_delta, max_event_delta);
                    dy = std::clamp(dy, -max_event_delta, max_event_delta);
                }
                ++self->moves_; self->sum_dx_ += dx; self->sum_dy_ += dy;
                self->x_ = std::clamp(self->x_ + static_cast<float>(dx), 0.0F, self->width_ - 1.0F);
                self->y_ = std::clamp(self->y_ + static_cast<float>(dy), 0.0F, self->height_ - 1.0F);
                if (std::labs(mouse->pt.x - self->park_pt_.x) > repark_distance ||
                    std::labs(mouse->pt.y - self->park_pt_.y) > repark_distance) {
                    PostThreadMessageW(self->thread_id_.load(), park_message, 0, 0);
                }
                return CallNextHookEx(nullptr, code, message, data);
            }
            case WM_LBUTTONDOWN:
                self->left_down_ = true;
                self->events_.push_back({Event::Type::down, self->x_, self->y_});
                break;
            case WM_LBUTTONUP:
                self->left_down_ = false;
                self->events_.push_back({Event::Type::up, self->x_, self->y_});
                break;
            case WM_MOUSEWHEEL:
                self->wheel_ += static_cast<short>(HIWORD(mouse->mouseData));
                break;
            default:
                break;
            }
            return 1;
        }
        return CallNextHookEx(nullptr, code, message, data);
    }

    void run() {
        thread_id_.store(GetCurrentThreadId());
        // Keeps monitor rectangles in physical pixels for parking the cursor.
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        MSG message{};
        PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
        const auto module = GetModuleHandleW(nullptr);
        HHOOK keyboard = SetWindowsHookExW(WH_KEYBOARD_LL, &MenuInput::keyboard_proc, module, 0);
        HHOOK mouse = SetWindowsHookExW(WH_MOUSE_LL, &MenuInput::mouse_proc, module, 0);
        hooks_ready_.store(keyboard != nullptr && mouse != nullptr);
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            if (message.hwnd == nullptr && message.message == close_message) {
                set_open(false);
                continue;
            }
            if (message.hwnd == nullptr && message.message == park_message) {
                if (open_.load()) park_cursor();
                continue;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (mouse) UnhookWindowsHookEx(mouse);
        if (keyboard) UnhookWindowsHookEx(keyboard);
    }

    const float width_, height_;
    std::thread thread_;
    std::atomic<DWORD> thread_id_{0};
    std::atomic<bool> hooks_ready_{false};
    std::atomic<bool> open_{false};
    std::atomic<std::uint64_t> last_poll_ms_{0};
    bool swallow_toggle_{};
    POINT saved_cursor_{};
    POINT last_pt_{}, park_pt_{};
    bool has_last_pt_{};
    int settle_events_{};
    long long moves_{}, sum_dx_{}, sum_dy_{}, capped_{};
    std::mutex mutex_;
    std::uint64_t open_generation_{};
    float x_{}, y_{};
    bool left_down_{};
    int wheel_{};
    std::vector<Event> events_;
};

// ---------------------------------------------------------------------------
// Sends coalesced "key=value" edits to the launcher controller window.
class SettingsSender {
public:
    SettingsSender() : thread_([this] { run(); }) {}
    ~SettingsSender() {
        { std::lock_guard lock{mutex_}; stop_ = true; }
        wake_.notify_all();
        if (thread_.joinable()) thread_.join();
    }
    SettingsSender(const SettingsSender&) = delete;
    SettingsSender& operator=(const SettingsSender&) = delete;

    void post(const std::wstring& key, const std::wstring& value) {
        { std::lock_guard lock{mutex_}; pending_[key] = value; }
        wake_.notify_all();
    }
    [[nodiscard]] bool last_send_failed() const noexcept { return failed_.load(); }

    [[nodiscard]] static HWND controller() noexcept {
        return FindWindowW(L"CheekyRenderControllerWindow", nullptr);
    }

private:
    void run() {
        std::unique_lock lock{mutex_};
        while (true) {
            wake_.wait(lock, [this] { return stop_ || !pending_.empty(); });
            if (stop_) return;
            auto batch = std::move(pending_);
            pending_.clear();
            lock.unlock();
            for (const auto& [key, value] : batch) {
                std::wstring text = key + L"=" + value;
                COPYDATASTRUCT data{};
                data.dwData = 0x43525331U;
                data.cbData = static_cast<DWORD>((text.size() + 1U) * sizeof(wchar_t));
                data.lpData = text.data();
                DWORD_PTR result{};
                const auto window = controller();
                const bool ok = window != nullptr &&
                    SendMessageTimeoutW(window, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&data),
                        SMTO_ABORTIFHUNG, 3000, &result) != 0 && result != 0;
                failed_.store(!ok);
            }
            // Slider drags produce an edit per frame; the launcher saves each one.
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            lock.lock();
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_;
    std::map<std::wstring, std::wstring> pending_;
    bool stop_{};
    std::atomic<bool> failed_{false};
    std::thread thread_;
};

// ---------------------------------------------------------------------------
// radio: one row per option of `key`; `min` is that row's option index.
enum class Kind { slider, toggle, option, radio };

struct Item {
    const wchar_t* key;
    const wchar_t* title;
    Kind kind;
    double min, max, step;
};

struct Section {
    const wchar_t* name;
    std::vector<Item> items;
};

// Live-applied launcher settings. Ranges and steps match the WPF launcher schema.
inline const std::vector<Section>& sections() {
    static const std::vector<Section> value{
        {L"Rendering", {
            {L"mode", L"Mono", Kind::radio, 0, 0, 0},
            {L"mode", L"Full-rate AFR", Kind::radio, 1, 0, 0},
            {L"mode", L"Half-rate AFR", Kind::radio, 2, 0, 0},
            {L"mode", L"AFW (PureDark)", Kind::radio, 3, 0, 0},
            {L"mode", L"Full-rate AFR v2", Kind::radio, 4, 0, 0},
            {L"mode", L"Half-rate AFR v2", Kind::radio, 5, 0, 0},
            {L"mode", L"AFR v3 DLSS-FG", Kind::radio, 6, 0, 0},
            {L"dlssFgMultiplier", L"DLSS-FG multiplier", Kind::option, 0, 1, 1},
            {L"syncFps", L"Sync FPS", Kind::toggle, 0, 1, 1},
            {L"frameBuffering", L"Frame buffering (AFR)", Kind::toggle, 0, 1, 1},
            {L"transportTripleBuffering", L"Transport triple buffering", Kind::toggle, 0, 1, 1},
            {L"forceMinimize", L"Minimize mirror", Kind::toggle, 0, 1, 1},
            {L"disableWarnings", L"Disable warnings", Kind::toggle, 0, 1, 1},
        }},
        {L"View camera", {
            {L"seatX", L"Seat position X", Kind::slider, -0.2, 0.2, 0.001},
            {L"seatY", L"Seat position Y", Kind::slider, -0.2, 0.2, 0.001},
            {L"seatZ", L"Seat position Z", Kind::slider, -0.5, 0.5, 0.001},
            {L"fovOffset", L"FOV", Kind::slider, -50.0, 20.0, 0.1},
            {L"worldScale", L"VR scale", Kind::slider, 0.5, 2.0, 0.01},
            {L"chaseFovOffset", L"Chase cam FOV", Kind::slider, 0.0, 50.0, 0.1},
            {L"cockpitRoadBounce", L"Road bounce", Kind::slider, 0.0, 1.0, 0.01},
            {L"cockpitBodyMotion", L"Body motion", Kind::slider, 0.0, 1.0, 0.01},
            {L"cockpitImpactMotion", L"Impact motion", Kind::slider, 0.0, 1.0, 0.01},
            {L"afrIpdOffset", L"IPD offset", Kind::slider, -0.75, 0.75, 0.001},
            {L"afrConvergence", L"Convergence", Kind::slider, -0.5, 0.5, 0.001},
        }},
        {L"HUD", {
            {L"hudLayer", L"Floating HUD", Kind::toggle, 0, 1, 1},
            {L"hudLayerWidth", L"Size", Kind::slider, 0.4, 4.0, 0.01},
            {L"hudLayerVertical", L"Height", Kind::slider, -1.0, 1.0, 0.01},
            {L"hudLayerDistance", L"Distance", Kind::slider, 0.5, 4.0, 0.01},
        }},
        {L"Flat screen", {
            {L"menuScale", L"Size", Kind::slider, 0.1, 2.0, 0.01},
            {L"menuDistance", L"Distance", Kind::slider, 1.0, 10.0, 0.1},
        }},
        {L"Color tuning", {
            {L"colorProcessingEnabled", L"Enable color processing", Kind::toggle, 0, 1, 1},
            {L"colorExposure", L"Exposure", Kind::slider, -4.0, 4.0, 0.01},
            {L"colorContrast", L"Contrast", Kind::slider, 0.0, 2.0, 0.01},
            {L"colorContrastPivot", L"Contrast pivot", Kind::slider, 0.01, 1.0, 0.01},
            {L"colorSaturation", L"Saturation", Kind::slider, 0.0, 2.0, 0.01},
            {L"colorVibrance", L"Vibrance", Kind::slider, -1.0, 1.0, 0.01},
            {L"colorTemperature", L"Temperature", Kind::slider, -1.0, 1.0, 0.01},
            {L"colorTint", L"Tint", Kind::slider, -1.0, 1.0, 0.01},
            {L"colorShadowLift", L"Shadow lift", Kind::slider, -0.25, 0.25, 0.001},
            {L"colorBlackLevel", L"Black level", Kind::slider, -0.1, 0.1, 0.001},
            {L"colorHighlights", L"Highlights", Kind::slider, -1.0, 1.0, 0.01},
            {L"colorFilmicCurve", L"Filmic curve", Kind::toggle, 0, 1, 1},
            {L"colorFilmicToe", L"Filmic toe", Kind::slider, 0.0, 1.0, 0.01},
            {L"colorFilmicShoulder", L"Filmic shoulder", Kind::slider, 0.0, 1.0, 0.01},
        }},
        {L"Foveation", {
            {L"vrsMode", L"VRS mode", Kind::option, 0, 1, 1},
            {L"vrsCenterWidth", L"Center width", Kind::slider, 0.05, 1.0, 0.01},
            {L"vrsCenterHeight", L"Center height", Kind::slider, 0.05, 1.0, 0.01},
            {L"vrsHeightOffset", L"Height offset", Kind::slider, -1.0, 1.0, 0.01},
            {L"vrsRoundness", L"Center roundness", Kind::slider, 0.0, 1.0, 0.01},
            {L"vrsMiddleOffset", L"Middle region offset", Kind::slider, 0.0, 1.0, 0.01},
        }},
        {L"DLSS-SR", {
            {L"foveatedDlss", L"Override game DLSS-SR", Kind::toggle, 0, 1, 1},
            {L"dlssSrMatchFoveated", L"Match foveated rendering", Kind::toggle, 0, 1, 1},
            {L"dlssSrPreset", L"Model", Kind::option, 0, 1, 1},
            {L"dlssSrUpscaleWidth", L"DLSS width", Kind::slider, 0.2, 1.0, 0.01},
            {L"dlssSrUpscaleHeight", L"DLSS height", Kind::slider, 0.2, 1.0, 0.01},
            {L"dlssSrHeightOffset", L"Height offset", Kind::slider, -1.0, 1.0, 0.01},
            {L"dlssSrTransitionWidth", L"Transition width", Kind::slider, 0.0, 0.3, 0.01},
            {L"dlssSrPeripheralDlaa", L"Peripheral DLAA (preset E)", Kind::toggle, 0, 1, 1},
            {L"dlssSrPeripheralDlaaScale", L"DLAA scale (internal res)", Kind::slider, 0.2, 1.0, 0.01},
            {L"dlssSrFixMotionBlur", L"Fix motion-vector blur", Kind::toggle, 0, 1, 1},
        }},
        {L"DLSS-FG", {
            {L"dlssFgResolutionPercent", L"FG scale", Kind::option, 0, 1, 1},
            {L"dlssFgSharpCenter", L"Enable FG foveation", Kind::toggle, 0, 1, 1},
            {L"dlssFgPeripheralPercent", L"FG periphery scale", Kind::option, 0, 1, 1},
            {L"dlssFgPeripheralMethod", L"FG periphery method", Kind::option, 0, 1, 1},
            {L"dlssFgCenterWidth", L"Center width", Kind::slider, 0.2, 1.0, 0.01},
            {L"dlssFgCenterHeight", L"Center height", Kind::slider, 0.2, 1.0, 0.01},
            {L"dlssFgHeightOffset", L"Height offset", Kind::slider, -1.0, 1.0, 0.01},
            {L"dlssFgTransitionWidth", L"Transition width", Kind::slider, 0.0, 0.3, 0.01},
        }},
        {L"Output", {
            {L"foveatedOutput", L"Reduce output VRAM usage", Kind::toggle, 0, 1, 1},
            {L"outputFocusWidth", L"Focus width", Kind::slider, 0.2, 1.0, 0.01},
            {L"outputFocusHeight", L"Focus height", Kind::slider, 0.2, 1.0, 0.01},
            {L"outputHeightOffset", L"Height offset", Kind::slider, -1.0, 1.0, 0.01},
            {L"outputPeripheralScale", L"Periphery resolution", Kind::slider, 0.2, 1.0, 0.01},
        }},
        {L"DLSS NR", {
            {L"dlssNeuralRendering", L"Enable NR (needs Load NR)", Kind::toggle, 0, 1, 1},
            {L"foveatedDlssNr", L"Foveate DLSS-NR", Kind::toggle, 0, 1, 1},
            {L"dlssNrPreset", L"Preset", Kind::option, 0, 1, 1},
            {L"dlssNrDepthConvention", L"Depth convention", Kind::option, 0, 1, 1},
            {L"dlssNrFoveationWidth", L"NR width", Kind::slider, 0.2, 1.0, 0.01},
            {L"dlssNrFoveationHeight", L"NR height", Kind::slider, 0.2, 1.0, 0.01},
            {L"dlssNrRoundness", L"NR shape roundness", Kind::slider, 0.0, 1.0, 0.01},
            {L"dlssNrTransitionWidth", L"NR transition width", Kind::slider, 0.0, 0.3, 0.01},
            {L"dlssNrWorkingScale", L"NR working scale", Kind::slider, 0.5, 1.0, 0.01},
            {L"dlssNrAutomaticMask", L"Automatic mask", Kind::toggle, 0, 1, 1},
            {L"dlssNrUiCorrection", L"UI correction", Kind::toggle, 0, 1, 1},
        }},
        {L"NR tuning", {
            {L"dlssNrIntensity", L"NR intensity", Kind::slider, 0.0, 2.0, 0.01},
            {L"dlssNrLocalToneStrength", L"Local tone", Kind::slider, 0.0, 2.0, 0.01},
            {L"dlssNrLocalStructureStrength", L"Local structure", Kind::slider, 0.0, 2.0, 0.01},
            {L"dlssNrSkinStructureStrength", L"Skin structure", Kind::slider, -1.0, 2.0, 0.01},
            {L"dlssNrPaperWhiteScale", L"Paper-white", Kind::slider, 0.1, 4.0, 0.01},
            {L"dlssNrHdrTransferStrength", L"HDR transfer", Kind::slider, 0.0, 2.0, 0.01},
            {L"dlssNrColorStrength", L"Color strength", Kind::slider, 0.0, 2.0, 0.01},
            {L"dlssNrMotionScaleXMultiplier", L"Motion scale X", Kind::slider, -2.0, 2.0, 0.001},
            {L"dlssNrMotionScaleYMultiplier", L"Motion scale Y", Kind::slider, -2.0, 2.0, 0.001},
        }},
        {L"AFW history", {
            {L"afwMovingHistory", L"Allow moving-object history", Kind::toggle, 0, 1, 1},
            {L"afwNearHistoryCompensation", L"Compensate for vehicle movement", Kind::toggle, 0, 1, 1},
            {L"afwMovingHistoryCutoffMetres", L"Moving-object cutoff", Kind::option, 0, 1, 1},
            {L"afwHistoryCutoffMetres", L"Compensation cutoff", Kind::option, 0, 1, 1},
            {L"afwHistoricalDepthVisibilityTolerance", L"Depth visibility tolerance", Kind::option, 0, 1, 1},
            {L"afwMovingDetectionLevel", L"Moving-object detection", Kind::option, 0, 1, 1},
            {L"afwMotionMatchLevel", L"Object-motion match", Kind::option, 0, 1, 1},
            {L"afwPositionAmbiguityLevel", L"Position ambiguity", Kind::option, 0, 1, 1},
            {L"afwDepthAmbiguityLevel", L"Depth ambiguity", Kind::option, 0, 1, 1},
            {L"afwPackedDepthMotionLevel", L"Packed depth-motion match", Kind::option, 0, 1, 1},
            {L"afwDllMotionIgnoreLevel", L"DLL motion-ignore", Kind::option, 0, 1, 1},
        }},
        {L"Vehicle LOD", {
            {L"carLodEnabled", L"Vehicle LOD override", Kind::toggle, 0, 1, 1},
            {L"carLodDistanceScale", L"Distance scale", Kind::slider, 0.5, 5.0, 0.01},
            {L"carLodAllowHighestNonFocus", L"Highest LOD for non-focus cars", Kind::toggle, 0, 1, 1},
            {L"carLodHighDetailCapacity", L"High-detail car capacity", Kind::slider, 0, 32, 1},
        }},
    };
    return value;
}

struct OptionValue { const wchar_t* value; const wchar_t* label; };
inline const std::vector<OptionValue>& options_for(const std::wstring& key) {
    static const std::vector<OptionValue> vrs{{L"off", L"Off"}, {L"tier2-foveated", L"Tier-2 foveated"}};
    static const std::vector<OptionValue> mode{{L"mono", L"Mono"}, {L"afr", L"Full-rate AFR"},
        {L"afr-half", L"Half-rate AFR"}, {L"afw", L"AFW"}, {L"afr-v2", L"Full-rate AFR v2"},
        {L"afr-half-v2", L"Half-rate AFR v2"}, {L"afr-dlss-fg", L"AFR v3 DLSS-FG"}};
    static const std::vector<OptionValue> multiplier{{L"2", L"2x"}, {L"4", L"4x multi-frame"}};
    static const std::vector<OptionValue> none;
    if (key == L"vrsMode") return vrs;
    if (key == L"mode") return mode;
    if (key == L"dlssFgMultiplier") return multiplier;
    static const std::vector<OptionValue> sr_preset{{L"0", L"Game preset"}, {L"1", L"K (quality)"},
        {L"2", L"L (stable/sharp)"}, {L"3", L"M (performance)"}};
    static const std::vector<OptionValue> percent{{L"25", L"25%"}, {L"50", L"50%"}, {L"75", L"75%"},
        {L"100", L"100% native"}};
    static const std::vector<OptionValue> method{{L"0", L"Previous frame"}, {L"1", L"MV warping"},
        {L"2", L"Bidirectional"}, {L"3", L"DLSS"}};
    static const std::vector<OptionValue> nr_preset{{L"0", L"Default"}, {L"1", L"Preset 1"}};
    static const std::vector<OptionValue> depth{{L"game", L"Game NGX flags"}, {L"normal", L"Normal"},
        {L"reversed", L"Reversed"}};
    static const std::vector<OptionValue> cutoff{{L"0.5", L"0.5 m"}, {L"1", L"1 m"}, {L"2", L"2 m"},
        {L"5", L"5 m"}, {L"10", L"10 m"}, {L"0", L"No cutoff"}};
    // Same values the launcher writes: 0.003 * 2^i, default stream formatting.
    static const std::vector<OptionValue> tolerance{{L"0.003", L"Original"}, {L"0.006", L"2x"},
        {L"0.012", L"4x"}, {L"0.024", L"8x"}, {L"0.048", L"16x"}, {L"0.096", L"32x"}, {L"0.192", L"64x"}};
    static const std::vector<OptionValue> level{{L"0", L"Original"}, {L"1", L"2x"}, {L"2", L"4x"},
        {L"3", L"8x"}, {L"4", L"16x"}, {L"5", L"32x"}, {L"6", L"64x"}};
    if (key == L"dlssSrPreset") return sr_preset;
    if (key == L"dlssFgResolutionPercent" || key == L"dlssFgPeripheralPercent") return percent;
    if (key == L"dlssFgPeripheralMethod") return method;
    if (key == L"dlssNrPreset") return nr_preset;
    if (key == L"dlssNrDepthConvention") return depth;
    if (key == L"afwMovingHistoryCutoffMetres" || key == L"afwHistoryCutoffMetres") return cutoff;
    if (key == L"afwHistoricalDepthVisibilityTolerance") return tolerance;
    if (key.starts_with(L"afw") && key.ends_with(L"Level")) return level;
    return none;
}

// ---------------------------------------------------------------------------
class VrModMenu {
public:
    static constexpr UINT panel_width = 1024, panel_height = 1216, cursor_size = 64;
    static constexpr float panel_width_m = 0.8F;
    static constexpr float panel_distance_m = 1.0F;

    VrModMenu() : input_(static_cast<float>(panel_width), static_cast<float>(panel_height)) {}

    [[nodiscard]] bool is_open() const noexcept { return input_.is_open(); }

    [[nodiscard]] bool take_recenter_request() noexcept { return recenter_.exchange(false); }

    // Appends the panel and cursor layers when the menu is open.
    void frame(XrSession session, ID3D12Device* device, ID3D12CommandQueue* queue, XrSpace space,
               const std::optional<XrPosef>& head,
               const XrCompositionLayerBaseHeader** layers, std::uint32_t& layer_count,
               std::uint32_t layer_capacity) {
        auto input = input_.poll();
        if (!input.open) return;
        if (!panel_) {
            panel_ = std::make_unique<QuadImage>(session, device, queue, panel_width, panel_height);
            cursor_ = std::make_unique<QuadImage>(session, device, queue, cursor_size, cursor_size);
            cursor_->upload(cursor_pixels());
        }
        if (input.open_generation != open_generation_) {
            open_generation_ = input.open_generation;
            if (head) place_panel(*head);
            load_values();
            drag_.reset();
            dirty_ = true;
        }
        if (!pose_valid_) {
            if (!head) return;
            place_panel(*head);
        }
        handle_input(input);
        const auto now = GetTickCount64();
        if (now >= next_connection_check_ms_) {
            next_connection_check_ms_ = now + 1000U;
            const bool connected = SettingsSender::controller() != nullptr && !sender_.last_send_failed();
            if (connected != connected_) { connected_ = connected; dirty_ = true; }
        }
        if (dirty_) {
            panel_->upload(rasterize());
            dirty_ = false;
        }
        if (layer_count + 2U > layer_capacity) return;
        panel_layer_.layerFlags = 0;
        panel_layer_.space = space;
        panel_layer_.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        panel_layer_.subImage.swapchain = panel_->swapchain();
        panel_layer_.subImage.imageRect.extent = {static_cast<int32_t>(panel_width), static_cast<int32_t>(panel_height)};
        panel_layer_.pose = pose_;
        panel_layer_.size = {panel_width_m, panel_height_m()};
        layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&panel_layer_);

        const float metres_per_pixel = panel_width_m / static_cast<float>(panel_width);
        const float cursor_m = cursor_size * metres_per_pixel;
        const float u = input.x * metres_per_pixel - panel_width_m * 0.5F + cursor_m * 0.5F;
        const float v = panel_height_m() * 0.5F - input.y * metres_per_pixel - cursor_m * 0.5F;
        cursor_layer_.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                                   XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
        cursor_layer_.space = space;
        cursor_layer_.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        cursor_layer_.subImage.swapchain = cursor_->swapchain();
        cursor_layer_.subImage.imageRect.extent = {static_cast<int32_t>(cursor_size), static_cast<int32_t>(cursor_size)};
        cursor_layer_.pose = pose_;
        cursor_layer_.pose.position.x += right_[0] * u;
        cursor_layer_.pose.position.z += right_[2] * u;
        cursor_layer_.pose.position.y += v;
        cursor_layer_.size = {cursor_m, cursor_m};
        layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&cursor_layer_);
    }

    // Releases OpenXR swapchains; must run before the session is destroyed.
    void release_graphics() noexcept {
        cursor_.reset();
        panel_.reset();
    }

private:
    enum class Target { none, close, recenter, tab, track, minus, plus, toggle, option, radio };
    struct Region {
        RECT rect;
        Target target;
        int index;  // tab index or item index within the selected section
    };

    static constexpr int title_height = 76, row_top = 92, row_height = 76;
    static constexpr int content_left = 300, content_right = 1004;
    static constexpr int footer_top = 1166;

    [[nodiscard]] static float panel_height_m() noexcept {
        return panel_width_m * static_cast<float>(panel_height) / static_cast<float>(panel_width);
    }

    void place_panel(const XrPosef& head) {
        const auto& q = head.orientation;
        // Head forward (-Z) rotated into the tracking space, flattened to yaw only.
        float fx = -2.0F * (q.x * q.z + q.w * q.y);
        float fz = -(1.0F - 2.0F * (q.x * q.x + q.y * q.y));
        const float length = std::sqrt(fx * fx + fz * fz);
        if (length < 1.0e-4F) { fx = 0.0F; fz = -1.0F; } else { fx /= length; fz /= length; }
        const float yaw = std::atan2(-fx, -fz);
        pose_.orientation = {0.0F, std::sin(yaw * 0.5F), 0.0F, std::cos(yaw * 0.5F)};
        pose_.position = {head.position.x + fx * panel_distance_m, head.position.y - 0.12F,
                          head.position.z + fz * panel_distance_m};
        right_ = {std::cos(yaw), 0.0F, -std::sin(yaw)};
        pose_valid_ = true;
    }

    static std::wstring settings_text() {
        std::ifstream file(xrfb::default_runtime_settings_path(), std::ios::binary);
        std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF &&
            static_cast<unsigned char>(bytes[1]) == 0xFE) {
            return std::wstring(reinterpret_cast<const wchar_t*>(bytes.data() + 2), (bytes.size() - 2) / 2);
        }
        if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF) bytes.erase(0, 3);
        if (bytes.empty()) return {};
        std::wstring text(bytes.size(), L'\0');
        text.resize(static_cast<std::size_t>(MultiByteToWideChar(CP_UTF8, 0, bytes.data(),
            static_cast<int>(bytes.size()), text.data(), static_cast<int>(text.size()))));
        return text;
    }

    void load_values() {
        values_.clear();
        std::wistringstream lines(settings_text());
        std::wstring line;
        while (std::getline(lines, line)) {
            if (!line.empty() && line.back() == L'\r') line.pop_back();
            const auto split = line.find(L'=');
            if (split == std::wstring::npos || split == 0U || line[0] == L'[' || line[0] == L';') continue;
            values_[line.substr(0, split)] = line.substr(split + 1U);
        }
    }

    [[nodiscard]] double number(const Item& item) const {
        const auto found = values_.find(item.key);
        if (found == values_.end()) return item.min;
        return std::clamp(std::wcstod(found->second.c_str(), nullptr), item.min, item.max);
    }
    [[nodiscard]] bool flag(const Item& item) const {
        const auto found = values_.find(item.key);
        return found != values_.end() && (found->second == L"1" || found->second == L"true" || found->second == L"on");
    }
    [[nodiscard]] std::size_t option_index(const Item& item) const {
        const auto& options = options_for(item.key);
        const auto found = values_.find(item.key);
        for (std::size_t i = 0; found != values_.end() && i < options.size(); ++i)
            if (found->second == options[i].value) return i;
        return 0;
    }

    [[nodiscard]] static int decimals(double step) {
        if (step >= 1.0) return 0;
        if (step >= 0.1) return 1;
        if (step >= 0.01) return 2;
        return 3;
    }

    void set_value(const Item& item, std::wstring text) {
        auto& current = values_[item.key];
        if (current == text) return;
        current = text;
        sender_.post(item.key, std::move(text));
        dirty_ = true;
    }
    void set_number(const Item& item, double value) {
        value = std::clamp(value, item.min, item.max);
        value = item.min + std::round((value - item.min) / item.step) * item.step;
        value = std::clamp(value, item.min, item.max);
        wchar_t buffer[48]{};
        if (item.step >= 1.0) std::swprintf(buffer, 48, L"%lld", static_cast<long long>(std::llround(value)));
        else std::swprintf(buffer, 48, L"%.6f", value);
        set_value(item, buffer);
    }
    [[nodiscard]] static double wheel_step(const Item& item) {
        const double coarse = (item.max - item.min) / 100.0;
        return (std::max)(item.step, std::round(coarse / item.step) * item.step);
    }

    [[nodiscard]] static RECT row_rect(int row) {
        const int top = row_top + row * row_height;
        return {content_left, top, content_right, top + row_height - 6};
    }
    [[nodiscard]] static RECT track_rect(int row) {
        const auto r = row_rect(row);
        return {r.left + 8, r.top + 46, r.right - 120, r.top + 58};
    }

    [[nodiscard]] std::vector<Region> layout() const {
        std::vector<Region> regions;
        regions.push_back({{940, 14, 1004, 62}, Target::close, 0});
        regions.push_back({{740, 14, 920, 62}, Target::recenter, 0});
        const auto& all = sections();
        for (int i = 0; i < static_cast<int>(all.size()); ++i)
            regions.push_back({{16, row_top + i * 72, 284, row_top + i * 72 + 62}, Target::tab, i});
        const auto& items = all[static_cast<std::size_t>(section_)].items;
        for (int i = 0; i < static_cast<int>(items.size()); ++i) {
            const auto row = row_rect(i);
            switch (items[static_cast<std::size_t>(i)].kind) {
            case Kind::slider: {
                auto track = track_rect(i);
                regions.push_back({{track.left - 10, track.top - 14, track.right + 10, track.bottom + 14}, Target::track, i});
                regions.push_back({{row.right - 104, row.top + 34, row.right - 58, row.bottom}, Target::minus, i});
                regions.push_back({{row.right - 50, row.top + 34, row.right - 4, row.bottom}, Target::plus, i});
                break;
            }
            case Kind::toggle:
                regions.push_back({row, Target::toggle, i});
                break;
            case Kind::option:
                regions.push_back({{row.right - 280, row.top + 10, row.right - 4, row.bottom - 6}, Target::option, i});
                break;
            case Kind::radio:
                regions.push_back({row, Target::radio, i});
                break;
            }
        }
        return regions;
    }

    [[nodiscard]] std::optional<Region> hit(float x, float y) const {
        const POINT point{static_cast<LONG>(x), static_cast<LONG>(y)};
        for (const auto& region : layout())
            if (PtInRect(&region.rect, point)) return region;
        return std::nullopt;
    }

    [[nodiscard]] std::optional<int> hovered_row(float x, float y) const {
        const POINT point{static_cast<LONG>(x), static_cast<LONG>(y)};
        const auto count = static_cast<int>(sections()[static_cast<std::size_t>(section_)].items.size());
        for (int i = 0; i < count; ++i) {
            const auto r = row_rect(i);
            if (PtInRect(&r, point)) return i;
        }
        return std::nullopt;
    }

    void drag_to(int index, float x) {
        const auto& item = sections()[static_cast<std::size_t>(section_)].items[static_cast<std::size_t>(index)];
        const auto track = track_rect(index);
        const double t = std::clamp((static_cast<double>(x) - track.left) / (track.right - track.left), 0.0, 1.0);
        set_number(item, item.min + t * (item.max - item.min));
    }

    void activate(const Region& region, float x) {
        const auto& items = sections()[static_cast<std::size_t>(section_)].items;
        switch (region.target) {
        case Target::close: input_.close(); break;
        case Target::recenter: recenter_.store(true); break;
        case Target::tab:
            if (region.index != section_) { section_ = region.index; dirty_ = true; }
            break;
        case Target::track: drag_ = region.index; drag_to(region.index, x); break;
        case Target::minus:
        case Target::plus: {
            const auto& item = items[static_cast<std::size_t>(region.index)];
            set_number(item, number(item) + (region.target == Target::plus ? item.step : -item.step));
            break;
        }
        case Target::toggle: {
            const auto& item = items[static_cast<std::size_t>(region.index)];
            set_value(item, flag(item) ? L"0" : L"1");
            break;
        }
        case Target::option: {
            const auto& item = items[static_cast<std::size_t>(region.index)];
            const auto& options = options_for(item.key);
            if (!options.empty()) set_value(item, options[(option_index(item) + 1U) % options.size()].value);
            break;
        }
        case Target::radio: {
            const auto& item = items[static_cast<std::size_t>(region.index)];
            const auto& options = options_for(item.key);
            const auto choice = static_cast<std::size_t>(item.min);
            if (choice < options.size()) set_value(item, options[choice].value);
            break;
        }
        case Target::none: break;
        }
    }

    void handle_input(const MenuInput::Snapshot& input) {
        for (const auto& event : input.events) {
            if (event.type == MenuInput::Event::Type::down) {
                if (const auto region = hit(event.x, event.y)) {
                    pressed_ = region->target == Target::close || region->target == Target::recenter ? region->target : Target::none;
                    activate(*region, event.x);
                    dirty_ = true;
                }
            } else {
                drag_.reset();
                if (pressed_ != Target::none) { pressed_ = Target::none; dirty_ = true; }
            }
        }
        if (drag_ && input.left_down) drag_to(*drag_, input.x);
        if (input.wheel != 0) {
            if (const auto row = hovered_row(input.x, input.y)) {
                const auto& item = sections()[static_cast<std::size_t>(section_)].items[static_cast<std::size_t>(*row)];
                if (item.kind == Kind::slider) {
                    wheel_remainder_ += input.wheel;
                    const int notches = wheel_remainder_ / WHEEL_DELTA;
                    wheel_remainder_ -= notches * WHEEL_DELTA;
                    if (notches != 0) set_number(item, number(item) + notches * wheel_step(item));
                }
            }
        }
        const auto region = hit(input.x, input.y);
        const auto hover = region ? std::optional<std::pair<Target, int>>{{region->target, region->index}} : std::nullopt;
        const auto row = hovered_row(input.x, input.y);
        if (hover != hover_ || row != hover_row_) { hover_ = hover; hover_row_ = row; dirty_ = true; }
    }

    // ------------------------------------------------------------------ drawing
    // Racing-festival look: dark stripes, hot-pink to orange accents, slanted
    // tiles and bold italic type. Geometry matches layout() exactly.
    static constexpr COLORREF pink = RGB(255, 22, 122), orange = RGB(255, 128, 32);
    static constexpr int skew = 14;

    struct Canvas {
        HDC dc{CreateCompatibleDC(nullptr)};
        HBITMAP bitmap{};
        HGDIOBJ old_bitmap{};
        void* pixels{};
        Canvas(int width, int height) {
            if (!dc) throw std::runtime_error("VR menu canvas unavailable");
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth = width;
            info.bmiHeader.biHeight = -height;
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            info.bmiHeader.biCompression = BI_RGB;
            bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
            if (!bitmap) throw std::runtime_error("VR menu bitmap unavailable");
            old_bitmap = SelectObject(dc, bitmap);
            SetBkMode(dc, TRANSPARENT);
        }
        ~Canvas() {
            if (old_bitmap) SelectObject(dc, old_bitmap);
            if (bitmap) DeleteObject(bitmap);
            if (dc) DeleteDC(dc);
        }
        void fill(RECT rect, COLORREF color) const {
            SetDCBrushColor(dc, color);
            FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        }
        void polygon(const POINT* points, int count, COLORREF color) const {
            SetDCBrushColor(dc, color);
            SetDCPenColor(dc, color);
            const auto old_brush = SelectObject(dc, GetStockObject(DC_BRUSH));
            const auto old_pen = SelectObject(dc, GetStockObject(DC_PEN));
            Polygon(dc, points, count);
            SelectObject(dc, old_pen);
            SelectObject(dc, old_brush);
        }
        // Parallelogram leaning right, kept inside rect.
        void slant(RECT r, COLORREF color, int lean = skew) const {
            const POINT points[4]{{r.left + lean, r.top}, {r.right, r.top}, {r.right - lean, r.bottom}, {r.left, r.bottom}};
            polygon(points, 4, color);
        }
        static COLORREF mix(COLORREF a, COLORREF b, double t) {
            const auto channel = [t](int x, int y) { return static_cast<BYTE>(std::lround(x + (y - x) * t)); };
            return RGB(channel(GetRValue(a), GetRValue(b)), channel(GetGValue(a), GetGValue(b)),
                       channel(GetBValue(a), GetBValue(b)));
        }
        // Horizontal gradient clipped to a slanted tile.
        void slant_gradient(RECT r, COLORREF from, COLORREF to, int lean = skew) const {
            const POINT points[4]{{r.left + lean, r.top}, {r.right, r.top}, {r.right - lean, r.bottom}, {r.left, r.bottom}};
            const auto region = CreatePolygonRgn(points, 4, WINDING);
            SelectClipRgn(dc, region);
            const int width = (std::max)(1, static_cast<int>(r.right - r.left));
            for (int x = r.left; x < r.right; x += 2)
                fill({x, r.top, x + 2, r.bottom}, mix(from, to, static_cast<double>(x - r.left) / width));
            SelectClipRgn(dc, nullptr);
            DeleteObject(region);
        }
        void gradient(RECT r, COLORREF from, COLORREF to) const {
            const int width = (std::max)(1, static_cast<int>(r.right - r.left));
            for (int x = r.left; x < r.right; x += 2)
                fill({x, r.top, (std::min)(x + 2, static_cast<int>(r.right)), r.bottom},
                     mix(from, to, static_cast<double>(x - r.left) / width));
        }
        void round(RECT rect, COLORREF color, int radius) const {
            SetDCBrushColor(dc, color);
            SetDCPenColor(dc, color);
            const auto old_brush = SelectObject(dc, GetStockObject(DC_BRUSH));
            const auto old_pen = SelectObject(dc, GetStockObject(DC_PEN));
            RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, radius, radius);
            SelectObject(dc, old_pen);
            SelectObject(dc, old_brush);
        }
        void text(const std::wstring& value, RECT rect, HFONT font, COLORREF color, UINT format) const {
            const auto old = SelectObject(dc, font);
            SetTextColor(dc, color);
            DrawTextW(dc, value.c_str(), static_cast<int>(value.size()), &rect, format | DT_NOPREFIX | DT_SINGLELINE);
            SelectObject(dc, old);
        }
    };

    struct Font {
        HFONT handle;
        Font(int size, int weight, bool italic, const wchar_t* face = L"Segoe UI")
            : handle(CreateFontW(-size, 0, 0, 0, weight, italic ? TRUE : FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, face)) {
            if (!handle) throw std::runtime_error("VR menu font unavailable");
        }
        ~Font() { DeleteObject(handle); }
        Font(const Font&) = delete;
        Font& operator=(const Font&) = delete;
    };

    [[nodiscard]] static std::wstring upper(std::wstring value) {
        if (!value.empty()) CharUpperBuffW(value.data(), static_cast<DWORD>(value.size()));
        return value;
    }

    [[nodiscard]] bool hovering(Target target, int index) const {
        return hover_ && hover_->first == target && hover_->second == index;
    }

    [[nodiscard]] std::vector<std::uint32_t> rasterize() const {
        constexpr COLORREF text = RGB(250, 248, 252), dim = RGB(170, 162, 190), value_color = RGB(255, 150, 196);
        constexpr COLORREF tile = RGB(34, 30, 50), tile_hover = RGB(58, 46, 84), row_color = RGB(26, 23, 40);
        constexpr COLORREF row_hover = RGB(38, 32, 58), track_color = RGB(58, 52, 80);
        Canvas canvas(panel_width, panel_height);
        const Font title(40, FW_BLACK, true), tab(25, FW_BOLD, true), label(25, FW_SEMIBOLD, false);
        const Font value_font(25, FW_BOLD, true), button(25, FW_BOLD, true), small_font(20, FW_SEMIBOLD, true);

        // Background: dark violet with faint diagonal racing stripes.
        canvas.fill({0, 0, panel_width, panel_height}, RGB(16, 14, 26));
        for (int x = -static_cast<int>(panel_height); x < static_cast<int>(panel_width); x += 36) {
            const POINT stripe[4]{{x, panel_height}, {x + 12, panel_height},
                                  {x + 12 + static_cast<int>(panel_height) / 2, 0}, {x + static_cast<int>(panel_height) / 2, 0}};
            canvas.polygon(stripe, 4, RGB(20, 18, 32));
        }

        // Header with a slanted gradient badge behind the title.
        canvas.fill({0, 0, panel_width, title_height}, RGB(12, 10, 20));
        canvas.slant_gradient({-20, 0, 430, title_height}, pink, orange, 26);
        canvas.text(L"CHEEKYRENDER", {24, 0, 420, title_height}, title.handle, text, DT_VCENTER | DT_LEFT);
        canvas.gradient({0, title_height - 4, panel_width, title_height}, pink, orange);
        const RECT recenter{740, 14, 920, 62}, close{940, 14, 1004, 62};
        if (hovering(Target::recenter, 0)) canvas.slant_gradient(recenter, pink, orange);
        else canvas.slant(recenter, tile);
        canvas.text(L"RECENTER", recenter, button.handle, text, DT_VCENTER | DT_CENTER);
        canvas.slant(close, hovering(Target::close, 0) ? RGB(220, 40, 70) : tile);
        canvas.text(L"\u2715", close, button.handle, text, DT_VCENTER | DT_CENTER);

        // Section tiles.
        const auto& all = sections();
        for (int i = 0; i < static_cast<int>(all.size()); ++i) {
            const RECT rect{16, row_top + i * 72, 284, row_top + i * 72 + 62};
            if (i == section_) canvas.slant_gradient(rect, pink, orange);
            else canvas.slant(rect, hovering(Target::tab, i) ? tile_hover : tile);
            canvas.text(upper(all[static_cast<std::size_t>(i)].name), {rect.left + 26, rect.top, rect.right - 10, rect.bottom},
                        tab.handle, text, DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
            if (i == section_)
                canvas.text(L"\u25B6", {rect.right - 44, rect.top, rect.right - 16, rect.bottom}, small_font.handle, text,
                            DT_VCENTER | DT_CENTER);
        }

        // Rows.
        const auto& items = all[static_cast<std::size_t>(section_)].items;
        for (int i = 0; i < static_cast<int>(items.size()); ++i) {
            const auto& item = items[static_cast<std::size_t>(i)];
            const auto row = row_rect(i);
            const bool hot = hover_row_ == i;
            canvas.fill(row, hot ? row_hover : row_color);
            canvas.fill({row.left, row.top, row.left + 5, row.bottom}, hot ? pink : RGB(70, 50, 96));
            switch (item.kind) {
            case Kind::slider: {
                const double value = number(item);
                wchar_t formatted[48]{};
                std::swprintf(formatted, 48, L"%.*f", decimals(item.step), value);
                canvas.text(item.title, {row.left + 18, row.top + 4, row.right - 220, row.top + 40}, label.handle, text,
                            DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
                canvas.text(formatted, {row.right - 220, row.top + 4, row.right - 14, row.top + 40}, value_font.handle,
                            value_color, DT_VCENTER | DT_RIGHT);
                const auto track = track_rect(i);
                canvas.slant(track, track_color, 6);
                const double t = (value - item.min) / (item.max - item.min);
                const int knob = track.left + static_cast<int>(std::lround(t * (track.right - track.left)));
                if (knob > track.left + 8)
                    canvas.slant_gradient({track.left, track.top, knob, track.bottom}, pink, orange, 6);
                const bool active = drag_ == i || hovering(Target::track, i);
                const int half = active ? 15 : 12, mid = (track.top + track.bottom) / 2;
                canvas.slant({knob - half, mid - half - 2, knob + half, mid + half + 2}, active ? pink : RGB(255, 255, 255), 6);
                canvas.slant({knob - half + 4, mid - half + 2, knob + half - 4, mid + half - 2}, RGB(255, 255, 255), 5);
                const RECT minus{row.right - 104, row.top + 34, row.right - 58, row.bottom - 4};
                const RECT plus{row.right - 50, row.top + 34, row.right - 4, row.bottom - 4};
                canvas.slant(minus, hovering(Target::minus, i) ? pink : tile, 8);
                canvas.slant(plus, hovering(Target::plus, i) ? pink : tile, 8);
                canvas.text(L"\u2212", minus, button.handle, text, DT_VCENTER | DT_CENTER);
                canvas.text(L"+", plus, button.handle, text, DT_VCENTER | DT_CENTER);
                break;
            }
            case Kind::toggle: {
                const bool on = flag(item);
                canvas.text(item.title, {row.left + 18, row.top, row.right - 150, row.bottom}, label.handle, text,
                            DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
                const RECT box{row.right - 136, row.top + 14, row.right - 14, row.bottom - 14};
                if (on) canvas.slant_gradient(box, pink, orange, 10);
                else canvas.slant(box, track_color, 10);
                canvas.text(on ? L"ON" : L"OFF", box, button.handle, on ? text : dim, DT_VCENTER | DT_CENTER);
                break;
            }
            case Kind::radio: {
                const bool on = option_index(item) == static_cast<std::size_t>(item.min);
                canvas.text(item.title, {row.left + 18, row.top, row.right - 190, row.bottom}, label.handle, text,
                            DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
                const RECT box{row.right - 176, row.top + 14, row.right - 14, row.bottom - 14};
                if (on) canvas.slant_gradient(box, pink, orange, 10);
                else canvas.slant(box, hovering(Target::radio, i) ? tile_hover : track_color, 10);
                canvas.text(on ? L"ACTIVE" : L"SELECT", box, button.handle, on ? text : dim, DT_VCENTER | DT_CENTER);
                break;
            }
            case Kind::option: {
                const auto& options = options_for(item.key);
                canvas.text(item.title, {row.left + 18, row.top, row.right - 300, row.bottom}, label.handle, text,
                            DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
                const RECT box{row.right - 280, row.top + 10, row.right - 4, row.bottom - 6};
                if (hovering(Target::option, i)) canvas.slant_gradient(box, pink, orange, 10);
                else canvas.slant(box, tile, 10);
                canvas.text(options.empty() ? std::wstring{} : upper(options[option_index(item)].label) + L"  \u25B6",
                            box, button.handle, text, DT_VCENTER | DT_CENTER);
                break;
            }
            }
        }

        canvas.fill({0, footer_top, panel_width, panel_height}, RGB(12, 10, 20));
        canvas.gradient({0, footer_top, panel_width, footer_top + 3}, pink, orange);
        const std::wstring status = connected_
            ? L"` / ~ KEY OR ESC CLOSES   \u25C6   WHEEL OR \u2212/+ FOR FINE STEPS   \u25C6   SAVED TO LAUNCHER"
            : L"LAUNCHER NOT RUNNING \u2014 CHANGES ARE NOT APPLIED. START CHEEKYRENDER ON THE DESKTOP.";
        canvas.text(status, {24, footer_top + 3, panel_width - 24, panel_height}, small_font.handle,
                    connected_ ? dim : orange, DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);

        GdiFlush();
        const auto* source = static_cast<const std::uint32_t*>(canvas.pixels);
        std::vector<std::uint32_t> pixels(source, source + static_cast<std::size_t>(panel_width) * panel_height);
        for (auto& pixel : pixels) pixel |= 0xFF000000U;
        return pixels;
    }

    // White arrow with black outline; hotspot at the top-left pixel.
    [[nodiscard]] static std::vector<std::uint32_t> cursor_pixels() {
        constexpr float scale = 58.0F, outer = 0.022F, inner = 0.045F;
        constexpr float points[7][2]{{0.00F, 0.00F}, {0.00F, 0.80F}, {0.19F, 0.62F}, {0.32F, 0.92F},
                                     {0.44F, 0.87F}, {0.31F, 0.58F}, {0.56F, 0.58F}};
        const auto sample = [&](float px, float py, bool& inside_fill) {
            const float x = px / scale - 0.03F, y = py / scale - 0.03F;
            bool inside = false;
            float distance = 1.0e6F;
            for (int i = 0, j = 6; i < 7; j = i++) {
                const float ax = points[i][0], ay = points[i][1], bx = points[j][0], by = points[j][1];
                if ((ay > y) != (by > y) && x < (bx - ax) * (y - ay) / (by - ay) + ax) inside = !inside;
                const float ex = bx - ax, ey = by - ay;
                const float h = std::clamp(((x - ax) * ex + (y - ay) * ey) / (ex * ex + ey * ey), 0.0F, 1.0F);
                const float dx = x - ax - ex * h, dy = y - ay - ey * h;
                distance = (std::min)(distance, std::sqrt(dx * dx + dy * dy));
            }
            inside_fill = inside && distance > inner;
            return inside || distance <= outer;
        };
        std::vector<std::uint32_t> pixels(static_cast<std::size_t>(cursor_size) * cursor_size, 0U);
        for (UINT y = 0; y < cursor_size; ++y) {
            for (UINT x = 0; x < cursor_size; ++x) {
                int covered = 0, white = 0;
                for (int sy = 0; sy < 4; ++sy) {
                    for (int sx = 0; sx < 4; ++sx) {
                        bool fill = false;
                        if (sample(static_cast<float>(x) + (static_cast<float>(sx) + 0.5F) / 4.0F,
                                   static_cast<float>(y) + (static_cast<float>(sy) + 0.5F) / 4.0F, fill)) {
                            ++covered;
                            if (fill) ++white;
                        }
                    }
                }
                if (covered == 0) continue;
                const auto alpha = static_cast<std::uint32_t>(covered * 255 / 16);
                const auto gray = static_cast<std::uint32_t>(white * 255 / covered);
                pixels[static_cast<std::size_t>(y) * cursor_size + x] = (alpha << 24U) | (gray << 16U) | (gray << 8U) | gray;
            }
        }
        return pixels;
    }

    MenuInput input_;
    SettingsSender sender_;
    std::unique_ptr<QuadImage> panel_, cursor_;
    XrCompositionLayerQuad panel_layer_{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerQuad cursor_layer_{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrPosef pose_{{0.0F, 0.0F, 0.0F, 1.0F}, {0.0F, 0.0F, -1.0F}};
    std::array<float, 3> right_{1.0F, 0.0F, 0.0F};
    bool pose_valid_{};
    std::uint64_t open_generation_{};
    std::map<std::wstring, std::wstring> values_;
    int section_{};
    std::optional<int> drag_;
    Target pressed_{Target::none};
    std::optional<std::pair<Target, int>> hover_;
    std::optional<int> hover_row_;
    int wheel_remainder_{};
    bool dirty_{true};
    bool connected_{true};
    std::uint64_t next_connection_check_ms_{};
    std::atomic<bool> recenter_{false};
};

}  // namespace xrfb::openxr_host::mod_menu

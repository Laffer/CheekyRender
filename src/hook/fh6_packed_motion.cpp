#include "fh6_packed_motion.hpp"
#include "fh6_optional_history_bindings.hpp"
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string_view>

namespace xrfb::fh6::packed_motion {
namespace {
using Microsoft::WRL::ComPtr;
using Owner = view_history::GuideOwnership;
using Velocity = void (__fastcall*)(void*, void*, void*);
struct ResourceState {
    ID3D12GraphicsCommandList* commands{};
    D3D12_RESOURCE_STATES state{};
    bool known{};
};
struct Guide {
    ComPtr<ID3D12Resource> resource;
    Owner owner{};
    std::uintptr_t native_srv{};
    std::array<ResourceState, 8> states{};
    bool produced{};
};
Guide guide;
std::mutex mutex;
std::atomic<ID3D12Resource*> interested{};
std::atomic<bool> observing_barriers{};
std::atomic<bool> installed{}, stopped{};
namespace binding = optional_history_bindings::motion;
binding::Addresses bindings{};
std::atomic<bool> profile_restart_required{};
bool attempted{};
Velocity original{};

bool read(const std::uintptr_t address, void* output, const std::size_t size) noexcept {
    if (!address) return false;
    __try { std::memcpy(output, reinterpret_cast<const void*>(address), size); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
template<class T> T value(const std::uintptr_t address) noexcept {
    T result{}; static_cast<void>(read(address, &result, sizeof(result))); return result;
}
bool eligible(const Owner& owner) noexcept {
    return owner.camera.found && owner.camera.token.valid && owner.generation &&
        owner.interval == view_history::MotionInterval::same_eye && !owner.reset;
}
bool same(const Owner& a, const Owner& b) noexcept {
    return eligible(a) && eligible(b) && a.generation == b.generation &&
        a.camera.token.pointer == b.camera.token.pointer && a.camera.token.index == b.camera.token.index &&
        a.camera.render_id == b.camera.render_id && a.camera.camera_sequence == b.camera.camera_sequence &&
        a.camera.eye == b.camera.eye;
}

// E7AF70 acquires the native TextureNode reference and ready-reader lease.
// Its +128 backend owns the handle used by F2D620 to call ID3D12Resource::GetDesc.
// Keep the lease while resolving/AddRef'ing that COM resource; release all
// native owning references here on the producer thread, never on the host.
struct NativeLease { std::uintptr_t vtable{}, node{}, payload{}; };
using Acquire = NativeLease* (__fastcall*)(NativeLease*, void*, bool);
using NativeCall = void (__fastcall*)(void*);
__declspec(guard(nocf)) bool acquire_resource(ID3D12Resource** output, std::uintptr_t* srv) noexcept {
    NativeLease lease{};
    bool success{};
    __try {
        const auto begin = value<std::uintptr_t>(bindings[binding::vector_begin]);
        const auto end = value<std::uintptr_t>(bindings[binding::vector_end]);
        if (begin && end >= begin && end - begin >= 32 && end - begin <= 256 && (end - begin) % 16 == 0) {
            reinterpret_cast<Acquire>(bindings[binding::lease])(&lease, reinterpret_cast<void*>(begin + 16), false);
            if (lease.node && lease.payload == lease.node + 0x128) {
                const auto first = value<std::uint32_t>(lease.payload + 0x1C);
                const auto second = value<std::uint32_t>(lease.payload + 0x20);
                const auto table = value<std::uintptr_t>(bindings[binding::registry]);
                // Placed/special native handles (first != 0) use a different
                // registry and cannot be interpreted as this COM-pointer table.
                if (!first && second && table) {
                    auto* resource = value<ID3D12Resource*>(table + (second & 0xFFFFFU) * 8ULL);
                    const auto native_srv = value<std::uintptr_t>(lease.payload + 0x28);
                    if (resource && native_srv && SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(output)))) {
                        *srv = native_srv; success = true;
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { success = false; }
    __try {
        if (lease.node) {
            if (lease.payload) reinterpret_cast<NativeCall>(bindings[binding::reader_release])(reinterpret_cast<void*>(lease.node));
            const auto table = value<std::uintptr_t>(lease.node);
            const auto release = value<std::uintptr_t>(table + 0x18);
            if (release) reinterpret_cast<NativeCall>(release)(reinterpret_cast<void*>(lease.node));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { success = false; }
    return success;
}
bool shader_matches(const std::uintptr_t presentation, const std::uintptr_t native_srv) noexcept {
    const auto processor = value<std::uintptr_t>(presentation + 0x40 + 4 * 8);
    const auto shader = value<std::uintptr_t>(processor + 0x2C0);
    const auto shader_bindings = value<std::uintptr_t>(processor + 0x30);
    if (!processor || !shader || !shader_bindings ||
        value<std::uintptr_t>(shader_bindings + 0x40) != native_srv) return false; // Actual t2 binding.
    std::array<float, 16> actual_view{}, actual_projection{}, view{}, projection{};
    if (!read(shader + 0x140, actual_view.data(), 64) || !read(shader + 0x180, actual_projection.data(), 64) ||
        !read(bindings[binding::sampler] + 0x260, view.data(), 64) ||
        !read(bindings[binding::sampler] + 0x2E0, projection.data(), 64)) return false;
    for (std::size_t row{}; row < 4; ++row) for (std::size_t col{}; col < 4; ++col) {
        const auto i = row * 4 + col, j = col * 4 + row;
        const auto tolerance = col == 3 && row < 3 ? 0.001F : 0.000001F;
        if (!std::isfinite(actual_view[i]) || !std::isfinite(actual_projection[i]) ||
            !std::isfinite(view[j]) || !std::isfinite(projection[j]) ||
            std::abs(actual_view[i] - view[j]) > tolerance ||
            std::abs(actual_projection[i] - projection[j]) > 0.000001F) return false;
    }
    return true;
}
__declspec(guard(nocf)) void __fastcall velocity_hook(void* self, void* context, void* view_data) {
    const auto presentation = reinterpret_cast<std::uintptr_t>(self);
    const auto operation = value<std::uint32_t>(reinterpret_cast<std::uintptr_t>(view_data) + 0x468);
    auto owner = installed.load(std::memory_order_acquire) && !stopped.load(std::memory_order_acquire) && operation == 4
        ? view_history::presentation_history(presentation) : Owner{};
    ComPtr<ID3D12Resource> resource;
    std::uintptr_t srv{};
    bool candidate = eligible(owner) && acquire_resource(resource.GetAddressOf(), &srv);
    if (candidate) {
        const auto desc = resource->GetDesc();
        candidate = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.SampleDesc.Count == 1 &&
            desc.DepthOrArraySize == 1 && desc.MipLevels == 1 &&
            (desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM || desc.Format == DXGI_FORMAT_R16G16B16A16_UNORM ||
             desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || desc.Format == DXGI_FORMAT_R32G32B32A32_FLOAT);
    }
    if (candidate) {
        std::lock_guard lock{mutex};
        guide = {}; guide.resource = resource; guide.owner = owner; guide.native_srv = srv;
        interested.store(observing_barriers.load(std::memory_order_relaxed) ? resource.Get() : nullptr,
                         std::memory_order_release);
    } else if (operation == 4) {
        std::lock_guard lock{mutex};
        interested.store(nullptr, std::memory_order_release); guide = {};
    }
    // Never hold either the history lock or our state lock across the renderer.
    original(self, context, view_data);
    if (candidate) {
        const auto after = view_history::presentation_history(presentation);
        const bool valid = same(owner, after) && shader_matches(presentation, srv);
        std::lock_guard lock{mutex};
        if (same(owner, guide.owner) && guide.resource.Get() == resource.Get()) guide.produced = valid;
    }
}
void observe_barriers(ID3D12GraphicsCommandList* commands, UINT count,
                      const D3D12_RESOURCE_BARRIER* values) noexcept {
    if (auto* resource = interested.load(std::memory_order_acquire); resource && values) {
        for (UINT i{}; i < count; ++i) {
            const auto& barrier = values[i];
            if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || barrier.Transition.pResource != resource) continue;
            std::lock_guard lock{mutex};
            if (guide.resource.Get() != resource) continue;
            ResourceState* record{};
            for (auto& state : guide.states) {
                if (state.commands == commands) { record = &state; break; }
                if (!state.commands && !record) record = &state;
            }
            if (!record) { guide.produced = false; continue; }
            const bool whole = barrier.Transition.Subresource == 0 ||
                               barrier.Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            const bool finished = barrier.Flags == D3D12_RESOURCE_BARRIER_FLAG_NONE ||
                                  barrier.Flags == D3D12_RESOURCE_BARRIER_FLAG_END_ONLY;
            *record = {commands, barrier.Transition.StateAfter, whole && finished};
        }
    }
}
bool exchange(void** slot, void* expected, void* replacement) noexcept {
    DWORD protection{};
    if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection)) return false;
    const auto previous = InterlockedCompareExchangePointer(slot, replacement, expected);
    DWORD ignored{}; static_cast<void>(VirtualProtect(slot, sizeof(*slot), protection, &ignored));
    return previous == expected;
}
bool supported(const dlss::LogSink log, const bool startup = true) {
    const auto found = optional_history_bindings::resolve(
        L"fh6-packed-motion-profile.ini", "Packed motion", binding::locations,
        [log](const history_scan::Image& img, const binding::Addresses& addresses) {
            return binding::validate(img,addresses,log);
        }, binding::discover, log, profile_restart_required, startup);
    if (!found) return false;
    bindings = *found;
    return true;
}

} // namespace
bool active() noexcept {
    return installed.load(std::memory_order_acquire) && !stopped.load(std::memory_order_acquire);
}
bool restart_required() noexcept { return profile_restart_required.load(std::memory_order_acquire); }
void retry_discovery(const dlss::LogSink log) noexcept {
    if (active() || restart_required()) return;
    try { static_cast<void>(supported(log, false)); }
    catch (...) { if (log) log("Packed motion discovery failed; native hooks remain disabled"); }
}
void start(const dlss::LogSink log) noexcept {
    if (attempted) return; attempted = true;
    try {
        if (!supported(log)) {
            if (log && !restart_required()) log("AFW packed motion import unavailable: native binding discovery incomplete; VR remains enabled");
            return;
        }
    } catch (...) {
        if (log) log("Packed motion discovery failed; native hooks remain disabled");
        return;
    }
    original = reinterpret_cast<Velocity>(bindings[binding::velocity]);
    if (!exchange(reinterpret_cast<void**>(bindings[binding::velocity_slot]), reinterpret_cast<void*>(original),
                  reinterpret_cast<void*>(&velocity_hook))) return;
    installed.store(true, std::memory_order_release);
    if (log) log("AFW packed motion producer installed; exact main-view ownership and command-list state required");
}
void stop() noexcept {
    stopped.store(true, std::memory_order_release);
    interested.store(nullptr, std::memory_order_release);
}
void enable_barrier_observation() noexcept {
    if (!installed.load(std::memory_order_acquire) || stopped.load(std::memory_order_acquire) ||
        observing_barriers.exchange(true, std::memory_order_acq_rel)) return;
    // Arm at the same AFW contract boundary as the former hook installer.
    // AFR runs that never request this guide retain the empty observer path.
    std::lock_guard lock{mutex};
    interested.store(guide.resource.Get(), std::memory_order_release);
}
void on_barriers(ID3D12GraphicsCommandList* commands, UINT count,
                 const D3D12_RESOURCE_BARRIER* values) noexcept {
    // Observe through the single command-list owner. Replacing slot 26 here
    // would make a refreshed shadow hook and this tracker forward in a cycle.
    observe_barriers(commands, count, values);
}
bool capture(ID3D12GraphicsCommandList* commands, const Owner owner, Capture& output) noexcept {
    output = {};
    if (!eligible(owner) || stopped.load(std::memory_order_acquire)) return false;
    std::lock_guard lock{mutex};
    if (!guide.produced || !same(owner, guide.owner) || !guide.resource) return false;
    for (const auto& state : guide.states) if (state.commands == commands && state.known) {
        // No queue-order guesses, COMMON promotion guesses or guessed native
        // resource states. Only a completed transition recorded on this list.
        const auto read_states = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        if ((state.state & read_states) == 0 || (state.state & ~read_states) != 0) return false;
        output = {guide.resource, state.state, owner}; return true;
    }
    return false;
}
#if XRFB_NATIVE_HISTORY_TRACE
void* installed_velocity_hook() noexcept {
    return installed.load(std::memory_order_acquire) && !stopped.load(std::memory_order_acquire)
        ? reinterpret_cast<void*>(&velocity_hook) : nullptr;
}
#endif
} // namespace xrfb::fh6::packed_motion

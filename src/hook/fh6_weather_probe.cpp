#include "fh6_weather_probe.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <intrin.h>

namespace xrfb::fh6 {

namespace {

constexpr std::size_t supported_module_size = 0x0B36E000U;
constexpr std::size_t singleton_slot_rva = 0x0A897188U;
constexpr std::size_t selector_thunk_rva = 0x0231B0B0U;
constexpr std::size_t refresh_target_rva = 0x03867C70U;
constexpr std::size_t singleton_accessor_rva = 0x02FDDE10U;
constexpr std::size_t evaluator_rva = 0x027945C0U;
constexpr std::size_t service_method_slot = 0x288U / sizeof(void*);
constexpr std::size_t cloned_vtable_bytes = 0x1000U;
constexpr std::size_t evaluator_patch_bytes = 15U;
constexpr std::size_t absolute_jump_bytes = 12U;
// The first live build reached the evaluator and crashed before the hook body
// produced a capture.  Keep the implementation for offline inspection, but
// do not patch FH6 code until the entry mechanism is replaced or isolated in
// a dedicated test build.
constexpr bool evaluator_capture_enabled = false;
constexpr std::int32_t singleton_displacement = 0x078B9371;

static_assert(
    static_cast<std::int64_t>(singleton_accessor_rva) + 7 +
        singleton_displacement ==
    static_cast<std::int64_t>(singleton_slot_rva)
);

constexpr std::array<std::uint8_t, 8> expected_selector_thunk{
    0x8B, 0x49, 0x08, 0xE9, 0xB8, 0xCB, 0x54, 0x01,
};
constexpr std::array<std::uint8_t, 16> expected_refresh_target{
    0x85, 0xC9, 0x74, 0x57, 0x53, 0x48, 0x83, 0xEC,
    0x60, 0x8B, 0xD9, 0xE8, 0x90, 0x61, 0x77, 0xFF,
};
constexpr std::array<std::uint8_t, 8> expected_singleton_accessor{
    0x48, 0x8B, 0x05, 0x71, 0x93, 0x8B, 0x07, 0xC3,
};
constexpr std::array<std::uint8_t, evaluator_patch_bytes> expected_evaluator{
    0x48, 0x8B, 0xC4,
    0x48, 0x89, 0x58, 0x20,
    0x48, 0x89, 0x50, 0x10,
    0x48, 0x89, 0x48, 0x08,
};

using WeatherServiceMethod = std::uintptr_t (__fastcall*)(
    void* service,
    std::uint32_t selector,
    void* first_output,
    void* second_output,
    std::uintptr_t flags
);

// RealtimeSky's authored-state evaluator.  Positional argument four is a
// float and therefore arrives in xmm3; the remaining unknown stack arguments
// are intentionally forwarded as pointer-sized bit patterns.  The function
// reads only the low 32 bits where an argument is actually a float or integer.
using WeatherEvaluator = void (__fastcall*)(
    void* destination,
    void* secondary_configuration,
    void* primary_source,
    float time,
    std::uintptr_t argument5,
    std::uintptr_t argument6,
    std::uintptr_t argument7,
    std::uintptr_t argument8,
    std::uintptr_t argument9,
    std::uintptr_t argument10,
    std::uintptr_t argument11,
    std::uintptr_t argument12,
    std::uintptr_t argument13,
    std::uintptr_t argument14,
    std::uintptr_t argument15,
    std::uintptr_t argument16
);

struct EvaluatorObservation {
    void* destination{};
    std::uintptr_t signature{};
    std::uint64_t calls{};
};

std::atomic<LogSink> active_log_sink{};
std::atomic<WeatherServiceMethod> original_service_method{};
std::atomic<WeatherEvaluator> original_evaluator{};
std::atomic<std::byte*> active_game_base{};
std::atomic<std::uint64_t> observed_call_count{};
std::atomic<std::uint64_t> evaluator_call_count{};
std::atomic<HANDLE> stop_event{};
std::atomic<bool> worker_started{};
SRWLOCK hook_lock = SRWLOCK_INIT;
void* hooked_service{};
void** original_vtable{};
void** cloned_vtable{};
void** clone_allocation{};
SRWLOCK evaluator_hook_lock = SRWLOCK_INIT;
SRWLOCK evaluator_observation_lock = SRWLOCK_INIT;
std::byte* evaluator_target{};
void* evaluator_trampoline{};
std::array<std::uint8_t, evaluator_patch_bytes> saved_evaluator_bytes{};
std::array<std::uint8_t, evaluator_patch_bytes> installed_evaluator_patch{};
std::array<EvaluatorObservation, 16> evaluator_observations{};

void emit(const char* const format, ...) noexcept {
    const auto sink = active_log_sink.load(std::memory_order_acquire);
    if (sink == nullptr) {
        return;
    }
    std::array<char, 768> message{};
    va_list arguments;
    va_start(arguments, format);
    _vsnprintf_s(
        message.data(),
        message.size(),
        _TRUNCATE,
        format,
        arguments
    );
    va_end(arguments);
    sink(message.data());
}

[[nodiscard]] bool readable_range(
    const void* const address,
    const std::size_t bytes
) noexcept {
    if (address == nullptr || bytes == 0U) {
        return false;
    }
    MEMORY_BASIC_INFORMATION region{};
    if (VirtualQuery(address, &region, sizeof(region)) != sizeof(region) ||
        region.State != MEM_COMMIT ||
        (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0U) {
        return false;
    }
    const auto begin = reinterpret_cast<std::uintptr_t>(address);
    const auto region_begin = reinterpret_cast<std::uintptr_t>(
        region.BaseAddress
    );
    return begin >= region_begin &&
        bytes <= region.RegionSize - (begin - region_begin);
}

[[nodiscard]] bool executable_address(const void* const address) noexcept {
    MEMORY_BASIC_INFORMATION region{};
    if (address == nullptr ||
        VirtualQuery(address, &region, sizeof(region)) != sizeof(region) ||
        region.State != MEM_COMMIT ||
        (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0U) {
        return false;
    }
    switch (region.Protect & 0xFFU) {
    case PAGE_EXECUTE:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] std::size_t image_size(HMODULE const module) noexcept {
    if (module == nullptr) {
        return 0U;
    }
    const auto* const base = reinterpret_cast<const std::byte*>(module);
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
        return 0U;
    }
    const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
        base + dos->e_lfanew
    );
    if (headers->Signature != IMAGE_NT_SIGNATURE ||
        headers->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return 0U;
    }
    return headers->OptionalHeader.SizeOfImage;
}

template <std::size_t Size>
[[nodiscard]] bool bytes_equal(
    const std::byte* const base,
    const std::size_t rva,
    const std::array<std::uint8_t, Size>& expected
) noexcept {
    return readable_range(base + rva, expected.size()) &&
        std::memcmp(base + rva, expected.data(), expected.size()) == 0;
}

enum class ImageCheck {
    supported,
    missing_base,
    image_size,
    selector_thunk,
    refresh_target,
    singleton_accessor,
    singleton_slot,
    evaluator,
};

[[nodiscard]] const char* image_check_name(const ImageCheck check) noexcept {
    switch (check) {
    case ImageCheck::supported:
        return "supported";
    case ImageCheck::missing_base:
        return "missing-base";
    case ImageCheck::image_size:
        return "image-size";
    case ImageCheck::selector_thunk:
        return "selector-thunk";
    case ImageCheck::refresh_target:
        return "refresh-target";
    case ImageCheck::singleton_accessor:
        return "singleton-accessor";
    case ImageCheck::singleton_slot:
        return "singleton-slot";
    case ImageCheck::evaluator:
        return "evaluator";
    }
    return "unknown";
}

[[nodiscard]] ImageCheck check_supported_image(
    std::byte* const base
) noexcept {
    if (base == nullptr) {
        return ImageCheck::missing_base;
    }
    if (image_size(reinterpret_cast<HMODULE>(base)) != supported_module_size) {
        return ImageCheck::image_size;
    }
    if (!bytes_equal(base, selector_thunk_rva, expected_selector_thunk)) {
        return ImageCheck::selector_thunk;
    }
    if (!bytes_equal(base, refresh_target_rva, expected_refresh_target)) {
        return ImageCheck::refresh_target;
    }
    if (!bytes_equal(
            base,
            singleton_accessor_rva,
            expected_singleton_accessor
        )) {
        return ImageCheck::singleton_accessor;
    }
    if (!bytes_equal(base, evaluator_rva, expected_evaluator)) {
        return ImageCheck::evaluator;
    }

    std::int32_t displacement{};
    std::memcpy(
        &displacement,
        base + singleton_accessor_rva + 3U,
        sizeof(displacement)
    );
    const auto resolved_rva = static_cast<std::int64_t>(
        singleton_accessor_rva
    ) + 7 + displacement;
    return resolved_rva == static_cast<std::int64_t>(singleton_slot_rva)
        ? ImageCheck::supported
        : ImageCheck::singleton_slot;
}

template <std::size_t Size>
[[nodiscard]] bool snapshot_bytes(
    const void* const source,
    std::array<std::uint8_t, Size>& bytes
) noexcept {
    if (!readable_range(source, bytes.size())) {
        return false;
    }
    std::memcpy(bytes.data(), source, bytes.size());
    return true;
}

template <std::size_t Size>
void encode_hex(
    const std::array<std::uint8_t, Size>& bytes,
    std::array<char, Size * 2U + 1U>& text
) noexcept {
    constexpr char digits[] = "0123456789ABCDEF";
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        text[index * 2U] = digits[bytes[index] >> 4U];
        text[index * 2U + 1U] = digits[bytes[index] & 0x0FU];
    }
    text[Size * 2U] = '\0';
}

struct GameStringSnapshot {
    std::array<char, 96> text{};
    std::size_t length{};
    bool readable{};
};

[[nodiscard]] GameStringSnapshot snapshot_game_string(
    const void* const object
) noexcept {
    GameStringSnapshot snapshot{};
    if (!readable_range(object, 0x20U)) {
        return snapshot;
    }
    const auto* const bytes = static_cast<const std::byte*>(object);
    std::uint64_t length{};
    std::uint64_t capacity{};
    std::memcpy(&length, bytes + 0x10U, sizeof(length));
    std::memcpy(&capacity, bytes + 0x18U, sizeof(capacity));
    if (length > 0x10000U || capacity < length) {
        return snapshot;
    }
    const char* source{};
    if (capacity <= 15U) {
        source = reinterpret_cast<const char*>(object);
    } else {
        std::memcpy(&source, object, sizeof(source));
    }
    if (source == nullptr || !readable_range(source, length + 1U)) {
        return snapshot;
    }
    snapshot.length = static_cast<std::size_t>(std::min<std::uint64_t>(
        length,
        snapshot.text.size() - 1U
    ));
    std::memcpy(snapshot.text.data(), source, snapshot.length);
    snapshot.text[snapshot.length] = '\0';
    snapshot.readable = true;
    return snapshot;
}

[[nodiscard]] std::uintptr_t hash_bytes(
    std::uintptr_t hash,
    const void* const data,
    const std::size_t bytes
) noexcept {
    constexpr std::uintptr_t fnv_prime = sizeof(std::uintptr_t) == 8U
        ? static_cast<std::uintptr_t>(1099511628211ULL)
        : static_cast<std::uintptr_t>(16777619U);
    const auto* const values = static_cast<const std::uint8_t*>(data);
    for (std::size_t index{}; index < bytes; ++index) {
        hash ^= values[index];
        hash *= fnv_prime;
    }
    return hash;
}

[[nodiscard]] bool should_emit_evaluator_observation(
    void* const destination,
    const std::uintptr_t signature
) noexcept {
    bool emit_now{};
    AcquireSRWLockExclusive(&evaluator_observation_lock);
    EvaluatorObservation* free_slot{};
    EvaluatorObservation* observation{};
    for (auto& candidate : evaluator_observations) {
        if (candidate.destination == destination) {
            observation = &candidate;
            break;
        }
        if (free_slot == nullptr && candidate.destination == nullptr) {
            free_slot = &candidate;
        }
    }
    if (observation == nullptr) {
        observation = free_slot != nullptr
            ? free_slot
            : &evaluator_observations[
                reinterpret_cast<std::uintptr_t>(destination) %
                evaluator_observations.size()
            ];
        *observation = EvaluatorObservation{destination, signature, 0U};
        emit_now = true;
    }
    ++observation->calls;
    if (observation->signature != signature) {
        observation->signature = signature;
        emit_now = true;
    }
    if (observation->calls % 600U == 0U) {
        emit_now = true;
    }
    ReleaseSRWLockExclusive(&evaluator_observation_lock);
    return emit_now;
}

struct OverlaySnapshot {
    std::array<char, 1024> text{};
    std::uintptr_t signature{};
    std::size_t count{};
};

[[nodiscard]] OverlaySnapshot snapshot_overlays(
    const void* const vector_object
) noexcept {
    constexpr std::size_t record_bytes = 0x28U;
    constexpr std::size_t maximum_records = 16U;
    OverlaySnapshot snapshot{};
    snapshot.signature = sizeof(std::uintptr_t) == 8U
        ? static_cast<std::uintptr_t>(14695981039346656037ULL)
        : static_cast<std::uintptr_t>(2166136261U);
    if (!readable_range(vector_object, 3U * sizeof(void*))) {
        std::snprintf(snapshot.text.data(), snapshot.text.size(), "unreadable");
        return snapshot;
    }
    const std::byte* begin{};
    const std::byte* end{};
    std::memcpy(&begin, vector_object, sizeof(begin));
    std::memcpy(
        &end,
        static_cast<const std::byte*>(vector_object) + sizeof(void*),
        sizeof(end)
    );
    if (begin == nullptr && end == nullptr) {
        std::snprintf(snapshot.text.data(), snapshot.text.size(), "none");
        return snapshot;
    }
    const auto begin_value = reinterpret_cast<std::uintptr_t>(begin);
    const auto end_value = reinterpret_cast<std::uintptr_t>(end);
    if (end_value < begin_value ||
        (end_value - begin_value) % record_bytes != 0U) {
        std::snprintf(snapshot.text.data(), snapshot.text.size(), "invalid");
        return snapshot;
    }
    snapshot.count = (end_value - begin_value) / record_bytes;
    if (snapshot.count > maximum_records ||
        !readable_range(begin, snapshot.count * record_bytes)) {
        std::snprintf(
            snapshot.text.data(),
            snapshot.text.size(),
            "count=%zu unreadable",
            snapshot.count
        );
        return snapshot;
    }

    std::size_t used{};
    for (std::size_t index{}; index < snapshot.count; ++index) {
        const auto* const record = begin + index * record_bytes;
        const auto name = snapshot_game_string(record);
        float weight{};
        std::memcpy(&weight, record + 0x20U, sizeof(weight));
        if (name.readable) {
            snapshot.signature = hash_bytes(
                snapshot.signature,
                name.text.data(),
                name.length
            );
        }
        const auto written = std::snprintf(
            snapshot.text.data() + used,
            snapshot.text.size() - used,
            "%s%zu:%s@%.6g",
            index == 0U ? "" : ",",
            index,
            name.readable ? name.text.data() : "unreadable",
            static_cast<double>(weight)
        );
        if (written < 0 ||
            static_cast<std::size_t>(written) >= snapshot.text.size() - used) {
            snapshot.text.back() = '\0';
            break;
        }
        used += static_cast<std::size_t>(written);
    }
    if (snapshot.count == 0U) {
        std::snprintf(snapshot.text.data(), snapshot.text.size(), "none");
    }
    return snapshot;
}

__declspec(guard(nocf)) void __fastcall weather_evaluator_hook(
    void* const destination,
    void* const secondary_configuration,
    void* const primary_source,
    const float time,
    const std::uintptr_t argument5,
    const std::uintptr_t argument6,
    const std::uintptr_t argument7,
    const std::uintptr_t argument8,
    const std::uintptr_t argument9,
    const std::uintptr_t argument10,
    const std::uintptr_t argument11,
    const std::uintptr_t argument12,
    const std::uintptr_t argument13,
    const std::uintptr_t argument14,
    const std::uintptr_t argument15,
    const std::uintptr_t argument16
) noexcept {
    const auto original = original_evaluator.load(std::memory_order_acquire);
    if (original == nullptr) {
        return;
    }
    const auto call_index = evaluator_call_count.fetch_add(
        1U,
        std::memory_order_relaxed
    ) + 1U;
    const auto primary_name = primary_source != nullptr
        ? snapshot_game_string(static_cast<std::byte*>(primary_source) + 8U)
        : GameStringSnapshot{};
    auto* const seasonal_source = reinterpret_cast<void*>(argument9);
    const auto seasonal_name = seasonal_source != nullptr
        ? snapshot_game_string(static_cast<std::byte*>(seasonal_source) + 0x58U)
        : GameStringSnapshot{};
    const auto overlays = snapshot_overlays(
        reinterpret_cast<void*>(argument10)
    );
    auto signature = overlays.signature;
    signature = hash_bytes(signature, &primary_source, sizeof(primary_source));
    signature = hash_bytes(signature, &seasonal_source, sizeof(seasonal_source));
    const auto emit_now = should_emit_evaluator_observation(
        destination,
        signature
    );

    std::uintptr_t controller_vtable{};
    void* controller{};
    if (destination != nullptr) {
        controller = static_cast<std::byte*>(destination) - 0x6A0U;
        if (readable_range(controller, sizeof(controller_vtable))) {
            std::memcpy(&controller_vtable, controller, sizeof(controller_vtable));
        }
    }
    original(
        destination,
        secondary_configuration,
        primary_source,
        time,
        argument5,
        argument6,
        argument7,
        argument8,
        argument9,
        argument10,
        argument11,
        argument12,
        argument13,
        argument14,
        argument15,
        argument16
    );

    if (emit_now) {
        const auto* const base = active_game_base.load(std::memory_order_acquire);
        const auto base_value = reinterpret_cast<std::uintptr_t>(base);
        const auto vtable_rva = controller_vtable >= base_value &&
                controller_vtable < base_value + supported_module_size
            ? controller_vtable - base_value
            : 0U;
        emit(
            "weather evaluator call=%llu destination=%p controller=%p "
            "controllerVtableRva=0x%llX primary=%p primaryName=%s "
            "seasonal=%p seasonalName=%s time=%.9g overlays=%zu[%s] "
            "overlayVector=%p provider=%p",
            static_cast<unsigned long long>(call_index),
            destination,
            controller,
            static_cast<unsigned long long>(vtable_rva),
            primary_source,
            primary_name.readable ? primary_name.text.data() : "unreadable",
            seasonal_source,
            seasonal_name.readable ? seasonal_name.text.data() : "none",
            static_cast<double>(time),
            overlays.count,
            overlays.text.data(),
            reinterpret_cast<void*>(argument10),
            reinterpret_cast<void*>(argument11)
        );
    }
}

__declspec(guard(nocf)) std::uintptr_t __fastcall weather_service_hook(
    void* const service,
    const std::uint32_t selector,
    void* const first_output,
    void* const second_output,
    const std::uintptr_t flags
) noexcept {
    const auto original = original_service_method.load(
        std::memory_order_acquire
    );
    if (original == nullptr) {
        return 0U;
    }

    const auto call_index = observed_call_count.fetch_add(
        1U,
        std::memory_order_relaxed
    ) + 1U;
    const auto* const base = active_game_base.load(std::memory_order_acquire);
    const auto caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
    const auto base_address = reinterpret_cast<std::uintptr_t>(base);
    const auto caller_rva = base != nullptr && caller >= base_address &&
            caller < base_address + supported_module_size
        ? caller - base_address
        : 0U;
    const auto result = original(
        service,
        selector,
        first_output,
        second_output,
        flags
    );

    std::array<std::uint8_t, 16> first_bytes{};
    std::array<std::uint8_t, 16> second_bytes{};
    std::array<char, first_bytes.size() * 2U + 1U> first_hex{};
    std::array<char, second_bytes.size() * 2U + 1U> second_hex{};
    const auto first_readable = snapshot_bytes(first_output, first_bytes);
    const auto second_readable = snapshot_bytes(second_output, second_bytes);
    if (first_readable) {
        encode_hex(first_bytes, first_hex);
    }
    if (second_readable) {
        encode_hex(second_bytes, second_hex);
    }
    emit(
        "weather probe call=%llu selector=%u caller=0x%llX callerRva=0x%llX "
        "service=%p out1=%p out1Bytes=%s out2=%p out2Bytes=%s "
        "flags=0x%llX result=0x%llX",
        static_cast<unsigned long long>(call_index),
        selector,
        static_cast<unsigned long long>(caller),
        static_cast<unsigned long long>(caller_rva),
        service,
        first_output,
        first_readable ? first_hex.data() : "unreadable",
        second_output,
        second_readable ? second_hex.data() : "unreadable",
        static_cast<unsigned long long>(flags),
        static_cast<unsigned long long>(result)
    );
    return result;
}

void encode_absolute_jump(
    std::uint8_t* const destination,
    const void* const target
) noexcept {
    destination[0] = 0x48U;
    destination[1] = 0xB8U;
    const auto target_value = reinterpret_cast<std::uintptr_t>(target);
    std::memcpy(destination + 2U, &target_value, sizeof(target_value));
    destination[10] = 0xFFU;
    destination[11] = 0xE0U;
}

[[nodiscard]] bool try_install_evaluator_hook(
    std::byte* const base
) noexcept {
    AcquireSRWLockExclusive(&evaluator_hook_lock);
    if (evaluator_target != nullptr) {
        ReleaseSRWLockExclusive(&evaluator_hook_lock);
        return true;
    }
    auto* const target = base + evaluator_rva;
    if (!bytes_equal(base, evaluator_rva, expected_evaluator)) {
        ReleaseSRWLockExclusive(&evaluator_hook_lock);
        return false;
    }

    constexpr std::size_t trampoline_bytes =
        evaluator_patch_bytes + absolute_jump_bytes;
    auto* const trampoline = static_cast<std::uint8_t*>(VirtualAlloc(
        nullptr,
        trampoline_bytes,
        MEM_RESERVE | MEM_COMMIT,
        PAGE_READWRITE
    ));
    if (trampoline == nullptr) {
        ReleaseSRWLockExclusive(&evaluator_hook_lock);
        return false;
    }
    std::memcpy(
        saved_evaluator_bytes.data(),
        target,
        saved_evaluator_bytes.size()
    );
    std::memcpy(
        trampoline,
        saved_evaluator_bytes.data(),
        saved_evaluator_bytes.size()
    );
    encode_absolute_jump(
        trampoline + evaluator_patch_bytes,
        target + evaluator_patch_bytes
    );
    DWORD old_trampoline_protection{};
    if (!VirtualProtect(
            trampoline,
            trampoline_bytes,
            PAGE_EXECUTE_READ,
            &old_trampoline_protection
        )) {
        VirtualFree(trampoline, 0U, MEM_RELEASE);
        ReleaseSRWLockExclusive(&evaluator_hook_lock);
        return false;
    }
    FlushInstructionCache(
        GetCurrentProcess(),
        trampoline,
        trampoline_bytes
    );

    installed_evaluator_patch.fill(0x90U);
    encode_absolute_jump(
        installed_evaluator_patch.data(),
        reinterpret_cast<const void*>(&weather_evaluator_hook)
    );
    original_evaluator.store(
        reinterpret_cast<WeatherEvaluator>(trampoline),
        std::memory_order_release
    );
    DWORD old_target_protection{};
    if (!VirtualProtect(
            target,
            evaluator_patch_bytes,
            PAGE_EXECUTE_READWRITE,
            &old_target_protection
        )) {
        original_evaluator.store(nullptr, std::memory_order_release);
        VirtualFree(trampoline, 0U, MEM_RELEASE);
        ReleaseSRWLockExclusive(&evaluator_hook_lock);
        return false;
    }
    std::memcpy(
        target,
        installed_evaluator_patch.data(),
        installed_evaluator_patch.size()
    );
    FlushInstructionCache(
        GetCurrentProcess(),
        target,
        evaluator_patch_bytes
    );
    DWORD ignored_protection{};
    static_cast<void>(VirtualProtect(
        target,
        evaluator_patch_bytes,
        old_target_protection,
        &ignored_protection
    ));
    evaluator_target = target;
    evaluator_trampoline = trampoline;
    ReleaseSRWLockExclusive(&evaluator_hook_lock);
    return true;
}

void restore_evaluator_hook() noexcept {
    AcquireSRWLockExclusive(&evaluator_hook_lock);
    auto* const target = evaluator_target;
    if (target != nullptr &&
        readable_range(target, evaluator_patch_bytes) &&
        std::memcmp(
            target,
            installed_evaluator_patch.data(),
            installed_evaluator_patch.size()
        ) == 0) {
        DWORD old_protection{};
        if (VirtualProtect(
                target,
                evaluator_patch_bytes,
                PAGE_EXECUTE_READWRITE,
                &old_protection
            )) {
            std::memcpy(
                target,
                saved_evaluator_bytes.data(),
                saved_evaluator_bytes.size()
            );
            FlushInstructionCache(
                GetCurrentProcess(),
                target,
                evaluator_patch_bytes
            );
            DWORD ignored_protection{};
            static_cast<void>(VirtualProtect(
                target,
                evaluator_patch_bytes,
                old_protection,
                &ignored_protection
            ));
        }
    }
    // The trampoline remains allocated for process lifetime.  An evaluator
    // call already inside the hook may still hold its address while teardown
    // removes the entry patch.
    evaluator_target = nullptr;
    evaluator_trampoline = nullptr;
    ReleaseSRWLockExclusive(&evaluator_hook_lock);
}

void restore_hook() noexcept {
    void** allocation_to_free{};
    AcquireSRWLockExclusive(&hook_lock);
    if (hooked_service != nullptr && original_vtable != nullptr &&
        cloned_vtable != nullptr &&
        readable_range(hooked_service, sizeof(void*))) {
        static_cast<void>(InterlockedCompareExchangePointer(
            reinterpret_cast<PVOID volatile*>(hooked_service),
            original_vtable,
            cloned_vtable
        ));
    }
    hooked_service = nullptr;
    original_vtable = nullptr;
    cloned_vtable = nullptr;
    allocation_to_free = clone_allocation;
    clone_allocation = nullptr;
    ReleaseSRWLockExclusive(&hook_lock);
    if (allocation_to_free != nullptr) {
        VirtualFree(allocation_to_free, 0U, MEM_RELEASE);
    }
}

[[nodiscard]] bool try_install_hook(std::byte* const base) noexcept {
    auto** const singleton_slot = reinterpret_cast<void**>(
        base + singleton_slot_rva
    );
    if (!readable_range(singleton_slot, sizeof(*singleton_slot))) {
        return false;
    }
    void* service{};
    std::memcpy(&service, singleton_slot, sizeof(service));
    if (!readable_range(service, sizeof(void*))) {
        return false;
    }
    void** vtable{};
    std::memcpy(&vtable, service, sizeof(vtable));
    if (vtable == nullptr ||
        !readable_range(
            vtable - 1,
            cloned_vtable_bytes + sizeof(void*)
        )) {
        return false;
    }
    const auto original = reinterpret_cast<WeatherServiceMethod>(
        vtable[service_method_slot]
    );
    if (!executable_address(reinterpret_cast<void*>(original))) {
        return false;
    }

    auto* const allocation = static_cast<void**>(VirtualAlloc(
        nullptr,
        cloned_vtable_bytes + sizeof(void*),
        MEM_RESERVE | MEM_COMMIT,
        PAGE_READWRITE
    ));
    if (allocation == nullptr) {
        return false;
    }
    std::memcpy(
        allocation,
        vtable - 1,
        cloned_vtable_bytes + sizeof(void*)
    );
    auto** const clone = allocation + 1;
    clone[service_method_slot] = reinterpret_cast<void*>(
        &weather_service_hook
    );

    AcquireSRWLockExclusive(&hook_lock);
    if (hooked_service != nullptr) {
        ReleaseSRWLockExclusive(&hook_lock);
        VirtualFree(allocation, 0U, MEM_RELEASE);
        return true;
    }
    original_service_method.store(original, std::memory_order_release);
    active_game_base.store(base, std::memory_order_release);
    const auto previous = InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID volatile*>(service),
        clone,
        vtable
    );
    if (previous != vtable) {
        ReleaseSRWLockExclusive(&hook_lock);
        VirtualFree(allocation, 0U, MEM_RELEASE);
        return false;
    }
    hooked_service = service;
    original_vtable = vtable;
    cloned_vtable = clone;
    clone_allocation = allocation;
    ReleaseSRWLockExclusive(&hook_lock);

    const auto method_address = reinterpret_cast<std::uintptr_t>(original);
    const auto base_address = reinterpret_cast<std::uintptr_t>(base);
    const auto method_rva = method_address >= base_address &&
            method_address < base_address + supported_module_size
        ? method_address - base_address
        : 0U;
    emit(
        "weather probe installed service=%p vtable=%p slot=0x%zX "
        "original=%p originalRva=0x%llX",
        service,
        vtable,
        service_method_slot * sizeof(void*),
        reinterpret_cast<void*>(original),
        static_cast<unsigned long long>(method_rva)
    );
    return true;
}

DWORD WINAPI weather_worker(void* const parameter) noexcept {
    auto* const base = static_cast<std::byte*>(parameter);
    const auto event = stop_event.load(std::memory_order_acquire);
    if (event == nullptr) {
        worker_started.store(false, std::memory_order_release);
        return 0U;
    }
    ImageCheck image_check = ImageCheck::missing_base;
    std::uint32_t validation_attempts{};
    while (validation_attempts < 40U) {
        if (WaitForSingleObject(event, 250U) != WAIT_TIMEOUT) {
            break;
        }
        ++validation_attempts;
        image_check = check_supported_image(base);
        if (image_check == ImageCheck::supported) {
            break;
        }
    }
    if (image_check != ImageCheck::supported) {
        emit(
            "weather probe disabled: unsupported FH6 image size=0x%zX "
            "guard=%s attempts=%u",
            image_size(reinterpret_cast<HMODULE>(base)),
            image_check_name(image_check),
            validation_attempts
        );
    } else {
        emit(
            "weather probe profile accepted imageSize=0x%zX "
            "singletonRva=0x%zX slot=0x%zX evaluatorRva=0x%zX "
            "validationAttempts=%u",
            supported_module_size,
            singleton_slot_rva,
            service_method_slot * sizeof(void*),
            evaluator_rva,
            validation_attempts
        );
        const auto evaluator_installed = evaluator_capture_enabled &&
            try_install_evaluator_hook(base);
        emit(
            "weather evaluator source capture %s target=%p trampoline=%p",
            evaluator_installed
                ? "installed"
                : (evaluator_capture_enabled ? "failed" : "disabled"),
            base + evaluator_rva,
            evaluator_trampoline
        );
        while (WaitForSingleObject(event, 250U) == WAIT_TIMEOUT) {
            if (try_install_hook(base)) {
                static_cast<void>(WaitForSingleObject(event, INFINITE));
                break;
            }
        }
    }

    restore_hook();
    restore_evaluator_hook();
    const auto owned_event = stop_event.exchange(
        nullptr,
        std::memory_order_acq_rel
    );
    if (owned_event != nullptr) {
        CloseHandle(owned_event);
    }
    active_log_sink.store(nullptr, std::memory_order_release);
    worker_started.store(false, std::memory_order_release);
    return 0U;
}

}  // namespace

bool start_weather_probe(
    const HMODULE game_module,
    const LogSink log_sink
) noexcept {
    if (game_module == nullptr || log_sink == nullptr ||
        worker_started.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }
    observed_call_count.store(0U, std::memory_order_release);
    evaluator_call_count.store(0U, std::memory_order_release);
    evaluator_observations = {};
    active_log_sink.store(log_sink, std::memory_order_release);
    const auto event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (event == nullptr) {
        active_log_sink.store(nullptr, std::memory_order_release);
        worker_started.store(false, std::memory_order_release);
        return false;
    }
    stop_event.store(event, std::memory_order_release);
    const auto worker = CreateThread(
        nullptr,
        0U,
        &weather_worker,
        game_module,
        0U,
        nullptr
    );
    if (worker == nullptr) {
        stop_event.store(nullptr, std::memory_order_release);
        CloseHandle(event);
        active_log_sink.store(nullptr, std::memory_order_release);
        worker_started.store(false, std::memory_order_release);
        return false;
    }
    CloseHandle(worker);
    return true;
}

void stop_weather_probe() noexcept {
    const auto event = stop_event.load(std::memory_order_acquire);
    if (event != nullptr) {
        SetEvent(event);
    }
    restore_hook();
    restore_evaluator_hook();
}

}  // namespace xrfb::fh6

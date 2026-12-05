#include "fh6_profile_discovery.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <vector>

namespace xrfb::fh6 {

namespace {

constexpr std::size_t registry_stride = 0x48U;
constexpr std::size_t registry_controller_offset = 0x38U;
constexpr std::size_t camera_update_vtable_slot = 12U;
constexpr std::size_t follow_fov_vtable_slot = 21U;
constexpr std::size_t driver_label_offset = 0x610U;
constexpr std::size_t follow_world_position_offset = 0x560U;
constexpr std::size_t follow_forward_offset = 0x580U;
constexpr std::size_t follow_up_offset = 0x6D0U;
constexpr std::size_t scan_chunk_bytes = 8U * 1024U * 1024U;
constexpr std::size_t scan_overlap_bytes = 0x100U;
constexpr std::uint32_t required_pause_cycles = 5U;
constexpr std::uint64_t interaction_timeout_ms = 5U * 60U * 1000U;

constexpr std::array<std::uint8_t, 15> state_signature{
    0x88U, 0x3DU, 0x00U, 0x00U, 0x00U, 0x00U,
    0x80U, 0x3DU, 0x00U, 0x00U, 0x00U, 0x00U,
    0x00U, 0x0FU, 0x85U,
};

struct ModuleImage {
    std::uintptr_t base{};
    std::size_t size{};
    const IMAGE_NT_HEADERS64* headers{};
};

struct CameraRegistry {
    std::uintptr_t base{};
    std::array<void*, 3> objects{};
    std::array<void**, 3> vtables{};
};

struct StateTracker {
    const std::uint8_t* address{};
    int stable_value{-1};
    int pending_value{-1};
    std::uint32_t pending_count{};
    bool armed{};
    int expected{1};
    std::uint32_t cycles{};
    bool eliminated{};
};

void report(
    const DiscoveryLogSink sink,
    const char* const format,
    ...
) noexcept {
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

void publish(
    const DiscoveryStatusSink sink,
    const Fh6ProfileDiscoveryState state,
    const std::uint32_t progress = 0U,
    const Fh6ProfileDiscoveryError error = Fh6ProfileDiscoveryError::none
) noexcept {
    if (sink != nullptr) {
        sink(state, progress, error);
    }
}

[[nodiscard]] bool stopping(const HANDLE stop_event) noexcept {
    return stop_event != nullptr &&
        WaitForSingleObject(stop_event, 0U) != WAIT_TIMEOUT;
}

[[nodiscard]] bool wait_or_stop(
    const HANDLE stop_event,
    const DWORD milliseconds
) noexcept {
    return stop_event != nullptr &&
        WaitForSingleObject(stop_event, milliseconds) != WAIT_TIMEOUT;
}

[[nodiscard]] std::optional<ModuleImage> module_image(
    const HMODULE module
) noexcept {
    if (module == nullptr) {
        return std::nullopt;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(module);
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
        return std::nullopt;
    }
    const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
        base + static_cast<std::uintptr_t>(dos->e_lfanew)
    );
    if (headers->Signature != IMAGE_NT_SIGNATURE ||
        headers->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        headers->OptionalHeader.SizeOfImage == 0U) {
        return std::nullopt;
    }
    return ModuleImage{base, headers->OptionalHeader.SizeOfImage, headers};
}

[[nodiscard]] bool inside_image(
    const ModuleImage& image,
    const std::uintptr_t address,
    const std::size_t bytes = 1U
) noexcept {
    return address >= image.base && bytes <= image.size &&
        address - image.base <= image.size - bytes;
}

[[nodiscard]] bool read_exact(
    const void* const address,
    void* const output,
    const std::size_t bytes
) noexcept {
    SIZE_T received{};
    return address != nullptr && output != nullptr && bytes != 0U &&
        ReadProcessMemory(
            GetCurrentProcess(),
            address,
            output,
            bytes,
            &received
        ) != FALSE && received == bytes;
}

template <typename T>
[[nodiscard]] std::optional<T> read_value(const void* const address) noexcept {
    T value{};
    return read_exact(address, &value, sizeof(value))
        ? std::optional<T>{value}
        : std::nullopt;
}

[[nodiscard]] bool writable_private_region(
    const MEMORY_BASIC_INFORMATION& region
) noexcept {
    if (region.State != MEM_COMMIT || region.Type != MEM_PRIVATE ||
        (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0U) {
        return false;
    }
    switch (region.Protect & 0xFFU) {
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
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

[[nodiscard]] bool valid_vtable(
    const ModuleImage& image,
    void** const vtable,
    const bool follow
) noexcept {
    const auto address = reinterpret_cast<std::uintptr_t>(vtable);
    if (!inside_image(image, address - sizeof(void*), sizeof(void*) * 23U)) {
        return false;
    }
    const auto locator = read_value<void*>(vtable - 1U);
    const auto slot4 = read_value<void*>(vtable + 4U);
    const auto update = read_value<void*>(vtable + camera_update_vtable_slot);
    if (!locator.has_value() || !slot4.has_value() || !update.has_value() ||
        !inside_image(image, reinterpret_cast<std::uintptr_t>(*locator)) ||
        !executable_address(*slot4) || !executable_address(*update)) {
        return false;
    }
    if (!follow) {
        return true;
    }
    const auto fov = read_value<void*>(vtable + follow_fov_vtable_slot);
    return fov.has_value() && executable_address(*fov);
}

[[nodiscard]] bool exact_inline_name(
    const std::uintptr_t address,
    const char* const expected,
    const std::size_t length
) noexcept {
    std::array<char, 16> value{};
    return length + 1U <= value.size() &&
        read_exact(reinterpret_cast<const void*>(address), value.data(), length + 1U) &&
        std::memcmp(value.data(), expected, length) == 0 &&
        value[length] == '\0';
}

[[nodiscard]] std::optional<CameraRegistry> validate_registry(
    const ModuleImage& image,
    const std::uintptr_t base
) noexcept {
    constexpr std::array names{
        std::string_view{"FollowCam"},
        std::string_view{"FollowCam2"},
        std::string_view{"DriverCam"},
    };
    CameraRegistry result{};
    result.base = base;
    for (std::size_t index{}; index < names.size(); ++index) {
        const auto entry = base + index * registry_stride;
        if (!exact_inline_name(
                entry,
                names[index].data(),
                names[index].size()
            )) {
            return std::nullopt;
        }
        const auto object = read_value<void*>(
            reinterpret_cast<const void*>(
                entry + registry_controller_offset
            )
        );
        if (!object.has_value() || *object == nullptr) {
            return std::nullopt;
        }
        const auto vtable = read_value<void**>(*object);
        if (!vtable.has_value() ||
            !valid_vtable(image, *vtable, index < 2U)) {
            return std::nullopt;
        }
        result.objects[index] = *object;
        result.vtables[index] = *vtable;
    }
    const auto follow_update = read_value<void*>(
        result.vtables[0U] + camera_update_vtable_slot
    );
    const auto follow2_update = read_value<void*>(
        result.vtables[1U] + camera_update_vtable_slot
    );
    if (!follow_update.has_value() || !follow2_update.has_value() ||
        *follow_update != *follow2_update) {
        return std::nullopt;
    }
    return result;
}

[[nodiscard]] std::optional<CameraRegistry> scan_registry_once(
    const ModuleImage& image,
    const HANDLE stop_event
) {
    std::vector<std::byte> buffer(scan_chunk_bytes);
    SYSTEM_INFO information{};
    GetSystemInfo(&information);
    auto address = reinterpret_cast<std::uintptr_t>(
        information.lpMinimumApplicationAddress
    );
    const auto maximum = reinterpret_cast<std::uintptr_t>(
        information.lpMaximumApplicationAddress
    );
    MEMORY_BASIC_INFORMATION region{};
    while (address < maximum && !stopping(stop_event) &&
           VirtualQuery(
               reinterpret_cast<const void*>(address),
               &region,
               sizeof(region)
           ) == sizeof(region)) {
        if (writable_private_region(region)) {
            const auto region_begin = reinterpret_cast<std::uintptr_t>(
                region.BaseAddress
            );
            std::size_t offset{};
            while (offset < region.RegionSize && !stopping(stop_event)) {
                const auto remaining = region.RegionSize - offset;
                const auto requested = std::min(remaining, scan_chunk_bytes);
                SIZE_T received{};
                static_cast<void>(ReadProcessMemory(
                        GetCurrentProcess(),
                        reinterpret_cast<const void*>(region_begin + offset),
                        buffer.data(),
                        requested,
                        &received
                    ));
                if (received >= 10U) {
                    const auto limit = static_cast<std::size_t>(received) - 10U;
                    for (std::size_t index{}; index <= limit; ++index) {
                        if (std::memcmp(
                                buffer.data() + index,
                                "FollowCam\0",
                                10U
                            ) != 0) {
                            continue;
                        }
                        const auto candidate = validate_registry(
                            image,
                            region_begin + offset + index
                        );
                        if (candidate.has_value()) {
                            return candidate;
                        }
                    }
                }
                if (remaining <= requested) {
                    break;
                }
                offset += requested - scan_overlap_bytes;
            }
        }
        const auto region_begin = reinterpret_cast<std::uintptr_t>(
            region.BaseAddress
        );
        if (region.RegionSize == 0U ||
            region_begin > maximum - region.RegionSize) {
            break;
        }
        address = region_begin + region.RegionSize;
    }
    return std::nullopt;
}

[[nodiscard]] bool valid_follow_transform(
    const void* const object,
    const std::size_t offset
) noexcept {
    std::array<float, 16> transform{};
    if (!read_exact(
            static_cast<const std::byte*>(object) + offset,
            transform.data(),
            sizeof(transform)
        ) || !std::all_of(
            transform.begin(),
            transform.end(),
            [](const float value) { return std::isfinite(value); }
        ) || std::abs(transform[3U] - 1.0F) > 0.05F ||
        std::abs(transform[7U]) > 0.05F ||
        std::abs(transform[11U]) > 0.05F ||
        std::abs(transform[15U]) > 0.05F) {
        return false;
    }
    const auto dot = [&](const std::size_t left, const std::size_t right) {
        float value{};
        for (std::size_t component{}; component < 3U; ++component) {
            value += transform[left + component] *
                transform[right + component];
        }
        return value;
    };
    return std::abs(dot(4U, 4U) - 1.0F) < 0.03F &&
        std::abs(dot(8U, 8U) - 1.0F) < 0.03F &&
        std::abs(dot(12U, 12U) - 1.0F) < 0.03F &&
        std::abs(dot(4U, 8U)) < 0.03F &&
        std::abs(dot(4U, 12U)) < 0.03F &&
        std::abs(dot(8U, 12U)) < 0.03F;
}

[[nodiscard]] bool valid_vector3(
    const std::array<float, 3>& value,
    const bool unit_length
) noexcept {
    if (!std::all_of(value.begin(), value.end(), [](const float component) {
            return std::isfinite(component) &&
                std::abs(component) < 10000000.0F;
        })) {
        return false;
    }
    const auto length_squared = value[0U] * value[0U] +
        value[1U] * value[1U] + value[2U] * value[2U];
    return !unit_length ||
        (length_squared > 0.70F && length_squared < 1.30F);
}

[[nodiscard]] bool valid_driver_layout(
    const CameraRegistry& registry,
    const Fh6DriverProfile& profile
) noexcept {
    const auto* const driver = static_cast<const std::byte*>(
        registry.objects[2U]
    );
    std::array<char, 7> label{};
    std::array<float, 3> driver_position{};
    std::array<float, 4> driver_direction{};
    if (!read_exact(driver + driver_label_offset, label.data(), label.size()) ||
        std::memcmp(label.data(), "Driver\0", label.size()) != 0 ||
        !read_exact(
            driver + profile.position_x_offset,
            &driver_position[0U],
            sizeof(float)
        ) || !read_exact(
            driver + profile.position_y_offset,
            &driver_position[1U],
            sizeof(float)
        ) || !read_exact(
            driver + profile.position_z_offset,
            &driver_position[2U],
            sizeof(float)
        ) || !read_exact(
            driver + profile.direction_offset,
            driver_direction.data(),
            sizeof(driver_direction)
        ) || !valid_vector3(driver_position, false) ||
        !valid_vector3(
            {driver_direction[0U], driver_direction[1U], driver_direction[2U]},
            true
        )) {
        return false;
    }
    const auto inner = read_value<const std::byte*>(
        driver + profile.inner_object_offset
    );
    if (!inner.has_value() || *inner == nullptr) {
        return false;
    }
    const auto inner_direction = read_value<const std::byte*>(
        *inner + profile.inner_direction_pointer_offset
    );
    if (!inner_direction.has_value() || *inner_direction == nullptr ||
        reinterpret_cast<std::uintptr_t>(*inner_direction) <
            profile.inner_up_back_offset) {
        return false;
    }
    std::array<float, 4> driver_up{};
    if (!read_exact(
            *inner_direction - profile.inner_up_back_offset,
            driver_up.data(),
            sizeof(driver_up)
        ) || !valid_vector3(
            {driver_up[0U], driver_up[1U], driver_up[2U]},
            true
        )) {
        return false;
    }
    return true;
}

[[nodiscard]] bool valid_follow_layout(
    const CameraRegistry& registry
) noexcept {
    const auto* const follow = static_cast<const std::byte*>(
        registry.objects[1U]
    );
    std::array<double, 4> world_position{};
    std::array<float, 3> forward{};
    std::array<float, 3> up{};
    if (!read_exact(
            follow + follow_world_position_offset,
            world_position.data(),
            sizeof(world_position)
        ) || !read_exact(
            follow + follow_forward_offset,
            forward.data(),
            sizeof(forward)
        ) || !read_exact(
            follow + follow_up_offset,
            up.data(),
            sizeof(up)
        ) || !valid_fh6_follow_camera_producer(
            world_position,
            forward,
            up
        )) {
        return false;
    }
    return true;
}

[[nodiscard]] bool signature_matches(const std::uint8_t* const bytes) noexcept {
    constexpr std::array wildcard{2U, 3U, 4U, 5U, 8U, 9U, 10U, 11U};
    for (std::size_t index{}; index < state_signature.size(); ++index) {
        if (std::find(wildcard.begin(), wildcard.end(), index) == wildcard.end() &&
            bytes[index] != state_signature[index]) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::vector<const std::uint8_t*> state_candidates(
    const ModuleImage& image
) {
    std::vector<const std::uint8_t*> candidates;
    const auto* const first = IMAGE_FIRST_SECTION(image.headers);
    for (std::size_t section_index{};
         section_index < image.headers->FileHeader.NumberOfSections;
         ++section_index) {
        const auto& section = first[section_index];
        if ((section.Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0U) {
            continue;
        }
        const auto size = std::min<std::size_t>(
            std::max(section.Misc.VirtualSize, section.SizeOfRawData),
            image.size - std::min<std::size_t>(
                section.VirtualAddress,
                image.size
            )
        );
        if (size < state_signature.size()) {
            continue;
        }
        std::vector<std::uint8_t> buffer(scan_chunk_bytes);
        std::size_t section_offset{};
        while (section_offset < size) {
            const auto remaining = size - section_offset;
            const auto requested = std::min(remaining, scan_chunk_bytes);
            SIZE_T received{};
            static_cast<void>(ReadProcessMemory(
                    GetCurrentProcess(),
                    reinterpret_cast<const void*>(
                        image.base + section.VirtualAddress + section_offset
                    ),
                    buffer.data(),
                    requested,
                    &received
                ));
            if (received >= state_signature.size()) {
                const auto received_size = static_cast<std::size_t>(received);
                for (std::size_t offset{};
                     offset + state_signature.size() <= received_size;
                     ++offset) {
                    if (!signature_matches(buffer.data() + offset)) {
                        continue;
                    }
                    std::int32_t displacement{};
                    std::memcpy(
                        &displacement,
                        buffer.data() + offset + 2U,
                        sizeof(displacement)
                    );
                    const auto instruction = image.base +
                        section.VirtualAddress + section_offset + offset;
                    const auto target = static_cast<std::uintptr_t>(
                        static_cast<std::intptr_t>(instruction + 6U) +
                        displacement
                    );
                    if (!inside_image(image, target)) {
                        continue;
                    }
                    const auto value = read_value<std::uint8_t>(
                        reinterpret_cast<const void*>(target)
                    );
                    if (!value.has_value() || *value > 1U) {
                        continue;
                    }
                    const auto* const pointer =
                        reinterpret_cast<const std::uint8_t*>(target);
                    if (std::find(
                            candidates.begin(),
                            candidates.end(),
                            pointer
                        ) == candidates.end()) {
                        candidates.push_back(pointer);
                    }
                }
            }
            if (remaining <= requested) {
                break;
            }
            section_offset += requested - (state_signature.size() - 1U);
        }
    }
    return candidates;
}

void observe_state(StateTracker& tracker, const int value) noexcept {
    if (value < 0 || value > 1) {
        tracker.eliminated = true;
        return;
    }
    if (value == tracker.pending_value) {
        ++tracker.pending_count;
    } else {
        tracker.pending_value = value;
        tracker.pending_count = 1U;
    }
    if (tracker.pending_count < 3U || value == tracker.stable_value) {
        return;
    }
    tracker.stable_value = value;
    if (!tracker.armed) {
        if (value == 1) {
            tracker.armed = true;
            tracker.expected = 0;
        }
        return;
    }
    if (value != tracker.expected) {
        tracker.eliminated = true;
        return;
    }
    if (value == 0) {
        tracker.expected = 1;
    } else {
        ++tracker.cycles;
        tracker.expected = 0;
    }
}

}  // namespace

std::uint64_t fh6_module_image_size(const HMODULE game_module) noexcept {
    const auto image = module_image(game_module);
    return image.has_value() ? image->size : 0U;
}

std::optional<Fh6StereoLayout> discover_fh6_stereo_layout(
    const HMODULE game_module, const std::uintptr_t driver_vtable_rva
) noexcept {
    try {
        const auto image = module_image(game_module);
        constexpr std::size_t getter_slot = 0x1C0U;
        if (!image || driver_vtable_rva >= image->size ||
            !inside_image(*image, image->base + driver_vtable_rva, getter_slot + sizeof(void*))) {
            return std::nullopt;
        }
        const auto getter = read_value<std::uintptr_t>(
            reinterpret_cast<void*>(image->base + driver_vtable_rva + getter_slot));
        if (!getter || !inside_image(*image, *getter, 47U) ||
            !executable_address(reinterpret_cast<void*>(*getter))) return std::nullopt;
        std::array<std::uint8_t, 47> getter_code{};
        if (!read_exact(reinterpret_cast<void*>(*getter), getter_code.data(), getter_code.size()))
            return std::nullopt;
        std::uint32_t world{};
        std::memcpy(&world, getter_code.data() + 3U, sizeof(world));
        if (world < 0x20U || world > 0x1000U || world % 8U != 0U) return std::nullopt;
        std::vector<std::uint8_t> expected;
        for (std::uint32_t axis{}; axis < 4U; ++axis) {
            expected.insert(expected.end(), {0x48U, 0x8BU, 0x81U});
            const auto offset = world + axis * 8U;
            for (unsigned shift{}; shift < 32U; shift += 8U)
                expected.push_back(static_cast<std::uint8_t>(offset >> shift));
            if (axis == 0U) expected.insert(expected.end(), {0x48U, 0x89U, 0x02U});
            else expected.insert(expected.end(), {0x48U, 0x89U, 0x42U,
                static_cast<std::uint8_t>(axis * 8U)});
        }
        expected.insert(expected.end(), {0x48U, 0x8BU, 0xC2U, 0xC3U});
        if (!std::equal(expected.begin(), expected.end(), getter_code.begin(), getter_code.end()))
            return std::nullopt;

        // Verify slot 12 consumes the same four double position components.
        const auto update = read_value<std::uintptr_t>(
            reinterpret_cast<void*>(image->base + driver_vtable_rva + 0x60U));
        std::array<std::uint8_t, 0xC6> update_code{};
        if (!update || !inside_image(*image, *update, update_code.size()) ||
            !executable_address(reinterpret_cast<void*>(*update)) ||
            !read_exact(reinterpret_cast<void*>(*update), update_code.data(), update_code.size()))
            return std::nullopt;
        constexpr std::array<std::uint8_t, 4> operands{0x9FU, 0x87U, 0x97U, 0x8FU};
        for (std::uint32_t axis{}; axis < 4U; ++axis) {
            std::array<std::uint8_t, 8> load{0xF2U, 0x0FU, 0x10U, operands[axis]};
            const auto offset = world + axis * 8U;
            std::memcpy(load.data() + 4U, &offset, sizeof(offset));
            if (std::search(update_code.begin(), update_code.end(), load.begin(), load.end()) ==
                update_code.end()) return std::nullopt;
        }

        // Complete verified assembly sequence: slot 12, view copy, FOV,
        // inverse view, then slot 56. Only the relative direct-call target varies.
        constexpr std::array<int, 104> consumer{
            0x4C, 0x8B, 0x03, 0x48, 0x8D, 0x55, 0xA0, 0x48, 0x8B, 0xCB, 0x48, 0x8D, 0xB3, 0x20, 0x03, 0x00, 0x00, 0x4C, 0x8B, 0xF0, 0x41, 0xFF, 0x50, 0x60, 0x48, 0x8B, 0xCB, 0x0F, 0x10, 0x00, 0x0F, 0x11, 0x06, 0x0F, 0x10, 0x48, 0x10, 0x0F, 0x11, 0x4E, 0x10, 0x0F, 0x10, 0x40, 0x20, 0x0F, 0x11, 0x46, 0x20, 0x0F, 0x10, 0x48, 0x30, 0x48, 0x8B, 0x03, 0x0F, 0x11, 0x4E, 0x30, 0xFF, 0x90, 0xA8, 0x00, 0x00, 0x00, 0x48, 0x8B, 0xD6, 0x48, 0x8D, 0x4C, 0x24, 0x60, 0xF3, 0x0F, 0x11, 0x83, 0x60, 0x03, 0x00, 0x00, 0xE8, -1, -1, -1, -1, 0x48, 0x8B, 0x03, 0x48, 0x8D, 0x54, 0x24, 0x20, 0x48, 0x8B, 0xCB, 0xFF, 0x90, 0xC0, 0x01, 0x00, 0x00
        };
        std::optional<std::uintptr_t> caller;
        const auto* sections = IMAGE_FIRST_SECTION(image->headers);
        for (unsigned section{}; section < image->headers->FileHeader.NumberOfSections; ++section) {
            const auto& entry = sections[section];
            if ((entry.Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0U) continue;
            if (!inside_image(*image, image->base + entry.VirtualAddress, entry.Misc.VirtualSize))
                return std::nullopt;
            std::size_t offset{};
            while (offset < entry.Misc.VirtualSize) {
                const auto size = std::min(scan_chunk_bytes,
                    static_cast<std::size_t>(entry.Misc.VirtualSize) - offset);
                if (size < consumer.size()) break;
                std::vector<std::uint8_t> code(size);
                const auto address = image->base + entry.VirtualAddress + offset;
                if (!read_exact(reinterpret_cast<void*>(address), code.data(), code.size()))
                    return std::nullopt;
                for (std::size_t i{}; i + consumer.size() <= code.size(); ++i) {
                    if (code[i] != consumer[0]) continue;
                    bool match = true;
                    for (std::size_t j{1U}; j < consumer.size(); ++j)
                        if (consumer[j] >= 0 && code[i+j] != consumer[j]) { match = false; break; }
                    if (!match) continue;
                    const auto found = address + i + consumer.size() - image->base;
                    if (caller && *caller != found) return std::nullopt;
                    caller = found;
                }
                if (offset + size >= entry.Misc.VirtualSize) break;
                offset += size - consumer.size() + 1U;
            }
        }
        if (!caller) return std::nullopt;
        return Fh6StereoLayout{*getter - image->base, *caller, world};
    } catch (...) { return std::nullopt; }
}

bool generated_fh6_profile_matches_image(
    const HMODULE game_module,
    const Fh6DiscoveredProfile& profile,
    const DiscoveryLogSink log_sink
) noexcept {
    const auto image = module_image(game_module);
    if (!image.has_value() || profile.module_size != image->size ||
        !valid_fh6_discovered_profile(profile)) {
        report(log_sink, "fh6 saved profile validation: invalid image size or profile fields");
        return false;
    }
    const auto stereo = discover_fh6_stereo_layout(game_module, profile.driver_vtable_rva);
    if (!stereo || stereo->getter_rva != profile.driver_position_getter_rva ||
        stereo->consumer_return_rva != profile.driver_position_consumer_return_rva ||
        stereo->world_position_offset != profile.driver_world_position_offset) {
        report(log_sink, "fh6 saved profile validation: stereo layout %s",
            stereo ? "differs from saved profile" : "not available in game image");
        return false;
    }
    const auto candidates = state_candidates(*image);
    const auto* const expected = reinterpret_cast<const std::uint8_t*>(
        image->base + profile.race_active_rva
    );
    const auto matched = std::find(candidates.begin(), candidates.end(), expected) !=
        candidates.end();
    if (!matched) {
        report(log_sink, "fh6 saved profile validation: race-state signature unavailable at saved RVA=0x%llX candidates=%zu",
            static_cast<unsigned long long>(profile.race_active_rva), candidates.size());
    }
    return matched;
}

Fh6ProfileDiscoveryResult discover_fh6_profile(
    const HMODULE game_module,
    const std::wstring_view package_version,
    const Fh6DriverProfile& layout_template,
    const HANDLE stop_event,
    const DiscoveryLogSink log_sink,
    const DiscoveryStatusSink status_sink
) noexcept {
    const auto fail = [&](const Fh6ProfileDiscoveryError error,
                          const char* const message) {
        report(log_sink, "fh6 profile discovery failed: %s", message);
        publish(status_sink, Fh6ProfileDiscoveryState::faulted, 0U, error);
        return Fh6ProfileDiscoveryResult{std::nullopt, error};
    };
    try {
        const auto image = module_image(game_module);
        if (!image.has_value()) {
            return fail(
                Fh6ProfileDiscoveryError::module_image,
                "invalid module image"
            );
        }
        publish(status_sink, Fh6ProfileDiscoveryState::scanning_registry);
        report(
            log_sink,
            "fh6 profile discovery passive scan started module=%p size=0x%zX",
            static_cast<void*>(game_module),
            image->size
        );
        if (wait_or_stop(stop_event, 30000U)) {
            return {};
        }
        std::optional<CameraRegistry> registry;
        while (!stopping(stop_event) && !registry.has_value()) {
            registry = scan_registry_once(*image, stop_event);
            if (!registry.has_value() && wait_or_stop(stop_event, 5000U)) {
                return {};
            }
        }
        if (stopping(stop_event)) {
            return {};
        }
        if (!registry.has_value()) {
            return fail(
                Fh6ProfileDiscoveryError::camera_registry,
                "named camera registry not found"
            );
        }
        report(
            log_sink,
            "fh6 profile discovery registry=%p vtables=%p,%p,%p",
            reinterpret_cast<void*>(registry->base),
            static_cast<void*>(registry->vtables[0U]),
            static_cast<void*>(registry->vtables[1U]),
            static_cast<void*>(registry->vtables[2U])
        );

        const auto stereo = discover_fh6_stereo_layout(game_module,
            reinterpret_cast<std::uintptr_t>(registry->vtables[2U]) - image->base);
        if (!stereo) return fail(Fh6ProfileDiscoveryError::camera_layout,
            "stereo position getter/update/assembly sequence missing or ambiguous");
        report(log_sink, "fh6 stereo layout getter=0x%llX consumerReturn=0x%llX world=0x%zX",
            static_cast<unsigned long long>(stereo->getter_rva),
            static_cast<unsigned long long>(stereo->consumer_return_rva), stereo->world_position_offset);

        publish(status_sink, Fh6ProfileDiscoveryState::select_driver);
        const auto driver_deadline = GetTickCount64() + interaction_timeout_ms;
        while (!stopping(stop_event) &&
               !valid_driver_layout(*registry, layout_template)) {
            const auto refreshed = validate_registry(*image, registry->base);
            if (refreshed.has_value()) {
                registry = refreshed;
            }
            if (GetTickCount64() >= driver_deadline) {
                return fail(
                    Fh6ProfileDiscoveryError::camera_layout,
                    "Driver object layout did not validate; select Driver camera"
                );
            }
            if (wait_or_stop(stop_event, 50U)) {
                return {};
            }
        }
        if (stopping(stop_event)) {
            return {};
        }
        report(
            log_sink,
            "fh6 profile discovery Driver object layout validated template=%ls",
            layout_template.package_version.data()
        );

        publish(status_sink, Fh6ProfileDiscoveryState::select_far_chase);
        const auto camera_deadline = GetTickCount64() + interaction_timeout_ms;
        while (!stopping(stop_event) &&
               !valid_follow_transform(
                   registry->objects[1U],
                   layout_template.follow_camera_transform_offset
               )) {
            const auto refreshed = validate_registry(*image, registry->base);
            if (refreshed.has_value()) {
                registry = refreshed;
            }
            if (GetTickCount64() >= camera_deadline) {
                return fail(
                    Fh6ProfileDiscoveryError::camera_layout,
                    "FollowCam2 transform did not validate; select Far Chase"
                );
            }
            if (wait_or_stop(stop_event, 50U)) {
                return {};
            }
        }
        if (stopping(stop_event)) {
            return {};
        }
        report(
            log_sink,
            "fh6 profile discovery FollowCam2 transform validated offset=0x%zX",
            layout_template.follow_camera_transform_offset
        );
        if (!valid_follow_layout(*registry)) {
            return fail(
                Fh6ProfileDiscoveryError::camera_layout,
                "inherited FollowCam producer offsets failed validation"
            );
        }
        report(
            log_sink,
            "fh6 profile discovery FollowCam object layout validated template=%ls",
            layout_template.package_version.data()
        );

        const auto candidates = state_candidates(*image);
        if (candidates.empty()) {
            return fail(
                Fh6ProfileDiscoveryError::state_signature,
                "race-state write signature not found"
            );
        }
        std::vector<StateTracker> trackers;
        trackers.reserve(candidates.size());
        for (const auto* const candidate : candidates) {
            trackers.push_back(StateTracker{.address = candidate});
        }
        publish(
            status_sink,
            Fh6ProfileDiscoveryState::validate_pause_cycles,
            0U
        );
        report(
            log_sink,
            "fh6 profile discovery state candidates=%zu; pause/unpause %u times",
            trackers.size(),
            required_pause_cycles
        );
        const auto state_deadline = GetTickCount64() + interaction_timeout_ms;
        const std::uint8_t* validated_state{};
        std::uint32_t published_cycles{};
        while (!stopping(stop_event) && validated_state == nullptr) {
            std::size_t active{};
            std::vector<const std::uint8_t*> completed;
            for (auto& tracker : trackers) {
                if (tracker.eliminated) {
                    continue;
                }
                const auto value = read_value<std::uint8_t>(tracker.address);
                if (!value.has_value()) {
                    tracker.eliminated = true;
                    continue;
                }
                observe_state(tracker, *value);
                if (!tracker.eliminated) {
                    ++active;
                    if (tracker.cycles >= required_pause_cycles) {
                        completed.push_back(tracker.address);
                    }
                }
            }
            if (completed.size() == 1U) {
                validated_state = completed[0U];
                break;
            }
            if (completed.size() > 1U) {
                return fail(
                    Fh6ProfileDiscoveryError::state_transitions,
                    "race-state candidates remained ambiguous"
                );
            }
            if (active == 0U || GetTickCount64() >= state_deadline) {
                return fail(
                    Fh6ProfileDiscoveryError::state_transitions,
                    active == 0U
                        ? "all race-state candidates were rejected"
                        : "pause/unpause validation timed out"
                );
            }
            const auto maximum_cycles = std::max_element(
                trackers.begin(),
                trackers.end(),
                [](const StateTracker& left, const StateTracker& right) {
                    return left.cycles < right.cycles;
                }
            )->cycles;
            if (maximum_cycles != published_cycles) {
                published_cycles = maximum_cycles;
                publish(
                    status_sink,
                    Fh6ProfileDiscoveryState::validate_pause_cycles,
                    published_cycles
                );
                report(
                    log_sink,
                    "fh6 profile discovery pause cycles=%u/%u",
                    published_cycles,
                    required_pause_cycles
                );
            }
            if (wait_or_stop(stop_event, 50U)) {
                return {};
            }
        }
        if (validated_state == nullptr) {
            return {};
        }
        Fh6DiscoveredProfile profile{
            std::wstring{package_version},
            std::wstring{layout_template.package_version},
            image->size,
            reinterpret_cast<std::uintptr_t>(registry->vtables[2U]) - image->base,
            reinterpret_cast<std::uintptr_t>(registry->vtables[0U]) - image->base,
            reinterpret_cast<std::uintptr_t>(registry->vtables[1U]) - image->base,
            reinterpret_cast<std::uintptr_t>(validated_state) - image->base,
            stereo->getter_rva,
            stereo->consumer_return_rva,
            stereo->world_position_offset,
        };
        if (!valid_fh6_discovered_profile(profile)) {
            return fail(
                Fh6ProfileDiscoveryError::module_image,
                "discovered RVAs failed final bounds validation"
            );
        }
        report(
            log_sink,
            "fh6 profile discovery complete version=%ls driver=0x%08llX follow=0x%08llX follow2=0x%08llX state=0x%08llX",
            profile.package_version.c_str(),
            static_cast<unsigned long long>(profile.driver_vtable_rva),
            static_cast<unsigned long long>(profile.follow_vtable_rva),
            static_cast<unsigned long long>(profile.follow2_vtable_rva),
            static_cast<unsigned long long>(profile.race_active_rva)
        );
        return {std::move(profile), Fh6ProfileDiscoveryError::none};
    } catch (...) {
        return fail(
            Fh6ProfileDiscoveryError::module_image,
            "unexpected passive scanner exception"
        );
    }
}

}  // namespace xrfb::fh6

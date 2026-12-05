#include <Windows.h>
#include <TlHelp32.h>
#include <Psapi.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <cmath>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

struct Options {
    std::optional<std::uint32_t> process_id;
    std::uint32_t wait_ms{60000U};
    std::uint64_t max_bytes{16ULL * 1024ULL * 1024ULL * 1024ULL};
    std::size_t max_hits_per_pattern{32U};
    bool module_only{};
    bool private_only{};
    std::vector<std::uintptr_t> xref_rvas;
    std::vector<std::uintptr_t> vtable_rvas;
    bool scan_car_lod_controls{};
    std::optional<float> set_lod_scale;
};

struct ModuleRange {
    std::uintptr_t base{};
    std::size_t size{};
};

struct Pattern {
    std::string label;
    std::vector<std::byte> bytes;
    std::size_t hits{};
    std::vector<std::uintptr_t> addresses;
};

template <typename Value>
[[nodiscard]] Value parse_unsigned(
    const std::string_view text,
    const char* const label
) {
    std::size_t consumed{};
    const auto parsed = std::stoull(std::string{text}, &consumed);
    if (consumed != text.size() ||
        parsed > static_cast<std::uint64_t>(
            std::numeric_limits<Value>::max()
        )) {
        throw std::invalid_argument(std::string{"invalid "} + label);
    }
    return static_cast<Value>(parsed);
}

[[nodiscard]] std::uintptr_t parse_address(
    const std::string_view text,
    const char* const label
) {
    std::size_t consumed{};
    const auto parsed = std::stoull(std::string{text}, &consumed, 0);
    if (consumed != text.size() || parsed >
        std::numeric_limits<std::uintptr_t>::max()) {
        throw std::invalid_argument(std::string{"invalid "} + label);
    }
    return static_cast<std::uintptr_t>(parsed);
}

[[nodiscard]] float parse_scale(
    const std::string_view text,
    const char* const label
) {
    std::size_t consumed{};
    const auto parsed = std::stof(std::string{text}, &consumed);
    if (consumed != text.size() || !std::isfinite(parsed) ||
        parsed < 0.5F || parsed > 5.0F) {
        throw std::invalid_argument(std::string{"invalid "} + label);
    }
    return parsed;
}

[[nodiscard]] Options parse_options(const int argc, char** const argv) {
    Options options;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument{argv[index]};
        const auto require_value = [&](const char* const name) {
            if (++index >= argc) {
                throw std::invalid_argument(
                    std::string{name} + " requires a value"
                );
            }
            return std::string_view{argv[index]};
        };
        if (argument == "--process-id") {
            options.process_id = parse_unsigned<std::uint32_t>(
                require_value("--process-id"),
                "process ID"
            );
        } else if (argument == "--wait-ms") {
            options.wait_ms = parse_unsigned<std::uint32_t>(
                require_value("--wait-ms"),
                "wait duration"
            );
        } else if (argument == "--max-gib") {
            options.max_bytes = parse_unsigned<std::uint64_t>(
                require_value("--max-gib"),
                "maximum GiB"
            ) * 1024ULL * 1024ULL * 1024ULL;
        } else if (argument == "--max-hits") {
            options.max_hits_per_pattern = parse_unsigned<std::size_t>(
                require_value("--max-hits"),
                "maximum hits"
            );
        } else if (argument == "--module-only") {
            options.module_only = true;
        } else if (argument == "--private-only") {
            options.private_only = true;
        } else if (argument == "--xref-rva") {
            options.xref_rvas.push_back(parse_address(
                require_value("--xref-rva"),
                "xref RVA"
            ));
        } else if (argument == "--vtable-rva") {
            options.vtable_rvas.push_back(parse_address(
                require_value("--vtable-rva"),
                "vtable RVA"
            ));
        } else if (argument == "--scan-car-lod-controls") {
            options.scan_car_lod_controls = true;
        } else if (argument == "--set-lod-scale") {
            options.scan_car_lod_controls = true;
            options.set_lod_scale = parse_scale(
                require_value("--set-lod-scale"),
                "LOD scale (0.5 through 5.0)"
            );
        } else if (argument == "--help" || argument == "-h") {
            std::cout
                << "Usage: xrfb-lod-probe [options]\n"
                << "  --process-id PID  FH6 process; auto-detected by default\n"
                << "  --wait-ms MS      process wait (default 60000)\n"
                << "  --max-gib N       readable-memory limit (default 16)\n"
                << "  --max-hits N      hits retained per signature (default 32)\n"
                << "  --module-only     scan only forzahorizon6.exe's image\n"
                << "  --private-only    scan only committed private memory\n"
                << "  --xref-rva RVA    find module references to an RVA; repeatable\n"
                << "  --vtable-rva RVA  scan for a relocated vtable pointer; repeatable\n"
                << "  --scan-car-lod-controls  locate the three-vector LOD control struct\n"
                << "  --set-lod-scale N  set verified live thresholds; 1 restores defaults\n";
            std::exit(0);
        } else {
            throw std::invalid_argument(
                "unknown argument: " + std::string{argument}
            );
        }
    }
    if (options.max_bytes == 0U || options.max_hits_per_pattern == 0U) {
        throw std::invalid_argument("probe limits must be non-zero");
    }
    return options;
}

[[nodiscard]] std::optional<std::uint32_t> find_fh6_process() {
    const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0U);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    std::optional<std::uint32_t> result;
    if (Process32FirstW(snapshot, &entry) != FALSE) {
        do {
            if (_wcsicmp(entry.szExeFile, L"forzahorizon6.exe") == 0) {
                result = entry.th32ProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry) != FALSE);
    }
    CloseHandle(snapshot);
    return result;
}

[[nodiscard]] std::uint32_t wait_for_fh6(
    const std::chrono::milliseconds timeout
) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    do {
        if (const auto process = find_fh6_process(); process.has_value()) {
            return *process;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{250});
    } while (std::chrono::steady_clock::now() < deadline);
    throw std::runtime_error("timed out waiting for forzahorizon6.exe");
}

[[nodiscard]] std::optional<ModuleRange> find_main_module(
    const HANDLE process,
    const std::uint32_t process_id
) {
    const auto snapshot = CreateToolhelp32Snapshot(
        TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32,
        process_id
    );
    std::optional<ModuleRange> result;
    if (snapshot != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        if (Module32FirstW(snapshot, &entry) != FALSE) {
            do {
                if (_wcsicmp(entry.szModule, L"forzahorizon6.exe") == 0) {
                    result = ModuleRange{
                        reinterpret_cast<std::uintptr_t>(entry.modBaseAddr),
                        static_cast<std::size_t>(entry.modBaseSize),
                    };
                    break;
                }
            } while (Module32NextW(snapshot, &entry) != FALSE);
        }
        CloseHandle(snapshot);
    }
    if (result.has_value()) {
        return result;
    }

    HMODULE module{};
    DWORD bytes_needed{};
    if (EnumProcessModulesEx(
            process,
            &module,
            sizeof(module),
            &bytes_needed,
            LIST_MODULES_ALL
        ) == FALSE || bytes_needed < sizeof(module)) {
        return std::nullopt;
    }
    MODULEINFO info{};
    if (GetModuleInformation(process, module, &info, sizeof(info)) == FALSE) {
        return std::nullopt;
    }
    result = ModuleRange{
        reinterpret_cast<std::uintptr_t>(info.lpBaseOfDll),
        static_cast<std::size_t>(info.SizeOfImage),
    };
    return result;
}

[[nodiscard]] std::vector<std::byte> ascii_bytes(
    const std::string_view text
) {
    std::vector<std::byte> bytes(text.size());
    std::transform(
        text.begin(),
        text.end(),
        bytes.begin(),
        [](const char value) {
            return static_cast<std::byte>(value);
        }
    );
    return bytes;
}

[[nodiscard]] std::vector<std::byte> wide_bytes(
    const std::wstring_view text
) {
    std::vector<std::byte> bytes(text.size() * sizeof(wchar_t));
    std::memcpy(bytes.data(), text.data(), bytes.size());
    return bytes;
}

template <typename Value, std::size_t Size>
[[nodiscard]] std::vector<std::byte> numeric_bytes(
    const std::array<Value, Size>& values
) {
    std::vector<std::byte> bytes(sizeof(values));
    std::memcpy(bytes.data(), values.data(), bytes.size());
    return bytes;
}

[[nodiscard]] std::vector<Pattern> lod_patterns() {
    std::vector<Pattern> patterns;
    const auto add_text = [&](const std::string_view text) {
        patterns.push_back(Pattern{
            "ascii:" + std::string{text},
            ascii_bytes(text),
        });
        patterns.push_back(Pattern{
            "utf16:" + std::string{text},
            wide_bytes(std::wstring{text.begin(), text.end()}),
        });
    };
    add_text("CarLODTransDist");
    add_text("CarLODThresholds");
    add_text("CarFocusLODMinMax");
    add_text("CarNonFocusLODMinMax");
    add_text("CarRendering.xml");
    add_text("SmoothLOD.xml");
    add_text("ProxyLOD.modelbin");
    add_text("lodproxyfade");

    constexpr std::array<float, 5> legacy_float_distances{
        22.5F, 37.5F, 75.0F, 112.5F, 125.0F,
    };
    constexpr std::array<double, 5> legacy_double_distances{
        22.5, 37.5, 75.0, 112.5, 125.0,
    };
    patterns.push_back(Pattern{
        "float:22.5,37.5,75,112.5,125",
        numeric_bytes(legacy_float_distances),
    });
    patterns.push_back(Pattern{
        "double:22.5,37.5,75,112.5,125",
        numeric_bytes(legacy_double_distances),
    });
    return patterns;
}

[[nodiscard]] bool readable_region(const MEMORY_BASIC_INFORMATION& region) {
    if (region.State != MEM_COMMIT ||
        (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0U) {
        return false;
    }
    const auto access = region.Protect & 0xffU;
    return access == PAGE_READONLY || access == PAGE_READWRITE ||
        access == PAGE_WRITECOPY || access == PAGE_EXECUTE_READ ||
        access == PAGE_EXECUTE_READWRITE ||
        access == PAGE_EXECUTE_WRITECOPY;
}

[[nodiscard]] const char* region_type(const DWORD type) {
    if (type == MEM_IMAGE) {
        return "image";
    }
    if (type == MEM_MAPPED) {
        return "mapped";
    }
    if (type == MEM_PRIVATE) {
        return "private";
    }
    return "unknown";
}

void print_hit(
    const Pattern& pattern,
    const std::uintptr_t address,
    const MEMORY_BASIC_INFORMATION& region,
    const std::optional<ModuleRange>& module
) {
    std::cout << pattern.label << " address=0x" << std::hex << address;
    if (module.has_value() && address >= module->base &&
        address - module->base < module->size) {
        std::cout << " moduleRva=0x" << address - module->base;
    }
    std::cout << std::dec << " region=" << region_type(region.Type)
              << " protect=0x" << std::hex << region.Protect << std::dec
              << "\n";
}

[[nodiscard]] std::uint64_t scan_process(
    const HANDLE process,
    const std::optional<ModuleRange>& module,
    const Options& options,
    std::vector<Pattern>& patterns,
    const std::uintptr_t scan_start,
    const std::uintptr_t scan_end
) {
    constexpr std::size_t chunk_size = 4U * 1024U * 1024U;
    const auto longest = std::max_element(
        patterns.begin(),
        patterns.end(),
        [](const auto& left, const auto& right) {
            return left.bytes.size() < right.bytes.size();
        }
    )->bytes.size();
    const auto overlap = longest > 0U ? longest - 1U : 0U;
    std::vector<std::byte> buffer(chunk_size + overlap);
    std::uint64_t scanned{};
    std::uintptr_t address{scan_start};
    MEMORY_BASIC_INFORMATION region{};
    while (VirtualQueryEx(
               process,
               reinterpret_cast<const void*>(address),
               &region,
               sizeof(region)
           ) == sizeof(region) && scanned < options.max_bytes &&
           address < scan_end) {
        const auto query_base = reinterpret_cast<std::uintptr_t>(
            region.BaseAddress
        );
        const auto query_size = static_cast<std::size_t>(region.RegionSize);
        const auto query_end = query_base >
                std::numeric_limits<std::uintptr_t>::max() - query_size
            ? std::numeric_limits<std::uintptr_t>::max()
            : query_base + query_size;
        const auto base = std::max(query_base, scan_start);
        const auto end = std::min(query_end, scan_end);
        const auto size = end > base
            ? static_cast<std::size_t>(end - base)
            : 0U;
        if (size != 0U && readable_region(region) &&
            (!options.private_only || region.Type == MEM_PRIVATE)) {
            std::size_t offset{};
            std::size_t carried{};
            while (offset < size && scanned < options.max_bytes) {
                const auto request = std::min(chunk_size, size - offset);
                SIZE_T received{};
                const auto read_ok = ReadProcessMemory(
                    process,
                    reinterpret_cast<const void*>(base + offset),
                    buffer.data() + carried,
                    request,
                    &received
                ) != FALSE;
                if (!read_ok || received == 0U) {
                    carried = 0U;
                    offset += request;
                    continue;
                }
                const auto available = carried + static_cast<std::size_t>(
                    received
                );
                const auto buffer_base = base + offset - carried;
                for (auto& pattern : patterns) {
                    if (pattern.hits >= options.max_hits_per_pattern ||
                        pattern.bytes.empty() ||
                        available < pattern.bytes.size()) {
                        continue;
                    }
                    auto search = buffer.begin();
                    const auto pattern_end = buffer.begin() + available;
                    while (search != pattern_end &&
                           pattern.hits < options.max_hits_per_pattern) {
                        const auto hit = std::search(
                            search,
                            pattern_end,
                            pattern.bytes.begin(),
                            pattern.bytes.end()
                        );
                        if (hit == pattern_end) {
                            break;
                        }
                        const auto hit_offset = static_cast<std::size_t>(
                            hit - buffer.begin()
                        );
                        if (hit_offset + pattern.bytes.size() > carried) {
                            print_hit(
                                pattern,
                                buffer_base + hit_offset,
                                region,
                                module
                            );
                            pattern.addresses.push_back(
                                buffer_base + hit_offset
                            );
                            ++pattern.hits;
                        }
                        search = hit + 1;
                    }
                }
                scanned += received;
                carried = std::min(overlap, available);
                if (carried != 0U) {
                    std::memmove(
                        buffer.data(),
                        buffer.data() + available - carried,
                        carried
                    );
                }
                offset += received;
                if (received < request) {
                    offset += request - received;
                    carried = 0U;
                }
            }
        }
        if (query_end == std::numeric_limits<std::uintptr_t>::max()) {
            break;
        }
        const auto next = query_end;
        if (next <= address) {
            break;
        }
        address = next;
    }
    return scanned;
}

void print_reference_context(
    const HANDLE process,
    const std::uintptr_t field_address
) {
    constexpr std::size_t before = 16U;
    constexpr std::size_t byte_count = 48U;
    const auto start = field_address >= before
        ? field_address - before
        : 0U;
    std::array<std::byte, byte_count> bytes{};
    SIZE_T received{};
    if (ReadProcessMemory(
            process,
            reinterpret_cast<const void*>(start),
            bytes.data(),
            bytes.size(),
            &received
        ) == FALSE || received == 0U) {
        return;
    }
    std::cout << "  bytes@0x" << std::hex << start << ":";
    for (std::size_t index = 0; index < received; ++index) {
        std::cout << ' ' << std::setw(2) << std::setfill('0')
                  << std::to_integer<unsigned int>(bytes[index]);
    }
    std::cout << std::setfill(' ') << std::dec << "\n";
}

void find_module_references(
    const HANDLE process,
    const ModuleRange& module,
    const std::vector<std::pair<std::string, std::uintptr_t>>& targets
) {
    if (targets.empty()) {
        return;
    }
    constexpr std::size_t chunk_size = 4U * 1024U * 1024U;
    constexpr std::size_t overlap = sizeof(std::uint64_t) - 1U;
    std::vector<std::byte> buffer(chunk_size + overlap);
    const auto module_end = module.base + module.size;
    std::uintptr_t address = module.base;
    MEMORY_BASIC_INFORMATION region{};
    std::cout << "reference scan:\n";
    while (address < module_end && VirtualQueryEx(
               process,
               reinterpret_cast<const void*>(address),
               &region,
               sizeof(region)
           ) == sizeof(region)) {
        const auto query_base = reinterpret_cast<std::uintptr_t>(
            region.BaseAddress
        );
        const auto query_size = static_cast<std::size_t>(region.RegionSize);
        const auto query_end = query_base + query_size;
        const auto base = std::max(query_base, module.base);
        const auto end = std::min(query_end, module_end);
        const auto size = end > base
            ? static_cast<std::size_t>(end - base)
            : 0U;
        if (size != 0U && readable_region(region)) {
            std::size_t offset{};
            std::size_t carried{};
            while (offset < size) {
                const auto request = std::min(chunk_size, size - offset);
                SIZE_T received{};
                if (ReadProcessMemory(
                        process,
                        reinterpret_cast<const void*>(base + offset),
                        buffer.data() + carried,
                        request,
                        &received
                    ) == FALSE || received == 0U) {
                    carried = 0U;
                    offset += request;
                    continue;
                }
                const auto available = carried + static_cast<std::size_t>(
                    received
                );
                const auto buffer_base = base + offset - carried;
                for (std::size_t index = 0; index + sizeof(std::int32_t) <=
                     available; ++index) {
                    const auto is_new = index + sizeof(std::int32_t) > carried;
                    if (!is_new) {
                        continue;
                    }
                    const auto field_address = buffer_base + index;
                    std::int32_t displacement{};
                    std::memcpy(
                        &displacement,
                        buffer.data() + index,
                        sizeof(displacement)
                    );
                    const auto relative_target = static_cast<std::int64_t>(
                        field_address + sizeof(displacement)
                    ) + displacement;
                    std::uint64_t pointer_value{};
                    const auto has_pointer = index + sizeof(pointer_value) <=
                        available;
                    if (has_pointer) {
                        std::memcpy(
                            &pointer_value,
                            buffer.data() + index,
                            sizeof(pointer_value)
                        );
                    }
                    for (const auto& [label, target] : targets) {
                        const auto relative_match = relative_target >= 0 &&
                            static_cast<std::uint64_t>(relative_target) ==
                                target;
                        const auto pointer_match = has_pointer &&
                            pointer_value == target;
                        if (!relative_match && !pointer_match) {
                            continue;
                        }
                        std::cout << "  " << label << ' '
                                  << (pointer_match ? "abs64" : "rel32")
                                  << " field=0x" << std::hex
                                  << field_address << " moduleRva=0x"
                                  << field_address - module.base << std::dec
                                  << "\n";
                        print_reference_context(process, field_address);
                    }
                }
                carried = std::min(overlap, available);
                if (carried != 0U) {
                    std::memmove(
                        buffer.data(),
                        buffer.data() + available - carried,
                        carried
                    );
                }
                offset += received;
                if (received < request) {
                    offset += request - received;
                    carried = 0U;
                }
            }
        }
        if (query_end <= address) {
            break;
        }
        address = query_end;
    }
}

void inspect_object_candidate(
    const HANDLE process,
    const std::uintptr_t address
) {
    MEMORY_BASIC_INFORMATION region{};
    if (VirtualQueryEx(
            process,
            reinterpret_cast<const void*>(address),
            &region,
            sizeof(region)
        ) != sizeof(region) || region.Type != MEM_PRIVATE) {
        return;
    }
    std::array<std::uint64_t, 16> object{};
    SIZE_T received{};
    if (ReadProcessMemory(
            process,
            reinterpret_cast<const void*>(address),
            object.data(),
            sizeof(object),
            &received
        ) == FALSE || received < 16U) {
        return;
    }
    std::cout << "private object candidate address=0x" << std::hex
              << address << "\n";
    const auto qword_count = static_cast<std::size_t>(received) /
        sizeof(std::uint64_t);
    for (std::size_t index = 0; index < qword_count; ++index) {
        std::cout << "  +0x" << std::setw(2) << index * 8U << " = 0x"
                  << object[index] << "\n";
    }
    const auto tree = object[1];
    std::array<std::uint64_t, 10> node{};
    received = 0U;
    if (tree != 0U && ReadProcessMemory(
            process,
            reinterpret_cast<const void*>(tree),
            node.data(),
            sizeof(node),
            &received
        ) != FALSE && received >= 24U) {
        std::cout << "  tree@0x" << tree << "\n";
        const auto node_qwords = static_cast<std::size_t>(received) /
            sizeof(std::uint64_t);
        for (std::size_t index = 0; index < node_qwords; ++index) {
            std::cout << "    +0x" << std::setw(2) << index * 8U
                      << " = 0x" << node[index] << "\n";
        }
    }
    std::cout << std::dec;
}

struct RemoteVectorLayout {
    std::uintptr_t begin{};
    std::uintptr_t end{};
    std::uintptr_t capacity{};
};

struct LocatedLodControls {
    std::uintptr_t address{};
    RemoteVectorLayout distance_vector;
    std::vector<float> distances;
    std::vector<std::int32_t> standard;
    std::vector<std::int32_t> busy;
    std::array<std::uint32_t, 6> scalars{};
};

[[nodiscard]] std::optional<std::size_t> vector_element_count(
    const RemoteVectorLayout& vector,
    const std::size_t element_size
) {
    constexpr std::uintptr_t maximum_user_address = 0x00007fffffffffffULL;
    if (vector.begin < 0x10000U || vector.begin > maximum_user_address ||
        vector.end < vector.begin || vector.capacity < vector.end ||
        vector.capacity > maximum_user_address ||
        (vector.end - vector.begin) % element_size != 0U ||
        (vector.capacity - vector.begin) % element_size != 0U) {
        return std::nullopt;
    }
    const auto count = static_cast<std::size_t>(
        (vector.end - vector.begin) / element_size
    );
    const auto capacity = static_cast<std::size_t>(
        (vector.capacity - vector.begin) / element_size
    );
    if (count < 1U || count > 32U || capacity < count || capacity > 64U) {
        return std::nullopt;
    }
    return count;
}

template <typename Value>
[[nodiscard]] std::optional<std::vector<Value>> read_remote_vector(
    const HANDLE process,
    const RemoteVectorLayout& layout,
    const std::size_t count
) {
    std::vector<Value> values(count);
    SIZE_T received{};
    const auto byte_count = count * sizeof(Value);
    if (ReadProcessMemory(
            process,
            reinterpret_cast<const void*>(layout.begin),
            values.data(),
            byte_count,
            &received
        ) == FALSE || received != byte_count) {
        return std::nullopt;
    }
    return values;
}

[[nodiscard]] bool plausible_switch_distances(
    const std::vector<float>& values
) {
    bool has_meaningful_distance = false;
    bool ascending = true;
    bool descending = true;
    for (std::size_t index = 0U; index < values.size(); ++index) {
        const auto value = values[index];
        if (!std::isfinite(value) || value < 0.0F || value > 100000.0F) {
            return false;
        }
        if (value != 0.0F && value < 0.001F) {
            return false;
        }
        has_meaningful_distance = has_meaningful_distance || value >= 1.0F;
        if (index != 0U) {
            ascending = ascending && value >= values[index - 1U];
            descending = descending && value <= values[index - 1U];
        }
    }
    return has_meaningful_distance && (ascending || descending);
}

[[nodiscard]] bool plausible_car_rendering_parent(
    const std::byte* const bytes
) {
    const auto u32_value = [&](const std::size_t offset) {
        std::uint32_t value{};
        std::memcpy(&value, bytes + offset, sizeof(value));
        return value;
    };
    if (u32_value(0x00U) > 1U || u32_value(0x20U) > 1U ||
        u32_value(0x2cU) > 1U) {
        return false;
    }
    for (const auto offset : {0x04U, 0x08U, 0x0cU, 0x10U, 0x14U}) {
        std::int32_t value{};
        std::memcpy(&value, bytes + offset, sizeof(value));
        if (value < -32 || value > 256) {
            return false;
        }
    }
    for (const auto offset : {0x18U, 0x1cU, 0x24U, 0x28U, 0x30U, 0x34U}) {
        float value{};
        std::memcpy(&value, bytes + offset, sizeof(value));
        if (!std::isfinite(value) || std::abs(value) > 1000000.0F) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool plausible_capacities(
    const std::vector<std::int32_t>& values
) {
    return std::all_of(values.begin(), values.end(), [](const auto value) {
        return value >= 0 && value <= 1000000;
    });
}

[[nodiscard]] bool plausible_lod_trailing_fields(
    const std::array<std::uint32_t, 6>& fields
) {
    std::array<float, 6> values{};
    std::memcpy(values.data(), fields.data(), sizeof(values));
    for (const auto index : {0U, 1U, 2U, 4U, 5U}) {
        if (!std::isfinite(values[index]) || values[index] < 0.0F ||
            values[index] > 100000.0F) {
            return false;
        }
    }
    return values[0] >= 0.1F && values[1] > 0.0F &&
        values[2] > 0.0F && values[5] > 0.0F &&
        fields[3] <= 1000000U;
}

void print_lod_control_candidate(
    const std::uintptr_t address,
    const std::vector<float>& distances,
    const std::vector<std::int32_t>& standard,
    const std::vector<std::int32_t>& busy,
    const std::array<std::uint32_t, 6>& scalars
) {
    std::cout << "CarLODControls candidate address=0x" << std::hex
              << address << std::dec << "\n  PreferredSwitchDistances:";
    for (const auto value : distances) {
        std::cout << ' ' << value;
    }
    std::cout << "\n  StandardCapacityPerLOD:";
    for (const auto value : standard) {
        std::cout << ' ' << value;
    }
    std::cout << "\n  BusyCapacityPerLOD:";
    for (const auto value : busy) {
        std::cout << ' ' << value;
    }
    std::cout << "\n  trailing fields (float / u32):";
    for (const auto bits : scalars) {
        float value{};
        std::memcpy(&value, &bits, sizeof(value));
        std::cout << ' ' << value << "/" << bits;
    }
    std::cout << "\n";
}

[[nodiscard]] std::vector<LocatedLodControls> scan_car_lod_controls(
    const HANDLE process,
    const std::size_t maximum_hits
) {
    constexpr std::size_t maximum_region_size = 256U * 1024U * 1024U;
    constexpr std::size_t minimum_region_size = 64U * 1024U * 1024U;
    constexpr std::size_t structure_size = 0x60U;
    std::uintptr_t address{};
    MEMORY_BASIC_INFORMATION region{};
    std::vector<LocatedLodControls> candidates;
    std::uint64_t scanned{};
    while (candidates.size() < maximum_hits && VirtualQueryEx(
               process,
               reinterpret_cast<const void*>(address),
               &region,
               sizeof(region)
           ) == sizeof(region)) {
        const auto base = reinterpret_cast<std::uintptr_t>(region.BaseAddress);
        const auto size = static_cast<std::size_t>(region.RegionSize);
        if (region.Type == MEM_PRIVATE && readable_region(region) &&
            size <= maximum_region_size && size > minimum_region_size &&
            size >= structure_size) {
            std::vector<std::byte> bytes(size);
            SIZE_T received{};
            if (ReadProcessMemory(
                    process,
                    reinterpret_cast<const void*>(base),
                    bytes.data(),
                    size,
                    &received
                ) != FALSE && received >= structure_size) {
                scanned += received;
                for (std::size_t offset = 0U;
                     offset + structure_size <= received &&
                     candidates.size() < maximum_hits;
                     offset += alignof(std::uintptr_t)) {
                    constexpr std::size_t lod_controls_offset = 0x98U;
                    if (offset < lod_controls_offset ||
                        !plausible_car_rendering_parent(
                            bytes.data() + offset - lod_controls_offset
                        )) {
                        continue;
                    }
                    std::array<RemoteVectorLayout, 3> vectors{};
                    std::memcpy(
                        vectors.data(),
                        bytes.data() + offset,
                        sizeof(vectors)
                    );
                    const auto distance_count = vector_element_count(
                        vectors[0], sizeof(float)
                    );
                    const auto standard_count = vector_element_count(
                        vectors[1], sizeof(std::int32_t)
                    );
                    const auto busy_count = vector_element_count(
                        vectors[2], sizeof(std::int32_t)
                    );
                    if (!distance_count.has_value() ||
                        !standard_count.has_value() ||
                        !busy_count.has_value() ||
                        *standard_count != *busy_count ||
                        *distance_count < 2U) {
                        continue;
                    }
                    const auto distances = read_remote_vector<float>(
                        process, vectors[0], *distance_count
                    );
                    const auto standard = read_remote_vector<std::int32_t>(
                        process, vectors[1], *standard_count
                    );
                    const auto busy = read_remote_vector<std::int32_t>(
                        process, vectors[2], *busy_count
                    );
                    if (!distances.has_value() || !standard.has_value() ||
                        !busy.has_value() ||
                        !plausible_switch_distances(*distances) ||
                        !plausible_capacities(*standard) ||
                        !plausible_capacities(*busy)) {
                        continue;
                    }
                    std::array<std::uint32_t, 6> scalars{};
                    std::memcpy(
                        scalars.data(),
                        bytes.data() + offset + 0x48U,
                        sizeof(scalars)
                    );
                    const auto has_capacity = std::any_of(
                            standard->begin(),
                            standard->end(),
                            [](const auto value) { return value > 0; }
                        ) ||
                        std::any_of(
                            busy->begin(),
                            busy->end(),
                            [](const auto value) { return value > 0; }
                        );
                    if (!has_capacity ||
                        !plausible_lod_trailing_fields(scalars)) {
                        continue;
                    }
                    print_lod_control_candidate(
                        base + offset,
                        *distances,
                        *standard,
                        *busy,
                        scalars
                    );
                    candidates.push_back(LocatedLodControls{
                        base + offset,
                        vectors[0],
                        *distances,
                        *standard,
                        *busy,
                        scalars,
                    });
                }
            }
        }
        if (base > std::numeric_limits<std::uintptr_t>::max() - size) {
            break;
        }
        const auto next = base + size;
        if (next <= address) {
            break;
        }
        address = next;
    }
    std::cout << "CarLODControls structural bytes scanned: " << scanned
              << " hits=" << candidates.size() << "\n";
    return candidates;
}

[[nodiscard]] float float_from_bits(const std::uint32_t bits) {
    float value{};
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

[[nodiscard]] bool approximately_equal(
    const float left,
    const float right
) {
    return std::abs(left - right) <=
        0.0001F * std::max(1.0F, std::abs(right));
}

[[nodiscard]] std::optional<float> known_lod_scale(
    const LocatedLodControls& candidate
) {
    constexpr std::array<float, 7> baseline_distances{
        0.0F, 22.5F, 37.5F, 75.0F, 112.5F, 125.0F, 1000.0F,
    };
    constexpr std::array<std::int32_t, 7> baseline_standard{
        0, 3, 3, 3, 1000, 1000, 1000,
    };
    constexpr std::array<std::int32_t, 7> baseline_busy{
        0, 2, 3, 3, 6, 1000, 1000,
    };
    if (candidate.distances.size() != baseline_distances.size() ||
        candidate.standard.size() != baseline_standard.size() ||
        candidate.busy.size() != baseline_busy.size() ||
        !std::equal(
            candidate.standard.begin(),
            candidate.standard.end(),
            baseline_standard.begin()
        ) ||
        !std::equal(
            candidate.busy.begin(),
            candidate.busy.end(),
            baseline_busy.begin()
        ) ||
        !approximately_equal(candidate.distances.front(), 0.0F) ||
        !approximately_equal(candidate.distances.back(), 1000.0F)) {
        return std::nullopt;
    }
    const auto scale = candidate.distances[1] / baseline_distances[1];
    if (!std::isfinite(scale) || scale < 0.5F || scale > 5.0F) {
        return std::nullopt;
    }
    for (std::size_t index = 1U; index + 1U < baseline_distances.size();
         ++index) {
        if (!approximately_equal(
                candidate.distances[index],
                baseline_distances[index] * scale
            )) {
            return std::nullopt;
        }
    }
    if (!approximately_equal(float_from_bits(candidate.scalars[0]),
                             22.5F * scale) ||
        !approximately_equal(float_from_bits(candidate.scalars[1]), 20.0F) ||
        !approximately_equal(float_from_bits(candidate.scalars[2]), 2.0F) ||
        candidate.scalars[3] != 25U ||
        !approximately_equal(float_from_bits(candidate.scalars[4]), 75.0F) ||
        !approximately_equal(float_from_bits(candidate.scalars[5]), 100.0F)) {
        return std::nullopt;
    }
    return scale;
}

[[nodiscard]] bool write_exact(
    const HANDLE process,
    const std::uintptr_t address,
    const void* const data,
    const std::size_t byte_count
) {
    SIZE_T written{};
    return WriteProcessMemory(
               process,
               reinterpret_cast<void*>(address),
               data,
               byte_count,
               &written
           ) != FALSE && written == byte_count;
}

void set_verified_lod_scale(
    const HANDLE process,
    const std::vector<LocatedLodControls>& candidates,
    const float target_scale
) {
    constexpr std::array<float, 7> baseline_distances{
        0.0F, 22.5F, 37.5F, 75.0F, 112.5F, 125.0F, 1000.0F,
    };
    std::vector<const LocatedLodControls*> verified;
    for (const auto& candidate : candidates) {
        if (known_lod_scale(candidate).has_value()) {
            verified.push_back(&candidate);
        }
    }
    if (verified.empty()) {
        throw std::runtime_error(
            "no exact FH6 CarLODControls signatures were verified"
        );
    }
    std::array<float, 7> target_distances = baseline_distances;
    for (std::size_t index = 1U; index + 1U < target_distances.size();
         ++index) {
        target_distances[index] *= target_scale;
    }
    const auto target_focus_distance = 22.5F * target_scale;
    const auto rollback = [&] {
        for (const auto* const candidate : verified) {
            (void)write_exact(
                process,
                candidate->distance_vector.begin,
                candidate->distances.data(),
                candidate->distances.size() * sizeof(float)
            );
            const auto original_focus = float_from_bits(
                candidate->scalars[0]
            );
            (void)write_exact(
                process,
                candidate->address + 0x48U,
                &original_focus,
                sizeof(original_focus)
            );
        }
    };
    for (const auto* const candidate : verified) {
        if (!write_exact(
                process,
                candidate->distance_vector.begin,
                target_distances.data(),
                sizeof(target_distances)
            ) ||
            !write_exact(
                process,
                candidate->address + 0x48U,
                &target_focus_distance,
                sizeof(target_focus_distance)
            )) {
            const auto error = GetLastError();
            rollback();
            throw std::runtime_error(
                "LOD write failed and was rolled back; Windows error " +
                std::to_string(error)
            );
        }
    }
    for (const auto* const candidate : verified) {
        const auto distances = read_remote_vector<float>(
            process,
            candidate->distance_vector,
            target_distances.size()
        );
        float focus{};
        SIZE_T received{};
        const auto focus_ok = ReadProcessMemory(
            process,
            reinterpret_cast<const void*>(candidate->address + 0x48U),
            &focus,
            sizeof(focus),
            &received
        ) != FALSE && received == sizeof(focus);
        if (!distances.has_value() || !std::equal(
                distances->begin(),
                distances->end(),
                target_distances.begin()
            ) || !focus_ok || !approximately_equal(
                focus,
                target_focus_distance
            )) {
            rollback();
            throw std::runtime_error(
                "LOD write verification failed and was rolled back"
            );
        }
    }
    std::cout << "verified live CarLODControls copies updated: "
              << verified.size() << " scale=" << target_scale << "\n";
    std::cout << "new PreferredSwitchDistances:";
    for (const auto value : target_distances) {
        std::cout << ' ' << value;
    }
    std::cout << "\nnew FocusCarHighQualitySwitchDistance: "
              << target_focus_distance << "\n";
}

}  // namespace

int main(const int argc, char** const argv) {
    try {
        const auto options = parse_options(argc, argv);
        const auto process_id = options.process_id.has_value()
            ? *options.process_id
            : wait_for_fh6(std::chrono::milliseconds{options.wait_ms});
        auto process_access = PROCESS_QUERY_INFORMATION | PROCESS_VM_READ;
        if (options.set_lod_scale.has_value()) {
            process_access |= PROCESS_VM_WRITE | PROCESS_VM_OPERATION;
        }
        const auto process = OpenProcess(
            process_access,
            FALSE,
            process_id
        );
        if (process == nullptr) {
            throw std::runtime_error(
                "OpenProcess(read-only) failed with Windows error " +
                std::to_string(GetLastError())
            );
        }
        const auto module = find_main_module(process, process_id);
        std::cout << "FH6 process: " << process_id << "\n";
        if (module.has_value()) {
            std::cout << "main module: 0x" << std::hex << module->base
                      << " size=0x" << module->size << std::dec << std::endl;
        }
        if (options.module_only && !module.has_value()) {
            CloseHandle(process);
            throw std::runtime_error(
                "--module-only requires the FH6 main module"
            );
        }
        if (options.scan_car_lod_controls) {
            const auto candidates = scan_car_lod_controls(
                process,
                options.max_hits_per_pattern
            );
            if (options.set_lod_scale.has_value()) {
                set_verified_lod_scale(
                    process,
                    candidates,
                    *options.set_lod_scale
                );
            }
            CloseHandle(process);
            return 0;
        }
        auto patterns = lod_patterns();
        if (!options.vtable_rvas.empty()) {
            patterns.clear();
            for (const auto rva : options.vtable_rvas) {
                if (!module.has_value() || rva >= module->size) {
                    CloseHandle(process);
                    throw std::runtime_error(
                        "vtable RVA requires a valid in-module address"
                    );
                }
                std::ostringstream label;
                label << "vtable:rva0x" << std::hex << rva;
                const std::array<std::uint64_t, 1> value{
                    static_cast<std::uint64_t>(module->base + rva),
                };
                patterns.push_back(Pattern{
                    label.str(),
                    numeric_bytes(value),
                });
            }
        }
        const auto scan_start = options.module_only ? module->base : 0U;
        const auto scan_end = options.module_only
            ? module->base + module->size
            : std::numeric_limits<std::uintptr_t>::max();
        const auto scanned = scan_process(
            process,
            module,
            options,
            patterns,
            scan_start,
            scan_end
        );
        std::cout << "bytes scanned: " << scanned << "\n";
        for (const auto& pattern : patterns) {
            std::cout << pattern.label << " hits=" << pattern.hits << "\n";
        }
        if (!options.vtable_rvas.empty()) {
            for (const auto& pattern : patterns) {
                for (const auto address : pattern.addresses) {
                    inspect_object_candidate(process, address);
                }
            }
        }
        if (options.module_only && module.has_value()) {
            std::vector<std::pair<std::string, std::uintptr_t>> targets;
            for (const auto& pattern : patterns) {
                if (pattern.label != "ascii:CarFocusLODMinMax" &&
                    pattern.label != "ascii:CarNonFocusLODMinMax") {
                    continue;
                }
                for (const auto address : pattern.addresses) {
                    targets.emplace_back(pattern.label, address);
                }
            }
            for (const auto rva : options.xref_rvas) {
                if (rva >= module->size) {
                    throw std::runtime_error("xref RVA is outside the module");
                }
                std::ostringstream label;
                label << "manual:rva0x" << std::hex << rva;
                targets.emplace_back(label.str(), module->base + rva);
            }
            find_module_references(process, *module, targets);
        }
        CloseHandle(process);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "xrfb-lod-probe: " << error.what() << "\n";
        return 1;
    }
}

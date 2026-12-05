#pragma once

#include "fh6_history_profile.hpp"

namespace xrfb::fh6::optional_history_profile {
// Optional native groups have independent caches: partial discovery must never
// turn a complete camera/view profile into permission to install another hook.
struct Location {
    std::string_view name;
    std::size_t code_size{};
};

template<std::size_t N>
std::optional<std::array<std::uintptr_t, N>> load(
    HMODULE module, const std::wstring_view identity, const wchar_t* filename,
    const std::array<Location, N>& locations) {
    using namespace history_profile;
    auto file = path();
    const auto img = history_scan::image(module);
    const auto stamp = timestamp(module);
    if (!file || !img || !stamp) return std::nullopt;
    file->replace_filename(filename);
    std::ifstream stream(*file);
    std::string line;
    std::uint64_t size{}, saved_stamp{};
    if (!std::getline(stream, line) || line != "schema=1" ||
        !std::getline(stream, line) || line != "identity=" + package_key(identity) ||
        !value(stream, "image_size", size) || size != img->size ||
        !value(stream, "timestamp", saved_stamp) || saved_stamp != *stamp) return std::nullopt;
    std::array<std::uintptr_t, N> result{};
    for (std::size_t i{}; i < N; ++i) {
        const auto& location = locations[i];
        std::uint64_t rva{}, saved_hash{};
        if (!value(stream, location.name, rva) || !rva || rva >= img->size) return std::nullopt;
        result[i] = img->base + rva;
        bool valid_section{};
        const auto bytes = location.code_size ? location.code_size : sizeof(std::uintptr_t);
        for (const auto& section : img->sections)
            if (section.executable == (location.code_size != 0) && section.size >= bytes &&
                result[i] >= section.begin && result[i] - section.begin <= section.size - bytes)
                valid_section = true;
        if (!valid_section) return std::nullopt;
        if (location.code_size) {
            const auto hash = fingerprint(result[i], location.code_size);
            if (!hash || !value(stream, std::string(location.name) + "_hash", saved_hash) ||
                saved_hash != *hash) return std::nullopt;
        }
    }
    return result;
}

template<std::size_t N>
bool save(HMODULE module, const std::wstring_view identity, const wchar_t* filename,
          const std::array<Location, N>& locations, const std::array<std::uintptr_t, N>& addresses) {
    using namespace history_profile;
    auto file = path();
    const auto img = history_scan::image(module);
    const auto stamp = timestamp(module);
    if (!file || !img || !stamp) return false;
    file->replace_filename(filename);
    std::array<std::uint64_t, N> hashes{};
    for (std::size_t i{}; i < N; ++i) {
        if (!history_scan::in_image(*img, addresses[i], locations[i].code_size ? locations[i].code_size : 8))
            return false;
        if (locations[i].code_size) {
            const auto hash = fingerprint(addresses[i], locations[i].code_size);
            if (!hash) return false;
            hashes[i] = *hash;
        }
    }
    std::filesystem::create_directories(file->parent_path());
    auto temporary = *file;
    temporary += L".tmp-" + std::to_wstring(GetCurrentProcessId());
    {
        std::ofstream stream(temporary, std::ios::trunc);
        stream << "schema=1\nidentity=" << package_key(identity) << '\n' << std::hex
            << "image_size=" << img->size << "\ntimestamp=" << *stamp << '\n';
        for (std::size_t i{}; i < N; ++i) {
            stream << locations[i].name << '=' << addresses[i] - img->base << '\n';
            if (locations[i].code_size)
                stream << locations[i].name << "_hash=" << hashes[i] << '\n';
        }
        stream.flush();
        if (!stream) { stream.close(); DeleteFileW(temporary.c_str()); return false; }
    }
    if (MoveFileExW(temporary.c_str(), file->c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
    DeleteFileW(temporary.c_str());
    return false;
}
} // namespace xrfb::fh6::optional_history_profile

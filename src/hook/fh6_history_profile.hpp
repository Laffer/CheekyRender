#pragma once

#include "fh6_view_history_scan.hpp"
#include <appmodel.h>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace xrfb::fh6::history_profile {
using Addresses = view_history_scan::Addresses;

// Package identity is a cache key, not a renderer ABI requirement. Steam has
// no Windows package; use its executable version and retain the PE timestamp,
// image size, code fingerprints and pointer-slot checks below.
inline std::optional<std::wstring> executable_identity(HMODULE module) {
    std::array<wchar_t, 512> package{};
    UINT32 length = static_cast<UINT32>(package.size());
    const auto status = GetCurrentPackageFullName(&length, package.data());
    if (status == ERROR_SUCCESS) {
        if (!std::wstring_view(package.data()).starts_with(L"Microsoft.ForteBaseGame_"))
            return std::nullopt;
        return std::wstring(package.data());
    }
    if (status != APPMODEL_ERROR_NO_PACKAGE) return std::nullopt;
    std::array<wchar_t, 32768> filename{};
    const auto count = GetModuleFileNameW(module, filename.data(), static_cast<DWORD>(filename.size()));
    if (!count || count >= filename.size() ||
        _wcsicmp(std::filesystem::path(filename.data()).filename().c_str(), L"ForzaHorizon6.exe") != 0)
        return std::nullopt;
    DWORD ignored{};
    const auto size = GetFileVersionInfoSizeW(filename.data(), &ignored);
    if (!size) return std::nullopt;
    std::vector<std::uint8_t> info(size);
    if (!GetFileVersionInfoW(filename.data(), 0, size, info.data())) return std::nullopt;
    void* value{};
    UINT value_size{};
    if (!VerQueryValueW(info.data(), L"\\", &value, &value_size) ||
        !value || value_size < sizeof(VS_FIXEDFILEINFO)) return std::nullopt;
    const auto& version = *static_cast<const VS_FIXEDFILEINFO*>(value);
    if (version.dwSignature != VS_FFI_SIGNATURE) return std::nullopt;
    return L"unpackaged:ForzaHorizon6.exe:" +
        std::to_wstring(HIWORD(version.dwFileVersionMS)) + L"." +
        std::to_wstring(LOWORD(version.dwFileVersionMS)) + L"." +
        std::to_wstring(HIWORD(version.dwFileVersionLS)) + L"." +
        std::to_wstring(LOWORD(version.dwFileVersionLS));
}
inline constexpr std::array names{
    "publication", "application", "render", "jitter_sampler_function",
    "setup", "post_render", "assignment", "geometry_reader", "temporal_advance",
    "geometry_writer", "jitter_call", "jitter_store", "live_sampler",
    "publication_slot", "application_slot_1", "application_slot_2", "application_slot_3",
    "render_slot", "setup_slot", "post_render_slot"};

inline std::array<std::uintptr_t, 20> locations(const Addresses& a) noexcept {
    return {a.publish,a.apply,a.render,a.jitter,a.setup,a.post,a.assign,
        a.geometry_read,a.advance,a.geometry_writer,a.jitter_call,a.jitter_store,a.sampler,
        a.slots[0],a.slots[1],a.slots[2],a.slots[3],a.slots[4],a.slots[5],a.slots[6]};
}
inline std::optional<std::filesystem::path> path() {
    std::array<wchar_t, 32768> value{};
    const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", value.data(),
        static_cast<DWORD>(value.size()));
    if (!length || length >= value.size()) return std::nullopt;
    return std::filesystem::path(value.data()) / L"CheekyRender" / L"fh6-history-profile.ini";
}
inline std::string package_key(const std::wstring_view package) {
    return std::string(package.begin(), package.end()); // Both supported identity formats are ASCII.
}
inline std::optional<std::uint32_t> timestamp(HMODULE module) noexcept {
    const auto base = reinterpret_cast<std::uintptr_t>(module);
    const auto dos = history_scan::get<IMAGE_DOS_HEADER>(base);
    if (!dos || dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000) return std::nullopt;
    const auto nt = history_scan::get<IMAGE_NT_HEADERS64>(base + dos->e_lfanew);
    if (!nt || nt->Signature != IMAGE_NT_SIGNATURE) return std::nullopt;
    return nt->FileHeader.TimeDateStamp;
}
inline std::optional<std::uint64_t> fingerprint(const std::uintptr_t at, const std::size_t size) noexcept {
    std::array<std::uint8_t, 64> bytes{};
    if (size > bytes.size() || !history_scan::read(at, bytes.data(), size)) return std::nullopt;
    std::uint64_t hash = 14695981039346656037ULL;
    for (std::size_t i{}; i < size; ++i) { hash ^= bytes[i]; hash *= 1099511628211ULL; }
    return hash;
}
inline constexpr std::array<std::size_t, 12> code_sizes{64,64,64,64,64,64,64,16,56,16,5,7};
inline bool value(std::istream& stream, const std::string_view key, std::uint64_t& result) {
    std::string line;
    if (!std::getline(stream, line)) return false;
    const std::string prefix = std::string(key) + '=';
    if (!line.starts_with(prefix)) return false;
    const auto parsed = std::from_chars(line.data() + prefix.size(), line.data() + line.size(), result, 16);
    return parsed.ec == std::errc{} && parsed.ptr == line.data() + line.size();
}

// This is only a validated startup cache. A cache miss never installs newly
// discovered hooks in the running session; save() requires a restart instead.
inline std::optional<Addresses> load(HMODULE module, const std::wstring_view package) {
    const auto file = path();
    const auto img = history_scan::image(module);
    const auto stamp = timestamp(module);
    if (!file || !img || !stamp) return std::nullopt;
    std::ifstream stream(*file);
    std::string line;
    if (!std::getline(stream, line) || line != "schema=1" ||
        !std::getline(stream, line) || line != "package=" + package_key(package)) return std::nullopt;
    std::uint64_t size{}, saved_stamp{};
    if (!value(stream, "image_size", size) || size != img->size ||
        !value(stream, "timestamp", saved_stamp) || saved_stamp != *stamp) return std::nullopt;
    std::array<std::uintptr_t, 20> at{};
    for (std::size_t i{}; i < at.size(); ++i) {
        std::uint64_t rva{};
        if (!value(stream, names[i], rva) || !rva || rva >= img->size) return std::nullopt;
        at[i] = img->base + rva;
    }
    for (std::size_t i{}; i < code_sizes.size(); ++i) {
        std::uint64_t saved_hash{};
        const auto hash = fingerprint(at[i], code_sizes[i]);
        if (!history_scan::in_image(*img, at[i], code_sizes[i]) || !hash ||
            !value(stream, std::string(names[i]) + "_hash", saved_hash) || saved_hash != *hash)
            return std::nullopt;
    }
    // The sampler can be uninitialized at startup. Validate its writable image
    // storage here; render-time guards validate the live values before use.
    bool sampler_storage{};
    for (const auto& section : img->sections)
        if (!section.executable && section.writable && section.size >= 0x848 &&
            at[12] >= section.begin && at[12] - section.begin <= section.size - 0x848)
            sampler_storage = true;
    if (!sampler_storage) return std::nullopt;
    constexpr std::array<unsigned, 7> targets{0,1,1,1,2,4,5};
    for (std::size_t i{}; i < targets.size(); ++i)
        if ((at[13+i] & 7U) || !history_scan::in_image(*img, at[13+i], 8) ||
            history_scan::get<std::uintptr_t>(at[13+i]) != at[targets[i]]) return std::nullopt;
    return Addresses{at[12],at[0],at[1],at[2],at[4],at[5],at[3],at[6],
        {at[13],at[14],at[15],at[16],at[17],at[18],at[19]},at[7],at[8],at[9],at[10],at[11]};
}

inline bool save(HMODULE module, const std::wstring_view package, const Addresses& addresses) {
    const auto file = path();
    const auto img = history_scan::image(module);
    const auto stamp = timestamp(module);
    if (!file || !img || !stamp) return false;
    const auto at = locations(addresses);
    std::array<std::uint64_t, code_sizes.size()> hashes{};
    for (std::size_t i{}; i < hashes.size(); ++i) {
        const auto hash = fingerprint(at[i], code_sizes[i]);
        if (!hash) return false;
        hashes[i] = *hash;
    }
    std::filesystem::create_directories(file->parent_path());
    auto temporary = *file;
    temporary += L".tmp-" + std::to_wstring(GetCurrentProcessId());
    {
        std::ofstream stream(temporary, std::ios::trunc);
        stream << "schema=1\npackage=" << package_key(package) << '\n' << std::hex
            << "image_size=" << img->size << "\ntimestamp=" << *stamp << '\n';
        for (std::size_t i{}; i < at.size(); ++i)
            stream << names[i] << '=' << at[i] - img->base << '\n';
        for (std::size_t i{}; i < hashes.size(); ++i)
            stream << names[i] << "_hash=" << hashes[i] << '\n';
        stream.flush();
        if (!stream) { stream.close(); DeleteFileW(temporary.c_str()); return false; }
    }
    if (MoveFileExW(temporary.c_str(), file->c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
    DeleteFileW(temporary.c_str());
    return false;
}
} // namespace xrfb::fh6::history_profile

#include "xrfb/fh6_user_config.hpp"

#include <Windows.h>

#include <array>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace xrfb {

namespace {

[[nodiscard]] std::filesystem::path local_app_data_path() {
    std::array<wchar_t, 32768> value{};
    const auto length = GetEnvironmentVariableW(
        L"LOCALAPPDATA",
        value.data(),
        static_cast<DWORD>(value.size())
    );
    if (length == 0U || length >= value.size()) {
        throw std::runtime_error("LOCALAPPDATA is unavailable");
    }
    return std::filesystem::path{value.data()};
}

[[nodiscard]] bool replace_setting_value(
    std::string& xml,
    const std::string_view setting,
    const std::uint32_t value
) {
    const auto prefix = "<" + std::string{setting} + " value=\"";
    const auto begin = xml.find(prefix);
    if (begin == std::string::npos ||
        xml.find(prefix, begin + prefix.size()) != std::string::npos) {
        throw std::runtime_error(
            "FH6 user config has no unique " + std::string{setting}
        );
    }
    const auto value_begin = begin + prefix.size();
    const auto value_end = xml.find('"', value_begin);
    if (value_end == std::string::npos) {
        throw std::runtime_error(
            "FH6 user config has malformed " + std::string{setting}
        );
    }
    const auto replacement = std::to_string(value);
    if (xml.compare(
            value_begin,
            value_end - value_begin,
            replacement
        ) == 0) {
        return false;
    }
    xml.replace(value_begin, value_end - value_begin, replacement);
    return true;
}

}  // namespace

std::vector<std::filesystem::path> existing_fh6_user_config_paths() {
    const auto local = local_app_data_path();
    const std::array candidates{
        local / L"Packages" / L"Microsoft.ForteBaseGame_8wekyb3d8bbwe" /
            L"LocalCache" / L"Local" / L"LocalStorage_Shared" /
            L"ForzaUserConfigSelections" / L"UserConfigSelections",
        local / L"ForzaHorizon6" / L"LocalStorage_Shared" /
            L"ForzaUserConfigSelections" / L"UserConfigSelections",
    };
    std::vector<std::filesystem::path> existing;
    for (const auto& candidate : candidates) {
        if (std::filesystem::exists(candidate)) {
            existing.push_back(candidate);
        }
    }
    return existing;
}

std::filesystem::path default_fh6_user_config_path() {
    const auto existing = existing_fh6_user_config_paths();
    if (!existing.empty()) {
        return existing.front();
    }
    throw std::runtime_error("FH6 user configuration was not found");
}

void set_fh6_render_resolution(
    const std::filesystem::path& path,
    const std::uint32_t width,
    const std::uint32_t height
) {
    if (width < 320U || height < 320U || width > 16384U ||
        height > 16384U) {
        throw std::invalid_argument("FH6 render resolution is out of range");
    }
    std::ifstream input{path, std::ios::binary};
    if (!input) {
        throw std::runtime_error("unable to open the FH6 user config");
    }
    std::string xml{
        std::istreambuf_iterator<char>{input},
        std::istreambuf_iterator<char>{}
    };
    input.close();
    const auto width_changed = replace_setting_value(
        xml,
        "ResolutionWidth",
        width
    );
    const auto height_changed = replace_setting_value(
        xml,
        "ResolutionHeight",
        height
    );
    if (!width_changed && !height_changed) {
        return;
    }

    const auto backup = path.wstring() + L".xrfb.bak";
    const auto temporary = path.wstring() + L".xrfb.writing";
    std::error_code copy_error;
    std::filesystem::copy_file(
        path,
        backup,
        std::filesystem::copy_options::overwrite_existing,
        copy_error
    );
    if (copy_error) {
        throw std::runtime_error("unable to back up the FH6 user config");
    }
    {
        std::ofstream output{temporary, std::ios::binary | std::ios::trunc};
        if (!output || !output.write(xml.data(), xml.size())) {
            throw std::runtime_error("unable to write the FH6 user config");
        }
    }
    if (MoveFileExW(
            temporary.c_str(),
            path.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH
        ) == FALSE) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        throw std::runtime_error("unable to replace the FH6 user config");
    }
}

}  // namespace xrfb

#include "xrfb/fh6_discovered_profile.hpp"

#include <Windows.h>

#include <array>
#include <charconv>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>

namespace xrfb {

namespace {

constexpr std::string_view profile_format{"2"};
constexpr std::uint64_t minimum_module_size = 16U * 1024U * 1024U;
constexpr std::uint64_t maximum_module_size = 4ULL * 1024ULL * 1024ULL * 1024ULL;

[[nodiscard]] bool valid_version(const std::wstring_view version) noexcept {
    if (version.empty() || version.size() > 31U) {
        return false;
    }
    std::size_t dots{};
    bool component_has_digit{};
    for (const auto character : version) {
        if (character >= L'0' && character <= L'9') {
            component_has_digit = true;
            continue;
        }
        if (character != L'.' || !component_has_digit || dots == 3U) {
            return false;
        }
        ++dots;
        component_has_digit = false;
    }
    return dots == 3U && component_has_digit;
}

[[nodiscard]] std::string narrow_version(const std::wstring_view version) {
    std::string result;
    result.reserve(version.size());
    for (const auto character : version) {
        if (character > 0x7FU) {
            throw std::runtime_error("FH6 profile version is not ASCII");
        }
        result.push_back(static_cast<char>(character));
    }
    return result;
}

[[nodiscard]] std::wstring widen_version(const std::string_view version) {
    return std::wstring{version.begin(), version.end()};
}

[[nodiscard]] std::optional<std::uint64_t> parse_hex(
    const std::string_view text
) noexcept {
    if (text.size() < 3U || text[0U] != '0' ||
        (text[1U] != 'x' && text[1U] != 'X')) {
        return std::nullopt;
    }
    std::uint64_t value{};
    const auto* const begin = text.data() + 2U;
    const auto* const end = text.data() + text.size();
    const auto result = std::from_chars(begin, end, value, 16);
    if (result.ec != std::errc{} || result.ptr != end) {
        return std::nullopt;
    }
    return value;
}

[[nodiscard]] std::optional<std::string> required_value(
    const std::map<std::string, std::string>& values,
    const std::string_view key
) {
    const auto found = values.find(std::string{key});
    if (found == values.end()) {
        return std::nullopt;
    }
    return found->second;
}

}  // namespace

bool valid_fh6_discovered_profile(
    const Fh6DiscoveredProfile& profile
) noexcept {
    const auto rva_in_image = [&](const std::uintptr_t rva) {
        return rva != 0U && rva < profile.module_size;
    };
    return valid_version(profile.package_version) &&
        valid_version(profile.template_version) &&
        profile.package_version != profile.template_version &&
        profile.module_size >= minimum_module_size &&
        profile.module_size <= maximum_module_size &&
        rva_in_image(profile.driver_vtable_rva) &&
        rva_in_image(profile.follow_vtable_rva) &&
        rva_in_image(profile.follow2_vtable_rva) &&
        rva_in_image(profile.race_active_rva) &&
        rva_in_image(profile.driver_position_getter_rva) &&
        rva_in_image(profile.driver_position_consumer_return_rva) &&
        profile.driver_world_position_offset >= 0x20U &&
        profile.driver_world_position_offset <= 0x1000U &&
        profile.driver_world_position_offset % alignof(double) == 0U &&
        profile.driver_vtable_rva % alignof(void*) == 0U &&
        profile.follow_vtable_rva % alignof(void*) == 0U &&
        profile.follow2_vtable_rva % alignof(void*) == 0U;
}

std::filesystem::path default_fh6_discovered_profile_path() {
    std::array<wchar_t, 32768> value{};
    const auto length = GetEnvironmentVariableW(
        L"LOCALAPPDATA",
        value.data(),
        static_cast<DWORD>(value.size())
    );
    if (length == 0U || length >= value.size()) {
        throw std::runtime_error("LOCALAPPDATA is unavailable");
    }
    const auto local_app_data = std::filesystem::path{value.data()};
    const auto path = local_app_data / L"CheekyRender" /
        L"fh6-discovered-profile.ini";
    std::error_code error;
    if (!std::filesystem::exists(path, error)) {
        error.clear();
        std::filesystem::create_directories(path.parent_path(), error);
        if (!error) {
            error.clear();
            std::filesystem::copy_file(
                local_app_data / L"XRFrameBridge" /
                    L"fh6-discovered-profile.ini",
                path,
                std::filesystem::copy_options::skip_existing,
                error
            );
        }
    }
    return path;
}

std::optional<Fh6DiscoveredProfile> load_fh6_discovered_profile(
    const std::filesystem::path& path
) {
    std::error_code size_error;
    if (!std::filesystem::exists(path) ||
        std::filesystem::file_size(path, size_error) > 16U * 1024U ||
        size_error) {
        return std::nullopt;
    }
    std::ifstream input{path, std::ios::binary};
    if (!input) {
        return std::nullopt;
    }
    std::map<std::string, std::string> values;
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const auto separator = line.find('=');
        if (separator == std::string::npos || separator == 0U ||
            separator + 1U == line.size()) {
            return std::nullopt;
        }
        const auto [_, inserted] = values.emplace(
            line.substr(0U, separator),
            line.substr(separator + 1U)
        );
        if (!inserted) {
            return std::nullopt;
        }
    }
    const auto format = required_value(values, "Format");
    const auto package = required_value(values, "PackageVersion");
    const auto profile_template = required_value(values, "TemplateVersion");
    const auto module_size = required_value(values, "ModuleSize");
    const auto driver = required_value(values, "DriverVtableRva");
    const auto follow = required_value(values, "FollowCamVtableRva");
    const auto follow2 = required_value(values, "FollowCam2VtableRva");
    const auto race = required_value(values, "RaceActiveRva");
    const auto getter = required_value(values, "DriverPositionGetterRva");
    const auto consumer = required_value(values, "DriverPositionConsumerReturnRva");
    const auto world = required_value(values, "DriverWorldPositionOffset");
    if (values.size() != 11U || !format.has_value() ||
        *format != profile_format || !package.has_value() ||
        !profile_template.has_value() || !module_size.has_value() ||
        !driver.has_value() || !follow.has_value() || !follow2.has_value() ||
        !race.has_value() || !getter || !consumer || !world) {
        return std::nullopt;
    }
    const auto parsed_module_size = parse_hex(*module_size);
    const auto parsed_driver = parse_hex(*driver);
    const auto parsed_follow = parse_hex(*follow);
    const auto parsed_follow2 = parse_hex(*follow2);
    const auto parsed_race = parse_hex(*race);
    const auto parsed_getter = parse_hex(*getter);
    const auto parsed_consumer = parse_hex(*consumer);
    const auto parsed_world = parse_hex(*world);
    if (!parsed_module_size.has_value() || !parsed_driver.has_value() ||
        !parsed_follow.has_value() || !parsed_follow2.has_value() ||
        !parsed_race.has_value() || !parsed_getter || !parsed_consumer || !parsed_world) {
        return std::nullopt;
    }
    Fh6DiscoveredProfile profile{
        widen_version(*package),
        widen_version(*profile_template),
        *parsed_module_size,
        static_cast<std::uintptr_t>(*parsed_driver),
        static_cast<std::uintptr_t>(*parsed_follow),
        static_cast<std::uintptr_t>(*parsed_follow2),
        static_cast<std::uintptr_t>(*parsed_race),
        static_cast<std::uintptr_t>(*parsed_getter),
        static_cast<std::uintptr_t>(*parsed_consumer),
        static_cast<std::size_t>(*parsed_world),
    };
    return valid_fh6_discovered_profile(profile)
        ? std::optional<Fh6DiscoveredProfile>{std::move(profile)}
        : std::nullopt;
}

void save_fh6_discovered_profile(
    const std::filesystem::path& path,
    const Fh6DiscoveredProfile& profile
) {
    if (!valid_fh6_discovered_profile(profile)) {
        throw std::invalid_argument("invalid discovered FH6 profile");
    }
    std::error_code directory_error;
    std::filesystem::create_directories(path.parent_path(), directory_error);
    if (directory_error) {
        throw std::runtime_error("could not create FH6 profile directory");
    }
    auto temporary = path;
    temporary += L".writing";
    {
        std::ofstream output{temporary, std::ios::binary | std::ios::trunc};
        if (!output) {
            throw std::runtime_error("could not create temporary FH6 profile");
        }
        output << "Format=" << profile_format << '\n'
               << "PackageVersion=" << narrow_version(profile.package_version)
               << '\n'
               << "TemplateVersion=" << narrow_version(profile.template_version)
               << '\n' << std::hex << std::uppercase
               << "ModuleSize=0x" << profile.module_size << '\n'
               << "DriverVtableRva=0x" << profile.driver_vtable_rva << '\n'
               << "FollowCamVtableRva=0x" << profile.follow_vtable_rva << '\n'
               << "FollowCam2VtableRva=0x" << profile.follow2_vtable_rva << '\n'
               << "RaceActiveRva=0x" << profile.race_active_rva << '\n'
               << "DriverPositionGetterRva=0x" << profile.driver_position_getter_rva << '\n'
               << "DriverPositionConsumerReturnRva=0x" << profile.driver_position_consumer_return_rva << '\n'
               << "DriverWorldPositionOffset=0x" << profile.driver_world_position_offset << '\n';
        output.flush();
        if (!output) {
            throw std::runtime_error("could not write temporary FH6 profile");
        }
    }
    if (MoveFileExW(
            temporary.c_str(),
            path.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH
        ) == FALSE) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        throw std::runtime_error("could not commit discovered FH6 profile");
    }
}

}  // namespace xrfb

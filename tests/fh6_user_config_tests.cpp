#include "test_support.hpp"

#include "xrfb/fh6_user_config.hpp"

#include <Windows.h>

#include <filesystem>
#include <fstream>
#include <string>

XRFB_TEST(fh6_user_config_updates_only_render_dimensions) {
    const auto path = std::filesystem::temp_directory_path() /
        (L"xrfb-fh6-config-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    std::filesystem::remove(path.wstring() + L".xrfb.bak", ignored);
    {
        std::ofstream output{path, std::ios::binary};
        output << "<UserConfig>\r\n"
               << "  <ResolutionWidth value=\"1920\"/>\r\n"
               << "  <ResolutionHeight value=\"1080\"/>\r\n"
               << "  <Unrelated value=\"keep\"/>\r\n"
               << "</UserConfig>\r\n";
    }
    xrfb::set_fh6_render_resolution(path, 2905U, 2750U);
    std::ifstream input{path, std::ios::binary};
    const std::string updated{
        std::istreambuf_iterator<char>{input},
        std::istreambuf_iterator<char>{}
    };
    XRFB_REQUIRE(updated.find("ResolutionWidth value=\"2905\"") !=
        std::string::npos);
    XRFB_REQUIRE(updated.find("ResolutionHeight value=\"2750\"") !=
        std::string::npos);
    XRFB_REQUIRE(updated.find("Unrelated value=\"keep\"") !=
        std::string::npos);
    XRFB_REQUIRE(std::filesystem::exists(path.wstring() + L".xrfb.bak"));
    std::filesystem::remove(path, ignored);
    std::filesystem::remove(path.wstring() + L".xrfb.bak", ignored);
}

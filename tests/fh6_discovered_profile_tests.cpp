#include "test_support.hpp"

#include "xrfb/fh6_discovered_profile.hpp"

#include <filesystem>
#include <fstream>

namespace {

[[nodiscard]] std::filesystem::path test_profile_path() {
    return std::filesystem::temp_directory_path() /
        L"xrfb-fh6-discovered-profile-test.ini";
}

[[nodiscard]] xrfb::Fh6DiscoveredProfile sample_profile() {
    return {
        L"9.8.7.6",
        L"3.420.696.0",
        0x0B36E000U,
        0x06857300U,
        0x0684D3E0U,
        0x0684D750U,
        0x0A7EE5BCU,
        0x00555555U,
        0x00666666U,
        0x778U,
    };
}

}  // namespace

XRFB_TEST(fh6_discovered_profile_round_trips_atomically) {
    const auto path = test_profile_path();
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    std::filesystem::remove(path.wstring() + L".writing", ignored);

    const auto expected = sample_profile();
    xrfb::save_fh6_discovered_profile(path, expected);
    const auto loaded = xrfb::load_fh6_discovered_profile(path);
    XRFB_REQUIRE(loaded.has_value());
    XRFB_REQUIRE(loaded->package_version == expected.package_version);
    XRFB_REQUIRE(loaded->template_version == expected.template_version);
    XRFB_REQUIRE(loaded->module_size == expected.module_size);
    XRFB_REQUIRE(loaded->driver_vtable_rva == expected.driver_vtable_rva);
    XRFB_REQUIRE(loaded->follow_vtable_rva == expected.follow_vtable_rva);
    XRFB_REQUIRE(loaded->follow2_vtable_rva == expected.follow2_vtable_rva);
    XRFB_REQUIRE(loaded->race_active_rva == expected.race_active_rva);
    XRFB_REQUIRE(
        loaded->driver_position_getter_rva == expected.driver_position_getter_rva
    );
    XRFB_REQUIRE(
        loaded->driver_position_consumer_return_rva ==
        expected.driver_position_consumer_return_rva
    );
    XRFB_REQUIRE(
        loaded->driver_world_position_offset == expected.driver_world_position_offset
    );
    XRFB_REQUIRE(!std::filesystem::exists(path.wstring() + L".writing"));
    std::filesystem::remove(path, ignored);
}

XRFB_TEST(fh6_discovered_profile_rejects_partial_file) {
    const auto path = test_profile_path();
    {
        std::ofstream output{path, std::ios::binary | std::ios::trunc};
        output << "Format=1\nPackageVersion=9.8.7.6\n";
    }
    XRFB_REQUIRE(!xrfb::load_fh6_discovered_profile(path).has_value());
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

XRFB_TEST(fh6_discovered_profile_rejects_out_of_image_rva) {
    auto profile = sample_profile();
    XRFB_REQUIRE(xrfb::valid_fh6_discovered_profile(profile));
    profile.driver_vtable_rva = static_cast<std::uintptr_t>(
        profile.module_size
    );
    XRFB_REQUIRE(!xrfb::valid_fh6_discovered_profile(profile));
}

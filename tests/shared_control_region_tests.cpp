#include "test_support.hpp"

#include "xrfb/shared_control_region.hpp"

#include <Windows.h>

#include <string>

XRFB_TEST(shared_control_region_round_trips_between_two_views) {
    const auto name =
        std::wstring{L"Local\\XRFrameBridge.Test."} +
        std::to_wstring(GetCurrentProcessId());

    xrfb::SharedControlRegion owner{
        name,
        xrfb::SharedControlRegion::OpenMode::create,
    };
    XRFB_REQUIRE(owner.created_new());

    {
        xrfb::ControlWriteGuard update{owner.control()};
        owner.control().hmd_refresh_millihz = 72'000U;
        owner.control().target_app_fps_millihz = 144'000U;
        xrfb::set_adapter_id(owner.control(), "fh6");
    }

    xrfb::SharedControlRegion observer{
        name,
        xrfb::SharedControlRegion::OpenMode::open_existing,
    };

    xrfb::ControlBlockV1 snapshot{};
    XRFB_REQUIRE(xrfb::try_read_control_snapshot(
        observer.control(),
        snapshot
    ));
    XRFB_REQUIRE(snapshot.hmd_refresh_millihz == 72'000U);
    XRFB_REQUIRE(snapshot.target_app_fps_millihz == 144'000U);
    XRFB_REQUIRE(std::string{snapshot.adapter_id} == "fh6");
}


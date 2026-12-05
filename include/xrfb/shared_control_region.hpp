#pragma once

#include "xrfb/control_protocol.hpp"

#include <string_view>

namespace xrfb {

class SharedControlRegion {
public:
    enum class OpenMode {
        create,
        open_existing,
    };

    explicit SharedControlRegion(
        std::wstring_view name = default_control_mapping_name,
        OpenMode mode = OpenMode::create
    );
    ~SharedControlRegion();

    SharedControlRegion(const SharedControlRegion&) = delete;
    SharedControlRegion& operator=(const SharedControlRegion&) = delete;

    SharedControlRegion(SharedControlRegion&& other) noexcept;
    SharedControlRegion& operator=(SharedControlRegion&& other) noexcept;

    [[nodiscard]] ControlBlockV1& control() noexcept;
    [[nodiscard]] const ControlBlockV1& control() const noexcept;
    [[nodiscard]] bool created_new() const noexcept;

private:
    void reset() noexcept;

    void* mapping_{};
    ControlBlockV1* control_{};
    bool created_new_{};
};

}  // namespace xrfb


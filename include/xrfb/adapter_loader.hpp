#pragma once

#include "xrfb/camera_adapter_abi.h"
#include "xrfb/game_adapter_abi.h"

#include <filesystem>
#include <string>

namespace xrfb {

class AdapterModule {
public:
    explicit AdapterModule(const std::filesystem::path& path);
    ~AdapterModule();

    AdapterModule(const AdapterModule&) = delete;
    AdapterModule& operator=(const AdapterModule&) = delete;

    AdapterModule(AdapterModule&& other) noexcept;
    AdapterModule& operator=(AdapterModule&& other) noexcept;

    [[nodiscard]] const xrfb_game_adapter_v1& descriptor() const noexcept;
    [[nodiscard]] const xrfb_camera_adapter_v1* camera_descriptor()
        const noexcept;
    [[nodiscard]] const std::filesystem::path& path() const noexcept;

private:
    void reset() noexcept;

    void* module_{};
    std::filesystem::path path_;
    xrfb_game_adapter_v1 descriptor_{};
    xrfb_camera_adapter_v1 camera_descriptor_{};
    bool has_camera_descriptor_{};
};

}  // namespace xrfb

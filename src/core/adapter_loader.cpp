#include "xrfb/adapter_loader.hpp"
#include "xrfb/camera_adapter.hpp"

#include <Windows.h>

#include <cstddef>
#include <stdexcept>
#include <utility>

namespace xrfb {

namespace {

[[nodiscard]] std::string windows_error_message(const DWORD error) {
    return "Windows error " + std::to_string(error);
}

}  // namespace

AdapterModule::AdapterModule(const std::filesystem::path& path)
    : path_(std::filesystem::absolute(path)) {
    const auto module = LoadLibraryW(path_.c_str());
    if (module == nullptr) {
        throw std::runtime_error(
            "could not load adapter '" + path_.string() + "': " +
            windows_error_message(GetLastError())
        );
    }
    module_ = module;

    const auto query = reinterpret_cast<xrfb_adapter_query_fn>(
        GetProcAddress(module, "xrfb_adapter_query")
    );
    if (query == nullptr) {
        reset();
        throw std::runtime_error(
            "adapter does not export xrfb_adapter_query"
        );
    }

    descriptor_.struct_size = sizeof(descriptor_);
    if (query(XRFB_ADAPTER_ABI_MAJOR, &descriptor_) == 0) {
        reset();
        throw std::runtime_error("adapter rejected ABI version 1");
    }

    if (descriptor_.struct_size < sizeof(descriptor_) ||
        descriptor_.abi_major != XRFB_ADAPTER_ABI_MAJOR ||
        descriptor_.adapter_id == nullptr ||
        descriptor_.display_name == nullptr) {
        reset();
        throw std::runtime_error("adapter returned an invalid descriptor");
    }

    const auto camera_query = reinterpret_cast<
        xrfb_camera_adapter_query_fn
    >(GetProcAddress(module, "xrfb_camera_adapter_query"));
    if (camera_query != nullptr) {
        camera_descriptor_.struct_size = sizeof(camera_descriptor_);
        if (camera_query(
                XRFB_CAMERA_ADAPTER_ABI_MAJOR,
                &camera_descriptor_
            ) == 0 ||
            validate_camera_adapter(camera_descriptor_) !=
                CameraAdapterValidation::valid) {
            reset();
            throw std::runtime_error(
                "adapter returned an invalid camera descriptor"
            );
        }
        has_camera_descriptor_ = true;
    }
}

AdapterModule::~AdapterModule() {
    reset();
}

AdapterModule::AdapterModule(AdapterModule&& other) noexcept
    : module_(std::exchange(other.module_, nullptr)),
      path_(std::move(other.path_)),
      descriptor_(other.descriptor_),
      camera_descriptor_(other.camera_descriptor_),
      has_camera_descriptor_(other.has_camera_descriptor_) {
    other.descriptor_ = {};
    other.camera_descriptor_ = {};
    other.has_camera_descriptor_ = false;
}

AdapterModule& AdapterModule::operator=(AdapterModule&& other) noexcept {
    if (this != &other) {
        reset();
        module_ = std::exchange(other.module_, nullptr);
        path_ = std::move(other.path_);
        descriptor_ = other.descriptor_;
        camera_descriptor_ = other.camera_descriptor_;
        has_camera_descriptor_ = other.has_camera_descriptor_;
        other.descriptor_ = {};
        other.camera_descriptor_ = {};
        other.has_camera_descriptor_ = false;
    }
    return *this;
}

const xrfb_game_adapter_v1& AdapterModule::descriptor() const noexcept {
    return descriptor_;
}

const xrfb_camera_adapter_v1* AdapterModule::camera_descriptor()
    const noexcept {
    return has_camera_descriptor_ ? &camera_descriptor_ : nullptr;
}

const std::filesystem::path& AdapterModule::path() const noexcept {
    return path_;
}

void AdapterModule::reset() noexcept {
    if (module_ != nullptr) {
        FreeLibrary(static_cast<HMODULE>(module_));
        module_ = nullptr;
    }
    descriptor_ = {};
    camera_descriptor_ = {};
    has_camera_descriptor_ = false;
}

}  // namespace xrfb

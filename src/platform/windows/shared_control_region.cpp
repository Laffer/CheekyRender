#include "xrfb/shared_control_region.hpp"

#include <Windows.h>

#include <stdexcept>
#include <string>
#include <utility>

namespace xrfb {

namespace {

[[nodiscard]] std::runtime_error windows_failure(
    const char* operation,
    const DWORD error
) {
    return std::runtime_error(
        std::string(operation) + " failed with Windows error " +
        std::to_string(error)
    );
}

}  // namespace

SharedControlRegion::SharedControlRegion(
    const std::wstring_view name,
    const OpenMode mode
) {
    const std::wstring owned_name{name};

    HANDLE mapping = nullptr;
    if (mode == OpenMode::create) {
        mapping = CreateFileMappingW(
            INVALID_HANDLE_VALUE,
            nullptr,
            PAGE_READWRITE,
            0,
            static_cast<DWORD>(sizeof(ControlBlockV1)),
            owned_name.c_str()
        );
        if (mapping == nullptr) {
            throw windows_failure("CreateFileMappingW", GetLastError());
        }
        created_new_ = GetLastError() != ERROR_ALREADY_EXISTS;
    } else {
        mapping = OpenFileMappingW(
            FILE_MAP_ALL_ACCESS,
            FALSE,
            owned_name.c_str()
        );
        if (mapping == nullptr) {
            throw windows_failure("OpenFileMappingW", GetLastError());
        }
    }

    mapping_ = mapping;
    control_ = static_cast<ControlBlockV1*>(
        MapViewOfFile(
            mapping,
            FILE_MAP_ALL_ACCESS,
            0,
            0,
            sizeof(ControlBlockV1)
        )
    );
    if (control_ == nullptr) {
        const auto error = GetLastError();
        reset();
        throw windows_failure("MapViewOfFile", error);
    }

    if (created_new_) {
        initialize_control_block(*control_);
    } else if (!validate_control_block(*control_)) {
        reset();
        throw std::runtime_error(
            "shared control mapping has an incompatible ABI"
        );
    }
}

SharedControlRegion::~SharedControlRegion() {
    reset();
}

SharedControlRegion::SharedControlRegion(
    SharedControlRegion&& other
) noexcept
    : mapping_(std::exchange(other.mapping_, nullptr)),
      control_(std::exchange(other.control_, nullptr)),
      created_new_(std::exchange(other.created_new_, false)) {}

SharedControlRegion& SharedControlRegion::operator=(
    SharedControlRegion&& other
) noexcept {
    if (this != &other) {
        reset();
        mapping_ = std::exchange(other.mapping_, nullptr);
        control_ = std::exchange(other.control_, nullptr);
        created_new_ = std::exchange(other.created_new_, false);
    }
    return *this;
}

ControlBlockV1& SharedControlRegion::control() noexcept {
    return *control_;
}

const ControlBlockV1& SharedControlRegion::control() const noexcept {
    return *control_;
}

bool SharedControlRegion::created_new() const noexcept {
    return created_new_;
}

void SharedControlRegion::reset() noexcept {
    if (control_ != nullptr) {
        UnmapViewOfFile(control_);
        control_ = nullptr;
    }
    if (mapping_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(mapping_));
        mapping_ = nullptr;
    }
    created_new_ = false;
}

}  // namespace xrfb


#include "xrfb/deployment.hpp"

#include <Windows.h>
#include <bcrypt.h>

#include <array>
#include <cstdint>
#include <fstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>

namespace xrfb {

namespace {

constexpr wchar_t manifest_section[] = L"Deployment";
constexpr wchar_t manifest_name[] = L"active.ini";
constexpr wchar_t installed_filename[] = L"dxgi.dll";

struct DeploymentRecord {
    std::wstring status;
    std::filesystem::path target_file;
    std::filesystem::path backup_directory;
    std::filesystem::path backup_file;
    bool previous_file_existed{};
    std::string previous_sha256;
    std::string installed_sha256;
};

[[nodiscard]] bool bcrypt_succeeded(const NTSTATUS status) noexcept {
    return status >= 0;
}

[[nodiscard]] std::string hex_string(
    const std::uint8_t* const bytes,
    const std::size_t size
) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result(size * 2U, '\0');
    for (std::size_t index = 0; index < size; ++index) {
        result[index * 2U] = digits[bytes[index] >> 4U];
        result[index * 2U + 1U] = digits[bytes[index] & 0x0FU];
    }
    return result;
}

[[nodiscard]] std::string sha256_file(
    const std::filesystem::path& path
) {
    BCRYPT_ALG_HANDLE algorithm{};
    BCRYPT_HASH_HANDLE hash{};
    std::vector<std::uint8_t> hash_object;
    std::vector<std::uint8_t> digest;

    auto status = BCryptOpenAlgorithmProvider(
        &algorithm,
        BCRYPT_SHA256_ALGORITHM,
        nullptr,
        0
    );
    if (!bcrypt_succeeded(status)) {
        throw std::runtime_error("BCryptOpenAlgorithmProvider failed");
    }

    const auto close_algorithm = [&]() noexcept {
        if (hash != nullptr) {
            BCryptDestroyHash(hash);
            hash = nullptr;
        }
        if (algorithm != nullptr) {
            BCryptCloseAlgorithmProvider(algorithm, 0);
            algorithm = nullptr;
        }
    };

    DWORD object_size{};
    DWORD digest_size{};
    DWORD bytes_written{};
    status = BCryptGetProperty(
        algorithm,
        BCRYPT_OBJECT_LENGTH,
        reinterpret_cast<PUCHAR>(&object_size),
        sizeof(object_size),
        &bytes_written,
        0
    );
    if (!bcrypt_succeeded(status)) {
        close_algorithm();
        throw std::runtime_error("could not query SHA-256 object size");
    }
    status = BCryptGetProperty(
        algorithm,
        BCRYPT_HASH_LENGTH,
        reinterpret_cast<PUCHAR>(&digest_size),
        sizeof(digest_size),
        &bytes_written,
        0
    );
    if (!bcrypt_succeeded(status)) {
        close_algorithm();
        throw std::runtime_error("could not query SHA-256 digest size");
    }

    hash_object.resize(object_size);
    digest.resize(digest_size);
    status = BCryptCreateHash(
        algorithm,
        &hash,
        hash_object.data(),
        static_cast<ULONG>(hash_object.size()),
        nullptr,
        0,
        0
    );
    if (!bcrypt_succeeded(status)) {
        close_algorithm();
        throw std::runtime_error("BCryptCreateHash failed");
    }

    std::ifstream input{path, std::ios::binary};
    if (!input) {
        close_algorithm();
        throw std::runtime_error(
            "could not open file for hashing: " + path.string()
        );
    }

    std::vector<char> buffer(1024U * 1024U);
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count <= 0) {
            continue;
        }
        status = BCryptHashData(
            hash,
            reinterpret_cast<PUCHAR>(buffer.data()),
            static_cast<ULONG>(count),
            0
        );
        if (!bcrypt_succeeded(status)) {
            close_algorithm();
            throw std::runtime_error("BCryptHashData failed");
        }
    }
    if (!input.eof()) {
        close_algorithm();
        throw std::runtime_error(
            "failed while reading file for hashing: " + path.string()
        );
    }

    status = BCryptFinishHash(
        hash,
        digest.data(),
        static_cast<ULONG>(digest.size()),
        0
    );
    if (!bcrypt_succeeded(status)) {
        close_algorithm();
        throw std::runtime_error("BCryptFinishHash failed");
    }

    close_algorithm();
    return hex_string(digest.data(), digest.size());
}

[[nodiscard]] std::wstring widen_ascii(const std::string_view value) {
    return std::wstring{value.begin(), value.end()};
}

[[nodiscard]] std::string narrow_ascii(const std::wstring_view value) {
    std::string result;
    result.reserve(value.size());
    for (const auto character : value) {
        result.push_back(static_cast<char>(character));
    }
    return result;
}

void write_ini_value(
    const std::filesystem::path& path,
    const wchar_t* key,
    const std::wstring& value
) {
    if (WritePrivateProfileStringW(
            manifest_section,
            key,
            value.c_str(),
            path.c_str()
        ) == FALSE) {
        throw std::system_error(
            static_cast<int>(GetLastError()),
            std::system_category(),
            "WritePrivateProfileStringW"
        );
    }
}

[[nodiscard]] std::wstring read_ini_value(
    const std::filesystem::path& path,
    const wchar_t* key
) {
    std::array<wchar_t, 32768> value{};
    const auto length = GetPrivateProfileStringW(
        manifest_section,
        key,
        L"",
        value.data(),
        static_cast<DWORD>(value.size()),
        path.c_str()
    );
    if (length == 0U) {
        return {};
    }
    return std::wstring{value.data(), length};
}

void write_manifest(
    const std::filesystem::path& active_manifest,
    const DeploymentRecord& record
) {
    const auto temporary = active_manifest.parent_path() /
        L"active.writing.ini";
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);

    write_ini_value(temporary, L"Format", L"1");
    write_ini_value(temporary, L"Status", record.status);
    write_ini_value(
        temporary,
        L"TargetFile",
        record.target_file.wstring()
    );
    write_ini_value(
        temporary,
        L"BackupDirectory",
        record.backup_directory.wstring()
    );
    write_ini_value(
        temporary,
        L"BackupFile",
        record.backup_file.wstring()
    );
    write_ini_value(
        temporary,
        L"PreviousFileExisted",
        record.previous_file_existed ? L"1" : L"0"
    );
    write_ini_value(
        temporary,
        L"PreviousSha256",
        widen_ascii(record.previous_sha256)
    );
    write_ini_value(
        temporary,
        L"InstalledSha256",
        widen_ascii(record.installed_sha256)
    );
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, temporary.c_str());

    if (MoveFileExW(
            temporary.c_str(),
            active_manifest.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH
        ) == FALSE) {
        const auto error = GetLastError();
        std::filesystem::remove(temporary, ignored);
        throw std::system_error(
            static_cast<int>(error),
            std::system_category(),
            "could not commit deployment manifest"
        );
    }
}

[[nodiscard]] DeploymentRecord read_manifest(
    const std::filesystem::path& active_manifest
) {
    if (read_ini_value(active_manifest, L"Format") != L"1") {
        throw std::runtime_error("unsupported deployment manifest format");
    }

    DeploymentRecord record;
    record.status = read_ini_value(active_manifest, L"Status");
    record.target_file = read_ini_value(active_manifest, L"TargetFile");
    record.backup_directory =
        read_ini_value(active_manifest, L"BackupDirectory");
    record.backup_file = read_ini_value(active_manifest, L"BackupFile");
    record.previous_file_existed =
        read_ini_value(active_manifest, L"PreviousFileExisted") == L"1";
    record.previous_sha256 = narrow_ascii(
        read_ini_value(active_manifest, L"PreviousSha256")
    );
    record.installed_sha256 = narrow_ascii(
        read_ini_value(active_manifest, L"InstalledSha256")
    );

    if (record.target_file.empty() ||
        record.backup_directory.empty() ||
        record.installed_sha256.empty()) {
        throw std::runtime_error("deployment manifest is incomplete");
    }
    if (record.previous_file_existed &&
        (record.backup_file.empty() || record.previous_sha256.empty())) {
        throw std::runtime_error(
            "deployment manifest is missing its previous-file backup"
        );
    }
    return record;
}

[[nodiscard]] std::filesystem::path make_backup_directory(
    const std::filesystem::path& state_root
) {
    SYSTEMTIME time{};
    GetLocalTime(&time);
    std::array<wchar_t, 128> name{};
    _snwprintf_s(
        name.data(),
        name.size(),
        _TRUNCATE,
        L"%04u%02u%02u-%02u%02u%02u-%lu-%llu",
        time.wYear,
        time.wMonth,
        time.wDay,
        time.wHour,
        time.wMinute,
        time.wSecond,
        GetCurrentProcessId(),
        static_cast<unsigned long long>(GetTickCount64())
    );
    return state_root / L"backups" / name.data();
}

[[nodiscard]] std::filesystem::path unique_stage_path(
    const std::filesystem::path& destination
) {
    std::array<wchar_t, 96> name{};
    _snwprintf_s(
        name.data(),
        name.size(),
        _TRUNCATE,
        L".xrfb-%lu-%llu.tmp",
        GetCurrentProcessId(),
        static_cast<unsigned long long>(GetTickCount64())
    );
    return destination.parent_path() / name.data();
}

void atomic_copy(
    const std::filesystem::path& source,
    const std::filesystem::path& destination,
    const std::string_view expected_sha256
) {
    const auto stage = unique_stage_path(destination);
    if (CopyFileW(source.c_str(), stage.c_str(), TRUE) == FALSE) {
        throw std::system_error(
            static_cast<int>(GetLastError()),
            std::system_category(),
            "could not stage deployment file"
        );
    }

    try {
        if (sha256_file(stage) != expected_sha256) {
            throw std::runtime_error(
                "staged deployment file failed SHA-256 verification"
            );
        }
        if (MoveFileExW(
                stage.c_str(),
                destination.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH
            ) == FALSE) {
            throw std::system_error(
                static_cast<int>(GetLastError()),
                std::system_category(),
                "could not atomically replace deployment file"
            );
        }
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove(stage, ignored);
        throw;
    }
}

void complete_manifest(
    const std::filesystem::path& active_manifest,
    const DeploymentRecord& record
) {
    auto completed = record;
    completed.status = L"cleaned";
    const auto completed_manifest =
        record.backup_directory / L"completed.ini";
    write_manifest(completed_manifest, completed);

    std::error_code error;
    if (!std::filesystem::remove(active_manifest, error) || error) {
        throw std::runtime_error(
            "target was restored, but active deployment state could not "
            "be cleared"
        );
    }
}

}  // namespace

ProxyFileInspection inspect_proxy_file(
    const std::filesystem::path& target_directory,
    const std::filesystem::path& proxy_source
) {
    const auto target_root = std::filesystem::absolute(
        target_directory
    ).lexically_normal();
    const auto source = std::filesystem::absolute(
        proxy_source
    ).lexically_normal();
    if (!std::filesystem::is_directory(target_root)) {
        throw std::runtime_error(
            "target game directory does not exist: " + target_root.string()
        );
    }
    if (!std::filesystem::is_regular_file(source)) {
        throw std::runtime_error(
            "proxy source does not exist: " + source.string()
        );
    }

    ProxyFileInspection inspection;
    inspection.target_file = target_root / installed_filename;
    if (source == inspection.target_file) {
        throw std::runtime_error(
            "proxy source and installation target are the same file"
        );
    }
    inspection.supplied_sha256 = sha256_file(source);
    if (!std::filesystem::exists(inspection.target_file)) {
        return inspection;
    }
    if (!std::filesystem::is_regular_file(inspection.target_file)) {
        throw std::runtime_error(
            "target dxgi.dll exists but is not a regular file"
        );
    }

    inspection.current_sha256 = sha256_file(inspection.target_file);
    inspection.state = inspection.current_sha256 == inspection.supplied_sha256
        ? ProxyFileState::current
        : ProxyFileState::different;
    return inspection;
}

DeploymentResult deploy_proxy_file(
    const std::filesystem::path& target_directory,
    const std::filesystem::path& proxy_source,
    const bool replace_existing
) {
    const auto inspection = inspect_proxy_file(target_directory, proxy_source);
    if (inspection.state == ProxyFileState::current) {
        return {
            .changed_target = false,
            .message = "CheekyRender's dxgi.dll is already current.",
        };
    }
    if (inspection.state == ProxyFileState::different && !replace_existing) {
        throw std::runtime_error(
            "a different dxgi.dll appeared before deployment; replacement "
            "requires confirmation"
        );
    }

    atomic_copy(
        proxy_source,
        inspection.target_file,
        inspection.supplied_sha256
    );
    if (sha256_file(inspection.target_file) != inspection.supplied_sha256) {
        throw std::runtime_error(
            "installed proxy failed SHA-256 verification"
        );
    }
    return {
        .changed_target = true,
        .message = inspection.state == ProxyFileState::missing
            ? "Installed CheekyRender's dxgi.dll."
            : "Replaced the existing dxgi.dll with CheekyRender's version.",
    };
}

DeploymentResult uninstall_proxy_file(
    const std::filesystem::path& target_directory
) {
    const auto target_root = std::filesystem::absolute(
        target_directory
    ).lexically_normal();
    if (!std::filesystem::is_directory(target_root)) {
        throw std::runtime_error(
            "target game directory does not exist: " + target_root.string()
        );
    }
    const auto target_file = target_root / installed_filename;
    if (!std::filesystem::exists(target_file)) {
        return {
            .changed_target = false,
            .message =
                "No app-local dxgi.dll is installed. Forza is already using "
                "Windows' system DXGI.",
        };
    }
    if (!std::filesystem::is_regular_file(target_file)) {
        throw std::runtime_error(
            "target dxgi.dll exists but is not a regular file"
        );
    }
    if (DeleteFileW(target_file.c_str()) == FALSE) {
        throw std::system_error(
            static_cast<int>(GetLastError()),
            std::system_category(),
            "could not remove dxgi.dll"
        );
    }
    return {
        .changed_target = true,
        .message =
            "Removed the app-local dxgi.dll. Forza will now use Windows' "
            "system DXGI.",
    };
}

DeploymentManager::DeploymentManager(std::filesystem::path state_root)
    : state_root_(
          std::filesystem::absolute(std::move(state_root)).lexically_normal()
      ) {}

const std::filesystem::path& DeploymentManager::state_root() const noexcept {
    return state_root_;
}

DeploymentInspection DeploymentManager::inspect() const {
    DeploymentInspection inspection;
    const auto active_manifest = state_root_ / manifest_name;
    if (!std::filesystem::exists(active_manifest)) {
        inspection.message = "No CheekyRender deployment is active.";
        return inspection;
    }

    const auto record = read_manifest(active_manifest);
    inspection.target_file = record.target_file;
    inspection.backup_file = record.backup_file;
    inspection.installed_sha256 = record.installed_sha256;
    inspection.previous_file_existed = record.previous_file_existed;

    if (!std::filesystem::exists(record.target_file)) {
        if (!record.previous_file_existed) {
            inspection.state =
                DeploymentFileState::previous_file_already_restored;
            inspection.message =
                "The installed proxy is already absent; cleanup can "
                "finalize the deployment record.";
        } else {
            inspection.state = DeploymentFileState::conflict;
            inspection.message =
                "The target proxy is missing even though a previous file "
                "must be restored.";
        }
        return inspection;
    }

    inspection.current_sha256 = sha256_file(record.target_file);
    if (inspection.current_sha256 == record.installed_sha256) {
        inspection.state = record.status == L"pending"
            ? DeploymentFileState::pending
            : DeploymentFileState::installed;
        inspection.message =
            "CheekyRender's recorded proxy is installed and can be "
            "safely cleaned up.";
    } else if (record.previous_file_existed &&
               inspection.current_sha256 == record.previous_sha256) {
        inspection.state =
            DeploymentFileState::previous_file_already_restored;
        inspection.message =
            "The previous proxy is already restored; cleanup can finalize "
            "the deployment record.";
    } else {
        inspection.state = DeploymentFileState::conflict;
        inspection.message =
            "The target proxy differs from both the CheekyRender file and "
            "the recorded backup. Cleanup will refuse to overwrite it.";
    }
    return inspection;
}

bool DeploymentManager::installed_proxy_update_required(
    const std::filesystem::path& proxy_source
) const {
    const auto inspection = inspect();
    if (inspection.state != DeploymentFileState::installed) {
        throw std::runtime_error(
            "proxy update check requires an active installed deployment"
        );
    }
    const auto source = std::filesystem::absolute(
        proxy_source
    ).lexically_normal();
    if (!std::filesystem::is_regular_file(source)) {
        throw std::runtime_error(
            "proxy source does not exist: " + source.string()
        );
    }
    return sha256_file(source) != inspection.installed_sha256;
}

DeploymentResult DeploymentManager::install(
    const std::filesystem::path& target_directory,
    const std::filesystem::path& proxy_source
) {
    const auto active_manifest = state_root_ / manifest_name;
    if (std::filesystem::exists(active_manifest)) {
        throw std::runtime_error(
            "a CheekyRender deployment is already active; clean it up "
            "before installing again"
        );
    }

    const auto target_root = std::filesystem::absolute(
        target_directory
    ).lexically_normal();
    const auto source = std::filesystem::absolute(
        proxy_source
    ).lexically_normal();
    if (!std::filesystem::is_directory(target_root)) {
        throw std::runtime_error(
            "target game directory does not exist: " + target_root.string()
        );
    }
    if (!std::filesystem::is_regular_file(source)) {
        throw std::runtime_error(
            "proxy source does not exist: " + source.string()
        );
    }

    const auto target_file = target_root / installed_filename;
    if (source == target_file) {
        throw std::runtime_error(
            "proxy source and installation target are the same file"
        );
    }
    if (std::filesystem::exists(target_file) &&
        !std::filesystem::is_regular_file(target_file)) {
        throw std::runtime_error(
            "target dxgi.dll exists but is not a regular file"
        );
    }

    std::filesystem::create_directories(state_root_ / L"backups");
    const auto backup_directory = make_backup_directory(state_root_);
    std::filesystem::create_directories(backup_directory);

    DeploymentRecord record;
    record.status = L"pending";
    record.target_file = target_file;
    record.backup_directory = backup_directory;
    record.previous_file_existed = std::filesystem::exists(target_file);
    record.installed_sha256 = sha256_file(source);

    if (record.previous_file_existed) {
        record.previous_sha256 = sha256_file(target_file);
        record.backup_file = backup_directory / L"previous-dxgi.dll";
        std::filesystem::copy_file(
            target_file,
            record.backup_file,
            std::filesystem::copy_options::none
        );
        if (sha256_file(record.backup_file) != record.previous_sha256) {
            throw std::runtime_error(
                "backup failed SHA-256 verification; installation aborted"
            );
        }
    }

    write_manifest(active_manifest, record);
    try {
        atomic_copy(source, target_file, record.installed_sha256);
        if (sha256_file(target_file) != record.installed_sha256) {
            throw std::runtime_error(
                "installed proxy failed SHA-256 verification"
            );
        }
        record.status = L"installed";
        write_manifest(active_manifest, record);
    } catch (...) {
        try {
            static_cast<void>(cleanup());
        } catch (...) {
        }
        throw;
    }

    return {
        .changed_target = true,
        .message =
            record.previous_file_existed
                ? "Backed up the previous dxgi.dll and installed "
                  "CheekyRender transactionally."
                : "Recorded that no previous dxgi.dll existed and installed "
                  "CheekyRender transactionally.",
    };
}

DeploymentResult DeploymentManager::adopt_conflict_and_install(
    const std::filesystem::path& target_directory,
    const std::filesystem::path& proxy_source
) {
    const auto inspection = inspect();
    if (inspection.state != DeploymentFileState::conflict) {
        throw std::runtime_error(
            "conflict adoption requires a conflicting active deployment"
        );
    }
    const auto active_manifest = state_root_ / manifest_name;
    const auto record = read_manifest(active_manifest);
    const auto requested_target = std::filesystem::absolute(
        target_directory / installed_filename
    ).lexically_normal();
    if (requested_target != record.target_file) {
        throw std::runtime_error(
            "conflict target does not match the active deployment target"
        );
    }
    if (!std::filesystem::is_regular_file(record.target_file)) {
        throw std::runtime_error(
            "conflicting target must be a regular file before adoption"
        );
    }
    const auto conflict_hash = sha256_file(record.target_file);
    const auto archived_manifest =
        record.backup_directory / L"superseded-conflict.ini";
    if (std::filesystem::exists(archived_manifest)) {
        throw std::runtime_error(
            "the conflict manifest has already been archived"
        );
    }
    if (MoveFileExW(
            active_manifest.c_str(),
            archived_manifest.c_str(),
            MOVEFILE_WRITE_THROUGH
        ) == FALSE) {
        throw std::system_error(
            static_cast<int>(GetLastError()),
            std::system_category(),
            "could not archive conflicting deployment manifest"
        );
    }
    try {
        auto result = install(target_directory, proxy_source);
        result.message =
            "Archived the conflicting deployment record, backed up the "
            "current dxgi.dll (SHA-256 " + conflict_hash + "), and installed "
            "CheekyRender. Cleanup will restore that exact file.";
        return result;
    } catch (...) {
        if (!std::filesystem::exists(active_manifest) &&
            std::filesystem::exists(archived_manifest)) {
            MoveFileExW(
                archived_manifest.c_str(),
                active_manifest.c_str(),
                MOVEFILE_WRITE_THROUGH
            );
        }
        throw;
    }
}

DeploymentResult DeploymentManager::update_installed_proxy(
    const std::filesystem::path& proxy_source
) {
    const auto inspection = inspect();
    if (inspection.state != DeploymentFileState::installed) {
        throw std::runtime_error(
            "proxy update requires an active installed deployment"
        );
    }
    const auto source = std::filesystem::absolute(
        proxy_source
    ).lexically_normal();
    if (!std::filesystem::is_regular_file(source)) {
        throw std::runtime_error(
            "proxy source does not exist: " + source.string()
        );
    }
    const auto replacement_hash = sha256_file(source);
    if (replacement_hash == inspection.installed_sha256) {
        return {
            .changed_target = false,
            .message = "The installed CheekyRender proxy is current.",
        };
    }

    const auto active_manifest = state_root_ / manifest_name;
    auto record = read_manifest(active_manifest);
    const auto original_record = record;
    const auto rollback_file =
        record.backup_directory / L"installed-update-rollback.dll";
    if (std::filesystem::exists(rollback_file)) {
        throw std::runtime_error(
            "a previous proxy update rollback file still exists; refusing "
            "to overwrite it"
        );
    }
    std::filesystem::copy_file(
        record.target_file,
        rollback_file,
        std::filesystem::copy_options::none
    );
    if (sha256_file(rollback_file) != record.installed_sha256) {
        std::error_code ignored;
        std::filesystem::remove(rollback_file, ignored);
        throw std::runtime_error(
            "proxy update rollback copy failed SHA-256 verification"
        );
    }

    try {
        atomic_copy(source, record.target_file, replacement_hash);
        record.installed_sha256 = replacement_hash;
        record.status = L"installed";
        write_manifest(active_manifest, record);
        std::error_code error;
        if (!std::filesystem::remove(rollback_file, error) || error) {
            throw std::runtime_error(
                "proxy was updated, but its temporary rollback file could "
                "not be removed"
            );
        }
    } catch (...) {
        try {
            atomic_copy(
                rollback_file,
                original_record.target_file,
                original_record.installed_sha256
            );
            write_manifest(active_manifest, original_record);
            std::error_code ignored;
            std::filesystem::remove(rollback_file, ignored);
        } catch (...) {
        }
        throw;
    }

    return {
        .changed_target = true,
        .message =
            "Updated the installed CheekyRender proxy while preserving "
            "the original Cleanup backup.",
    };
}

DeploymentResult DeploymentManager::cleanup() {
    const auto active_manifest = state_root_ / manifest_name;
    if (!std::filesystem::exists(active_manifest)) {
        return {
            .changed_target = false,
            .message = "No CheekyRender deployment is active.",
        };
    }

    const auto record = read_manifest(active_manifest);
    if (record.previous_file_existed) {
        if (!std::filesystem::is_regular_file(record.backup_file) ||
            sha256_file(record.backup_file) != record.previous_sha256) {
            throw std::runtime_error(
                "the recorded backup is missing or failed SHA-256 "
                "verification; cleanup aborted"
            );
        }
    }

    bool changed{};
    if (std::filesystem::exists(record.target_file)) {
        const auto current_hash = sha256_file(record.target_file);
        if (current_hash == record.installed_sha256) {
            if (record.previous_file_existed) {
                atomic_copy(
                    record.backup_file,
                    record.target_file,
                    record.previous_sha256
                );
            } else if (DeleteFileW(record.target_file.c_str()) == FALSE) {
                throw std::system_error(
                    static_cast<int>(GetLastError()),
                    std::system_category(),
                    "could not remove the verified CheekyRender proxy"
                );
            }
            changed = true;
        } else if (!(record.previous_file_existed &&
                     current_hash == record.previous_sha256)) {
            throw std::runtime_error(
                "cleanup refused: target dxgi.dll differs from both the "
                "installed CheekyRender hash and the recorded backup hash"
            );
        }
    } else if (record.previous_file_existed) {
        throw std::runtime_error(
            "cleanup refused: target dxgi.dll is missing and the previous "
            "file must be restored"
        );
    }

    complete_manifest(active_manifest, record);
    return {
        .changed_target = changed,
        .message =
            record.previous_file_existed
                ? (changed
                       ? "Restored the verified previous dxgi.dll. The "
                         "backup and completed manifest were retained."
                       : "The previous dxgi.dll was already restored. The "
                         "deployment record was finalized.")
                : (changed
                       ? "Removed the verified CheekyRender dxgi.dll. The "
                         "completed manifest was retained."
                       : "The CheekyRender dxgi.dll was already absent. "
                         "The deployment record was finalized."),
    };
}

}  // namespace xrfb

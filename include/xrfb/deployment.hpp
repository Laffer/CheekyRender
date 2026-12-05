#pragma once

#include <filesystem>
#include <string>

namespace xrfb {

enum class ProxyFileState {
    missing,
    current,
    different,
};

struct ProxyFileInspection {
    ProxyFileState state{ProxyFileState::missing};
    std::filesystem::path target_file;
    std::string supplied_sha256;
    std::string current_sha256;
};

enum class DeploymentFileState {
    no_active_deployment,
    pending,
    installed,
    previous_file_already_restored,
    conflict,
};

struct DeploymentInspection {
    DeploymentFileState state{
        DeploymentFileState::no_active_deployment
    };
    std::filesystem::path target_file;
    std::filesystem::path backup_file;
    std::string installed_sha256;
    std::string current_sha256;
    bool previous_file_existed{};
    std::string message;
};

struct DeploymentResult {
    bool changed_target{};
    std::string message;
};

[[nodiscard]] ProxyFileInspection inspect_proxy_file(
    const std::filesystem::path& target_directory,
    const std::filesystem::path& proxy_source
);

DeploymentResult deploy_proxy_file(
    const std::filesystem::path& target_directory,
    const std::filesystem::path& proxy_source,
    bool replace_existing
);

DeploymentResult uninstall_proxy_file(
    const std::filesystem::path& target_directory
);

class DeploymentManager {
public:
    explicit DeploymentManager(std::filesystem::path state_root);

    [[nodiscard]] const std::filesystem::path& state_root() const noexcept;
    [[nodiscard]] DeploymentInspection inspect() const;
    [[nodiscard]] bool installed_proxy_update_required(
        const std::filesystem::path& proxy_source
    ) const;

    DeploymentResult install(
        const std::filesystem::path& target_directory,
        const std::filesystem::path& proxy_source
    );

    DeploymentResult adopt_conflict_and_install(
        const std::filesystem::path& target_directory,
        const std::filesystem::path& proxy_source
    );

    DeploymentResult update_installed_proxy(
        const std::filesystem::path& proxy_source
    );

    DeploymentResult cleanup();

private:
    std::filesystem::path state_root_;
};

}  // namespace xrfb

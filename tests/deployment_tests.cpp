#include "test_support.hpp"

#include "xrfb/deployment.hpp"

#include <Windows.h>

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace {

class TemporaryDeploymentTree {
public:
    explicit TemporaryDeploymentTree(const std::string& test_name) {
        root_ = std::filesystem::temp_directory_path() /
            (
                "CheekyRender-tests-" +
                std::to_string(GetCurrentProcessId()) +
                "-" + test_name
            );
        std::error_code ignored;
        std::filesystem::remove_all(root_, ignored);
        std::filesystem::create_directories(game());
        std::filesystem::create_directories(source());
    }

    ~TemporaryDeploymentTree() {
        std::error_code ignored;
        std::filesystem::remove_all(root_, ignored);
    }

    [[nodiscard]] std::filesystem::path game() const {
        return root_ / "game";
    }

    [[nodiscard]] std::filesystem::path source() const {
        return root_ / "source";
    }

    [[nodiscard]] std::filesystem::path state() const {
        return root_ / "state";
    }

private:
    std::filesystem::path root_;
};

void write_text(
    const std::filesystem::path& path,
    const std::string& value
) {
    std::ofstream output{path, std::ios::binary | std::ios::trunc};
    if (!output) {
        throw std::runtime_error("test could not write " + path.string());
    }
    output << value;
}

[[nodiscard]] std::string read_text(
    const std::filesystem::path& path
) {
    std::ifstream input{path, std::ios::binary};
    return {
        std::istreambuf_iterator<char>{input},
        std::istreambuf_iterator<char>{},
    };
}

}  // namespace

XRFB_TEST(deployment_backs_up_and_restores_existing_proxy) {
    TemporaryDeploymentTree tree{"restore"};
    const auto target = tree.game() / "dxgi.dll";
    const auto source = tree.source() / "dxgi.dll";
    write_text(target, "original third-party proxy placeholder");
    write_text(source, "new xrfb placeholder");

    xrfb::DeploymentManager deployment{tree.state()};
    const auto installed = deployment.install(tree.game(), source);
    XRFB_REQUIRE(installed.changed_target);
    XRFB_REQUIRE(read_text(target) == "new xrfb placeholder");

    const auto inspection = deployment.inspect();
    XRFB_REQUIRE(
        inspection.state == xrfb::DeploymentFileState::installed
    );
    XRFB_REQUIRE(inspection.previous_file_existed);
    XRFB_REQUIRE(std::filesystem::exists(inspection.backup_file));

    const auto cleaned = deployment.cleanup();
    XRFB_REQUIRE(cleaned.changed_target);
    XRFB_REQUIRE(
        read_text(target) ==
        "original third-party proxy placeholder"
    );
    XRFB_REQUIRE(
        deployment.inspect().state ==
        xrfb::DeploymentFileState::no_active_deployment
    );
    XRFB_REQUIRE(
        std::filesystem::exists(
            inspection.backup_file.parent_path() / "completed.ini"
        )
    );
}

XRFB_TEST(deployment_removes_own_proxy_when_no_previous_file_existed) {
    TemporaryDeploymentTree tree{"remove"};
    const auto target = tree.game() / "dxgi.dll";
    const auto source = tree.source() / "dxgi.dll";
    write_text(source, "new xrfb placeholder");

    xrfb::DeploymentManager deployment{tree.state()};
    deployment.install(tree.game(), source);
    XRFB_REQUIRE(std::filesystem::exists(target));

    deployment.cleanup();
    XRFB_REQUIRE(!std::filesystem::exists(target));
    XRFB_REQUIRE(
        deployment.inspect().state ==
        xrfb::DeploymentFileState::no_active_deployment
    );
}

XRFB_TEST(cleanup_refuses_to_overwrite_unknown_proxy_change) {
    TemporaryDeploymentTree tree{"conflict"};
    const auto target = tree.game() / "dxgi.dll";
    const auto source = tree.source() / "dxgi.dll";
    write_text(target, "original proxy");
    write_text(source, "xrfb proxy");

    xrfb::DeploymentManager deployment{tree.state()};
    deployment.install(tree.game(), source);
    write_text(target, "third-party update after installation");

    XRFB_REQUIRE(
        deployment.inspect().state ==
        xrfb::DeploymentFileState::conflict
    );

    bool refused{};
    try {
        deployment.cleanup();
    } catch (const std::runtime_error&) {
        refused = true;
    }
    XRFB_REQUIRE(refused);
    XRFB_REQUIRE(
        read_text(target) == "third-party update after installation"
    );
    XRFB_REQUIRE(std::filesystem::exists(tree.state() / "active.ini"));
}

XRFB_TEST(second_install_is_refused_until_cleanup) {
    TemporaryDeploymentTree tree{"double-install"};
    const auto source = tree.source() / "dxgi.dll";
    write_text(source, "xrfb proxy");

    xrfb::DeploymentManager deployment{tree.state()};
    deployment.install(tree.game(), source);

    bool refused{};
    try {
        deployment.install(tree.game(), source);
    } catch (const std::runtime_error&) {
        refused = true;
    }
    XRFB_REQUIRE(refused);
    deployment.cleanup();
}

XRFB_TEST(proxy_update_preserves_original_cleanup_backup) {
    TemporaryDeploymentTree tree{"update"};
    const auto target = tree.game() / "dxgi.dll";
    const auto first_source = tree.source() / "first.dll";
    const auto second_source = tree.source() / "second.dll";
    write_text(target, "original proxy");
    write_text(first_source, "first xrfb proxy");
    write_text(second_source, "second xrfb proxy");

    xrfb::DeploymentManager deployment{tree.state()};
    deployment.install(tree.game(), first_source);
    XRFB_REQUIRE(!deployment.installed_proxy_update_required(first_source));
    XRFB_REQUIRE(deployment.installed_proxy_update_required(second_source));

    const auto updated = deployment.update_installed_proxy(second_source);
    XRFB_REQUIRE(updated.changed_target);
    XRFB_REQUIRE(read_text(target) == "second xrfb proxy");
    XRFB_REQUIRE(!deployment.installed_proxy_update_required(second_source));

    deployment.cleanup();
    XRFB_REQUIRE(read_text(target) == "original proxy");
}

XRFB_TEST(conflict_adoption_preserves_current_file_as_new_cleanup_target) {
    TemporaryDeploymentTree tree{"adopt-conflict"};
    const auto target = tree.game() / "dxgi.dll";
    const auto first_source = tree.source() / "first.dll";
    const auto second_source = tree.source() / "second.dll";
    write_text(target, "original proxy");
    write_text(first_source, "first xrfb proxy");
    write_text(second_source, "second xrfb proxy");

    xrfb::DeploymentManager deployment{tree.state()};
    deployment.install(tree.game(), first_source);
    const auto first_inspection = deployment.inspect();
    write_text(target, "external replacement that must survive cleanup");
    XRFB_REQUIRE(
        deployment.inspect().state == xrfb::DeploymentFileState::conflict
    );

    const auto adopted = deployment.adopt_conflict_and_install(
        tree.game(),
        second_source
    );
    XRFB_REQUIRE(adopted.changed_target);
    XRFB_REQUIRE(read_text(target) == "second xrfb proxy");
    XRFB_REQUIRE(std::filesystem::exists(
        first_inspection.backup_file.parent_path() /
        "superseded-conflict.ini"
    ));
    const auto second_inspection = deployment.inspect();
    XRFB_REQUIRE(read_text(second_inspection.backup_file) ==
        "external replacement that must survive cleanup");

    deployment.cleanup();
    XRFB_REQUIRE(read_text(target) ==
        "external replacement that must survive cleanup");
}

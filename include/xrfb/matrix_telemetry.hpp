#pragma once

#include <array>
#include <optional>

namespace xrfb {

enum class MatrixConvention {
    row_vector,
    column_vector,
};

struct PerspectiveMatrixMatch {
    MatrixConvention convention{};
    float aspect_ratio{};
    float horizontal_scale{};
    float vertical_scale{};
    float depth_a{};
    float depth_b{};
};

struct CameraMatrixPairMatch {
    bool view_first{};
    MatrixConvention view_convention{};
    PerspectiveMatrixMatch projection{};
};

[[nodiscard]] std::optional<PerspectiveMatrixMatch>
detect_perspective_matrix(
    const std::array<float, 16>& matrix
) noexcept;

[[nodiscard]] std::optional<MatrixConvention> detect_rigid_matrix(
    const std::array<float, 16>& matrix
) noexcept;

[[nodiscard]] std::optional<CameraMatrixPairMatch>
detect_camera_matrix_pair(
    const std::array<float, 32>& values
) noexcept;

}  // namespace xrfb

#include "xrfb/matrix_telemetry.hpp"

#include <algorithm>
#include <cstddef>
#include <cmath>
#include <initializer_list>

namespace xrfb {

namespace {

constexpr float zero_epsilon = 0.0001F;

[[nodiscard]] bool near_zero(const float value) noexcept {
    return std::abs(value) <= zero_epsilon;
}

[[nodiscard]] bool near_one(const float value) noexcept {
    return std::abs(value - 1.0F) <= 0.01F;
}

[[nodiscard]] bool finite_matrix(
    const std::array<float, 16>& matrix
) noexcept {
    return std::all_of(
        matrix.begin(),
        matrix.end(),
        [](const float value) { return std::isfinite(value); }
    );
}

[[nodiscard]] bool indices_near_zero(
    const std::array<float, 16>& matrix,
    const std::initializer_list<std::size_t> indices
) noexcept {
    return std::all_of(
        indices.begin(),
        indices.end(),
        [&](const std::size_t index) {
            return near_zero(matrix[index]);
        }
    );
}

[[nodiscard]] bool valid_scales(
    const float horizontal,
    const float vertical
) noexcept {
    const auto horizontal_abs = std::abs(horizontal);
    const auto vertical_abs = std::abs(vertical);
    if (horizontal_abs < 0.05F || horizontal_abs > 20.0F ||
        vertical_abs < 0.05F || vertical_abs > 20.0F) {
        return false;
    }
    const auto aspect = vertical_abs / horizontal_abs;
    return aspect >= 0.2F && aspect <= 5.0F;
}

[[nodiscard]] float dot3(
    const std::array<float, 3>& left,
    const std::array<float, 3>& right
) noexcept {
    return left[0] * right[0] + left[1] * right[1] +
        left[2] * right[2];
}

[[nodiscard]] bool orthonormal_basis(
    const std::array<float, 16>& matrix
) noexcept {
    const std::array<float, 3> x{matrix[0], matrix[1], matrix[2]};
    const std::array<float, 3> y{matrix[4], matrix[5], matrix[6]};
    const std::array<float, 3> z{matrix[8], matrix[9], matrix[10]};
    constexpr float norm_tolerance = 0.08F;
    constexpr float dot_tolerance = 0.08F;
    return std::abs(dot3(x, x) - 1.0F) <= norm_tolerance &&
        std::abs(dot3(y, y) - 1.0F) <= norm_tolerance &&
        std::abs(dot3(z, z) - 1.0F) <= norm_tolerance &&
        std::abs(dot3(x, y)) <= dot_tolerance &&
        std::abs(dot3(x, z)) <= dot_tolerance &&
        std::abs(dot3(y, z)) <= dot_tolerance;
}

}  // namespace

std::optional<PerspectiveMatrixMatch> detect_perspective_matrix(
    const std::array<float, 16>& matrix
) noexcept {
    if (!finite_matrix(matrix) ||
        !valid_scales(matrix[0], matrix[5]) ||
        !near_zero(matrix[15])) {
        return std::nullopt;
    }

    const auto make_match = [&](const MatrixConvention convention,
                                const float depth_b) {
        return PerspectiveMatrixMatch{
            convention,
            std::abs(matrix[5] / matrix[0]),
            matrix[0],
            matrix[5],
            matrix[10],
            depth_b,
        };
    };

    if (indices_near_zero(
            matrix,
            {1U, 2U, 3U, 4U, 6U, 7U, 12U, 13U}
        ) &&
        std::abs(matrix[8]) <= 0.5F &&
        std::abs(matrix[9]) <= 0.5F &&
        std::abs(std::abs(matrix[11]) - 1.0F) <= 0.01F &&
        std::abs(matrix[14]) > zero_epsilon) {
        return make_match(MatrixConvention::row_vector, matrix[14]);
    }

    if (indices_near_zero(
            matrix,
            {1U, 3U, 4U, 7U, 8U, 9U, 12U, 13U}
        ) &&
        std::abs(matrix[2]) <= 0.5F &&
        std::abs(matrix[6]) <= 0.5F &&
        std::abs(std::abs(matrix[14]) - 1.0F) <= 0.01F &&
        std::abs(matrix[11]) > zero_epsilon) {
        return make_match(MatrixConvention::column_vector, matrix[11]);
    }

    return std::nullopt;
}

std::optional<MatrixConvention> detect_rigid_matrix(
    const std::array<float, 16>& matrix
) noexcept {
    if (!finite_matrix(matrix) || !near_one(matrix[15]) ||
        !orthonormal_basis(matrix)) {
        return std::nullopt;
    }
    if (near_zero(matrix[3]) && near_zero(matrix[7]) &&
        near_zero(matrix[11])) {
        return MatrixConvention::row_vector;
    }
    if (near_zero(matrix[12]) && near_zero(matrix[13]) &&
        near_zero(matrix[14])) {
        return MatrixConvention::column_vector;
    }
    return std::nullopt;
}

std::optional<CameraMatrixPairMatch> detect_camera_matrix_pair(
    const std::array<float, 32>& values
) noexcept {
    std::array<float, 16> first{};
    std::array<float, 16> second{};
    std::copy_n(values.begin(), first.size(), first.begin());
    std::copy_n(values.begin() + first.size(), second.size(), second.begin());

    if (const auto view = detect_rigid_matrix(first)) {
        if (const auto projection = detect_perspective_matrix(second)) {
            return CameraMatrixPairMatch{true, *view, *projection};
        }
    }
    if (const auto projection = detect_perspective_matrix(first)) {
        if (const auto view = detect_rigid_matrix(second)) {
            return CameraMatrixPairMatch{false, *view, *projection};
        }
    }
    return std::nullopt;
}

}  // namespace xrfb

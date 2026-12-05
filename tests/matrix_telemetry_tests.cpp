#include "test_support.hpp"

#include "xrfb/matrix_telemetry.hpp"

#include <algorithm>
#include <array>
#include <cstddef>

namespace {

constexpr std::array<float, 16> row_view{
    1.0F, 0.0F, 0.0F, 0.0F,
    0.0F, 1.0F, 0.0F, 0.0F,
    0.0F, 0.0F, 1.0F, 0.0F,
    12.0F, -3.0F, 5.0F, 1.0F,
};

constexpr std::array<float, 16> row_projection{
    0.974279F, 0.0F, 0.0F, 0.0F,
    0.0F, 1.732051F, 0.0F, 0.0F,
    0.0F, 0.0F, 1.0001F, 1.0F,
    0.0F, 0.0F, -0.10001F, 0.0F,
};

}  // namespace

XRFB_TEST(matrix_telemetry_detects_row_vector_camera_pair) {
    std::array<float, 32> pair{};
    std::copy(row_view.begin(), row_view.end(), pair.begin());
    std::copy(
        row_projection.begin(),
        row_projection.end(),
        pair.begin() + row_view.size()
    );

    const auto result = xrfb::detect_camera_matrix_pair(pair);
    XRFB_REQUIRE(result.has_value());
    XRFB_REQUIRE(result->view_first);
    XRFB_REQUIRE(
        result->projection.convention ==
        xrfb::MatrixConvention::row_vector
    );
    XRFB_REQUIRE(result->projection.aspect_ratio > 1.77F);
    XRFB_REQUIRE(result->projection.aspect_ratio < 1.79F);
}

XRFB_TEST(matrix_telemetry_detects_transposed_projection) {
    std::array<float, 16> transposed{};
    for (std::size_t row = 0; row < 4; ++row) {
        for (std::size_t column = 0; column < 4; ++column) {
            transposed[row * 4U + column] =
                row_projection[column * 4U + row];
        }
    }
    const auto result = xrfb::detect_perspective_matrix(transposed);
    XRFB_REQUIRE(result.has_value());
    XRFB_REQUIRE(
        result->convention == xrfb::MatrixConvention::column_vector
    );
}

XRFB_TEST(matrix_telemetry_rejects_identity_pair) {
    std::array<float, 32> pair{};
    pair[0] = pair[5] = pair[10] = pair[15] = 1.0F;
    pair[16] = pair[21] = pair[26] = pair[31] = 1.0F;
    XRFB_REQUIRE(!xrfb::detect_camera_matrix_pair(pair).has_value());
}

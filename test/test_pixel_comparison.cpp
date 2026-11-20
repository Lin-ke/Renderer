#include "test_assertions.h"
#include "pixel_comparison.h"
#include "test_utils.h"

TEST_CASE("Screenshot comparison locates differences and writes a pixel mask", "[test_infrastructure][pixels]") {
    const auto directory = test_utils::TestContext::project_dir() / "pixel-comparison";
    const auto baseline = directory / "baseline.png";
    const auto diff_path = directory / "diff.png";
    const std::vector<uint8_t> expected{20, 30, 40, 255, 50, 60, 70, 255};
    REQUIRE(test_utils::save_screenshot_png(baseline.string(), 2, 1, expected));

    auto actual = expected;
    actual[0] += 1;
    actual[7] -= 5;
    const test_utils::RgbaImageView view{actual, 2, 1};
    CHECK(test_utils::compare_pixels_to_png(view, baseline, 5, diff_path).matches());
    CHECK_FALSE(std::filesystem::exists(diff_path));

    const auto comparison = test_utils::compare_pixels_to_png(view, baseline, 1, diff_path);
    CAPTURE(comparison);
    CHECK_FALSE(comparison.matches());
    CHECK(comparison.different_pixels == 1);
    CHECK(comparison.max_channel_delta == 5);
    REQUIRE(comparison.first_mismatch);
    CHECK(comparison.first_mismatch->x == 1);
    CHECK(comparison.first_mismatch->y == 0);
    CHECK(comparison.first_mismatch->actual[3] == 250);
    CHECK(comparison.first_mismatch->expected[3] == 255);

    const std::array<uint8_t, 8> mask{0, 0, 0, 0, 255, 0, 0, 255};
    CHECK(test_utils::compare_pixels_to_png({mask, 2, 1}, diff_path).matches());
    CHECK_FALSE(test_utils::compare_pixels_to_png({actual, 1, 2}, baseline).matches());
    CHECK_FALSE(test_utils::compare_pixels_to_png(view, directory / "missing.png").matches());
}

#include "engine/PageCrop.h"
#include "engine/PageGeometry.h"

#include <cmath>
#include <iostream>
#include <limits>

namespace {

bool closeTo(double actual, double expected, double tolerance = 1e-7) {
    return std::abs(actual - expected) <= tolerance;
}

bool testCropMatrix() {
    int failures = 0;
    for (int rotation = 0; rotation < 4; ++rotation) {
        pdf::PageGeometry geometry;
        geometry.left = 50.0;
        geometry.bottom = 80.0;
        geometry.right = 500.0;
        geometry.top = 700.0;
        geometry.mediaLeft = 0.0;
        geometry.mediaBottom = 0.0;
        geometry.mediaRight = 612.0;
        geometry.mediaTop = 792.0;
        geometry.rotation = rotation;

        pdf::PageRect cropDisplay{
            geometry.displayWidthPoints() * 0.20,
            geometry.displayHeightPoints() * 0.25,
            geometry.displayWidthPoints() * 0.80,
            geometry.displayHeightPoints() * 0.75
        };
        pdf::PageRect cropUser;
        if (!pdf::displayRectToCropBox(geometry, cropDisplay, cropUser)) {
            std::cerr << "[FAIL] crop conversion rejected a valid non-zero-origin box\n";
            ++failures;
            continue;
        }
        if (cropUser.left < geometry.left || cropUser.bottom < geometry.bottom ||
            cropUser.right > geometry.right || cropUser.top > geometry.top ||
            cropUser.right - cropUser.left < 10.0 || cropUser.top - cropUser.bottom < 10.0) {
            std::cerr << "[FAIL] crop box escaped the visible box or missed 10pt dimensions\n";
            ++failures;
        }

        pdf::PageRect roundTripDisplay;
        if (!pdf::cropBoxToDisplayRect(geometry, cropUser, roundTripDisplay) ||
            !closeTo(roundTripDisplay.left, cropDisplay.left) ||
            !closeTo(roundTripDisplay.bottom, cropDisplay.bottom) ||
            !closeTo(roundTripDisplay.right, cropDisplay.right) ||
            !closeTo(roundTripDisplay.top, cropDisplay.top)) {
            std::cerr << "[FAIL] crop/display round trip disagrees for rotation " << rotation << "\n";
            ++failures;
        }

        pdf::PageGeometry repeated = geometry;
        repeated.left = cropUser.left;
        repeated.bottom = cropUser.bottom;
        repeated.right = cropUser.right;
        repeated.top = cropUser.top;
        pdf::PageRect secondDisplay{10.0, 10.0, 30.0, 30.0};
        pdf::PageRect secondUser;
        if (!pdf::displayRectToCropBox(repeated, secondDisplay, secondUser) ||
            secondUser.left < repeated.left || secondUser.bottom < repeated.bottom ||
            secondUser.right > repeated.right || secondUser.top > repeated.top) {
            std::cerr << "[FAIL] repeated crop escaped the previously cropped visible box\n";
            ++failures;
        }
    }
    return failures == 0;
}

bool testResetAndValidation() {
    pdf::PageGeometry geometry;
    geometry.left = 50.0;
    geometry.bottom = 80.0;
    geometry.right = 500.0;
    geometry.top = 700.0;
    geometry.mediaLeft = 0.0;
    geometry.mediaBottom = 0.0;
    geometry.mediaRight = 612.0;
    geometry.mediaTop = 792.0;
    geometry.rotation = 0;

    pdf::PageRect reset;
    if (!pdf::resetCropToMediaBox(geometry, reset) ||
        !closeTo(reset.left, geometry.mediaLeft) ||
        !closeTo(reset.bottom, geometry.mediaBottom) ||
        !closeTo(reset.right, geometry.mediaRight) ||
        !closeTo(reset.top, geometry.mediaTop)) {
        std::cerr << "[FAIL] reset crop did not restore the MediaBox\n";
        return false;
    }

    const pdf::PageRect invalid[]{
        {-1.0, 100.0, 300.0, 400.0},
        {100.0, 100.0, 100.0, 400.0},
        {100.0, 100.0, 300.0, 100.0},
        {100.0, 100.0, std::numeric_limits<double>::quiet_NaN(), 400.0},
    };
    for (const auto& rect : invalid) {
        if (pdf::validateCropBox(rect, geometry)) {
            std::cerr << "[FAIL] hostile crop box was accepted\n";
            return false;
        }
    }
    return true;
}

} // namespace

int main() {
    if (!testCropMatrix() || !testResetAndValidation()) {
        return 1;
    }
    std::cout << "[ok] persistent crop conversion matrix\n";
    return 0;
}

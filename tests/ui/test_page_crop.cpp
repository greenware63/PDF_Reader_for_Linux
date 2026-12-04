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
            std::cerr << "[FAIL] crop/display round trip disagrees for rotation " << rotation
                      << " crop={" << cropUser.left << ',' << cropUser.bottom << ',' << cropUser.right << ',' << cropUser.top
                      << "} display={" << roundTripDisplay.left << ',' << roundTripDisplay.bottom << ','
                      << roundTripDisplay.right << ',' << roundTripDisplay.top
                      << "} expected={" << cropDisplay.left << ',' << cropDisplay.bottom << ','
                      << cropDisplay.right << ',' << cropDisplay.top << "}\n";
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

    const double inf = std::numeric_limits<double>::infinity();
    const pdf::PageRect invalid[]{
        {-1.0, 100.0, 300.0, 400.0},
        {10.0, -1.0, 300.0, 400.0},
        {100.0, 100.0, 620.0, 400.0},
        {100.0, 100.0, 300.0, 800.0},
        {300.0, 100.0, 100.0, 400.0},
        {100.0, 400.0, 300.0, 100.0},
        {100.0, 100.0, 100.0, 400.0},
        {100.0, 100.0, 300.0, 100.0},
        {100.0, 100.0, 100.5, 400.0},
        {100.0, 100.0, 300.0, 100.5},
        {100.0, 100.0, std::numeric_limits<double>::quiet_NaN(), 400.0},
        {100.0, 100.0, inf, 400.0},
        {100.0, -inf, 300.0, 400.0},
        {100.0, 100.0, 1.0e9, 400.0},
    };
    for (const auto& rect : invalid) {
        if (pdf::validateCropBox(rect, geometry) ||
            pdf::validateCropBoxInMediaBox(rect, geometry)) {
            std::cerr << "[FAIL] hostile crop box was accepted\n";
            return false;
        }
    }

    // Validate full-extent display-to-crop conversion with non-zero origin & fractional bounds across all 4 rotations.
    for (int rotation = 0; rotation < 4; ++rotation) {
        pdf::PageGeometry fracGeom{40.125, 50.25, 540.375, 700.75,
                                   10.0, 20.0, 620.0, 810.0, rotation, false, true};
        const double dw = fracGeom.displayWidthPoints();
        const double dh = fracGeom.displayHeightPoints();
        pdf::PageRect fullCrop;
        if (!pdf::displayRectToCropBox(fracGeom, pdf::PageRect{0.0, dh, dw, 0.0}, fullCrop)) {
            std::cerr << "[FAIL] full-extent crop rejected for non-zero fractional origin rot=" << rotation << "\n";
            return false;
        }
        if (std::abs(fullCrop.left - fracGeom.left) > 1e-6 ||
            std::abs(fullCrop.bottom - fracGeom.bottom) > 1e-6 ||
            std::abs(fullCrop.right - fracGeom.right) > 1e-6 ||
            std::abs(fullCrop.top - fracGeom.top) > 1e-6) {
            std::cerr << "[FAIL] full-extent crop coordinates drifted for rot=" << rotation << "\n";
            return false;
        }
        pdf::PageRect negativeDisplay{-2.0, dh, dw, 0.0};
        pdf::PageRect outCrop;
        if (pdf::displayRectToCropBox(fracGeom, negativeDisplay, outCrop)) {
            std::cerr << "[FAIL] negative display coordinates should be rejected\n";
            return false;
        }
        pdf::PageRect zeroDisplay{10.0, 20.0, 10.0, 20.0};
        if (pdf::displayRectToCropBox(fracGeom, zeroDisplay, outCrop)) {
            std::cerr << "[FAIL] zero-size display rectangle should be rejected\n";
            return false;
        }
    }

    // Placeholder page must always fail closed even for finite in-bounds rectangles.
    const pdf::PageGeometry placeholderGeom{0.0, 0.0, 612.0, 792.0, 0.0, 0.0, 612.0, 792.0, 0, true, false};
    pdf::PageRect phCrop;
    if (pdf::displayRectToCropBox(placeholderGeom, pdf::PageRect{20.0, 120.0, 220.0, 20.0}, phCrop) ||
        pdf::validateCropBoxInMediaBox(pdf::PageRect{20.0, 20.0, 220.0, 220.0}, placeholderGeom)) {
        std::cerr << "[FAIL] placeholder page accepted crop\n";
        return false;
    }

    // validateCropBoxInMediaBox accepts expansion back to MediaBox while validateCropBox stays inside visible box.
    const pdf::PageGeometry alreadyCropped{100.0, 100.0, 400.0, 500.0, 0.0, 0.0, 612.0, 792.0, 0, false, true};
    const pdf::PageRect mediaBoxRect{0.0, 0.0, 612.0, 792.0};
    if (!pdf::validateCropBoxInMediaBox(mediaBoxRect, alreadyCropped) ||
        pdf::validateCropBox(mediaBoxRect, alreadyCropped)) {
        std::cerr << "[FAIL] MediaBox reset vs visible-box crop validation semantics mismatch\n";
        return false;
    }

    // Unresolved inherited-MediaBox records allow UI visible preview but fail closed for persisted MediaBox checks & ResetCrop.
    const pdf::PageGeometry unresolvedGeom{
        40.0, 50.0, 540.0, 700.0, 40.0, 50.0, 540.0, 700.0, 0, false, false, true};
    pdf::PageRect previewCrop;
    pdf::PageRect resetOut;
    if (!pdf::displayRectToCropBox(unresolvedGeom, pdf::PageRect{10.0, 110.0, 110.0, 10.0}, previewCrop) ||
        !pdf::validateCropBox(pdf::PageRect{50.0, 60.0, 200.0, 200.0}, unresolvedGeom) ||
        pdf::validateCropBoxInMediaBox(pdf::PageRect{50.0, 60.0, 200.0, 200.0}, unresolvedGeom) ||
        pdf::resetCropToMediaBox(unresolvedGeom, resetOut)) {
        std::cerr << "[FAIL] unresolved MediaBox guard behaved unexpectedly\n";
        return false;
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

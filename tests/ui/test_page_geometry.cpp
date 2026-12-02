#include "engine/PageGeometry.h"
#include "ipc/IpcMessages.h"
#include "TestIsolation.h"

#include <fpdf_edit.h>
#include <fpdf_transformpage.h>
#include <fpdfview.h>

#include <QByteArray>
#include <QApplication>
#include <QTemporaryDir>

#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <string>

bool writeOriginFixture(const QString& path, bool nonzeroMedia, bool cropped, int rotation);
bool runPageOriginFixtures(const QString& directory);

namespace {

void reportFailure(const std::string& message, int& failures) {
    std::cerr << "[FAIL] " << message << '\n';
    ++failures;
}

bool closeTo(double actual, double expected, double tolerance = 1e-8) {
    return std::abs(actual - expected) <= tolerance;
}

pdf::PageGeometry testGeometry(int rotation) {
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
    return geometry;
}

pdf::PagePoint rotateForView(pdf::PagePoint display, double width, double height, int rotation) {
    switch (rotation) {
        case 1: return {height - display.y, display.x};
        case 2: return {width - display.x, height - display.y};
        case 3: return {display.y, width - display.x};
        default: return display;
    }
}

bool testConverters() {
    int failures = 0;
    for (int rotation = 0; rotation < 4; ++rotation) {
        const auto geometry = testGeometry(rotation);
        const pdf::PagePoint users[] = {
            {geometry.left, geometry.bottom},
            {geometry.right, geometry.top},
            {geometry.left + 137.25, geometry.bottom + 211.75},
        };
        for (const auto& user : users) {
            pdf::PagePoint display;
            pdf::PagePoint roundTrip;
            pdf::PagePoint expected;
            const double localX = user.x - geometry.left;
            const double localY = geometry.top - user.y;
            switch (rotation) {
                case 1: expected = {user.y - geometry.bottom, user.x - geometry.left}; break;
                case 2: expected = {geometry.right - user.x, user.y - geometry.bottom}; break;
                case 3: expected = {geometry.top - user.y, geometry.right - user.x}; break;
                default: expected = {localX, localY}; break;
            }
            if (!pdf::userToDisplay(geometry, user, display) ||
                !closeTo(display.x, expected.x) || !closeTo(display.y, expected.y) ||
                !pdf::displayToUser(geometry, display, roundTrip) ||
                !closeTo(roundTrip.x, user.x) || !closeTo(roundTrip.y, user.y)) {
                reportFailure("point converter mapping/round trip failed for rotation " +
                              std::to_string(rotation), failures);
            }
            for (int viewRotation = 0; viewRotation < 4; ++viewRotation) {
                pdf::PagePoint baseDisplay, rotatedDisplay, expectedDisplay, restoredDisplay;
                auto combined = geometry;
                combined.rotation = (rotation + viewRotation) % 4;
                if (!pdf::userToDisplay(geometry, user, baseDisplay) ||
                    !pdf::rotateDisplayPointForView(geometry, baseDisplay, viewRotation * 90,
                                                    rotatedDisplay) ||
                    !pdf::userToDisplay(combined, user, expectedDisplay) ||
                    !pdf::unrotateDisplayPointForView(geometry, rotatedDisplay, viewRotation * 90,
                                                      restoredDisplay) ||
                    !closeTo(rotatedDisplay.x, expectedDisplay.x) ||
                    !closeTo(rotatedDisplay.y, expectedDisplay.y) ||
                    !closeTo(restoredDisplay.x, baseDisplay.x) ||
                    !closeTo(restoredDisplay.y, baseDisplay.y)) {
                    reportFailure("view-rotation composition failed for intrinsic/view rotation " +
                                  std::to_string(rotation) + "/" + std::to_string(viewRotation), failures);
                }
            }
        }

        const pdf::PageRect userRect{geometry.left + 25.0, geometry.bottom + 35.0,
                                     geometry.right - 45.0, geometry.top - 55.0};
        pdf::PageRect displayRect;
        pdf::PageRect roundTripRect;
        if (!pdf::userToDisplay(geometry, userRect, displayRect) ||
            !pdf::displayToUser(geometry, displayRect, roundTripRect) ||
            !closeTo(roundTripRect.left, userRect.left) ||
            !closeTo(roundTripRect.bottom, userRect.bottom) ||
            !closeTo(roundTripRect.right, userRect.right) ||
            !closeTo(roundTripRect.top, userRect.top)) {
            reportFailure("rectangle converter round trip failed for rotation " + std::to_string(rotation), failures);
        }
        for (int viewRotation = 0; viewRotation < 4; ++viewRotation) {
            pdf::PageRect rotatedDisplay, expectedDisplay;
            auto combined = geometry;
            combined.rotation = (rotation + viewRotation) % 4;
            if (!pdf::rotateDisplayRectForView(geometry, displayRect, viewRotation * 90,
                                               rotatedDisplay) ||
                !pdf::userToDisplay(combined, userRect, expectedDisplay) ||
                !closeTo(rotatedDisplay.left, expectedDisplay.left) ||
                !closeTo(rotatedDisplay.top, expectedDisplay.top) ||
                !closeTo(rotatedDisplay.right, expectedDisplay.right) ||
                !closeTo(rotatedDisplay.bottom, expectedDisplay.bottom)) {
                reportFailure("view-rotated rectangle disagreed with the composed geometry for intrinsic/view rotation " +
                              std::to_string(rotation) + "/" + std::to_string(viewRotation), failures);
            }
        }

        const pdf::PageQuad userQuad{{
            {geometry.left + 10.0, geometry.bottom + 20.0},
            {geometry.right - 30.0, geometry.bottom + 40.0},
            {geometry.left + 50.0, geometry.top - 60.0},
            {geometry.right - 70.0, geometry.top - 80.0},
        }};
        pdf::PageQuad displayQuad{};
        pdf::PageQuad roundTripQuad{};
        if (!pdf::userToDisplay(geometry, userQuad, displayQuad) ||
            !pdf::displayToUser(geometry, displayQuad, roundTripQuad)) {
            reportFailure("quad conversion failed for rotation " + std::to_string(rotation), failures);
        } else {
            for (size_t i = 0; i < userQuad.size(); ++i) {
                if (!closeTo(roundTripQuad[i].x, userQuad[i].x) ||
                    !closeTo(roundTripQuad[i].y, userQuad[i].y)) {
                    reportFailure("quad converter round trip failed for rotation " + std::to_string(rotation), failures);
                    break;
                }
            }
        }
    }

    auto invalid = testGeometry(0);
    invalid.left = std::numeric_limits<double>::quiet_NaN();
    pdf::PagePoint output;
    if (pdf::userToDisplay(invalid, {1.0, 1.0}, output)) {
        reportFailure("converter accepted a non-finite page box", failures);
    }
    const auto fallback = pdf::placeholderPageGeometry(2.0e6, 2.0e6);
    if (!fallback.isValid() || !fallback.isPlaceholder ||
        fallback.widthPoints() != 612.0 || fallback.heightPoints() != 792.0) {
        reportFailure("unreasonable page dimensions did not produce the bounded placeholder geometry", failures);
    }
    if (failures == 0) {
        std::cout << "[ok] point, rectangle, and quad converter matrix\n";
    }
    return failures == 0;
}

bool testPdfiumOracle(const QString& directory) {
    int failures = 0;
    FPDF_InitLibrary();
    struct Fixture {
        bool nonzeroMedia;
        bool cropped;
        int rotation;
    };
    const Fixture fixtures[] = {
        {false, true, 0}, {true, false, 0}, {false, true, 90}, {false, true, 270}
    };

    for (const auto& fixture : fixtures) {
        const QString path = directory + QStringLiteral("/oracle-%1-%2.pdf")
            .arg(fixture.nonzeroMedia ? 1 : 0).arg(fixture.rotation);
        if (!writeOriginFixture(path, fixture.nonzeroMedia, fixture.cropped, fixture.rotation)) {
            reportFailure("could not write PDFium oracle fixture", failures);
            continue;
        }
        FPDF_DOCUMENT document = FPDF_LoadDocument(path.toLocal8Bit().constData(), nullptr);
        if (!document) {
            reportFailure("PDFium could not open oracle fixture", failures);
            continue;
        }
        FPDF_PAGE page = FPDF_LoadPage(document, 0);
        if (!page) {
            reportFailure("PDFium could not load oracle page", failures);
            FPDF_CloseDocument(document);
            continue;
        }

        FS_RECTF visible{};
        float mediaLeft = 0.0f, mediaBottom = 0.0f, mediaRight = 0.0f, mediaTop = 0.0f;
        pdf::PageGeometry geometry;
        const bool gotGeometry = FPDF_GetPageBoundingBox(page, &visible) &&
            FPDFPage_GetMediaBox(page, &mediaLeft, &mediaBottom, &mediaRight, &mediaTop);
        if (gotGeometry) {
            geometry.left = visible.left;
            geometry.bottom = visible.bottom;
            geometry.right = visible.right;
            geometry.top = visible.top;
            geometry.mediaLeft = mediaLeft;
            geometry.mediaBottom = mediaBottom;
            geometry.mediaRight = mediaRight;
            geometry.mediaTop = mediaTop;
            geometry.rotation = FPDFPage_GetRotation(page);
        }
        if (!gotGeometry || !geometry.isValid()) {
            reportFailure("PDFium returned invalid page geometry", failures);
            FPDF_ClosePage(page);
            FPDF_CloseDocument(document);
            continue;
        }

        constexpr int kPixelsPerPoint = 64;
        const pdf::PagePoint user{
            geometry.left + geometry.widthPoints() * 0.31,
            geometry.bottom + geometry.heightPoints() * 0.67
        };
        pdf::PagePoint baseDisplay;
        if (!pdf::userToDisplay(geometry, user, baseDisplay)) {
            reportFailure("converter rejected PDFium geometry", failures);
            FPDF_ClosePage(page);
            FPDF_CloseDocument(document);
            continue;
        }
        for (int viewRotation = 0; viewRotation < 4; ++viewRotation) {
            const pdf::PagePoint expected = rotateForView(
                baseDisplay, geometry.displayWidthPoints(), geometry.displayHeightPoints(), viewRotation);
            const int baseW = static_cast<int>(std::lround(geometry.displayWidthPoints() * kPixelsPerPoint));
            const int baseH = static_cast<int>(std::lround(geometry.displayHeightPoints() * kPixelsPerPoint));
            const int deviceW = (viewRotation == 1 || viewRotation == 3) ? baseH : baseW;
            const int deviceH = (viewRotation == 1 || viewRotation == 3) ? baseW : baseH;
            int deviceX = 0, deviceY = 0;
            if (!FPDF_PageToDevice(page, 0, 0, deviceW, deviceH, viewRotation,
                                   user.x, user.y, &deviceX, &deviceY)) {
                reportFailure("FPDF_PageToDevice rejected fixture point", failures);
                continue;
            }
            if (std::abs(deviceX - expected.x * kPixelsPerPoint) > 1.1 ||
                std::abs(deviceY - expected.y * kPixelsPerPoint) > 1.1) {
                reportFailure("converter disagrees with FPDF_PageToDevice for rotation " +
                              std::to_string(fixture.rotation) + "/" + std::to_string(viewRotation), failures);
                continue;
            }
            double roundTripX = 0.0, roundTripY = 0.0;
            if (!FPDF_DeviceToPage(page, 0, 0, deviceW, deviceH, viewRotation,
                                   deviceX, deviceY, &roundTripX, &roundTripY) ||
                std::abs(roundTripX - user.x) > 0.04 || std::abs(roundTripY - user.y) > 0.04) {
                reportFailure("FPDF_DeviceToPage round trip disagreed for rotation " +
                              std::to_string(fixture.rotation) + "/" + std::to_string(viewRotation), failures);
            }
        }
        FPDF_ClosePage(page);
        FPDF_CloseDocument(document);
    }
    FPDF_DestroyLibrary();
    if (failures == 0) {
        std::cout << "[ok] PDFium page/device mapping oracle (4 fixtures x 4 rotations)\n";
    }
    return failures == 0;
}

} // namespace

bool runPageGeometryConverterTests(const QString& directory) {
    const bool converters = testConverters();
    const bool oracle = testPdfiumOracle(directory);
    return converters && oracle;
}

int main(int argc, char** argv) {
    const testsupport::IsolatedUserSettings isolatedSettings;
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication app(argc, argv);
    QTemporaryDir directory;
    if (!directory.isValid()) {
        std::cerr << "[FAIL] no temporary directory for page geometry tests\n";
        return 1;
    }
    if (argc == 2 && std::string(argv[1]) == "--converters-only") {
        return runPageGeometryConverterTests(directory.path()) ? 0 : 1;
    }
    return runPageGeometryConverterTests(directory.path()) &&
           runPageOriginFixtures(directory.path()) ? 0 : 1;
}

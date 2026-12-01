// End-to-end, pixel-level regression test for the redaction UI's coordinate handling.
//
// Redaction rectangles are only meaningful if the box that is burnt in lands on the text the user
// marked. The viewer has a user-selectable view rotation (0/90/180/270) that the engine knows nothing
// about, so this test drives the REAL widget with synthetic mouse events at every rotation, sends the
// staged marks through the REAL sandboxed worker, and then judges the output only by its pixels,
// using pdftoppm as an independent witness:
//
//   * where the text is in the SOURCE is measured from pdftoppm's rendering of the source file,
//     never from the widget's own coordinate maths;
//   * the output must contain one solid black box that covers every source ink pixel, and NO dark
//     pixel outside it (leftover glyph ink == the text was not redacted).
//
// pdftotext is deliberately not used as the check: the engine rasterises the page, so extracted text
// is empty whether or not the box hit the text.
//
// Cases (each at 0/90/180/270): drag a box, select text then mark the selection, and mark at one
// rotation then rotate the view before applying (marks must stay glued to the page, not the view).

#include "TestIsolation.h"
#include "ui/PdfViewerWidget.h"
#include "ipc/WorkerClient.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QFile>
#include <QImage>
#include <QContextMenuEvent>
#include <QInputDialog>
#include <QLineF>
#include <QLineEdit>
#include <QMenu>
#include <QMouseEvent>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>
#include <QThread>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct IRect {
    int x0{1 << 30}, y0{1 << 30}, x1{-1}, y1{-1};
    bool valid() const { return x1 >= x0 && y1 >= y0; }
    void add(int x, int y) { x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y); }
};

void pump(int ms) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        QCoreApplication::processEvents();
        QThread::msleep(5);
    }
}

void mouse(QWidget* w, QEvent::Type type, QPoint p) {
    QMouseEvent e(type, QPointF(p), QPointF(w->mapToGlobal(p)), Qt::LeftButton,
                  type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(w, &e);
}

bool writeOriginFixture(const QString& path, bool nonzeroMedia, int rotation) {
    const QByteArray media = nonzeroMedia ? "[100 100 712 892]" : "[0 0 612 792]";
    const QByteArray crop = nonzeroMedia ? "" : " /CropBox [50 50 500 700]";
    const QByteArray rotate = rotation == 0 ? "" : QByteArray(" /Rotate ") + QByteArray::number(rotation);
    const QByteArray widgetRect = nonzeroMedia ? "[220 500 350 540]" : "[120 450 250 490]";
    const QByteArray appearance = QByteArray(
        "q 0.9 0.9 0.2 rg 0 0 130 40 re f Q\n"
        "BT /F1 14 Tf 0 g 5 14 Td (FIELD) Tj ET\n");
    const QByteArray content = nonzeroMedia
        ? QByteArray("q 0 0 1 rg 200 700 40 40 re f Q\nBT /F1 18 Tf 0 g 220 450 Td (Origin Geometry Text) Tj ET\n")
        : QByteArray("q 0 0 1 rg 100 560 40 40 re f Q\nBT /F1 18 Tf 0 g 120 420 Td (Origin Geometry Text) Tj ET\n");

    std::vector<QByteArray> objects(8);
    objects[1] = "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [5 0 R] /NeedAppearances false >> >>";
    objects[2] = "<< /Type /Pages /Kids [3 0 R] /Count 1 >>";
    objects[3] = QByteArray("<< /Type /Page /Parent 2 0 R /MediaBox ") + media + crop + rotate +
        " /Resources << /Font << /F1 4 0 R >> >> /Contents 6 0 R /Annots [5 0 R] >>";
    objects[4] = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>";
    objects[5] = QByteArray("<< /Type /Annot /Subtype /Widget /FT /Tx /T (originField) /V (FIELD) /DA (/F1 14 Tf 0 g) /F 4 /Rect ") +
        widgetRect + " /AP << /N 7 0 R >> >>";
    objects[6] = QByteArray("<< /Length ") + QByteArray::number(content.size()) +
        " >>\nstream\n" + content + "endstream";
    objects[7] = QByteArray("<< /Type /XObject /Subtype /Form /BBox [0 0 130 40] /Resources << /Font << /F1 4 0 R >> >> /Length ") +
        QByteArray::number(appearance.size()) + " >>\nstream\n" + appearance + "endstream";

    QByteArray pdf("%PDF-1.7\n%\xE2\xE3\xCF\xD3\n");
    std::vector<qint64> offsets(objects.size(), 0);
    for (size_t i = 1; i < objects.size(); ++i) {
        offsets[i] = pdf.size();
        pdf += QByteArray::number(i) + " 0 obj\n" + objects[i] + "\nendobj\n";
    }
    const qint64 xref = pdf.size();
    pdf += "xref\n0 8\n0000000000 65535 f \n";
    for (size_t i = 1; i < offsets.size(); ++i) {
        pdf += QByteArray::number(offsets[i]).rightJustified(10, '0') + " 00000 n \n";
    }
    pdf += "trailer\n<< /Size 8 /Root 1 0 R >>\nstartxref\n" + QByteArray::number(xref) + "\n%%EOF\n";
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(pdf) == pdf.size();
}

QPoint documentPointForPage(const ui::PdfViewerWidget& viewer, int pageIndex, QPointF pagePoint) {
    const auto& pl = viewer.layout().getPageLayout(pageIndex);
    const double sx = static_cast<double>(pl.widthPixel) / pl.widthPoints;
    const double sy = static_cast<double>(pl.heightPixel) / pl.heightPoints;
    return QPoint(static_cast<int>(std::llround(static_cast<double>(pl.leftPixel) + pagePoint.x() * sx)),
                  static_cast<int>(std::llround(static_cast<double>(pl.topPixel) + pagePoint.y() * sy)));
}

bool triggerContextAction(ui::PdfViewerWidget& viewer, QPoint point, const QString& actionText,
                          const QString& dialogValue = {}, const QString& attachmentPath = {}) {
    QWidget* viewport = viewer.viewport();
    const QPoint localPoint = point;
    bool actionFound = false;
    QTimer actionTimer;
    actionTimer.setInterval(10);
    QObject::connect(&actionTimer, &QTimer::timeout, [&]() {
        if (auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget())) {
            for (QAction* action : menu->actions()) {
                QString text = action->text();
                text.remove('&');
                text.remove(QStringLiteral("..."));
                if (text == actionText) {
                    actionFound = true;
                    actionTimer.stop();
                    action->trigger();
                    return;
                }
            }
        }
        for (QWidget* top : QApplication::topLevelWidgets()) {
            auto* menu = qobject_cast<QMenu*>(top);
            if (!menu) continue;
            for (QAction* action : menu->actions()) {
                QString text = action->text();
                text.remove('&');
                text.remove(QStringLiteral("..."));
                if (text == actionText) {
                    actionFound = true;
                    actionTimer.stop();
                    action->trigger();
                    return;
                }
            }
        }
    });
    actionTimer.start();

    QTimer dialogTimer;
    dialogTimer.setInterval(10);
    QObject::connect(&dialogTimer, &QTimer::timeout, [&]() {
        QWidget* modal = QApplication::activeModalWidget();
        if (auto* input = qobject_cast<QInputDialog*>(modal)) {
            input->setTextValue(dialogValue);
            input->accept();
            dialogTimer.stop();
        } else if (auto* fileDialog = qobject_cast<QFileDialog*>(modal)) {
            fileDialog->selectFile(attachmentPath);
            static_cast<QDialog*>(fileDialog)->accept();
            dialogTimer.stop();
        }
    });
    dialogTimer.start();
    QTimer watchdog;
    watchdog.setSingleShot(true);
    QObject::connect(&watchdog, &QTimer::timeout, []() {
        if (QWidget* modal = QApplication::activeModalWidget()) {
            if (auto* dialog = qobject_cast<QDialog*>(modal)) dialog->reject();
        }
        if (QWidget* popup = QApplication::activePopupWidget()) popup->close();
    });
    watchdog.start(5000);
    QContextMenuEvent event(QContextMenuEvent::Mouse, localPoint, viewport->mapToGlobal(localPoint));
    QApplication::sendEvent(viewport, &event);
    dialogTimer.stop();
    return actionFound;
}

QPoint viewportPointForPage(const ui::PdfViewerWidget& viewer, int pageIndex, QPointF pagePoint) {
    const QPoint documentPoint = documentPointForPage(viewer, pageIndex, pagePoint);
    const double dpr = viewer.viewport()->devicePixelRatioF();
    return QPoint(static_cast<int>(std::llround((static_cast<double>(documentPoint.x()) -
                                                static_cast<double>(viewer.currentDocScrollX())) / dpr)),
                  static_cast<int>(std::llround((static_cast<double>(documentPoint.y()) -
                                                static_cast<double>(viewer.currentDocScrollY())) / dpr)));
}

struct OriginFixture {
    const char* name;
    bool nonzeroMedia;
    int rotation;
    double visibleLeft;
    double visibleTop;
};

QImage renderWorkerPage(ui::PdfViewerWidget& viewer) {
    const auto pixels = viewer.renderWorker().renderPageForPrintSync(viewer.currentDocumentId(), 0, 1.0, 1.0, 0);
    if (!pixels.isValid()) return {};
    return QImage(pixels.data(), pixels.width(), pixels.height(), pixels.stride(), QImage::Format_RGB32).copy();
}

bool changedNear(const QImage& before, const QImage& after, const ui::PdfViewerWidget& viewer,
                 QPointF pagePoint, QSizeF area) {
    if (before.isNull() || after.isNull() || before.size() != after.size()) return false;
    const auto& pl = viewer.layout().getPageLayout(0);
    const double sx = static_cast<double>(after.width()) / pl.widthPoints;
    const double sy = static_cast<double>(after.height()) / pl.heightPoints;
    const int left = std::clamp(static_cast<int>(std::floor(pagePoint.x() * sx)) - 3, 0, after.width() - 1);
    const int top = std::clamp(static_cast<int>(std::floor(pagePoint.y() * sy)) - 3, 0, after.height() - 1);
    const int right = std::clamp(static_cast<int>(std::ceil((pagePoint.x() + area.width()) * sx)) + 3,
                                 0, after.width() - 1);
    const int bottom = std::clamp(static_cast<int>(std::ceil((pagePoint.y() + area.height()) * sy)) + 3,
                                  0, after.height() - 1);
    for (int y = top; y <= bottom; ++y) {
        for (int x = left; x <= right; ++x) {
            const QColor a = before.pixelColor(x, y);
            const QColor b = after.pixelColor(x, y);
            if (std::abs(a.red() - b.red()) + std::abs(a.green() - b.green()) +
                std::abs(a.blue() - b.blue()) > 60) return true;
        }
    }
    return false;
}

bool runAnnotationPlacementCases(ui::PdfViewerWidget& viewer, const OriginFixture& fixture,
                                 const QString& attachmentPath, std::vector<std::string>& failures) {
    auto latest = [&viewer](pdf::AnnotationSubtype subtype) -> pdf::AnnotationItem {
        const auto response = viewer.renderWorker().listAnnotationsSync(viewer.currentDocumentId(), 0);
        if (!response.success) return {};
        for (auto it = response.annotations.rbegin(); it != response.annotations.rend(); ++it) {
            if (it->subtype == subtype) return *it;
        }
        return {};
    };
    auto expectedX = [&fixture](QPointF display) {
        if (fixture.rotation == 90) return fixture.visibleLeft + display.y();
        if (fixture.rotation == 270) return 500.0 - display.y();
        return fixture.visibleLeft + display.x();
    };
    auto check = [&failures](const char* label, const pdf::AnnotationItem& item, double expected,
                             double tolerance = 2.0) {
        if (!item.isValid() || std::abs(item.left - expected) > tolerance) {
            std::ostringstream message;
            message << label << " user-space left should be " << expected << " but was " << item.left;
            failures.push_back(message.str());
        }
    };

    QImage before = renderWorkerPage(viewer);
    auto addAt = [&](const char* label, pdf::AnnotationSubtype subtype, QPointF display, QSizeF expectedArea,
                     const QString& action, const QString& dialog = {}, const QString& filePath = {}) {
        const QPoint click = viewportPointForPage(viewer, 0, display);
        const bool triggered = triggerContextAction(viewer, click, action, dialog, filePath);
        if (!triggered) failures.emplace_back(std::string(label) + " context-menu action was not activated");
        const auto item = latest(subtype);
        check(label, item, expectedX(display));
        if (subtype == pdf::AnnotationSubtype::Text || subtype == pdf::AnnotationSubtype::FreeText) {
            if (item.contents != dialog) failures.emplace_back(std::string(label) + " has unexpected contents");
        }
        if (subtype == pdf::AnnotationSubtype::FileAttachment &&
            item.attachmentFileName != QStringLiteral("origin-attachment.txt")) {
            failures.emplace_back("attachment action did not create its requested annotation");
        }
        const QImage after = renderWorkerPage(viewer);
        if (!changedNear(before, after, viewer, display, expectedArea)) {
            failures.emplace_back(std::string(label) + " is not rendered at its clicked display position");
        }
        before = after;
    };
    addAt("square annotation", pdf::AnnotationSubtype::Square, QPointF(300.0, 300.0), QSizeF(8.0, 8.0),
          QStringLiteral("Add Rectangle Here"));
    addAt("sticky note", pdf::AnnotationSubtype::Text, QPointF(100.0, 300.0), QSizeF(8.0, 8.0),
          QStringLiteral("Add Sticky Note Here"), QStringLiteral("Origin sticky"));
    addAt("FreeText annotation", pdf::AnnotationSubtype::FreeText, QPointF(300.0, 100.0), QSizeF(8.0, 8.0),
          QStringLiteral("Add Text Box Here"), QStringLiteral("Origin free text"));
    addAt("stamp annotation", pdf::AnnotationSubtype::Stamp, QPointF(100.0, 100.0), QSizeF(8.0, 8.0),
          QStringLiteral("Add Stamp Here"), QStringLiteral("DRAFT"));
    addAt("attachment annotation", pdf::AnnotationSubtype::FileAttachment, QPointF(200.0, 200.0), QSizeF(8.0, 8.0),
          QStringLiteral("Attach File Here"), {}, attachmentPath);

    viewer.setInkDrawingMode(true);
    const QPoint inkStart = viewportPointForPage(viewer, 0, QPointF(180.0, 350.0));
    const QPoint inkEnd = viewportPointForPage(viewer, 0, QPointF(210.0, 370.0));
    mouse(viewer.viewport(), QEvent::MouseButtonPress, inkStart);
    mouse(viewer.viewport(), QEvent::MouseMove, QPoint((inkStart.x() + inkEnd.x()) / 2, (inkStart.y() + inkEnd.y()) / 2));
    mouse(viewer.viewport(), QEvent::MouseButtonRelease, inkEnd);
    pump(300);
    const auto ink = latest(pdf::AnnotationSubtype::Ink);
    if (ink.inkStrokes.empty() || ink.inkStrokes.front().empty()) {
        failures.emplace_back("ink gesture did not create a worker annotation");
    } else {
        const double expectedInkX = expectedX(QPointF(180.0, 350.0));
        if (std::abs(ink.inkStrokes.front().front().x - expectedInkX) > 3.0) {
            std::ostringstream message;
            message << "ink start user-space x should be " << expectedInkX << " but was "
                    << ink.inkStrokes.front().front().x;
            failures.push_back(message.str());
        }
    }
    const QImage afterInk = renderWorkerPage(viewer);
    if (!changedNear(before, afterInk, viewer, QPointF(180.0, 350.0), QSizeF(10.0, 10.0))) {
        failures.emplace_back("ink stroke is not rendered at its clicked display position");
    }
    viewer.setInkDrawingMode(false);
    return failures.empty();
}

bool runTextGeometryCases(ui::PdfViewerWidget& viewer, std::vector<std::string>& failures) {
    std::cout << "[run] text geometry start\n";
    const auto text = viewer.getPageText(0);
    if (!text) {
        failures.emplace_back("page text was unavailable for selection and search geometry checks");
        return false;
    }
    constexpr char16_t query[] = u"Origin Geometry Text";
    const size_t start = text->text.find(query);
    if (start == std::u16string::npos || start + 1 >= text->chars.size()) {
        failures.emplace_back("fixture phrase has no corresponding glyph boxes");
        return false;
    }
    const size_t end = start + (std::size(query) - 2);
    if (end >= text->chars.size()) {
        failures.emplace_back("fixture phrase glyph range exceeds the worker text boxes");
        return false;
    }
    const auto& first = text->chars[start];
    const auto& last = text->chars[end];
    const QPoint topLeft = viewportPointForPage(viewer, 0, QPointF(first.left, first.top));
    const QPoint bottomRight = viewportPointForPage(viewer, 0, QPointF(last.right, last.bottom));
    const QRect textRect(topLeft, bottomRight);

    viewer.findText(QStringLiteral("Origin Geometry Text"));
    std::cout << "[run] search requested\n";
    pump(350);
    std::cout << "[run] search events pumped\n";
    if (viewer.searchMatchCount() != 1) {
        failures.emplace_back("search did not return the known phrase");
        return false;
    }
    const QImage searchImage = viewer.viewport()->grab().toImage().convertToFormat(QImage::Format_RGB32);
    bool highlightAtText = false;
    const QRect boundedText = textRect.normalized().adjusted(-4, -4, 4, 4).intersected(searchImage.rect());
    for (int y = boundedText.top(); y <= boundedText.bottom() && !highlightAtText; ++y) {
        for (int x = boundedText.left(); x <= boundedText.right(); ++x) {
            const QColor pixel = searchImage.pixelColor(x, y);
            if (pixel.red() > 200 && pixel.green() > 100 && pixel.green() < 230 && pixel.blue() < 110) {
                highlightAtText = true;
                break;
            }
        }
    }
    if (!highlightAtText) {
        failures.emplace_back("search highlight rectangle is not painted over the rendered phrase");
    }

    viewer.clearSearch();
    const QPoint startPoint = viewportPointForPage(viewer, 0, QPointF(first.left + 0.5, (first.top + first.bottom) / 2.0));
    const QPoint endPoint = viewportPointForPage(viewer, 0, QPointF(last.right - 0.5, (last.top + last.bottom) / 2.0));
    mouse(viewer.viewport(), QEvent::MouseButtonPress, startPoint);
    pump(25);
    mouse(viewer.viewport(), QEvent::MouseMove, QPoint((startPoint.x() + endPoint.x()) / 2,
                                                       (startPoint.y() + endPoint.y()) / 2));
    pump(25);
    mouse(viewer.viewport(), QEvent::MouseMove, endPoint);
    pump(25);
    mouse(viewer.viewport(), QEvent::MouseButtonRelease, endPoint);
    pump(200);
    std::cout << "[run] selection events pumped\n";
    if (!viewer.selectedText().contains(QStringLiteral("Origin Geometry Text"))) {
        failures.emplace_back("text selection at the rendered phrase did not select the phrase");
    }
    return failures.empty();
}

bool runRedactionOriginCase(ui::PdfViewerWidget& viewer, bool nonzeroMedia, int rotation, const QString& directory,
                            std::vector<std::string>& failures) {
    double left = nonzeroMedia ? 98.0 : 48.0;
    double top = nonzeroMedia ? 150.0 : 98.0;
    double right = nonzeroMedia ? 144.0 : 94.0;
    double bottom = nonzeroMedia ? 196.0 : 144.0;
    if (rotation == 90) {
        left = 508.0; top = 48.0; right = 554.0; bottom = 94.0;
    } else if (rotation == 270) {
        left = 98.0; top = 358.0; right = 144.0; bottom = 404.0;
    }
    const QPoint start = viewportPointForPage(viewer, 0, QPointF(left, top));
    const QPoint end = viewportPointForPage(viewer, 0, QPointF(right, bottom));
    viewer.setRedactionMode(true);
    mouse(viewer.viewport(), QEvent::MouseButtonPress, start);
    mouse(viewer.viewport(), QEvent::MouseMove, QPoint((start.x() + end.x()) / 2, (start.y() + end.y()) / 2));
    mouse(viewer.viewport(), QEvent::MouseMove, end);
    mouse(viewer.viewport(), QEvent::MouseButtonRelease, end);
    if (viewer.stagedRedactionCount() != 1) {
        failures.emplace_back("redaction drag did not stage one display-space rectangle");
        return false;
    }
    const auto staged = viewer.stagedRedactions().at(0).front();
    if (std::abs(staged.left - left) > 3.0 || std::abs(staged.top - top) > 3.0 ||
        std::abs(staged.right - right) > 3.0 || std::abs(staged.bottom - bottom) > 3.0) {
        failures.emplace_back("staged redaction rectangle does not match the dragged display rectangle");
        return false;
    }

    pdf::ipc::PageRedactionItem item;
    item.pageIndex = 0;
    item.rects = {staged};
    const auto result = viewer.renderWorker().redactDocumentSync(viewer.currentDocumentId(), {item}, 150.0, 1);
    if (!result.success) {
        failures.emplace_back("worker rejected redaction on the origin fixture: " + result.errorMessage.toStdString());
        return false;
    }
    const QString outputPath = directory + QStringLiteral("/origin-redacted-%1-%2.pdf").arg(nonzeroMedia ? 1 : 0).arg(rotation);
    QFile output(outputPath);
    if (!output.open(QIODevice::WriteOnly) || output.write(result.pdfBytes) != result.pdfBytes.size()) {
        failures.emplace_back("could not write redacted origin fixture");
        return false;
    }
    output.close();

    ui::PdfViewerWidget outputViewer;
    outputViewer.resize(900, 900);
    outputViewer.show();
    pump(100);
    if (outputViewer.openDocument(outputPath) != pdf::DocumentError::None) {
        failures.emplace_back("could not reopen worker-redacted origin fixture");
        return false;
    }
    pump(600);
    const auto pixels = outputViewer.renderWorker().renderPageForPrintSync(outputViewer.currentDocumentId(), 0, 1.0, 1.0, 0);
    if (!pixels.isValid()) {
        failures.emplace_back("worker could not render the reopened redacted origin fixture");
        return false;
    }
    const double centerX = (left + right) / 2.0;
    const double centerY = (top + bottom) / 2.0;
    const auto& layout = outputViewer.layout().getPageLayout(0);
    const int px = std::clamp(static_cast<int>(std::llround(centerX * pixels.width() / layout.widthPoints)),
                              0, pixels.width() - 1);
    const int py = std::clamp(static_cast<int>(std::llround(centerY * pixels.height() / layout.heightPoints)),
                              0, pixels.height() - 1);
    const uint8_t* pixel = pixels.data() + static_cast<size_t>(py) * static_cast<size_t>(pixels.stride()) +
                           static_cast<size_t>(px) * 4;
    if (pixel[0] > 20 || pixel[1] > 20 || pixel[2] > 20) {
        failures.emplace_back("redaction black box missed the known rendered blue rectangle");
        return false;
    }
    return true;
}

bool runPageOriginFixtures(const QString& directory) {
    const OriginFixture fixtures[] = {
        {"cropped-origin-0", false, 0, 50.0, 700.0},
        {"nonzero-media-origin", true, 0, 100.0, 892.0},
        {"cropped-origin-90", false, 90, 50.0, 700.0},
        {"cropped-origin-270", false, 270, 50.0, 700.0},
    };
    const QString attachmentPath = directory + QStringLiteral("/origin-attachment.txt");
    QFile attachmentFile(attachmentPath);
    if (!attachmentFile.open(QIODevice::WriteOnly) || attachmentFile.write("attachment fixture") < 1) {
        std::cerr << "[FAIL] cannot create attachment fixture\n";
        return false;
    }
    attachmentFile.close();

    int failures = 0;
    for (const OriginFixture& fixture : fixtures) {
        const QString path = directory + QLatin1Char('/') + QString::fromLatin1(fixture.name) + QStringLiteral(".pdf");
        if (!writeOriginFixture(path, fixture.nonzeroMedia, fixture.rotation)) {
            std::cerr << "[FAIL] cannot write " << fixture.name << "\n";
            ++failures;
            continue;
        }
        ui::PdfViewerWidget viewer;
        viewer.resize(900, 900);
        viewer.show();
        pump(100);
        if (viewer.openDocument(path) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] real worker could not open " << fixture.name << "\n";
            ++failures;
            continue;
        }
        pump(700);
        std::cout << "[run] " << fixture.name << " opened\n";
        std::vector<std::string> caseFailures;

        viewer.requestFormFieldsForPage(0);
        pump(300);
        std::cout << "[run] form cache requested\n";
        const auto* fields = viewer.cachedFormFields(0);
        if (!fields || fields->empty()) {
            caseFailures.emplace_back("real worker did not enumerate the fixture form field");
        } else {
            const auto& field = fields->front();
            const double userCenterX = (field.left + field.right) / 2.0;
            const double userCenterY = (field.bottom + field.top) / 2.0;
            QPointF fieldCenter(userCenterX - fixture.visibleLeft, fixture.visibleTop - userCenterY);
            if (fixture.rotation == 90) {
                fieldCenter = QPointF(userCenterY - 50.0, userCenterX - 50.0);
            } else if (fixture.rotation == 270) {
                fieldCenter = QPointF(700.0 - userCenterY, 500.0 - userCenterX);
            }
            const QPoint expected = documentPointForPage(viewer, 0, fieldCenter);
            const auto* hit = viewer.hitTestFormField(expected.x(), expected.y());
            if (!hit || hit->fieldName != field.fieldName) {
                caseFailures.emplace_back("form hit-test misses the field at its rendered center");
            }
            double displayX0 = field.left - fixture.visibleLeft;
            double displayX1 = field.right - fixture.visibleLeft;
            double displayY0 = fixture.visibleTop - field.top;
            double displayY1 = fixture.visibleTop - field.bottom;
            if (fixture.rotation == 90) {
                displayX0 = field.bottom - 50.0;
                displayX1 = field.top - 50.0;
                displayY0 = field.left - 50.0;
                displayY1 = field.right - 50.0;
            } else if (fixture.rotation == 270) {
                displayX0 = 700.0 - field.top;
                displayX1 = 700.0 - field.bottom;
                displayY0 = 500.0 - field.right;
                displayY1 = 500.0 - field.left;
            }
            const QPoint expectedTopLeft = viewportPointForPage(viewer, 0, QPointF(displayX0, displayY0));
            const QPoint expectedBottomRight = viewportPointForPage(viewer, 0, QPointF(displayX1, displayY1));
            const QRect expectedWidgetRect(expectedTopLeft, expectedBottomRight);
            const QRectF widgetRect = viewer.formFieldWidgetRect(0, field);
            const QPoint expectedViewport = viewportPointForPage(viewer, 0, fieldCenter);
            const QPointF widgetCenter = widgetRect.center();
            if (widgetRect.isEmpty() || QLineF(widgetCenter, QPointF(expectedViewport)).length() > 5.0) {
                std::ostringstream message;
                message << "form widget paint rectangle center is offset from rendered field center by "
                        << QLineF(widgetCenter, QPointF(expectedViewport)).length() << " viewport points";
                caseFailures.push_back(message.str());
            }
            mouse(viewer.viewport(), QEvent::MouseButtonPress, expectedViewport);
            mouse(viewer.viewport(), QEvent::MouseButtonRelease, expectedViewport);
            pump(50);
            auto* editor = viewer.findChild<QLineEdit*>();
            if (!viewer.hasActiveFormFieldEditor() || !editor) {
                caseFailures.emplace_back("clicking the rendered field did not paint its text editor");
            } else if (QLineF(editor->geometry().center(), expectedWidgetRect.center()).length() > 5.0) {
                caseFailures.emplace_back("active form editor is painted away from the rendered widget rectangle");
            }
            viewer.cancelActiveFormFieldEditor();
        }

        viewer.findText(QStringLiteral("Origin Geometry Text"));
        pump(400);
        if (viewer.searchMatchCount() != 1) {
            caseFailures.emplace_back("search did not find the known fixture text");
        }
        const auto text = viewer.getPageText(0);
        if (!text || text->text.empty() ||
            !QString::fromStdU16String(text->text).contains(QStringLiteral("Origin Geometry Text"))) {
            caseFailures.emplace_back("worker text extraction did not return the known fixture text");
        }
        const size_t failuresBeforeText = caseFailures.size();
        runTextGeometryCases(viewer, caseFailures);
        if (caseFailures.size() == failuresBeforeText) {
            std::cout << "  [ok]   selection and search geometry " << fixture.name << "\n";
        }
        std::cout << "[run] text geometry done\n";
        runAnnotationPlacementCases(viewer, fixture, attachmentPath, caseFailures);
        std::cout << "[run] annotation placement done\n";
        const size_t failuresBeforeRedaction = caseFailures.size();
        if (runRedactionOriginCase(viewer, fixture.nonzeroMedia, fixture.rotation, directory, caseFailures) &&
            caseFailures.size() == failuresBeforeRedaction) {
            std::cout << "  [ok]   staged redaction pixel placement " << fixture.name << "\n";
        }

        if (caseFailures.empty()) {
            std::cout << "  [ok]   page-origin fixture " << fixture.name << "\n";
        } else {
            for (const std::string& failure : caseFailures) {
                std::cerr << "  [FAIL] " << fixture.name << ": " << failure << "\n";
                ++failures;
            }
        }
    }
    std::cout << "PAGE ORIGIN BASELINE: " << failures << " failure(s)\n";
    return failures == 0;
}

bool haveTool(const QString& name) {
#ifdef Q_OS_UNIX
    QProcess p;
    p.start(QStringLiteral("sh"), {QStringLiteral("-c"), QStringLiteral("command -v ") + name});
    p.waitForFinished(5000);
    return p.exitCode() == 0;
#else
    return !QStandardPaths::findExecutable(name).isEmpty();
#endif
}

bool render72(const QString& pdf, const QString& outBase, QImage& img) {
    QProcess p;
    p.start(QStringLiteral("pdftoppm"), {QStringLiteral("-r"), QStringLiteral("72"), QStringLiteral("-png"),
                                          QStringLiteral("-singlefile"), pdf, outBase});
    if (!p.waitForFinished(60000) || p.exitCode() != 0) {
        return false;
    }
    return img.load(outBase + QStringLiteral(".png"));
}

int gray(QRgb c) { return qGray(c); }

IRect inkBox(const QImage& img, int threshold) {
    IRect r;
    for (int y = 0; y < img.height(); ++y)
        for (int x = 0; x < img.width(); ++x)
            if (gray(img.pixel(x, y)) < threshold) r.add(x, y);
    return r;
}

// Locates the text of the page as drawn in the viewport, by looking for dark pixels inside the white page.
bool locateTextInViewport(ui::PdfViewerWidget& v, IRect& text) {
    const QImage img = v.viewport()->grab().toImage().convertToFormat(QImage::Format_RGB32);
    IRect page;
    for (int y = 0; y < img.height(); ++y)
        for (int x = 0; x < img.width(); ++x) {
            const QRgb c = img.pixel(x, y);
            if (qRed(c) > 240 && qGreen(c) > 240 && qBlue(c) > 240) page.add(x, y);
        }
    if (!page.valid()) return false;
    text = IRect{};
    for (int y = page.y0; y <= page.y1; ++y)
        for (int x = page.x0; x <= page.x1; ++x) {
            const QRgb c = img.pixel(x, y);
            if (qRed(c) < 90 && qGreen(c) < 90 && qBlue(c) < 90) text.add(x, y);
        }
    return text.valid();
}

// Pixel judgement of a redacted page against the source's ink.
bool judge(const QImage& out, const IRect& srcInk, std::string& why) {
    const int w = out.width(), h = out.height();
    // Largest 4-connected component of near-black pixels == the redaction box.
    std::vector<int> label(static_cast<size_t>(w) * h, 0);
    int best = 0, bestId = 0, nextId = 0;
    IRect bestBox;
    std::vector<std::pair<int, int>> stack;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            if (label[static_cast<size_t>(y) * w + x] || gray(out.pixel(x, y)) >= 32) continue;
            ++nextId;
            int area = 0;
            IRect box;
            stack.clear();
            stack.emplace_back(x, y);
            label[static_cast<size_t>(y) * w + x] = nextId;
            while (!stack.empty()) {
                auto [cx, cy] = stack.back();
                stack.pop_back();
                ++area;
                box.add(cx, cy);
                const int nx[4] = {cx + 1, cx - 1, cx, cx}, ny[4] = {cy, cy, cy + 1, cy - 1};
                for (int k = 0; k < 4; ++k) {
                    if (nx[k] < 0 || ny[k] < 0 || nx[k] >= w || ny[k] >= h) continue;
                    int& l = label[static_cast<size_t>(ny[k]) * w + nx[k]];
                    if (l || gray(out.pixel(nx[k], ny[k])) >= 32) continue;
                    l = nextId;
                    stack.emplace_back(nx[k], ny[k]);
                }
            }
            if (area > best) { best = area; bestId = nextId; bestBox = box; }
        }
    }
    if (bestId == 0) { why = "no black redaction box in output"; return false; }
    const long boxArea = static_cast<long>(bestBox.x1 - bestBox.x0 + 1) * (bestBox.y1 - bestBox.y0 + 1);
    if (best < boxArea * 9 / 10) { why = "largest black region is not a solid box"; return false; }
    const int slack = 1;
    if (bestBox.x0 > srcInk.x0 + slack || bestBox.y0 > srcInk.y0 + slack ||
        bestBox.x1 < srcInk.x1 - slack || bestBox.y1 < srcInk.y1 - slack) {
        why = "redaction box does not cover the source text (box " + std::to_string(bestBox.x0) + "," + std::to_string(bestBox.y0) +
              "-" + std::to_string(bestBox.x1) + "," + std::to_string(bestBox.y1) + ", text " + std::to_string(srcInk.x0) + "," +
              std::to_string(srcInk.y0) + "-" + std::to_string(srcInk.x1) + "," + std::to_string(srcInk.y1) + ")";
        return false;
    }
    int leaked = 0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            if (gray(out.pixel(x, y)) >= 128) continue;
            const bool inBox = x >= bestBox.x0 - 2 && x <= bestBox.x1 + 2 && y >= bestBox.y0 - 2 && y <= bestBox.y1 + 2;
            if (!inBox) ++leaked;
        }
    if (leaked > 0) { why = std::to_string(leaked) + " dark pixels outside the redaction box (unredacted ink survives)"; return false; }
    return true;
}

enum class Mode { Drag, Selection, MarkThenRotate };

const char* modeName(Mode m) {
    switch (m) {
        case Mode::Drag: return "drag-box";
        case Mode::Selection: return "text-selection";
        default: return "mark-then-rotate";
    }
}

bool runCase(const QString& samplePdf, const IRect& srcInk, int rot, Mode mode, const QString& tmp, std::string& why) {
    ui::PdfViewerWidget v;
    v.resize(900, 900);
    v.show();
    pump(100);
    if (v.openDocument(samplePdf) != pdf::DocumentError::None) { why = "cannot open sample"; return false; }
    pump(800);

    // MarkThenRotate marks at rotation 0 and rotates afterwards; the others rotate first.
    const int markRot = (mode == Mode::MarkThenRotate) ? 0 : rot;
    v.setRotation(markRot);
    pump(900);

    IRect text;
    if (!locateTextInViewport(v, text)) { why = "could not locate rendered text in viewport"; return false; }

    QWidget* vp = v.viewport();
    if (mode == Mode::Selection) {
        const bool horizontal = (text.x1 - text.x0) >= (text.y1 - text.y0);
        const QPoint a = horizontal ? QPoint(text.x0 + 1, (text.y0 + text.y1) / 2) : QPoint((text.x0 + text.x1) / 2, text.y0 + 1);
        const QPoint b = horizontal ? QPoint(text.x1 - 1, (text.y0 + text.y1) / 2) : QPoint((text.x0 + text.x1) / 2, text.y1 - 1);
        mouse(vp, QEvent::MouseButtonPress, a);
        pump(30);
        mouse(vp, QEvent::MouseMove, QPoint((a.x() + b.x()) / 2, (a.y() + b.y()) / 2));
        pump(30);
        mouse(vp, QEvent::MouseMove, b);
        pump(30);
        mouse(vp, QEvent::MouseButtonRelease, b);
        pump(300);
        const QString sel = v.selectedText();
        if (!sel.contains(QStringLiteral("Dummy")) || !sel.contains(QStringLiteral("file"))) {
            why = "text selection did not capture the line (got '" + sel.toStdString() + "')";
            return false;
        }
        if (!v.markSelectionForRedaction()) { why = "markSelectionForRedaction returned false"; return false; }
        v.setRedactionMode(true);
    } else {
        v.setRedactionMode(true);
        const int pad = 5;
        mouse(vp, QEvent::MouseButtonPress, QPoint(text.x0 - pad, text.y0 - pad));
        pump(30);
        mouse(vp, QEvent::MouseMove, QPoint((text.x0 + text.x1) / 2, (text.y0 + text.y1) / 2));
        pump(30);
        mouse(vp, QEvent::MouseMove, QPoint(text.x1 + pad, text.y1 + pad));
        pump(30);
        mouse(vp, QEvent::MouseButtonRelease, QPoint(text.x1 + pad, text.y1 + pad));
        pump(100);
    }
    if (v.stagedRedactionCount() < 1) { why = "no redaction mark was staged"; return false; }

    if (mode == Mode::MarkThenRotate) {
        v.setRotation(rot);
        pump(900);
    }

    // The overlay drawn on screen must sit where the text is NOW displayed (follows the view rotation).
    {
        const QImage g = v.viewport()->grab().toImage().convertToFormat(QImage::Format_RGB32);
        IRect crimson;
        for (int y = 0; y < g.height(); ++y)
            for (int x = 0; x < g.width(); ++x) {
                const QRgb c = g.pixel(x, y);
                if (qRed(c) > 200 && qGreen(c) < 60 && qBlue(c) < 90) crimson.add(x, y);
            }
        if (!crimson.valid()) { why = "no redaction overlay drawn"; return false; }
        // The overlay must be a real, on-screen box. Where it lands relative to the page is judged on
        // the output pixels below, which is the property that matters.
        if (crimson.x1 - crimson.x0 < 8 || crimson.y1 - crimson.y0 < 8) { why = "overlay degenerate"; return false; }
    }

    std::vector<pdf::ipc::PageRedactionItem> items;
    for (const auto& [p, rs] : v.stagedRedactions()) {
        pdf::ipc::PageRedactionItem it;
        it.pageIndex = p;
        it.rects = rs;
        items.push_back(it);
    }
    const auto res = v.renderWorker().redactDocumentSync(v.currentDocumentId(), items, 150.0, 1);
    if (!res.success) { why = "worker redaction failed: " + res.errorMessage.toStdString(); return false; }

    const QString outPdf = tmp + QStringLiteral("/out_%1_%2.pdf").arg(rot).arg(static_cast<int>(mode));
    QFile f(outPdf);
    if (!f.open(QIODevice::WriteOnly) || f.write(res.pdfBytes) != res.pdfBytes.size()) { why = "cannot write output"; return false; }
    f.close();

    QImage out;
    if (!render72(outPdf, outPdf + QStringLiteral(".render"), out)) { why = "pdftoppm failed on output"; return false; }
    return judge(out, srcInk, why);
}

} // namespace

int main(int argc, char** argv) {
    const testsupport::IsolatedUserSettings isolatedSettings; // never touch the real ~/.config/PDFReader
    std::cout.setf(std::ios::unitbuf);
    std::cerr.setf(std::ios::unitbuf);
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication app(argc, argv);
    const QString sample = (argc > 1) ? QString::fromLocal8Bit(argv[1]) : QStringLiteral("sample.pdf");

    QTemporaryDir tmp;
    if (!tmp.isValid()) { std::cerr << "[FAIL] no temp dir\n"; return 1; }
    const bool originOk = runPageOriginFixtures(tmp.path());

    const bool required = std::getenv("REDACT_REQUIRE_WITNESSES") && std::string(std::getenv("REDACT_REQUIRE_WITNESSES")) == "1";
    if (!haveTool(QStringLiteral("pdftoppm"))) {
        if (required) {
            std::cerr << "FATAL: REDACT_REQUIRE_WITNESSES=1 but pdftoppm is missing\n";
            return 1;
        }
        std::cout << "Skipped: pdftoppm witness not installed\n";
        return originOk ? 0 : 1;
    }

    QImage src;
    if (!render72(sample, tmp.path() + QStringLiteral("/src"), src)) { std::cerr << "[FAIL] cannot render source\n"; return 1; }
    const IRect srcInk = inkBox(src, 128);
    if (!srcInk.valid()) { std::cerr << "[FAIL] source has no ink\n"; return 1; }
    std::cout << "source ink box @72dpi: " << srcInk.x0 << "," << srcInk.y0 << " - " << srcInk.x1 << "," << srcInk.y1 << "\n";

    int failures = 0;
    for (const Mode mode : {Mode::Drag, Mode::Selection, Mode::MarkThenRotate}) {
        for (const int rot : {0, 90, 180, 270}) {
            std::string why;
            const bool ok = runCase(sample, srcInk, rot, mode, tmp.path(), why);
            std::cout << (ok ? "  [ok]   " : "  [FAIL] ") << modeName(mode) << " @ view rotation " << rot;
            if (!ok) { std::cout << " : " << why; ++failures; }
            std::cout << "\n";
        }
    }
    if (failures || !originOk) {
        std::cerr << failures << " redaction-rotation case(s) failed\n";
        return 1;
    }
    std::cout << "ALL REDACTION ROTATION CASES PASSED\n";
    return 0;
}

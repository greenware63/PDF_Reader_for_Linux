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
#include <QTimer>
#include <QThread>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace {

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
bool writeOriginFixtureImpl(const QString& path, bool nonzeroMedia, bool cropped, int rotation) {
    const QByteArray media = nonzeroMedia ? "[100 100 712 892]" : "[0 0 612 792]";
    const QByteArray crop = cropped ? " /CropBox [50 50 500 700]" : "";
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

bool writeBadPageIsolationFixture(const QString& path) {
    std::vector<QByteArray> objects(6);
    objects[1] = "<< /Type /Catalog /Pages 2 0 R >>";
    objects[2] = "<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R] /Count 3 >>";
    objects[3] = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << >> >>";
    objects[4] = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 2000000 2000000] /Resources << >> >>";
    objects[5] = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << >> >>";

    QByteArray pdf("%PDF-1.7\n%\xE2\xE3\xCF\xD3\n");
    std::vector<qint64> offsets(objects.size(), 0);
    for (size_t i = 1; i < objects.size(); ++i) {
        offsets[i] = pdf.size();
        pdf += QByteArray::number(i) + " 0 obj\n" + objects[i] + "\nendobj\n";
    }
    const qint64 xref = pdf.size();
    pdf += "xref\n0 6\n0000000000 65535 f \n";
    for (size_t i = 1; i < offsets.size(); ++i) {
        pdf += QByteArray::number(offsets[i]).rightJustified(10, '0') + " 00000 n \n";
    }
    pdf += "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n" + QByteArray::number(xref) + "\n%%EOF\n";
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
    bool cropped;
    int rotation;

    pdf::PageGeometry geometry() const {
        pdf::PageGeometry result;
        result.left = cropped ? 50.0 : (nonzeroMedia ? 100.0 : 0.0);
        result.bottom = result.left;
        result.right = nonzeroMedia ? 712.0 : (cropped ? 500.0 : 612.0);
        result.top = nonzeroMedia ? 892.0 : (cropped ? 700.0 : 792.0);
        result.mediaLeft = nonzeroMedia ? 100.0 : 0.0;
        result.mediaBottom = result.mediaLeft;
        result.mediaRight = nonzeroMedia ? 712.0 : 612.0;
        result.mediaTop = nonzeroMedia ? 892.0 : 792.0;
        result.rotation = rotation / 90;
        return result;
    }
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
            if (a != b) return true;
        }
    }
    return false;
}

QRect changedBounds(const QImage& before, const QImage& after) {
    QRect result;
    if (before.isNull() || after.isNull() || before.size() != after.size()) return result;
    for (int y = 0; y < after.height(); ++y) {
        for (int x = 0; x < after.width(); ++x) {
            if (before.pixelColor(x, y) != after.pixelColor(x, y)) {
                result |= QRect(x, y, 1, 1);
            }
        }
    }
    return result;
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
        pdf::PagePoint user;
        if (!pdf::displayToUser(fixture.geometry(), {display.x(), display.y()}, user)) {
            return std::numeric_limits<double>::quiet_NaN();
        }
        return user.x;
    };
    auto displayAtUser = [&fixture](double userX, double userY) {
        pdf::PagePoint display;
        if (!pdf::userToDisplay(fixture.geometry(), {userX, userY}, display)) {
            return QPointF(std::numeric_limits<double>::quiet_NaN(),
                           std::numeric_limits<double>::quiet_NaN());
        }
        return QPointF(display.x, display.y);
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
    auto addAt = [&](const char* label, pdf::AnnotationSubtype subtype, QPointF display,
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
        pdf::PageRect displayRect;
        const bool gotDisplayRect = item.isValid() &&
            pdf::userToDisplay(fixture.geometry(),
                               {item.left, item.bottom, item.right, item.top}, displayRect);
        const QSizeF itemArea(displayRect.right - displayRect.left,
                              displayRect.bottom - displayRect.top);
        // Newly-added file attachments have no appearance stream in the current engine.
        const bool hasVisibleAppearance = subtype != pdf::AnnotationSubtype::FileAttachment;
        if (!gotDisplayRect || (hasVisibleAppearance &&
            !changedNear(before, after, viewer, QPointF(displayRect.left, displayRect.top), itemArea))) {
            const QRect diff = changedBounds(before, after);
            std::ostringstream message;
            message << label << " does not render inside its worker-reported page rectangle"
                    << " (user rect=" << item.left << ',' << item.bottom << ',' << item.right << ',' << item.top
                    << "; display rect=" << displayRect.left << ',' << displayRect.top << ','
                    << displayRect.right << ',' << displayRect.bottom
                    << "; changed bounds=" << diff.x() << ',' << diff.y() << ','
                    << diff.width() << ',' << diff.height() << ')';
            failures.push_back(message.str());
        }
        before = after;
    };
    const auto& geometry = fixture.geometry();
    addAt("square annotation", pdf::AnnotationSubtype::Square,
          displayAtUser(geometry.left + 100.0, geometry.bottom + 100.0),
          QStringLiteral("Add Rectangle Here"));
    addAt("sticky note", pdf::AnnotationSubtype::Text,
          displayAtUser(geometry.left + 160.0, geometry.bottom + 360.0),
          QStringLiteral("Add Sticky Note Here"), QStringLiteral("Origin sticky"));
    addAt("FreeText annotation", pdf::AnnotationSubtype::FreeText,
          displayAtUser(geometry.left + 150.0, geometry.bottom + 400.0),
          QStringLiteral("Add Text Box Here"), QStringLiteral("Origin free text"));
    addAt("stamp annotation", pdf::AnnotationSubtype::Stamp,
          displayAtUser(geometry.left + 230.0, geometry.bottom + 350.0),
          QStringLiteral("Add Stamp Here"), QStringLiteral("DRAFT"));
    addAt("attachment annotation", pdf::AnnotationSubtype::FileAttachment,
          displayAtUser(geometry.left + 320.0, geometry.bottom + 200.0),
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
        return false;
    }

    if (!first.hasUserSpaceBox || !viewer.highlightSelection()) {
        failures.emplace_back("markup selection could not be stored in user space");
        return false;
    }
    const auto annotationResponse =
        viewer.renderWorker().listAnnotationsSync(viewer.currentDocumentId(), 0);
    auto highlight = std::find_if(annotationResponse.annotations.rbegin(),
                                  annotationResponse.annotations.rend(),
                                  [](const pdf::AnnotationItem& item) {
                                      return item.subtype == pdf::AnnotationSubtype::Highlight;
                                  });
    if (!annotationResponse.success || highlight == annotationResponse.annotations.rend() ||
        highlight->quadPoints.empty()) {
        failures.emplace_back("markup selection did not produce worker-visible quad points");
        return false;
    }
    const auto& quad = highlight->quadPoints.front();
    if (std::abs(quad.x1 - first.userSpaceLeft) > 2.0 ||
        std::abs(quad.y1 - first.userSpaceTop) > 2.0 ||
        std::abs(quad.x2 - first.userSpaceRight) > 2.0 ||
        std::abs(quad.y3 - first.userSpaceBottom) > 2.0) {
        failures.emplace_back("markup quad offsets disagree with the selected glyph user-space box");
    }
    return failures.empty();
}

bool runRedactionOriginCase(ui::PdfViewerWidget& viewer, const OriginFixture& fixture, const QString& directory,
                            std::vector<std::string>& failures) {
    const double contentLeft = fixture.nonzeroMedia ? 200.0 : 100.0;
    const double contentBottom = fixture.nonzeroMedia ? 700.0 : 560.0;
    pdf::PageRect displayRect;
    if (!pdf::userToDisplay(fixture.geometry(),
                            {contentLeft, contentBottom, contentLeft + 40.0, contentBottom + 40.0},
                            displayRect)) {
        failures.emplace_back("known redaction target could not be converted to display coordinates");
        return false;
    }
    constexpr double kPadding = 2.0;
    const double left = displayRect.left - kPadding;
    const double top = displayRect.top - kPadding;
    const double right = displayRect.right + 4.0;
    const double bottom = displayRect.bottom + 4.0;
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
    const QString outputPath = directory + QStringLiteral("/origin-redacted-%1-%2.pdf")
        .arg(QString::fromLatin1(fixture.name)).arg(fixture.rotation);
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

bool runBadPageIsolationFixture(const QString& directory) {
    const QString path = directory + QStringLiteral("/one-bad-page.pdf");
    if (!writeBadPageIsolationFixture(path)) {
        std::cerr << "[FAIL] cannot create one-bad-page fixture\n";
        return false;
    }

    ui::PdfViewerWidget viewer;
    viewer.resize(900, 900);
    viewer.show();
    pump(100);
    if (viewer.openDocument(path) != pdf::DocumentError::None || viewer.pageCount() != 3) {
        std::cerr << "[FAIL] one invalid page prevented the document from opening with all pages\n";
        return false;
    }

    const int64_t documentId = viewer.currentDocumentId();
    const auto firstPage = viewer.renderWorker().renderPageForPrintSync(documentId, 0, 1.0, 1.0, 0);
    const auto badPage = viewer.renderWorker().renderPageForPrintSync(documentId, 1, 1.0, 1.0, 0);
    const auto lastPage = viewer.renderWorker().renderPageForPrintSync(documentId, 2, 1.0, 1.0, 0);
    if (!firstPage.isValid() || badPage.isValid() || !lastPage.isValid()) {
        std::cerr << "[FAIL] bad-page fixture did not isolate render failure to its invalid page\n";
        return false;
    }

    viewer.goToPage(1);
    pump(1200);
    const auto& badLayout = viewer.layout().getPageLayout(1);
    if (!badLayout.geometry.isPlaceholder || !badLayout.geometry.isValid() ||
        badLayout.geometry.widthPoints() > 1.0e6 || badLayout.geometry.heightPoints() > 1.0e6) {
        std::cerr << "[FAIL] invalid page did not carry bounded placeholder geometry\n";
        return false;
    }
    const QPoint center = viewportPointForPage(
        viewer, 1, QPointF(badLayout.widthPoints / 2.0, badLayout.heightPoints / 2.0));
    const QImage screenshot = viewer.viewport()->grab().toImage();
    if (center.x() < 0 || center.y() < 0 ||
        center.x() >= screenshot.width() || center.y() >= screenshot.height()) {
        std::cerr << "[FAIL] invalid-page placeholder was outside the visible viewport\n";
        return false;
    }
    const QColor placeholder = screenshot.pixelColor(center);
    if (placeholder.red() <= placeholder.green() + 5 ||
        placeholder.red() <= placeholder.blue() + 5) {
        std::cerr << "[FAIL] invalid page did not paint the visible error placeholder at its center\n";
        return false;
    }
    std::cout << "[ok] a bad page is isolated and displayed as a page-error placeholder\n";
    return true;
}

bool runPageOriginFixturesImpl(const QString& directory) {
    const OriginFixture fixtures[] = {
        {"cropped-origin-0", false, true, 0},
        {"nonzero-media-origin", true, false, 0},
        {"cropped-origin-90", false, true, 90},
        {"cropped-origin-270", false, true, 270},
        {"origin-zero-0", false, false, 0},
        {"origin-zero-90", false, false, 90},
        {"origin-zero-180", false, false, 180},
        {"origin-zero-270", false, false, 270},
    };
    const QString attachmentPath = directory + QStringLiteral("/origin-attachment.txt");
    QFile attachmentFile(attachmentPath);
    if (!attachmentFile.open(QIODevice::WriteOnly) || attachmentFile.write("attachment fixture") < 1) {
        std::cerr << "[FAIL] cannot create attachment fixture\n";
        return false;
    }
    attachmentFile.close();

    int failures = 0;
    const char* onlyFixture = std::getenv("PAGE_GEOMETRY_FIXTURE_ONLY");
    for (const OriginFixture& fixture : fixtures) {
        if (onlyFixture && QString::fromLatin1(fixture.name) != QString::fromLocal8Bit(onlyFixture)) {
            continue;
        }
        const QString path = directory + QLatin1Char('/') + QString::fromLatin1(fixture.name) + QStringLiteral(".pdf");
        if (!writeOriginFixtureImpl(path, fixture.nonzeroMedia, fixture.cropped, fixture.rotation)) {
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
            pdf::PagePoint fieldDisplay;
            if (!pdf::userToDisplay(fixture.geometry(), {userCenterX, userCenterY}, fieldDisplay)) {
                caseFailures.emplace_back("field center could not be converted to display coordinates");
                continue;
            }
            const QPointF fieldCenter(fieldDisplay.x, fieldDisplay.y);
            const QPoint expected = documentPointForPage(viewer, 0, fieldCenter);
            const auto* hit = viewer.hitTestFormField(expected.x(), expected.y());
            if (!hit || hit->fieldName != field.fieldName) {
                caseFailures.emplace_back("form hit-test misses the field at its rendered center");
            }
            pdf::PageRect fieldDisplayRect;
            if (!pdf::userToDisplay(fixture.geometry(),
                                    {field.left, field.bottom, field.right, field.top},
                                    fieldDisplayRect)) {
                caseFailures.emplace_back("field rectangle could not be converted to display coordinates");
                continue;
            }
            const QPoint expectedTopLeft = viewportPointForPage(
                viewer, 0, QPointF(fieldDisplayRect.left, fieldDisplayRect.top));
            const QPoint expectedBottomRight = viewportPointForPage(
                viewer, 0, QPointF(fieldDisplayRect.right, fieldDisplayRect.bottom));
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
        if (runRedactionOriginCase(viewer, fixture, directory, caseFailures) &&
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
    if (!runBadPageIsolationFixture(directory)) {
        ++failures;
    }
    std::cout << "PAGE ORIGIN BASELINE: " << failures << " failure(s)\n";
    return failures == 0;
}

}

bool writeOriginFixture(const QString& path, bool nonzeroMedia, bool cropped, int rotation) {
    return writeOriginFixtureImpl(path, nonzeroMedia, cropped, rotation);
}

bool runPageOriginFixtures(const QString& directory) {
    return runPageOriginFixturesImpl(directory);
}
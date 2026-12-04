#include "TestIsolation.h"

#include "cache/TileCache.h"
#include "engine/EditLog.h"
#include "engine/IDocument.h"
#include "engine/PageCrop.h"
#include "engine/PageGeometry.h"
#include "engine/PageText.h"
#include "ui/MainWindow.h"
#include "ui/OrganizePagesDialog.h"
#include "ui/PdfViewerWidget.h"
#include "ui/ThumbnailListWidget.h"

#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QTemporaryDir>
#include <QThread>
#include <QToolBar>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

void pump(int ms = 40) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        QCoreApplication::processEvents();
        QThread::msleep(5);
    }
}

template <typename Pred>
bool waitFor(Pred pred, int timeoutMs = 8000) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < timeoutMs) {
        QCoreApplication::processEvents();
        if (pred()) {
            return true;
        }
        QThread::msleep(10);
    }
    QCoreApplication::processEvents();
    return pred();
}

QPoint viewportPointForPage(const ui::PdfViewerWidget& viewer, int pageIndex, QPointF pageDisplayPt) {
    int64_t docX = 0;
    int64_t docY = 0;
    if (!viewer.layout().pagePointsToDocument(pageIndex, pageDisplayPt.x(), pageDisplayPt.y(), docX, docY)) {
        return {};
    }
    const double dpr = viewer.devicePixelRatioF() > 0.0 ? viewer.devicePixelRatioF() : 1.0;
    const int vx = static_cast<int>(std::llround(static_cast<double>(docX - viewer.currentDocScrollX()) / dpr));
    const int vy = static_cast<int>(std::llround(static_cast<double>(docY - viewer.currentDocScrollY()) / dpr));
    return QPoint(vx, vy);
}

void sendMouseDrag(ui::PdfViewerWidget& viewer, const QPoint& from, const QPoint& to, bool release = true) {
    QWidget* vp = viewer.viewport();
    QMouseEvent press(QEvent::MouseButtonPress, QPointF(from), QPointF(vp->mapToGlobal(from)),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(vp, &press);
    pump(15);

    const QPoint mid((from.x() + to.x()) / 2, (from.y() + to.y()) / 2);
    QMouseEvent moveMid(QEvent::MouseMove, QPointF(mid), QPointF(vp->mapToGlobal(mid)),
                        Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(vp, &moveMid);
    pump(15);

    QMouseEvent moveEnd(QEvent::MouseMove, QPointF(to), QPointF(vp->mapToGlobal(to)),
                        Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(vp, &moveEnd);
    pump(15);

    if (release) {
        QMouseEvent rel(QEvent::MouseButtonRelease, QPointF(to), QPointF(vp->mapToGlobal(to)),
                        Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(vp, &rel);
        pump(20);
    }
}

void sendKey(QWidget* target, Qt::Key key, Qt::KeyboardModifiers mods = Qt::NoModifier) {
    QKeyEvent press(QEvent::KeyPress, key, mods);
    QApplication::sendEvent(target, &press);
    QKeyEvent release(QEvent::KeyRelease, key, mods);
    QApplication::sendEvent(target, &release);
    pump(20);
}

bool writePdfObjects(const QString& path, const std::vector<QByteArray>& objs) {
    QByteArray pdf("%PDF-1.4\n");
    std::vector<qint64> offs(objs.size(), 0);
    for (size_t i = 1; i < objs.size(); ++i) {
        offs[i] = pdf.size();
        pdf += QByteArray::number(static_cast<qint64>(i)) + " 0 obj\n" + objs[i] + "\nendobj\n";
    }
    const qint64 xref = pdf.size();
    pdf += "xref\n0 " + QByteArray::number(static_cast<qint64>(objs.size())) + "\n0000000000 65535 f \n";
    for (size_t i = 1; i < offs.size(); ++i) {
        pdf += QByteArray::number(offs[i]).rightJustified(10, '0') + " 00000 n \n";
    }
    pdf += "trailer\n<< /Size " + QByteArray::number(static_cast<qint64>(objs.size())) +
           " /Root 1 0 R >>\nstartxref\n" + QByteArray::number(xref) + "\n%%EOF\n";
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(pdf) == pdf.size();
}

// Two-page rich synthetic PDF with outlines, AcroForm /Tx field, /Text sticky note, and known text glyphs.
bool writeRichCropTestPdf(const QString& path) {
    const QByteArray s0 =
        "0 0 0 rg\n"
        "BT /F1 24 Tf 120 500 Td (LEFT TARGET_TOKEN RIGHT) Tj ET\n"
        "BT /F1 14 Tf 40 780 Td (OUTSIDE_TOP_MARGIN) Tj ET";
    const QByteArray s1 =
        "0 0 0 rg\n"
        "BT /F1 20 Tf 100 650 Td (PAGE_TWO_ANCHOR) Tj ET";

    std::vector<QByteArray> objs(12);
    objs[1] = "<< /Type /Catalog /Pages 2 0 R /Outlines 5 0 R /AcroForm << /Fields [7 0 R] /NeedAppearances true >> >>";
    objs[2] = "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 /MediaBox [0 0 595 842] >>";
    objs[3] = "<< /Type /Page /Parent 2 0 R /Resources << /Font << /F1 9 0 R >> >> /Contents 10 0 R /Annots [7 0 R 8 0 R] >>";
    objs[4] = "<< /Type /Page /Parent 2 0 R /Resources << /Font << /F1 9 0 R >> >> /Contents 11 0 R >>";
    objs[5] = "<< /Type /Outlines /First 6 0 R /Last 6 0 R /Count 1 >>";
    objs[6] = "<< /Title (Section One) /Parent 5 0 R /Dest [3 0 R /Fit] >>";
    objs[7] = "<< /Type /Annot /Subtype /Widget /FT /Tx /T (CityField) /V (InitialCity) /Rect [120 200 320 230] /P 3 0 R >>";
    objs[8] = "<< /Type /Annot /Subtype /Text /Contents (KeepNote) /Rect [400 700 424 724] /P 3 0 R >>";
    objs[9] = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>";
    objs[10] = "<< /Length " + QByteArray::number(s0.size()) + " >>\nstream\n" + s0 + "\nendstream";
    objs[11] = "<< /Length " + QByteArray::number(s1.size()) + " >>\nstream\n" + s1 + "\nendstream";
    return writePdfObjects(path, objs);
}

// Page inheriting /MediaBox, /CropBox, /Rotate from /Pages parent node (none written on child /Page).
bool writeInheritedGeometryPdf(const QString& path) {
    const QByteArray s0 = "0 0 0 rg\nBT /F1 20 Tf 140 300 Td (INHERITED_PAGE) Tj ET";
    std::vector<QByteArray> objs(6);
    objs[1] = "<< /Type /Catalog /Pages 2 0 R >>";
    objs[2] = "<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 612 792] /CropBox [40 50 540 700] /Rotate 90 >>";
    objs[3] = "<< /Type /Page /Parent 2 0 R /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>";
    objs[4] = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>";
    objs[5] = "<< /Length " + QByteArray::number(s0.size()) + " >>\nstream\n" + s0 + "\nendstream";
    return writePdfObjects(path, objs);
}

QByteArray readAllBytes(const QString& path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        return {};
    }
    return f.readAll();
}

bool copyFixture(const QString& src, const QString& dst) {
    QFile::remove(dst);
    return QFile::copy(src, dst);
}

bool testUiAndRealWorkerSaveReopen(const QString& srcPdf) {
    QTemporaryDir tdir;
    if (!tdir.isValid()) return false;
    const QString workPath = tdir.filePath(QStringLiteral("work_rich.pdf"));
    if (!writeRichCropTestPdf(workPath)) {
        std::cerr << "[FAIL] failed to write rich PDF fixture\n";
        return false;
    }
    const QByteArray origBytes = readAllBytes(workPath);

    ui::PdfViewerWidget viewer;
    viewer.resize(900, 900);
    viewer.show();
    if (viewer.openDocument(workPath) != pdf::DocumentError::None || viewer.pageCount() != 2) {
        std::cerr << "[FAIL] open rich PDF in PdfViewerWidget failed\n";
        return false;
    }
    waitFor([&]() { return !viewer.outline().empty(); }, 4000);
    const size_t origOutlineCount = viewer.outline().size();

    if (!viewer.rotatePageClockwise(0)) {
        std::cerr << "[FAIL] rotatePageClockwise failed\n";
        return false;
    }
    if (!viewer.cropPage(0, pdf::PageRect{50.0, 450.0, 500.0, 50.0})) {
        std::cerr << "[FAIL] cropPage on rotated page failed\n";
        return false;
    }
    const auto expectedG0 = viewer.layout().getPageLayout(0).geometry;

    const QString savedAsPath = tdir.filePath(QStringLiteral("work_rich_saved.pdf"));
    if (!viewer.saveDocument(savedAsPath)) {
        std::cerr << "[FAIL] saveDocument incremental save after rotate+crop failed\n";
        return false;
    }
    const QByteArray savedBytes = readAllBytes(savedAsPath);
    if (!savedBytes.startsWith(origBytes)) {
        std::cerr << "[FAIL] saveDocument did not preserve original PDF bytes as incremental prefix\n";
        return false;
    }
    viewer.closeDocument();

    ui::PdfViewerWidget reopened;
    reopened.resize(900, 900);
    reopened.show();
    if (reopened.openDocument(savedAsPath) != pdf::DocumentError::None) {
        std::cerr << "[FAIL] reopen saved PDF failed\n";
        return false;
    }
    const auto g0 = reopened.layout().getPageLayout(0).geometry;
    if (g0.rotation != 1 || !g0.hasExplicitCrop ||
        std::abs(g0.left - expectedG0.left) > 1e-3 ||
        std::abs(g0.bottom - expectedG0.bottom) > 1e-3 ||
        std::abs(g0.right - expectedG0.right) > 1e-3 ||
        std::abs(g0.top - expectedG0.top) > 1e-3 ||
        std::abs(g0.displayWidthPoints() - 450.0) > 1.0 ||
        std::abs(g0.displayHeightPoints() - 400.0) > 1.0) {
        std::cerr << "[FAIL] reopened geometry did not persist crop+rotation\n";
        return false;
    }
    waitFor([&]() { return !reopened.outline().empty(); }, 4000);
    if (origOutlineCount == 0 || reopened.outline().size() != origOutlineCount) {
        std::cerr << "[FAIL] outlines lost after incremental crop+rotate save\n";
        return false;
    }
    reopened.requestFormFieldsForPage(0);
    waitFor([&]() { return reopened.cachedFormFields(0) != nullptr; }, 4000);
    if (!reopened.cachedFormFields(0) || reopened.cachedFormFields(0)->empty()) {
        std::cerr << "[FAIL] AcroForm fields lost after incremental crop+rotate save\n";
        return false;
    }
    const auto annotsDoc = pdf::createDocument();
    if (annotsDoc->loadFromFile(savedAsPath.toStdString()) != pdf::DocumentError::None) return false;
    const auto p0Check = annotsDoc->getPage(0);
    if (!p0Check || p0Check->listAnnotations().empty()) {
        std::cerr << "[FAIL] annotations lost after incremental crop+rotate save\n";
        return false;
    }

    // Verify Reset Crop returns CropBox to MediaBox and persists incrementally
    if (!reopened.resetPageCrop(0)) {
        std::cerr << "[FAIL] resetPageCrop failed\n";
        return false;
    }
    const auto resetGeom = reopened.layout().getPageLayout(0).geometry;
    if (std::abs(resetGeom.left - resetGeom.mediaLeft) > 0.1 ||
        std::abs(resetGeom.bottom - resetGeom.mediaBottom) > 0.1 ||
        std::abs(resetGeom.right - resetGeom.mediaRight) > 0.1 ||
        std::abs(resetGeom.top - resetGeom.mediaTop) > 0.1) {
        std::cerr << "[FAIL] resetPageCrop did not restore MediaBox\n";
        return false;
    }
    const QString resetSavedPath = tdir.filePath(QStringLiteral("work_rich_reset.pdf"));
    if (!reopened.saveDocument(resetSavedPath) || !readAllBytes(resetSavedPath).startsWith(savedBytes)) {
        std::cerr << "[FAIL] saveDocument after resetPageCrop did not stay incremental\n";
        return false;
    }

    // Also verify repo rich fixture opens, crops, rotates, saves incrementally, and keeps outlines
    const QString richSrc = QFileInfo(srcPdf).dir().filePath(QStringLiteral("tests/fixtures/page_org_rich.pdf"));
    if (QFileInfo::exists(richSrc)) {
        const QString richCopy = tdir.filePath(QStringLiteral("repo_rich.pdf"));
        if (!copyFixture(richSrc, richCopy)) return false;
        const QByteArray richOrig = readAllBytes(richCopy);
        reopened.closeDocument();
        if (reopened.openDocument(richCopy) != pdf::DocumentError::None) return false;
        const auto origG = reopened.layout().getPageLayout(0).geometry;
        if (!reopened.rotatePageClockwise(0) ||
            !reopened.cropPage(0, pdf::PageRect{20.0, origG.displayWidthPoints() - 20.0,
                                                 origG.displayHeightPoints() - 20.0, 20.0}) ||
            !reopened.saveDocument()) {
            std::cerr << "[FAIL] repo rich fixture persistent rotate+crop+save failed\n";
            return false;
        }
        if (!readAllBytes(richCopy).startsWith(richOrig)) {
            std::cerr << "[FAIL] repo rich fixture save was not incremental\n";
            return false;
        }
    }

    std::cout << "[ok] real worker persistent rotate/crop/reset incremental save + reopen verified\n";
    return true;
}

bool testUiCropModeInteractionAndTextNotice() {
    QTemporaryDir tdir;
    if (!tdir.isValid()) return false;
    const QString docPath = tdir.filePath(QStringLiteral("ui_crop.pdf"));
    if (!writeRichCropTestPdf(docPath)) return false;

    ui::MainWindow win;
    win.resize(1000, 900);
    win.show();
    pump(40);

    ui::PdfViewerWidget* viewer = win.currentViewer();
    if (!viewer || viewer->openDocument(docPath) != pdf::DocumentError::None) {
        std::cerr << "[FAIL] MainWindow failed to open test PDF\n";
        return false;
    }
    pump(60);

    // View rotation must stay display-only while persistent Edit actions are separate
    viewer->rotateClockwise();
    pump(20);
    if (viewer->rotation() != 90 || viewer->layout().getPageLayout(0).geometry.rotation != 0) {
        std::cerr << "[FAIL] View rotation mutated persistent page rotation or failed display rotation\n";
        return false;
    }
    viewer->rotateCounterClockwise();
    pump(20);

    auto* cropAction = win.findChild<QAction*>(QStringLiteral("cropPageAction"));
    auto* applyAction = win.findChild<QAction*>(QStringLiteral("applyCropAction"));
    auto* cancelAction = win.findChild<QAction*>(QStringLiteral("cancelCropAction"));
    auto* rotCwAction = win.findChild<QAction*>(QStringLiteral("rotatePageCwAction"));
    auto* resetAction = win.findChild<QAction*>(QStringLiteral("resetPageCropAction"));
    auto* cropBar = win.findChild<QToolBar*>(QStringLiteral("cropToolBar"));
    if (!cropAction || !applyAction || !cancelAction || !rotCwAction || !resetAction || !cropBar) {
        std::cerr << "[FAIL] persistent crop/rotate actions or cropToolBar missing from MainWindow\n";
        return false;
    }

    QString combinedUiText = cropAction->toolTip() + applyAction->toolTip();
    for (const auto* lbl : cropBar->findChildren<QLabel*>()) {
        combinedUiText += lbl->text();
    }
    if (!combinedUiText.contains(QStringLiteral("visible box only"), Qt::CaseInsensitive) ||
        !combinedUiText.contains(QStringLiteral("not removed"), Qt::CaseInsensitive)) {
        std::cerr << "[FAIL] crop UI text must state visible box only and that outside content is not removed\n";
        return false;
    }

    cropAction->trigger();
    pump(20);
    if (!viewer->isCropMode() || !cropBar->isVisible() || applyAction->isEnabled()) {
        std::cerr << "[FAIL] Crop mode did not activate or Apply was enabled before drag\n";
        return false;
    }

    // Drag < 10 pt in UI -> refused
    int errCount = 0;
    QString lastErr;
    QObject::connect(viewer, &ui::PdfViewerWidget::loadError, viewer,
                     [&](const QString& msg) { ++errCount; lastErr = msg; });
    const QPoint pStart = viewportPointForPage(*viewer, 0, QPointF(100.0, 100.0));
    const QPoint pTooSmall = viewportPointForPage(*viewer, 0, QPointF(105.0, 105.0));
    sendMouseDrag(*viewer, pStart, pTooSmall, true);
    if (viewer->hasPendingCrop() || applyAction->isEnabled() || errCount == 0) {
        std::cerr << "[FAIL] UI accepted < 10 pt crop rectangle\n";
        return false;
    }

    // Drag >= 10 pt in UI -> preview & dim outside, Apply enabled, Esc cancels cleanly
    const QPoint pValidFrom = viewportPointForPage(*viewer, 0, QPointF(80.0, 200.0));
    const QPoint pValidTo = viewportPointForPage(*viewer, 0, QPointF(420.0, 440.0));
    sendMouseDrag(*viewer, pValidFrom, pValidTo, true);
    if (!viewer->hasPendingCrop() || !applyAction->isEnabled()) {
        std::cerr << "[FAIL] >= 10 pt drag did not create pending crop preview\n";
        return false;
    }
    pump(30);
    const QImage previewShot = viewer->viewport()->grab().toImage();
    const QPoint outsidePt = viewportPointForPage(*viewer, 0, QPointF(40.0, 100.0));
    const QPoint insideBlankPt = viewportPointForPage(*viewer, 0, QPointF(120.0, 240.0));
    if (outsidePt.x() >= 0 && outsidePt.x() < previewShot.width() &&
        outsidePt.y() >= 0 && outsidePt.y() < previewShot.height() &&
        insideBlankPt.x() >= 0 && insideBlankPt.x() < previewShot.width() &&
        insideBlankPt.y() >= 0 && insideBlankPt.y() < previewShot.height()) {
        if (previewShot.pixelColor(outsidePt).red() >= previewShot.pixelColor(insideBlankPt).red() - 30) {
            std::cerr << "[FAIL] Crop preview did not visibly dim the region outside the crop rectangle\n";
            return false;
        }
    }

    sendKey(viewer, Qt::Key_Escape);
    if (viewer->isCropMode() || viewer->hasPendingCrop() || cropBar->isVisible() ||
        viewer->layout().getPageLayout(0).geometry.hasExplicitCrop) {
        std::cerr << "[FAIL] Esc did not cancel pending crop cleanly\n";
        return false;
    }

    // Re-enter Crop mode, drag >= 10 pt, and click Apply Crop
    cropAction->trigger();
    pump(20);
    const QPoint pApplyFrom = viewportPointForPage(*viewer, 0, QPointF(80.0, 220.0));
    const QPoint pApplyTo = viewportPointForPage(*viewer, 0, QPointF(440.0, 460.0));
    sendMouseDrag(*viewer, pApplyFrom, pApplyTo, true);
    if (!viewer->hasPendingCrop() || !applyAction->isEnabled()) {
        std::cerr << "[FAIL] second valid crop drag failed\n";
        return false;
    }
    applyAction->trigger();
    pump(30);
    const auto croppedG = viewer->layout().getPageLayout(0).geometry;
    if (viewer->isCropMode() || !croppedG.hasExplicitCrop ||
        croppedG.displayWidthPoints() > 400.0 || croppedG.displayHeightPoints() > 300.0) {
        std::cerr << "[FAIL] Apply Crop action did not persist new geometry and exit crop mode\n";
        return false;
    }

    std::cout << "[ok] UI Crop Mode (<10pt refusal, preview, Esc cancel, Apply, visible-box notice) verified\n";
    return true;
}

bool testInheritedAttributesAndUndoDifference() {
    QTemporaryDir tdir;
    if (!tdir.isValid()) return false;
    const QString inhPath = tdir.filePath(QStringLiteral("inherited_ui.pdf"));
    if (!writeInheritedGeometryPdf(inhPath)) return false;
    const QByteArray origInh = readAllBytes(inhPath);

    ui::PdfViewerWidget viewer;
    viewer.resize(900, 900);
    if (viewer.openDocument(inhPath) != pdf::DocumentError::None) return false;
    const auto gStart = viewer.layout().getPageLayout(0).geometry;
    if (gStart.rotation != 1 || !gStart.mediaBoxUnresolved ||
        std::abs(gStart.left - 40.0) > 0.1 || std::abs(gStart.top - 700.0) > 0.1 ||
        std::abs(gStart.mediaRight - 540.0) > 0.1) {
        std::cerr << "[FAIL] viewer did not open inherited page with unresolved visible-box MediaBox fallback\n";
        return false;
    }

    // Setting rotation to 0 resolves inherited MediaBox lazily and keeps explicit /CropBox flag for undo
    if (!viewer.setPageRotationPersistent(0, 0)) return false;
    const auto gResolved = viewer.layout().getPageLayout(0).geometry;
    if (gResolved.mediaBoxUnresolved || !gResolved.hasExplicitCrop ||
        std::abs(gResolved.mediaRight - 612.0) > 0.1) {
        std::cerr << "[FAIL] rotating page did not resolve inherited /MediaBox and /CropBox state\n";
        return false;
    }
    if (!viewer.cropPage(0, pdf::PageRect{50.0, 350.0, 350.0, 50.0})) return false;
    if (!viewer.undoEdit()) {
        std::cerr << "[FAIL] undo of crop over inherited box failed\n";
        return false;
    }
    const auto afterUndo = viewer.layout().getPageLayout(0).geometry;
    if (std::abs(afterUndo.left - 40.0) > 0.5 || std::abs(afterUndo.top - 700.0) > 0.5) {
        std::cerr << "[FAIL] undo did not restore original inherited CropBox [40 50 540 700]\n";
        return false;
    }
    if (!viewer.redoEdit()) return false;
    const QString savedPath = tdir.filePath(QStringLiteral("inherited_ui_saved.pdf"));
    if (!viewer.saveDocument(savedPath)) return false;
    const QByteArray savedBytes = readAllBytes(savedPath);
    if (!savedBytes.startsWith(origInh) || !savedBytes.mid(origInh.size()).contains("/Rotate 0")) {
        std::cerr << "[FAIL] saved PDF lacked incremental prefix or explicit /Rotate 0\n";
        return false;
    }
    viewer.closeDocument();

    // Non-explicit-CropBox page: crop -> undo restores MediaBox
    const QString plainPath = tdir.filePath(QStringLiteral("plain_nocrop.pdf"));
    if (!writeRichCropTestPdf(plainPath)) return false;
    if (viewer.openDocument(plainPath) != pdf::DocumentError::None) return false;
    if (viewer.layout().getPageLayout(0).geometry.hasExplicitCrop) {
        std::cerr << "[FAIL] plain page wrongly reported hasExplicitCrop\n";
        return false;
    }
    if (!viewer.cropPage(0, pdf::PageRect{80.0, 420.0, 420.0, 100.0}) || !viewer.undoEdit()) {
        std::cerr << "[FAIL] crop or undo failed on plain no-CropBox page\n";
        return false;
    }
    const auto plainUndo = viewer.layout().getPageLayout(0).geometry;
    if (std::abs(plainUndo.left - plainUndo.mediaLeft) > 0.1 ||
        std::abs(plainUndo.bottom - plainUndo.mediaBottom) > 0.1 ||
        std::abs(plainUndo.right - plainUndo.mediaRight) > 0.1 ||
        std::abs(plainUndo.top - plainUndo.mediaTop) > 0.1) {
        std::cerr << "[FAIL] undo on plain page did not restore CropBox to MediaBox\n";
        return false;
    }

    std::cout << "[ok] inherited /Rotate /CropBox /MediaBox, explicit /Rotate 0, and undo MediaBox difference verified\n";
    return true;
}

bool testUndoRedoAndCrashReplay() {
    QTemporaryDir tdir;
    if (!tdir.isValid()) return false;
    const QString path = tdir.filePath(QStringLiteral("replay_ui.pdf"));
    if (!writeRichCropTestPdf(path)) return false;

    ui::PdfViewerWidget viewer;
    viewer.resize(900, 900);
    if (viewer.openDocument(path) != pdf::DocumentError::None) return false;

    if (!viewer.cropPage(0, pdf::PageRect{50.0, 500.0, 450.0, 100.0})) return false;
    if (!viewer.saveDocument()) return false; // Saved state: Crop1 [50..450, 342..742], rot=0

    // Crop2 + Rotate CW, then Undo both back to saved value (rot=0, Crop1)
    if (!viewer.cropPage(0, pdf::PageRect{10.0, 200.0, 210.0, 10.0})) return false;
    if (!viewer.rotatePageClockwise(0)) return false;
    if (!viewer.undoEdit() || !viewer.undoEdit()) {
        std::cerr << "[FAIL] undo back to saved geometry failed\n";
        return false;
    }
    if (viewer.editLog().isDirty() || !viewer.editLog().opsSinceSave().empty()) {
        std::cerr << "[FAIL] editLog still dirty or non-empty opsSinceSave after undo back to saved state\n";
        return false;
    }

    // Re-apply Crop2 + Rotate CW unsaved before crash
    if (!viewer.redoEdit() || !viewer.redoEdit()) {
        std::cerr << "[FAIL] redo failed\n";
        return false;
    }
    const auto expectedBeforeCrash = viewer.layout().getPageLayout(0).geometry;

#ifdef PDF_WORKER_TEST_HOOKS
    int recoveredCount = 0;
    QObject::connect(&viewer, &ui::PdfViewerWidget::editsRecovered, &viewer,
                     [&](int) { ++recoveredCount; });
    viewer.simulateWorkerCrashForTesting();
    if (!waitFor([&]() { return recoveredCount >= 1 && !viewer.isEditInProgress(); }, 8000)) {
        std::cerr << "[FAIL] worker crash recovery did not complete\n";
        return false;
    }
    const auto afterCrash = viewer.layout().getPageLayout(0).geometry;
    if (afterCrash.rotation != expectedBeforeCrash.rotation ||
        std::abs(afterCrash.left - expectedBeforeCrash.left) > 1.0 ||
        std::abs(afterCrash.top - expectedBeforeCrash.top) > 1.0) {
        std::cerr << "[FAIL] recovered UI geometry mismatch after worker crash\n";
        return false;
    }
    // Check worker actual render matches recovered geometry too
    const auto buf = viewer.renderWorker().renderPageForPrintSync(viewer.currentDocumentId(), 0, 1.0, 1.0, 0);
    if (!buf.isValid() ||
        std::abs(buf.width() - expectedBeforeCrash.displayWidthPoints()) > 2.0 ||
        std::abs(buf.height() - expectedBeforeCrash.displayHeightPoints()) > 2.0) {
        std::cerr << "[FAIL] worker rendered dimensions after crash recovery do not match replayed geometry\n";
        return false;
    }

    // Undo back to saved state: opsSinceSave() is empty; then add an annotation, apply & undo another crop,
    // crash worker, and verify recovery reproduces exact saved geometry + annotation (and not the undone crop)!
    if (!viewer.undoEdit() || !viewer.undoEdit()) return false;
    if (!viewer.editLog().opsSinceSave().empty()) {
        std::cerr << "[FAIL] opsSinceSave() non-empty after undoing back to saved geometry\n";
        return false;
    }
    if (!viewer.addTextAnnotation(0, 150.0, 250.0, QStringLiteral("KeepMe"))) {
        std::cerr << "[FAIL] addTextAnnotation failed before second crash test\n";
        return false;
    }
    if (!viewer.cropPage(0, pdf::PageRect{20.0, 220.0, 220.0, 20.0}) || !viewer.undoEdit()) {
        std::cerr << "[FAIL] cropPage/undo back to saved state failed before crash\n";
        return false;
    }
    const int beforeSecondCrash = recoveredCount;
    viewer.simulateWorkerCrashForTesting();
    if (!waitFor([&]() { return recoveredCount > beforeSecondCrash && !viewer.isEditInProgress(); }, 8000)) {
        std::cerr << "[FAIL] second crash recovery (undo-to-saved) did not complete\n";
        return false;
    }
    const auto afterSavedCrash = viewer.layout().getPageLayout(0).geometry;
    if (afterSavedCrash.rotation != 0 ||
        std::abs(afterSavedCrash.displayWidthPoints() - 400.0) > 2.0 ||
        std::abs(afterSavedCrash.displayHeightPoints() - 400.0) > 2.0) {
        std::cerr << "[FAIL] replay after undo back to saved state lost saved Crop1 dimensions\n";
        return false;
    }
    // Finally undo past the saved crop + note and verify recovery replays ResetCrop on top of saved file!
    if (!viewer.undoEdit() || !viewer.undoEdit()) return false; // now cursor < savedCursor
    const int beforeThirdCrash = recoveredCount;
    viewer.simulateWorkerCrashForTesting();
    if (!waitFor([&]() { return recoveredCount > beforeThirdCrash && !viewer.isEditInProgress(); }, 8000)) {
        std::cerr << "[FAIL] third crash recovery (undo-past-saved ResetCrop) did not complete\n";
        return false;
    }
    const auto afterPastSaveCrash = viewer.layout().getPageLayout(0).geometry;
    if (std::abs(afterPastSaveCrash.displayWidthPoints() - 595.0) > 2.0 ||
        std::abs(afterPastSaveCrash.displayHeightPoints() - 842.0) > 2.0) {
        std::cerr << "[FAIL] replay after undo-past-saved did not restore MediaBox 595x842\n";
        return false;
    }
#else
    (void)expectedBeforeCrash;
#endif

    std::cout << "[ok] undo/redo and worker crash replay (including undo back to saved value) verified\n";
    return true;
}

bool verifyMatchAlignsWithRenderedGlyphs(ui::PdfViewerWidget& viewer, int pageIndex,
                                        const QString& expectedSubstring) {
    const auto& matches = viewer.searchMatches();
    if (matches.empty() || matches[0].pageIndex != pageIndex || matches[0].rects.empty()) {
        std::cerr << "[FAIL] search match missing on page " << pageIndex << "\n";
        return false;
    }
    const pdf::PageCharBox& r = matches[0].rects[0];
    const auto rendered = viewer.renderWorker().renderPageForPrintSync(viewer.currentDocumentId(), pageIndex, 1.0, 1.0, 0);
    if (!rendered.isValid()) {
        std::cerr << "[FAIL] worker failed to render page for alignment verification\n";
        return false;
    }
    const auto& geom = viewer.layout().getPageLayout(pageIndex).geometry;
    if (std::abs(rendered.width() - geom.displayWidthPoints()) > 2.0 ||
        std::abs(rendered.height() - geom.displayHeightPoints()) > 2.0) {
        std::cerr << "[FAIL] rendered buffer dimensions mismatch layout geometry\n";
        return false;
    }

    const int x0 = std::clamp(static_cast<int>(std::floor(r.left)) - 1, 0, rendered.width() - 1);
    const int y0 = std::clamp(static_cast<int>(std::floor(r.top)) - 1, 0, rendered.height() - 1);
    const int x1 = std::clamp(static_cast<int>(std::ceil(r.right)) + 1, x0, rendered.width() - 1);
    const int y1 = std::clamp(static_cast<int>(std::ceil(r.bottom)) + 1, y0, rendered.height() - 1);
    int darkPixels = 0;
    for (int y = y0; y <= y1; ++y) {
        const uint8_t* row = rendered.data() + static_cast<size_t>(y) * static_cast<size_t>(rendered.stride());
        for (int x = x0; x <= x1; ++x) {
            const uint8_t* px = row + static_cast<size_t>(x) * 4;
            if (px[0] < 128 && px[1] < 128 && px[2] < 128) {
                ++darkPixels;
            }
        }
    }
    if (darkPixels < 10) {
        std::cerr << "[FAIL] search highlight rectangle (" << r.left << "," << r.top << ","
                  << r.right << "," << r.bottom << ") contains almost no glyph ink (darkPixels="
                  << darkPixels << ")\n";
        return false;
    }

    // Also verify cached/fresh PageText hitTest aligns with the highlight center (would fail if text cache wasn't invalidated)
    viewer.getPageText(pageIndex); // requests if invalidated
    if (!waitFor([&]() { return viewer.getPageText(pageIndex) != nullptr; }, 4000)) {
        std::cerr << "[FAIL] PageText did not reload after geometry change\n";
        return false;
    }
    const auto pageText = viewer.getPageText(pageIndex);
    const double cx = (r.left + r.right) / 2.0;
    const double cy = (r.top + r.bottom) / 2.0;
    const int hitIdx = pageText->hitTest(cx, cy);
    if (hitIdx < 0) {
        std::cerr << "[FAIL] PageText hitTest at search highlight center (" << cx << "," << cy
                  << ") missed text (stale text cache?)\n";
        return false;
    }
    const QString fullText = QString::fromStdU16String(pageText->text);
    const int winStart = std::max(0, hitIdx - 8);
    const int winLen = std::min(static_cast<int>(fullText.size()) - winStart, 16);
    if (!fullText.mid(winStart, winLen).contains(expectedSubstring.left(3))) {
        std::cerr << "[FAIL] hit character neighborhood at highlight center did not match expected token\n";
        return false;
    }
    return true;
}

bool testSearchAndSelectionAlignmentAfterCropAndRotation() {
    QTemporaryDir tdir;
    if (!tdir.isValid()) return false;
    const QString path = tdir.filePath(QStringLiteral("search_align.pdf"));
    if (!writeRichCropTestPdf(path)) return false;

    ui::PdfViewerWidget viewer;
    viewer.resize(900, 900);
    viewer.show();
    if (viewer.openDocument(path) != pdf::DocumentError::None) return false;

    int searchCount = 0;
    QObject::connect(&viewer, &ui::PdfViewerWidget::searchFinished, &viewer,
                     [&](bool) { ++searchCount; });
    viewer.findText(QStringLiteral("TARGET_TOKEN"), true);
    if (!waitFor([&]() { return searchCount >= 1; }, 4000)) {
        std::cerr << "[FAIL] initial search timed out\n";
        return false;
    }
    if (!verifyMatchAlignsWithRenderedGlyphs(viewer, 0, QStringLiteral("TARGET_TOKEN"))) {
        return false;
    }
    const pdf::PageCharBox initialRect = viewer.searchMatches()[0].rects[0];

    // Create an active text selection across TARGET_TOKEN before cropping
    const double cx = (initialRect.left + initialRect.right) / 2.0;
    const double cy = (initialRect.top + initialRect.bottom) / 2.0;
    sendMouseDrag(viewer,
                  viewportPointForPage(viewer, 0, QPointF(cx - 25.0, cy)),
                  viewportPointForPage(viewer, 0, QPointF(cx + 25.0, cy)), true);
    if (!viewer.hasSelection()) {
        std::cerr << "[FAIL] failed to establish text selection before crop\n";
        return false;
    }

    // Crop page 0 so top/left shifts dramatically while keeping TARGET_TOKEN visible (user y=500 -> display top=342)
    const int beforeCropSearch = searchCount;
    if (!viewer.cropPage(0, pdf::PageRect{80.0, 440.0, 460.0, 260.0})) {
        std::cerr << "[FAIL] cropPage failed in search alignment test\n";
        return false;
    }
    if (viewer.hasSelection()) {
        std::cerr << "[FAIL] selection was not cleared after crop\n";
        return false;
    }
    if (!waitFor([&]() { return searchCount > beforeCropSearch && !viewer.searchMatches().empty(); }, 4000)) {
        std::cerr << "[FAIL] active search did not re-run after crop\n";
        return false;
    }
    const pdf::PageCharBox croppedRect = viewer.searchMatches()[0].rects[0];
    if (std::abs(croppedRect.left - (initialRect.left - 80.0)) > 2.0 ||
        std::abs(croppedRect.top - (initialRect.top - 260.0)) > 2.0) {
        std::cerr << "[FAIL] search highlight rect did not shift accurately after crop\n";
        return false;
    }
    if (!verifyMatchAlignsWithRenderedGlyphs(viewer, 0, QStringLiteral("TARGET_TOKEN"))) {
        return false;
    }

    // Now rotate CW 90 degrees and verify search & text alignment with rotated pixels
    const int beforeRotateSearch = searchCount;
    if (!viewer.rotatePageClockwise(0)) {
        std::cerr << "[FAIL] rotatePageClockwise failed in search alignment test\n";
        return false;
    }
    if (!waitFor([&]() { return searchCount > beforeRotateSearch && !viewer.searchMatches().empty(); }, 4000)) {
        std::cerr << "[FAIL] active search did not re-run after rotation\n";
        return false;
    }
    if (!verifyMatchAlignsWithRenderedGlyphs(viewer, 0, QStringLiteral("TARGET_TOKEN"))) {
        return false;
    }

    std::cout << "[ok] search highlight and text selection alignment after crop and rotation verified\n";
    return true;
}

bool testThumbnailsAndTileCacheInvalidation() {
    // 1. TileCache::invalidatePage preserves other page tiles while clearing target page, pins, failHistory
    pdf::TileCache cache(4 * 1024 * 1024);
    pdf::TileKey k0{7, 0, 0, 0, 1000, 1000, 0};
    pdf::TileKey k1{7, 1, 0, 0, 1000, 1000, 0};
    cache.put(k0, pdf::PixelBuffer::allocate(16, 16));
    cache.put(k1, pdf::PixelBuffer::allocate(16, 16));
    cache.pin(k0);
    cache.invalidatePage(7, 0);
    if (cache.get(k0).has_value() || !cache.get(k1).has_value() || cache.isPinned(k0)) {
        std::cerr << "[FAIL] TileCache::invalidatePage did not isolate page 0 eviction\n";
        return false;
    }

    // 2. ThumbnailListWidget + OrganizePagesDialog invalidate/re-request on pageGeometryChanged
    QTemporaryDir tdir;
    if (!tdir.isValid()) return false;
    const QString path = tdir.filePath(QStringLiteral("thumbs.pdf"));
    if (!writeRichCropTestPdf(path)) return false;

    ui::PdfViewerWidget viewer;
    viewer.resize(600, 600);
    if (viewer.openDocument(path) != pdf::DocumentError::None) return false;

    ui::ThumbnailListWidget thumbList;
    thumbList.setViewer(&viewer);
    thumbList.setDocument(2, {QStringLiteral("1"), QStringLiteral("2")});
    thumbList.show();
    if (!waitFor([&]() { return thumbList.isThumbnailLoaded(0); }, 4000)) {
        std::cerr << "[FAIL] sidebar thumbnail 0 never loaded initially\n";
        return false;
    }

    ui::OrganizePagesDialog orgDialog(&viewer);
    orgDialog.injectThumbnailForTesting(0, QImage(32, 32, QImage::Format_RGB32));
    if (orgDialog.rawThumbnailCacheSize() != 1) {
        std::cerr << "[FAIL] OrganizePagesDialog did not cache injected thumbnail\n";
        return false;
    }

    bool sidebarClearedOnSignal = false;
    QObject::connect(&viewer, &ui::PdfViewerWidget::pageGeometryChanged, &thumbList,
                     [&](int pageIdx, const pdf::PageGeometry&) {
        if (pageIdx == 0 && !thumbList.isThumbnailLoaded(0)) {
            sidebarClearedOnSignal = true;
        }
    });

    if (!viewer.rotatePageClockwise(0)) return false;
    if (!sidebarClearedOnSignal || orgDialog.rawThumbnailCacheSize() != 0) {
        std::cerr << "[FAIL] pageGeometryChanged did not invalidate sidebar/organize thumbnails\n";
        return false;
    }
    if (!waitFor([&]() { return thumbList.isThumbnailLoaded(0); }, 4000)) {
        std::cerr << "[FAIL] sidebar thumbnail 0 did not reload after rotation\n";
        return false;
    }

    std::cout << "[ok] TileCache::invalidatePage, sidebar thumbnail, and Organize thumbnail invalidation verified\n";
    return true;
}

bool testConflictingStateGuards() {
    QTemporaryDir tdir;
    if (!tdir.isValid()) return false;
    const QString path = tdir.filePath(QStringLiteral("conflicts.pdf"));
    if (!writeRichCropTestPdf(path)) return false;

    ui::PdfViewerWidget viewer;
    viewer.resize(900, 900);
    viewer.show();
    if (viewer.openDocument(path) != pdf::DocumentError::None) return false;

    // 1. Staged redaction marks must refuse rotate/crop/reset/cropMode with clear loadError
    viewer.addStagedRedaction(0, pdf::ipc::RedactRect{20.0, 20.0, 120.0, 120.0});
    int errCount = 0;
    QString firstErr;
    QObject::connect(&viewer, &ui::PdfViewerWidget::loadError, &viewer, [&](const QString& msg) {
        if (errCount == 0) firstErr = msg;
        ++errCount;
    });
    if (viewer.rotatePageClockwise(0) || viewer.rotatePageCounterClockwise(0) ||
        viewer.cropPage(0, pdf::PageRect{50.0, 400.0, 400.0, 50.0}) ||
        viewer.resetPageCrop(0) || (viewer.setCropMode(true), viewer.isCropMode())) {
        std::cerr << "[FAIL] staged redactions did not refuse persistent rotate/crop\n";
        return false;
    }
    if (errCount < 5 || !firstErr.contains(QStringLiteral("redaction"), Qt::CaseInsensitive)) {
        std::cerr << "[FAIL] missing clear refusal message for staged redactions\n";
        return false;
    }
    viewer.clearStagedRedactions();

    // 2. Active in-progress ink stroke must be reset cleanly before rotate/crop
    viewer.setInkDrawingMode(true);
    const QPoint inkStart = viewportPointForPage(viewer, 0, QPointF(150.0, 150.0));
    const QPoint inkMid = viewportPointForPage(viewer, 0, QPointF(210.0, 180.0));
    sendMouseDrag(viewer, inkStart, inkMid, false); // keep stroke active without releasing!
    const size_t cmdsBefore = viewer.editLog().activeCommands().size();
    if (!viewer.rotatePageClockwise(0)) {
        std::cerr << "[FAIL] rotatePageClockwise failed with in-progress ink stroke\n";
        return false;
    }
    QMouseEvent inkRelease(QEvent::MouseButtonRelease, QPointF(inkMid),
                           QPointF(viewer.viewport()->mapToGlobal(inkMid)),
                           Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(viewer.viewport(), &inkRelease);
    pump(20);
    // Only the RotatePage command should have been recorded (no Ink annotation on mouse release)
    if (viewer.editLog().activeCommands().size() != cmdsBefore + 1) {
        std::cerr << "[FAIL] in-progress ink stroke was committed instead of reset during rotation\n";
        return false;
    }
    viewer.setInkDrawingMode(false);

    // 3. Active form field editor must commit/close before rotate/crop
    viewer.requestFormFieldsForPage(0);
    if (!waitFor([&]() { return viewer.cachedFormFields(0) != nullptr && !viewer.cachedFormFields(0)->empty(); }, 4000)) {
        std::cerr << "[FAIL] form field failed to load for conflict test\n";
        return false;
    }
    const auto fieldCopy = (*viewer.cachedFormFields(0))[0];
    viewer.activateFormFieldEditor(0, fieldCopy);
    if (!viewer.hasActiveFormFieldEditor()) {
        std::cerr << "[FAIL] failed to activate form field editor\n";
        return false;
    }
    if (auto* lineEdit = viewer.viewport()->findChild<QLineEdit*>()) {
        lineEdit->setText(QStringLiteral("CommittedBeforeCrop"));
    }
    if (!viewer.cropPage(0, pdf::PageRect{50.0, 500.0, 450.0, 50.0}) || viewer.hasActiveFormFieldEditor()) {
        std::cerr << "[FAIL] active form field editor was not closed/committed before crop\n";
        return false;
    }
    const QString formSavedPath = tdir.filePath(QStringLiteral("form_committed_crop.pdf"));
    if (!viewer.saveDocument(formSavedPath)) return false;
    auto docCheck = pdf::createDocument();
    if (docCheck->loadFromFile(formSavedPath.toStdString()) != pdf::DocumentError::None) return false;
    const auto p0 = docCheck->getPage(0);
    if (!p0) return false;
    const auto formFieldsAfter = p0->listFormFields();
    if (formFieldsAfter.empty() || formFieldsAfter[0].value != QStringLiteral("CommittedBeforeCrop")) {
        std::cerr << "[FAIL] active form edit was lost instead of committed before crop\n";
        return false;
    }

    std::cout << "[ok] conflicting states (redaction refusal, ink stroke reset, form editor commit) verified\n";
    return true;
}

bool testEncryptedAndSignedIncrementalPersistence(const QString& srcPdf) {
    QTemporaryDir tdir;
    if (!tdir.isValid()) return false;
    const QDir rootDir = QFileInfo(srcPdf).dir();

    // 1. Encrypted fixture stays encrypted
    const QString encSrc = rootDir.filePath(QStringLiteral("tests/fixtures/redaction/encrypted_aes256.pdf"));
    if (QFileInfo::exists(encSrc)) {
        const QString encWork = tdir.filePath(QStringLiteral("enc_crop.pdf"));
        if (!copyFixture(encSrc, encWork)) return false;

        ui::PdfViewerWidget viewer;
        viewer.resize(800, 800);
        if (viewer.openDocument(encWork, QStringLiteral("userpw")) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] failed to open encrypted fixture with password\n";
            return false;
        }
        const auto g0 = viewer.layout().getPageLayout(0).geometry;
        if (!viewer.rotatePageClockwise(0) ||
            !viewer.cropPage(0, pdf::PageRect{30.0, g0.displayWidthPoints() - 30.0,
                                              g0.displayHeightPoints() - 30.0, 30.0})) {
            std::cerr << "[FAIL] failed to rotate+crop encrypted PDF\n";
            return false;
        }
        const QString encOut = tdir.filePath(QStringLiteral("enc_crop_out.pdf"));
        if (!viewer.saveDocument(encOut)) {
            std::cerr << "[FAIL] failed to save encrypted PDF after rotate+crop\n";
            return false;
        }
        viewer.closeDocument();

        auto probeNoPw = pdf::createDocument();
        if (probeNoPw->loadFromFile(encOut.toStdString()) != pdf::DocumentError::PasswordRequired) {
            std::cerr << "[FAIL] saved encrypted PDF lost encryption!\n";
            return false;
        }
        auto probePw = pdf::createDocument();
        if (probePw->loadFromFile(encOut.toStdString(), "userpw") != pdf::DocumentError::None ||
            probePw->pageGeometry(0).rotation != 1 || !probePw->pageGeometry(0).hasExplicitCrop) {
            std::cerr << "[FAIL] saved encrypted PDF lost rotated/cropped geometry on password reopen\n";
            return false;
        }
    }

    // 2. Signed fixture uses existing incremental save behavior
    const QString sigSrc = rootDir.filePath(QStringLiteral("tests/fixtures/redaction/signed.pdf"));
    if (QFileInfo::exists(sigSrc)) {
        const QString sigWork = tdir.filePath(QStringLiteral("sig_crop.pdf"));
        if (!copyFixture(sigSrc, sigWork)) return false;
        const QByteArray origSigBytes = readAllBytes(sigWork);

        ui::PdfViewerWidget viewer;
        viewer.resize(800, 800);
        if (viewer.openDocument(sigWork) != pdf::DocumentError::None) return false;
        const auto g0 = viewer.layout().getPageLayout(0).geometry;
        if (!viewer.rotatePageClockwise(0) ||
            !viewer.cropPage(0, pdf::PageRect{30.0, g0.displayWidthPoints() - 30.0,
                                              g0.displayHeightPoints() - 30.0, 30.0}) ||
            !viewer.saveDocument()) {
            std::cerr << "[FAIL] signed PDF incremental rotate+crop+save failed\n";
            return false;
        }
        const QByteArray savedSigBytes = readAllBytes(sigWork);
        if (!savedSigBytes.startsWith(origSigBytes)) {
            std::cerr << "[FAIL] signed PDF save was not incremental\n";
            return false;
        }
    }

    std::cout << "[ok] encrypted stays encrypted and signed keeps incremental save behavior\n";
    return true;
}

bool testLargeInheritedMediaBoxFixture(const QString& srcPdf) {
    const QDir rootDir = QFileInfo(srcPdf).dir();
    const QString largePath = rootDir.filePath(QStringLiteral("tests/fixtures/inherited_mediabox_1000p.pdf"));
    if (!QFileInfo::exists(largePath)) {
        std::cerr << "[FAIL] missing 1,000-page inherited MediaBox fixture: " << largePath.toStdString() << "\n";
        return false;
    }

    ui::PdfViewerWidget viewer;
    viewer.resize(900, 900);
    if (viewer.openDocument(largePath) != pdf::DocumentError::None || viewer.pageCount() != 1000) {
        std::cerr << "[FAIL] viewer failed to open 1,000-page inherited MediaBox fixture\n";
        return false;
    }
    const auto g0 = viewer.layout().getPageLayout(0).geometry;
    const auto g999 = viewer.layout().getPageLayout(999).geometry;
    if (!g0.mediaBoxUnresolved || !g999.mediaBoxUnresolved ||
        std::abs(g0.mediaRight - 540.0) > 0.1 || std::abs(g999.mediaRight - 540.0) > 0.1) {
        std::cerr << "[FAIL] 1,000-page fixture resolved inherited MediaBoxes eagerly at open\n";
        return false;
    }

    // Interactive Crop Mode drag must work on unresolved pages using the visible box before apply.
    viewer.goToPage(499);
    pump(60);
    viewer.setCropMode(true);
    const QPoint pStart = viewportPointForPage(viewer, 499, QPointF(60.0, 80.0));
    const QPoint pEnd = viewportPointForPage(viewer, 499, QPointF(300.0, 340.0));
    QMouseEvent pressEv(QEvent::MouseButtonPress, QPointF(pStart), QPointF(pStart),
                        Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(viewer.viewport(), &pressEv);
    QMouseEvent moveEv(QEvent::MouseMove, QPointF(pEnd), QPointF(pEnd),
                       Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(viewer.viewport(), &moveEv);
    QMouseEvent relEv(QEvent::MouseButtonRelease, QPointF(pEnd), QPointF(pEnd),
                      Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(viewer.viewport(), &relEv);
    if (!viewer.hasPendingCrop() || viewer.pendingCropPage() != 499) {
        std::cerr << "[FAIL] Crop Mode drag failed on unresolved inherited MediaBox page\n";
        return false;
    }
    if (!viewer.applyPendingCrop()) {
        std::cerr << "[FAIL] applying pending crop on unresolved inherited MediaBox page failed\n";
        return false;
    }
    const auto g499After = viewer.layout().getPageLayout(499).geometry;
    if (g499After.mediaBoxUnresolved || std::abs(g499After.mediaRight - 612.0) > 0.1 ||
        !viewer.layout().getPageLayout(0).geometry.mediaBoxUnresolved) {
        std::cerr << "[FAIL] applying crop on page 499 failed per-page lazy MediaBox resolution\n";
        return false;
    }
    if (!viewer.undoEdit()) {
        std::cerr << "[FAIL] undo of lazy-resolved crop failed\n";
        return false;
    }
    const auto g499Undone = viewer.layout().getPageLayout(499).geometry;
    if (std::abs(g499Undone.left - 40.0) > 0.5 || std::abs(g499Undone.top - 700.0) > 0.5) {
        std::cerr << "[FAIL] undo did not restore inherited CropBox [40 50 540 700] on 1000p fixture\n";
        return false;
    }

    // ResetCrop on unresolved page 500 must resolve true MediaBox [0 0 612 792] and expand to it,
    // after which a wider crop [10, 10, 590, 750] (display {10, 782, 590, 42}) validates & succeeds.
    if (!viewer.resetPageCrop(500)) {
        std::cerr << "[FAIL] resetPageCrop failed on unresolved 1000p page 500\n";
        return false;
    }
    const auto g500Reset = viewer.layout().getPageLayout(500).geometry;
    if (g500Reset.mediaBoxUnresolved || std::abs(g500Reset.left - 0.0) > 0.1 ||
        std::abs(g500Reset.right - 612.0) > 0.1 || std::abs(g500Reset.top - 792.0) > 0.1) {
        std::cerr << "[FAIL] resetPageCrop on 1000p page 500 did not expand to true inherited MediaBox [0 0 612 792]\n";
        return false;
    }
    if (!viewer.cropPage(500, pdf::PageRect{10.0, 782.0, 590.0, 42.0}) ||
        viewer.cropPage(500, pdf::PageRect{-5.0, 782.0, 590.0, 42.0})) {
        std::cerr << "[FAIL] cropPage validation against true inherited MediaBox failed on 1000p page 500\n";
        return false;
    }
    const auto g500Wide = viewer.layout().getPageLayout(500).geometry;
    if (std::abs(g500Wide.left - 10.0) > 0.1 || std::abs(g500Wide.right - 590.0) > 0.1 ||
        std::abs(g500Wide.top - 750.0) > 0.1) {
        std::cerr << "[FAIL] expanded crop outside initial CropBox was not applied\n";
        return false;
    }

    std::cout << "[ok] 1,000-page inherited MediaBox lazy open + per-page validation verified\n";
    return true;
}

} // namespace

int main(int argc, char* argv[]) {
    testsupport::IsolatedUserSettings isolatedSettings;
    QApplication app(argc, argv);

    const QString srcPdf = (argc > 1) ? QString::fromLocal8Bit(argv[1]) : QStringLiteral("sample.pdf");

    if (!testUiAndRealWorkerSaveReopen(srcPdf) ||
        !testUiCropModeInteractionAndTextNotice() ||
        !testInheritedAttributesAndUndoDifference() ||
        !testUndoRedoAndCrashReplay() ||
        !testSearchAndSelectionAlignmentAfterCropAndRotation() ||
        !testThumbnailsAndTileCacheInvalidation() ||
        !testConflictingStateGuards() ||
        !testEncryptedAndSignedIncrementalPersistence(srcPdf) ||
        !testLargeInheritedMediaBoxFixture(srcPdf)) {
        return 1;
    }

    std::cout << "[ok] PersistentCropRotationTestSuite passed all end-to-end tests\n";
    return 0;
}

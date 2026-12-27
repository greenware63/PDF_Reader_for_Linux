#include "ui/ColorMode.h"
#include "ui/MainWindow.h"
#include "ui/OrganizePagesDialog.h"
#include "ui/PdfViewerWidget.h"
#include "ui/SignaturesPanelWidget.h"
#include "layout/DocumentLayout.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QColor>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QFont>
#include <QListWidget>
#include <QPageSize>
#include <QPainter>
#include <QPdfWriter>
#include <QPixmap>
#include <QPushButton>
#include <QRectF>
#include <QSettings>
#include <QStandardPaths>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QThread>
#include <iostream>
#include <vector>

namespace {

template <typename Pred>
bool waitUntil(Pred&& predicate, int timeoutMs = 8000) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (predicate()) {
            return true;
        }
        QThread::msleep(10);
    }
    return predicate();
}

void pumpFor(int ms) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(10);
    }
}

bool saveWidgetPng(QWidget* widget, const QString& path) {
    widget->repaint();
    pumpFor(80);
    const QPixmap pixmap = widget->grab();
    if (pixmap.isNull()) {
        std::cerr << "ERROR: grabbed null pixmap for " << path.toStdString() << std::endl;
        return false;
    }
    if (!pixmap.save(path, "PNG")) {
        std::cerr << "ERROR: failed to save PNG: " << path.toStdString() << std::endl;
        return false;
    }
    return true;
}

bool createShowcasePdf(const QString& outputPath) {
    QPdfWriter writer(outputPath);
    writer.setPageSize(QPageSize(QPageSize::A4));
    writer.setResolution(150);
    writer.setTitle(QStringLiteral("Architecture Overview"));

    QPainter p(&writer);
    if (!p.isActive()) {
        return false;
    }

    const int w = writer.width();
    const int h = writer.height();

    struct PageSpec {
        QString title;
        QString subtitle;
        QColor accent;
        QStringList bullets;
    };
    const std::vector<PageSpec> pages = {
        {
            QStringLiteral("PDF Reader Workstation"),
            QStringLiteral("Process-Isolated Native Linux PDF Viewer"),
            QColor(26, 115, 232),
            {
                QStringLiteral("1. Sandboxed Worker Process (Landlock + Seccomp BPF)"),
                QStringLiteral("2. Shared-Memory Tile Pipeline (shm_open + pread)"),
                QStringLiteral("3. Persistent Single-Page Rotate & Crop with EditLog Replay"),
                QStringLiteral("4. Incremental Byte-Prefix Saving and Atomic QSaveFile Commit"),
            },
        },
        {
            QStringLiteral("Document Organization & Split"),
            QStringLiteral("Non-Destructive Reorder, Rotate, Merge, and Split"),
            QColor(15, 157, 88),
            {
                QStringLiteral("- Delete, reorder, and rotate pages cleanly before saving"),
                QStringLiteral("- Insert and merge pages from up to eight secondary PDFs"),
                QStringLiteral("- Split documents by explicit ranges or every-N pages"),
                QStringLiteral("- Atomic staging and portal-compatible copy fallback"),
            },
        },
        {
            QStringLiteral("Annotations & AcroForms"),
            QStringLiteral("Markup, Vector Notes, Shapes, Freehand Ink, and Form Filling"),
            QColor(244, 180, 0),
            {
                QStringLiteral("- Highlights, underlines, strikeouts, and squiggly markups"),
                QStringLiteral("- Sticky notes, rectangles, circles, stamps, and vector FreeText"),
                QStringLiteral("- Synthesized appearance streams (/AP) and flattened export"),
            },
        },
        {
            QStringLiteral("Burn-In Raster Redaction"),
            QStringLiteral("Permanent Sanitization of Sensitive Text and Metadata"),
            QColor(219, 68, 55),
            {
                QStringLiteral("- Reconstructs image-only pages to strip hidden text operators"),
                QStringLiteral("- Clears document metadata, outlines, and embedded fonts"),
                QStringLiteral("- Cross-engine verified against qpdf, Poppler, and MuPDF"),
            },
        },
    };

    for (size_t i = 0; i < pages.size(); ++i) {
        if (i > 0 && !writer.newPage()) {
            return false;
        }
        const PageSpec& spec = pages[i];

        p.fillRect(0, 0, w, 170, spec.accent);
        p.setPen(Qt::white);
        p.setFont(QFont(QStringLiteral("Sans"), 22, QFont::Bold));
        p.drawText(QRect(75, 36, w - 150, 60), Qt::AlignLeft | Qt::AlignVCenter, spec.title);
        p.setFont(QFont(QStringLiteral("Sans"), 12));
        p.drawText(QRect(75, 96, w - 150, 44), Qt::AlignLeft | Qt::AlignVCenter, spec.subtitle);

        p.setPen(QColor(35, 41, 49));
        p.setFont(QFont(QStringLiteral("Sans"), 15, QFont::Bold));
        p.drawText(QRect(75, 220, w - 150, 45), Qt::AlignLeft | Qt::AlignVCenter,
                   QStringLiteral("Key Capabilities"));

        p.setPen(QColor(60, 64, 67));
        p.setFont(QFont(QStringLiteral("Sans"), 12));
        int y = 290;
        for (const QString& line : spec.bullets) {
            p.drawText(QRect(85, y, w - 170, 56), Qt::AlignLeft | Qt::AlignVCenter | Qt::TextWordWrap, line);
            y += 66;
        }

        p.setPen(QPen(spec.accent, 3));
        p.setBrush(QColor(spec.accent.red(), spec.accent.green(), spec.accent.blue(), 20));
        p.drawRoundedRect(QRect(75, y + 40, w - 150, 260), 12, 12);

        p.setPen(QColor(120, 125, 130));
        p.setFont(QFont(QStringLiteral("Sans"), 10));
        p.drawText(QRect(75, h - 90, w - 150, 40), Qt::AlignRight | Qt::AlignVCenter,
                   QStringLiteral("Page %1 of %2").arg(i + 1).arg(pages.size()));
    }
    p.end();
    return true;
}

} // namespace

int main(int argc, char* argv[]) {
    QStandardPaths::setTestModeEnabled(true);
    QApplication app(argc, argv);
    app.setApplicationName("PDF Reader Workstation");
    app.setOrganizationName("PDFReader");

    QSettings settings(QStringLiteral("PDFReader"), QStringLiteral("PDF Reader Workstation"));
    settings.clear();
    settings.sync();

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Render deterministic UI screenshots offscreen."));
    parser.addHelpOption();
    QCommandLineOption outDirOpt(
        QStringList{QStringLiteral("o"), QStringLiteral("out-dir")},
        QStringLiteral("Output directory for PNG screenshots."),
        QStringLiteral("dir"),
        QStringLiteral("docs/screenshots"));
    QCommandLineOption sampleOpt(
        QStringList{QStringLiteral("f"), QStringLiteral("sample")},
        QStringLiteral("Path to sample PDF fixture for annotation view."),
        QStringLiteral("path"),
        QStringLiteral("sample.pdf"));
    QCommandLineOption sigDirOpt(
        QStringList{QStringLiteral("s"), QStringLiteral("sig-dir")},
        QStringLiteral("Path to signature fixtures directory for signatures screenshot."),
        QStringLiteral("dir"),
        QStringLiteral("tests/fixtures/signatures"));
    parser.addOption(outDirOpt);
    parser.addOption(sampleOpt);
    parser.addOption(sigDirOpt);
    parser.process(app);

    const QString outDirPath = QFileInfo(parser.value(outDirOpt)).absoluteFilePath();
    const QString samplePath = QFileInfo(parser.value(sampleOpt)).absoluteFilePath();
    const QString sigDirPath = QFileInfo(parser.value(sigDirOpt)).absoluteFilePath();
    if (!QFileInfo::exists(samplePath)) {
        std::cerr << "ERROR: sample PDF does not exist: " << samplePath.toStdString() << std::endl;
        return 1;
    }

    QTemporaryDir tempDir;
    if (!tempDir.isValid()) {
        std::cerr << "ERROR: failed to create temporary directory" << std::endl;
        return 1;
    }
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, tempDir.path());
    const QString showcasePath = tempDir.filePath(QStringLiteral("architecture_overview.pdf"));
    if (!createShowcasePdf(showcasePath)) {
        std::cerr << "ERROR: failed to generate showcase PDF" << std::endl;
        return 1;
    }

    QDir outDir(outDirPath);
    if (!outDir.mkpath(QStringLiteral("."))) {
        std::cerr << "ERROR: failed to create output directory: " << outDirPath.toStdString() << std::endl;
        return 1;
    }

    ui::MainWindow window;
    window.setColorMode(ui::ColorMode::Normal);
    window.setViewMode(layout::ViewMode::Continuous);
    window.resize(1200, 820);
    window.show();
    pumpFor(100);

    ui::PdfViewerWidget* viewer = window.currentViewer();
    if (!viewer) {
        std::cerr << "ERROR: MainWindow has no initial viewer tab" << std::endl;
        return 1;
    }

    int sidebarThumbCount = 0;
    QObject::connect(viewer, &ui::PdfViewerWidget::thumbnailReady, &app, [&](int, const QImage&) {
        ++sidebarThumbCount;
    });

    if (viewer->openDocument(showcasePath) != pdf::DocumentError::None) {
        std::cerr << "ERROR: failed to open showcase PDF" << std::endl;
        return 1;
    }

    // 1. Document view with sidebar open and rendered page thumbnails
    if (window.sidebarDock()) {
        window.sidebarDock()->show();
    }
    if (window.sidebarTabs() && window.thumbnailWidget()) {
        window.sidebarTabs()->setCurrentWidget(window.thumbnailWidget());
    }
    pumpFor(80);
    viewer->zoomFitWidth();
    viewer->goToPage(0);
    const int expectedThumbs = qMin(4, viewer->pageCount());
    waitUntil([&]() {
        return sidebarThumbCount >= expectedThumbs && viewer->inFlightCount() == 0;
    }, 8000);
    viewer->waitForRendering();
    pumpFor(150);

    if (!saveWidgetPng(&window, outDir.filePath(QStringLiteral("viewer-sidebar.png")))) {
        return 1;
    }

    // 2. Organize Pages dialog with thumbnails, selection, rotation, and imported source
    int organizeThumbCount = 0;
    QObject::connect(viewer, &ui::PdfViewerWidget::organizeThumbnailReady, &app, [&](int, const QImage&) {
        ++organizeThumbCount;
    });
    {
        ui::OrganizePagesDialog dialog(viewer, &window);
        dialog.resize(780, 560);
        dialog.show();
        waitUntil([&]() {
            return organizeThumbCount >= viewer->pageCount();
        }, 8000);

        dialog.insertSecondaryPagesForTesting(
            samplePath, samplePath, QStringLiteral("sample.pdf"), 1, 0, 0, viewer->pageCount());

        for (QListWidget* candidate : dialog.findChildren<QListWidget*>()) {
            if (candidate->selectionMode() != QAbstractItemView::NoSelection && candidate->count() > 1) {
                candidate->setCurrentRow(1);
                break;
            }
        }
        for (QPushButton* btn : dialog.findChildren<QPushButton*>()) {
            if (btn->text().contains(QStringLiteral("Right"), Qt::CaseInsensitive)) {
                btn->click();
                break;
            }
        }
        pumpFor(150);
        if (!saveWidgetPng(&dialog, outDir.filePath(QStringLiteral("organize-pages.png")))) {
            return 1;
        }
        dialog.close();
    }

    // 3. Annotation tools in use on A4 sample.pdf
    if (window.sidebarDock()) {
        window.sidebarDock()->hide();
    }
    if (viewer->openDocument(samplePath) != pdf::DocumentError::None) {
        std::cerr << "ERROR: failed to open sample PDF" << std::endl;
        return 1;
    }
    viewer->zoomFitPage();
    viewer->waitForRendering();

    // All coordinates are A4 PDF user space points (595 x 842, origin bottom-left)
    viewer->addSquareAnnotation(0, QRectF(56.0, 595.0, 225.0, 74.0), 0xFFD93025, 2.5);
    viewer->addCircleAnnotation(0, QRectF(330.0, 585.0, 118.0, 88.0), 0xFF1A73E8, 2.5);
    viewer->addFreeTextAnnotation(0, QRectF(56.0, 495.0, 255.0, 48.0),
                                  QStringLiteral("Review note: vector FreeText callout"), 0xFF1F2937, 13.0);
    viewer->addTextAnnotation(0, 488.0, 655.0,
                              QStringLiteral("Sticky note: verify margin alignment."), 0xFFFBC02D);
    viewer->addStampAnnotation(0, QRectF(330.0, 705.0, 175.0, 46.0), QStringLiteral("APPROVED"), 0xFF0F9D58);
    std::vector<std::vector<pdf::AnnotationPoint>> inkStrokes{
        {{325.0, 520.0}, {360.0, 542.0}, {398.0, 512.0}, {438.0, 538.0}, {482.0, 518.0}},
    };
    viewer->addInkAnnotation(0, inkStrokes, 0xFF0F9D58, 3.0);
    viewer->setInkDrawingMode(true);
    viewer->waitForRendering();
    pumpFor(200);

    if (!saveWidgetPng(&window, outDir.filePath(QStringLiteral("annotations.png")))) {
        return 1;
    }

    viewer->setInkDrawingMode(false);
    while (viewer->editLog().canUndo()) {
        viewer->undoEdit();
    }

    // 4. Signatures panel with verified multi-signature PDF, expanded details, and status-bar badge
    const QString signedPdfPath = QDir(sigDirPath).filePath(QStringLiteral("13_two_sequential_sigs.pdf"));
    const QString rootCaPath = QDir(sigDirPath).filePath(QStringLiteral("root.crt"));
    if (QFileInfo::exists(signedPdfPath) && QFileInfo::exists(rootCaPath)) {
        qputenv("SSL_CERT_FILE", rootCaPath.toUtf8());
        window.setSignatureVerificationEnabled(true);
        if (viewer->openDocument(signedPdfPath) != pdf::DocumentError::None) {
            std::cerr << "ERROR: failed to open signed PDF: " << signedPdfPath.toStdString() << std::endl;
            return 1;
        }
        const bool verified = waitUntil([&]() {
            return viewer->signatureReport().status == ui::SignatureReportStatus::Completed;
        }, 12000);
        if (!verified) {
            std::cerr << "ERROR: timed out waiting for signature verification in screenshot tool" << std::endl;
            return 1;
        }
        window.showSignaturesPanel();
        if (window.sidebarDock()) {
            window.resizeDocks({window.sidebarDock()}, {380}, Qt::Horizontal);
        }
        if (auto* panel = window.signaturesPanel()) {
            if (auto* toggle0 = panel->findChild<QPushButton*>(QStringLiteral("SignatureDetailsToggle_0"))) {
                if (!toggle0->isChecked()) {
                    toggle0->click();
                }
            }
        }
        viewer->zoomFitWidth();
        viewer->waitForRendering();
        pumpFor(200);
        if (!saveWidgetPng(&window, outDir.filePath(QStringLiteral("signatures.png")))) {
            return 1;
        }
    }

    viewer->closeDocument();
    return 0;
}

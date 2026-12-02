#include "TestIsolation.h"
#include "ui/MainWindow.h"
#include "ui/PageOrganizePlan.h"
#include "ui/PageSplitPlan.h"
#include "ui/OrganizePagesDialog.h"
#include "ui/SplitPagesDialog.h"
#include "ui/SecondaryDocumentProbe.h"
#include "ipc/WorkerClient.h"

#include <QApplication>
#include <QCloseEvent>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QListWidget>
#include <QProcess>
#include <QPushButton>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QComboBox>
#include <QLineEdit>
#include <QListWidget>
#include <QDialogButtonBox>
#include <QSpinBox>

#include <cmath>
#include <iostream>
#include <string>
#include <system_error>
#include <sys/stat.h>

template <typename W>
concept HasConsentPromptSetter = requires(W& w) { w.setOrganizeConsentPromptForTesting({}); };

template <typename W>
concept HasBeforeValidationHookSetter = requires(W& w) { w.setOrganizeBeforeValidationHookForTesting({}); };

#ifdef PDF_WORKER_TEST_HOOKS
static_assert(HasConsentPromptSetter<ui::MainWindow>,
              "setOrganizeConsentPromptForTesting must exist when PDF_WORKER_TEST_HOOKS is defined");
static_assert(HasBeforeValidationHookSetter<ui::MainWindow>,
              "setOrganizeBeforeValidationHookForTesting must exist when PDF_WORKER_TEST_HOOKS is defined");
#else
static_assert(!HasConsentPromptSetter<ui::MainWindow>,
              "setOrganizeConsentPromptForTesting must be compiled out of Shipping builds");
static_assert(!HasBeforeValidationHookSetter<ui::MainWindow>,
              "setOrganizeBeforeValidationHookForTesting must be compiled out of Shipping builds");
#endif

namespace {

bool waitForLoaded(ui::PdfViewerWidget* viewer, int timeoutMs = 10000) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        if (viewer->isDocumentOpen() && viewer->pageCount() > 0) {
            return true;
        }
    }
    return false;
}

QByteArray fileSha256(const QString& path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QCryptographicHash::hash(f.readAll(), QCryptographicHash::Sha256);
}

bool writeMarkedPdf(const QString& path, int pageCount) {
    if (pageCount <= 0) return false;
    const int objectCount = 3 + pageCount * 2;
    QByteArray bytes("%PDF-1.4\n");
    std::vector<qint64> offsets(static_cast<size_t>(objectCount + 1), 0);
    auto addObject = [&](int objectId, const QByteArray& body) {
        offsets[static_cast<size_t>(objectId)] = bytes.size();
        bytes += QByteArray::number(objectId) + " 0 obj\n" + body + "\nendobj\n";
    };

    QByteArray kids;
    for (int page = 0; page < pageCount; ++page) {
        kids += QByteArray::number(4 + page * 2) + " 0 R ";
    }
    addObject(1, "<< /Type /Catalog /Pages 2 0 R >>");
    addObject(2, "<< /Type /Pages /Count " + QByteArray::number(pageCount) + " /Kids [ " + kids + "] >>");
    addObject(3, "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    for (int page = 0; page < pageCount; ++page) {
        const int pageObject = 4 + page * 2;
        const int contentObject = pageObject + 1;
        addObject(pageObject,
                  "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
                  "/Resources << /Font << /F1 3 0 R >> >> /Contents " +
                  QByteArray::number(contentObject) + " 0 R >>");
        const QByteArray content = "BT /F1 24 Tf 72 720 Td (MARKER_PAGE_" +
                                   QByteArray::number(page + 1) + ") Tj ET\n";
        addObject(contentObject, "<< /Length " + QByteArray::number(content.size()) +
                                " >>\nstream\n" + content + "endstream");
    }

    const qint64 xrefOffset = bytes.size();
    bytes += "xref\n0 " + QByteArray::number(objectCount + 1) + "\n0000000000 65535 f \n";
    for (int objectId = 1; objectId <= objectCount; ++objectId) {
        bytes += QByteArray::number(offsets[static_cast<size_t>(objectId)]).rightJustified(10, '0') + " 00000 n \n";
    }
    bytes += "trailer\n<< /Size " + QByteArray::number(objectCount + 1) +
             " /Root 1 0 R >>\nstartxref\n" + QByteArray::number(xrefOffset) + "\n%%EOF\n";

    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

int testSplitPlan() {
    std::cout << "[1b] Testing GUI-free split ranges, every-N, cap, and names..." << std::endl;
    ui::PageSplitPlan plan;
    std::string error;
    if (!ui::PageSplitPlan::parseRanges("1-2, 3, 4-5", 5, plan, &error) ||
        plan.parts().size() != 3 || plan.parts()[0].firstPage != 0 || plan.parts()[0].lastPage != 1 ||
        plan.parts()[1].firstPage != 2 || plan.parts()[1].lastPage != 2 ||
        plan.parts()[2].firstPage != 3 || plan.parts()[2].lastPage != 4) {
        std::cerr << "[FAIL] Valid split range list parsed incorrectly: " << error << std::endl;
        return 1;
    }

    const std::vector<std::string> invalidRanges = {
        "", "1,,2", ",1", "1,", "word", "1-2-3", "3-1", "0", "6", "01-02,1-2"
    };
    for (const auto& invalid : invalidRanges) {
        error.clear();
        if (ui::PageSplitPlan::parseRanges(invalid, 5, plan, &error) || error.empty() || !plan.empty()) {
            std::cerr << "[FAIL] Invalid split range was accepted or lacked an error: " << invalid << std::endl;
            return 1;
        }
    }

    if (!ui::PageSplitPlan::everyNPages(5, 2, plan, &error) || plan.parts().size() != 3 ||
        plan.parts()[0].pageCount() != 2 || plan.parts()[1].pageCount() != 2 ||
        plan.parts()[2].firstPage != 4 || plan.parts()[2].lastPage != 4) {
        std::cerr << "[FAIL] Every-N split dropped or mis-sized the remainder page" << std::endl;
        return 1;
    }
    if (ui::PageSplitPlan::everyNPages(501, 1, plan, &error) || error.find("500") == std::string::npos) {
        std::cerr << "[FAIL] Every-N split did not enforce the 500-part cap" << std::endl;
        return 1;
    }

    std::string tooManyRanges;
    for (int page = 1; page <= 501; ++page) {
        if (!tooManyRanges.empty()) tooManyRanges += ',';
        tooManyRanges += std::to_string(page);
    }
    if (ui::PageSplitPlan::parseRanges(tooManyRanges, 501, plan, &error) ||
        error.find("500") == std::string::npos) {
        std::cerr << "[FAIL] Range parser did not enforce the 500-part cap" << std::endl;
        return 1;
    }

    if (ui::PageSplitPlan::fileName("report", 3, 1, {0, 1}) != "report_part01_p1-2.pdf" ||
        ui::PageSplitPlan::fileName("report", 500, 500, {998, 999}) != "report_part500_p999-1000.pdf" ||
        ui::PageSplitPlan::sanitizeBaseName("a/b\\c\n") != "a_b_c_" ||
        ui::PageSplitPlan::fileName("../bad", 2, 2, {2, 2}).find('/') != std::string::npos) {
        std::cerr << "[FAIL] Split output naming, zero-padding, or base-name sanitizing was incorrect" << std::endl;
        return 1;
    }
    return 0;
}

int testPlanModel() {
    std::cout << "[1] Testing PageOrganizePlan model & invariants..." << std::endl;
    ui::PageOrganizePlan plan(4);
    if (plan.count() != 4 || !plan.isUnchanged() || plan.empty()) {
        std::cerr << "[FAIL] Initial PageOrganizePlan state wrong" << std::endl;
        return 1;
    }

    // Rotate CW and CCW (mod 360)
    if (!plan.rotateClockwise(0) || plan.pageSpecs()[0].rotationDegrees != 90 ||
        !plan.rotateClockwise(0) || plan.pageSpecs()[0].rotationDegrees != 180 ||
        !plan.rotateCounterClockwise(0) || plan.pageSpecs()[0].rotationDegrees != 90 ||
        !plan.rotateCounterClockwise(0) || plan.pageSpecs()[0].rotationDegrees != 0 ||
        !plan.rotateCounterClockwise(0) || plan.pageSpecs()[0].rotationDegrees != 270) {
        std::cerr << "[FAIL] Rotation CW/CCW arithmetic failed" << std::endl;
        return 1;
    }
    if (plan.isUnchanged()) {
        std::cerr << "[FAIL] Plan should not report unchanged after rotation" << std::endl;
        return 1;
    }

    // Move
    if (!plan.move(2, 0) || plan.pageSpecs()[0].sourceIndex != 2) {
        std::cerr << "[FAIL] move(2, 0) failed" << std::endl;
        return 1;
    }

    // Delete & restore
    if (!plan.deleteAt(1) || plan.count() != 3 || plan.containsSourcePage(0)) {
        std::cerr << "[FAIL] deleteAt(1) failed" << std::endl;
        return 1;
    }
    if (!plan.restore(0) || plan.count() != 4 || !plan.containsSourcePage(0)) {
        std::cerr << "[FAIL] restore(0) failed" << std::endl;
        return 1;
    }

    // Never-empty invariant
    if (plan.deletePositions({0, 1, 2, 3}) || plan.count() != 4) {
        std::cerr << "[FAIL] deletePositions allowed emptying the plan" << std::endl;
        return 1;
    }
    if (!plan.deletePositions({1, 2, 3}) || plan.count() != 1) {
        std::cerr << "[FAIL] deletePositions(1,2,3) failed" << std::endl;
        return 1;
    }
    if (plan.deleteAt(0) || plan.count() != 1) {
        std::cerr << "[FAIL] deleteAt(0) allowed emptying the last page" << std::endl;
        return 1;
    }

    // Reset
    plan.reset();
    if (!plan.isUnchanged() || plan.count() != 4) {
        std::cerr << "[FAIL] reset() did not restore initial state" << std::endl;
        return 1;
    }

    // Combined edits PageSpec output
    plan.deleteAt(1);          // [0, 2, 3]
    plan.move(1, 0);           // [2, 0, 3]
    plan.rotateClockwise(0);   // 2 -> 90
    plan.rotateCounterClockwise(2); // 3 -> 270
    const auto& specs = plan.pageSpecs();
    if (specs.size() != 3 ||
        specs[0].sourceIndex != 2 || specs[0].rotationDegrees != 90 ||
        specs[1].sourceIndex != 0 || specs[1].rotationDegrees != 0 ||
        specs[2].sourceIndex != 3 || specs[2].rotationDegrees != 270) {
        std::cerr << "[FAIL] Combined edits produced wrong PageSpec output" << std::endl;
        return 1;
    }

    // Reject duplicate / bad permutation in reorderBySourceIndices
    if (plan.reorderBySourceIndices({2, 2, 3}) || plan.reorderBySourceIndices({2, 0})) {
        std::cerr << "[FAIL] reorderBySourceIndices accepted invalid permutation" << std::endl;
        return 1;
    }

    ui::PageOrganizePlan importedPlan(3);
    const int firstSource = importedPlan.addSecondarySource("/first.pdf", "/canonical/first.pdf", "first.pdf", 3);
    const int secondSource = importedPlan.addSecondarySource("/second.pdf", "/canonical/second.pdf", "second.pdf", 2);
    if (firstSource != 1 || secondSource != 2 || !importedPlan.isUnchanged()) {
        std::cerr << "[FAIL] Imported sources did not receive stable one-based source IDs" << std::endl;
        return 1;
    }
    if (importedPlan.addSecondarySource("/alias.pdf", "/canonical/first.pdf", "alias.pdf", 1) != 0 ||
        importedPlan.secondarySources().size() != 2) {
        std::cerr << "[FAIL] Canonically duplicate secondary path was accepted" << std::endl;
        return 1;
    }
    if (!importedPlan.insertPages(1, firstSource, {0, 2}) ||
        !importedPlan.insertPages(importedPlan.count(), secondSource, {0}) ||
        importedPlan.count() != 6 || importedPlan.isUnchanged()) {
        std::cerr << "[FAIL] Valid insertPages failed or imports were ignored by isUnchanged" << std::endl;
        return 1;
    }
    if (importedPlan.pageSpecs()[1].sourceId != firstSource ||
        importedPlan.pageSpecs()[2].sourceId != firstSource ||
        importedPlan.pageSpecs()[5].sourceId != secondSource) {
        std::cerr << "[FAIL] insertPages mapped sourceId to the wrong descriptor slot" << std::endl;
        return 1;
    }
    if (importedPlan.insertPages(0, firstSource, {0}) || importedPlan.count() != 6) {
        std::cerr << "[FAIL] insertPages accepted a duplicate (sourceId, sourceIndex) pair" << std::endl;
        return 1;
    }
    if (importedPlan.reorderBySourcePairs({{firstSource, 2}, {0, 0}, {firstSource, 2},
                                           {0, 1}, {0, 2}, {secondSource, 0}}) ||
        importedPlan.pageSpecs()[0].sourceId != 0 || importedPlan.pageSpecs()[0].sourceIndex != 0) {
        std::cerr << "[FAIL] reorderBySourcePairs accepted a non-permutation or corrupted the plan" << std::endl;
        return 1;
    }
    if (!importedPlan.reorderBySourcePairs({{0, 0}, {firstSource, 2}, {firstSource, 0},
                                            {0, 1}, {0, 2}, {secondSource, 0}})) {
        std::cerr << "[FAIL] reorderBySourcePairs rejected a valid mixed-source permutation" << std::endl;
        return 1;
    }
    if (!importedPlan.move(1, 0) || !importedPlan.rotateClockwise(0) ||
        importedPlan.pageSpecs()[0].sourceId != firstSource ||
        importedPlan.pageSpecs()[0].rotationDegrees != 90) {
        std::cerr << "[FAIL] Move or rotation did not operate on an imported entry" << std::endl;
        return 1;
    }
    if (!importedPlan.deleteAt(0) || importedPlan.pageSpecs()[0].sourceId != 0 ||
        importedPlan.secondarySources().size() != 2) {
        std::cerr << "[FAIL] Deleting an imported entry corrupted primary pages or live sources" << std::endl;
        return 1;
    }

    ui::PageOrganizePlan importedOnlyPlan(1);
    const int onlySource = importedOnlyPlan.addSecondarySource("/only.pdf", "/only.pdf", "only.pdf", 1);
    if (!importedOnlyPlan.insertPages(1, onlySource, {0}) || !importedOnlyPlan.deleteAt(0) ||
        importedOnlyPlan.count() != 1 || importedOnlyPlan.pageSpecs()[0].sourceId != onlySource ||
        importedOnlyPlan.isUnchanged()) {
        std::cerr << "[FAIL] Imported-only plan was reported unchanged" << std::endl;
        return 1;
    }
    if (!importedOnlyPlan.restore(0) || importedOnlyPlan.pageSpecs()[0].sourceId != 0) {
        std::cerr << "[FAIL] Deleting every primary page after insertion or restoring a primary page failed" << std::endl;
        return 1;
    }

    importedPlan.reset();
    if (!importedPlan.isUnchanged() || importedPlan.count() != 3 ||
        !importedPlan.secondarySources().empty()) {
        std::cerr << "[FAIL] reset did not drop imports and restore primary pages" << std::endl;
        return 1;
    }

    ui::PageOrganizePlan sourceLimitPlan(1);
    for (int i = 0; i < static_cast<int>(pdf::kMaxSecondarySources); ++i) {
        const auto path = std::string("/source-") + std::to_string(i) + ".pdf";
        if (sourceLimitPlan.addSecondarySource(path, path, path, 1) != i + 1) {
            std::cerr << "[FAIL] Secondary source was rejected before the 8-source cap" << std::endl;
            return 1;
        }
    }
    if (sourceLimitPlan.addSecondarySource("/ninth.pdf", "/ninth.pdf", "ninth.pdf", 1) != 0) {
        std::cerr << "[FAIL] PageOrganizePlan accepted a ninth secondary source" << std::endl;
        return 1;
    }

    ui::PageOrganizePlan pageLimitPlan(static_cast<int>(pdf::kMaxOrganizedPages));
    if (!pageLimitPlan.deleteAt(0)) {
        std::cerr << "[FAIL] Could not free an output slot for the page limit test" << std::endl;
        return 1;
    }
    const int pageLimitSource = pageLimitPlan.addSecondarySource("/limit.pdf", "/limit.pdf", "limit.pdf", 2);
    if (pageLimitPlan.insertPages(pageLimitPlan.count(), pageLimitSource, {0, 1}) ||
        pageLimitPlan.count() != static_cast<int>(pdf::kMaxOrganizedPages) - 1 ||
        !pageLimitPlan.insertPages(pageLimitPlan.count(), pageLimitSource, {0}) ||
        pageLimitPlan.count() != static_cast<int>(pdf::kMaxOrganizedPages)) {
        std::cerr << "[FAIL] insertPages exceeded kMaxOrganizedPages or rejected available capacity" << std::endl;
        return 1;
    }
    return 0;
}

int testSecondaryProbe(const QString& validPdf, const QString& encryptedPdf) {
    QTemporaryDir tempDir;
    if (!tempDir.isValid()) {
        std::cerr << "[FAIL] Could not create secondary probe test directory" << std::endl;
        return 1;
    }

    const QString corruptPath = tempDir.filePath(QStringLiteral("corrupt.pdf"));
    QFile corruptFile(corruptPath);
    if (!corruptFile.open(QIODevice::WriteOnly) || corruptFile.write("not a PDF") != 9) {
        std::cerr << "[FAIL] Could not create corrupt probe fixture" << std::endl;
        return 1;
    }
    corruptFile.close();

    const QString oversizedPath = tempDir.filePath(QStringLiteral("oversized.pdf"));
    QFile oversizedFile(oversizedPath);
    if (!oversizedFile.open(QIODevice::WriteOnly) ||
        !oversizedFile.resize(static_cast<qint64>(pdf::kMaxSecondaryFileBytes) + 1)) {
        std::cerr << "[FAIL] Could not create sparse oversized probe fixture" << std::endl;
        return 1;
    }
    oversizedFile.close();

    const QString missingPath = tempDir.filePath(QStringLiteral("missing.pdf"));
    const QString directoryPath = tempDir.path();

    const QString emptyPassEncPath = tempDir.filePath(QStringLiteral("empty_pass_enc.pdf"));
    {
        QProcess qpdf;
        qpdf.start(QStringLiteral("qpdf"),
                   {QStringLiteral("--encrypt"), QString(), QStringLiteral("owner"), QStringLiteral("256"),
                    QStringLiteral("--"), validPdf, emptyPassEncPath});
        if (!qpdf.waitForFinished(10000) || qpdf.exitStatus() != QProcess::NormalExit ||
            qpdf.exitCode() != 0 || !QFileInfo::exists(emptyPassEncPath)) {
            std::cerr << "[FAIL] Could not generate empty-password encrypted PDF via qpdf" << std::endl;
            return 1;
        }
    }

    const std::vector<std::pair<QString, ui::SecondaryDocumentProbe::Status>> cases = {
        {missingPath, ui::SecondaryDocumentProbe::Status::NotFound},
        {directoryPath, ui::SecondaryDocumentProbe::Status::NotRegularFile},
        {oversizedPath, ui::SecondaryDocumentProbe::Status::TooLarge},
        {corruptPath, ui::SecondaryDocumentProbe::Status::Invalid},
        {encryptedPdf, ui::SecondaryDocumentProbe::Status::Encrypted},
        {emptyPassEncPath, ui::SecondaryDocumentProbe::Status::Encrypted}
    };

    for (const auto& [path, expectedStatus] : cases) {
        const qsizetype beforeFdCount = QDir(QStringLiteral("/proc/self/fd"))
                                     .entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size();
        const auto result = ui::SecondaryDocumentProbe::probe(path);
        const qsizetype afterFdCount = QDir(QStringLiteral("/proc/self/fd"))
                                    .entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size();
        if (result.status != expectedStatus || !result.workerStopped ||
            (beforeFdCount > 0 && afterFdCount != beforeFdCount)) {
            std::cerr << "[FAIL] Secondary probe returned the wrong status or leaked a descriptor for "
                      << path.toStdString() << std::endl;
            return 1;
        }
    }

    const qsizetype beforeFdCount = QDir(QStringLiteral("/proc/self/fd"))
                                 .entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size();
    const auto validResult = ui::SecondaryDocumentProbe::probe(validPdf);
    const qsizetype afterFdCount = QDir(QStringLiteral("/proc/self/fd"))
                                .entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size();
    if (validResult.status != ui::SecondaryDocumentProbe::Status::Ok || validResult.pageCount != 3 ||
        !validResult.workerStopped || (beforeFdCount > 0 && afterFdCount != beforeFdCount)) {
        std::cerr << "[FAIL] Valid secondary probe did not return 3 pages with clean worker/fd teardown" << std::endl;
        return 1;
    }
    return 0;
}

int testSplitFlow(const QString& signedPdf) {
    static_cast<void>(signedPdf);
    std::cout << "[2b] Testing split dialog preview, real-worker outputs, conflicts, rollback, and busy scope..." << std::endl;
    QTemporaryDir root;
    if (!root.isValid()) {
        std::cerr << "[FAIL] Could not create split integration-test directory" << std::endl;
        return 1;
    }

    const QString sourcePath = root.filePath(QStringLiteral("five_page_markers.pdf"));
    if (!writeMarkedPdf(sourcePath, 5)) {
        std::cerr << "[FAIL] Could not create five-page marker PDF" << std::endl;
        return 1;
    }
    const QByteArray sourceHash = fileSha256(sourcePath);

    ui::MainWindow win;
    if (!win.openFile(sourcePath) || !waitForLoaded(win.currentViewer()) || win.currentViewer()->pageCount() != 5) {
        std::cerr << "[FAIL] Could not open five-page marker PDF" << std::endl;
        return 1;
    }

    ui::SplitPagesDialog preview(5, sourcePath);
    auto* mode = preview.findChild<QComboBox*>(QStringLiteral("splitMode"));
    auto* rangeInput = preview.findChild<QLineEdit*>(QStringLiteral("splitRanges"));
    auto* everyN = preview.findChild<QSpinBox*>(QStringLiteral("splitEveryN"));
    auto* buttonBox = preview.findChild<QDialogButtonBox*>(QStringLiteral("splitDialogButtons"));
    if (!mode || !rangeInput || !everyN || !buttonBox || !buttonBox->button(QDialogButtonBox::Ok)) {
        std::cerr << "[FAIL] Split dialog is missing its mode, input, or buttons" << std::endl;
        return 1;
    }
    const QStringList rangeNames = {
        QStringLiteral("five_page_markers_part01_p1-2.pdf"),
        QStringLiteral("five_page_markers_part02_p3-3.pdf"),
        QStringLiteral("five_page_markers_part03_p4-5.pdf")
    };
    if (preview.previewNames() != rangeNames || !buttonBox->button(QDialogButtonBox::Ok)->isEnabled()) {
        std::cerr << "[FAIL] Split dialog preview does not match the pure range naming function" << std::endl;
        return 1;
    }
    rangeInput->setText("1,,2");
    if (buttonBox->button(QDialogButtonBox::Ok)->isEnabled() || !preview.previewNames().isEmpty()) {
        std::cerr << "[FAIL] Split dialog left OK enabled or showed preview for invalid ranges" << std::endl;
        return 1;
    }
    mode->setCurrentIndex(1);
    everyN->setValue(2);
    const QStringList everyNames = {
        QStringLiteral("five_page_markers_part01_p1-2.pdf"),
        QStringLiteral("five_page_markers_part02_p3-4.pdf"),
        QStringLiteral("five_page_markers_part03_p5-5.pdf")
    };
    if (preview.previewNames() != everyNames || !buttonBox->button(QDialogButtonBox::Ok)->isEnabled()) {
        std::cerr << "[FAIL] Every-N dialog preview did not use the pure split naming function" << std::endl;
        return 1;
    }

    ui::PageSplitPlan rangePlan;
    std::string planError;
    if (!ui::PageSplitPlan::parseRanges("1-2,3,4-5", 5, rangePlan, &planError)) {
        std::cerr << "[FAIL] Could not parse valid split integration ranges: " << planError << std::endl;
        return 1;
    }

    const QString outputDirectory = root.filePath(QStringLiteral("outputs"));
    if (!QDir().mkpath(outputDirectory)) {
        std::cerr << "[FAIL] Could not create split output directory" << std::endl;
        return 1;
    }
    const qsizetype beforeFdCount = QDir(QStringLiteral("/proc/self/fd"))
                                        .entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size();
    ui::MainWindow::SplitOutcome splitOutcome;
    if (!win.splitDocumentToFiles(outputDirectory, QStringLiteral("five"), rangePlan.parts(), {}, &splitOutcome) ||
        splitOutcome.status != pdf::OrganizeStatus::Ok || splitOutcome.partsWritten != 3 ||
        splitOutcome.totalPages != 5 || splitOutcome.outputPaths.size() != 3) {
        std::cerr << "[FAIL] Real-worker split failed: " << splitOutcome.errorMessage.toStdString() << std::endl;
        return 1;
    }

    const std::vector<std::vector<std::u16string>> expectedMarkers = {
        {u"MARKER_PAGE_1", u"MARKER_PAGE_2"},
        {u"MARKER_PAGE_3"},
        {u"MARKER_PAGE_4", u"MARKER_PAGE_5"}
    };
    const size_t outputCount = static_cast<size_t>(splitOutcome.outputPaths.size());
    for (size_t partIndex = 0; partIndex < outputCount; ++partIndex) {
        pdf::ipc::WorkerClient verifyClient;
        const int64_t documentId = static_cast<int64_t>(partIndex + 1);
        const auto opened = verifyClient.openDocumentSync(documentId, splitOutcome.outputPaths[partIndex].toStdString());
        bool outputOk = opened.error == pdf::DocumentError::None &&
                        opened.pageCount == static_cast<int>(expectedMarkers[partIndex].size());
        for (size_t pageIndex = 0; outputOk && pageIndex < expectedMarkers[partIndex].size(); ++pageIndex) {
            const auto text = verifyClient.getPageTextSync(documentId, static_cast<int>(pageIndex));
            outputOk = text && text->text.find(expectedMarkers[partIndex][pageIndex]) != std::u16string::npos;
        }
        verifyClient.closeDocumentSync();
        verifyClient.stop();
        if (!outputOk) {
            std::cerr << "[FAIL] Split output part " << (partIndex + 1)
                      << " had the wrong page count or text markers" << std::endl;
            return 1;
        }
    }
    const qsizetype afterFdCount = QDir(QStringLiteral("/proc/self/fd"))
                                       .entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size();
    if (fileSha256(sourcePath) != sourceHash ||
        (beforeFdCount > 0 && afterFdCount != beforeFdCount) ||
        !QDir(outputDirectory).entryList({QStringLiteral(".pdf_split_*")}, QDir::Dirs | QDir::Hidden |
                                             QDir::NoDotAndDotDot).isEmpty()) {
        std::cerr << "[FAIL] Split modified the source or left staging files/descriptors" << std::endl;
        return 1;
    }

    // All conflicts are found before part one is built, and their contents stay untouched.
    const QString conflictDirectory = root.filePath(QStringLiteral("conflicts"));
    if (!QDir().mkpath(conflictDirectory)) return 1;
    const QString conflictOne = QDir(conflictDirectory).filePath(QStringLiteral("conflict_part01_p1-2.pdf"));
    const QString conflictThree = QDir(conflictDirectory).filePath(QStringLiteral("conflict_part03_p4-5.pdf"));
    for (const QString& path : {conflictOne, conflictThree}) {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write("keep") != 4) return 1;
    }
    const QByteArray conflictHashOne = fileSha256(conflictOne);
    const QByteArray conflictHashThree = fileSha256(conflictThree);
    ui::MainWindow::SplitOutcome conflictOutcome;
    if (win.splitDocumentToFiles(conflictDirectory, QStringLiteral("conflict"), rangePlan.parts(), {}, &conflictOutcome) ||
        conflictOutcome.conflictingPaths.size() != 2 || conflictOutcome.partsWritten != 0 ||
        QFileInfo::exists(QDir(conflictDirectory).filePath(QStringLiteral("conflict_part02_p3-3.pdf"))) ||
        fileSha256(conflictOne) != conflictHashOne || fileSha256(conflictThree) != conflictHashThree) {
        std::cerr << "[FAIL] Existing split targets were not all refused before creating any output" << std::endl;
        return 1;
    }

    const QString missingDirectory = root.filePath(QStringLiteral("missing_folder"));
    ui::MainWindow::SplitOutcome missingFolderOutcome;
    if (win.splitDocumentToFiles(missingDirectory, QStringLiteral("missing"), rangePlan.parts(), {}, &missingFolderOutcome) ||
        QFileInfo::exists(missingDirectory)) {
        std::cerr << "[FAIL] Split accepted a missing output folder or created it" << std::endl;
        return 1;
    }

#ifdef Q_OS_LINUX
    const QString readOnlyDirectory = root.filePath(QStringLiteral("read_only"));
    if (!QDir().mkpath(readOnlyDirectory) ||
        !QFile::setPermissions(readOnlyDirectory, QFileDevice::ReadOwner | QFileDevice::ExeOwner |
                                                   QFileDevice::ReadGroup | QFileDevice::ExeGroup |
                                                   QFileDevice::ReadOther | QFileDevice::ExeOther)) {
        std::cerr << "[FAIL] Could not create an unwritable split folder fixture" << std::endl;
        return 1;
    }
    QString unwritablePath = readOnlyDirectory;
    if (QFileInfo(unwritablePath).isWritable()) {
        unwritablePath = QStringLiteral("/sys");
    }
    ui::MainWindow::SplitOutcome unwritableOutcome;
    const bool unwritableRejected = !QFileInfo(unwritablePath).isWritable() &&
        !win.splitDocumentToFiles(unwritablePath, QStringLiteral("readonly"), rangePlan.parts(), {}, &unwritableOutcome);
    QFile::setPermissions(readOnlyDirectory, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                               QFileDevice::ExeOwner);
    if (!unwritableRejected) {
        std::cerr << "[FAIL] Split accepted an unwritable output folder" << std::endl;
        return 1;
    }
#endif

#ifdef PDF_WORKER_TEST_HOOKS
    const QByteArray linkRaceContents("preserve-link-target");
    const QString linkRaceDirectory = root.filePath(QStringLiteral("link_race"));
    if (!QDir().mkpath(linkRaceDirectory)) return 1;
    const QString linkRaceTarget = QDir(linkRaceDirectory).filePath(QStringLiteral("linkrace_part01_p1-2.pdf"));
    bool linkRaceTargetCreated = false;
    win.setSplitBeforePublishHookForTesting([&](int partNumber, const QString& targetPath) {
        if (partNumber == 1) {
            QFile target(targetPath);
            linkRaceTargetCreated = target.open(QIODevice::WriteOnly | QIODevice::NewOnly) &&
                                    target.write(linkRaceContents) == linkRaceContents.size();
        }
    });
    ui::MainWindow::SplitOutcome linkRaceOutcome;
    const bool linkRaceRefused = !win.splitDocumentToFiles(
        linkRaceDirectory, QStringLiteral("linkrace"), {{0, 1}}, {}, &linkRaceOutcome);
    win.setSplitBeforePublishHookForTesting({});
    if (!linkRaceTargetCreated || !linkRaceRefused || linkRaceOutcome.failedPartIndex != 1 ||
        !QFileInfo(linkRaceTarget).isFile() ||
        fileSha256(linkRaceTarget) != QCryptographicHash::hash(linkRaceContents, QCryptographicHash::Sha256)) {
        std::cerr << "[FAIL] Link-path split publisher replaced a file that appeared after preflight" << std::endl;
        return 1;
    }
    QFile::remove(linkRaceTarget);

    const QString fallbackDirectory = root.filePath(QStringLiteral("fallback_success"));
    if (!QDir().mkpath(fallbackDirectory)) return 1;
    int fallbackLinkAttempts = 0;
    win.setSplitHardLinkerForTesting([&](const QString&, const QString&) {
        ++fallbackLinkAttempts;
        return std::make_error_code(std::errc::operation_not_permitted);
    });
    ui::MainWindow::SplitOutcome fallbackOutcome;
    const bool fallbackSucceeded = win.splitDocumentToFiles(
        fallbackDirectory, QStringLiteral("fallback"), {{0, 1}}, {}, &fallbackOutcome);
    win.setSplitHardLinkerForTesting({});
    const QString fallbackOutput = QDir(fallbackDirectory).filePath(QStringLiteral("fallback_part01_p1-2.pdf"));
    bool fallbackPdfValid = false;
    if (fallbackSucceeded) {
        pdf::ipc::WorkerClient fallbackVerifier;
        const auto opened = fallbackVerifier.openDocumentSync(91, fallbackOutput.toStdString());
        fallbackPdfValid = opened.error == pdf::DocumentError::None && opened.pageCount == 2;
        fallbackVerifier.closeDocumentSync();
        fallbackVerifier.stop();
    }
    if (!fallbackSucceeded || fallbackLinkAttempts != 1 || !fallbackPdfValid ||
        !QDir(fallbackDirectory).entryList({QStringLiteral(".pdf_split_*")}, QDir::Dirs | QDir::Hidden |
                                                 QDir::NoDotAndDotDot).isEmpty()) {
        std::cerr << "[FAIL] Forced exclusive-copy fallback did not publish a valid split PDF" << std::endl;
        return 1;
    }

    const QByteArray fallbackRaceContents("preserve-fallback-target");
    const QString fallbackRaceDirectory = root.filePath(QStringLiteral("fallback_race"));
    if (!QDir().mkpath(fallbackRaceDirectory)) return 1;
    const QString fallbackRaceTarget = QDir(fallbackRaceDirectory).filePath(QStringLiteral("fallbackrace_part01_p1-2.pdf"));
    bool fallbackRaceTargetCreated = false;
    fallbackLinkAttempts = 0;
    win.setSplitHardLinkerForTesting([&](const QString&, const QString&) {
        ++fallbackLinkAttempts;
        return std::make_error_code(std::errc::operation_not_supported);
    });
    win.setSplitBeforePublishHookForTesting([&](int partNumber, const QString& targetPath) {
        if (partNumber == 1) {
            QFile target(targetPath);
            fallbackRaceTargetCreated = target.open(QIODevice::WriteOnly | QIODevice::NewOnly) &&
                                        target.write(fallbackRaceContents) == fallbackRaceContents.size();
        }
    });
    ui::MainWindow::SplitOutcome fallbackRaceOutcome;
    const bool fallbackRaceRefused = !win.splitDocumentToFiles(
        fallbackRaceDirectory, QStringLiteral("fallbackrace"), {{0, 1}}, {}, &fallbackRaceOutcome);
    win.setSplitBeforePublishHookForTesting({});
    win.setSplitHardLinkerForTesting({});
    if (!fallbackRaceTargetCreated || !fallbackRaceRefused || fallbackLinkAttempts != 1 ||
        fallbackRaceOutcome.failedPartIndex != 1 || !QFileInfo(fallbackRaceTarget).isFile() ||
        fileSha256(fallbackRaceTarget) != QCryptographicHash::hash(fallbackRaceContents, QCryptographicHash::Sha256)) {
        std::cerr << "[FAIL] Fallback split publisher replaced a file that appeared after preflight" << std::endl;
        return 1;
    }
    QFile::remove(fallbackRaceTarget);

    const QString rollbackDirectory = root.filePath(QStringLiteral("rollback"));
    if (!QDir().mkpath(rollbackDirectory)) return 1;
    const QString rollbackPartOne = QDir(rollbackDirectory).filePath(QStringLiteral("rollback_part01_p1-2.pdf"));
    const QString rollbackPartTwo = QDir(rollbackDirectory).filePath(QStringLiteral("rollback_part02_p3-3.pdf"));
    const QString rollbackPartThree = QDir(rollbackDirectory).filePath(QStringLiteral("rollback_part03_p4-5.pdf"));
    win.setSplitBetweenPartsHookForTesting([&](int completedParts, const QString& nextPath) {
        if (completedParts == 2) {
            QDir().mkdir(nextPath);
        }
    });
    ui::MainWindow::SplitOutcome rollbackOutcome;
    const bool rollbackReportedFailure = !win.splitDocumentToFiles(
        rollbackDirectory, QStringLiteral("rollback"), rangePlan.parts(), {}, &rollbackOutcome);
    win.setSplitBetweenPartsHookForTesting({});
    if (!rollbackReportedFailure || rollbackOutcome.failedPartIndex != 3 ||
        QFileInfo::exists(rollbackPartOne) || QFileInfo::exists(rollbackPartTwo) ||
        !QFileInfo(rollbackPartThree).isDir() || rollbackOutcome.partsWritten != 0 ||
        !QDir(rollbackPartThree).removeRecursively()) {
        std::cerr << "[FAIL] Split rollback did not remove parts 1 and 2 after part 3 failed" << std::endl;
        return 1;
    }

    const QString busyDirectory = root.filePath(QStringLiteral("busy_parts"));
    if (!QDir().mkpath(busyDirectory)) return 1;
    bool busyChecked = false;
    bool tabCloseRefused = false;
    bool windowCloseRefused = false;
    win.setSplitBetweenPartsHookForTesting([&](int completedParts, const QString&) {
        if (completedParts == 1) {
            busyChecked = win.isWorkerBusy();
            if (busyChecked) {
                const int tabCount = win.documentTabs()->count();
                win.closeTab(0);
                tabCloseRefused = win.documentTabs()->count() == tabCount && win.currentViewer()->isDocumentOpen();
                QCloseEvent closeEvent;
                QCoreApplication::sendEvent(&win, &closeEvent);
                windowCloseRefused = !closeEvent.isAccepted();
            }
        }
    });
    ui::MainWindow::SplitOutcome busyOutcome;
    const bool busySplitOk = win.splitDocumentToFiles(
        busyDirectory, QStringLiteral("busy"), rangePlan.parts(), {}, &busyOutcome);
    win.setSplitBetweenPartsHookForTesting({});
    if (!busySplitOk || !busyChecked || !tabCloseRefused || !windowCloseRefused || win.isWorkerBusy()) {
        std::cerr << "[FAIL] Split busy guard was released between parts or allowed closing" << std::endl;
        return 1;
    }

    // The source refusal is acknowledged on part one; the accepted flag is reused for later parts.
    ui::MainWindow signedWindow;
    if (!signedWindow.openFile(signedPdf) || !waitForLoaded(signedWindow.currentViewer()) ||
        signedWindow.currentViewer()->pageCount() != 1) {
        std::cerr << "[FAIL] Could not open signed fixture for split consent test" << std::endl;
        return 1;
    }
    const QString signedOutputDirectory = root.filePath(QStringLiteral("signed_parts"));
    if (!QDir().mkpath(signedOutputDirectory)) return 1;
    const std::vector<ui::PageSplitPlan::Part> repeatedSinglePage = {{0, 0}, {0, 0}, {0, 0}};
    int consentCount = 0;
    bool consentWasBusy = false;
    bool consentParentEnabled = false;
    signedWindow.setOrganizeConsentPromptForTesting([&](pdf::OrganizeStatus status) {
        ++consentCount;
        consentWasBusy = signedWindow.isWorkerBusy();
        consentParentEnabled = signedWindow.isEnabled();
        return status == pdf::OrganizeStatus::SignedNotAcknowledged;
    });
    ui::MainWindow::SplitOutcome signedOutcome;
    if (!signedWindow.splitDocumentToFiles(signedOutputDirectory, QStringLiteral("signed"),
                                            repeatedSinglePage, {}, &signedOutcome) ||
        consentCount != 1 || signedOutcome.partsWritten != 3 || !consentWasBusy || !consentParentEnabled ||
        !signedWindow.isEnabled() || signedWindow.isWorkerBusy()) {
        std::cerr << "[FAIL] Signed split did not keep one actionable consent prompt inside the full busy scope" << std::endl;
        return 1;
    }
#else
    std::cout << "  -> skipped (hooks off): rollback, between-part busy probe, and consent counter" << std::endl;
#endif

    // A 100-page output part from a 1,000-page source records the per-part reopen cost.
    const QString thousandPagePath = root.filePath(QStringLiteral("thousand_pages.pdf"));
    if (!writeMarkedPdf(thousandPagePath, 1000)) {
        std::cerr << "[FAIL] Could not create 1,000-page timing source" << std::endl;
        return 1;
    }
    ui::MainWindow timingWindow;
    if (!timingWindow.openFile(thousandPagePath) || !waitForLoaded(timingWindow.currentViewer()) ||
        timingWindow.currentViewer()->pageCount() != 1000) {
        std::cerr << "[FAIL] Could not open 1,000-page timing source" << std::endl;
        return 1;
    }
    const QString timingDirectory = root.filePath(QStringLiteral("timed_part"));
    if (!QDir().mkpath(timingDirectory)) return 1;
    QElapsedTimer partTimer;
    partTimer.start();
    ui::MainWindow::SplitOutcome timingOutcome;
    if (!timingWindow.splitDocumentToFiles(timingDirectory, QStringLiteral("timed"), {{0, 99}}, {}, &timingOutcome)) {
        std::cerr << "[FAIL] Timed split part failed: " << timingOutcome.errorMessage.toStdString() << std::endl;
        return 1;
    }
    std::cout << "[SPLIT TIMING] One 100-page part from a 1,000-page document: "
              << partTimer.elapsed() << " ms" << std::endl;

    const QString dirtyDirectory = root.filePath(QStringLiteral("dirty"));
    if (!QDir().mkpath(dirtyDirectory)) return 1;
    win.currentViewer()->addSquareAnnotation(0, QRectF(72.0, 680.0, 68.0, 40.0));
    QCoreApplication::processEvents();
    if (!win.currentViewer()->editLog().isDirty()) {
        std::cerr << "[FAIL] Could not make the split source dirty for refusal test" << std::endl;
        return 1;
    }
    ui::MainWindow::SplitOutcome dirtyOutcome;
    if (win.splitDocumentToFiles(dirtyDirectory, QStringLiteral("dirty"), rangePlan.parts(), {}, &dirtyOutcome) ||
        !dirtyOutcome.errorMessage.contains(QStringLiteral("before splitting this document")) ||
        QFileInfo::exists(QDir(dirtyDirectory).filePath(QStringLiteral("dirty_part01_p1-2.pdf")))) {
        std::cerr << "[FAIL] Split did not refuse a dirty edit log during preflight before creating output" << std::endl;
        return 1;
    }

    return 0;
}

} // namespace

int main(int argc, char** argv) {
    const testsupport::IsolatedUserSettings isolation;
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);

    if (testPlanModel() != 0) {
        return 1;
    }
    if (testSplitPlan() != 0) {
        return 1;
    }

    const QString samplePdf = (argc > 1) ? QString::fromLocal8Bit(argv[1]) : QStringLiteral("sample.pdf");
    auto resolveFixture = [&](const QString& rel) -> QString {
        QString p = QFileInfo(samplePdf).dir().filePath(QStringLiteral("tests/fixtures/") + rel);
        if (!QFileInfo::exists(p)) {
            p = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tests/fixtures/") + rel);
        }
        return p;
    };

    const QString richPdf = resolveFixture(QStringLiteral("page_org_rich.pdf"));
    const QString r2DeniedPdf = resolveFixture(QStringLiteral("page_org_perm_r2_denied.pdf"));
    const QString r4AllowedPdf = resolveFixture(QStringLiteral("page_org_perm_r4_allowed.pdf"));
    const QString signedPdf = resolveFixture(QStringLiteral("redaction/signed.pdf"));

    if (testSecondaryProbe(resolveFixture(QStringLiteral("page_org_merge_a.pdf")),
                           resolveFixture(QStringLiteral("page_org_merge_enc.pdf"))) != 0) {
        return 1;
    }
    if (testSplitFlow(signedPdf) != 0) {
        return 1;
    }

    QTemporaryDir tempDir;
    if (!tempDir.isValid()) {
        std::cerr << "[FAIL] Could not create tempDir" << std::endl;
        return 1;
    }

    std::cout << "[2] Testing MainWindow::organizeDocumentToFile end-to-end (reorder/delete/rotate + commit safety)..." << std::endl;
    {
        ui::MainWindow win;
        win.openFile(richPdf);
        auto* viewer = win.currentViewer();
        if (!waitForLoaded(viewer) || viewer->pageCount() < 3) {
            std::cerr << "[FAIL] Failed to open page_org_rich.pdf in MainWindow" << std::endl;
            return 1;
        }
        const QByteArray srcHash = fileSha256(richPdf);
        const auto srcSize0 = viewer->layout().getPageLayout(0);
        const auto srcSize1 = viewer->layout().getPageLayout(1);
        const auto srcSize2 = viewer->layout().getPageLayout(2);

        const QString outPath = tempDir.filePath(QStringLiteral("organized.pdf"));
        const std::vector<pdf::PageSpec> specs = {{2, 90}, {0, 180}};
        ui::MainWindow::OrganizeOutcome outcome;
        if (!win.organizeDocumentToFile(outPath, specs, {}, &outcome) ||
            outcome.status != pdf::OrganizeStatus::Ok || outcome.bytesWritten == 0) {
            std::cerr << "[FAIL] organizeDocumentToFile failed: " << outcome.errorMessage.toStdString() << std::endl;
            return 1;
        }

        // Verify source untouched, worker temp inode differs from committed inode, and no temp files remain
        if (fileSha256(richPdf) != srcHash) {
            std::cerr << "[FAIL] Source file was modified" << std::endl;
            return 1;
        }
        if (outcome.workerTempInode == 0 || outcome.committedInode == 0 ||
            outcome.workerTempInode == outcome.committedInode) {
            std::cerr << "[FAIL] Committed inode (" << outcome.committedInode
                      << ") was not distinct from worker temp inode (" << outcome.workerTempInode << ")" << std::endl;
            return 1;
        }
        const QStringList leftover = QDir::temp().entryList({QStringLiteral("pdf_org_*")}, QDir::Files);
        if (!leftover.isEmpty()) {
            std::cerr << "[FAIL] Leftover pdf_org_* temp file(s): " << leftover.join(',').toStdString() << std::endl;
            return 1;
        }

        // Reload committed file in fresh worker and verify pages + rotated sizes
        pdf::ipc::WorkerClient verifyClient;
        const auto vOpen = verifyClient.openDocumentSync(1, outPath.toStdString());
        verifyClient.closeDocumentSync();
        verifyClient.stop();
        if (vOpen.error != pdf::DocumentError::None || vOpen.pageCount != 2 || vOpen.pageGeometries.size() != 2) {
            std::cerr << "[FAIL] Reloaded organized PDF invalid (pages=" << vOpen.pageCount << ")" << std::endl;
            return 1;
        }
        if (std::abs(vOpen.pageGeometries[0].displayWidthPoints() - srcSize2.heightPoints) >= 0.5 ||
            std::abs(vOpen.pageGeometries[0].displayHeightPoints() - srcSize2.widthPoints) >= 0.5) {
            std::cerr << "[FAIL] Page 0 rotated 90 deg dimensions mismatch" << std::endl;
            return 1;
        }
        if (std::abs(vOpen.pageGeometries[1].displayWidthPoints() - srcSize0.widthPoints) >= 0.5 ||
            std::abs(vOpen.pageGeometries[1].displayHeightPoints() - srcSize0.heightPoints) >= 0.5) {
            std::cerr << "[FAIL] Page 1 rotated 180 deg dimensions mismatch" << std::endl;
            return 1;
        }

        const QString secondaryPdf = resolveFixture(QStringLiteral("page_org_merge_a.pdf"));
        const QString secondSecondaryPdf = resolveFixture(QStringLiteral("page_org_merge_b.pdf"));
        const QByteArray secondaryHash = fileSha256(secondaryPdf);
        const QByteArray secondSecondaryHash = fileSha256(secondSecondaryPdf);
        pdf::ipc::WorkerClient secondaryInfoClient;
        const auto secondaryInfo = secondaryInfoClient.openDocumentSync(7, secondaryPdf.toStdString());
        secondaryInfoClient.closeDocumentSync();
        const auto secondSecondaryInfo = secondaryInfoClient.openDocumentSync(8, secondSecondaryPdf.toStdString());
        secondaryInfoClient.closeDocumentSync();
        secondaryInfoClient.stop();
        if (secondaryInfo.error != pdf::DocumentError::None || secondaryInfo.pageCount < 2 ||
            secondaryInfo.pageGeometries.size() < 2 ||
            secondSecondaryInfo.error != pdf::DocumentError::None || secondSecondaryInfo.pageCount < 1 ||
            secondSecondaryInfo.pageGeometries.empty()) {
            std::cerr << "[FAIL] Could not inspect secondary fixture for UI merge verification" << std::endl;
            return 1;
        }

        const QString mergedPath = tempDir.filePath(QStringLiteral("inserted_and_merged.pdf"));
        const std::vector<pdf::PageSpec> importedSpecs = {
            {secondSecondaryInfo.pageCount - 1, 0, 2}, {secondaryInfo.pageCount - 1, 0, 1},
            {0, 0, 0}, {0, 0, 1}, {1, 0, 0}
        };
        ui::MainWindow::OrganizeOutcome importedOutcome;
        const qsizetype beforeImportFdCount = QDir(QStringLiteral("/proc/self/fd"))
                                            .entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size();
        if (!win.organizeDocumentToFile(mergedPath, importedSpecs,
                                        {secondaryPdf, secondSecondaryPdf}, {}, &importedOutcome) ||
            importedOutcome.status != pdf::OrganizeStatus::Ok || fileSha256(secondaryPdf) != secondaryHash ||
            fileSha256(secondSecondaryPdf) != secondSecondaryHash) {
            std::cerr << "[FAIL] Cross-document insert/merge failed or modified the secondary: "
                      << importedOutcome.errorMessage.toStdString() << std::endl;
            return 1;
        }
        const qsizetype afterImportFdCount = QDir(QStringLiteral("/proc/self/fd"))
                                           .entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size();
        if (beforeImportFdCount > 0 && afterImportFdCount != beforeImportFdCount) {
            std::cerr << "[FAIL] Successful cross-document organize leaked a descriptor" << std::endl;
            return 1;
        }

        pdf::ipc::WorkerClient mergedVerifyClient;
        const auto mergedInfo = mergedVerifyClient.openDocumentSync(8, mergedPath.toStdString());
        mergedVerifyClient.closeDocumentSync();
        mergedVerifyClient.stop();
        if (mergedInfo.error != pdf::DocumentError::None || mergedInfo.pageCount != 5 ||
            mergedInfo.pageGeometries.size() != 5 ||
            std::abs(mergedInfo.pageGeometries[0].displayWidthPoints() -
                     secondSecondaryInfo.pageGeometries.back().displayWidthPoints()) >= 0.5 ||
            std::abs(mergedInfo.pageGeometries[0].displayHeightPoints() -
                     secondSecondaryInfo.pageGeometries.back().displayHeightPoints()) >= 0.5 ||
            std::abs(mergedInfo.pageGeometries[1].displayWidthPoints() -
                     secondaryInfo.pageGeometries.back().displayWidthPoints()) >= 0.5 ||
            std::abs(mergedInfo.pageGeometries[1].displayHeightPoints() -
                     secondaryInfo.pageGeometries.back().displayHeightPoints()) >= 0.5 ||
            std::abs(mergedInfo.pageGeometries[2].displayWidthPoints() - srcSize0.widthPoints) >= 0.5 ||
            std::abs(mergedInfo.pageGeometries[3].displayWidthPoints() -
                     secondaryInfo.pageGeometries[0].displayWidthPoints()) >= 0.5 ||
            std::abs(mergedInfo.pageGeometries[4].displayWidthPoints() - srcSize1.widthPoints) >= 0.5) {
            std::cerr << "[FAIL] Reloaded cross-document output had the wrong page order or dimensions" << std::endl;
            return 1;
        }

        const QString tooLargeSecondary = tempDir.filePath(QStringLiteral("too_large_secondary.pdf"));
        QFile tooLargeFile(tooLargeSecondary);
        if (!tooLargeFile.open(QIODevice::WriteOnly) ||
            !tooLargeFile.resize(static_cast<qint64>(pdf::kMaxSecondaryFileBytes) + 1)) {
            std::cerr << "[FAIL] Could not create oversized secondary fixture" << std::endl;
            return 1;
        }
        tooLargeFile.close();
        const qsizetype beforeFailureFdCount = QDir(QStringLiteral("/proc/self/fd"))
                                             .entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size();
        ui::MainWindow::OrganizeOutcome tooLargeOutcome;
        if (win.organizeDocumentToFile(tempDir.filePath(QStringLiteral("too_large_output.pdf")),
                                       {{0, 0, 1}}, {tooLargeSecondary}, {}, &tooLargeOutcome) ||
            tooLargeOutcome.status != pdf::OrganizeStatus::SecondaryTooLarge ||
            !tooLargeOutcome.errorMessage.contains(QStringLiteral("Each secondary PDF"))) {
            std::cerr << "[FAIL] Client-side secondary size cap was not enforced" << std::endl;
            return 1;
        }
        const qsizetype afterFailureFdCount = QDir(QStringLiteral("/proc/self/fd"))
                                            .entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size();
        if (beforeFailureFdCount > 0 && afterFailureFdCount != beforeFailureFdCount) {
            std::cerr << "[FAIL] Failed cross-document organize leaked a descriptor" << std::endl;
            return 1;
        }

        std::vector<QString> aggregateLimitSecondaries;
        for (int i = 0; i < 3; ++i) {
            const QString path = tempDir.filePath(QStringLiteral("aggregate_secondary_%1.pdf").arg(i));
            QFile file(path);
            if (!file.open(QIODevice::WriteOnly) || !file.resize(90LL * 1024LL * 1024LL)) {
                std::cerr << "[FAIL] Could not create sparse aggregate-cap secondary fixture" << std::endl;
                return 1;
            }
            file.close();
            aggregateLimitSecondaries.push_back(path);
        }
        ui::MainWindow::OrganizeOutcome aggregateTooLargeOutcome;
        if (win.organizeDocumentToFile(tempDir.filePath(QStringLiteral("aggregate_too_large_output.pdf")),
                                       {{0, 0, 1}}, aggregateLimitSecondaries, {}, &aggregateTooLargeOutcome) ||
            aggregateTooLargeOutcome.status != pdf::OrganizeStatus::SecondaryTooLarge ||
            !aggregateTooLargeOutcome.errorMessage.contains(QStringLiteral("at most 256 MiB in total"))) {
            std::cerr << "[FAIL] Client-side aggregate secondary size cap was not enforced" << std::endl;
            return 1;
        }

        const QString encryptedSecondary = resolveFixture(QStringLiteral("page_org_merge_enc.pdf"));
        ui::MainWindow::OrganizeOutcome encryptedSecondaryOutcome;
        if (win.organizeDocumentToFile(tempDir.filePath(QStringLiteral("encrypted_secondary_output.pdf")),
                                       {{0, 0, 1}}, {encryptedSecondary}, {}, &encryptedSecondaryOutcome) ||
            encryptedSecondaryOutcome.status != pdf::OrganizeStatus::SecondaryEncrypted ||
            !encryptedSecondaryOutcome.errorMessage.contains(QStringLiteral("Encrypted secondary PDFs"))) {
            std::cerr << "[FAIL] Encrypted secondary refusal did not return the clear UI message: "
                      << encryptedSecondaryOutcome.errorMessage.toStdString() << std::endl;
            return 1;
        }

        // Empty-password encrypted secondary at submit time
        const QString emptyPassSubPath = tempDir.filePath(QStringLiteral("empty_pass_sub.pdf"));
        {
            QProcess qpdf;
            qpdf.start(QStringLiteral("qpdf"),
                       {QStringLiteral("--encrypt"), QString(), QStringLiteral("owner"), QStringLiteral("256"),
                        QStringLiteral("--"), secondaryPdf, emptyPassSubPath});
            if (!qpdf.waitForFinished(10000) || qpdf.exitStatus() != QProcess::NormalExit || qpdf.exitCode() != 0) {
                std::cerr << "[FAIL] Could not generate empty-password encrypted PDF for submit test" << std::endl;
                return 1;
            }
        }
        ui::MainWindow::OrganizeOutcome emptyPassOutcome;
        if (win.organizeDocumentToFile(tempDir.filePath(QStringLiteral("empty_pass_out.pdf")),
                                       {{0, 0, 1}}, {emptyPassSubPath}, {}, &emptyPassOutcome) ||
            emptyPassOutcome.status != pdf::OrganizeStatus::SecondaryEncrypted) {
            std::cerr << "[FAIL] Empty-password encrypted secondary was not refused as SecondaryEncrypted" << std::endl;
            return 1;
        }

        // 8-source cap refusal through submit path (before opening any secondary files)
        {
            std::vector<QString> nineNonexistent;
            for (int i = 0; i < 9; ++i) {
                nineNonexistent.push_back(tempDir.filePath(QStringLiteral("missing_cap_sec_%1.pdf").arg(i)));
            }
            ui::MainWindow::OrganizeOutcome tooManyEarlyOut;
            if (win.organizeDocumentToFile(tempDir.filePath(QStringLiteral("too_many_early_out.pdf")),
                                           {{0, 0, 0}}, nineNonexistent, {}, &tooManyEarlyOut) ||
                tooManyEarlyOut.status != pdf::OrganizeStatus::TooManySources) {
                std::cerr << "[FAIL] 9 secondary paths were not rejected with TooManySources before opening files" << std::endl;
                return 1;
            }

            std::vector<QString> nineSecondaries;
            for (int i = 0; i < 9; ++i) {
                nineSecondaries.push_back(tempDir.filePath(QStringLiteral("cap_sec_%1.pdf").arg(i)));
                QFile::copy(secondaryPdf, nineSecondaries.back());
            }
            ui::MainWindow::OrganizeOutcome tooManyOut;
            if (win.organizeDocumentToFile(tempDir.filePath(QStringLiteral("too_many_sec_out.pdf")),
                                           {{0, 0, 0}}, nineSecondaries, {}, &tooManyOut) ||
                tooManyOut.status != pdf::OrganizeStatus::TooManySources) {
                std::cerr << "[FAIL] 9 secondary paths were not rejected with TooManySources" << std::endl;
                return 1;
            }
        }

        // Duplicate canonical secondary path refusal through submit path
        {
            ui::MainWindow::OrganizeOutcome dupPathOut;
            if (win.organizeDocumentToFile(tempDir.filePath(QStringLiteral("dup_sec_out.pdf")),
                                           {{0, 0, 1}}, {secondaryPdf, secondaryPdf}, {}, &dupPathOut) ||
                dupPathOut.status != pdf::OrganizeStatus::SecondaryInvalid) {
                std::cerr << "[FAIL] Duplicate canonical secondary paths were not rejected as SecondaryInvalid" << std::endl;
                return 1;
            }
        }

        // Output path equal to a secondary path refusal (use a temp copy so mutation runs never touch fixtures)
        {
            const QString secCopyPath = tempDir.filePath(QStringLiteral("sec_same_out_copy.pdf"));
            QFile::remove(secCopyPath);
            if (!QFile::copy(secondaryPdf, secCopyPath)) {
                std::cerr << "[FAIL] Could not copy secondary fixture for output-collision check" << std::endl;
                return 1;
            }
            const QByteArray secCopyHash = fileSha256(secCopyPath);
            ui::MainWindow::OrganizeOutcome sameOutSec;
            if (win.organizeDocumentToFile(secCopyPath, {{0, 0, 1}}, {secCopyPath}, {}, &sameOutSec) ||
                sameOutSec.status != pdf::OrganizeStatus::InvalidSpec ||
                fileSha256(secCopyPath) != secCopyHash) {
                std::cerr << "[FAIL] Output path matching secondary PDF was not rejected with InvalidSpec" << std::endl;
                return 1;
            }
        }

#ifdef Q_OS_LINUX
        // Non-regular secondary (FIFO) refusal at submit time without hanging
        {
            const QString fifoPath = tempDir.filePath(QStringLiteral("sec_pipe.fifo"));
            if (::mkfifo(QFile::encodeName(fifoPath).constData(), 0600) != 0) {
                std::cerr << "[FAIL] Could not create FIFO fixture" << std::endl;
                return 1;
            }
            const qsizetype beforeFifoFd = QDir(QStringLiteral("/proc/self/fd"))
                                               .entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size();
            ui::MainWindow::OrganizeOutcome fifoOut;
            if (win.organizeDocumentToFile(tempDir.filePath(QStringLiteral("fifo_out.pdf")),
                                           {{0, 0, 1}}, {secondaryPdf, fifoPath}, {}, &fifoOut) ||
                fifoOut.status != pdf::OrganizeStatus::SecondaryInvalid) {
                std::cerr << "[FAIL] FIFO secondary was not refused as SecondaryInvalid" << std::endl;
                return 1;
            }
            const qsizetype afterFifoFd = QDir(QStringLiteral("/proc/self/fd"))
                                              .entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size();
            if (beforeFifoFd > 0 && afterFifoFd != beforeFifoFd) {
                std::cerr << "[FAIL] FIFO refusal leaked a descriptor" << std::endl;
                return 1;
            }
        }
#endif

        // InvalidSpec through seam
        ui::MainWindow::OrganizeOutcome badSpecOut;
        if (win.organizeDocumentToFile(tempDir.filePath(QStringLiteral("badspec.pdf")), {{-1, 0}}, {}, &badSpecOut) ||
            badSpecOut.status != pdf::OrganizeStatus::InvalidSpec) {
            std::cerr << "[FAIL] InvalidSpec was not returned for negative sourceIndex" << std::endl;
            return 1;
        }

        // Dirty edit log refusal
        viewer->addSquareAnnotation(0, QRectF(72.0, 680.0, 68.0, 40.0));
        QCoreApplication::processEvents();
        if (!viewer->editLog().isDirty()) {
            std::cerr << "[FAIL] Expected dirty edit log after addAnnotation" << std::endl;
            return 1;
        }
        ui::MainWindow::OrganizeOutcome dirtyOut;
        if (win.organizeDocumentToFile(tempDir.filePath(QStringLiteral("dirty.pdf")), specs, {}, &dirtyOut) ||
            !dirtyOut.dirtyEditLogRefused) {
            std::cerr << "[FAIL] Expected dirtyEditLogRefused=true when edit log is dirty" << std::endl;
            return 1;
        }
        viewer->undoEdit();
        QCoreApplication::processEvents();
        viewer->closeDocument();
    }

    std::cout << "[3] Testing refusal statuses (PermissionDenied, SignedNotAcknowledged, EncryptedNotAcknowledged + retry)..." << std::endl;
    {
        // R2 permission denied
        ui::MainWindow win;
        win.currentViewer()->openDocument(r2DeniedPdf, QStringLiteral("userpw"));
        if (!waitForLoaded(win.currentViewer())) {
            std::cerr << "[FAIL] Failed to open r2DeniedPdf" << std::endl;
            return 1;
        }
        ui::MainWindow::OrganizeOutcome permOut;
        if (win.organizeDocumentToFile(tempDir.filePath(QStringLiteral("perm.pdf")), {{0, 0}}, {}, &permOut) ||
            permOut.status != pdf::OrganizeStatus::PermissionDenied) {
            std::cerr << "[FAIL] Expected PermissionDenied, got " << static_cast<int>(permOut.status) << std::endl;
            return 1;
        }
        win.currentViewer()->closeDocument();
    }
    {
        // Signed -> SignedNotAcknowledged -> explicit allowInvalidateSignatures retry (runs in all builds)
        ui::MainWindow win;
        win.currentViewer()->openDocument(signedPdf);
        if (!waitForLoaded(win.currentViewer())) {
            std::cerr << "[FAIL] Failed to open signedPdf" << std::endl;
            return 1;
        }
        const QString signedOutPath = tempDir.filePath(QStringLiteral("signed_org.pdf"));
        ui::MainWindow::OrganizeOutcome signedOut;
        if (win.organizeDocumentToFile(signedOutPath, {{0, 0}}, {}, &signedOut) ||
            signedOut.status != pdf::OrganizeStatus::SignedNotAcknowledged) {
            std::cerr << "[FAIL] Expected SignedNotAcknowledged" << std::endl;
            return 1;
        }
        pdf::OrganizeOptions sigOpts;
        sigOpts.allowInvalidateSignatures = true;
        if (!win.organizeDocumentToFile(signedOutPath, {{0, 0}}, sigOpts, &signedOut) ||
            signedOut.status != pdf::OrganizeStatus::Ok || !QFileInfo::exists(signedOutPath)) {
            std::cerr << "[FAIL] Signed explicit-flag retry failed" << std::endl;
            return 1;
        }
        const QString consentSecondary = resolveFixture(QStringLiteral("page_org_merge_a.pdf"));
        const std::vector<pdf::PageSpec> signedWithSecSpecs = {{0, 0, 0}, {0, 0, 1}};
        ui::MainWindow::OrganizeOutcome signedSecOut;
        if (win.organizeDocumentToFile(signedOutPath, signedWithSecSpecs, {consentSecondary}, {}, &signedSecOut) ||
            signedSecOut.status != pdf::OrganizeStatus::SignedNotAcknowledged) {
            std::cerr << "[FAIL] Expected SignedNotAcknowledged with secondary" << std::endl;
            return 1;
        }
        if (!win.organizeDocumentToFile(signedOutPath, signedWithSecSpecs, {consentSecondary}, sigOpts, &signedSecOut) ||
            signedSecOut.status != pdf::OrganizeStatus::Ok) {
            std::cerr << "[FAIL] Signed explicit-flag retry with secondary failed" << std::endl;
            return 1;
        }
#ifdef PDF_WORKER_TEST_HOOKS
        const QString signedCancelPath = tempDir.filePath(QStringLiteral("signed_cancel.pdf"));
        int promptCount = 0;
        win.setOrganizeConsentPromptForTesting([&](pdf::OrganizeStatus) {
            ++promptCount;
            return false;
        });
        if (win.runOrganizeWithConsent(signedCancelPath, {{0, 0}}, &signedOut) ||
            promptCount != 1 || QFileInfo::exists(signedCancelPath)) {
            std::cerr << "[FAIL] Signed consent cancel did not abort cleanly with 0 files written" << std::endl;
            return 1;
        }
        promptCount = 0;
        const QString signedConsentPath = tempDir.filePath(QStringLiteral("signed_consent_org.pdf"));
        win.setOrganizeConsentPromptForTesting([&](pdf::OrganizeStatus st) {
            ++promptCount;
            return st == pdf::OrganizeStatus::SignedNotAcknowledged;
        });
        if (!win.runOrganizeWithConsent(signedConsentPath, signedWithSecSpecs, {consentSecondary}, &signedOut) ||
            promptCount != 1 || signedOut.status != pdf::OrganizeStatus::Ok || !QFileInfo::exists(signedConsentPath)) {
            std::cerr << "[FAIL] Signed consent retry with secondary failed" << std::endl;
            return 1;
        }
#else
        std::cout << "  -> skipped (hooks off): signed consent prompt seam" << std::endl;
#endif
        win.currentViewer()->closeDocument();
    }
    {
        // Encrypted -> EncryptedNotAcknowledged -> explicit allowDecrypt retry (runs in all builds)
        ui::MainWindow win;
        win.currentViewer()->openDocument(r4AllowedPdf, QStringLiteral("userpw"));
        if (!waitForLoaded(win.currentViewer())) {
            std::cerr << "[FAIL] Failed to open r4AllowedPdf" << std::endl;
            return 1;
        }
        const QString encOutPath = tempDir.filePath(QStringLiteral("enc_org.pdf"));
        ui::MainWindow::OrganizeOutcome encOut;
        if (win.organizeDocumentToFile(encOutPath, {{0, 0}}, {}, &encOut) ||
            encOut.status != pdf::OrganizeStatus::EncryptedNotAcknowledged) {
            std::cerr << "[FAIL] Expected EncryptedNotAcknowledged" << std::endl;
            return 1;
        }
        pdf::OrganizeOptions decOpts;
        decOpts.allowDecrypt = true;
        if (!win.organizeDocumentToFile(encOutPath, {{0, 0}}, decOpts, &encOut) ||
            encOut.status != pdf::OrganizeStatus::Ok || !encOut.catalogEntriesDropped) {
            std::cerr << "[FAIL] Encrypted explicit-flag retry failed or catalogEntriesDropped=false" << std::endl;
            return 1;
        }
        const QString encConsentSecondary = resolveFixture(QStringLiteral("page_org_merge_a.pdf"));
        const std::vector<pdf::PageSpec> encWithSecSpecs = {{0, 0, 0}, {0, 0, 1}};
        ui::MainWindow::OrganizeOutcome encSecOut;
        if (win.organizeDocumentToFile(encOutPath, encWithSecSpecs, {encConsentSecondary}, {}, &encSecOut) ||
            encSecOut.status != pdf::OrganizeStatus::EncryptedNotAcknowledged) {
            std::cerr << "[FAIL] Expected EncryptedNotAcknowledged with secondary" << std::endl;
            return 1;
        }
        if (!win.organizeDocumentToFile(encOutPath, encWithSecSpecs, {encConsentSecondary}, decOpts, &encSecOut) ||
            encSecOut.status != pdf::OrganizeStatus::Ok || !encSecOut.catalogEntriesDropped) {
            std::cerr << "[FAIL] Encrypted explicit-flag retry with secondary failed" << std::endl;
            return 1;
        }
#ifdef PDF_WORKER_TEST_HOOKS
        const QString encCancelPath = tempDir.filePath(QStringLiteral("enc_cancel.pdf"));
        int promptCount = 0;
        win.setOrganizeConsentPromptForTesting([&](pdf::OrganizeStatus) {
            ++promptCount;
            return false;
        });
        if (win.runOrganizeWithConsent(encCancelPath, {{0, 0}}, &encOut) ||
            promptCount != 1 || QFileInfo::exists(encCancelPath)) {
            std::cerr << "[FAIL] Encrypted consent cancel did not abort cleanly with 0 files written" << std::endl;
            return 1;
        }
        promptCount = 0;
        const QString encConsentPath = tempDir.filePath(QStringLiteral("enc_consent_org.pdf"));
        win.setOrganizeConsentPromptForTesting([&](pdf::OrganizeStatus st) {
            ++promptCount;
            return st == pdf::OrganizeStatus::EncryptedNotAcknowledged;
        });
        if (!win.runOrganizeWithConsent(encConsentPath, encWithSecSpecs, {encConsentSecondary}, &encOut) ||
            promptCount != 1 || encOut.status != pdf::OrganizeStatus::Ok || !encOut.catalogEntriesDropped) {
            std::cerr << "[FAIL] Encrypted consent retry with secondary failed or catalogEntriesDropped=false" << std::endl;
            return 1;
        }
#else
        std::cout << "  -> skipped (hooks off): encrypted consent prompt seam" << std::endl;
#endif
        win.currentViewer()->closeDocument();
    }

    std::cout << "[4] Testing busy guard (closeTab and closeEvent refused while busy)..." << std::endl;
    {
        // Generate a 10,000-page PDF so organizeDocumentToFile takes >50ms while nested event loop runs
        const QString bigPdf = tempDir.filePath(QStringLiteral("busy_10k.pdf"));
        {
            QByteArray pdfBytes("%PDF-1.4\n1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
            QList<qint64> offsets;
            offsets << 0 << 9;
            constexpr int kPages = 10000;
            QByteArray kids;
            for (int i = 0; i < kPages; ++i) kids += QByteArray::number(3 + i) + " 0 R ";
            offsets << pdfBytes.size();
            pdfBytes += "2 0 obj\n<< /Type /Pages /Count " + QByteArray::number(kPages) + " /Kids [ " + kids + "] >>\nendobj\n";
            for (int i = 0; i < kPages; ++i) {
                offsets << pdfBytes.size();
                pdfBytes += QByteArray::number(3 + i) + " 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] >>\nendobj\n";
            }
            const qint64 xrefPos = pdfBytes.size();
            pdfBytes += "xref\n0 " + QByteArray::number(3 + kPages) + "\n0000000000 65535 f \n";
            for (int i = 1; i < offsets.size(); ++i) pdfBytes += QByteArray::number(offsets[i]).rightJustified(10, '0') + " 00000 n \n";
            pdfBytes += "trailer\n<< /Size " + QByteArray::number(3 + kPages) + " /Root 1 0 R >>\nstartxref\n" + QByteArray::number(xrefPos) + "\n%%EOF\n";
            QFile f(bigPdf);
            if (!f.open(QIODevice::WriteOnly)) return 1;
            f.write(pdfBytes);
        }

        ui::MainWindow win;
        win.openFile(bigPdf);
        if (!waitForLoaded(win.currentViewer())) {
            std::cerr << "[FAIL] Failed to open busy_10k.pdf" << std::endl;
            return 1;
        }
        std::vector<pdf::PageSpec> specs;
        specs.reserve(9999);
        for (int i = 1; i < 10000; ++i) specs.push_back({i, 90});

        bool checkedWhileBusy = false;
        bool closeRefused = false;
        bool tabCloseRefused = false;
#ifdef PDF_WORKER_TEST_HOOKS
        bool checkedBeforeValidation = false;
        bool valCloseRefused = false;
        bool valTabCloseRefused = false;
#endif

        auto verifyBusyRefusesClose = [&](bool& cRefused, bool& tRefused) {
            const int beforeTabs = win.documentTabs()->count();
            win.closeTab(0);
            tRefused = (win.documentTabs()->count() == beforeTabs) && win.currentViewer()->isDocumentOpen();
            QCloseEvent ev;
            QCoreApplication::sendEvent(&win, &ev);
            cRefused = !ev.isAccepted();
        };

        QTimer::singleShot(10, &win, [&]() {
            if (win.isWorkerBusy()) {
                checkedWhileBusy = true;
                verifyBusyRefusesClose(closeRefused, tabCloseRefused);
            }
        });
#ifdef PDF_WORKER_TEST_HOOKS
        win.setOrganizeBeforeValidationHookForTesting([&]() {
            if (win.isWorkerBusy()) {
                checkedBeforeValidation = true;
                verifyBusyRefusesClose(valCloseRefused, valTabCloseRefused);
            }
        });
#else
        std::cout << "  -> skipped (hooks off): pre-validation busy-guard hook" << std::endl;
#endif

        ui::MainWindow::OrganizeOutcome busyOut;
        if (!win.organizeDocumentToFile(tempDir.filePath(QStringLiteral("busy_out.pdf")), specs, {}, &busyOut)) {
            std::cerr << "[FAIL] busy_10k organizeDocumentToFile failed: " << busyOut.errorMessage.toStdString() << std::endl;
            return 1;
        }
        if (!checkedWhileBusy || !closeRefused || !tabCloseRefused) {
            std::cerr << "[FAIL] Busy guard check failed (checked=" << checkedWhileBusy
                      << ", closeRefused=" << closeRefused
                      << ", tabCloseRefused=" << tabCloseRefused << ")" << std::endl;
            return 1;
        }
#ifdef PDF_WORKER_TEST_HOOKS
        if (!checkedBeforeValidation || !valCloseRefused || !valTabCloseRefused) {
            std::cerr << "[FAIL] Pre-validation busy guard check failed (valChecked=" << checkedBeforeValidation
                      << ", valCloseRefused=" << valCloseRefused
                      << ", valTabCloseRefused=" << valTabCloseRefused << ")" << std::endl;
            return 1;
        }
#endif

        // Busy guard also holds during a cross-document flow with secondaries
        {
            checkedWhileBusy = false;
            closeRefused = false;
            tabCloseRefused = false;
#ifdef PDF_WORKER_TEST_HOOKS
            checkedBeforeValidation = false;
            valCloseRefused = false;
            valTabCloseRefused = false;
#endif
            const QString busySec = resolveFixture(QStringLiteral("page_org_merge_a.pdf"));
            std::vector<pdf::PageSpec> secSpecs;
            secSpecs.reserve(10000);
            secSpecs.push_back({0, 0, 1});
            for (int i = 1; i < 10000; ++i) secSpecs.push_back({i, 0, 0});

            QTimer::singleShot(10, &win, [&]() {
                if (win.isWorkerBusy()) {
                    checkedWhileBusy = true;
                    verifyBusyRefusesClose(closeRefused, tabCloseRefused);
                }
            });
            ui::MainWindow::OrganizeOutcome busySecOut;
            if (!win.organizeDocumentToFile(tempDir.filePath(QStringLiteral("busy_sec_out.pdf")),
                                            secSpecs, {busySec}, {}, &busySecOut)) {
                std::cerr << "[FAIL] busy_10k with secondary organizeDocumentToFile failed: "
                          << busySecOut.errorMessage.toStdString() << std::endl;
                return 1;
            }
            if (!checkedWhileBusy || !closeRefused || !tabCloseRefused) {
                std::cerr << "[FAIL] Busy guard check with secondary failed" << std::endl;
                return 1;
            }
#ifdef PDF_WORKER_TEST_HOOKS
            if (!checkedBeforeValidation || !valCloseRefused || !valTabCloseRefused) {
                std::cerr << "[FAIL] Pre-validation busy guard check with secondary failed" << std::endl;
                return 1;
            }
#endif
        }

        std::cout << "[5] Testing 10,000-page OrganizePagesDialog responsiveness, incremental delete, & LRU cache bound..." << std::endl;
        {
            QElapsedTimer dlgTimer;
            dlgTimer.start();
            ui::OrganizePagesDialog dlg(win.currentViewer());
            dlg.show();
            QCoreApplication::processEvents();
            const qint64 dlgMs = dlgTimer.elapsed();
            if (dlgMs > 2000 || dlg.requestedThumbnailCount() > 100) {
                std::cerr << "[FAIL] 10k dialog too slow or requested too many thumbnails (ms="
                          << dlgMs << ", reqs=" << dlg.requestedThumbnailCount() << ")" << std::endl;
                return 1;
            }
            const QImage dummyThumb(128, 160, QImage::Format_RGB32);
            for (int i = 0; i < 300; ++i) {
                dlg.injectThumbnailForTesting(i, dummyThumb);
            }
            if (dlg.rawThumbnailCacheSize() != ui::OrganizePagesDialog::kMaxCachedThumbnails) {
                std::cerr << "[FAIL] Dialog LRU cache exceeded bound: " << dlg.rawThumbnailCacheSize() << std::endl;
                return 1;
            }

            // Incremental delete must remove only the deleted row without rebuilding the remaining 9,999 items
            QListWidget* list = nullptr;
            for (auto* lw : dlg.findChildren<QListWidget*>()) {
                if (lw->count() == 10000) {
                    list = lw;
                    break;
                }
            }
            QPushButton* deleteBtn = nullptr;
            for (auto* btn : dlg.findChildren<QPushButton*>()) {
                if (btn->text().contains(QStringLiteral("Delete"))) {
                    deleteBtn = btn;
                    break;
                }
            }
            if (!list || !deleteBtn || list->count() != 10000) {
                std::cerr << "[FAIL] Could not locate list or Delete button in 10k dialog" << std::endl;
                return 1;
            }
            QListWidgetItem* survivingItem = list->item(1);
            list->item(0)->setSelected(true);
            deleteBtn->click();
            if (list->count() != 9999 || list->item(0) != survivingItem) {
                std::cerr << "[FAIL] Delete rebuilt all dialog rows instead of updating only affected rows" << std::endl;
                return 1;
            }
        }
        win.currentViewer()->closeDocument();
    }

    std::cout << "[5b] Testing imported dialog items never request thumbnails..." << std::endl;
    {
        ui::PdfViewerWidget viewer;
        if (viewer.openDocument(richPdf) != pdf::DocumentError::None || !waitForLoaded(&viewer)) {
            std::cerr << "[FAIL] Failed to open richPdf for imported thumbnail test" << std::endl;
            return 1;
        }
        const int primaryCount = viewer.pageCount();
        ui::OrganizePagesDialog dlg(&viewer);
        const QString mergeA = resolveFixture(QStringLiteral("page_org_merge_a.pdf"));
        constexpr int kImportedPages = 20;
        if (!dlg.insertSecondaryPagesForTesting(mergeA, mergeA, QStringLiteral("page_org_merge_a.pdf"),
                                                kImportedPages, 0, kImportedPages - 1, 0)) {
            std::cerr << "[FAIL] insertSecondaryPagesForTesting failed" << std::endl;
            return 1;
        }
        dlg.show();
        QCoreApplication::processEvents();
        // Only the primary pages may trigger thumbnail requests; the 20 imported pages (0..19) must not
        if (dlg.plan().count() != primaryCount + kImportedPages ||
            dlg.requestedThumbnailCount() > static_cast<size_t>(primaryCount)) {
            std::cerr << "[FAIL] Imported dialog items triggered thumbnail requests (total="
                      << dlg.plan().count() << ", primary=" << primaryCount
                      << ", reqs=" << dlg.requestedThumbnailCount() << ")" << std::endl;
            return 1;
        }
        // Deleting all imported items removes the secondary source cleanly
        QListWidget* list = nullptr;
        for (auto* lw : dlg.findChildren<QListWidget*>()) {
            if (lw->count() == primaryCount + kImportedPages) {
                list = lw;
                break;
            }
        }
        QPushButton* deleteBtn = nullptr;
        for (auto* btn : dlg.findChildren<QPushButton*>()) {
            if (btn->text().contains(QStringLiteral("Delete"))) {
                deleteBtn = btn;
                break;
            }
        }
        if (!list || !deleteBtn) {
            std::cerr << "[FAIL] Missing controls in imported dialog test" << std::endl;
            return 1;
        }
        list->clearSelection();
        for (int i = 0; i < kImportedPages; ++i) {
            list->item(i)->setSelected(true);
        }
        deleteBtn->click();
        if (dlg.plan().count() != primaryCount || !dlg.plan().secondarySources().empty()) {
            std::cerr << "[FAIL] Deleting imported dialog items did not compact secondary sources" << std::endl;
            return 1;
        }
        viewer.closeDocument();
    }

    std::cout << "[6] Testing thumbnail requestTag isolation (rotated sidebar vs dialog in-flight)..." << std::endl;
    {
        ui::PdfViewerWidget viewer;
        if (viewer.openDocument(richPdf) != pdf::DocumentError::None || !waitForLoaded(&viewer)) {
            std::cerr << "[FAIL] Failed to open richPdf for thumbnail tag test" << std::endl;
            return 1;
        }
        viewer.setRotation(90);

        int sidebarReadyCount = 0;
        int sidebarLastPage = -1;
        int dialogReadyCount = 0;
        QObject::connect(&viewer, &ui::PdfViewerWidget::thumbnailReady, &viewer, [&](int page, const QImage&) {
            ++sidebarReadyCount;
            sidebarLastPage = page;
        });
        QObject::connect(&viewer, &ui::PdfViewerWidget::organizeThumbnailReady, &viewer, [&](int, const QImage&) {
            ++dialogReadyCount;
        });

        // 6a: Sidebar request in flight when dialog session opens -> still routed to sidebar, never dialog
        viewer.requestThumbnail(0, 130);
        const uint64_t tag = viewer.beginOrganizeThumbnailSession();
        QElapsedTimer t;
        t.start();
        while (sidebarReadyCount == 0 && t.elapsed() < 5000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        if (sidebarReadyCount != 1 || sidebarLastPage != 0 || dialogReadyCount != 0) {
            std::cerr << "[FAIL] 6a: in-flight sidebar thumbnail misrouted (sidebar=" << sidebarReadyCount
                      << ", dialog=" << dialogReadyCount << ")" << std::endl;
            return 1;
        }

        // 6b: Dialog request in flight when dialog closes -> discarded, never reaches rotated sidebar
        sidebarReadyCount = 0;
        dialogReadyCount = 0;
        viewer.requestUnrotatedThumbnail(1, 128, tag);
        viewer.endOrganizeThumbnailSession(tag);
        t.restart();
        while (t.elapsed() < 300) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        if (sidebarReadyCount != 0 || dialogReadyCount != 0) {
            std::cerr << "[FAIL] 6b: stale dialog thumbnail leaked after close (sidebar=" << sidebarReadyCount
                      << ", dialog=" << dialogReadyCount << ")" << std::endl;
            return 1;
        }
        viewer.closeDocument();
    }

    std::cout << "[7] Testing validateOrganizedOutput (<16B, early-%%EOF tail check, corrupt PDF)..." << std::endl;
    {
        // < 16 bytes
        const QString tinyPdf = tempDir.filePath(QStringLiteral("tiny.pdf"));
        {
            QFile f(tinyPdf);
            if (!f.open(QIODevice::WriteOnly)) return 1;
            f.write("%PDF-1.4\n%%EOF\n"); // 15 bytes
        }
        QByteArray bytes;
        QString err;
        if (ui::MainWindow::validateOrganizedOutput(tinyPdf, static_cast<uint64_t>(QFileInfo(tinyPdf).size()), 1, bytes, &err) ||
            !err.contains(QStringLiteral("PDF structure validation"))) {
            std::cerr << "[FAIL] validateOrganizedOutput failed <16-byte structure check (err=" << err.toStdString() << ")" << std::endl;
            return 1;
        }

        // Only %%EOF is near the start, followed by 4 KB of trailing data (outside final 1024 bytes)
        const QString earlyEofPdf = tempDir.filePath(QStringLiteral("early_eof.pdf"));
        {
            QFile f(earlyEofPdf);
            if (!f.open(QIODevice::WriteOnly)) return 1;
            f.write("%PDF-1.4\n%%EOF\n");
            f.write(QByteArray(4096, ' '));
        }
        err.clear();
        if (ui::MainWindow::validateOrganizedOutput(earlyEofPdf, static_cast<uint64_t>(QFileInfo(earlyEofPdf).size()), 1, bytes, &err) ||
            !err.contains(QStringLiteral("PDF structure validation"))) {
            std::cerr << "[FAIL] validateOrganizedOutput failed tail %%EOF structure check (err=" << err.toStdString() << ")" << std::endl;
            return 1;
        }

        const QString badPdf = tempDir.filePath(QStringLiteral("corrupt.pdf"));
        {
            QFile f(badPdf);
            if (!f.open(QIODevice::WriteOnly)) return 1;
            f.write("%PDF-1.4\ngarbage\n%%EOF\n");
        }
        err.clear();
        if (ui::MainWindow::validateOrganizedOutput(badPdf, static_cast<uint64_t>(QFileInfo(badPdf).size()), 1, bytes, &err)) {
            std::cerr << "[FAIL] validateOrganizedOutput accepted corrupt PDF" << std::endl;
            return 1;
        }
    }

    std::cout << "ALL ORGANIZE PAGES TESTS PASSED!" << std::endl;
    return 0;
}

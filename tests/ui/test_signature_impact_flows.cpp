#include "ui/MainWindow.h"
#include "ui/OrganizePagesDialog.h"
#include "ui/PdfViewerWidget.h"
#include "ui/SignatureImpactAdvisor.h"
#include "ui/SplitPagesDialog.h"

#include <QApplication>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDialogButtonBox>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QFrame>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QTemporaryDir>
#include <QTimer>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace ui;
using namespace pdf::sig;

#define REQUIRE(cond)                                                                         \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__ << " ("        \
                      << __func__ << "): " << #cond << "\n";                                  \
            std::exit(1);                                                                     \
        }                                                                                     \
    } while (0)

#define REQUIRE_EQ(a, b)                                                                      \
    do {                                                                                      \
        if (!((a) == (b))) {                                                                  \
            std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__ << " ("        \
                      << __func__ << "): " << #a << " != " << #b << "\n";                     \
            std::exit(1);                                                                     \
        }                                                                                     \
    } while (0)

#define REQUIRE_MSG(cond, msg)                                                                \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__ << " ("        \
                      << __func__ << "): " << (msg) << "\n";                                  \
            std::exit(1);                                                                     \
        }                                                                                     \
    } while (0)

constexpr int64_t kFixedEvalTimeUnix = 1800057600LL;  // 2027-01-15T00:00:00Z

bool containsWord(std::string_view haystack, std::string_view word) {
    std::string h;
    h.reserve(haystack.size());
    for (unsigned char c : haystack) h.push_back(static_cast<char>(std::tolower(c)));
    std::string w;
    w.reserve(word.size());
    for (unsigned char c : word) w.push_back(static_cast<char>(std::tolower(c)));
    size_t pos = 0;
    while ((pos = h.find(w, pos)) != std::string::npos) {
        const bool leftOk = (pos == 0) || !std::isalnum(static_cast<unsigned char>(h[pos - 1]));
        const size_t end = pos + w.size();
        const bool rightOk = (end == h.size()) || !std::isalnum(static_cast<unsigned char>(h[end]));
        if (leftOk && rightOk) return true;
        ++pos;
    }
    return false;
}

QByteArray fileSha256(const QString& path) {
    QFile f(path);
    REQUIRE(f.open(QIODevice::ReadOnly));
    QCryptographicHash h(QCryptographicHash::Sha256);
    h.addData(f.readAll());
    return h.result();
}

bool copyFile(const QString& src, const QString& dst) {
    QFile::remove(dst);
    return QFile::copy(src, dst);
}

QString createCombinedCaBundle(const QString& fixtureDir, const QTemporaryDir& tempDir) {
    QByteArray combined;
    for (const char* name : {"root.crt", "root_t59.crt"}) {
        QFile f(QDir(fixtureDir).filePath(QString::fromLatin1(name)));
        REQUIRE(f.open(QIODevice::ReadOnly));
        combined.append(f.readAll());
        if (!combined.endsWith('\n')) combined.append('\n');
    }
    const QString outPath = tempDir.filePath(QStringLiteral("impact_combined_ca.pem"));
    QFile out(outPath);
    REQUIRE(out.open(QIODevice::WriteOnly | QIODevice::Truncate));
    REQUIRE(out.write(combined) == combined.size());
    out.close();
    return outPath;
}

bool waitForMetadataReady(PdfViewerWidget& viewer, int timeoutMs = 10000) {
    if (viewer.isSignatureMetadataReady()) {
        return true;
    }
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    bool got = false;
    auto conn = QObject::connect(&viewer, &PdfViewerWidget::signatureMetadataReady, &loop,
                                 [&](int, uint32_t) {
                                     got = true;
                                     loop.quit();
                                 });
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    timer.start(timeoutMs);
    loop.exec();
    QObject::disconnect(conn);
    return got || viewer.isSignatureMetadataReady();
}

bool waitForVerificationComplete(PdfViewerWidget& viewer, int timeoutMs = 15000) {
    auto isDone = [&]() {
        const auto st = viewer.signatureReport().status;
        return st == SignatureReportStatus::Completed ||
               st == SignatureReportStatus::NoSignatures ||
               st == SignatureReportStatus::DocumentChanged ||
               st == SignatureReportStatus::Unavailable ||
               st == SignatureReportStatus::MetadataFailed;
    };
    if (isDone()) {
        return true;
    }
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    auto conn = QObject::connect(&viewer, &PdfViewerWidget::signatureReportChanged, &loop, [&]() {
        if (isDone()) {
            loop.quit();
        }
    });
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    timer.start(timeoutMs);
    loop.exec();
    QObject::disconnect(conn);
    return isDone();
}

void configureViewerTestEnv(PdfViewerWidget& viewer, const QString& combinedCaPath) {
#ifdef PDF_WORKER_TEST_HOOKS
    viewer.signatureServiceForTesting().setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
    viewer.signatureServiceForTesting().setCaBundleEnvOverrideForTesting(
        CaBundleEnv{combinedCaPath.toStdString()});
#else
    (void)viewer;
    qputenv("SSL_CERT_FILE", combinedCaPath.toUtf8());
#endif
}

// Encodes UTF-16BE PDF hex string <FEFF...> for arbitrary Unicode strings (including BiDi & newlines).
std::string toPdfUtf16BeHex(const QString& text) {
    std::string out = "<FEFF";
    for (QChar ch : text) {
        char buf[8]{};
        std::snprintf(buf, sizeof(buf), "%04X", static_cast<unsigned>(ch.unicode()));
        out += buf;
    }
    out += ">";
    return out;
}

// Builds a minimal valid multi-page structurally signed PDF with an optional hostile /Reason and /Name.
QString buildMultiPageSignedPdf(const QTemporaryDir& tempDir,
                                const QString& fileName,
                                int pageCount,
                                const QString& reasonText,
                                const QString& signerNamePdf) {
    REQUIRE(pageCount >= 1);
    std::string pdf = "%PDF-1.4\n";
    std::vector<size_t> offsets;
    auto addObj = [&](int num, const std::string& body) {
        if (offsets.size() <= static_cast<size_t>(num)) offsets.resize(static_cast<size_t>(num) + 1, 0);
        offsets[static_cast<size_t>(num)] = pdf.size();
        pdf += std::to_string(num) + " 0 obj\n" + body + "\nendobj\n";
    };

    const int firstPageObj = 3;
    const int contentObj = firstPageObj + pageCount;
    const int annotObj = contentObj + 1;
    const int sigObj = annotObj + 1;

    std::string kids;
    for (int i = 0; i < pageCount; ++i) {
        if (i > 0) kids += " ";
        kids += std::to_string(firstPageObj + i) + " 0 R";
    }

    addObj(1, "<< /Type /Catalog /Pages 2 0 R /AcroForm << /SigFlags 3 /Fields [" +
                  std::to_string(annotObj) + " 0 R] >> >>");
    addObj(2, "<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(pageCount) + " >>");
    for (int i = 0; i < pageCount; ++i) {
        std::string extra = (i == 0) ? (" /Annots [" + std::to_string(annotObj) + " 0 R]") : "";
        addObj(firstPageObj + i,
               "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents " +
                   std::to_string(contentObj) + " 0 R" + extra + " >>");
    }
    addObj(contentObj, "<< /Length 0 >>\nstream\n\nendstream");
    addObj(annotObj, "<< /Type /Annot /Subtype /Widget /FT /Sig /T (TestSig1) /Rect [0 0 10 10] /P " +
                         std::to_string(firstPageObj) + " 0 R /V " + std::to_string(sigObj) + " 0 R >>");

    std::string sigBody =
        "<< /Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached "
        "/ByteRange [0 10 20 10] /Contents <30020500> /M (D:20270110120000Z)";
    if (!reasonText.isEmpty()) {
        sigBody += " /Reason " + toPdfUtf16BeHex(reasonText);
    }
    if (!signerNamePdf.isEmpty()) {
        sigBody += " /Name " + toPdfUtf16BeHex(signerNamePdf);
    }
    sigBody += " >>";
    addObj(sigObj, sigBody);

    const size_t xrefOffset = pdf.size();
    const int objCount = sigObj + 1;
    pdf += "xref\n0 " + std::to_string(objCount) + "\n0000000000 65535 f \n";
    for (int i = 1; i < objCount; ++i) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", offsets[static_cast<size_t>(i)]);
        pdf += buf;
    }
    pdf += "trailer\n<< /Size " + std::to_string(objCount) + " /Root 1 0 R >>\nstartxref\n" +
           std::to_string(xrefOffset) + "\n%%EOF\n";

    const QString outPath = tempDir.filePath(fileName);
    QFile f(outPath);
    REQUIRE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    REQUIRE(f.write(pdf.data(), static_cast<qint64>(pdf.size())) == static_cast<qint64>(pdf.size()));
    f.close();
    return outPath;
}

// ============================================================================
// [1] Signature count and DocMDP level available WITHOUT verification (runs in all builds)
// ============================================================================
void testMetadataWithoutVerification(const QString& fixtureDir, const QString& samplePdf) {
    std::cout << "[1] Testing signature count and DocMDP level are populated with verification OFF...\n";
    MainWindow win;
    win.setSignatureVerificationEnabled(false);
    REQUIRE(!win.isSignatureVerificationEnabled());
    auto* viewer = win.currentViewer();
    REQUIRE(viewer != nullptr);
    REQUIRE(!viewer->isSignatureVerificationEnabled());

    // Valid signed fixture: count == 1, DocMDP == 0, report remains Idle.
    {
        const QString validPdf = QDir(fixtureDir).filePath(QStringLiteral("01_valid.pdf"));
        REQUIRE_EQ(viewer->openDocument(validPdf), pdf::DocumentError::None);
        REQUIRE(waitForMetadataReady(*viewer));
        REQUIRE_EQ(viewer->signatureCount(), 1);
        REQUIRE_EQ(viewer->docMdpPermission(), 0U);
        REQUIRE(!viewer->hasCertificationNoChanges());
        REQUIRE_EQ(viewer->signatureReport().status, SignatureReportStatus::Idle);
        viewer->closeDocument();
        REQUIRE_EQ(viewer->signatureCount(), 0);
        REQUIRE(!viewer->isSignatureMetadataReady());
    }

    // DocMDP /P 1 certification fixture: count == 1, hasCertificationNoChanges == true even with verification OFF!
    {
        const QString certPdf = QDir(fixtureDir).filePath(QStringLiteral("14_docmdp_cert_p1.pdf"));
        REQUIRE_EQ(viewer->openDocument(certPdf), pdf::DocumentError::None);
        REQUIRE(waitForMetadataReady(*viewer));
        REQUIRE_EQ(viewer->signatureCount(), 1);
        REQUIRE_EQ(viewer->docMdpPermission(), 1U);
        REQUIRE(viewer->hasCertificationNoChanges());
        REQUIRE_EQ(viewer->signatureReport().status, SignatureReportStatus::Idle);
        viewer->closeDocument();
    }

    // Two sequential signatures: count == 2.
    {
        const QString twoPdf = QDir(fixtureDir).filePath(QStringLiteral("13_two_sequential_sigs.pdf"));
        REQUIRE_EQ(viewer->openDocument(twoPdf), pdf::DocumentError::None);
        REQUIRE(waitForMetadataReady(*viewer));
        REQUIRE_EQ(viewer->signatureCount(), 2);
        viewer->closeDocument();
    }

    // Unsigned document: count == 0.
    {
        REQUIRE_EQ(viewer->openDocument(samplePdf), pdf::DocumentError::None);
        REQUIRE(waitForMetadataReady(*viewer));
        REQUIRE_EQ(viewer->signatureCount(), 0);
        REQUIRE(!viewer->hasCertificationNoChanges());
        viewer->closeDocument();
    }

    // Restore persisted setting for subsequent test sections.
    win.setSignatureVerificationEnabled(true);
}

// ============================================================================
// [2] Dialog inline notices, accessibility, keyboard tab order & first-edit bar (runs in all builds)
// ============================================================================
void testDialogsAccessibilityAndFirstEditBar(const QString& fixtureDir,
                                             const QString& samplePdf,
                                             const QString& combinedCaPath,
                                             const QTemporaryDir& tempDir) {
    std::cout << "[2] Testing Organize/Split inline notices, tab order, accessible names, and first-edit info bar...\n";

    // Dialog accessibility & tab order on OrganizePagesDialog and SplitPagesDialog.
    {
        MainWindow win;
        auto* viewer = win.currentViewer();
        configureViewerTestEnv(*viewer, combinedCaPath);
        REQUIRE_EQ(viewer->openDocument(samplePdf), pdf::DocumentError::None);
        REQUIRE(waitForMetadataReady(*viewer));

        OrganizePagesDialog orgDlg(viewer, &win);
        REQUIRE(orgDlg.signatureImpactNotice().isEmpty());
        auto* orgNotice = orgDlg.findChild<QLabel*>(QStringLiteral("organizeSignatureNotice"));
        REQUIRE(orgNotice != nullptr);
        REQUIRE_EQ(orgNotice->textFormat(), Qt::PlainText);
        REQUIRE(!orgNotice->accessibleName().trimmed().isEmpty());
        REQUIRE(orgNotice->isHidden());

        orgDlg.setSignatureImpactNotice(QStringLiteral("1 valid signature will be lost. <b>literal</b>"));
        REQUIRE(!orgNotice->isHidden());
        REQUIRE_EQ(orgNotice->textFormat(), Qt::PlainText);
        REQUIRE(orgDlg.signatureImpactNotice().contains(QStringLiteral("1 valid signature will be lost")));
        for (QPushButton* btn : orgDlg.findChildren<QPushButton*>()) {
            REQUIRE_MSG(!btn->accessibleName().trimmed().isEmpty(),
                        std::string("Missing accessibleName on OrganizePagesDialog button: ") +
                            btn->text().toStdString());
        }
        // Walk keyboard focus chain (Tab order) on OrganizePagesDialog to confirm controls are reachable.
        {
            auto* start = orgDlg.findChild<QPushButton*>();
            REQUIRE(start != nullptr);
            QWidget* cur = start;
            bool reachedButtonBox = false;
            for (int step = 0; step < 64 && cur != nullptr; ++step) {
                cur = cur->nextInFocusChain();
                if (qobject_cast<QDialogButtonBox*>(cur) || (cur && cur->parent() && qobject_cast<QDialogButtonBox*>(cur->parent()))) {
                    reachedButtonBox = true;
                    break;
                }
            }
            REQUIRE(reachedButtonBox);
        }

        SplitPagesDialog splitDlg(viewer->pageCount(), viewer->currentFilePath(), &win);
        REQUIRE(splitDlg.signatureImpactNotice().isEmpty());
        auto* splitNotice = splitDlg.findChild<QLabel*>(QStringLiteral("splitSignatureNotice"));
        REQUIRE(splitNotice != nullptr);
        REQUIRE_EQ(splitNotice->textFormat(), Qt::PlainText);
        REQUIRE(!splitNotice->accessibleName().trimmed().isEmpty());
        REQUIRE(splitNotice->isHidden());

        splitDlg.setSignatureImpactNotice(QStringLiteral("1 valid signature will be lost."));
        REQUIRE(!splitNotice->isHidden());
        for (QPushButton* btn : splitDlg.findChildren<QPushButton*>()) {
            REQUIRE_MSG(!btn->accessibleName().trimmed().isEmpty(),
                        std::string("Missing accessibleName on SplitPagesDialog button: ") +
                            btn->text().toStdString());
        }
        // Walk keyboard focus chain (Tab order) on SplitPagesDialog from splitMode through splitDialogButtons.
        {
            auto* modeWidget = splitDlg.findChild<QWidget*>(QStringLiteral("splitMode"));
            REQUIRE(modeWidget != nullptr);
            QWidget* cur = modeWidget;
            bool reachedPreview = false;
            bool reachedButtons = false;
            for (int step = 0; step < 64 && cur != nullptr; ++step) {
                cur = cur->nextInFocusChain();
                if (!cur) break;
                if (cur->objectName() == QStringLiteral("splitPreview")) reachedPreview = true;
                if (cur->objectName() == QStringLiteral("splitDialogButtons") ||
                    (cur->parent() && cur->parent()->objectName() == QStringLiteral("splitDialogButtons"))) {
                    reachedButtons = true;
                    break;
                }
            }
            REQUIRE(reachedPreview && reachedButtons);
        }
        viewer->closeDocument();
    }

    // First-edit non-blocking info bar on signed vs unsigned documents across rotate, crop, and annotation edits.
    {
        MainWindow win;
        win.resize(1000, 720);
        win.show();
        auto* viewer = win.currentViewer();
        configureViewerTestEnv(*viewer, combinedCaPath);

        auto* bar = win.findChild<QFrame*>(QStringLiteral("SignedEditInfoBar"));
        auto* barLabel = win.findChild<QLabel*>(QStringLiteral("SignedEditInfoLabel"));
        auto* dismissBtn = win.findChild<QPushButton*>(QStringLiteral("SignedEditDismissButton"));
        REQUIRE(bar != nullptr && barLabel != nullptr && dismissBtn != nullptr);
        REQUIRE_EQ(barLabel->textFormat(), Qt::PlainText);
        REQUIRE(!bar->accessibleName().trimmed().isEmpty());
        REQUIRE(!barLabel->accessibleName().trimmed().isEmpty());
        REQUIRE(!dismissBtn->accessibleName().trimmed().isEmpty());
        REQUIRE(bar->isHidden());

        // Unsigned document: rotate, crop, and annotation must NEVER show the signed-edit info bar.
        const QString unsignedCopy = tempDir.filePath(QStringLiteral("unsigned_edit_bar.pdf"));
        REQUIRE(copyFile(samplePdf, unsignedCopy));
        REQUIRE_EQ(viewer->openDocument(unsignedCopy), pdf::DocumentError::None);
        REQUIRE(waitForMetadataReady(*viewer));
        win.rotateCurrentPageClockwise();
        QCoreApplication::processEvents();
        REQUIRE(viewer->editLog().isDirty());
        REQUIRE(bar->isHidden());
        REQUIRE(viewer->cropPage(0, pdf::PageRect{20.0, 20.0, 300.0, 400.0}));
        QCoreApplication::processEvents();
        REQUIRE(bar->isHidden());
        REQUIRE(viewer->addSquareAnnotation(0, QRectF(72.0, 680.0, 60.0, 40.0)));
        QCoreApplication::processEvents();
        REQUIRE(bar->isHidden());
        viewer->closeDocument();

        // Signed document (01_valid.pdf): first persistent rotate shows info bar once; dismiss hides it;
        // second edit in same session does NOT re-show it.
        const QString signedCopy1 = tempDir.filePath(QStringLiteral("signed_bar_rotate.pdf"));
        REQUIRE(copyFile(QDir(fixtureDir).filePath(QStringLiteral("01_valid.pdf")), signedCopy1));
        REQUIRE_EQ(viewer->openDocument(signedCopy1), pdf::DocumentError::None);
        REQUIRE(waitForVerificationComplete(*viewer));
        REQUIRE(bar->isHidden());
        win.rotateCurrentPageClockwise();
        QCoreApplication::processEvents();
        REQUIRE(!bar->isHidden());
        REQUIRE(barLabel->text().contains(QStringLiteral("Saving will append changes after the signatures")));
        REQUIRE(barLabel->text().contains(QStringLiteral("1 valid signature")));
        dismissBtn->click();
        QCoreApplication::processEvents();
        REQUIRE(bar->isHidden());
        // Second edit in same session stays dismissed.
        REQUIRE(viewer->addSquareAnnotation(0, QRectF(72.0, 680.0, 60.0, 40.0)));
        QCoreApplication::processEvents();
        REQUIRE(bar->isHidden());
        viewer->closeDocument();

        // Signed document (14_docmdp_cert_p1.pdf) with persistent crop: shows certification no-changes note!
        const QString certCopy = tempDir.filePath(QStringLiteral("signed_bar_crop_cert.pdf"));
        REQUIRE(copyFile(QDir(fixtureDir).filePath(QStringLiteral("14_docmdp_cert_p1.pdf")), certCopy));
        REQUIRE_EQ(viewer->openDocument(certCopy), pdf::DocumentError::None);
        REQUIRE(waitForVerificationComplete(*viewer));
        REQUIRE(bar->isHidden());
        REQUIRE(viewer->cropPage(0, pdf::PageRect{20.0, 20.0, 300.0, 400.0}));
        QCoreApplication::processEvents();
        REQUIRE(!bar->isHidden());
        REQUIRE(barLabel->text().contains(QStringLiteral("certification signature")));
        REQUIRE(barLabel->text().contains(QStringLiteral("some viewers may reject the saved file")));
        // Undoing the only edit returns to clean and hides the bar.
        REQUIRE(viewer->undoEdit());
        QCoreApplication::processEvents();
        REQUIRE(bar->isHidden());
        viewer->closeDocument();

        // Signed document with verification OFF: annotation edit STILL shows the info bar with count!
        win.setSignatureVerificationEnabled(false);
        const QString signedOffCopy = tempDir.filePath(QStringLiteral("signed_bar_verif_off.pdf"));
        REQUIRE(copyFile(QDir(fixtureDir).filePath(QStringLiteral("01_valid.pdf")), signedOffCopy));
        REQUIRE_EQ(viewer->openDocument(signedOffCopy), pdf::DocumentError::None);
        REQUIRE(waitForMetadataReady(*viewer));
        REQUIRE(viewer->addSquareAnnotation(0, QRectF(72.0, 680.0, 60.0, 40.0)));
        QCoreApplication::processEvents();
        REQUIRE(!bar->isHidden());
        REQUIRE(barLabel->text().contains(QStringLiteral("1 digital signature")));
        REQUIRE(barLabel->text().contains(QStringLiteral("turned off")));
        viewer->closeDocument();
        REQUIRE(bar->isHidden());
        win.setSignatureVerificationEnabled(true);
    }
}

#ifdef PDF_WORKER_TEST_HOOKS

// ============================================================================
// [3] Full interactive flows via PDF_WORKER_TEST_HOOKS seams
// ============================================================================
void testSignedAndUnsignedFlows(const QString& fixtureDir,
                                const QString& samplePdf,
                                const QString& combinedCaPath,
                                const QTemporaryDir& tempDir) {
    std::cout << "[3] Testing all mutating flows (Save, Save As, Save-before-close, Organize, Split, Export Flattened, Redaction)...\n";

    struct CapturedPrompt {
        SignatureOperationKind op{SignatureOperationKind::SaveInPlace};
        SignatureImpactAdvice advice{};
    };

    // 3a. Valid signed fixture (01_valid.pdf): Save, Save a Copy, Save As, Save-before-close,
    //     Export Flattened, Redaction, Organize, and once-per-session rule.
    {
        MainWindow win;
        win.setSuppressCompletionDialogsForTesting(true);
        auto* viewer = win.currentViewer();
        configureViewerTestEnv(*viewer, combinedCaPath);

        const QString docCopy = tempDir.filePath(QStringLiteral("flow_valid_01.pdf"));
        REQUIRE(copyFile(QDir(fixtureDir).filePath(QStringLiteral("01_valid.pdf")), docCopy));
        const QByteArray origHash = fileSha256(docCopy);

        REQUIRE_EQ(viewer->openDocument(docCopy), pdf::DocumentError::None);
        REQUIRE(waitForVerificationComplete(*viewer));
        REQUIRE_EQ(viewer->signatureCount(), 1);
        REQUIRE_EQ(viewer->signatureReport().status, SignatureReportStatus::Completed);

        std::vector<CapturedPrompt> prompts;
        MainWindow::SignatureImpactPromptChoice nextChoice = MainWindow::SignatureImpactPromptChoice::Cancel;
        win.setSignatureImpactPromptForTesting([&](SignatureOperationKind op, const SignatureImpactAdvice& advice) {
            prompts.push_back({op, advice});
            return nextChoice;
        });

        QString nextSavePath;
        win.setSavePathPromptForTesting([&](const QString&, const QString&) { return nextSavePath; });

        // Organize Pages dialog notice
        const QString orgNotice = win.buildDialogSignatureNoticeForTesting(SignatureOperationKind::Organize);
        REQUIRE(orgNotice.contains(QStringLiteral("1 valid signature will be lost")));
        REQUIRE(orgNotice.contains(QStringLiteral("Organizing pages rewrites")));

        // Split PDF dialog notice
        const QString splitNotice = win.buildDialogSignatureNoticeForTesting(SignatureOperationKind::Split);
        REQUIRE(splitNotice.contains(QStringLiteral("1 valid signature will be lost")));
        REQUIRE(splitNotice.contains(QStringLiteral("Splitting rewrites pages to new files")));

        // --- Export Flattened: decline writes nothing; confirm writes new file ---
        const QString flatDeclined = tempDir.filePath(QStringLiteral("flat_declined.pdf"));
        nextSavePath = flatDeclined;
        nextChoice = MainWindow::SignatureImpactPromptChoice::Cancel;
        prompts.clear();
        win.exportFlattenedPdfAction();
        REQUIRE_EQ(prompts.size(), 1U);
        REQUIRE_EQ(prompts[0].op, SignatureOperationKind::ExportFlattened);
        REQUIRE_EQ(prompts[0].advice.severity, SignatureImpactSeverity::Destructive);
        REQUIRE(prompts[0].advice.body.find("1 valid signature will be lost.") != std::string::npos);
        REQUIRE(prompts[0].advice.body.find("Exporting a flattened PDF rewrites") != std::string::npos);
        REQUIRE(!QFileInfo::exists(flatDeclined));

        const QString flatConfirmed = tempDir.filePath(QStringLiteral("flat_confirmed.pdf"));
        nextSavePath = flatConfirmed;
        nextChoice = MainWindow::SignatureImpactPromptChoice::Confirm;
        prompts.clear();
        win.exportFlattenedPdfAction();
        REQUIRE_EQ(prompts.size(), 1U);
        REQUIRE(QFileInfo::exists(flatConfirmed));
        REQUIRE_EQ(fileSha256(docCopy), origHash);

        // --- Redaction: decline writes nothing; confirm writes redacted copy ---
        viewer->addStagedRedaction(0, pdf::ipc::RedactRect{50.0, 50.0, 120.0, 100.0});
        const QString redactDeclined = tempDir.filePath(QStringLiteral("redact_declined.pdf"));
        nextSavePath = redactDeclined;
        nextChoice = MainWindow::SignatureImpactPromptChoice::Cancel;
        prompts.clear();
        win.applyAndSaveRedactions();
        REQUIRE_EQ(prompts.size(), 1U);
        REQUIRE_EQ(prompts[0].op, SignatureOperationKind::Redaction);
        REQUIRE_EQ(prompts[0].advice.severity, SignatureImpactSeverity::Destructive);
        REQUIRE(prompts[0].advice.body.find("1 valid signature will be lost.") != std::string::npos);
        REQUIRE(prompts[0].advice.body.find("permanently rasterized into image-only pages") != std::string::npos);
        REQUIRE(prompts[0].advice.body.find("Signatures are removed and are not carried into the new file") != std::string::npos);
        REQUIRE(!QFileInfo::exists(redactDeclined));
        REQUIRE(viewer->hasStagedRedactions());

        const QString redactConfirmed = tempDir.filePath(QStringLiteral("redact_confirmed.pdf"));
        nextSavePath = redactConfirmed;
        nextChoice = MainWindow::SignatureImpactPromptChoice::Confirm;
        prompts.clear();
        win.applyAndSaveRedactions();
        REQUIRE_EQ(prompts.size(), 1U);
        REQUIRE(QFileInfo::exists(redactConfirmed));
        REQUIRE(!viewer->hasStagedRedactions());
        REQUIRE_EQ(fileSha256(docCopy), origHash);

        // --- Organize: worker still refuses without allowInvalidateSignatures; consent prompt uses advisor ---
        const QString orgNoConsent = tempDir.filePath(QStringLiteral("org_no_consent.pdf"));
        MainWindow::OrganizeOutcome orgOut;
        REQUIRE(!win.organizeDocumentToFile(orgNoConsent, {{0, 0, 0}}, {}, &orgOut));
        REQUIRE_EQ(orgOut.status, pdf::OrganizeStatus::SignedNotAcknowledged);
        REQUIRE(!QFileInfo::exists(orgNoConsent));

        nextChoice = MainWindow::SignatureImpactPromptChoice::Cancel;
        prompts.clear();
        REQUIRE(!win.runOrganizeWithConsent(orgNoConsent, {{0, 0, 0}}, &orgOut));
        REQUIRE_EQ(prompts.size(), 1U);
        REQUIRE_EQ(prompts[0].op, SignatureOperationKind::Organize);
        REQUIRE_EQ(prompts[0].advice.severity, SignatureImpactSeverity::Destructive);
        REQUIRE(prompts[0].advice.body.find("1 valid signature will be lost.") != std::string::npos);
        REQUIRE(prompts[0].advice.body.find("Organizing pages rewrites") != std::string::npos);
        REQUIRE(!QFileInfo::exists(orgNoConsent));

        const QString orgConfirmed = tempDir.filePath(QStringLiteral("org_confirmed.pdf"));
        nextChoice = MainWindow::SignatureImpactPromptChoice::Confirm;
        prompts.clear();
        REQUIRE(win.runOrganizeWithConsent(orgConfirmed, {{0, 0, 0}}, &orgOut));
        REQUIRE_EQ(prompts.size(), 1U);
        REQUIRE_EQ(orgOut.status, pdf::OrganizeStatus::Ok);
        REQUIRE(QFileInfo::exists(orgConfirmed));
        REQUIRE_EQ(fileSha256(docCopy), origHash);

        // --- Save In Place: decline writes nothing; SaveCopy writes separate copy; Confirm saves in place ---
        REQUIRE(viewer->addSquareAnnotation(0, QRectF(72.0, 680.0, 60.0, 40.0)));
        nextChoice = MainWindow::SignatureImpactPromptChoice::Cancel;
        prompts.clear();
        REQUIRE(!win.saveCurrentDocumentWithImpactForTesting(/*forceSaveAs=*/false));
        REQUIRE_EQ(prompts.size(), 1U);
        REQUIRE_EQ(prompts[0].op, SignatureOperationKind::SaveInPlace);
        REQUIRE_EQ(prompts[0].advice.severity, SignatureImpactSeverity::Warning);
        REQUIRE(prompts[0].advice.offerSaveCopy);
        REQUIRE(prompts[0].advice.body.find("This document has 1 valid signature.") != std::string::npos);
        REQUIRE(prompts[0].advice.body.find("appends changes incrementally") != std::string::npos);
        REQUIRE_EQ(fileSha256(docCopy), origHash);

        // Offer Save a Copy from SaveInPlace dialog -> writes copy, leaves original untouched!
        const QString savedCopyPath = tempDir.filePath(QStringLiteral("flow_valid_copy.pdf"));
        nextSavePath = savedCopyPath;
        nextChoice = MainWindow::SignatureImpactPromptChoice::SaveCopy;
        prompts.clear();
        REQUIRE(win.saveCurrentDocumentWithImpactForTesting(/*forceSaveAs=*/false));
        REQUIRE_EQ(prompts.size(), 1U);
        REQUIRE(QFileInfo::exists(savedCopyPath));
        REQUIRE_EQ(fileSha256(docCopy), origHash);
        viewer->closeDocument();
    }

    // 3b. Once-per-document-per-session rule + situation change re-prompts + Save As + Save-before-close
    {
        MainWindow win;
        auto* viewer = win.currentViewer();
        configureViewerTestEnv(*viewer, combinedCaPath);
        win.setSignatureVerificationEnabled(false);  // Keeps verification state stable as Disabled for repeat saves

        const QString docCopy = tempDir.filePath(QStringLiteral("flow_once_per_session.pdf"));
        REQUIRE(copyFile(QDir(fixtureDir).filePath(QStringLiteral("01_valid.pdf")), docCopy));
        REQUIRE_EQ(viewer->openDocument(docCopy), pdf::DocumentError::None);
        REQUIRE(waitForMetadataReady(*viewer));

        std::vector<CapturedPrompt> prompts;
        MainWindow::SignatureImpactPromptChoice nextChoice = MainWindow::SignatureImpactPromptChoice::Confirm;
        win.setSignatureImpactPromptForTesting([&](SignatureOperationKind op, const SignatureImpactAdvice& advice) {
            prompts.push_back({op, advice});
            return nextChoice;
        });
        QString nextSavePath;
        win.setSavePathPromptForTesting([&](const QString&, const QString&) { return nextSavePath; });

        // First in-place save with verification OFF: prompts once!
        REQUIRE(viewer->addSquareAnnotation(0, QRectF(72.0, 680.0, 60.0, 40.0)));
        REQUIRE(win.saveCurrentDocumentWithImpactForTesting(/*forceSaveAs=*/false));
        REQUIRE_EQ(prompts.size(), 1U);
        REQUIRE_EQ(prompts[0].op, SignatureOperationKind::SaveInPlace);
        REQUIRE_EQ(prompts[0].advice.severity, SignatureImpactSeverity::Info);
        REQUIRE(prompts[0].advice.body.find("1 digital signature") != std::string::npos);
        REQUIRE(prompts[0].advice.body.find("turned off") != std::string::npos);
        REQUIRE(waitForMetadataReady(*viewer));

        // Second in-place save in same session, same situation -> MUST NOT re-prompt!
        REQUIRE(viewer->addSquareAnnotation(0, QRectF(150.0, 680.0, 60.0, 40.0)));
        REQUIRE(win.saveCurrentDocumentWithImpactForTesting(/*forceSaveAs=*/false));
        REQUIRE_EQ(prompts.size(), 1U);
        REQUIRE(waitForMetadataReady(*viewer));

        // Change the situation: enable verification so state moves from Disabled -> Complete!
        win.setSignatureVerificationEnabled(true);
        REQUIRE(waitForVerificationComplete(*viewer));
        REQUIRE(viewer->addSquareAnnotation(0, QRectF(230.0, 680.0, 60.0, 40.0)));
        REQUIRE(win.saveCurrentDocumentWithImpactForTesting(/*forceSaveAs=*/false));
        REQUIRE_EQ(prompts.size(), 2U);
        REQUIRE_EQ(prompts[1].advice.severity, SignatureImpactSeverity::Warning);
        REQUIRE(waitForVerificationComplete(*viewer));

        // Save As to a new path -> SaveAs prompt (not SaveInPlace) on a fresh document reopen.
        viewer->closeDocument();
        REQUIRE_EQ(viewer->openDocument(docCopy), pdf::DocumentError::None);
        REQUIRE(waitForVerificationComplete(*viewer));
        const QString saveAsDest = tempDir.filePath(QStringLiteral("flow_save_as_dest.pdf"));
        nextSavePath = saveAsDest;
        nextChoice = MainWindow::SignatureImpactPromptChoice::Cancel;
        REQUIRE(!win.saveCurrentDocumentWithImpactForTesting(/*forceSaveAs=*/true));
        REQUIRE_EQ(prompts.size(), 3U);
        REQUIRE_EQ(prompts[2].op, SignatureOperationKind::SaveAs);
        REQUIRE(!prompts[2].advice.offerSaveCopy);
        REQUIRE(!QFileInfo::exists(saveAsDest));

        nextChoice = MainWindow::SignatureImpactPromptChoice::Confirm;
        REQUIRE(win.saveCurrentDocumentWithImpactForTesting(/*forceSaveAs=*/true));
        REQUIRE_EQ(prompts.size(), 4U);
        REQUIRE(QFileInfo::exists(saveAsDest));
        REQUIRE(waitForVerificationComplete(*viewer));

        // Save-before-close prompt on dirty signed document: declining keeps tab open and dirty;
        // confirming saves and closes cleanly.
        win.addNewTab();
        auto* tabViewer = win.currentViewer();
        configureViewerTestEnv(*tabViewer, combinedCaPath);
        const QString closeDoc = tempDir.filePath(QStringLiteral("flow_close_dirty_signed.pdf"));
        REQUIRE(copyFile(QDir(fixtureDir).filePath(QStringLiteral("01_valid.pdf")), closeDoc));
        const QByteArray closeOrigHash = fileSha256(closeDoc);
        REQUIRE_EQ(tabViewer->openDocument(closeDoc), pdf::DocumentError::None);
        REQUIRE(waitForVerificationComplete(*tabViewer));
        REQUIRE(tabViewer->addSquareAnnotation(0, QRectF(72.0, 680.0, 50.0, 35.0)));

        prompts.clear();
        nextChoice = MainWindow::SignatureImpactPromptChoice::Cancel;
        QTimer::singleShot(0, []() {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                if (auto* saveBtn = box->button(QMessageBox::Save)) {
                    saveBtn->click();
                }
            }
        });
        win.closeCurrentTab();
        REQUIRE_EQ(prompts.size(), 1U);
        REQUIRE_EQ(prompts[0].op, SignatureOperationKind::SaveInPlace);
        REQUIRE_EQ(win.tabCount(), 2);
        REQUIRE(tabViewer->editLog().isDirty());
        REQUIRE_EQ(fileSha256(closeDoc), closeOrigHash);

        nextChoice = MainWindow::SignatureImpactPromptChoice::Confirm;
        QTimer::singleShot(0, []() {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                if (auto* saveBtn = box->button(QMessageBox::Save)) {
                    saveBtn->click();
                }
            }
        });
        win.closeCurrentTab();
        REQUIRE_EQ(prompts.size(), 2U);
        REQUIRE_EQ(win.tabCount(), 1);
        REQUIRE(fileSha256(closeDoc) != closeOrigHash);
        win.currentViewer()->closeDocument();
    }

    // 3c. Multi-part Split on a 3-page signed PDF: asks ONCE per split run, worker refuses without consent!
    {
        MainWindow win;
        auto* viewer = win.currentViewer();
        const QString threePageSigned = buildMultiPageSignedPdf(
            tempDir, QStringLiteral("signed_3pages.pdf"), 3, QStringLiteral("Multi-page test"), QString());
        REQUIRE_EQ(viewer->openDocument(threePageSigned), pdf::DocumentError::None);
        REQUIRE(waitForVerificationComplete(*viewer));
        REQUIRE_EQ(viewer->pageCount(), 3);
        REQUIRE_EQ(viewer->signatureCount(), 1);

        const std::vector<PageSplitPlan::Part> parts = {
            PageSplitPlan::Part{0, 0},
            PageSplitPlan::Part{1, 1},
            PageSplitPlan::Part{2, 2},
        };

        std::vector<CapturedPrompt> prompts;
        MainWindow::SignatureImpactPromptChoice nextChoice = MainWindow::SignatureImpactPromptChoice::Cancel;
        win.setSignatureImpactPromptForTesting([&](SignatureOperationKind op, const SignatureImpactAdvice& advice) {
            prompts.push_back({op, advice});
            return nextChoice;
        });

        // Decline Split consent: 1 prompt, 0 files written.
        const QString splitCancelDir = tempDir.filePath(QStringLiteral("split_cancel_out"));
        REQUIRE(QDir().mkpath(splitCancelDir));
        MainWindow::SplitOutcome splitOut;
        REQUIRE(!win.splitDocumentToFiles(splitCancelDir, QStringLiteral("part"), parts, {}, &splitOut));
        REQUIRE_EQ(prompts.size(), 1U);
        REQUIRE_EQ(prompts[0].op, SignatureOperationKind::Split);
        REQUIRE(prompts[0].advice.body.find("Splitting rewrites pages to new files") != std::string::npos);
        REQUIRE_EQ(splitOut.status, pdf::OrganizeStatus::SignedNotAcknowledged);
        REQUIRE_EQ(splitOut.partsWritten, 0);
        REQUIRE(QDir(splitCancelDir).entryList(QDir::Files).isEmpty());

        // Accept Split consent: STILL ONLY 1 prompt across ALL 3 parts! (kills "ask twice per split run"!)
        const QString splitOkDir = tempDir.filePath(QStringLiteral("split_ok_out"));
        REQUIRE(QDir().mkpath(splitOkDir));
        prompts.clear();
        nextChoice = MainWindow::SignatureImpactPromptChoice::Confirm;
        REQUIRE(win.splitDocumentToFiles(splitOkDir, QStringLiteral("part"), parts, {}, &splitOut));
        REQUIRE_EQ(prompts.size(), 1U);
        REQUIRE_EQ(prompts[0].op, SignatureOperationKind::Split);
        REQUIRE_EQ(splitOut.partsWritten, 3);
        REQUIRE_EQ(splitOut.outputPaths.size(), 3);
        viewer->closeDocument();
    }

    // 3d. Invalid signature fixture (02_tampered_content.pdf): Info severity, never says "valid"
    {
        MainWindow win;
        auto* viewer = win.currentViewer();
        configureViewerTestEnv(*viewer, combinedCaPath);
        const QString badPdf = QDir(fixtureDir).filePath(QStringLiteral("02_tampered_content.pdf"));
        REQUIRE_EQ(viewer->openDocument(badPdf), pdf::DocumentError::None);
        REQUIRE(waitForVerificationComplete(*viewer));
        REQUIRE_EQ(viewer->signatureReport().status, SignatureReportStatus::Completed);

        std::vector<CapturedPrompt> prompts;
        win.setSignatureImpactPromptForTesting([&](SignatureOperationKind op, const SignatureImpactAdvice& advice) {
            prompts.push_back({op, advice});
            return MainWindow::SignatureImpactPromptChoice::Cancel;
        });

        MainWindow::OrganizeOutcome orgOut;
        REQUIRE(!win.runOrganizeWithConsent(tempDir.filePath(QStringLiteral("bad_org.pdf")), {{0, 0, 0}}, &orgOut));
        REQUIRE_EQ(prompts.size(), 1U);
        REQUIRE_EQ(prompts[0].advice.severity, SignatureImpactSeverity::Info);
        REQUIRE(prompts[0].advice.body.find("1 signature is already invalid; this does not change that.") != std::string::npos);
        REQUIRE(!containsWord(prompts[0].advice.body, "valid"));
        REQUIRE(!containsWord(prompts[0].advice.title, "valid"));
        viewer->closeDocument();
    }

    // 3e. Certification DocMDP /P 1 fixture (14_docmdp_cert_p1.pdf): SaveInPlace and SaveAs include cert warning
    {
        MainWindow win;
        auto* viewer = win.currentViewer();
        configureViewerTestEnv(*viewer, combinedCaPath);
        const QString certCopy = tempDir.filePath(QStringLiteral("flow_cert_p1.pdf"));
        REQUIRE(copyFile(QDir(fixtureDir).filePath(QStringLiteral("14_docmdp_cert_p1.pdf")), certCopy));
        REQUIRE_EQ(viewer->openDocument(certCopy), pdf::DocumentError::None);
        REQUIRE(waitForVerificationComplete(*viewer));
        REQUIRE(viewer->hasCertificationNoChanges());

        std::vector<CapturedPrompt> prompts;
        win.setSignatureImpactPromptForTesting([&](SignatureOperationKind op, const SignatureImpactAdvice& advice) {
            prompts.push_back({op, advice});
            return MainWindow::SignatureImpactPromptChoice::Cancel;
        });
        win.setSavePathPromptForTesting([&](const QString&, const QString&) {
            return tempDir.filePath(QStringLiteral("cert_copy_out.pdf"));
        });

        REQUIRE(!win.saveCurrentDocumentWithImpactForTesting(/*forceSaveAs=*/false));
        REQUIRE(!win.saveCurrentDocumentWithImpactForTesting(/*forceSaveAs=*/true));
        REQUIRE_EQ(prompts.size(), 2U);
        for (const auto& p : prompts) {
            REQUIRE(p.advice.body.find("certification signature that forbids changes") != std::string::npos);
            REQUIRE(p.advice.body.find("some viewers may reject the saved file") != std::string::npos);
        }
        viewer->closeDocument();
    }

    // 3f. Unsigned document (sample.pdf): ZERO signature prompts on Save, Save As, Export Flattened, Redaction!
    {
        MainWindow win;
        win.setSuppressCompletionDialogsForTesting(true);
        auto* viewer = win.currentViewer();
        const QString unsignedCopy = tempDir.filePath(QStringLiteral("flow_unsigned.pdf"));
        REQUIRE(copyFile(samplePdf, unsignedCopy));
        REQUIRE_EQ(viewer->openDocument(unsignedCopy), pdf::DocumentError::None);
        REQUIRE(waitForMetadataReady(*viewer));
        REQUIRE_EQ(viewer->signatureCount(), 0);

        int sigPromptCount = 0;
        win.setSignatureImpactPromptForTesting([&](SignatureOperationKind, const SignatureImpactAdvice&) {
            ++sigPromptCount;
            return MainWindow::SignatureImpactPromptChoice::Cancel;
        });
        QString nextSavePath;
        win.setSavePathPromptForTesting([&](const QString&, const QString&) { return nextSavePath; });

        // Save As -> no signature prompt
        nextSavePath = tempDir.filePath(QStringLiteral("unsigned_save_as.pdf"));
        REQUIRE(win.saveCurrentDocumentWithImpactForTesting(/*forceSaveAs=*/true));
        REQUIRE_EQ(sigPromptCount, 0);
        REQUIRE(QFileInfo::exists(nextSavePath));

        // Export Flattened -> no signature prompt
        nextSavePath = tempDir.filePath(QStringLiteral("unsigned_flattened.pdf"));
        win.exportFlattenedPdfAction();
        REQUIRE_EQ(sigPromptCount, 0);
        REQUIRE(QFileInfo::exists(nextSavePath));

        // Redaction -> unsigned rasterization prompt only, NO signature wording!
        int unsignedRedactPrompts = 0;
        QString unsignedRedactBody;
        win.setRedactionUnsignedPromptForTesting([&](const QString&, const QString& body) {
            ++unsignedRedactPrompts;
            unsignedRedactBody = body;
            return false;
        });
        viewer->addStagedRedaction(0, pdf::ipc::RedactRect{50.0, 50.0, 100.0, 100.0});
        win.applyAndSaveRedactions();
        REQUIRE_EQ(sigPromptCount, 0);
        REQUIRE_EQ(unsignedRedactPrompts, 1);
        REQUIRE(unsignedRedactBody.contains(QStringLiteral("permanently rasterized into image-only pages")));
        REQUIRE(!unsignedRedactBody.contains(QStringLiteral("signature"), Qt::CaseInsensitive));

        // Organize / Split notices empty for unsigned document
        REQUIRE(win.buildDialogSignatureNoticeForTesting(SignatureOperationKind::Organize).isEmpty());
        REQUIRE(win.buildDialogSignatureNoticeForTesting(SignatureOperationKind::Split).isEmpty());
        viewer->closeDocument();
    }
}

// ============================================================================
// [4] Hostile PDF-derived text (markup, newlines, BiDi RLO) NEVER appears in any dialog or info bar
// ============================================================================
void testHostilePdfTextNeverLeaks(const QTemporaryDir& tempDir) {
    std::cout << "[4] Testing hostile signer CN and /Reason never appear in any dialog or info bar...\n";

    const QString hostileName = QStringLiteral("<b>HOSTILE_SIGNER_NAME</b>\n\u202Eevil_cn_payload");
    const QString hostileReason = QStringLiteral("<i>HOSTILE_REASON_TEXT</i>\n\u202Eevil_reason_payload");
    const QString hostilePdf = buildMultiPageSignedPdf(
        tempDir, QStringLiteral("hostile_signed_text.pdf"), 2, hostileReason, hostileName);

    MainWindow win;
    win.resize(1000, 720);
    win.show();
    auto* viewer = win.currentViewer();
    REQUIRE_EQ(viewer->openDocument(hostilePdf), pdf::DocumentError::None);
    REQUIRE(waitForMetadataReady(*viewer));
    REQUIRE_EQ(viewer->signatureCount(), 1);

    // Inject a synthetic Completed report carrying hostile signerSubject, signerIssuer, reason, and laterSignerName
    // (mirroring hostile certificate CN + PDF /Reason) so every flow runs against a Completed valid report.
    SignatureReport hostileRep{};
    hostileRep.status = SignatureReportStatus::Completed;
    hostileRep.documentId = viewer->currentDocumentId();
    hostileRep.totalSignatureCount = 1;
    hostileRep.documentBadge = TopLevelBadge::VerifiedOffline;
    SignatureEntryResult entry{};
    entry.index = 0;
    entry.docMdpPermission = 1;
    entry.signerSubject = "CN=<b>HOSTILE_SIGNER_NAME</b>\n\xE2\x80\xAE" "evil_cn_payload,O=HostileOrg";
    entry.signerIssuer = "CN=HOSTILE_ISSUER_NAME\n\xE2\x80\xAE";
    entry.reason = "<i>HOSTILE_REASON_TEXT</i>\n\xE2\x80\xAE" "evil_reason_payload";
    entry.laterSignerName = "HOSTILE_LATER_SIGNER";
    entry.integrity = IntegrityStatus::Intact;
    entry.trust = SignerTrustStatus::TrustedSystemRoot;
    entry.coverage = CoverageStatus::WholeDocument;
    entry.badgeResult.badge = TopLevelBadge::VerifiedOffline;
    hostileRep.signatures.push_back(entry);
    win.setSignatureReportForTesting(hostileRep);

    auto assertNoHostileLeak = [](const QString& fullText, const char* context) {
        const std::vector<QString> forbidden = {
            QStringLiteral("HOSTILE_SIGNER_NAME"),
            QStringLiteral("HOSTILE_REASON_TEXT"),
            QStringLiteral("HOSTILE_ISSUER_NAME"),
            QStringLiteral("HOSTILE_LATER_SIGNER"),
            QStringLiteral("HostileOrg"),
            QStringLiteral("evil_cn_payload"),
            QStringLiteral("evil_reason_payload"),
            QStringLiteral("<b>"),
            QStringLiteral("<i>"),
            QStringLiteral("\u202E"),
        };
        for (const QString& needle : forbidden) {
            REQUIRE_MSG(!fullText.contains(needle),
                        std::string("Hostile PDF text leaked into ") + context + ": found " +
                            needle.toStdString() + " in [" + fullText.toStdString() + "]");
        }
    };

    // Capture full text across every prompt operation.
    std::vector<std::pair<const char*, QString>> captured;
    win.setSignatureImpactPromptForTesting([&](SignatureOperationKind op, const SignatureImpactAdvice& advice) {
        const QString combined = QString::fromStdString(advice.title) + QLatin1Char('\n') +
                                 QString::fromStdString(advice.body) + QLatin1Char('\n') +
                                 QString::fromStdString(advice.confirmButtonText) + QLatin1Char('\n') +
                                 QString::fromStdString(advice.saveCopyButtonText) + QLatin1Char('\n') +
                                 QString::fromStdString(advice.cancelButtonText);
        const char* tag = "Prompt";
        switch (op) {
            case SignatureOperationKind::SaveInPlace: tag = "SaveInPlace"; break;
            case SignatureOperationKind::SaveAs: tag = "SaveAs"; break;
            case SignatureOperationKind::Organize: tag = "Organize"; break;
            case SignatureOperationKind::Split: tag = "Split"; break;
            case SignatureOperationKind::ExportFlattened: tag = "ExportFlattened"; break;
            case SignatureOperationKind::Redaction: tag = "Redaction"; break;
            case SignatureOperationKind::FirstEdit: tag = "FirstEdit"; break;
        }
        captured.emplace_back(tag, combined);
        return MainWindow::SignatureImpactPromptChoice::Cancel;
    });
    win.setSavePathPromptForTesting([&](const QString&, const QString&) {
        return tempDir.filePath(QStringLiteral("hostile_out.pdf"));
    });

    // Trigger SaveInPlace, SaveAs, ExportFlattened, Redaction, Organize, Split
    win.saveCurrentDocumentWithImpactForTesting(/*forceSaveAs=*/false);
    win.saveCurrentDocumentWithImpactForTesting(/*forceSaveAs=*/true);
    win.exportFlattenedPdfAction();
    viewer->addStagedRedaction(0, pdf::ipc::RedactRect{10.0, 10.0, 80.0, 80.0});
    win.applyAndSaveRedactions();
    viewer->clearStagedRedactions();
    MainWindow::OrganizeOutcome orgOut;
    win.runOrganizeWithConsent(tempDir.filePath(QStringLiteral("hostile_org.pdf")), {{0, 0, 0}}, &orgOut);
    MainWindow::SplitOutcome splitOut;
    const QString splitDir = tempDir.filePath(QStringLiteral("hostile_split_dir"));
    REQUIRE(QDir().mkpath(splitDir));
    win.splitDocumentToFiles(splitDir, QStringLiteral("hs"), {PageSplitPlan::Part{0, 0}, PageSplitPlan::Part{1, 1}}, {}, &splitOut);

    REQUIRE_EQ(captured.size(), 6U);
    for (const auto& [ctx, text] : captured) {
        assertNoHostileLeak(text, ctx);
    }

    // Inline notices in Organize and Split dialogs
    assertNoHostileLeak(win.buildDialogSignatureNoticeForTesting(SignatureOperationKind::Organize), "OrganizeDialogNotice");
    assertNoHostileLeak(win.buildDialogSignatureNoticeForTesting(SignatureOperationKind::Split), "SplitDialogNotice");

    // First-edit info bar
    REQUIRE(viewer->addSquareAnnotation(0, QRectF(72.0, 680.0, 60.0, 40.0)));
    QCoreApplication::processEvents();
    auto* bar = win.signedEditInfoBarForTesting();
    auto* barLabel = win.signedEditInfoLabelForTesting();
    REQUIRE(bar != nullptr && !bar->isHidden());
    REQUIRE(barLabel != nullptr);
    REQUIRE_EQ(barLabel->textFormat(), Qt::PlainText);
    assertNoHostileLeak(barLabel->text(), "SignedEditInfoBar");

    // Real QMessageBox path (unset hook, click Cancel via timer, inspect full QMessageBox text & textFormat!)
    win.setSignatureImpactPromptForTesting(nullptr);
    QString realBoxFullText;
    Qt::TextFormat realBoxFormat = Qt::AutoText;
    bool realBoxSeen = false;
    QTimer::singleShot(0, [&]() {
        if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
            realBoxSeen = true;
            realBoxFormat = box->textFormat();
            realBoxFullText = box->windowTitle() + QLatin1Char('\n') + box->text();
            for (auto* btn : box->buttons()) {
                realBoxFullText += QLatin1Char('\n') + btn->text();
            }
            box->reject();
        }
    });
    win.exportFlattenedPdfAction();
    REQUIRE(realBoxSeen);
    REQUIRE_EQ(realBoxFormat, Qt::PlainText);
    assertNoHostileLeak(realBoxFullText, "RealQMessageBox");

    viewer->closeDocument();
}

#endif  // PDF_WORKER_TEST_HOOKS

}  // namespace

int main(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "Usage: test_signature_impact_flows <fixtures_signatures_dir> <sample_pdf>\n";
        return 2;
    }

    QApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("GreenwareTest"));
    QCoreApplication::setApplicationName(QStringLiteral("PDFReaderSigImpactFlowTest"));
    QSettings::setDefaultFormat(QSettings::IniFormat);

    QTemporaryDir tempDir;
    REQUIRE(tempDir.isValid());
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, tempDir.filePath(QStringLiteral("settings")));

    const QString fixtureDir = QString::fromLocal8Bit(argv[1]);
    const QString samplePdf = QString::fromLocal8Bit(argv[2]);
    const QString combinedCaPath = createCombinedCaBundle(fixtureDir, tempDir);

    testMetadataWithoutVerification(fixtureDir, samplePdf);
    testDialogsAccessibilityAndFirstEditBar(fixtureDir, samplePdf, combinedCaPath, tempDir);

#ifdef PDF_WORKER_TEST_HOOKS
    testSignedAndUnsignedFlows(fixtureDir, samplePdf, combinedCaPath, tempDir);
    testHostilePdfTextNeverLeaks(tempDir);
#else
    std::cout << "  -> skipped (hooks off): interactive seam flows and hostile synthetic report injection\n";
#endif

    std::cout << "ALL SIGNATURE IMPACT FLOW TESTS PASSED!\n";
    return 0;
}

#include "ui/ColorMode.h"
#include "ui/MainWindow.h"
#include "ui/PdfViewerWidget.h"
#include "ui/SignaturesPanelWidget.h"
#include "sig/BadgeDerivation.h"
#include "sig/CaBundleDiscovery.h"
#include "sig/SignatureTypes.h"
#include "sig/VerifierProtocol.h"

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QCoreApplication>
#include <QDir>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QLabel>
#include <QPushButton>
#include <QSettings>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTextDocument>
#include <QTimer>

#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace pdf::sig;

#define REQUIRE(cond)                                                                         \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__ << " ("        \
                      << __func__ << "): " << #cond << "\n";                                  \
            std::exit(1);                                                                     \
        }                                                                                     \
    } while (0)

#define REQUIRE_FX(cond, fxName)                                                              \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            std::cerr << "ASSERTION FAILED [" << (fxName) << "] at " << __FILE__ << ":"       \
                      << __LINE__ << " (" << __func__ << "): " << #cond << "\n";              \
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

constexpr int64_t kFixedEvalTimeUnix = 1800057600LL;  // 2027-01-15T00:00:00Z

QString createCombinedCaBundle(const QString& fixtureDir, const QTemporaryDir& tempDir) {
    QByteArray combined;
    for (const char* name : {"root.crt", "root_t59.crt"}) {
        QFile f(QDir(fixtureDir).filePath(QString::fromLatin1(name)));
        REQUIRE(f.open(QIODevice::ReadOnly));
        combined.append(f.readAll());
        if (!combined.endsWith('\n')) combined.append('\n');
    }
    const QString outPath = tempDir.filePath(QStringLiteral("panel_combined_ca.pem"));
    QFile out(outPath);
    REQUIRE(out.open(QIODevice::WriteOnly | QIODevice::Truncate));
    REQUIRE(out.write(combined) == combined.size());
    out.close();
    return outPath;
}

bool waitForNextSignatureReport(ui::PdfViewerWidget& viewer,
                                const std::function<void()>& trigger,
                                int timeoutMs = 15000) {
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    bool got = false;
    auto conn = QObject::connect(&viewer, &ui::PdfViewerWidget::signatureReportChanged, &loop, [&]() {
        got = true;
        loop.quit();
    });
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    trigger();
    if (!got) {
        timer.start(timeoutMs);
        loop.exec();
    }
    QObject::disconnect(conn);
    return got;
}

// Walks the entire widget tree of SignaturesPanelWidget and asserts:
//  - Every QLabel uses Qt::PlainText (never rich text — kills rich-text mutation)
//  - No widget tooltip triggers Qt::mightBeRichText
//  - Every badge chip (signatureBadge == true) displays non-empty text AND a non-null icon/pixmap
//  - Fixed offline footer and trust-store line are present and non-empty
//  - Interactive controls have accessible names
void assertPanelWidgetTreeInvariants(ui::SignaturesPanelWidget& panel,
                                     QPushButton* statusBadgeBtn = nullptr) {
    const auto labels = panel.findChildren<QLabel*>();
    REQUIRE(!labels.isEmpty());
    for (QLabel* lbl : labels) {
        REQUIRE_EQ(lbl->textFormat(), Qt::PlainText);
        if (lbl->property("pdfDerivedLabel").toBool()) {
            REQUIRE(lbl->maximumHeight() < QWIDGETSIZE_MAX);
        }
    }

    const auto allWidgets = panel.findChildren<QWidget*>();
    for (QWidget* w : allWidgets) {
        if (!w->toolTip().isEmpty()) {
            REQUIRE(!Qt::mightBeRichText(w->toolTip()));
        }
    }

    // Check every SignatureBadgeWidget has non-empty text and non-null icon pixmap.
    const auto badges = panel.findChildren<ui::SignatureBadgeWidget*>();
    REQUIRE(!badges.isEmpty());
    for (ui::SignatureBadgeWidget* badge : badges) {
        REQUIRE(badge->property("signatureBadge").toBool());
        REQUIRE(!badge->badgeText().trimmed().isEmpty());
        REQUIRE(!badge->accessibleName().trimmed().isEmpty());
        auto* iconLbl = badge->findChild<QLabel*>(QStringLiteral("BadgeIconLabel"));
        REQUIRE(iconLbl != nullptr);
        REQUIRE(!iconLbl->pixmap(Qt::ReturnByValue).isNull());
    }

    // Status bar badge (when provided and visible) must have non-empty text and icon.
    if (statusBadgeBtn && !statusBadgeBtn->isHidden()) {
        REQUIRE(!statusBadgeBtn->text().trimmed().isEmpty());
        REQUIRE(!statusBadgeBtn->icon().isNull());
        REQUIRE(!statusBadgeBtn->accessibleName().trimmed().isEmpty());
        REQUIRE(!Qt::mightBeRichText(statusBadgeBtn->toolTip()));
    }

    // Fixed offline footer.
    auto* footer = panel.findChild<QLabel*>(QStringLiteral("SignaturesPanelFooter"));
    REQUIRE(footer != nullptr);
    REQUIRE(!footer->isHidden());
    REQUIRE(footer->text().contains(QStringLiteral("Offline check only: revocation is not checked.")));
    REQUIRE(footer->text().contains(QStringLiteral("not a legally certified validation")));

    // Trust-store line must always exist and be visible (kills missing trust-store line mutation).
    auto* trustLbl = panel.findChild<QLabel*>(QStringLiteral("SignaturesTrustStoreLabel"));
    REQUIRE(trustLbl != nullptr);
    REQUIRE(!trustLbl->isHidden());
    REQUIRE(!trustLbl->text().trimmed().isEmpty());

    // Accessible names on all buttons.
    for (QPushButton* btn : panel.findChildren<QPushButton*>()) {
        REQUIRE(!btn->accessibleName().trimmed().isEmpty());
    }
}

ui::SignatureEntryResult makeSyntheticEntry(int index,
                                            IntegrityStatus integrity,
                                            SignerTrustStatus trust,
                                            CoverageStatus coverage,
                                            SigningTimeKind timeKind = SigningTimeKind::ClaimedTimeOnly,
                                            const std::string& subject = "CN=Alice Example,O=Example Corp,C=US") {
    ui::SignatureEntryResult e{};
    e.index = index;
    e.hasValidByteRange = true;
    e.subFilter = "adbe.pkcs7.detached";
    e.reason = "Approved document";
    e.claimedTime = "2027-01-10T10:00:00Z";
    e.integrity = integrity;
    e.trust = trust;
    e.coverage = coverage;
    e.signingTimeKind = timeKind;
    e.evalTimeBasis = (timeKind == SigningTimeKind::VerifiedTimestamp)
                          ? EvalTimeBasis::VerifiedTimestamp
                          : EvalTimeBasis::CurrentSystemTime;
    e.timestampStatus = (timeKind == SigningTimeKind::VerifiedTimestamp)
                            ? TimestampStatus::VerifiedTrusted
                            : TimestampStatus::None;
    if (timeKind == SigningTimeKind::VerifiedTimestamp) {
        e.timestampTimeIso = "2027-01-10T12:34:56Z";
    } else if (timeKind == SigningTimeKind::ClaimedTimeOnly) {
        e.claimedSigningTimeIso = "2027-01-10T10:00:00Z";
    }
    e.signerSubject = subject;
    e.signerIssuer = "CN=Example Root CA,O=Example Corp,C=US";
    e.signerSerialHex = "01A2B3C4";
    e.signerNotBeforeIso = "2026-12-13T00:00:00Z";
    e.signerNotAfterIso = "2056-12-05T00:00:00Z";
    e.signerFingerprintSha256Hex =
        "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF";
    e.signerKeyAlgorithm = "RSA";
    e.signerKeyBits = 2048;
    e.digestAlgorithm = "SHA-256";
    e.signatureAlgorithm = "sha256WithRSAEncryption";
    e.warningFlags = kVerifierWarnOfflineNoRevocation;

    BadgeInput bi{};
    bi.integrity = e.integrity;
    bi.trust = e.trust;
    bi.revocation = e.revocation;
    bi.signingTimeKind = e.signingTimeKind;
    bi.evalTimeBasis = e.evalTimeBasis;
    bi.signingTimeText = (timeKind == SigningTimeKind::VerifiedTimestamp) ? e.timestampTimeIso : e.claimedSigningTimeIso;
    bi.coverage = e.coverage;
    bi.uncoveredTrailingBytes = e.uncoveredTrailingBytes;
    bi.laterSignerName = e.laterSignerName;
    bi.totalSignatureCount = 1;
    e.badgeResult = deriveSignatureBadge(bi);
    return e;
}

// ============================================================================
// [1] Default verification ON & View > Verify Signatures persistence (kills M09)
// ============================================================================
void testDefaultEnabledAndSettingsPersistence() {
    std::cout << "[1] Testing default verification ON and View > Verify Signatures persistence...\n";

    // Fresh PdfViewerWidget must default signature verification to ON.
    {
        ui::PdfViewerWidget viewer;
        REQUIRE(viewer.isSignatureVerificationEnabled());
    }

    // Fresh MainWindow with empty QSettings must default View > Verify Signatures to checked & ON.
    {
        ui::MainWindow window;
        REQUIRE(window.isSignatureVerificationEnabled());
        REQUIRE(window.verifySignaturesAction() != nullptr);
        REQUIRE(window.verifySignaturesAction()->isCheckable());
        REQUIRE(window.verifySignaturesAction()->isChecked());
        REQUIRE(window.currentViewer() != nullptr);
        REQUIRE(window.currentViewer()->isSignatureVerificationEnabled());

        // Toggle off and verify persistence across MainWindow instances.
        window.verifySignaturesAction()->trigger();
        REQUIRE(!window.isSignatureVerificationEnabled());
        REQUIRE(!window.verifySignaturesAction()->isChecked());
        REQUIRE(!window.currentViewer()->isSignatureVerificationEnabled());
    }
    {
        ui::MainWindow window2;
        REQUIRE(!window2.isSignatureVerificationEnabled());
        REQUIRE(!window2.verifySignaturesAction()->isChecked());
        REQUIRE(!window2.currentViewer()->isSignatureVerificationEnabled());

        // Restore ON so subsequent tests start cleanly.
        window2.verifySignaturesAction()->trigger();
        REQUIRE(window2.isSignatureVerificationEnabled());
        REQUIRE(window2.verifySignaturesAction()->isChecked());
    }
}

// ============================================================================
// [2] Synthetic panel tests: all badges, >64 cap, ordering, hostile strings, tab order
// ============================================================================
void testSyntheticPanelStates() {
    std::cout << "[2] Testing SignaturesPanelWidget with synthetic reports (all badges, >64, ordering, hostile text)...\n";

    ui::MainWindow window;
    window.resize(1100, 760);
    REQUIRE(window.signaturesPanel() != nullptr);
    ui::SignaturesPanelWidget& panel = *window.signaturesPanel();

    // 2a. VerifiedOffline with RFC 3161 verified timestamp, DocMDP=1, OpenSSL trust store, Copy button.
    {
        ui::SignatureReport rep{};
        rep.status = ui::SignatureReportStatus::Completed;
        rep.totalSignatureCount = 1;
        rep.caBundleSource = CaBundleSource::HelperDefaultPath;
        rep.documentBadge = TopLevelBadge::VerifiedOffline;
        auto e = makeSyntheticEntry(0, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot,
                                    CoverageStatus::WholeDocument, SigningTimeKind::VerifiedTimestamp);
        e.docMdpPermission = 1;
        rep.signatures.push_back(e);

        panel.setReport(rep);
        assertPanelWidgetTreeInvariants(panel);

        auto* headerBadge = panel.findChild<ui::SignatureBadgeWidget*>(QStringLiteral("DocumentSignatureBadge"));
        REQUIRE(headerBadge != nullptr);
        REQUIRE_EQ(headerBadge->badgeText(), QStringLiteral("Signature intact (offline check)"));

        auto* counts = panel.findChild<QLabel*>(QStringLiteral("SignaturesCountsLabel"));
        REQUIRE(counts != nullptr);
        REQUIRE(counts->text().contains(QStringLiteral("Intact: 1")));
        REQUIRE(counts->text().contains(QStringLiteral("Warnings: 0")));
        REQUIRE(counts->text().contains(QStringLiteral("Cannot verify: 0")));
        REQUIRE(counts->text().contains(QStringLiteral("Invalid: 0")));

        auto* trustLbl = panel.findChild<QLabel*>(QStringLiteral("SignaturesTrustStoreLabel"));
        REQUIRE(trustLbl != nullptr);
        REQUIRE(trustLbl->text().contains(QStringLiteral("System roots from")));

        auto* timeLbl = panel.findChild<QLabel*>(QStringLiteral("SignatureDetailTimeBasis_0"));
        REQUIRE(timeLbl != nullptr);
        REQUIRE(timeLbl->text().contains(QStringLiteral("Verified timestamp: 2027-01-10T12:34:56Z")));

        auto* docMdpLbl = panel.findChild<QLabel*>(QStringLiteral("SignatureDetailDocMdp_0"));
        REQUIRE(docMdpLbl != nullptr);
        REQUIRE(docMdpLbl->text().contains(QStringLiteral("no changes allowed")));
        REQUIRE(docMdpLbl->text().contains(QStringLiteral("not evaluated")));

        // Details toggle starts collapsed, expands on click, and Copy puts fingerprint on clipboard.
        auto* toggleBtn = panel.findChild<QPushButton*>(QStringLiteral("SignatureDetailsToggle_0"));
        auto* details = panel.findChild<QWidget*>(QStringLiteral("SignatureDetails_0"));
        REQUIRE(toggleBtn != nullptr && details != nullptr);
        REQUIRE(!toggleBtn->isChecked());
        REQUIRE(details->isHidden());
        toggleBtn->click();
        REQUIRE(toggleBtn->isChecked());
        REQUIRE(!details->isHidden());

        auto* copyBtn = panel.findChild<QPushButton*>(QStringLiteral("SignatureCopyFingerprint_0"));
        REQUIRE(copyBtn != nullptr);
        copyBtn->click();
        const QString clip = QApplication::clipboard()->text();
        REQUIRE(clip.contains(QStringLiteral("01:23:45:67:89:AB:CD:EF")));
    }

    // 2b. Claimed time MUST NEVER appear as verified (kills claimed-time mutation) + no trust store line.
    {
        ui::SignatureReport rep{};
        rep.status = ui::SignatureReportStatus::Completed;
        rep.totalSignatureCount = 1;
        rep.noTrustStoreFound = true;
        rep.caBundleSource = CaBundleSource::None;
        rep.documentBadge = TopLevelBadge::ValidWithWarnings;
        auto e = makeSyntheticEntry(0, IntegrityStatus::Intact, SignerTrustStatus::UnknownIssuer,
                                    CoverageStatus::ExtendedByLaterUntrustedSignature,
                                    SigningTimeKind::ClaimedTimeOnly);
        e.laterSignerName = "CN=Later Signer\\, LLC,O=Other,C=US";
        rep.signatures.push_back(e);

        panel.setReport(rep);
        assertPanelWidgetTreeInvariants(panel);

        auto* trustLbl = panel.findChild<QLabel*>(QStringLiteral("SignaturesTrustStoreLabel"));
        REQUIRE(trustLbl != nullptr);
        REQUIRE(trustLbl->text().contains(QStringLiteral("No trust store found")));

        auto* timeLbl = panel.findChild<QLabel*>(QStringLiteral("SignatureDetailTimeBasis_0"));
        REQUIRE(timeLbl != nullptr);
        REQUIRE(timeLbl->text().contains(QStringLiteral("Claimed time (not verified)")));
        REQUIRE(!timeLbl->text().contains(QStringLiteral("Verified timestamp")));

        auto* covLbl = panel.findChild<QLabel*>(QStringLiteral("SignatureDetailCoverage_0"));
        REQUIRE(covLbl != nullptr);
        REQUIRE(covLbl->text().contains(QStringLiteral("extended by a later signature from Later Signer, LLC")));
    }

    // 2c. Timeout override: integrity == UnsupportedAlgorithm + badgeResult override -> panel uses badge text!
    {
        ui::SignatureReport rep{};
        rep.status = ui::SignatureReportStatus::Completed;
        rep.totalSignatureCount = 1;
        rep.caBundleSource = CaBundleSource::FallbackDebianUbuntu;
        rep.documentBadge = TopLevelBadge::CannotVerify;
        auto e = makeSyntheticEntry(0, IntegrityStatus::UnsupportedAlgorithm, SignerTrustStatus::NotEvaluated,
                                    CoverageStatus::WholeDocument, SigningTimeKind::None);
        e.timedOut = true;
        e.verifierError = VerifierErrorCode::InternalError;
        e.diagnosticDetail = "Signature verifier timed out";
        e.badgeResult.badge = TopLevelBadge::CannotVerify;
        e.badgeResult.integrityText =
            "Signature verification timed out — this does not mean the signature is invalid";
        rep.signatures.push_back(e);

        panel.setReport(rep);
        assertPanelWidgetTreeInvariants(panel);

        auto* summary = panel.findChild<QLabel*>(QStringLiteral("SignatureSummary_0"));
        REQUIRE(summary != nullptr);
        REQUIRE(summary->text().contains(QStringLiteral("timed out")));
        REQUIRE(!summary->text().contains(QStringLiteral("unsupported cryptographic algorithm")));
    }

    // 2d. PDF order (by entry.index) even when report.signatures arrives sorted by signedEnd (kills ordering mutation!).
    {
        ui::SignatureReport rep{};
        rep.status = ui::SignatureReportStatus::Completed;
        rep.totalSignatureCount = 2;
        rep.caBundleSource = CaBundleSource::HelperDefaultPath;
        rep.documentBadge = TopLevelBadge::VerifiedOffline;

        // Deliberately push index=1 BEFORE index=0 (as happens when /AcroForm /Fields order != range end order).
        auto sigField1 = makeSyntheticEntry(1, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot,
                                            CoverageStatus::WholeDocument, SigningTimeKind::VerifiedTimestamp,
                                            "CN=Field One Signer,O=Org");
        auto sigField0 = makeSyntheticEntry(0, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot,
                                            CoverageStatus::ExtendedByLaterTrustedSignature,
                                            SigningTimeKind::VerifiedTimestamp,
                                            "CN=Field Zero Signer,O=Org");
        sigField0.laterSignerName = "CN=Field One Signer,O=Org";
        rep.signatures.push_back(sigField1);
        rep.signatures.push_back(sigField0);

        panel.setReport(rep);
        assertPanelWidgetTreeInvariants(panel);

        auto* card0 = panel.findChild<QFrame*>(QStringLiteral("SignatureCard_0"));
        auto* card1 = panel.findChild<QFrame*>(QStringLiteral("SignatureCard_1"));
        REQUIRE(card0 != nullptr && card1 != nullptr);
        REQUIRE_EQ(card0->property("signatureIndex").toInt(), 0);
        REQUIRE_EQ(card1->property("signatureIndex").toInt(), 1);

        auto* name0 = panel.findChild<QLabel*>(QStringLiteral("SignatureSignerName_0"));
        auto* name1 = panel.findChild<QLabel*>(QStringLiteral("SignatureSignerName_1"));
        REQUIRE(name0 != nullptr && name1 != nullptr);
        REQUIRE_EQ(name0->text(), QStringLiteral("Field Zero Signer"));
        REQUIRE_EQ(name1->text(), QStringLiteral("Field One Signer"));

        // Verify tab order links card 0 controls -> card 1 controls.
        auto* toggle0 = panel.findChild<QPushButton*>(QStringLiteral("SignatureDetailsToggle_0"));
        auto* copy0 = panel.findChild<QPushButton*>(QStringLiteral("SignatureCopyFingerprint_0"));
        auto* toggle1 = panel.findChild<QPushButton*>(QStringLiteral("SignatureDetailsToggle_1"));
        REQUIRE(toggle0 != nullptr && copy0 != nullptr && toggle1 != nullptr);
        REQUIRE(toggle0->nextInFocusChain() == copy0);
        REQUIRE(copy0->nextInFocusChain() == toggle1);
    }

    // 2e. Hostile PDF strings: markup <b>, RLO bidi, newline, ZWSP, mixed Latin+Cyrillic, escaped comma.
    {
        ui::SignatureReport rep{};
        rep.status = ui::SignatureReportStatus::Completed;
        rep.totalSignatureCount = 1;
        rep.caBundleSource = CaBundleSource::HelperDefaultPath;
        rep.documentBadge = TopLevelBadge::Invalid;
        auto e = makeSyntheticEntry(
            0, IntegrityStatus::InvalidDigest, SignerTrustStatus::UnknownIssuer,
            CoverageStatus::WholeDocument, SigningTimeKind::ClaimedTimeOnly,
            "CN=<b>P\xD0\xB0ypal\\, Inc.</b>\nSpoof\xE2\x80\xAE\xE2\x80\x8B,O=Evil");
        e.reason = "<script>alert(1)</script>\nApproved\xE2\x80\x8B";
        rep.signatures.push_back(e);

        panel.setReport(rep);
        assertPanelWidgetTreeInvariants(panel);

        auto* name0 = panel.findChild<QLabel*>(QStringLiteral("SignatureSignerName_0"));
        REQUIRE(name0 != nullptr);
        REQUIRE_EQ(name0->textFormat(), Qt::PlainText);
        REQUIRE_EQ(name0->text(), QString::fromUtf8("<b>P\xD0\xB0ypal, Inc.</b> Spoof"));

        auto* reason0 = panel.findChild<QLabel*>(QStringLiteral("SignatureDetailReason_0"));
        REQUIRE(reason0 != nullptr);
        REQUIRE_EQ(reason0->textFormat(), Qt::PlainText);
        REQUIRE_EQ(reason0->text(), QStringLiteral("<script>alert(1)</script> Approved"));

        auto* notice0 = panel.findChild<QLabel*>(QStringLiteral("SignatureSanitizerNotice_0"));
        REQUIRE(notice0 != nullptr);
        REQUIRE(notice0->text().contains(QStringLiteral("Unusual characters removed")));
        REQUIRE(notice0->text().contains(QStringLiteral("mixed scripts")));
    }

    // 2e-bis. Name made solely of invisible characters (Hangul Filler / Braille Blank / ZWSP)
    // must show "(no name)" placeholder AND the unusual-characters notice.
    {
        for (const std::string& invisibleSubject : {
                 std::string("CN=\xE3\x85\xA4\xE2\x80\x8B,O=Example"),
                 std::string("\xE3\x85\xA4\xE2\xA0\x80\xE2\x80\x8B"),
             }) {
            ui::SignatureReport rep{};
            rep.status = ui::SignatureReportStatus::Completed;
            rep.totalSignatureCount = 1;
            rep.caBundleSource = CaBundleSource::HelperDefaultPath;
            rep.documentBadge = TopLevelBadge::ValidWithWarnings;
            auto e = makeSyntheticEntry(0, IntegrityStatus::Intact, SignerTrustStatus::UnknownIssuer,
                                        CoverageStatus::WholeDocument, SigningTimeKind::ClaimedTimeOnly,
                                        invisibleSubject);
            rep.signatures.push_back(e);

            panel.setReport(rep);
            assertPanelWidgetTreeInvariants(panel);

            auto* name0 = panel.findChild<QLabel*>(QStringLiteral("SignatureSignerName_0"));
            REQUIRE(name0 != nullptr);
            REQUIRE_EQ(name0->text(), QStringLiteral("(no name)"));

            auto* notice0 = panel.findChild<QLabel*>(QStringLiteral("SignatureSanitizerNotice_0"));
            REQUIRE(notice0 != nullptr);
            REQUIRE(!notice0->isHidden());
            REQUIRE(notice0->text().contains(QStringLiteral("Unusual characters removed")));
        }
    }

    // 2e-ter. Stacked combining marks (Zalgo) capped at 3 per base, flagged, with clipped label height.
    {
        std::string zalgoCn = "CN=Zalgo";
        for (int i = 0; i < 15; ++i) {
            zalgoCn.append("\xCC\x81");
        }
        zalgoCn.append(",O=Example");

        ui::SignatureReport rep{};
        rep.status = ui::SignatureReportStatus::Completed;
        rep.totalSignatureCount = 1;
        rep.caBundleSource = CaBundleSource::HelperDefaultPath;
        rep.documentBadge = TopLevelBadge::ValidWithWarnings;
        auto e = makeSyntheticEntry(0, IntegrityStatus::Intact, SignerTrustStatus::UnknownIssuer,
                                    CoverageStatus::WholeDocument, SigningTimeKind::ClaimedTimeOnly,
                                    zalgoCn);
        rep.signatures.push_back(e);

        panel.setReport(rep);
        assertPanelWidgetTreeInvariants(panel);

        auto* name0 = panel.findChild<QLabel*>(QStringLiteral("SignatureSignerName_0"));
        REQUIRE(name0 != nullptr);
        REQUIRE_EQ(name0->text(), QString::fromUtf8("Zalgo\xCC\x81\xCC\x81\xCC\x81"));
        REQUIRE(name0->maximumHeight() < QWIDGETSIZE_MAX);

        auto* notice0 = panel.findChild<QLabel*>(QStringLiteral("SignatureSanitizerNotice_0"));
        REQUIRE(notice0 != nullptr);
        REQUIRE(notice0->text().contains(QStringLiteral("Unusual characters removed")));

        auto* warn0 = panel.findChild<QLabel*>(QStringLiteral("SignatureDetailWarnings_0"));
        REQUIRE(warn0 != nullptr);
        REQUIRE(warn0->text().contains(QStringLiteral("combining marks")));
    }

    // 2f. More than 64 signatures cap + DocumentChanged + InProgress + HighContrast theme.
    {
        ui::SignatureReport rep{};
        rep.status = ui::SignatureReportStatus::Completed;
        rep.totalSignatureCount = 70;
        rep.signatureCountExceedsCap = true;
        rep.caBundleSource = CaBundleSource::HelperDefaultPath;
        rep.documentBadge = TopLevelBadge::ValidWithWarnings;
        for (int i = 0; i < 64; ++i) {
            auto e = makeSyntheticEntry(i, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot,
                                        CoverageStatus::WholeDocument, SigningTimeKind::VerifiedTimestamp,
                                        "CN=Signer " + std::to_string(i + 1) + ",O=Bulk");
            e.badgeResult.truncationWarning =
                "Only the first 64 signatures were verified; additional signatures were not checked";
            e.badgeResult.badge = TopLevelBadge::ValidWithWarnings;
            rep.signatures.push_back(e);
        }

        panel.setReport(rep);
        assertPanelWidgetTreeInvariants(panel);
        REQUIRE_EQ(panel.displayedSignatureCount(), 64);

        auto* capLbl = panel.findChild<QLabel*>(QStringLiteral("SignaturesCapWarningLabel"));
        REQUIRE(capLbl != nullptr && !capLbl->isHidden());
        REQUIRE(capLbl->text().contains(QStringLiteral("64")));
        REQUIRE(capLbl->text().contains(QStringLiteral("70")));

        // Verify HighContrast and Dark modes keep all invariants valid.
        panel.setColorMode(ui::ColorMode::HighContrast);
        assertPanelWidgetTreeInvariants(panel);
        panel.setColorMode(ui::ColorMode::Inverted);
        assertPanelWidgetTreeInvariants(panel);
        panel.setColorMode(ui::ColorMode::Normal);
    }

#ifdef PDF_WORKER_TEST_HOOKS
    // 2g. MainWindow synthetic seam: Verifying progress + DocumentChangedOnDisk + status-bar badge click.
    {
        ui::SignatureReport prog{};
        prog.status = ui::SignatureReportStatus::InProgress;
        prog.totalSignatureCount = 2;
        window.setSignatureReportForTesting(prog);
        REQUIRE(window.sidebarTabs()->indexOf(window.signaturesPanel()) == 2);
        REQUIRE(!window.signatureStatusButton()->isHidden());
        REQUIRE(window.signatureStatusButton()->text().contains(QStringLiteral("Verifying")));
        assertPanelWidgetTreeInvariants(*window.signaturesPanel(), window.signatureStatusButton());

        ui::SignatureReport changed{};
        changed.status = ui::SignatureReportStatus::DocumentChanged;
        changed.documentChangedOnDisk = true;
        changed.totalSignatureCount = 1;
        changed.documentBadge = TopLevelBadge::CannotVerify;
        window.setSignatureReportForTesting(changed);
        REQUIRE(!window.signatureStatusButton()->isHidden());
        REQUIRE(window.signatureStatusButton()->text().contains(QStringLiteral("Document changed")));
        assertPanelWidgetTreeInvariants(*window.signaturesPanel(), window.signatureStatusButton());

        // Clicking status-bar badge opens the sidebar dock and switches to the Signatures tab.
        window.sidebarDock()->hide();
        window.sidebarTabs()->setCurrentIndex(0);
        window.signatureStatusButton()->click();
        REQUIRE(!window.sidebarDock()->isHidden());
        REQUIRE(window.sidebarTabs()->currentWidget() == window.signaturesPanel());
    }
#endif
}

// ============================================================================
// [3] End-to-end through MainWindow + PdfViewerWidget on real fixtures
// ============================================================================
void testEndToEndRealFixtures(const QString& fixtureDir,
                              const QString& samplePdf,
                              const QString& combinedCaPath) {
    std::cout << "[3] Testing end-to-end MainWindow + Signatures panel on real fixtures...\n";

    ui::MainWindow window;
    window.resize(1100, 760);
    auto* viewer = window.currentViewer();
    REQUIRE(viewer != nullptr);
    REQUIRE(window.isSignatureVerificationEnabled());
    REQUIRE(viewer->isSignatureVerificationEnabled());

#ifdef PDF_WORKER_TEST_HOOKS
    viewer->signatureServiceForTesting().setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
    viewer->signatureServiceForTesting().setCaBundleEnvOverrideForTesting(
        CaBundleEnv{combinedCaPath.toStdString()});
#else
    qputenv("SSL_CERT_FILE", combinedCaPath.toUtf8());
#endif

    // 3a. Unsigned document: Signatures tab MUST NOT appear, status-bar badge MUST stay hidden.
    {
        REQUIRE_EQ(viewer->openDocument(samplePdf), pdf::DocumentError::None);
        QElapsedTimer wt;
        wt.start();
        while (viewer->signatureReport().status == ui::SignatureReportStatus::InProgress &&
               wt.elapsed() < 5000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        QCoreApplication::processEvents();
        REQUIRE_EQ(window.sidebarTabs()->indexOf(window.signaturesPanel()), -1);
        REQUIRE(window.signatureStatusButton()->isHidden());
    }

    // 3b. Real signed fixtures: 01, 05, 07, 10, 13, 15, rw_08, 23.
    struct E2eRow {
        const char* relPath;
        int expectedCount;
        TopLevelBadge expectedBadge;
        const char* expectedBadgeText;
        bool clockSensitive;
    };
    const std::vector<E2eRow> rows = {
        {"01_valid.pdf", 1, TopLevelBadge::VerifiedOffline, "Signature intact (offline check)", true},
        {"05_expired_cert.pdf", 1, TopLevelBadge::ValidWithWarnings, "Signature intact, with warnings", true},
        {"07_self_signed.pdf", 1, TopLevelBadge::ValidWithWarnings, "Signature intact, with warnings", true},
        {"10_md5_sig.pdf", 1, TopLevelBadge::CannotVerify, "Signature cannot be verified", false},
        {"13_two_sequential_sigs.pdf", 2, TopLevelBadge::VerifiedOffline, "Signature intact (offline check)", true},
        {"15_corrupted_cms.pdf", 1, TopLevelBadge::Invalid, "Signature invalid", true},
        {"real_world/rw_08_pdfbox_bc_default_ber.pdf", 1, TopLevelBadge::CannotVerify,
         "Signature cannot be verified", false},
        {"23_two_signer_infos.pdf", 1, TopLevelBadge::Invalid, "Signature invalid", false},
    };

    for (const auto& row : rows) {
        const QString fullPath = QDir(fixtureDir).filePath(QString::fromLatin1(row.relPath));
        const std::string fx = row.relPath;
        REQUIRE_FX(QFileInfo::exists(fullPath), fx);

        const bool got = waitForNextSignatureReport(*viewer, [&]() {
            REQUIRE_EQ(viewer->openDocument(fullPath), pdf::DocumentError::None);
        });
        REQUIRE_FX(got, fx);
        QCoreApplication::processEvents();

        // Sidebar tab must appear right next to Pages (0) and Bookmarks (1) -> index 2.
        const int sigTabIdx = window.sidebarTabs()->indexOf(window.signaturesPanel());
        REQUIRE_FX(sigTabIdx == 2, fx);
        REQUIRE_FX(!window.signatureStatusButton()->isHidden(), fx);
        REQUIRE_FX(window.signaturesPanel()->displayedSignatureCount() == row.expectedCount, fx);

        assertPanelWidgetTreeInvariants(*window.signaturesPanel(), window.signatureStatusButton());

        auto* headerBadge = window.signaturesPanel()->findChild<ui::SignatureBadgeWidget*>(
            QStringLiteral("DocumentSignatureBadge"));
        REQUIRE_FX(headerBadge != nullptr, fx);

#ifdef PDF_WORKER_TEST_HOOKS
        REQUIRE_FX(viewer->signatureReport().documentBadge == row.expectedBadge, fx);
        REQUIRE_FX(headerBadge->badgeText() == QString::fromUtf8(row.expectedBadgeText), fx);
        REQUIRE_FX(window.signatureStatusButton()->text() == QString::fromUtf8(row.expectedBadgeText), fx);
#else
        if (!row.clockSensitive) {
            REQUIRE_FX(viewer->signatureReport().documentBadge == row.expectedBadge, fx);
            REQUIRE_FX(headerBadge->badgeText() == QString::fromUtf8(row.expectedBadgeText), fx);
            REQUIRE_FX(window.signatureStatusButton()->text() == QString::fromUtf8(row.expectedBadgeText), fx);
        }
#endif

        if (std::strcmp(row.relPath, "13_two_sequential_sigs.pdf") == 0) {
            auto* cov0 = window.signaturesPanel()->findChild<QLabel*>(QStringLiteral("SignatureDetailCoverage_0"));
            REQUIRE_FX(cov0 != nullptr, fx);
            REQUIRE_FX(cov0->text().contains(QStringLiteral("extended by a later signature from")), fx);
        }

        // Clicking status-bar badge activates the Signatures panel.
        window.sidebarTabs()->setCurrentIndex(0);
        window.signatureStatusButton()->click();
        REQUIRE_FX(!window.sidebarDock()->isHidden(), fx);
        REQUIRE_FX(window.sidebarTabs()->currentWidget() == window.signaturesPanel(), fx);

        std::cout << "  e2e " << row.relPath << " -> panel badge=\""
                  << headerBadge->badgeText().toStdString() << "\" (" << row.expectedCount << " sig)\n";
    }

    // 3c. Toggling View > Verify Signatures OFF clears and hides the Signatures tab & status badge.
    {
        window.verifySignaturesAction()->trigger();
        QCoreApplication::processEvents();
        REQUIRE(!window.isSignatureVerificationEnabled());
        REQUIRE_EQ(window.sidebarTabs()->indexOf(window.signaturesPanel()), -1);
        REQUIRE(window.signatureStatusButton()->isHidden());
        REQUIRE_EQ(window.signaturesPanel()->displayedSignatureCount(), 0);

        // Toggling back ON re-verifies the open signed PDF and restores the tab & badge.
        const bool reverified = waitForNextSignatureReport(*viewer, [&]() {
            window.verifySignaturesAction()->trigger();
        });
        REQUIRE(reverified);
        QCoreApplication::processEvents();
        REQUIRE_EQ(window.sidebarTabs()->indexOf(window.signaturesPanel()), 2);
        REQUIRE(!window.signatureStatusButton()->isHidden());
    }

    // 3d. Switching to an unsigned PDF removes the Signatures tab again.
    {
        REQUIRE_EQ(viewer->openDocument(samplePdf), pdf::DocumentError::None);
        QElapsedTimer wt;
        wt.start();
        while (viewer->signatureReport().status == ui::SignatureReportStatus::InProgress &&
               wt.elapsed() < 5000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        QCoreApplication::processEvents();
        REQUIRE_EQ(window.sidebarTabs()->indexOf(window.signaturesPanel()), -1);
        REQUIRE(window.signatureStatusButton()->isHidden());
    }

    viewer->closeDocument();
}

}  // namespace

int main(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "Usage: test_signature_panel <fixtures_signatures_dir> <sample_pdf>\n";
        return 2;
    }

    QTemporaryDir settingsDir;
    REQUIRE(settingsDir.isValid());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir.path());

    QApplication app(argc, argv);
    app.setOrganizationName(QStringLiteral("PDFReader"));
    app.setApplicationName(QStringLiteral("PDFReader"));

    const QString fixtureDir = QString::fromLocal8Bit(argv[1]);
    const QString samplePdf = QString::fromLocal8Bit(argv[2]);

    QTemporaryDir tempDir;
    REQUIRE(tempDir.isValid());
    const QString combinedCaPath = createCombinedCaBundle(fixtureDir, tempDir);

    testDefaultEnabledAndSettingsPersistence();
    testSyntheticPanelStates();
    testEndToEndRealFixtures(fixtureDir, samplePdf, combinedCaPath);

    std::cout << "ALL SIGNATURE PANEL TESTS PASSED!\n";
    return 0;
}

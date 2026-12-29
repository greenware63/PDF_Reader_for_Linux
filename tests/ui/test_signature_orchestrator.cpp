#include "ui/PdfViewerWidget.h"
#include "ui/SignatureVerificationService.h"
#include "sig/BadgeDerivation.h"
#include "sig/SignatureTypes.h"
#include "sig/VerifierProtocol.h"

#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTimer>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <signal.h>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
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

#define REQUIRE_EQ_FX(a, b, fxName)                                                           \
    do {                                                                                      \
        if (!((a) == (b))) {                                                                  \
            std::cerr << "ASSERTION FAILED [" << (fxName) << "] at " << __FILE__ << ":"       \
                      << __LINE__ << " (" << __func__ << "): " << #a << " != " << #b << "\n"; \
            std::exit(1);                                                                     \
        }                                                                                     \
    } while (0)

constexpr int64_t kFixedEvalTimeUnix = 1800057600LL;  // 2027-01-15T00:00:00Z

size_t countOpenFds() {
    size_t n = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd", ec)) {
        (void)entry;
        ++n;
    }
    return n;
}

size_t countOpenPdfFds() {
    size_t n = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd", ec)) {
        std::error_code lec;
        const auto target = std::filesystem::read_symlink(entry.path(), lec);
        if (!lec && target.extension() == ".pdf") {
            ++n;
        }
    }
    return n;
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
    const QString outPath = tempDir.filePath(QStringLiteral("combined_ca.pem"));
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

bool waitForServiceReport(ui::SignatureVerificationService& svc,
                          const std::function<void()>& trigger,
                          ui::SignatureReport& outReport,
                          int timeoutMs = 15000) {
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    bool got = false;
    auto conn = QObject::connect(&svc, &ui::SignatureVerificationService::verificationFinished, &loop,
                                 [&](const ui::SignatureReport& rep) {
                                     outReport = rep;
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

// Builds a minimal valid PDF with `sigDictCount` /Sig widget annotations on page 1.
QString buildManySignaturesPdf(const QTemporaryDir& tempDir, const QString& name, int sigCount) {
    std::string pdf = "%PDF-1.4\n";
    std::vector<size_t> offsets;
    auto addObj = [&](int num, const std::string& body) {
        if (offsets.size() <= static_cast<size_t>(num)) offsets.resize(static_cast<size_t>(num) + 1, 0);
        offsets[static_cast<size_t>(num)] = pdf.size();
        pdf += std::to_string(num) + " 0 obj\n" + body + "\nendobj\n";
    };

    const int firstAnnot = 5;
    std::string fieldRefs;
    for (int i = 0; i < sigCount; ++i) {
        if (i > 0) fieldRefs += " ";
        fieldRefs += std::to_string(firstAnnot + 2 * i) + " 0 R";
    }

    addObj(1, "<< /Type /Catalog /Pages 2 0 R /AcroForm << /SigFlags 3 /Fields [" + fieldRefs + "] >> >>");
    addObj(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    addObj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents 4 0 R /Annots [" + fieldRefs + "] >>");
    addObj(4, "<< /Length 0 >>\nstream\n\nendstream");

    for (int i = 0; i < sigCount; ++i) {
        const int annotObj = firstAnnot + 2 * i;
        const int sigObj = annotObj + 1;
        addObj(annotObj, "<< /Type /Annot /Subtype /Widget /FT /Sig /T (Sig" + std::to_string(i) +
                             ") /Rect [0 0 10 10] /P 3 0 R /V " + std::to_string(sigObj) + " 0 R >>");
        addObj(sigObj,
               "<< /Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached "
               "/ByteRange [0 10 20 10] /Contents <30020500> /Reason (Sig " +
                   std::to_string(i) + ") /M (D:20261218000000Z) >>");
    }

    const size_t xrefOffset = pdf.size();
    const int objCount = firstAnnot + 2 * sigCount;
    pdf += "xref\n0 " + std::to_string(objCount) + "\n0000000000 65535 f \n";
    for (int i = 1; i < objCount; ++i) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", offsets[static_cast<size_t>(i)]);
        pdf += buf;
    }
    pdf += "trailer\n<< /Size " + std::to_string(objCount) + " /Root 1 0 R >>\nstartxref\n" +
           std::to_string(xrefOffset) + "\n%%EOF\n";

    const QString outPath = tempDir.filePath(name);
    QFile f(outPath);
    REQUIRE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    REQUIRE(f.write(pdf.data(), static_cast<qint64>(pdf.size())) == static_cast<qint64>(pdf.size()));
    f.close();
    return outPath;
}

// Builds a ~100 MiB sparse signed PDF where ByteRange spans the full sparse region so DigestSession
// hashes ~100 MiB in 64 KiB chunks (~1600 chunks) without consuming 100 MiB of disk blocks.
QString buildSparse100MiBSignedPdf(const QTemporaryDir& tempDir, const QString& validSignedPdfPath) {
    // Extract a real DER hex block from 01_valid.pdf's signature dictionary so DER scan passes
    // and hashing reaches the full 100 MiB sparse range.
    QFile vf(validSignedPdfPath);
    REQUIRE(vf.open(QIODevice::ReadOnly));
    const QByteArray vbytes = vf.readAll();
    const qsizetype brKey = vbytes.indexOf("/ByteRange");
    REQUIRE(brKey >= 0);
    const qsizetype contentsKey = vbytes.indexOf("/Contents", brKey);
    REQUIRE(contentsKey >= 0);
    const qsizetype lt = vbytes.indexOf('<', contentsKey);
    const qsizetype gt = vbytes.indexOf('>', lt + 1);
    REQUIRE(lt > 0 && gt > lt + 2 && vbytes[lt + 1] != '<');
    const std::string hexPlaceholder(vbytes.constData() + lt, static_cast<size_t>(gt - lt + 1));

    const uint64_t kSparsePadOffset = 100ULL * 1024ULL * 1024ULL;  // 100 MiB sparse gap
    const QString outPath = tempDir.filePath(QStringLiteral("sparse_100mb_signed.pdf"));
    const QByteArray nativePath = QFile::encodeName(outPath);
    const int fd = ::open(nativePath.constData(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    REQUIRE(fd >= 0);

    auto pwriteAll = [&](uint64_t off, const std::string& data) {
        size_t done = 0;
        while (done < data.size()) {
            const ssize_t n = ::pwrite(fd, data.data() + done, data.size() - done, static_cast<off_t>(off + done));
            REQUIRE(n > 0);
            done += static_cast<size_t>(n);
        }
    };

    const std::string header =
        "%PDF-1.4\n"
        "1 0 obj\n<< /Type /Catalog /Pages 2 0 R /AcroForm << /SigFlags 3 /Fields [5 0 R] >> >>\nendobj\n"
        "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n"
        "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents 4 0 R /Annots [5 0 R] >>\nendobj\n"
        "4 0 obj\n<< /Length 0 >>\nstream\n\nendstream\nendobj\n"
        "5 0 obj\n<< /Type /Annot /Subtype /Widget /FT /Sig /T (SparseSig) /Rect [0 0 10 10] /P 3 0 R /V 6 0 R >>\nendobj\n";
    pwriteAll(0, header);

    // Leave sparse zero-filled comment region up to 100 MiB so PDF remains valid and occupies almost 0 disk blocks.
    const std::string commentStart = "%";
    pwriteAll(header.size(), commentStart);
    const std::string newlineAt100M = "\n";
    pwriteAll(kSparsePadOffset - 1, newlineAt100M);

    // Write object 6 at kSparsePadOffset with exact ByteRange covering [0, contentsStart] and [contentsEnd, eof].
    const uint64_t obj6Offset = kSparsePadOffset;
    const std::string sigPrefix =
        "6 0 obj\n<< /Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached /ByteRange ";
    // Fixed-width ByteRange placeholder so exact offsets never shift.
    const std::string brPlaceholder = "[0000000000 0000000000 0000000000 0000000000]";
    const std::string mid = " /Contents ";
    const std::string sigSuffix = " /Reason (Sparse 100MiB Test) /M (D:20261218000000Z) >>\nendobj\n";

    const uint64_t contentsStart = obj6Offset + sigPrefix.size() + brPlaceholder.size() + mid.size();
    const uint64_t contentsEnd = contentsStart + hexPlaceholder.size();
    const uint64_t xrefOffset = contentsEnd + sigSuffix.size();

    auto findOff = [&](const std::string& marker) -> size_t {
        const size_t pos = header.find(marker);
        REQUIRE(pos != std::string::npos);
        return pos;
    };
    char xrefBuf[512]{};
    std::snprintf(xrefBuf, sizeof(xrefBuf),
                  "xref\n0 7\n"
                  "0000000000 65535 f \n"
                  "%010zu 00000 n \n"
                  "%010zu 00000 n \n"
                  "%010zu 00000 n \n"
                  "%010zu 00000 n \n"
                  "%010zu 00000 n \n"
                  "%010llu 00000 n \n"
                  "trailer\n<< /Size 7 /Root 1 0 R >>\nstartxref\n%llu\n%%%%EOF\n",
                  findOff("1 0 obj"), findOff("2 0 obj"), findOff("3 0 obj"),
                  findOff("4 0 obj"), findOff("5 0 obj"),
                  static_cast<unsigned long long>(obj6Offset),
                  static_cast<unsigned long long>(xrefOffset));
    const std::string trailer(xrefBuf);
    const uint64_t totalSize = xrefOffset + trailer.size();
    const uint64_t len1 = totalSize - contentsEnd;

    char brBuf[64]{};
    std::snprintf(brBuf, sizeof(brBuf), "[%010llu %010llu %010llu %010llu]",
                  0ULL,
                  static_cast<unsigned long long>(contentsStart),
                  static_cast<unsigned long long>(contentsEnd),
                  static_cast<unsigned long long>(len1));
    const std::string brActual(brBuf);
    REQUIRE_EQ(brActual.size(), brPlaceholder.size());

    pwriteAll(obj6Offset, sigPrefix + brActual + mid + hexPlaceholder + sigSuffix + trailer);
    ::close(fd);
    return outPath;
}

// ============================================================================
// [1] All 25 synthetic fixtures + 8 real-world producer corpus PDFs via PdfViewerWidget
// ============================================================================
void testAllFixturesThroughViewer(const QString& fixtureDir,
                                  const QString& samplePdf,
                                  const QString& combinedCaPath) {
    std::cout << "[1] Testing all 25 synthetic fixtures + 8 real-world corpus PDFs via PdfViewerWidget...\n";

    ui::PdfViewerWidget viewer;
    viewer.resize(800, 600);

    // Verification defaults to on (T62); verify disabling prevents background verification.
    REQUIRE(viewer.isSignatureVerificationEnabled());
    viewer.setSignatureVerificationEnabled(false);
    REQUIRE(!viewer.isSignatureVerificationEnabled());
    {
        const QString validPdf = QDir(fixtureDir).filePath(QStringLiteral("01_valid.pdf"));
        int signalsWhileDisabled = 0;
        auto conn = QObject::connect(&viewer, &ui::PdfViewerWidget::signatureReportChanged,
                                     [&]() { ++signalsWhileDisabled; });
        REQUIRE_EQ(viewer.openDocument(validPdf), pdf::DocumentError::None);
        QElapsedTimer wt;
        wt.start();
        while (wt.elapsed() < 150) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        QObject::disconnect(conn);
        REQUIRE_EQ(signalsWhileDisabled, 0);
        REQUIRE_EQ(viewer.signatureReport().status, ui::SignatureReportStatus::Idle);
        REQUIRE(viewer.signatureReport().signatures.empty());
        viewer.closeDocument();
    }
    viewer.setSignatureVerificationEnabled(true);
    REQUIRE(viewer.isSignatureVerificationEnabled());

#ifdef PDF_WORKER_TEST_HOOKS
    viewer.signatureServiceForTesting().setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
    viewer.signatureServiceForTesting().setCaBundleEnvOverrideForTesting(
        CaBundleEnv{combinedCaPath.toStdString()});
#else
    qputenv("SSL_CERT_FILE", combinedCaPath.toUtf8());
#endif

    // Unsigned document -> NoSignatures (no helper spawned).
    {
        REQUIRE_EQ(viewer.openDocument(samplePdf), pdf::DocumentError::None);
        QElapsedTimer wt;
        wt.start();
        while (viewer.signatureReport().status == ui::SignatureReportStatus::InProgress &&
               wt.elapsed() < 5000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        REQUIRE_EQ(viewer.signatureReport().status, ui::SignatureReportStatus::NoSignatures);
        REQUIRE_EQ(viewer.signatureReport().totalSignatureCount, 0);
        REQUIRE(viewer.signatureReport().signatures.empty());
    }

    struct FixtureRow {
        const char* relPath;
        int totalSigs;
        IntegrityStatus integrity;
        SignerTrustStatus trust;
        TrustFailureReason trustReason;
        CoverageStatus coverage;
        TopLevelBadge badge;
        bool clockSensitiveTrust;  // true if 2026-12-13..2056-12-05 window depends on wall clock when hooks OFF
    };

    const std::array<FixtureRow, 33> rows = {{
        {"01_valid.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::VerifiedOffline, true},
        {"02_tampered_content.pdf", 1, IntegrityStatus::InvalidDigest, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::Invalid, true},
        {"03_appended_incremental.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::ModifiedAfterSigning, TopLevelBadge::ValidWithWarnings, true},
        {"04_wrapping_mismatch.pdf", 1, IntegrityStatus::WrappingMismatch, SignerTrustStatus::NotEvaluated,
         TrustFailureReason::NotEvaluated, CoverageStatus::UnverifiedByteRange, TopLevelBadge::Invalid, false},
        {"05_expired_cert.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::ExpiredAtEvalTime,
         TrustFailureReason::Expired, CoverageStatus::WholeDocument, TopLevelBadge::ValidWithWarnings, true},
        {"06_not_yet_valid_cert.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::NotYetValidAtEvalTime,
         TrustFailureReason::NotYetValid, CoverageStatus::WholeDocument, TopLevelBadge::ValidWithWarnings, false},
        {"07_self_signed.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::SelfSigned,
         TrustFailureReason::SelfSigned, CoverageStatus::WholeDocument, TopLevelBadge::ValidWithWarnings, true},
        {"08_wrong_key_usage.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::InvalidKeyUsage,
         TrustFailureReason::WrongKeyUsage, CoverageStatus::WholeDocument, TopLevelBadge::ValidWithWarnings, true},
        {"09_sha1_sig.pdf", 1, IntegrityStatus::WeakSha1, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::ValidWithWarnings, true},
        {"10_md5_sig.pdf", 1, IntegrityStatus::WeakAlgorithm, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::CannotVerify, true},
        {"11_unsupported_rsa1024.pdf", 1, IntegrityStatus::WeakKey, SignerTrustStatus::WeakChain,
         TrustFailureReason::WeakChain, CoverageStatus::WholeDocument, TopLevelBadge::ValidWithWarnings, true},
        {"12_rfc3161_timestamped.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::VerifiedOffline, false},
        {"13_two_sequential_sigs.pdf", 2, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::ExtendedByLaterTrustedSignature, TopLevelBadge::VerifiedOffline, true},
        {"14_docmdp_cert_p1.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::VerifiedOffline, true},
        {"15_corrupted_cms.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::CertSignatureInvalid,
         TrustFailureReason::CertSignatureInvalid, CoverageStatus::WholeDocument, TopLevelBadge::Invalid, true},
        {"16_truncated_cms.pdf", 1, IntegrityStatus::MalformedCms, SignerTrustStatus::NotEvaluated,
         TrustFailureReason::NotEvaluated, CoverageStatus::WholeDocument, TopLevelBadge::Invalid, false},
        {"17_corrupted_signerinfo_sig.pdf", 1, IntegrityStatus::InvalidDigest, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::Invalid, true},
        {"18_corrupted_signed_attrs.pdf", 1, IntegrityStatus::InvalidDigest, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::Invalid, true},
        {"19_corrupted_msg_digest_attr.pdf", 1, IntegrityStatus::InvalidDigest, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::Invalid, true},
        {"20_weak_chain_rsa1024_ca.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::WeakChain,
         TrustFailureReason::WeakChain, CoverageStatus::WholeDocument, TopLevelBadge::ValidWithWarnings, true},
        {"21_weak_chain_sha1_ca.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::WeakChain,
         TrustFailureReason::WeakChain, CoverageStatus::WholeDocument, TopLevelBadge::ValidWithWarnings, true},
        {"22_weak_chain_md5_ca.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::WeakChain,
         TrustFailureReason::WeakChain, CoverageStatus::WholeDocument, TopLevelBadge::ValidWithWarnings, true},
        {"23_two_signer_infos.pdf", 1, IntegrityStatus::MalformedCms, SignerTrustStatus::NotEvaluated,
         TrustFailureReason::NotEvaluated, CoverageStatus::WholeDocument, TopLevelBadge::Invalid, false},
        {"24_missing_content_type.pdf", 1, IntegrityStatus::InvalidContentType, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::Invalid, true},
        {"25_wrong_content_type.pdf", 1, IntegrityStatus::InvalidContentType, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::Invalid, true},
        // 8 real-world producer corpus PDFs
        {"real_world/rw_01_pyhanko_pkcs7_rsa2048.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::VerifiedOffline, true},
        {"real_world/rw_02_pyhanko_cades_ecdsa_p256.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::VerifiedOffline, true},
        {"real_world/rw_03_pyhanko_sha384_lf_tail.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::VerifiedOffline, true},
        {"real_world/rw_04_endesive_pkcs7_rsa2048.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::VerifiedOffline, true},
        {"real_world/rw_05_endesive_pkcs7_sha512.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::VerifiedOffline, true},
        {"real_world/rw_06_pdfbox_bc_der_rsa2048.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::VerifiedOffline, true},
        {"real_world/rw_07_pdfbox_bc_der_ecdsa_p256.pdf", 1, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot,
         TrustFailureReason::Trusted, CoverageStatus::WholeDocument, TopLevelBadge::VerifiedOffline, true},
        {"real_world/rw_08_pdfbox_bc_default_ber.pdf", 1, IntegrityStatus::UnsupportedEncoding, SignerTrustStatus::NotEvaluated,
         TrustFailureReason::NotEvaluated, CoverageStatus::WholeDocument, TopLevelBadge::CannotVerify, false},
    }};

    std::vector<double> timingsMs;
    timingsMs.reserve(rows.size());

    for (const auto& row : rows) {
        const QString fullPath = QDir(fixtureDir).filePath(QString::fromLatin1(row.relPath));
        const std::string fx = row.relPath;
        REQUIRE_FX(QFileInfo::exists(fullPath), fx);

        const bool got = waitForNextSignatureReport(viewer, [&]() {
            REQUIRE_EQ_FX(viewer.openDocument(fullPath), pdf::DocumentError::None, fx);
        });
        REQUIRE_FX(got, fx);

        const auto& rep = viewer.signatureReport();
        REQUIRE_EQ_FX(rep.status, ui::SignatureReportStatus::Completed, fx);
        REQUIRE_EQ_FX(rep.documentId, viewer.currentDocumentId(), fx);
        REQUIRE_EQ_FX(rep.totalSignatureCount, row.totalSigs, fx);
        REQUIRE_EQ_FX(static_cast<int>(rep.signatures.size()), row.totalSigs, fx);
        REQUIRE_FX(!rep.documentChangedOnDisk, fx);
        REQUIRE_FX(!rep.verifierUnavailable, fx);
        REQUIRE_FX(!rep.noTrustStoreFound, fx);
        REQUIRE_EQ_FX(rep.caBundleSource, CaBundleSource::EnvSslCertFile, fx);

        const auto& s0 = rep.signatures[0];
        REQUIRE_EQ_FX(s0.integrity, row.integrity, fx);
#ifdef PDF_WORKER_TEST_HOOKS
        REQUIRE_EQ_FX(s0.trust, row.trust, fx);
        REQUIRE_EQ_FX(s0.trustReason, row.trustReason, fx);
        REQUIRE_EQ_FX(s0.coverage, row.coverage, fx);
        REQUIRE_EQ_FX(rep.documentBadge, row.badge, fx);
        if (row.totalSigs == 2) {
            REQUIRE_EQ_FX(rep.signatures[1].integrity, IntegrityStatus::Intact, fx);
            REQUIRE_EQ_FX(rep.signatures[1].trust, SignerTrustStatus::TrustedSystemRoot, fx);
            REQUIRE_EQ_FX(rep.signatures[1].coverage, CoverageStatus::WholeDocument, fx);
        }
#else
        if (!row.clockSensitiveTrust) {
            REQUIRE_EQ_FX(s0.trust, row.trust, fx);
            REQUIRE_EQ_FX(s0.trustReason, row.trustReason, fx);
            REQUIRE_EQ_FX(s0.coverage, row.coverage, fx);
            REQUIRE_EQ_FX(rep.documentBadge, row.badge, fx);
        } else if (row.integrity != IntegrityStatus::Intact &&
                   (row.badge == TopLevelBadge::Invalid || row.badge == TopLevelBadge::CannotVerify)) {
            REQUIRE_EQ_FX(rep.documentBadge, row.badge, fx);
        }
#endif
        if (std::strcmp(row.relPath, "14_docmdp_cert_p1.pdf") == 0) {
            REQUIRE_EQ_FX(s0.docMdpPermission, 1U, fx);
        }
        if (std::strcmp(row.relPath, "12_rfc3161_timestamped.pdf") == 0) {
            REQUIRE_EQ_FX(s0.timestampStatus, TimestampStatus::VerifiedTrusted, fx);
            REQUIRE_EQ_FX(s0.evalTimeBasis, EvalTimeBasis::VerifiedTimestamp, fx);
        }

        timingsMs.push_back(rep.totalElapsedMs);
        std::cout << "  " << std::left << std::setw(46) << row.relPath
                  << " badge=" << rep.documentBadgeLabel
                  << " (" << std::fixed << std::setprecision(1) << rep.totalElapsedMs << " ms)\n";
    }

    std::sort(timingsMs.begin(), timingsMs.end());
    std::cout << "  Timings across " << timingsMs.size() << " signed PDFs: min="
              << std::fixed << std::setprecision(1) << timingsMs.front()
              << " ms, median=" << timingsMs[timingsMs.size() / 2]
              << " ms, max=" << timingsMs.back() << " ms\n";

    viewer.closeDocument();
}

// ============================================================================
// [2] FileIdentity binding (append byte, touch mtime, mid-hash mutation, rename replacement)
// ============================================================================
void testIdentityBinding(const QString& fixtureDir, const QString& combinedCaPath, const QTemporaryDir& tempDir) {
    std::cout << "[2] Testing retained-descriptor FileIdentity (append, mtime touch, mid-hash mutate, rename)...\n";

    const QString validSrc = QDir(fixtureDir).filePath(QStringLiteral("01_valid.pdf"));
    const QString tamperedSrc = QDir(fixtureDir).filePath(QStringLiteral("02_tampered_content.pdf"));

    ui::PdfViewerWidget viewer;
    viewer.resize(800, 600);
    viewer.setSignatureVerificationEnabled(true);
#ifdef PDF_WORKER_TEST_HOOKS
    viewer.signatureServiceForTesting().setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
    viewer.signatureServiceForTesting().setCaBundleEnvOverrideForTesting(
        CaBundleEnv{combinedCaPath.toStdString()});
#else
    qputenv("SSL_CERT_FILE", combinedCaPath.toUtf8());
#endif

    // 2a. Append 1 byte after open -> DocumentChangedOnDisk (CannotVerify).
    {
        const QString copyPath = tempDir.filePath(QStringLiteral("id_append.pdf"));
        REQUIRE(copyFile(validSrc, copyPath));

        viewer.setSignatureVerificationEnabled(false);
        REQUIRE_EQ(viewer.openDocument(copyPath), pdf::DocumentError::None);

        QFile f(copyPath);
        REQUIRE(f.open(QIODevice::Append));
        REQUIRE(f.write(" ", 1) == 1);
        f.close();

#ifdef PDF_WORKER_TEST_HOOKS
        std::atomic<size_t> chunksHashedAfterAppend{0};
        viewer.signatureServiceForTesting().setAfterChunkReadHookForTesting([&](size_t) {
            chunksHashedAfterAppend.fetch_add(1, std::memory_order_acq_rel);
        });
#endif
        const bool got = waitForNextSignatureReport(viewer, [&]() {
            viewer.setSignatureVerificationEnabled(true);
        });
#ifdef PDF_WORKER_TEST_HOOKS
        viewer.signatureServiceForTesting().setAfterChunkReadHookForTesting({});
        // Before-hash identity check must abort before reading any hash chunk (kills M01!).
        REQUIRE_EQ(chunksHashedAfterAppend.load(), 0U);
#endif
        REQUIRE(got);
        const auto& rep = viewer.signatureReport();
        REQUIRE_EQ(rep.status, ui::SignatureReportStatus::DocumentChanged);
        REQUIRE(rep.documentChangedOnDisk);
        REQUIRE_EQ(rep.documentBadge, TopLevelBadge::CannotVerify);
        REQUIRE(!rep.signatures.empty());
        REQUIRE_EQ(rep.signatures[0].integrity, IntegrityStatus::DocumentChangedOnDisk);
        REQUIRE(rep.signatures[0].badgeResult.integrityText.find("reopen the document") != std::string::npos);
        viewer.closeDocument();
    }

    // 2b. Touch mtime after open (same size & content) -> DocumentChangedOnDisk (CannotVerify).
    {
        const QString copyPath = tempDir.filePath(QStringLiteral("id_touch.pdf"));
        REQUIRE(copyFile(validSrc, copyPath));

        viewer.setSignatureVerificationEnabled(false);
        REQUIRE_EQ(viewer.openDocument(copyPath), pdf::DocumentError::None);

        struct stat st{};
        const QByteArray native = QFile::encodeName(copyPath);
        REQUIRE(::stat(native.constData(), &st) == 0);
        struct timespec ts[2]{};
        ts[0] = st.st_atim;
        ts[1] = st.st_mtim;
        ts[1].tv_sec += 10;
        REQUIRE(::utimensat(AT_FDCWD, native.constData(), ts, 0) == 0);

        const bool got = waitForNextSignatureReport(viewer, [&]() {
            viewer.setSignatureVerificationEnabled(true);
        });
        REQUIRE(got);
        const auto& rep = viewer.signatureReport();
        REQUIRE_EQ(rep.status, ui::SignatureReportStatus::DocumentChanged);
        REQUIRE(rep.documentChangedOnDisk);
        REQUIRE_EQ(rep.documentBadge, TopLevelBadge::CannotVerify);
        viewer.closeDocument();
    }

#ifdef PDF_WORKER_TEST_HOOKS
    // 2c. Mutate file MID-HASH (after before-identity check passes, before after-identity check) -> kills M02!
    {
        const QString copyPath = tempDir.filePath(QStringLiteral("id_midhash.pdf"));
        REQUIRE(copyFile(validSrc, copyPath));

        std::atomic<bool> mutated{false};
        viewer.signatureServiceForTesting().setAfterChunkReadHookForTesting([&](size_t chunkIdx) {
            if (chunkIdx == 0 && !mutated.exchange(true)) {
                const QByteArray native = QFile::encodeName(copyPath);
                const int wfd = ::open(native.constData(), O_WRONLY | O_APPEND);
                if (wfd >= 0) {
                    const char b = '\n';
                    const ssize_t nw = ::write(wfd, &b, 1);
                    REQUIRE(nw == 1);
                    ::close(wfd);
                }
            }
        });

        const bool got = waitForNextSignatureReport(viewer, [&]() {
            REQUIRE_EQ(viewer.openDocument(copyPath), pdf::DocumentError::None);
        });
        viewer.signatureServiceForTesting().setAfterChunkReadHookForTesting({});
        REQUIRE(got);
        REQUIRE(mutated.load());
        const auto& rep = viewer.signatureReport();
        REQUIRE_EQ(rep.status, ui::SignatureReportStatus::DocumentChanged);
        REQUIRE(rep.documentChangedOnDisk);
        REQUIRE_EQ(rep.documentBadge, TopLevelBadge::CannotVerify);
        viewer.closeDocument();
    }
#endif

    // 2d. Replace file by rename() after open -> retained inode stays verifiable (describes opened doc!).
    {
        const QString targetPath = tempDir.filePath(QStringLiteral("id_rename_target.pdf"));
        const QString replacementPath = tempDir.filePath(QStringLiteral("id_rename_replacement.pdf"));
        REQUIRE(copyFile(validSrc, targetPath));
        REQUIRE(copyFile(tamperedSrc, replacementPath));

        viewer.setSignatureVerificationEnabled(false);
        REQUIRE_EQ(viewer.openDocument(targetPath), pdf::DocumentError::None);

        // Atomically replace path with tampered file while viewer keeps original inode open.
        REQUIRE(::rename(QFile::encodeName(replacementPath).constData(),
                         QFile::encodeName(targetPath).constData()) == 0);

        const bool got = waitForNextSignatureReport(viewer, [&]() {
            viewer.setSignatureVerificationEnabled(true);
        });
        REQUIRE(got);
        const auto& rep = viewer.signatureReport();
        REQUIRE_EQ(rep.status, ui::SignatureReportStatus::Completed);
        REQUIRE(!rep.documentChangedOnDisk);
        REQUIRE(!rep.signatures.empty());
        REQUIRE_EQ(rep.signatures[0].integrity, IntegrityStatus::Intact);
#ifdef PDF_WORKER_TEST_HOOKS
        REQUIRE_EQ(rep.documentBadge, TopLevelBadge::VerifiedOffline);
#endif
        viewer.closeDocument();
    }
}

// ============================================================================
// [3] Cancel mid-verification (helper killed + zero FD leak), stale drop, password retry & async open
// ============================================================================
void testCancelStaleAndFdHygiene(const QString& selfExePath,
                                 const QString& fixtureDir,
                                 const QString& samplePdf,
                                 const QString& encryptedPdf,
                                 const QString& combinedCaPath,
                                 const QTemporaryDir& tempDir) {
    std::cout << "[3] Testing cancel mid-verification, stale report drop, password retry, async open, and FD hygiene...\n";

    const QString validPdf = QDir(fixtureDir).filePath(QStringLiteral("01_valid.pdf"));
    const QString tsPdf = QDir(fixtureDir).filePath(QStringLiteral("12_rfc3161_timestamped.pdf"));

    ui::PdfViewerWidget viewer;
    viewer.resize(800, 600);
    viewer.setSignatureVerificationEnabled(true);
#ifdef PDF_WORKER_TEST_HOOKS
    viewer.signatureServiceForTesting().setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
    viewer.signatureServiceForTesting().setCaBundleEnvOverrideForTesting(
        CaBundleEnv{combinedCaPath.toStdString()});
#else
    qputenv("SSL_CERT_FILE", combinedCaPath.toUtf8());
#endif

    auto waitPoolIdle = [&]() {
#ifdef PDF_WORKER_TEST_HOOKS
        viewer.signatureServiceForTesting().waitForIdle();
#endif
        QCoreApplication::processEvents();
    };

    // Warm up worker and SignatureVerificationService before snapshotting baseFds.
    REQUIRE(waitForNextSignatureReport(viewer, [&]() {
        REQUIRE_EQ(viewer.openDocument(validPdf), pdf::DocumentError::None);
    }));
    viewer.closeDocument();
    waitPoolIdle();
    const size_t baseFds = countOpenFds();
    (void)baseFds;
    REQUIRE_EQ(countOpenPdfFds(), 0U);
    (void)samplePdf;

    // 3a. Retained FD lifecycle across sync open A -> sync open B -> password retry -> async open -> close.
    {
        REQUIRE(waitForNextSignatureReport(viewer, [&]() {
            REQUIRE_EQ(viewer.openDocument(validPdf), pdf::DocumentError::None);
        }));
        waitPoolIdle();
        REQUIRE_EQ(countOpenPdfFds(), 1U);
#ifdef PDF_WORKER_TEST_HOOKS
        REQUIRE_EQ(countOpenFds(), baseFds + 1);
#endif

        REQUIRE(waitForNextSignatureReport(viewer, [&]() {
            REQUIRE_EQ(viewer.openDocument(tsPdf), pdf::DocumentError::None);
        }));
        waitPoolIdle();
        // Old retained FD MUST be closed when opening another document (still 1 PDF FD, never 2!).
        REQUIRE_EQ(countOpenPdfFds(), 1U);
#ifdef PDF_WORKER_TEST_HOOKS
        REQUIRE_EQ(countOpenFds(), baseFds + 1);
#endif

        // Password retry: wrong password leaves existing doc & FD intact with zero leak.
        REQUIRE_EQ(viewer.openDocument(encryptedPdf, QStringLiteral("wrongpass")), pdf::DocumentError::BadPassword);
        REQUIRE_EQ(countOpenPdfFds(), 1U);
#ifdef PDF_WORKER_TEST_HOOKS
        REQUIRE_EQ(countOpenFds(), baseFds + 1);
#endif

        // Correct password opens encrypted PDF cleanly (and closes previous retained FD).
        REQUIRE_EQ(viewer.openDocument(encryptedPdf, QStringLiteral("fixture-password")), pdf::DocumentError::None);
        QElapsedTimer wt;
        wt.start();
        while (viewer.signatureReport().status == ui::SignatureReportStatus::InProgress && wt.elapsed() < 3000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        }
        waitPoolIdle();
        REQUIRE_EQ(countOpenPdfFds(), 1U);
#ifdef PDF_WORKER_TEST_HOOKS
        REQUIRE_EQ(countOpenFds(), baseFds + 1);
#endif

        // Async open of a signed fixture binds retained FD and completes signature verification.
        {
            QEventLoop loop;
            QTimer timer;
            timer.setSingleShot(true);
            bool loaded = false;
            bool verified = false;
            auto c1 = QObject::connect(&viewer, &ui::PdfViewerWidget::documentLoaded, &loop,
                                       [&](const QString&, int) { loaded = true; });
            auto c2 = QObject::connect(&viewer, &ui::PdfViewerWidget::signatureReportChanged, &loop, [&]() {
                if (loaded && viewer.signatureReport().status == ui::SignatureReportStatus::Completed) {
                    verified = true;
                    loop.quit();
                }
            });
            QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
            viewer.openDocumentAsync(validPdf);
            timer.start(15000);
            loop.exec();
            QObject::disconnect(c1);
            QObject::disconnect(c2);
            REQUIRE(loaded);
            REQUIRE(verified);
            REQUIRE_EQ(viewer.signatureReport().signatures[0].integrity, IntegrityStatus::Intact);
            waitPoolIdle();
            REQUIRE_EQ(countOpenPdfFds(), 1U);
#ifdef PDF_WORKER_TEST_HOOKS
            REQUIRE_EQ(countOpenFds(), baseFds + 1);
#endif
        }

        // Closing document MUST close the retained FD back to exact baseFds (kills M07!).
        viewer.closeDocument();
        waitPoolIdle();
        REQUIRE_EQ(countOpenPdfFds(), 0U);
#ifdef PDF_WORKER_TEST_HOOKS
        REQUIRE_EQ(countOpenFds(), baseFds);
#endif
    }

#ifdef PDF_WORKER_TEST_HOOKS
    // 3b. Close mid-verification while delayed helper is running -> no report arrives, helper killed, 0 FD leak!
    {
        const QString pidFile = tempDir.filePath(QStringLiteral("delay_cancel.pid"));
        QFile::remove(pidFile);

        viewer.signatureServiceForTesting().setHelperPathOverrideForTesting(selfExePath);
        viewer.signatureServiceForTesting().setHelperExtraArgsForTesting(
            {QStringLiteral("--delay-helper"), pidFile, QStringLiteral("8000")});
        viewer.signatureServiceForTesting().setHelperTimeoutMsForTesting(10000);

        int reportSignals = 0;
        auto conn = QObject::connect(&viewer, &ui::PdfViewerWidget::signatureReportChanged,
                                     [&]() { ++reportSignals; });

        REQUIRE_EQ(viewer.openDocument(validPdf), pdf::DocumentError::None);

        // Wait until the delayed helper writes its PID to pidFile (proving helper is actually running).
        pid_t helperPid = -1;
        QElapsedTimer waitPid;
        waitPid.start();
        while (waitPid.elapsed() < 5000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QFile pf(pidFile);
            if (pf.open(QIODevice::ReadOnly)) {
                const QByteArray txt = pf.readAll().trimmed();
                if (!txt.isEmpty()) {
                    helperPid = static_cast<pid_t>(txt.toLongLong());
                    if (helperPid > 0) break;
                }
            }
        }
        REQUIRE(helperPid > 0);
        REQUIRE(::kill(helperPid, 0) == 0);

        // Close mid-verification!
        QElapsedTimer cancelTimer;
        cancelTimer.start();
        viewer.closeDocument();
        viewer.signatureServiceForTesting().waitForIdle();
        const qint64 cancelMs = cancelTimer.elapsed();

        // Give event loop a brief turn to verify no late/stale signal was queued.
        QEventLoop settle;
        QTimer::singleShot(100, &settle, &QEventLoop::quit);
        settle.exec();
        QObject::disconnect(conn);

        REQUIRE_EQ(reportSignals, 0);
        REQUIRE(cancelMs < 2000);  // Must kill promptly via cancelFlag, NOT wait 8-10s timeout!
        REQUIRE(::kill(helperPid, 0) == -1 && errno == ESRCH);
        REQUIRE_EQ(countOpenFds(), baseFds);
        std::cout << "  mid-verification close cancelled & killed helper PID " << helperPid
                  << " in " << cancelMs << " ms (0 reports, 0 FD leaks)\n";

        viewer.signatureServiceForTesting().resetTestOverridesForTesting();
        viewer.signatureServiceForTesting().setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
        viewer.signatureServiceForTesting().setCaBundleEnvOverrideForTesting(
            CaBundleEnv{combinedCaPath.toStdString()});
    }

    // 3c. Open doc B while doc A is mid-verification -> doc A's report dropped, ONLY doc B's report arrives!
    {
        const QString pidFile = tempDir.filePath(QStringLiteral("delay_stale.pid"));
        QFile::remove(pidFile);

        viewer.signatureServiceForTesting().setHelperPathOverrideForTesting(selfExePath);
        viewer.signatureServiceForTesting().setHelperExtraArgsForTesting(
            {QStringLiteral("--delay-helper"), pidFile, QStringLiteral("8000")});
        viewer.signatureServiceForTesting().setHelperTimeoutMsForTesting(10000);

        std::vector<int64_t> deliveredDocIds;
        auto conn = QObject::connect(&viewer, &ui::PdfViewerWidget::signatureReportChanged, [&]() {
            deliveredDocIds.push_back(viewer.signatureReport().documentId);
        });

        REQUIRE_EQ(viewer.openDocument(validPdf), pdf::DocumentError::None);
        const int64_t docAId = viewer.currentDocumentId();

        pid_t helperPid = -1;
        QElapsedTimer waitPid;
        waitPid.start();
        while (waitPid.elapsed() < 5000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QFile pf(pidFile);
            if (pf.open(QIODevice::ReadOnly)) {
                const QByteArray txt = pf.readAll().trimmed();
                if (!txt.isEmpty()) {
                    helperPid = static_cast<pid_t>(txt.toLongLong());
                    if (helperPid > 0) break;
                }
            }
        }
        REQUIRE(helperPid > 0);

        // Restore real helper and immediately open doc B (tsPdf) while doc A is stalled!
        viewer.signatureServiceForTesting().setHelperPathOverrideForTesting(std::nullopt);
        viewer.signatureServiceForTesting().setHelperExtraArgsForTesting({});
        viewer.signatureServiceForTesting().setHelperTimeoutMsForTesting(5000);

        REQUIRE(waitForNextSignatureReport(viewer, [&]() {
            REQUIRE_EQ(viewer.openDocument(tsPdf), pdf::DocumentError::None);
        }));
        const int64_t docBId = viewer.currentDocumentId();
        REQUIRE(docBId != docAId);

        viewer.signatureServiceForTesting().waitForIdle();
        QCoreApplication::processEvents();
        QObject::disconnect(conn);

        REQUIRE(::kill(helperPid, 0) == -1 && errno == ESRCH);
        REQUIRE_EQ(deliveredDocIds.size(), 1U);
        REQUIRE_EQ(deliveredDocIds[0], docBId);
        REQUIRE_EQ(viewer.signatureReport().signatures[0].timestampStatus, TimestampStatus::VerifiedTrusted);

        viewer.closeDocument();
        REQUIRE_EQ(countOpenFds(), baseFds);
    }

    // 3d. Already-queued stale report dropped by generation guard even if cancel() arrives after run() finishes (kills M06!).
    {
        ui::RetainedDocumentFd rfd;
        pdf::DocumentError err = pdf::DocumentError::None;
        std::string absPath;
        REQUIRE(ui::RetainedDocumentFd::openRegularFile(validPdf, rfd, err, &absPath));

        pdf::ipc::WorkerClient wc;
        REQUIRE_EQ(wc.openDocumentFromFdSync(1, rfd.dupCloexec(), absPath).error, pdf::DocumentError::None);
        const auto metaResp = wc.signatureInfoSync(1);
        REQUIRE(metaResp.success && metaResp.signatures.size() == 1);
        wc.closeDocumentSync();
        wc.stop();

        ui::SignatureVerificationService svc;
        svc.setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
        svc.setCaBundleEnvOverrideForTesting(CaBundleEnv{combinedCaPath.toStdString()});

        int delivered = 0;
        QObject::connect(&svc, &ui::SignatureVerificationService::verificationFinished,
                         [&](const ui::SignatureReport&) { ++delivered; });

        svc.verifyDocument(42, rfd.dupCloexec(), rfd.identity(), 1, metaResp.signatures);
        // Wait for worker thread to finish and queue verificationFinished onto the main-thread event loop
        // WITHOUT pumping Qt events yet, then cancel so the queued report becomes stale.
        svc.waitForIdle();
        svc.cancel();
        QCoreApplication::processEvents();
        REQUIRE_EQ(delivered, 0);
    }
#else
    (void)selfExePath;
    (void)tempDir;
    std::cout << "  -> Delayed-helper cancel/stale subtests skipped (requires ENABLE_TEST_HOOKS=ON)\n";
#endif
}

// ============================================================================
// [4] Failure modes: missing helper, missing CA bundle, oversized/non-regular CA, timeout
// ============================================================================
void testFailureModes(const QString& selfExePath,
                      const QString& fixtureDir,
                      const QString& combinedCaPath,
                      const QTemporaryDir& tempDir) {
    std::cout << "[4] Testing failure modes (missing helper, missing CA, oversized/FIFO/dir CA, timeout)...\n";

    const QString validPdf = QDir(fixtureDir).filePath(QStringLiteral("01_valid.pdf"));

    ui::PdfViewerWidget viewer;
    viewer.resize(800, 600);
    viewer.setSignatureVerificationEnabled(true);

    // Prepare oversized (> 4 MiB) CA file, directory path, and FIFO path.
    const QString oversizedCa = tempDir.filePath(QStringLiteral("oversized_ca.pem"));
    {
        QFile f(oversizedCa);
        REQUIRE(f.open(QIODevice::WriteOnly));
        REQUIRE(f.resize(static_cast<qint64>(kMaxCaBundleBytes) + 1));
        f.close();
    }
    const QString dirCa = tempDir.filePath(QStringLiteral("ca_dir"));
    REQUIRE(QDir().mkpath(dirCa));
    const QString fifoCa = tempDir.filePath(QStringLiteral("ca_pipe.fifo"));
    REQUIRE(::mkfifo(QFile::encodeName(fifoCa).constData(), 0600) == 0);

    // Without hooks: verify FIFO / dir / oversized SSL_CERT_FILE do NOT hang and fall back cleanly.
    for (const QString& badCa : {oversizedCa, dirCa, fifoCa}) {
        qputenv("SSL_CERT_FILE", badCa.toUtf8());
        REQUIRE(waitForNextSignatureReport(viewer, [&]() {
            REQUIRE_EQ(viewer.openDocument(validPdf), pdf::DocumentError::None);
        }));
        const auto& rep = viewer.signatureReport();
        REQUIRE_EQ(rep.status, ui::SignatureReportStatus::Completed);
        REQUIRE(rep.caBundleSource != CaBundleSource::EnvSslCertFile);
        REQUIRE_EQ(rep.signatures[0].integrity, IntegrityStatus::Intact);
        viewer.closeDocument();
    }
    qputenv("SSL_CERT_FILE", combinedCaPath.toUtf8());

#ifdef PDF_WORKER_TEST_HOOKS
    // 4a. Missing helper -> CannotVerify (verifierUnavailable), never VerifiedOffline! (Kills M11!)
    {
        viewer.signatureServiceForTesting().resetTestOverridesForTesting();
        viewer.signatureServiceForTesting().setHelperPathOverrideForTesting(
            QStringLiteral("/nonexistent/t61_missing_pdf_sig_verifier"));
        REQUIRE(waitForNextSignatureReport(viewer, [&]() {
            REQUIRE_EQ(viewer.openDocument(validPdf), pdf::DocumentError::None);
        }));
        const auto& rep = viewer.signatureReport();
        REQUIRE_EQ(rep.status, ui::SignatureReportStatus::Unavailable);
        REQUIRE(rep.verifierUnavailable);
        REQUIRE_EQ(rep.documentBadge, TopLevelBadge::CannotVerify);
        REQUIRE_EQ(rep.documentBadgeLabel, std::string("Signature cannot be verified"));
        REQUIRE(rep.summaryDetail.find("does not mean the signature is invalid") != std::string::npos);
        viewer.closeDocument();
    }

    // 4b. Missing CA bundle -> noTrustStoreFound == true, trust degrades to UnknownIssuer / NoCaStore.
    {
        viewer.signatureServiceForTesting().resetTestOverridesForTesting();
        viewer.signatureServiceForTesting().setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
        viewer.signatureServiceForTesting().setCaBundleEnvOverrideForTesting(CaBundleEnv{});
        viewer.signatureServiceForTesting().setHelperDefaultCaPathOverrideForTesting(std::string{});
        viewer.signatureServiceForTesting().setDisableFallbackCaPathsForTesting(true);

        REQUIRE(waitForNextSignatureReport(viewer, [&]() {
            REQUIRE_EQ(viewer.openDocument(validPdf), pdf::DocumentError::None);
        }));
        const auto& rep = viewer.signatureReport();
        REQUIRE_EQ(rep.status, ui::SignatureReportStatus::Completed);
        REQUIRE(rep.noTrustStoreFound);
        REQUIRE_EQ(rep.caBundleSource, CaBundleSource::None);
        REQUIRE_EQ(rep.signatures[0].integrity, IntegrityStatus::Intact);
        REQUIRE_EQ(rep.signatures[0].trust, SignerTrustStatus::UnknownIssuer);
        REQUIRE_EQ(rep.signatures[0].trustReason, TrustFailureReason::NoCaStore);
        REQUIRE_EQ(rep.documentBadge, TopLevelBadge::ValidWithWarnings);
        REQUIRE(rep.summaryDetail.find("No system trust store") != std::string::npos);
        viewer.closeDocument();
    }

    // 4c. Oversized / directory / FIFO CA bundle with no fallbacks -> rejected cleanly, noTrustStoreFound == true.
    for (const QString& badCa : {oversizedCa, dirCa, fifoCa}) {
        viewer.signatureServiceForTesting().resetTestOverridesForTesting();
        viewer.signatureServiceForTesting().setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
        viewer.signatureServiceForTesting().setCaBundleEnvOverrideForTesting(
            CaBundleEnv{badCa.toStdString()});
        viewer.signatureServiceForTesting().setHelperDefaultCaPathOverrideForTesting(std::string{});
        viewer.signatureServiceForTesting().setDisableFallbackCaPathsForTesting(true);

        REQUIRE(waitForNextSignatureReport(viewer, [&]() {
            REQUIRE_EQ(viewer.openDocument(validPdf), pdf::DocumentError::None);
        }));
        const auto& rep = viewer.signatureReport();
        REQUIRE_EQ(rep.status, ui::SignatureReportStatus::Completed);
        REQUIRE(rep.noTrustStoreFound);
        REQUIRE_EQ(rep.caBundleSource, CaBundleSource::None);
        REQUIRE_EQ(rep.signatures[0].trust, SignerTrustStatus::UnknownIssuer);
        viewer.closeDocument();
    }

    // 4d. Helper timeout -> killed cleanly, CannotVerify, helper PID dead.
    {
        const QString pidFile = tempDir.filePath(QStringLiteral("delay_timeout.pid"));
        QFile::remove(pidFile);
        viewer.signatureServiceForTesting().resetTestOverridesForTesting();
        viewer.signatureServiceForTesting().setHelperPathOverrideForTesting(selfExePath);
        viewer.signatureServiceForTesting().setHelperExtraArgsForTesting(
            {QStringLiteral("--delay-helper"), pidFile, QStringLiteral("5000")});
        viewer.signatureServiceForTesting().setHelperTimeoutMsForTesting(250);
        viewer.signatureServiceForTesting().setCaBundleEnvOverrideForTesting(
            CaBundleEnv{combinedCaPath.toStdString()});

        QElapsedTimer wt;
        wt.start();
        REQUIRE(waitForNextSignatureReport(viewer, [&]() {
            REQUIRE_EQ(viewer.openDocument(validPdf), pdf::DocumentError::None);
        }));
        const qint64 elapsed = wt.elapsed();
        const auto& rep = viewer.signatureReport();
        REQUIRE(elapsed < 3000);
        REQUIRE_EQ(rep.status, ui::SignatureReportStatus::Completed);
        REQUIRE(rep.signatures[0].timedOut);
        REQUIRE_EQ(rep.documentBadge, TopLevelBadge::CannotVerify);

        QFile pf(pidFile);
        if (pf.open(QIODevice::ReadOnly)) {
            const pid_t pid = static_cast<pid_t>(pf.readAll().trimmed().toLongLong());
            if (pid > 0) {
                REQUIRE(::kill(pid, 0) == -1 && errno == ESRCH);
            }
        }
        viewer.closeDocument();
    }
#else
    (void)selfExePath;
    std::cout << "  -> Missing-helper/missing-CA/timeout hook subtests skipped (requires ENABLE_TEST_HOOKS=ON)\n";
#endif
}

// ============================================================================
// [5] Limits: > 64 signatures amber badge + 100 MiB sparse signed file speed & 1-chunk cancel
// ============================================================================
void testLimitsAndSparse100MiB(const QString& fixtureDir,
                               const QString& combinedCaPath,
                               const QTemporaryDir& tempDir) {
    std::cout << "[5] Testing > 64 signatures cap and 100 MiB sparse signed PDF hashing & 1-chunk cancel...\n";

    const QString validPdf = QDir(fixtureDir).filePath(QStringLiteral("01_valid.pdf"));

    // 5a. Real 70-signature PDF through PdfViewerWidget -> totalSignatureCount == 70, 64 verified, cap flagged.
    {
        const QString pdf70 = buildManySignaturesPdf(tempDir, QStringLiteral("seventy_sigs.pdf"), 70);
        ui::PdfViewerWidget viewer;
        viewer.resize(800, 600);
        viewer.setSignatureVerificationEnabled(true);
#ifdef PDF_WORKER_TEST_HOOKS
        viewer.signatureServiceForTesting().setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
        viewer.signatureServiceForTesting().setCaBundleEnvOverrideForTesting(
            CaBundleEnv{combinedCaPath.toStdString()});
#else
        qputenv("SSL_CERT_FILE", combinedCaPath.toUtf8());
#endif
        REQUIRE(waitForNextSignatureReport(viewer, [&]() {
            REQUIRE_EQ(viewer.openDocument(pdf70), pdf::DocumentError::None);
        }));
        const auto& rep = viewer.signatureReport();
        REQUIRE_EQ(rep.totalSignatureCount, 70);
        REQUIRE(rep.signatureCountExceedsCap);
        REQUIRE_EQ(rep.signatures.size(), 64U);
        REQUIRE(rep.documentBadge != TopLevelBadge::VerifiedOffline);
        REQUIRE(!rep.signatures[0].badgeResult.truncationWarning.empty());
        viewer.closeDocument();
    }

    // 5b. Intact + Trusted signature with totalSignatureCount = 70 -> strictly Amber ValidWithWarnings!
    {
        ui::RetainedDocumentFd rfd;
        pdf::DocumentError err = pdf::DocumentError::None;
        std::string absPath;
        REQUIRE(ui::RetainedDocumentFd::openRegularFile(validPdf, rfd, err, &absPath));

        pdf::ipc::WorkerClient wc;
        REQUIRE_EQ(wc.openDocumentFromFdSync(1, rfd.dupCloexec(), absPath).error, pdf::DocumentError::None);
        const auto metaResp = wc.signatureInfoSync(1);
        REQUIRE(metaResp.success && metaResp.signatures.size() == 1);
        wc.closeDocumentSync();
        wc.stop();

        ui::SignatureVerificationService svc;
#ifdef PDF_WORKER_TEST_HOOKS
        svc.setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
        svc.setCaBundleEnvOverrideForTesting(CaBundleEnv{combinedCaPath.toStdString()});
#endif
        ui::SignatureReport rep{};
        REQUIRE(waitForServiceReport(svc, [&]() {
            svc.verifyDocument(1, rfd.dupCloexec(), rfd.identity(), 70, metaResp.signatures);
        }, rep));
        REQUIRE_EQ(rep.totalSignatureCount, 70);
        REQUIRE(rep.signatureCountExceedsCap);
        REQUIRE_EQ(rep.signatures[0].integrity, IntegrityStatus::Intact);
        REQUIRE_EQ(rep.documentBadge, TopLevelBadge::ValidWithWarnings);
    }

    // 5c. 100 MiB sparse signed PDF: hashes cleanly within time budget AND cancels within 1 chunk!
    {
        const QString sparsePdf = buildSparse100MiBSignedPdf(tempDir, validPdf);
        ui::PdfViewerWidget viewer;
        viewer.resize(800, 600);
        viewer.setSignatureVerificationEnabled(true);
#ifdef PDF_WORKER_TEST_HOOKS
        viewer.signatureServiceForTesting().setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
        viewer.signatureServiceForTesting().setCaBundleEnvOverrideForTesting(
            CaBundleEnv{combinedCaPath.toStdString()});
#endif

        QElapsedTimer wt;
        wt.start();
        REQUIRE(waitForNextSignatureReport(viewer, [&]() {
            REQUIRE_EQ(viewer.openDocument(sparsePdf), pdf::DocumentError::None);
        }, 30000));
        const qint64 hashElapsedMs = wt.elapsed();
        const auto& rep = viewer.signatureReport();
        REQUIRE_EQ(rep.status, ui::SignatureReportStatus::Completed);
        REQUIRE_EQ(rep.signatures.size(), 1U);
        // CMS bytes came from 01_valid.pdf while document bytes are 100 MiB sparse -> digest must mismatch cleanly.
        REQUIRE_EQ(rep.signatures[0].integrity, IntegrityStatus::InvalidDigest);
        REQUIRE_EQ(rep.documentBadge, TopLevelBadge::Invalid);
        REQUIRE(hashElapsedMs < 15000);
        std::cout << "  100 MiB sparse signed PDF hashed & verified in " << hashElapsedMs << " ms\n";
        viewer.closeDocument();

#ifdef PDF_WORKER_TEST_HOOKS
        // Single-chunk cancellation on the 100 MiB sparse file (kills M05!).
        ui::RetainedDocumentFd rfd;
        pdf::DocumentError err = pdf::DocumentError::None;
        std::string absPath;
        REQUIRE(ui::RetainedDocumentFd::openRegularFile(sparsePdf, rfd, err, &absPath));

        pdf::ipc::WorkerClient wc;
        REQUIRE_EQ(wc.openDocumentFromFdSync(1, rfd.dupCloexec(), absPath).error, pdf::DocumentError::None);
        const auto metaResp = wc.signatureInfoSync(1);
        REQUIRE(metaResp.success && metaResp.signatures.size() == 1);
        wc.closeDocumentSync();
        wc.stop();

        ui::SignatureVerificationService svc;
        svc.setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
        svc.setCaBundleEnvOverrideForTesting(CaBundleEnv{combinedCaPath.toStdString()});

        std::atomic<size_t> chunksRead{0};
        int reportsDelivered = 0;
        QObject::connect(&svc, &ui::SignatureVerificationService::verificationFinished,
                         [&](const ui::SignatureReport&) { ++reportsDelivered; });
        svc.setAfterChunkReadHookForTesting([&](size_t idx) {
            chunksRead.fetch_add(1, std::memory_order_acq_rel);
            if (idx == 0) {
                svc.cancel();
            }
        });

        QElapsedTimer cancelT;
        cancelT.start();
        svc.verifyDocument(1, rfd.dupCloexec(), rfd.identity(), 1, metaResp.signatures);
        svc.waitForIdle();
        QCoreApplication::processEvents();
        const qint64 cancelMs = cancelT.elapsed();

        REQUIRE_EQ(chunksRead.load(), 1U);  // Polled cancelFlag right after chunk 0 (1 chunk of ~1600)!
        REQUIRE_EQ(reportsDelivered, 0);
        REQUIRE(cancelMs < 1000);
        std::cout << "  100 MiB sparse PDF cancelled after " << chunksRead.load()
                  << " chunk (64 KiB) in " << cancelMs << " ms\n";
#endif
    }
}

// ============================================================================
// [6] Incremental save re-verification (ModifiedAfterSigning) & crash recovery
// ============================================================================
void testSaveAndCrashRecovery(const QString& fixtureDir,
                              const QString& combinedCaPath,
                              const QTemporaryDir& tempDir) {
    std::cout << "[6] Testing incremental save re-verification and crash recovery...\n";

    const QString validSrc = QDir(fixtureDir).filePath(QStringLiteral("01_valid.pdf"));

    // 6a. Incremental save of a signed fixture re-verifies automatically and reports ModifiedAfterSigning (kills M09!).
    {
        const QString saveCopy = tempDir.filePath(QStringLiteral("save_reverify.pdf"));
        REQUIRE(copyFile(validSrc, saveCopy));

        ui::PdfViewerWidget viewer;
        viewer.resize(800, 600);
        viewer.setSignatureVerificationEnabled(true);
#ifdef PDF_WORKER_TEST_HOOKS
        viewer.signatureServiceForTesting().setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
        viewer.signatureServiceForTesting().setCaBundleEnvOverrideForTesting(
            CaBundleEnv{combinedCaPath.toStdString()});
#else
        qputenv("SSL_CERT_FILE", combinedCaPath.toUtf8());
#endif

        REQUIRE(waitForNextSignatureReport(viewer, [&]() {
            REQUIRE_EQ(viewer.openDocument(saveCopy), pdf::DocumentError::None);
        }));
        const auto beforeId = viewer.signatureReport().openIdentity;
        const int64_t beforeDocId = viewer.signatureReport().documentId;
        REQUIRE_EQ(viewer.signatureReport().signatures[0].integrity, IntegrityStatus::Intact);
        REQUIRE_EQ(viewer.signatureReport().signatures[0].coverage, CoverageStatus::WholeDocument);

        REQUIRE(viewer.addTextAnnotation(0, 100.0, 100.0, QStringLiteral("T61 incremental edit")));
        REQUIRE(waitForNextSignatureReport(viewer, [&]() {
            REQUIRE(viewer.saveDocument());
        }));

        const auto& afterRep = viewer.signatureReport();
        REQUIRE_EQ(afterRep.status, ui::SignatureReportStatus::Completed);
        REQUIRE(afterRep.documentId != beforeDocId);
        REQUIRE(afterRep.openIdentity.size > beforeId.size);
        REQUIRE(!afterRep.documentChangedOnDisk);
        REQUIRE_EQ(afterRep.signatures.size(), 1U);
        REQUIRE_EQ(afterRep.signatures[0].integrity, IntegrityStatus::Intact);
        REQUIRE_EQ(afterRep.signatures[0].coverage, CoverageStatus::ModifiedAfterSigning);
        REQUIRE(afterRep.signatures[0].uncoveredTrailingBytes > 0);
        REQUIRE_EQ(afterRep.documentBadge, TopLevelBadge::ValidWithWarnings);
        std::cout << "  incremental save re-verified: ModifiedAfterSigning (+"
                  << afterRep.signatures[0].uncoveredTrailingBytes << " B)\n";
        viewer.closeDocument();
    }

#ifdef PDF_WORKER_TEST_HOOKS
    // 6b. Crash recovery on a dirty signed document reopens descriptor and restarts signature verification.
    {
        const QString crashCopy = tempDir.filePath(QStringLiteral("crash_reverify.pdf"));
        REQUIRE(copyFile(validSrc, crashCopy));

        ui::PdfViewerWidget viewer;
        viewer.resize(800, 600);
        viewer.setSignatureVerificationEnabled(true);
        viewer.signatureServiceForTesting().setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
        viewer.signatureServiceForTesting().setCaBundleEnvOverrideForTesting(
            CaBundleEnv{combinedCaPath.toStdString()});

        REQUIRE(waitForNextSignatureReport(viewer, [&]() {
            REQUIRE_EQ(viewer.openDocument(crashCopy), pdf::DocumentError::None);
        }));
        const int64_t initialDocId = viewer.currentDocumentId();

        REQUIRE(viewer.addTextAnnotation(0, 120.0, 120.0, QStringLiteral("Unsaved before crash")));
        REQUIRE(viewer.editLog().isDirty());

        QEventLoop loop;
        QTimer timer;
        timer.setSingleShot(true);
        bool recovered = false;
        bool reverified = false;
        auto c1 = QObject::connect(&viewer, &ui::PdfViewerWidget::editsRecovered, &loop,
                                   [&](int count) {
                                       if (count == 1) recovered = true;
                                       if (recovered && reverified) loop.quit();
                                   });
        auto c2 = QObject::connect(&viewer, &ui::PdfViewerWidget::signatureReportChanged, &loop, [&]() {
            if (viewer.signatureReport().status == ui::SignatureReportStatus::Completed &&
                viewer.signatureReport().documentId != initialDocId) {
                reverified = true;
                if (recovered && reverified) loop.quit();
            }
        });
        QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);

        viewer.simulateWorkerCrashForTesting();
        timer.start(15000);
        loop.exec();
        QObject::disconnect(c1);
        QObject::disconnect(c2);

        REQUIRE(recovered);
        REQUIRE(reverified);
        REQUIRE_EQ(viewer.signatureReport().signatures[0].integrity, IntegrityStatus::Intact);
        REQUIRE_EQ(viewer.signatureReport().documentBadge, TopLevelBadge::VerifiedOffline);
        viewer.closeDocument();
    }
#endif
}

// ============================================================================
// [7] Direct orchestrator policy invariants (kills M04, M08, M10, M12)
// ============================================================================
void testOrchestratorInvariants(const QString& fixtureDir,
                                const QString& combinedCaPath,
                                const QTemporaryDir& tempDir) {
    std::cout << "[7] Testing orchestrator invariants (untrusted ByteRange, coverage sort, metadata-only SubFilter)...\n";
    (void)combinedCaPath;

    const QString validPdf = QDir(fixtureDir).filePath(QStringLiteral("01_valid.pdf"));
    const QString twoSigPdf = QDir(fixtureDir).filePath(QStringLiteral("13_two_sequential_sigs.pdf"));

    // 7a. Forged worker ByteRange rejected independently of worker's hasValidByteRange flag (kills M04!).
    {
        ui::RetainedDocumentFd rfd;
        pdf::DocumentError err = pdf::DocumentError::None;
        REQUIRE(ui::RetainedDocumentFd::openRegularFile(validPdf, rfd, err));

        pdf::SignatureMetadata forged{};
        forged.index = 0;
        forged.hasValidByteRange = true;
        forged.byteRange = {0, 200, 100, 200};  // Overlapping!
        forged.subFilter = "adbe.pkcs7.detached";

        ui::SignatureVerificationService svc;
#ifdef PDF_WORKER_TEST_HOOKS
        svc.setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
        svc.setCaBundleEnvOverrideForTesting(CaBundleEnv{combinedCaPath.toStdString()});
#endif
        ui::SignatureReport rep{};
        REQUIRE(waitForServiceReport(svc, [&]() {
            svc.verifyDocument(1, rfd.dupCloexec(), rfd.identity(), 1, {forged});
        }, rep));
        REQUIRE_EQ(rep.signatures[0].byteRangeStatus, ByteRangeStatus::RangesOverlapOrNotOrdered);
        REQUIRE_EQ(rep.signatures[0].extractStatus, ContentsExtractStatus::Ok);
        REQUIRE_EQ(rep.signatures[0].integrity, IntegrityStatus::WrappingMismatch);
        REQUIRE_EQ(rep.signatures[0].coverage, CoverageStatus::UnverifiedByteRange);
        REQUIRE_EQ(rep.documentBadge, TopLevelBadge::Invalid);

        // Also out-of-file-bounds ByteRange (valid up to 512 MiB on wire, but exceeds actual file size!).
        forged.byteRange = {0, 100, 200, static_cast<int64_t>(rfd.identity().size) + 500};
        REQUIRE(waitForServiceReport(svc, [&]() {
            svc.verifyDocument(2, rfd.dupCloexec(), rfd.identity(), 1, {forged});
        }, rep));
        REQUIRE_EQ(rep.signatures[0].byteRangeStatus, ByteRangeStatus::OutOfFileBounds);
        REQUIRE_EQ(rep.signatures[0].extractStatus, ContentsExtractStatus::Ok);
        REQUIRE_EQ(rep.signatures[0].integrity, IntegrityStatus::WrappingMismatch);
        REQUIRE_EQ(rep.documentBadge, TopLevelBadge::Invalid);
    }

    // 7b. Out-of-order multi-signature metadata with 1-byte LF tail MUST be sorted by range end (kills M10!).
    {
        const QString twoLfPath = tempDir.filePath(QStringLiteral("two_sigs_lf.pdf"));
        REQUIRE(copyFile(twoSigPdf, twoLfPath));
        {
            QFile f(twoLfPath);
            REQUIRE(f.open(QIODevice::Append));
            REQUIRE(f.write("\n", 1) == 1);
            f.close();
        }

        ui::RetainedDocumentFd rfd;
        pdf::DocumentError err = pdf::DocumentError::None;
        std::string absPath;
        REQUIRE(ui::RetainedDocumentFd::openRegularFile(twoLfPath, rfd, err, &absPath));

        pdf::ipc::WorkerClient wc;
        REQUIRE_EQ(wc.openDocumentFromFdSync(1, rfd.dupCloexec(), absPath).error, pdf::DocumentError::None);
        auto metaResp = wc.signatureInfoSync(1);
        REQUIRE(metaResp.success && metaResp.signatures.size() == 2);
        wc.closeDocumentSync();
        wc.stop();

        // Reverse the order to simulate PDFs whose /AcroForm /Fields lists later signatures first.
        std::vector<pdf::SignatureMetadata> reversed = {metaResp.signatures[1], metaResp.signatures[0]};

        ui::SignatureVerificationService svc;
#ifdef PDF_WORKER_TEST_HOOKS
        svc.setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
        svc.setCaBundleEnvOverrideForTesting(CaBundleEnv{combinedCaPath.toStdString()});
#endif
        ui::SignatureReport rep{};
        REQUIRE(waitForServiceReport(svc, [&]() {
            svc.verifyDocument(1, rfd.dupCloexec(), rfd.identity(), 2, reversed);
        }, rep));
        REQUIRE_EQ(rep.signatures.size(), 2U);
#ifdef PDF_WORKER_TEST_HOOKS
        REQUIRE_EQ(rep.signatures[0].coverage, CoverageStatus::ExtendedByLaterTrustedSignature);
        REQUIRE_EQ(rep.signatures[1].coverage, CoverageStatus::WholeDocument);
        REQUIRE_EQ(rep.documentBadge, TopLevelBadge::VerifiedOffline);
#else
        REQUIRE(rep.signatures[0].coverage == CoverageStatus::ExtendedByLaterTrustedSignature ||
                rep.signatures[0].coverage == CoverageStatus::ExtendedByLaterUntrustedSignature);
        REQUIRE_EQ(rep.signatures[1].coverage, CoverageStatus::WholeDocument);
#endif
    }

    // 7c. Never reads /SubFilter outside the metadata call (kills M12!).
    // 01_valid.pdf contains `/SubFilter /adbe.pkcs7.detached` in its raw bytes, yet when metadata
    // supplies `adbe.x509.rsa_sha1`, the orchestrator MUST honor the metadata call -> UnsupportedSubFilter.
    {
        ui::RetainedDocumentFd rfd;
        pdf::DocumentError err = pdf::DocumentError::None;
        std::string absPath;
        REQUIRE(ui::RetainedDocumentFd::openRegularFile(validPdf, rfd, err, &absPath));

        pdf::ipc::WorkerClient wc;
        REQUIRE_EQ(wc.openDocumentFromFdSync(1, rfd.dupCloexec(), absPath).error, pdf::DocumentError::None);
        auto metaResp = wc.signatureInfoSync(1);
        REQUIRE(metaResp.success && metaResp.signatures.size() == 1);
        wc.closeDocumentSync();
        wc.stop();

        metaResp.signatures[0].subFilter = "adbe.x509.rsa_sha1";

        ui::SignatureVerificationService svc;
#ifdef PDF_WORKER_TEST_HOOKS
        svc.setEvalTimeOverrideForTesting(kFixedEvalTimeUnix);
        svc.setCaBundleEnvOverrideForTesting(CaBundleEnv{combinedCaPath.toStdString()});
#endif
        ui::SignatureReport rep{};
        REQUIRE(waitForServiceReport(svc, [&]() {
            svc.verifyDocument(1, rfd.dupCloexec(), rfd.identity(), 1, metaResp.signatures);
        }, rep));
        REQUIRE_EQ(rep.signatures[0].integrity, IntegrityStatus::UnsupportedSubFilter);
        REQUIRE_EQ(rep.documentBadge, TopLevelBadge::CannotVerify);
    }
}

}  // namespace

int main(int argc, char* argv[]) {
    // Self-exec delay helper mode used by cancel & timeout tests (never touches Qt or network).
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--default-ca-path") == 0) {
            _exit(0);
        }
        if (std::strcmp(argv[i], "--delay-helper") == 0 && i + 2 < argc) {
            const char* pidPath = argv[i + 1];
            const int sleepMs = std::atoi(argv[i + 2]);
            std::ofstream pf(pidPath, std::ios::trunc);
            if (pf.is_open()) {
                pf << static_cast<long long>(::getpid()) << "\n";
                pf.flush();
            }
            struct timespec ts{};
            ts.tv_sec = sleepMs / 1000;
            ts.tv_nsec = static_cast<long>(sleepMs % 1000) * 1000000L;
            ::nanosleep(&ts, nullptr);
            _exit(0);
        }
    }

    if (argc < 4) {
        std::cerr << "Usage: test_signature_orchestrator <fixtures_signatures_dir> <sample_pdf> <encrypted_pdf>\n";
        return 2;
    }

    QApplication app(argc, argv);
    const QString selfExePath = QCoreApplication::applicationFilePath();
    const QString fixtureDir = QString::fromLocal8Bit(argv[1]);
    const QString samplePdf = QString::fromLocal8Bit(argv[2]);
    const QString encryptedPdf = QString::fromLocal8Bit(argv[3]);

    QTemporaryDir tempDir;
    REQUIRE(tempDir.isValid());
    const QString combinedCaPath = createCombinedCaBundle(fixtureDir, tempDir);

    testAllFixturesThroughViewer(fixtureDir, samplePdf, combinedCaPath);
    testIdentityBinding(fixtureDir, combinedCaPath, tempDir);
    testCancelStaleAndFdHygiene(selfExePath, fixtureDir, samplePdf, encryptedPdf, combinedCaPath, tempDir);
    testFailureModes(selfExePath, fixtureDir, combinedCaPath, tempDir);
    testLimitsAndSparse100MiB(fixtureDir, combinedCaPath, tempDir);
    testSaveAndCrashRecovery(fixtureDir, combinedCaPath, tempDir);
    testOrchestratorInvariants(fixtureDir, combinedCaPath, tempDir);

    std::cout << "ALL SIGNATURE ORCHESTRATOR TESTS PASSED!\n";
    return 0;
}

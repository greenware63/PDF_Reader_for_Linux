#include "SignatureVerificationService.h"

#include "sig/ByteRangeValidator.h"
#include "sig/ContentsExtractor.h"
#include "sig/CoverageAnalyzer.h"
#include "sig/DerBoundsScanner.h"
#include "sig/DigestSession.h"
#ifdef Q_OS_LINUX
#include "sig/VerifierRunner.h"
#endif

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QMutexLocker>
#include <QRunnable>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <numeric>
#include <unordered_map>

#ifdef Q_OS_LINUX
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#elif defined(_WIN32)
#include <io.h>
#endif

namespace ui {
namespace {

using namespace pdf::sig;

void closeRawFd(int& fd) noexcept {
    if (fd >= 0) {
#ifdef Q_OS_LINUX
        ::close(fd);
#elif defined(_WIN32)
        ::_close(fd);
#endif
        fd = -1;
    }
}

class ScopedFd {
public:
    ScopedFd() = default;
    explicit ScopedFd(int fd) noexcept : m_fd(fd) {}
    ~ScopedFd() { reset(); }

    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;

    ScopedFd(ScopedFd&& o) noexcept : m_fd(o.m_fd) { o.m_fd = -1; }
    ScopedFd& operator=(ScopedFd&& o) noexcept {
        if (this != &o) {
            reset();
            m_fd = o.m_fd;
            o.m_fd = -1;
        }
        return *this;
    }

    [[nodiscard]] int get() const noexcept { return m_fd; }
    [[nodiscard]] bool valid() const noexcept { return m_fd >= 0; }
    void reset(int next = -1) noexcept {
        closeRawFd(m_fd);
        m_fd = next;
    }

private:
    int m_fd{-1};
};

int badgeSeverityRank(TopLevelBadge b) noexcept {
    switch (b) {
        case TopLevelBadge::VerifiedOffline: return 0;
        case TopLevelBadge::ValidWithWarnings: return 1;
        case TopLevelBadge::CannotVerify: return 2;
        case TopLevelBadge::Invalid: return 3;
    }
    return 2;
}

TopLevelBadge worstTopLevelBadge(TopLevelBadge a, TopLevelBadge b) noexcept {
    return (badgeSeverityRank(a) >= badgeSeverityRank(b)) ? a : b;
}

const char* documentBadgeLabelFor(TopLevelBadge b) noexcept {
    switch (b) {
        case TopLevelBadge::VerifiedOffline: return "Signature intact (offline check)";
        case TopLevelBadge::ValidWithWarnings: return "Signature intact, with warnings";
        case TopLevelBadge::CannotVerify: return "Signature cannot be verified";
        case TopLevelBadge::Invalid: return "Signature invalid";
    }
    return "Signature cannot be verified";
}

bool isSupportedSubFilter(const std::string& sf) noexcept {
    return sf == "adbe.pkcs7.detached" || sf == "ETSI.CAdES.detached";
}

SignatureReport makeUnavailableReport(int64_t documentId,
                                      uint64_t generation,
                                      const FileIdentity& openIdentity,
                                      int totalSignatureCount,
                                      const std::vector<pdf::SignatureMetadata>& signatures,
                                      const std::string& detail) {
    SignatureReport report{};
    report.status = SignatureReportStatus::Unavailable;
    report.documentId = documentId;
    report.generation = generation;
    report.totalSignatureCount = totalSignatureCount;
    report.signatureCountExceedsCap =
        totalSignatureCount > static_cast<int>(kMaxSignaturesPerDocument);
    report.verifierUnavailable = true;
    report.openIdentity = openIdentity;
    report.documentBadge = TopLevelBadge::CannotVerify;
    report.documentBadgeLabel = documentBadgeLabelFor(TopLevelBadge::CannotVerify);
    report.summaryDetail = detail;

    const size_t n = std::min(signatures.size(), kMaxSignaturesPerDocument);
    report.signatures.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const auto& m = signatures[i];
        SignatureEntryResult e{};
        e.index = m.index;
        e.hasValidByteRange = m.hasValidByteRange;
        e.byteRange = m.byteRange;
        e.subFilter = m.subFilter;
        e.reason = m.reason;
        e.claimedTime = m.claimedTime;
        e.docMdpPermission = m.docMdpPermission;
        e.trust = SignerTrustStatus::NotEvaluated;
        e.trustReason = TrustFailureReason::NotEvaluated;
        e.diagnosticDetail = detail;
        e.badgeResult.badge = TopLevelBadge::CannotVerify;
        e.badgeResult.badgeLabel = documentBadgeLabelFor(TopLevelBadge::CannotVerify);
        e.badgeResult.integrityText = detail;
        e.badgeResult.trustText = "Certificate trust was not evaluated";
        e.badgeResult.revocationText = "Revocation status not checked (offline verification only)";
        e.badgeResult.offlineNotice = "Offline check only — revocation is not checked.";
        if (report.signatureCountExceedsCap) {
            e.badgeResult.truncationWarning =
                "Only the first 64 signatures were verified; additional signatures were not checked";
        }
        report.signatures.push_back(std::move(e));
    }
    return report;
}

#ifdef Q_OS_LINUX

// Positional reader over the retained document FD using pread(2).
class FdPositionalReader final : public IPositionalReader {
public:
    FdPositionalReader(int fd, std::function<void(size_t)> afterReadHook = {})
        : m_fd(fd), m_afterReadHook(std::move(afterReadHook)) {}

    size_t readAt(uint64_t offset, uint8_t* dst, size_t length) override {
        size_t total = 0;
        while (total < length) {
            const ssize_t n = ::pread(m_fd, dst + total, length - total,
                                      static_cast<off_t>(offset + total));
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (n == 0) break;
            total += static_cast<size_t>(n);
        }
        if (m_afterReadHook && total > 0) {
            m_afterReadHook(m_readCount++);
        }
        return total;
    }

private:
    int m_fd{-1};
    std::function<void(size_t)> m_afterReadHook;
    size_t m_readCount{0};
};

// fstat(2)-backed identity provider bound to the retained descriptor (never re-opens by path).
class FdStatProvider final : public IFileStatProvider {
public:
    explicit FdStatProvider(int fd) : m_fd(fd) {}

    bool statCurrent(FileIdentity& outIdentity) override {
        struct stat st{};
        if (m_fd < 0 || ::fstat(m_fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            return false;
        }
        outIdentity.dev = static_cast<uint64_t>(st.st_dev);
        outIdentity.ino = static_cast<uint64_t>(st.st_ino);
        outIdentity.size = (st.st_size >= 0) ? static_cast<uint64_t>(st.st_size) : 0ULL;
        outIdentity.mtimeSec = static_cast<int64_t>(st.st_mtim.tv_sec);
        outIdentity.mtimeNsec = static_cast<int64_t>(st.st_mtim.tv_nsec);
        return true;
    }

private:
    int m_fd{-1};
};

// Single-pass multi-algorithm hash adapter over QCryptographicHash (zero OpenSSL in UI process).
class QtHashProvider final : public IHashProvider {
public:
    QtHashProvider()
        : m_sha1(QCryptographicHash::Sha1),
          m_sha256(QCryptographicHash::Sha256),
          m_sha384(QCryptographicHash::Sha384),
          m_sha512(QCryptographicHash::Sha512) {}

    bool reset() override {
        m_sha1.reset();
        m_sha256.reset();
        m_sha384.reset();
        m_sha512.reset();
        return true;
    }

    bool update(const uint8_t* data, size_t length) override {
        if (length == 0) return true;
        if (data == nullptr) return false;
        const QByteArrayView view(reinterpret_cast<const char*>(data), static_cast<qsizetype>(length));
        m_sha1.addData(view);
        m_sha256.addData(view);
        m_sha384.addData(view);
        m_sha512.addData(view);
        return true;
    }

    bool finalize(DigestAlgorithm algo, std::vector<uint8_t>& outDigest) override {
        QByteArray res;
        switch (algo) {
            case DigestAlgorithm::Sha1: res = m_sha1.result(); break;
            case DigestAlgorithm::Sha256: res = m_sha256.result(); break;
            case DigestAlgorithm::Sha384: res = m_sha384.result(); break;
            case DigestAlgorithm::Sha512: res = m_sha512.result(); break;
        }
        if (res.isEmpty()) {
            outDigest.clear();
            return false;
        }
        outDigest.assign(reinterpret_cast<const uint8_t*>(res.constData()),
                         reinterpret_cast<const uint8_t*>(res.constData()) + res.size());
        return true;
    }

private:
    QCryptographicHash m_sha1;
    QCryptographicHash m_sha256;
    QCryptographicHash m_sha384;
    QCryptographicHash m_sha512;
};

QMutex& defaultCaPathCacheMutex() {
    static QMutex mutex;
    return mutex;
}

std::unordered_map<std::string, std::string>& defaultCaPathCache() {
    static std::unordered_map<std::string, std::string> cache;
    return cache;
}

std::string cachedHelperDefaultCaPath(const std::string& helperPath) {
    if (helperPath.empty()) return {};
    {
        QMutexLocker lock(&defaultCaPathCacheMutex());
        auto it = defaultCaPathCache().find(helperPath);
        if (it != defaultCaPathCache().end()) {
            return it->second;
        }
    }
    const std::string queried = queryVerifierDefaultCaPath(helperPath, 2000);
    {
        QMutexLocker lock(&defaultCaPathCacheMutex());
        defaultCaPathCache()[helperPath] = queried;
    }
    return queried;
}

bool isExecutableRegularFile(const QString& path) {
    if (path.isEmpty()) return false;
    const QFileInfo fi(path);
    return fi.exists() && fi.isFile() && fi.isExecutable();
}

std::string resolveVerifierHelperPath(const std::optional<QString>& overridePath) {
    if (overridePath.has_value()) {
        const QString p = *overridePath;
        return isExecutableRegularFile(p) ? p.toStdString() : std::string{};
    }
    const QString besideApp =
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("pdf_sig_verifier"));
    if (isExecutableRegularFile(besideApp)) {
        return besideApp.toStdString();
    }
    const QString flatpakPath = QStringLiteral("/app/bin/pdf_sig_verifier");
    if (isExecutableRegularFile(flatpakPath)) {
        return flatpakPath.toStdString();
    }
    return {};
}

bool isSystemFallbackCaPath(const std::string& path) {
    return path == "/etc/ssl/certs/ca-certificates.crt" ||
           path == "/etc/pki/tls/certs/ca-bundle.crt" ||
           path == "/etc/ssl/cert.pem" ||
           path == "/etc/pki/tls/cert.pem";
}

// Discovers and opens a CA bundle descriptor in one race-free step: each candidate is opened with
// O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK and validated via fstat(2) on the open descriptor
// (never stat-then-open). The first usable regular file (0 < size <= 4 MiB) is kept open in outCaFd.
CaBundleDiscoveryResult discoverAndOpenCaBundleFd(const CaBundleEnv& env,
                                                  const std::string& helperDefaultPath,
                                                  bool disableSystemFallbacks,
                                                  ScopedFd& outCaFd) {
    outCaFd.reset();
    auto openAndFstatProbe = [&](const std::string& path) -> CaBundleProbeResult {
        CaBundleProbeResult probe{};
        if (path.empty()) return probe;
        if (disableSystemFallbacks && isSystemFallbackCaPath(path) &&
            path != env.sslCertFile && path != helperDefaultPath) {
            return probe;
        }
        // O_NONBLOCK prevents blocking forever if a candidate path is a FIFO/named pipe.
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
        if (fd < 0) {
            return probe;
        }
        struct stat st{};
        if (::fstat(fd, &st) != 0) {
            ::close(fd);
            return probe;
        }
        probe.exists = true;
        probe.isRegularFile = S_ISREG(st.st_mode);
        probe.sizeBytes = (st.st_size >= 0) ? static_cast<uint64_t>(st.st_size) : 0ULL;
        if (probe.isRegularFile && probe.sizeBytes > 0 && probe.sizeBytes <= kMaxCaBundleBytes) {
            outCaFd.reset(fd);
        } else {
            ::close(fd);
        }
        return probe;
    };

    const CaBundleDiscoveryResult disc = discoverCaBundle(env, helperDefaultPath, openAndFstatProbe);
    if (!disc.found) {
        outCaFd.reset();
    }
    return disc;
}

void markReportDocumentChanged(SignatureReport& report,
                               const std::vector<pdf::SignatureMetadata>& metadataList) {
    report.status = SignatureReportStatus::DocumentChanged;
    report.documentChangedOnDisk = true;
    report.documentBadge = TopLevelBadge::CannotVerify;
    report.documentBadgeLabel = documentBadgeLabelFor(TopLevelBadge::CannotVerify);

    BadgeInput docBi{};
    docBi.integrity = IntegrityStatus::DocumentChangedOnDisk;
    docBi.trust = SignerTrustStatus::NotEvaluated;
    docBi.coverage = CoverageStatus::WholeDocument;
    docBi.totalSignatureCount = static_cast<size_t>(std::max(0, report.totalSignatureCount));
    const BadgeResult docBadgeRes = deriveSignatureBadge(docBi);
    report.documentBadge = docBadgeRes.badge;
    report.documentBadgeLabel = docBadgeRes.badgeLabel;
    report.summaryDetail = docBadgeRes.integrityText;

    report.signatures.clear();
    const size_t n = std::min(metadataList.size(), kMaxSignaturesPerDocument);
    report.signatures.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const auto& m = metadataList[i];
        SignatureEntryResult e{};
        e.index = m.index;
        e.hasValidByteRange = m.hasValidByteRange;
        e.byteRange = m.byteRange;
        e.subFilter = m.subFilter;
        e.reason = m.reason;
        e.claimedTime = m.claimedTime;
        e.docMdpPermission = m.docMdpPermission;
        e.integrity = IntegrityStatus::DocumentChangedOnDisk;
        e.trust = SignerTrustStatus::NotEvaluated;
        e.trustReason = TrustFailureReason::NotEvaluated;
        e.coverage = CoverageStatus::WholeDocument;
        e.badgeResult = docBadgeRes;
        e.diagnosticDetail = docBadgeRes.integrityText;
        report.signatures.push_back(std::move(e));
    }
}

#endif  // Q_OS_LINUX

}  // namespace

// ============================================================================
// RetainedDocumentFd
// ============================================================================

void RetainedDocumentFd::close() noexcept {
    closeRawFd(m_fd);
    m_identity = {};
}

int RetainedDocumentFd::dupCloexec() const noexcept {
#ifdef Q_OS_LINUX
    if (m_fd < 0) return -1;
    return ::fcntl(m_fd, F_DUPFD_CLOEXEC, 3);
#else
    return -1;
#endif
}

bool RetainedDocumentFd::openRegularFile(const QString& filePath,
                                         RetainedDocumentFd& outFd,
                                         pdf::DocumentError& outError,
                                         std::string* outAbsPath) {
    outFd.close();
    outError = pdf::DocumentError::None;
    if (filePath.isEmpty()) {
        outError = pdf::DocumentError::FileNotFound;
        return false;
    }

    const QFileInfo fi(filePath);
    const QString absQPath = fi.exists() ? fi.absoluteFilePath() : filePath;
    if (outAbsPath != nullptr) {
        *outAbsPath = absQPath.toStdString();
    }

#ifdef Q_OS_LINUX
    const QByteArray nativePath = QFile::encodeName(absQPath);
    const int fd = ::open(nativePath.constData(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        outError = pdf::DocumentError::FileNotFound;
        return false;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        outError = pdf::DocumentError::InvalidFormat;
        return false;
    }
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0 && (flags & O_NONBLOCK) != 0) {
        (void)::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    }

    pdf::sig::FileIdentity id{};
    id.dev = static_cast<uint64_t>(st.st_dev);
    id.ino = static_cast<uint64_t>(st.st_ino);
    id.size = (st.st_size >= 0) ? static_cast<uint64_t>(st.st_size) : 0ULL;
    id.mtimeSec = static_cast<int64_t>(st.st_mtim.tv_sec);
    id.mtimeNsec = static_cast<int64_t>(st.st_mtim.tv_nsec);
    outFd = RetainedDocumentFd(fd, id);
    return true;
#else
    return true;
#endif
}

// ============================================================================
// SignatureVerificationService
// ============================================================================

SignatureVerificationService::SignatureVerificationService(QObject* parent)
    : QObject(parent) {
    qRegisterMetaType<ui::SignatureReport>("ui::SignatureReport");
    m_pool.setMaxThreadCount(1);
}

SignatureVerificationService::~SignatureVerificationService() {
    cancelAndWait();
}

SignatureVerificationService::TestConfig SignatureVerificationService::snapshotTestConfig() const {
    QMutexLocker lock(&m_stateMutex);
    return m_testConfig;
}

void SignatureVerificationService::cancel() {
    m_generation.fetch_add(1, std::memory_order_acq_rel);
    QMutexLocker lock(&m_stateMutex);
    if (m_activeCancel) {
        m_activeCancel->store(true, std::memory_order_release);
    }
}

void SignatureVerificationService::cancelAndWait() {
    cancel();
    m_pool.waitForDone();
}

void SignatureVerificationService::waitForIdle() {
    m_pool.waitForDone();
}

#ifdef PDF_WORKER_TEST_HOOKS
void SignatureVerificationService::setHelperPathOverrideForTesting(std::optional<QString> path) {
    QMutexLocker lock(&m_stateMutex);
    m_testConfig.helperPathOverride = std::move(path);
}

void SignatureVerificationService::setHelperExtraArgsForTesting(QStringList args) {
    QMutexLocker lock(&m_stateMutex);
    m_testConfig.helperExtraArgs = std::move(args);
}

void SignatureVerificationService::setHelperTimeoutMsForTesting(int timeoutMs) {
    QMutexLocker lock(&m_stateMutex);
    m_testConfig.helperTimeoutMs = (timeoutMs > 0) ? timeoutMs : 5000;
}

void SignatureVerificationService::setEvalTimeOverrideForTesting(std::optional<int64_t> evalTimeUnix) {
    QMutexLocker lock(&m_stateMutex);
    m_testConfig.evalTimeOverride = evalTimeUnix;
}

void SignatureVerificationService::setCaBundleEnvOverrideForTesting(std::optional<pdf::sig::CaBundleEnv> env) {
    QMutexLocker lock(&m_stateMutex);
    m_testConfig.caEnvOverride = std::move(env);
}

void SignatureVerificationService::setHelperDefaultCaPathOverrideForTesting(std::optional<std::string> path) {
    QMutexLocker lock(&m_stateMutex);
    m_testConfig.helperDefaultCaOverride = std::move(path);
}

void SignatureVerificationService::setDisableFallbackCaPathsForTesting(bool disable) {
    QMutexLocker lock(&m_stateMutex);
    m_testConfig.disableFallbackCaPaths = disable;
}

void SignatureVerificationService::setAfterChunkReadHookForTesting(std::function<void(size_t)> hook) {
    QMutexLocker lock(&m_stateMutex);
    m_testConfig.afterChunkReadHook = std::move(hook);
}

void SignatureVerificationService::resetTestOverridesForTesting() {
    QMutexLocker lock(&m_stateMutex);
    m_testConfig = TestConfig{};
}

void SignatureVerificationService::clearDefaultCaPathCacheForTesting() {
#ifdef Q_OS_LINUX
    QMutexLocker lock(&defaultCaPathCacheMutex());
    defaultCaPathCache().clear();
#endif
}
#endif

uint64_t SignatureVerificationService::verifyDocument(int64_t documentId,
                                                      int retainedFdDup,
                                                      const pdf::sig::FileIdentity& openIdentity,
                                                      int totalSignatureCount,
                                                      std::vector<pdf::SignatureMetadata> signatures) {
    const uint64_t gen = m_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    {
        QMutexLocker lock(&m_stateMutex);
        if (m_activeCancel) {
            m_activeCancel->store(true, std::memory_order_release);
        }
        m_activeCancel = cancelFlag;
    }

#ifndef Q_OS_LINUX
    closeRawFd(retainedFdDup);
    const SignatureReport report = makeUnavailableReport(
        documentId, gen, openIdentity, totalSignatureCount, signatures,
        "Signature verification is unavailable on this platform — this does not mean the signature is invalid");
    QMetaObject::invokeMethod(
        this,
        [this, gen, report]() {
            if (gen != m_generation.load(std::memory_order_acquire)) {
                return;
            }
            Q_EMIT verificationFinished(report);
        },
        Qt::QueuedConnection);
    return gen;
#else
    const TestConfig cfg = snapshotTestConfig();

    class VerifyTask final : public QRunnable {
    public:
        VerifyTask(SignatureVerificationService* service,
                   int64_t docId,
                   uint64_t gen,
                   int fd,
                   FileIdentity openId,
                   int totalCount,
                   std::vector<pdf::SignatureMetadata> metas,
                   std::shared_ptr<std::atomic<bool>> cancel,
                   TestConfig config)
            : m_service(service),
              m_docId(docId),
              m_gen(gen),
              m_fd(fd),
              m_openId(openId),
              m_totalCount(totalCount),
              m_metas(std::move(metas)),
              m_cancel(std::move(cancel)),
              m_cfg(std::move(config)) {
            setAutoDelete(true);
        }

        void run() override {
            struct BusyGuard {
                std::atomic<int>& counter;
                ~BusyGuard() { counter.fetch_sub(1, std::memory_order_acq_rel); }
            } guard{m_service->m_inFlightCount};

            if (m_cancel->load(std::memory_order_acquire) ||
                m_gen != m_service->m_generation.load(std::memory_order_acquire)) {
                return;
            }

            const auto startClock = std::chrono::steady_clock::now();
            auto elapsedMsNow = [&]() -> double {
                return std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now() - startClock)
                    .count();
            };

            SignatureReport report{};
            report.documentId = m_docId;
            report.generation = m_gen;
            report.totalSignatureCount = m_totalCount;
            report.signatureCountExceedsCap =
                m_totalCount > static_cast<int>(kMaxSignaturesPerDocument);
            report.openIdentity = m_openId;

            auto emitProgress = [&](int completed, int total) {
                if (m_cancel->load(std::memory_order_acquire) ||
                    m_gen != m_service->m_generation.load(std::memory_order_acquire)) {
                    return;
                }
                QMetaObject::invokeMethod(
                    m_service,
                    [svc = m_service, docId = m_docId, gen = m_gen, completed, total]() {
                        if (gen != svc->m_generation.load(std::memory_order_acquire)) {
                            return;
                        }
                        Q_EMIT svc->verificationProgress(docId, gen, completed, total);
                    },
                    Qt::QueuedConnection);
            };

            auto deliverReport = [&](SignatureReport outReport) {
                // Close job-owned document FD before posting the finished report to the UI thread
                // so no temporary descriptor lingers when signatureReportChanged() fires.
                m_fd.reset();
                outReport.totalElapsedMs = elapsedMsNow();
                if (m_cancel->load(std::memory_order_acquire) ||
                    m_gen != m_service->m_generation.load(std::memory_order_acquire)) {
                    return;
                }
                QMetaObject::invokeMethod(
                    m_service,
                    [svc = m_service, gen = m_gen, rep = std::move(outReport)]() {
                        if (gen != svc->m_generation.load(std::memory_order_acquire)) {
                            return;
                        }
                        Q_EMIT svc->verificationFinished(rep);
                    },
                    Qt::QueuedConnection);
            };

            if (!m_fd.valid()) {
                deliverReport(makeUnavailableReport(
                    m_docId, m_gen, m_openId, m_totalCount, m_metas,
                    "Retained document descriptor is unavailable — this does not mean the signature is invalid"));
                return;
            }

            FdStatProvider statProvider(m_fd.get());

            const std::string helperPath = resolveVerifierHelperPath(m_cfg.helperPathOverride);
            if (helperPath.empty()) {
                deliverReport(makeUnavailableReport(
                    m_docId, m_gen, m_openId, m_totalCount, m_metas,
                    "Signature verifier helper is unavailable — this does not mean the signature is invalid"));
                return;
            }

            CaBundleEnv caEnv{};
            if (m_cfg.caEnvOverride.has_value()) {
                caEnv = *m_cfg.caEnvOverride;
            } else {
                const QString envVal = qEnvironmentVariable("SSL_CERT_FILE");
                if (!envVal.isEmpty()) {
                    caEnv.sslCertFile = envVal.toStdString();
                }
            }

            const std::string helperDefaultCa =
                m_cfg.helperDefaultCaOverride.has_value()
                    ? *m_cfg.helperDefaultCaOverride
                    : cachedHelperDefaultCaPath(helperPath);

            ScopedFd caFd;
            const CaBundleDiscoveryResult caDisc =
                discoverAndOpenCaBundleFd(caEnv, helperDefaultCa, m_cfg.disableFallbackCaPaths, caFd);
            if (caDisc.found && caFd.valid()) {
                report.caBundleSource = caDisc.source;
                report.caBundlePath = caDisc.path;
                report.noTrustStoreFound = false;
            } else {
                report.caBundleSource = CaBundleSource::None;
                report.caBundlePath.clear();
                report.noTrustStoreFound = true;
            }

            const size_t entryCount = std::min(m_metas.size(), kMaxSignaturesPerDocument);
            emitProgress(0, static_cast<int>(entryCount));

            FdPositionalReader rawReader(m_fd.get());
            FdPositionalReader digestReader(m_fd.get(), m_cfg.afterChunkReadHook);
            QtHashProvider hashProvider;
            DigestSession digestSession(m_openId);

            struct WorkEntry {
                SignatureEntryResult entry;
                bool byteRangeValidForCoverage{false};
                uint64_t signedEnd{0};
            };
            std::vector<WorkEntry> work;
            work.reserve(entryCount);

            bool docChanged = false;
            for (size_t i = 0; i < entryCount; ++i) {
                if (m_cancel->load(std::memory_order_acquire) ||
                    m_gen != m_service->m_generation.load(std::memory_order_acquire)) {
                    return;
                }

                const auto sigStart = std::chrono::steady_clock::now();
                const auto& meta = m_metas[i];

                WorkEntry w{};
                w.entry.index = meta.index;
                w.entry.hasValidByteRange = meta.hasValidByteRange;
                w.entry.byteRange = meta.byteRange;
                w.entry.subFilter = meta.subFilter;
                w.entry.reason = meta.reason;
                w.entry.claimedTime = meta.claimedTime;
                w.entry.docMdpPermission = meta.docMdpPermission;

                auto finishSigTiming = [&]() {
                    w.entry.elapsedMs = std::chrono::duration<double, std::milli>(
                                            std::chrono::steady_clock::now() - sigStart)
                                            .count();
                };

                // 1. Validate ByteRange independently against openIdentity.size (never trust worker blindly).
                const ByteRange br{meta.byteRange[0], meta.byteRange[1],
                                   meta.byteRange[2], meta.byteRange[3]};
                const ByteRangeValidationResult brRes = validateByteRange(br, m_openId.size);
                w.entry.byteRangeStatus = meta.hasValidByteRange ? brRes.status : ByteRangeStatus::WrongElementCount;
                if (!meta.hasValidByteRange || !brRes.ok()) {
                    w.entry.integrity = IntegrityStatus::WrappingMismatch;
                    w.entry.trust = SignerTrustStatus::NotEvaluated;
                    w.entry.trustReason = TrustFailureReason::NotEvaluated;
                    w.entry.diagnosticDetail = "Invalid or out-of-bounds ByteRange";
                    w.byteRangeValidForCoverage = false;
                    w.signedEnd = 0;
                    finishSigTiming();
                    work.push_back(std::move(w));
                    emitProgress(static_cast<int>(i + 1), static_cast<int>(entryCount));
                    continue;
                }

                w.signedEnd = brRes.signedEnd;

                // 2. Check /SubFilter strictly from worker metadata (never scan PDF bytes for fields).
                if (!isSupportedSubFilter(meta.subFilter)) {
                    w.entry.integrity = IntegrityStatus::UnsupportedSubFilter;
                    w.entry.trust = SignerTrustStatus::NotEvaluated;
                    w.entry.trustReason = TrustFailureReason::NotEvaluated;
                    w.entry.diagnosticDetail = meta.subFilter.empty()
                                                   ? "Missing /SubFilter in signature metadata"
                                                   : ("Unsupported /SubFilter: " + meta.subFilter);
                    w.byteRangeValidForCoverage = true;
                    finishSigTiming();
                    work.push_back(std::move(w));
                    emitProgress(static_cast<int>(i + 1), static_cast<int>(entryCount));
                    continue;
                }

                // 3. Extract /Contents DER blob from the exact ByteRange gap on the retained FD.
                const ContentsExtractResult ext = extractContentsFromGap(rawReader, br, m_openId.size);
                w.entry.extractStatus = ext.status;
                if (!ext.ok()) {
                    FileIdentity checkId{};
                    if (!statProvider.statCurrent(checkId) || !fileIdentitiesEqual(checkId, m_openId)) {
                        docChanged = true;
                        break;
                    }
                    w.entry.integrity = mapExtractFailureToIntegrity(ext.status);
                    w.entry.trust = SignerTrustStatus::NotEvaluated;
                    w.entry.trustReason = TrustFailureReason::NotEvaluated;
                    w.entry.diagnosticDetail = "Contents extraction rejected";
                    w.byteRangeValidForCoverage =
                        (ext.status == ContentsExtractStatus::IndefiniteLengthUnsupported);
                    finishSigTiming();
                    work.push_back(std::move(w));
                    emitProgress(static_cast<int>(i + 1), static_cast<int>(entryCount));
                    continue;
                }

                w.byteRangeValidForCoverage = true;

                // 4. Pre-parse DER bounds scan before hashing or invoking OpenSSL helper.
                const DerBoundsResult bounds = scanDerBounds(ext.derBytes.data(), ext.derBytes.size());
                w.entry.derBoundsStatus = bounds.status;
                if (!bounds.ok()) {
                    w.entry.integrity = mapDerBoundsToIntegrity(bounds.status);
                    w.entry.verifierError = isUnsupportedDerEncoding(bounds.status)
                                                ? VerifierErrorCode::UnsupportedEncoding
                                                : VerifierErrorCode::DerBoundsRejected;
                    w.entry.trust = SignerTrustStatus::NotEvaluated;
                    w.entry.trustReason = TrustFailureReason::NotEvaluated;
                    w.entry.diagnosticDetail = "DER bounds scan rejected payload";
                    finishSigTiming();
                    work.push_back(std::move(w));
                    emitProgress(static_cast<int>(i + 1), static_cast<int>(entryCount));
                    continue;
                }

                // 5. Stream signed ByteRange slices in 64 KiB chunks via QCryptographicHash, checking
                //    open-time FileIdentity before and after hashing and polling cancelFlag per chunk.
                const MultiDigestResult dig =
                    digestSession.computeSignedRangeDigests(digestReader, statProvider, hashProvider, br, *m_cancel);
                if (dig.status == DigestStatus::Cancelled) {
                    return;
                }
                if (dig.status == DigestStatus::DocumentChangedBeforeHash ||
                    dig.status == DigestStatus::DocumentChangedAfterHash ||
                    dig.status == DigestStatus::StatFailed) {
                    docChanged = true;
                    break;
                }
                if (!dig.ok()) {
                    w.entry.integrity = IntegrityStatus::MalformedCms;
                    w.entry.trust = SignerTrustStatus::NotEvaluated;
                    w.entry.trustReason = TrustFailureReason::NotEvaluated;
                    w.entry.diagnosticDetail = "Failed to hash signed byte ranges";
                    finishSigTiming();
                    work.push_back(std::move(w));
                    emitProgress(static_cast<int>(i + 1), static_cast<int>(entryCount));
                    continue;
                }

                // 6. Invoke sandboxed pdf_sig_verifier helper with digests + CMS + open CA bundle FD.
                VerifierRequest req{};
                req.hasEvalTime = true;
                req.evalTimeUnix = m_cfg.evalTimeOverride.has_value()
                                       ? *m_cfg.evalTimeOverride
                                       : static_cast<int64_t>(std::time(nullptr));
                req.expectCaFd = caFd.valid();
                req.sha1 = dig.sha1;
                req.sha256 = dig.sha256;
                req.sha384 = dig.sha384;
                req.sha512 = dig.sha512;
                req.cmsBytes = ext.derBytes;

                VerifierRunOptions runOpts{};
                runOpts.helperPath = helperPath;
                runOpts.timeoutMs = m_cfg.helperTimeoutMs;
                runOpts.cancelFlag = m_cancel.get();
                for (const QString& arg : m_cfg.helperExtraArgs) {
                    runOpts.extraArgs.push_back(arg.toStdString());
                }

                const VerifierRunResult run = runSigVerifierOnce(runOpts, req, caFd.get());
                if (run.status == RunnerStatus::Cancelled ||
                    m_cancel->load(std::memory_order_acquire) ||
                    m_gen != m_service->m_generation.load(std::memory_order_acquire)) {
                    return;
                }

                if (run.status == RunnerStatus::Ok) {
                    const auto& r = run.response;
                    w.entry.verifierError = r.errorCode;
                    w.entry.derBoundsStatus = r.derBoundsStatus;
                    w.entry.integrity = r.integrity;
                    w.entry.trust = r.trust;
                    w.entry.trustReason = r.trustReason;
                    w.entry.revocation = r.revocation;
                    w.entry.evalTimeBasis = r.evalTimeBasis;
                    w.entry.signingTimeKind = r.signingTimeKind;
                    w.entry.timestampStatus = r.timestampStatus;
                    w.entry.timestampUnix = r.timestampUnix;
                    w.entry.evaluatedAtUnix = r.evaluatedAtUnix;
                    w.entry.warningFlags = r.warningFlags;
                    w.entry.signerKeyBits = r.signerKeyBits;
                    w.entry.timestampTimeIso = r.timestampTimeIso;
                    w.entry.claimedSigningTimeIso = r.claimedSigningTimeIso;
                    w.entry.signerSubject = r.signerSubject;
                    w.entry.signerIssuer = r.signerIssuer;
                    w.entry.signerSerialHex = r.signerSerialHex;
                    w.entry.signerNotBeforeIso = r.signerNotBeforeIso;
                    w.entry.signerNotAfterIso = r.signerNotAfterIso;
                    w.entry.signerFingerprintSha256Hex = r.signerFingerprintSha256Hex;
                    w.entry.signerKeyAlgorithm = r.signerKeyAlgorithm;
                    w.entry.digestAlgorithm = r.digestAlgorithm;
                    w.entry.signatureAlgorithm = r.signatureAlgorithm;
                    w.entry.diagnosticDetail = r.diagnosticDetail;
                } else if (run.status == RunnerStatus::TimedOut) {
                    w.entry.timedOut = true;
                    w.entry.verifierError = VerifierErrorCode::InternalError;
                    w.entry.integrity = IntegrityStatus::UnsupportedAlgorithm;
                    w.entry.trust = SignerTrustStatus::NotEvaluated;
                    w.entry.trustReason = TrustFailureReason::NotEvaluated;
                    w.entry.diagnosticDetail = "Signature verifier timed out";
                } else {
                    w.entry.verifierError = VerifierErrorCode::InternalError;
                    w.entry.integrity = IntegrityStatus::UnsupportedAlgorithm;
                    w.entry.trust = SignerTrustStatus::NotEvaluated;
                    w.entry.trustReason = TrustFailureReason::NotEvaluated;
                    w.entry.diagnosticDetail =
                        run.errorMessage.empty() ? "Signature verifier execution failed" : run.errorMessage;
                }

                finishSigTiming();
                work.push_back(std::move(w));
                emitProgress(static_cast<int>(i + 1), static_cast<int>(entryCount));
            }

            // No further helper invocations; release the CA bundle descriptor immediately.
            caFd.reset();

            if (m_cancel->load(std::memory_order_acquire) ||
                m_gen != m_service->m_generation.load(std::memory_order_acquire)) {
                return;
            }

            if (docChanged) {
                markReportDocumentChanged(report, m_metas);
                deliverReport(std::move(report));
                return;
            }

            // 7. Sort signatures by signed range end ascending before trailing-tail check and
            //    CoverageAnalyzer so multi-signature revision order is independent of PDF /Fields order.
            std::vector<size_t> order(work.size());
            std::iota(order.begin(), order.end(), 0U);
            std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                if (work[a].byteRangeValidForCoverage != work[b].byteRangeValidForCoverage) {
                    return work[a].byteRangeValidForCoverage > work[b].byteRangeValidForCoverage;
                }
                if (work[a].signedEnd != work[b].signedEnd) {
                    return work[a].signedEnd < work[b].signedEnd;
                }
                return work[a].entry.index < work[b].entry.index;
            });

            std::vector<SignatureCoverageInput> covInputs;
            covInputs.reserve(order.size());
            uint64_t lastSortedIntactEnd = 0;
            for (size_t idx : order) {
                const auto& w = work[idx];
                SignatureCoverageInput ci{};
                ci.byteRangeValid = w.byteRangeValidForCoverage;
                ci.signedEnd = w.signedEnd;
                ci.integrity = w.entry.integrity;
                ci.trust = w.entry.trust;
                ci.signerDisplayName = w.entry.signerSubject;
                if (ci.byteRangeValid &&
                    (ci.integrity == IntegrityStatus::Intact ||
                     ci.integrity == IntegrityStatus::WeakSha1 ||
                     ci.integrity == IntegrityStatus::WeakKey)) {
                    lastSortedIntactEnd = ci.signedEnd;
                }
                covInputs.push_back(std::move(ci));
            }

            TrailingTailInfo tailInfo{};
            if (lastSortedIntactEnd > 0 && lastSortedIntactEnd < m_openId.size) {
                const uint64_t gap = m_openId.size - lastSortedIntactEnd;
                if (gap <= kMaxBenignWhitespaceTailBytes) {
                    uint8_t tailBuf[kMaxBenignWhitespaceTailBytes]{};
                    if (rawReader.readAt(lastSortedIntactEnd, tailBuf, static_cast<size_t>(gap)) == gap) {
                        FileIdentity tailCheckId{};
                        if (!statProvider.statCurrent(tailCheckId) || !fileIdentitiesEqual(tailCheckId, m_openId)) {
                            markReportDocumentChanged(report, m_metas);
                            deliverReport(std::move(report));
                            return;
                        }
                        tailInfo.length = gap;
                        tailInfo.whitespaceOnly = isPdfWhitespaceTail(tailBuf, static_cast<size_t>(gap));
                    }
                }
            }

            const DocumentCoverageSummary covSummary = analyzeDocumentCoverage(
                covInputs,
                m_openId.size,
                static_cast<size_t>(std::max(0, m_totalCount)),
                tailInfo);

            report.status = SignatureReportStatus::Completed;
            report.signatureCountExceedsCap = covSummary.signatureCountExceedsCap;
            report.signatures.reserve(order.size());

            TopLevelBadge docBadge = TopLevelBadge::VerifiedOffline;
            for (size_t k = 0; k < order.size(); ++k) {
                auto& w = work[order[k]];
                const auto& perCov = covSummary.perSignature[k];
                w.entry.coverage = perCov.status;
                w.entry.uncoveredTrailingBytes = perCov.uncoveredTrailingBytes;
                w.entry.laterSignerName = perCov.laterSignerName;

                BadgeInput bi{};
                bi.integrity = w.entry.integrity;
                bi.trust = w.entry.trust;
                bi.revocation = w.entry.revocation;
                bi.signingTimeKind = w.entry.signingTimeKind;
                bi.evalTimeBasis = w.entry.evalTimeBasis;
                if (w.entry.signingTimeKind == SigningTimeKind::VerifiedTimestamp ||
                    w.entry.signingTimeKind == SigningTimeKind::UntrustedTimestamp) {
                    bi.signingTimeText = w.entry.timestampTimeIso;
                } else if (!w.entry.claimedSigningTimeIso.empty()) {
                    bi.signingTimeText = w.entry.claimedSigningTimeIso;
                } else {
                    bi.signingTimeText = w.entry.claimedTime;
                }
                bi.coverage = w.entry.coverage;
                bi.uncoveredTrailingBytes = w.entry.uncoveredTrailingBytes;
                bi.laterSignerName = w.entry.laterSignerName;
                bi.totalSignatureCount = static_cast<size_t>(std::max(0, m_totalCount));

                w.entry.badgeResult = deriveSignatureBadge(bi);
                if (w.entry.timedOut) {
                    w.entry.badgeResult.badge = TopLevelBadge::CannotVerify;
                    w.entry.badgeResult.badgeLabel = documentBadgeLabelFor(TopLevelBadge::CannotVerify);
                    w.entry.badgeResult.integrityText =
                        "Signature verification timed out — this does not mean the signature is invalid";
                } else if (w.entry.verifierError == VerifierErrorCode::InternalError &&
                           w.entry.trust == SignerTrustStatus::NotEvaluated &&
                           !w.entry.diagnosticDetail.empty()) {
                    w.entry.badgeResult.badge = TopLevelBadge::CannotVerify;
                    w.entry.badgeResult.badgeLabel = documentBadgeLabelFor(TopLevelBadge::CannotVerify);
                    w.entry.badgeResult.integrityText =
                        "Signature verifier could not complete verification — this does not mean the signature is invalid";
                }

                docBadge = worstTopLevelBadge(docBadge, w.entry.badgeResult.badge);
                report.signatures.push_back(std::move(w.entry));
            }

            if (report.signatureCountExceedsCap) {
                docBadge = worstTopLevelBadge(docBadge, TopLevelBadge::ValidWithWarnings);
            }
            if (report.signatures.empty()) {
                docBadge = TopLevelBadge::CannotVerify;
            }
            report.documentBadge = docBadge;
            report.documentBadgeLabel = documentBadgeLabelFor(docBadge);
            if (report.noTrustStoreFound) {
                report.summaryDetail = "No system trust store found; signer trust could not be verified";
            }

            deliverReport(std::move(report));
        }

    private:
        SignatureVerificationService* m_service;
        int64_t m_docId;
        uint64_t m_gen;
        ScopedFd m_fd;
        FileIdentity m_openId;
        int m_totalCount;
        std::vector<pdf::SignatureMetadata> m_metas;
        std::shared_ptr<std::atomic<bool>> m_cancel;
        TestConfig m_cfg;
    };

    m_inFlightCount.fetch_add(1, std::memory_order_acq_rel);
    m_pool.start(new VerifyTask(this, documentId, gen, retainedFdDup, openIdentity,
                                totalSignatureCount, std::move(signatures),
                                std::move(cancelFlag), cfg));
    return gen;
#endif
}

}  // namespace ui

#pragma once

#include "engine/IDocument.h"
#include "engine/SignatureMetadata.h"
#include "sig/BadgeDerivation.h"
#include "sig/CaBundleDiscovery.h"
#include "sig/SignatureTypes.h"
#include "sig/VerifierProtocol.h"

#include <QMetaType>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QThreadPool>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ui {

/// Move-only RAII wrapper for the open-time read-only document file descriptor and its fstat identity.
/// On non-Linux platforms (Windows development builds), remains empty (fd == -1).
class RetainedDocumentFd {
public:
    RetainedDocumentFd() = default;
    RetainedDocumentFd(int fd, pdf::sig::FileIdentity identity) noexcept
        : m_fd(fd), m_identity(identity) {}
    ~RetainedDocumentFd() { close(); }

    RetainedDocumentFd(const RetainedDocumentFd&) = delete;
    RetainedDocumentFd& operator=(const RetainedDocumentFd&) = delete;

    RetainedDocumentFd(RetainedDocumentFd&& other) noexcept
        : m_fd(other.m_fd), m_identity(other.m_identity) {
        other.m_fd = -1;
        other.m_identity = {};
    }

    RetainedDocumentFd& operator=(RetainedDocumentFd&& other) noexcept {
        if (this != &other) {
            close();
            m_fd = other.m_fd;
            m_identity = other.m_identity;
            other.m_fd = -1;
            other.m_identity = {};
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept { return m_fd >= 0; }
    [[nodiscard]] int fd() const noexcept { return m_fd; }
    [[nodiscard]] const pdf::sig::FileIdentity& identity() const noexcept { return m_identity; }

    void close() noexcept;

    /// Duplicates the retained descriptor with FD_CLOEXEC set (returns -1 if invalid or non-Linux).
    [[nodiscard]] int dupCloexec() const noexcept;

    /// Opens @p filePath read-only (O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK), verifies regular file
    /// via fstat(), and records its open-time FileIdentity. On non-Linux platforms, returns true with fd = -1.
    static bool openRegularFile(const QString& filePath,
                                RetainedDocumentFd& outFd,
                                pdf::DocumentError& outError,
                                std::string* outAbsPath = nullptr);

private:
    int m_fd{-1};
    pdf::sig::FileIdentity m_identity{};
};

enum class SignatureReportStatus {
    Idle,
    InProgress,
    NoSignatures,
    Completed,
    Unavailable,
    DocumentChanged,
    MetadataFailed,
};

struct SignatureEntryResult {
    // Raw length-capped metadata from the worker metadata call (never read from PDF text).
    int index{0};
    bool hasValidByteRange{false};
    std::array<int64_t, 4> byteRange{0, 0, 0, 0};
    std::string subFilter;
    std::string reason;
    std::string claimedTime;
    uint32_t docMdpPermission{0};

    // Verification & structure results.
    pdf::sig::ByteRangeStatus byteRangeStatus{pdf::sig::ByteRangeStatus::Valid};
    pdf::sig::ContentsExtractStatus extractStatus{pdf::sig::ContentsExtractStatus::Ok};
    pdf::sig::DerBoundsStatus derBoundsStatus{pdf::sig::DerBoundsStatus::Valid};
    pdf::sig::VerifierErrorCode verifierError{pdf::sig::VerifierErrorCode::Ok};
    bool timedOut{false};

    pdf::sig::IntegrityStatus integrity{pdf::sig::IntegrityStatus::MalformedCms};
    pdf::sig::SignerTrustStatus trust{pdf::sig::SignerTrustStatus::NotEvaluated};
    pdf::sig::TrustFailureReason trustReason{pdf::sig::TrustFailureReason::NotEvaluated};
    pdf::sig::RevocationStatus revocation{pdf::sig::RevocationStatus::NotCheckedOffline};
    pdf::sig::SigningTimeKind signingTimeKind{pdf::sig::SigningTimeKind::None};
    pdf::sig::EvalTimeBasis evalTimeBasis{pdf::sig::EvalTimeBasis::CurrentSystemTime};
    pdf::sig::TimestampStatus timestampStatus{pdf::sig::TimestampStatus::None};

    pdf::sig::CoverageStatus coverage{pdf::sig::CoverageStatus::UnverifiedByteRange};
    uint64_t uncoveredTrailingBytes{0};
    std::string laterSignerName;

    int64_t timestampUnix{0};
    int64_t evaluatedAtUnix{0};
    uint32_t warningFlags{0};
    uint32_t signerKeyBits{0};

    // Raw length-capped strings from pdf_sig_verifier (sanitizing for display is T62).
    std::string timestampTimeIso;
    std::string claimedSigningTimeIso;
    std::string signerSubject;
    std::string signerIssuer;
    std::string signerSerialHex;
    std::string signerNotBeforeIso;
    std::string signerNotAfterIso;
    std::string signerFingerprintSha256Hex;
    std::string signerKeyAlgorithm;
    std::string digestAlgorithm;
    std::string signatureAlgorithm;
    std::string diagnosticDetail;

    pdf::sig::BadgeResult badgeResult{};
    double elapsedMs{0.0};
};

struct SignatureReport {
    SignatureReportStatus status{SignatureReportStatus::Idle};
    int64_t documentId{0};
    uint64_t generation{0};
    int totalSignatureCount{0};
    bool signatureCountExceedsCap{false};
    bool documentChangedOnDisk{false};
    bool verifierUnavailable{false};
    bool noTrustStoreFound{false};
    pdf::sig::CaBundleSource caBundleSource{pdf::sig::CaBundleSource::None};
    std::string caBundlePath;
    pdf::sig::FileIdentity openIdentity{};
    pdf::sig::TopLevelBadge documentBadge{pdf::sig::TopLevelBadge::CannotVerify};
    std::string documentBadgeLabel;
    std::string summaryDetail;
    std::vector<SignatureEntryResult> signatures;
    double totalElapsedMs{0.0};
};

/// Off-thread, single-flight, cancellable signature verification orchestrator (T61).
/// Runs on a dedicated QThreadPool (maxThreadCount == 1) with a monotonic generation counter so stale
/// reports are dropped and a per-job cancel flag polled per 64 KiB hash chunk and per helper poll slice.
/// Uses QCryptographicHash in the UI process (zero OpenSSL in UI) and invokes pdf_sig_verifier via
/// pdf_sig_runner with an open+fstat'd CA bundle descriptor.
class SignatureVerificationService : public QObject {
    Q_OBJECT

public:
    explicit SignatureVerificationService(QObject* parent = nullptr);
    ~SignatureVerificationService() override;

    SignatureVerificationService(const SignatureVerificationService&) = delete;
    SignatureVerificationService& operator=(const SignatureVerificationService&) = delete;

    /// Schedules verification for @p documentId using a caller-duplicated descriptor @p retainedFdDup
    /// (ownership passes to this service, which closes it on all paths) and @p openIdentity.
    /// Cancels any previous in-flight verification and returns the new monotonic generation.
    uint64_t verifyDocument(int64_t documentId,
                            int retainedFdDup,
                            const pdf::sig::FileIdentity& openIdentity,
                            int totalSignatureCount,
                            std::vector<pdf::SignatureMetadata> signatures);

    /// Cancels any active verification job and invalidates its generation so no stale report is delivered.
    void cancel();

    /// Cancels any active verification job and blocks until the thread pool is idle (safe teardown).
    void cancelAndWait();

    /// Blocks until any queued/running verification job completes (for deterministic tests).
    void waitForIdle();

    [[nodiscard]] bool isBusy() const noexcept {
        return m_inFlightCount.load(std::memory_order_acquire) > 0;
    }

    [[nodiscard]] uint64_t currentGeneration() const noexcept {
        return m_generation.load(std::memory_order_acquire);
    }

#ifdef PDF_WORKER_TEST_HOOKS
    void setHelperPathOverrideForTesting(std::optional<QString> path);
    void setHelperExtraArgsForTesting(QStringList args);
    void setHelperTimeoutMsForTesting(int timeoutMs);
    void setEvalTimeOverrideForTesting(std::optional<int64_t> evalTimeUnix);
    void setCaBundleEnvOverrideForTesting(std::optional<pdf::sig::CaBundleEnv> env);
    void setHelperDefaultCaPathOverrideForTesting(std::optional<std::string> path);
    void setDisableFallbackCaPathsForTesting(bool disable);
    void setAfterChunkReadHookForTesting(std::function<void(size_t)> hook);
    void resetTestOverridesForTesting();
    static void clearDefaultCaPathCacheForTesting();
#endif

Q_SIGNALS:
    void verificationProgress(int64_t documentId, uint64_t generation,
                              int completedSignatures, int totalSignatures);
    void verificationFinished(const ui::SignatureReport& report);

private:
    struct TestConfig {
        std::optional<QString> helperPathOverride;
        QStringList helperExtraArgs;
        int helperTimeoutMs{5000};
        std::optional<int64_t> evalTimeOverride;
        std::optional<pdf::sig::CaBundleEnv> caEnvOverride;
        std::optional<std::string> helperDefaultCaOverride;
        bool disableFallbackCaPaths{false};
        std::function<void(size_t)> afterChunkReadHook;
    };

    TestConfig snapshotTestConfig() const;

    QThreadPool m_pool;
    std::atomic<uint64_t> m_generation{0};
    std::atomic<int> m_inFlightCount{0};
    mutable QMutex m_stateMutex;
    std::shared_ptr<std::atomic<bool>> m_activeCancel;
    TestConfig m_testConfig;
};

}  // namespace ui

Q_DECLARE_METATYPE(ui::SignatureReport)

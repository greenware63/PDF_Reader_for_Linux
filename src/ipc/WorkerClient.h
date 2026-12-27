#pragma once

#include "ipc/IpcMessages.h"

#include <QObject>
#include <QLocalSocket>
#include <QProcess>
#include <QTimer>
#include <chrono>
#include <memory>
#include <vector>

namespace pdf::ipc {

/// Owns a list of raw file descriptors and closes each valid entry at most once.
struct OwnedFdList {
    std::vector<int> fds;

    explicit OwnedFdList(std::vector<int> descriptors = {})
        : fds(std::move(descriptors)) {}

    OwnedFdList(const OwnedFdList&) = delete;
    OwnedFdList& operator=(const OwnedFdList&) = delete;
    OwnedFdList(OwnedFdList&& other) noexcept : fds(std::move(other.fds)) {
        other.fds.clear();
    }
    OwnedFdList& operator=(OwnedFdList&& other) noexcept {
        if (this != &other) {
            closeAll();
            fds = std::move(other.fds);
            other.fds.clear();
        }
        return *this;
    }

    ~OwnedFdList() { closeAll(); }

    /// Closes every non-negative descriptor once and resets its slot to -1.
    void closeAll() noexcept;
};

class WorkerClient final : public QObject {
    Q_OBJECT

public:
    explicit WorkerClient(QObject* parent = nullptr);
    ~WorkerClient() override;

    OpenResult openDocumentSync(int64_t documentId, const std::string& filePath,
                                const std::string& password = {});
    void openDocumentAsync(int64_t documentId, const std::string& filePath,
                           const std::string& password = {});
    /// Opens a document using an already-open read-only descriptor @p docFd (Linux) and @p displayPath.
    /// Takes ownership of @p docFd and closes it after sending to the worker or on any early failure.
    OpenResult openDocumentFromFdSync(int64_t documentId, int docFd,
                                      const std::string& displayPath,
                                      const std::string& password = {});
    /// Asynchronous descriptor-based open. Takes ownership of @p docFd and closes it after sending or on error.
    void openDocumentFromFdAsync(int64_t documentId, int docFd,
                                 const std::string& displayPath,
                                 const std::string& password = {});
    void closeDocumentSync();
    void requestDocumentOutline(int64_t documentId);
    void setGeneration(uint64_t generation);
    void enqueueRequest(TileRenderRequest request);
    void enqueueRequests(std::vector<TileRenderRequest> requests);
    void requestPageText(int64_t documentId, int pageIndex);
    void requestListAnnotations(int64_t documentId, int pageIndex);
    void requestListFormFields(int64_t documentId, int pageIndex);
    void requestHitTestAnnotation(int64_t documentId, int pageIndex, double xPoints, double yPoints);
    ListAnnotationsResponse listAnnotationsSync(int64_t documentId, int pageIndex, int timeoutMs = 10000);
    ListFormFieldsResponse listFormFieldsSync(int64_t documentId, int pageIndex, int timeoutMs = 10000);
    void requestSetFormFieldText(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex,
                                 const QString& text, const std::vector<pdf::AnnotationPathElement>& vectorOutlines = {});
    SetFormFieldTextResponse setFormFieldTextSync(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex,
                                                  const QString& text, const std::vector<pdf::AnnotationPathElement>& vectorOutlines = {},
                                                  int timeoutMs = 10000);

    void requestToggleFormField(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex, bool checked);
    ToggleFormFieldResponse toggleFormFieldSync(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex,
                                                bool checked, int timeoutMs = 10000);

    void requestSetFormFieldChoice(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex,
                                   const std::vector<int>& selectedIndices);
    SetFormFieldChoiceResponse setFormFieldChoiceSync(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex,
                                                      const std::vector<int>& selectedIndices, int timeoutMs = 10000);
    SetPageGeometryResponse setPageGeometrySync(int64_t documentId, int pageIndex,
                                                SetPageGeometryAction action,
                                                int rotationDegrees,
                                                const PageRect& cropBox,
                                                int timeoutMs = 10000);
    void requestSignatureInfo(int64_t documentId);
    SignatureInfoResponse signatureInfoSync(int64_t documentId, int timeoutMs = 10000);
    HitTestAnnotationResponse hitTestAnnotationSync(int64_t documentId, int pageIndex, double xPoints, double yPoints, int timeoutMs = 5000);
    std::shared_ptr<const PageText> getPageTextSync(int64_t documentId, int pageIndex);
    void startSearch(int64_t documentId, int64_t searchId, const QString& query,
                     bool matchCase, int totalPages, int startPage = 0);
    void cancelSearch();
    void cancelAll();
    void waitForIdle();
    void stop();
    size_t pendingCount();
    size_t cachedPageCount();
    void setRenderDelayForTesting(std::chrono::milliseconds delay);
    void setOpenDelayForTesting(std::chrono::milliseconds delay);
    void killWorkerForTesting();
    void setWatchdogEnabled(bool enabled);
    bool isWatchdogEnabled() const noexcept { return m_watchdogEnabled; }
    bool isWatchdogActive() const noexcept { return m_watchdogTimer.isActive(); }
    void setWatchdogParams(int intervalMs, int maxMissedPings, int engineStallMs = 60000);
    qint64 workerPid() const noexcept { return m_process.processId(); }
#ifdef PDF_WORKER_TEST_HOOKS
    void hangEngineForTesting();
    void setOrganizeDelaysForTesting(int preReadDelayMs, int chunkDelayMs = -1);
#endif
    void requestThumbnail(int64_t documentId, int pageIndex, int targetWidth = 140, int rotation = 0, uint64_t requestTag = 0);
    void requestPrintPage(int64_t documentId, int pageIndex, double scale = 1.0, double dpr = 2.0, int rotation = 0);
    void requestExtractPages(int64_t documentId, int firstPage, int lastPage, bool flatten = false);
    QByteArray extractPagesSync(int64_t documentId, int firstPage, int lastPage, bool flatten = false, int timeoutMs = 60000);
    pdf::PixelBuffer renderPageForPrintSync(int64_t documentId, int pageIndex, double scale = 1.0, double dpr = 2.0, int rotation = 0, int timeoutMs = 10000);
    void requestRedactDocument(int64_t documentId,
                               const std::vector<PageRedactionItem>& redactions,
                               double dpi = 150.0,
                               int edgeGrowPx = 1);
    /// Blocks (nested event loop) until the redaction finishes. @p timeoutMs is a SILENCE limit, not a
    /// total budget: it restarts every time the worker's engine heartbeat advances, so a long document
    /// that keeps making progress completes, while a stalled worker still fails after @p timeoutMs (and
    /// the watchdog, when enabled, terminates it).
    RedactDocumentResponse redactDocumentSync(int64_t documentId,
                                             const std::vector<PageRedactionItem>& redactions,
                                             double dpi = 150.0,
                                             int edgeGrowPx = 1,
                                             int timeoutMs = 60000);

    void requestAddAnnotation(int64_t documentId, int pageIndex, const pdf::AnnotationItem& annotation);
    void requestRemoveAnnotation(int64_t documentId, int pageIndex, const QString& annotationName);
    RemoveAnnotationResponse removeAnnotationSync(int64_t documentId, int pageIndex, const QString& annotationName,
                                                  int timeoutMs = 10000);
    AddAnnotationResponse addAnnotationSync(int64_t documentId, int pageIndex,
                                            const pdf::AnnotationItem& annotation,
                                            int timeoutMs = 10000);

    /**
     * @brief Requests an asynchronous document save into @p writeFd.
     * Takes ownership of @p writeFd and closes it after sending or on any early failure.
     */
    void requestSaveDocument(int64_t documentId, int writeFd, bool incremental, const QString& tempFilePath = "");
    /// Synchronous wrapper around requestSaveDocument(). Takes ownership of @p writeFd and closes it.
    SaveDocumentResponse saveDocumentSync(int64_t documentId, int writeFd, bool incremental,
                                          const QString& tempFilePath = "", int timeoutMs = 60000);

    /**
     * @brief Requests asynchronous page organization into @p writeFd.
     * Takes ownership of @p writeFd and closes it after sending or on any early failure.
     */
    void requestOrganizePages(int64_t documentId, int writeFd,
                              const std::vector<pdf::PageSpec>& pages,
                              const pdf::OrganizeOptions& options = {});
    /**
     * @brief Requests asynchronous cross-document page organization into @p writeFd using @p secondaryFds.
     * Takes ownership of @p writeFd and every descriptor in @p secondaryFds, closing all of them
     * after sending or on any early/validation failure.
     */
    void requestOrganizePages(int64_t documentId,
                              const std::vector<pdf::PageSpec>& pages,
                              const pdf::OrganizeOptions& options,
                              int writeFd,
                              const std::vector<int>& secondaryFds);
    /// Synchronous wrapper around requestOrganizePages(). Takes ownership of @p writeFd and closes it.
    OrganizePagesResponse organizePagesSync(int64_t documentId, int writeFd,
                                            const std::vector<pdf::PageSpec>& pages,
                                            const pdf::OrganizeOptions& options = {},
                                            int timeoutMs = 60000);
    /**
     * @brief Synchronous cross-document organize/merge wrapper. Takes ownership of @p writeFd and all
     * descriptors in @p secondaryFds, closing all of them after sending or on any early failure.
     */
    OrganizePagesResponse organizePagesSync(int64_t documentId,
                                            const std::vector<pdf::PageSpec>& pages,
                                            const pdf::OrganizeOptions& options,
                                            int writeFd,
                                            const std::vector<int>& secondaryFds,
                                            int timeoutMs = 60000);

Q_SIGNALS:
    void tileReady(int64_t documentId, uint64_t generation, const pdf::TileKey& key,
                   const pdf::PixelBuffer& buffer);
    void tileFailed(int64_t documentId, uint64_t generation, const pdf::TileKey& key);
    void documentOpened(int64_t documentId, pdf::OpenResult result);
    void documentOutlineReady(int64_t documentId, const std::vector<pdf::OutlineItem>& outline);
    void pageTextReady(int64_t documentId, int pageIndex, std::shared_ptr<pdf::PageText> text);
    void annotationsReady(int64_t documentId, int pageIndex, const std::vector<pdf::AnnotationItem>& annotations, bool truncated);
    void annotationsFailed(int64_t documentId, int pageIndex);
    void formFieldsReady(int64_t documentId, int pageIndex, const std::vector<pdf::FormFieldItem>& fields, bool truncated);
    void formFieldsFailed(int64_t documentId, int pageIndex);
    void formFieldTextSet(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex);
    void formFieldTextFailed(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex, const QString& errorMessage);
    void formFieldToggled(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex, bool checked);
    void formFieldToggleFailed(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex, const QString& errorMessage);
    void formFieldChoiceSet(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex, const std::vector<int>& selectedIndices);
    void formFieldChoiceFailed(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex, const QString& errorMessage);
    void pageGeometrySet(int64_t documentId, int pageIndex, const pdf::PageGeometry& geometry);
    void pageGeometrySetFailed(int64_t documentId, int pageIndex, const QString& errorMessage);
    void annotationHitTestReady(int64_t documentId, int pageIndex, bool hit, const pdf::AnnotationItem& annotation);
    void annotationHitTestFailed(int64_t documentId, int pageIndex);
    void searchMatchesFound(int64_t documentId, int64_t searchId, int pageIndex,
                            const std::vector<pdf::SearchMatch>& matches);
    void searchProgress(int64_t documentId, int64_t searchId, int pagesSearched, int totalPages);
    void searchCompleted(int64_t documentId, int64_t searchId, int totalMatches, bool truncated);
    void workerFailed(const QString& message);
    void workerControlReceived(quint64 requestId, const pdf::ipc::WorkerControlResponse& response);
    void thumbnailReady(int64_t documentId, int pageIndex, const pdf::PixelBuffer& buffer, uint64_t requestTag);
    void thumbnailFailed(int64_t documentId, int pageIndex, uint64_t requestTag);
    void printPageReady(int64_t documentId, int pageIndex, const pdf::PixelBuffer& buffer);
    void printPageFailed(int64_t documentId, int pageIndex);
    void extractPagesReady(int64_t documentId, int firstPage, int lastPage, const QByteArray& pdfBytes);
    void extractPagesFailed(int64_t documentId, int firstPage, int lastPage);
    void redactDocumentReady(int64_t documentId, const pdf::ipc::RedactDocumentResponse& response);
    void redactDocumentFailed(int64_t documentId, const QString& errorMessage);
    void annotationAdded(int64_t documentId, int pageIndex, const QString& annotationName);
    void annotationAddFailed(int64_t documentId, int pageIndex, const QString& errorMessage);
    void annotationRemoved(int64_t documentId, int pageIndex, int removedCount);
    void annotationRemoveFailed(int64_t documentId, int pageIndex, const QString& errorMessage);
    void documentSaved(int64_t documentId, uint64_t bytesWritten);
    void documentSaveFailed(int64_t documentId, const QString& errorMessage);
    void pagesOrganized(const pdf::ipc::OrganizePagesResponse& response);
    void organizePagesFailed(int64_t documentId, const QString& errorMessage);
    void signatureInfoReady(const pdf::ipc::SignatureInfoResponse& response);
    /// The worker's engine heartbeat advanced while busy (observed through the watchdog ping).
    void engineProgressed();

private Q_SLOTS:
    void onSocketConnected();
    void onSocketReadyRead();
    void onSocketError(QLocalSocket::LocalSocketError error);
    void onProcessError(QProcess::ProcessError error);
    void onProcessFinished(int exitCode, QProcess::ExitStatus status);
    void onWatchdogTimeout();

private:
    void startWorker();
    bool ensureConnected();
    void tryConnect();
    void sendMessage(MessageType type, const QByteArray& payload);
    bool sendPacket(MessageType type, const QByteArray& payload);
    bool sendOpenDocumentPacket(const OpenDocumentRequest& request, int docFd);
    bool sendPacketWithFd(MessageType type, const QByteArray& payload, int fd);
    bool sendPacketWithFds(MessageType type, const QByteArray& payload, const std::vector<int>& fds);
    bool sendSaveDocumentPacket(const SaveDocumentRequest& request, int saveFd);
    bool sendOrganizePagesPacket(const OrganizePagesRequest& request, int writeFd,
                                 const std::vector<int>& secondaryFds);
    void flushOutgoing();
    void failWorker(const QString& message);
    WorkerControlResponse requestControl(const WorkerControlRequest& request);
    void dispatchMessage(MessageType type, const QByteArray& payload);

    QProcess m_process;
    QLocalSocket m_socket;
    QTimer m_connectTimer;
    QTimer m_watchdogTimer;
    int m_watchdogIntervalMs{2000};
    int m_maxMissedPings{3};
    int m_engineStallMs{60000};
    int m_missedPings{0};
    int64_t m_lastWorkerProgressEpochMs{0};
    uint32_t m_lastWorkerOp{0};
    std::chrono::steady_clock::time_point m_lastProgressAdvanceTime{};
    bool m_watchdogEnabled{true};
    QString m_serverName;
    QByteArray m_incomingBuffer;
    std::vector<QByteArray> m_outgoingPackets;
    size_t m_outgoingBytes{0};
    bool m_stopping{false};
    bool m_failureReported{false};
    quint64 m_nextControlRequestId{1};
};

} // namespace pdf::ipc

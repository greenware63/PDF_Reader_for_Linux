#pragma once

#include <QObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QByteArray>
#include "ipc/SharedTile.h"
#include <memory>
#include <unordered_map>
#include <vector>
#include "ipc/IpcProtocol.h"
#include "ipc/IpcMessages.h"
#include "engine/RenderWorker.h"

#ifdef Q_OS_LINUX
class QSocketNotifier;
#endif

namespace pdf::worker {

class WorkerServer : public QObject {
    Q_OBJECT

public:
    explicit WorkerServer(const QString& serverName, QObject* parent = nullptr);
    ~WorkerServer() override;

    bool start();
#ifdef PDF_WORKER_TEST_HOOKS
    void setHangEngineForTesting(bool hang) { m_engineWorker.setHangEngineForTesting(hang); }
#endif

Q_SIGNALS:
    void clientDisconnected();

private Q_SLOTS:
    void onNewConnection();
    void onReadyRead();
    void onSocketDisconnected();
    void onIdle();

    // RenderWorker forwarders
    void onDocumentOpened(int64_t documentId, pdf::OpenResult result);
    void onTileReady(int64_t documentId, uint64_t generation, const pdf::TileKey& key, const pdf::PixelBuffer& buffer);
    void onTileFailed(int64_t documentId, uint64_t generation, const pdf::TileKey& key);
    void onDocumentOutlineReady(int64_t documentId, const std::vector<pdf::OutlineItem>& outline);
    void onPageTextReady(int64_t documentId, int pageIndex, std::shared_ptr<pdf::PageText> text);
    void onSearchMatchesFound(int64_t documentId, int64_t searchId, int pageIndex, const std::vector<pdf::SearchMatch>& matches);
    void onSearchProgress(int64_t documentId, int64_t searchId, int pagesSearched, int totalPages);
    void onSearchCompleted(int64_t documentId, int64_t searchId, int totalMatches, bool truncated);
    void onThumbnailReady(int64_t documentId, int pageIndex, const pdf::PixelBuffer& buffer, uint64_t requestTag);
    void onThumbnailFailed(int64_t documentId, int pageIndex, uint64_t requestTag);
    void onPrintPageReady(int64_t documentId, int pageIndex, const pdf::PixelBuffer& buffer);
    void onPrintPageFailed(int64_t documentId, int pageIndex);
    void onExtractPagesReady(int64_t documentId, int firstPage, int lastPage, const QByteArray& pdfBytes);
    void onExtractPagesFailed(int64_t documentId, int firstPage, int lastPage);
    void onRedactDocumentReady(int64_t documentId, const pdf::ipc::RedactDocumentResponse& response);
    void onRedactDocumentFailed(int64_t documentId, const QString& errorMessage);
    void onAnnotationsReady(int64_t documentId, int pageIndex, const std::vector<pdf::AnnotationItem>& annotations, bool truncated);
    void onAnnotationsFailed(int64_t documentId, int pageIndex);
    void onFormFieldsReady(int64_t documentId, int pageIndex, const std::vector<pdf::FormFieldItem>& fields, bool truncated);
    void onFormFieldsFailed(int64_t documentId, int pageIndex);
    void onFormFieldTextSet(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex);
    void onFormFieldTextFailed(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex, const QString& errorMessage);
    void onFormFieldToggled(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex, bool checked);
    void onFormFieldToggleFailed(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex, const QString& errorMessage);
    void onFormFieldChoiceSet(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex, const std::vector<int>& selectedIndices);
    void onFormFieldChoiceFailed(int64_t documentId, int pageIndex, const QString& fieldName, int controlIndex, const QString& errorMessage);
    void onAnnotationHitTestReady(int64_t documentId, int pageIndex, bool hit, const pdf::AnnotationItem& annotation);
    void onAnnotationHitTestFailed(int64_t documentId, int pageIndex);
    void onAnnotationAdded(int64_t documentId, int pageIndex, const QString& annotationName);
    void onAnnotationRemoved(int64_t documentId, int pageIndex, int removedCount);
    void onAnnotationRemoveFailed(int64_t documentId, int pageIndex, const QString& errorMessage);
    void onAnnotationAddFailed(int64_t documentId, int pageIndex, const QString& errorMessage);
    void onDocumentSaved(int64_t documentId, uint64_t bytesWritten);
    void onDocumentSaveFailed(int64_t documentId, const QString& errorMessage);
    void onPagesOrganized(int64_t documentId, const pdf::OrganizeResult& result, const QString& errorMessage);
    void onSignatureInfoReady(const pdf::ipc::SignatureInfoResponse& response);

private:
    void dispatchMessage(ipc::MessageType type, const QByteArray& payload, std::vector<int> fds);
    bool headerIsValid(const ipc::PacketHeader& header) const;
    void closePacketFds();
    void sendPacket(ipc::MessageType type, const QByteArray& payload);

    QString m_serverName;
    QLocalServer* m_server{nullptr};
    QLocalSocket* m_clientSocket{nullptr};
#ifdef Q_OS_LINUX
    int m_listenFd{-1};
    int m_clientFd{-1};
    std::vector<int> m_packetFds; // descriptors received with the packet currently being assembled
    QSocketNotifier* m_listenNotifier{nullptr};
    QSocketNotifier* m_clientNotifier{nullptr};
#endif
    QByteArray m_incomingBuffer;
    std::unordered_map<QString, std::unique_ptr<ipc::SharedTileSegment>> m_sharedTiles;
    std::vector<ipc::WorkerControlRequest> m_pendingControlRequests;

    pdf::RenderWorker m_engineWorker;
};

} // namespace pdf::worker

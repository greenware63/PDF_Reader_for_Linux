#pragma once

#include "ipc/IpcProtocol.h"
#include "engine/IDocument.h"
#include "engine/PixelBuffer.h"
#include "engine/PageText.h"
#include "engine/SearchTypes.h"
#include "engine/OutlineTypes.h"
#include "engine/AnnotationTypes.h"
#include "engine/FormFieldTypes.h"
#include "engine/SignatureMetadata.h"
#include "engine/RenderWorker.h"
#include "cache/TileCache.h"

#include <QByteArray>
#include <QDataStream>
#include <QIODevice>
#include <QString>
#include <vector>
#include <cstring>
#include <utility>

namespace pdf {

// Engine serialization declarations in namespace pdf for proper ADL
QDataStream& operator<<(QDataStream& out, const DocumentError& err);
QDataStream& operator>>(QDataStream& in, DocumentError& err);

QDataStream& operator<<(QDataStream& out, const OpenResult& res);
QDataStream& operator>>(QDataStream& in, OpenResult& res);

QDataStream& operator<<(QDataStream& out, const TileKey& key);
QDataStream& operator>>(QDataStream& in, TileKey& key);

QDataStream& operator<<(QDataStream& out, const PixelRect& rect);
QDataStream& operator>>(QDataStream& in, PixelRect& rect);

QDataStream& operator<<(QDataStream& out, const TileRenderRequest& req);
QDataStream& operator>>(QDataStream& in, TileRenderRequest& req);

QDataStream& operator<<(QDataStream& out, const OutlineItem& item);
QDataStream& operator>>(QDataStream& in, OutlineItem& item);

QDataStream& operator<<(QDataStream& out, const PageCharBox& box);
QDataStream& operator>>(QDataStream& in, PageCharBox& box);

QDataStream& operator<<(QDataStream& out, const PageText& text);
QDataStream& operator>>(QDataStream& in, PageText& text);

QDataStream& operator<<(QDataStream& out, const SearchMatch& match);
QDataStream& operator>>(QDataStream& in, SearchMatch& match);

QDataStream& operator<<(QDataStream& out, const SignatureMetadata& meta);
QDataStream& operator>>(QDataStream& in, SignatureMetadata& meta);

} // namespace pdf

namespace pdf::ipc {

// --- Message Structures ---

struct OpenDocumentRequest {
    int64_t documentId{0};
    QString filePath;
    QString password;
};

struct OpenDocumentResponse {
    int64_t documentId{0};
    pdf::OpenResult result;
};

struct CloseDocumentRequest {
    int64_t documentId{0};
};

struct GetOutlineRequest {
    int64_t documentId{0};
};

struct GetOutlineResponse {
    int64_t documentId{0};
    std::vector<pdf::OutlineItem> outline;
};

struct RenderTileRequest {
    pdf::TileRenderRequest request;
};

struct TileRenderedResponse {
    int64_t documentId{0};
    uint64_t generation{0};
    pdf::TileKey key;
    int width{0};
    int height{0};
    int stride{0};
    uint32_t format{0}; // PixelFormat
    bool isShm{false};
    QString shmKey;
    QByteArray pixelData;
};

struct TileFailedResponse {
    int64_t documentId{0};
    uint64_t generation{0};
    pdf::TileKey key;
};

struct CancelRenderRequest {
    int64_t documentId{0};
};

struct SetGenerationRequest {
    uint64_t generation{0};
};

struct PageTextRequest {
    int64_t documentId{0};
    int pageIndex{0};
};

struct PageTextResponse {
    int64_t documentId{0};
    int pageIndex{0};
    bool success{false};
    pdf::PageText pageText;
};

struct StartSearchRequest {
    int64_t documentId{0};
    int64_t searchId{0};
    QString query;
    bool matchCase{false};
    int totalPages{0};
    int startPage{0};
};

struct CancelSearchRequest {
    int64_t searchId{0};
};

struct SearchMatchesFoundResponse {
    int64_t documentId{0};
    int64_t searchId{0};
    int pageIndex{0};
    std::vector<pdf::SearchMatch> matches;
};

struct SearchProgressResponse {
    int64_t documentId{0};
    int64_t searchId{0};
    int pagesSearched{0};
    int totalPages{0};
};

struct SearchCompletedResponse {
    int64_t documentId{0};
    int64_t searchId{0};
    int totalMatches{0};
    bool truncated{false};
};

struct PingRequest {
    uint64_t seq{0};
};

struct PongResponse {
    uint64_t seq{0};
    int64_t lastProgressEpochMs{0};
    uint32_t currentOp{0};
};

struct WorkerErrorResponse {
    int64_t documentId{0};
    QString errorMessage;
};

struct SharedMemoryAck {
    QString shmKey;
};

struct WorkerControlRequest {
    quint64 requestId{0};
    int renderDelayMs{-1};
    int openDelayMs{-1};
    bool waitForIdle{false};
    bool queryStatus{false};
#ifdef PDF_WORKER_TEST_HOOKS
    bool hangEngine{false};
    int organizePreReadDelayMs{-1};
    int organizeChunkDelayMs{-1};
#endif
};

struct WorkerControlResponse {
    quint64 requestId{0};
    quint64 pendingCount{0};
    quint64 cachedPageCount{0};
};

struct ThumbnailRequest {
    int64_t documentId{0};
    int pageIndex{0};
    int targetWidth{140};
    int rotation{0};
    uint64_t requestTag{0};
};

struct ThumbnailResponse {
    int64_t documentId{0};
    int pageIndex{0};
    int width{0};
    int height{0};
    int stride{0};
    QByteArray pixelData;
    uint64_t requestTag{0};
};

struct ThumbnailFailedResponse {
    int64_t documentId{0};
    int pageIndex{0};
    uint64_t requestTag{0};
};

struct RenderPageRequest {
    int64_t documentId{0};
    int pageIndex{0};
    double scale{1.0};
    double dpr{2.0};
    int rotation{0};
};

struct RenderPageResponse {
    int64_t documentId{0};
    int pageIndex{0};
    int width{0};
    int height{0};
    int stride{0};
    QByteArray pixelData;
};

struct RenderPageFailedResponse {
    int64_t documentId{0};
    int pageIndex{0};
};

struct ExtractPagesRequest {
    int64_t documentId{0};
    int firstPage{0};
    int lastPage{0};
    bool flatten{false};
};

struct ExtractPagesResponse {
    int64_t documentId{0};
    int firstPage{0};
    int lastPage{0};
    QByteArray pdfBytes;
};

struct ExtractPagesFailedResponse {
    int64_t documentId{0};
    int firstPage{0};
    int lastPage{0};
};

struct RedactRect {
    double left{0.0};
    double top{0.0};
    double right{0.0};
    double bottom{0.0};

    double width() const noexcept { return right - left; }
    double height() const noexcept { return bottom - top; }
};

struct PageRedactionItem {
    int pageIndex{0};
    std::vector<RedactRect> rects;
};

struct RedactDocumentRequest {
    int64_t documentId{0};
    std::vector<PageRedactionItem> redactions;
    double dpi{150.0};
    int edgeGrowPx{1};
};

struct RedactDocumentResponse {
    int64_t documentId{0};
    bool success{false};
    QString errorMessage;
    QByteArray pdfBytes;
    int pageCount{0};
    int sourceSignatureCount{0};
    int sourceAttachmentCount{0};
    bool sourceWasEncrypted{false};
    std::vector<QString> warnings;
    std::vector<QString> verification;
};

struct RedactDocumentFailedResponse {
    int64_t documentId{0};
    QString errorMessage;
};

// Annotations (M1 Read-Only)
struct ListAnnotationsRequest {
    int64_t documentId{0};
    int pageIndex{0};
};

struct ListAnnotationsResponse {
    int64_t documentId{0};
    int pageIndex{0};
    bool success{false};
    bool truncated{false};   // list is incomplete (caps or response budget reached)
    std::vector<pdf::AnnotationItem> annotations;
};

struct HitTestAnnotationRequest {
    int64_t documentId{0};
    int pageIndex{0};
    double xPoints{0.0};
    double yPoints{0.0};
};

struct HitTestAnnotationResponse {
    int64_t documentId{0};
    int pageIndex{0};
    bool hit{false};
    pdf::AnnotationItem annotation;
};

struct AddAnnotationRequest {
    int64_t documentId{0};
    int pageIndex{0};
    pdf::AnnotationItem annotation;
};

struct AddAnnotationResponse {
    int64_t documentId{0};
    int pageIndex{0};
    bool success{false};
    QString annotationName; // /NM identifier
    QString errorMessage;
};

struct RemoveAnnotationRequest {
    int64_t documentId{0};
    int pageIndex{0};
    QString annotationName;   // /NM identifier assigned by the UI when the annotation was added (1..256 chars)
};

struct RemoveAnnotationResponse {
    int64_t documentId{0};
    int pageIndex{0};
    bool success{false};
    int removedCount{0};      // number of annotations with that /NM that were removed
    QString errorMessage;
};

struct SaveDocumentRequest {
    int64_t documentId{0};
    QString tempFilePath;   // Destination temp file path (for Windows / non-SCM_RIGHTS fallback)
    bool incremental{true};
};

struct SaveDocumentResponse {
    int64_t documentId{0};
    bool success{false};
    uint64_t bytesWritten{0};
    QString errorMessage;
};

struct OrganizePagesRequest {
    int64_t documentId{0};
    std::vector<pdf::PageSpec> pages;
    bool allowInvalidateSignatures{false};
    bool allowDecrypt{false};
    uint32_t secondaryCount{0};
};

struct OrganizePagesResponse {
    int64_t documentId{0};
    bool success{false};
    pdf::OrganizeStatus status{pdf::OrganizeStatus::InternalError};
    uint64_t bytesWritten{0};
    int danglingOutlineCount{0};
    int danglingLinkCount{0};
    bool catalogEntriesDropped{false};
    QString errorMessage;
    bool secondaryCatalogDropped{false};
    pdf::OrganizeOutputPath outputPath{pdf::OrganizeOutputPath::None};
};

// AcroForms (Phase 2 M5 Slice 1 Read-Only)
struct ListFormFieldsRequest {
    int64_t documentId{0};
    int pageIndex{0};
};

struct ListFormFieldsResponse {
    int64_t documentId{0};
    int pageIndex{0};
    bool success{false};
    bool truncated{false};   // list is incomplete (caps or response budget reached)
    std::vector<pdf::FormFieldItem> fields;
};

// AcroForms Mutations (Phase 2 M5 Slice 2)
struct SetFormFieldTextRequest {
    int64_t documentId{0};
    int pageIndex{0};
    QString fieldName;
    int controlIndex{0};
    QString text;
    // Optional vector outlines (wire limit 250,000; deferred to Slice 4, stored with zero appearance writing in Slice 2)
    std::vector<pdf::AnnotationPathElement> vectorOutlines;
};

struct SetFormFieldTextResponse {
    int64_t documentId{0};
    int pageIndex{0};
    QString fieldName;
    int controlIndex{0};
    bool success{false};
    QString errorMessage;
};

struct ToggleFormFieldRequest {
    int64_t documentId{0};
    int pageIndex{0};
    QString fieldName;
    int controlIndex{0};
    bool checked{false};
};

struct ToggleFormFieldResponse {
    int64_t documentId{0};
    int pageIndex{0};
    QString fieldName;
    int controlIndex{0};
    bool success{false};
    QString errorMessage;
};

struct SetFormFieldChoiceRequest {
    int64_t documentId{0};
    int pageIndex{0};
    QString fieldName;
    int controlIndex{0};
    std::vector<int> selectedIndices;
};

struct SetFormFieldChoiceResponse {
    int64_t documentId{0};
    int pageIndex{0};
    QString fieldName;
    int controlIndex{0};
    bool success{false};
    QString errorMessage;
};

enum class SetPageGeometryAction : uint32_t {
    Rotate = 0,
    Crop = 1,
    ResetCrop = 2,
    Resolve = 3
};

struct SetPageGeometryRequest {
    int64_t documentId{0};
    int pageIndex{0};
    SetPageGeometryAction action{SetPageGeometryAction::Rotate};
    int rotationDegrees{0};
    pdf::PageRect cropBox;
};

struct SetPageGeometryResponse {
    int64_t documentId{0};
    int pageIndex{0};
    bool success{false};
    QString errorMessage;
    pdf::PageGeometry geometry;
};

// Digital Signatures (T60)
struct SignatureInfoRequest {
    int64_t documentId{0};
};

struct SignatureInfoResponse {
    int64_t documentId{0};
    bool success{false};
    int totalCount{0};
    std::vector<pdf::SignatureMetadata> signatures;
    QString errorMessage;
};


// Message stream operators
QDataStream& operator<<(QDataStream& out, const ExtractPagesRequest& req);
QDataStream& operator>>(QDataStream& in, ExtractPagesRequest& req);
QDataStream& operator<<(QDataStream& out, const ExtractPagesResponse& res);
QDataStream& operator>>(QDataStream& in, ExtractPagesResponse& res);
QDataStream& operator<<(QDataStream& out, const ExtractPagesFailedResponse& res);
QDataStream& operator>>(QDataStream& in, ExtractPagesFailedResponse& res);

QDataStream& operator<<(QDataStream& out, const RedactRect& r);
QDataStream& operator>>(QDataStream& in, RedactRect& r);
QDataStream& operator<<(QDataStream& out, const PageRedactionItem& item);
QDataStream& operator>>(QDataStream& in, PageRedactionItem& item);
QDataStream& operator<<(QDataStream& out, const RedactDocumentRequest& req);
QDataStream& operator>>(QDataStream& in, RedactDocumentRequest& req);
QDataStream& operator<<(QDataStream& out, const RedactDocumentResponse& res);
QDataStream& operator>>(QDataStream& in, RedactDocumentResponse& res);
QDataStream& operator<<(QDataStream& out, const RedactDocumentFailedResponse& res);
QDataStream& operator>>(QDataStream& in, RedactDocumentFailedResponse& res);

// Message stream operators
QDataStream& operator<<(QDataStream& out, const OpenDocumentRequest& req);
QDataStream& operator>>(QDataStream& in, OpenDocumentRequest& req);

QDataStream& operator<<(QDataStream& out, const OpenDocumentResponse& res);
QDataStream& operator>>(QDataStream& in, OpenDocumentResponse& res);

QDataStream& operator<<(QDataStream& out, const CloseDocumentRequest& req);
QDataStream& operator>>(QDataStream& in, CloseDocumentRequest& req);

QDataStream& operator<<(QDataStream& out, const GetOutlineRequest& req);
QDataStream& operator>>(QDataStream& in, GetOutlineRequest& req);

QDataStream& operator<<(QDataStream& out, const GetOutlineResponse& res);
QDataStream& operator>>(QDataStream& in, GetOutlineResponse& res);

QDataStream& operator<<(QDataStream& out, const RenderTileRequest& req);
QDataStream& operator>>(QDataStream& in, RenderTileRequest& req);

QDataStream& operator<<(QDataStream& out, const TileRenderedResponse& res);
QDataStream& operator>>(QDataStream& in, TileRenderedResponse& res);

QDataStream& operator<<(QDataStream& out, const TileFailedResponse& res);
QDataStream& operator>>(QDataStream& in, TileFailedResponse& res);

QDataStream& operator<<(QDataStream& out, const CancelRenderRequest& req);
QDataStream& operator>>(QDataStream& in, CancelRenderRequest& req);

QDataStream& operator<<(QDataStream& out, const SetGenerationRequest& req);
QDataStream& operator>>(QDataStream& in, SetGenerationRequest& req);

QDataStream& operator<<(QDataStream& out, const PageTextRequest& req);
QDataStream& operator>>(QDataStream& in, PageTextRequest& req);

QDataStream& operator<<(QDataStream& out, const PageTextResponse& res);
QDataStream& operator>>(QDataStream& in, PageTextResponse& res);

QDataStream& operator<<(QDataStream& out, const StartSearchRequest& req);
QDataStream& operator>>(QDataStream& in, StartSearchRequest& req);

QDataStream& operator<<(QDataStream& out, const CancelSearchRequest& req);
QDataStream& operator>>(QDataStream& in, CancelSearchRequest& req);

QDataStream& operator<<(QDataStream& out, const SearchMatchesFoundResponse& res);
QDataStream& operator>>(QDataStream& in, SearchMatchesFoundResponse& res);

QDataStream& operator<<(QDataStream& out, const SearchProgressResponse& res);
QDataStream& operator>>(QDataStream& in, SearchProgressResponse& res);

QDataStream& operator<<(QDataStream& out, const SearchCompletedResponse& res);
QDataStream& operator>>(QDataStream& in, SearchCompletedResponse& res);

QDataStream& operator<<(QDataStream& out, const PingRequest& req);
QDataStream& operator>>(QDataStream& in, PingRequest& req);

QDataStream& operator<<(QDataStream& out, const PongResponse& res);
QDataStream& operator>>(QDataStream& in, PongResponse& res);

QDataStream& operator<<(QDataStream& out, const WorkerErrorResponse& res);
QDataStream& operator>>(QDataStream& in, WorkerErrorResponse& res);
QDataStream& operator<<(QDataStream& out, const SharedMemoryAck& ack);
QDataStream& operator>>(QDataStream& in, SharedMemoryAck& ack);
QDataStream& operator<<(QDataStream& out, const WorkerControlRequest& request);
QDataStream& operator>>(QDataStream& in, WorkerControlRequest& request);
QDataStream& operator<<(QDataStream& out, const WorkerControlResponse& response);
QDataStream& operator>>(QDataStream& in, WorkerControlResponse& response);

QDataStream& operator<<(QDataStream& out, const ThumbnailRequest& req);
QDataStream& operator>>(QDataStream& in, ThumbnailRequest& req);

QDataStream& operator<<(QDataStream& out, const ThumbnailResponse& res);
QDataStream& operator>>(QDataStream& in, ThumbnailResponse& res);

QDataStream& operator<<(QDataStream& out, const ThumbnailFailedResponse& res);
QDataStream& operator>>(QDataStream& in, ThumbnailFailedResponse& res);

QDataStream& operator<<(QDataStream& out, const RenderPageRequest& req);
QDataStream& operator>>(QDataStream& in, RenderPageRequest& req);

QDataStream& operator<<(QDataStream& out, const RenderPageResponse& res);
QDataStream& operator>>(QDataStream& in, RenderPageResponse& res);

QDataStream& operator<<(QDataStream& out, const RenderPageFailedResponse& res);
QDataStream& operator>>(QDataStream& in, RenderPageFailedResponse& res);

QDataStream& operator<<(QDataStream& out, const ListAnnotationsRequest& req);
QDataStream& operator>>(QDataStream& in, ListAnnotationsRequest& req);

QDataStream& operator<<(QDataStream& out, const ListAnnotationsResponse& res);
QDataStream& operator>>(QDataStream& in, ListAnnotationsResponse& res);

QDataStream& operator<<(QDataStream& out, const HitTestAnnotationRequest& req);
QDataStream& operator>>(QDataStream& in, HitTestAnnotationRequest& req);

QDataStream& operator<<(QDataStream& out, const HitTestAnnotationResponse& res);
QDataStream& operator>>(QDataStream& in, HitTestAnnotationResponse& res);

QDataStream& operator<<(QDataStream& out, const AddAnnotationRequest& req);
QDataStream& operator>>(QDataStream& in, AddAnnotationRequest& req);

QDataStream& operator<<(QDataStream& out, const RemoveAnnotationRequest& req);
QDataStream& operator>>(QDataStream& in, RemoveAnnotationRequest& req);

QDataStream& operator<<(QDataStream& out, const RemoveAnnotationResponse& res);
QDataStream& operator>>(QDataStream& in, RemoveAnnotationResponse& res);

QDataStream& operator<<(QDataStream& out, const AddAnnotationResponse& res);
QDataStream& operator>>(QDataStream& in, AddAnnotationResponse& res);

QDataStream& operator<<(QDataStream& out, const SaveDocumentRequest& req);
QDataStream& operator>>(QDataStream& in, SaveDocumentRequest& req);

QDataStream& operator<<(QDataStream& out, const SaveDocumentResponse& res);
QDataStream& operator>>(QDataStream& in, SaveDocumentResponse& res);

QDataStream& operator<<(QDataStream& out, const OrganizePagesRequest& req);
QDataStream& operator>>(QDataStream& in, OrganizePagesRequest& req);

QDataStream& operator<<(QDataStream& out, const OrganizePagesResponse& res);
QDataStream& operator>>(QDataStream& in, OrganizePagesResponse& res);

QDataStream& operator<<(QDataStream& out, const ListFormFieldsRequest& req);
QDataStream& operator>>(QDataStream& in, ListFormFieldsRequest& req);

QDataStream& operator<<(QDataStream& out, const ListFormFieldsResponse& res);
QDataStream& operator>>(QDataStream& in, ListFormFieldsResponse& res);

QDataStream& operator<<(QDataStream& out, const SetFormFieldTextRequest& req);
QDataStream& operator>>(QDataStream& in, SetFormFieldTextRequest& req);
QDataStream& operator<<(QDataStream& out, const SetFormFieldTextResponse& res);
QDataStream& operator>>(QDataStream& in, SetFormFieldTextResponse& res);

QDataStream& operator<<(QDataStream& out, const ToggleFormFieldRequest& req);
QDataStream& operator>>(QDataStream& in, ToggleFormFieldRequest& req);
QDataStream& operator<<(QDataStream& out, const ToggleFormFieldResponse& res);
QDataStream& operator>>(QDataStream& in, ToggleFormFieldResponse& res);

QDataStream& operator<<(QDataStream& out, const SetFormFieldChoiceRequest& req);
QDataStream& operator>>(QDataStream& in, SetFormFieldChoiceRequest& req);
QDataStream& operator<<(QDataStream& out, const SetFormFieldChoiceResponse& res);
QDataStream& operator>>(QDataStream& in, SetFormFieldChoiceResponse& res);
QDataStream& operator<<(QDataStream& out, const SetPageGeometryRequest& req);
QDataStream& operator>>(QDataStream& in, SetPageGeometryRequest& req);
QDataStream& operator<<(QDataStream& out, const SetPageGeometryResponse& res);
QDataStream& operator>>(QDataStream& in, SetPageGeometryResponse& res);

QDataStream& operator<<(QDataStream& out, const SignatureInfoRequest& req);
QDataStream& operator>>(QDataStream& in, SignatureInfoRequest& req);
QDataStream& operator<<(QDataStream& out, const SignatureInfoResponse& res);
QDataStream& operator>>(QDataStream& in, SignatureInfoResponse& res);

// --- Serialization Templates ---

template <typename T>
QByteArray serialize(const T& msg) {
    QByteArray buffer;
    QDataStream stream(&buffer, QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_6_4);
    stream << msg;
    if (stream.status() != QDataStream::Ok) {
        return {};
    }
    return buffer;
}

template <typename T>
bool deserialize(const QByteArray& buffer, T& msg) {
    QDataStream stream(buffer);
    stream.setVersion(QDataStream::Qt_6_4);
    stream >> msg;
    return stream.status() == QDataStream::Ok && stream.atEnd();
}

inline QByteArray buildPacket(MessageType type, const QByteArray& payload) {
    if (payload.size() < 0 || static_cast<uint64_t>(payload.size()) > MAX_IPC_PAYLOAD_SIZE) {
        return {};
    }
    PacketHeader header;
    header.magic = IPC_MAGIC;
    header.version = IPC_PROTOCOL_VERSION;
    header.type = static_cast<uint32_t>(type);
    header.payloadSize = static_cast<uint32_t>(payload.size());

    QByteArray packet;
    packet.resize(static_cast<qsizetype>(sizeof(PacketHeader) + payload.size()));
    std::memcpy(packet.data(), &header, sizeof(PacketHeader));
    if (!payload.isEmpty()) {
        std::memcpy(packet.data() + sizeof(PacketHeader), payload.constData(), static_cast<size_t>(payload.size()));
    }
    return packet;
}

} // namespace pdf::ipc

Q_DECLARE_METATYPE(pdf::ipc::SignatureInfoResponse)

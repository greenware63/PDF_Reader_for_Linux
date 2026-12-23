#pragma once

#include <cstdint>

namespace pdf::ipc {

constexpr uint32_t IPC_MAGIC = 0x50444657; // 'PDFW'
// v14 added bool flatten to ExtractPagesRequest for M5 Slice 5 (form flattening & export).
// v15 added OrganizePagesRequest, OrganizePagesResponse, and WorkerOp::Organize for M6 Page Organization.
// v13 added ListFormFieldsRequest and ListFormFieldsResponse for M5 Slice 1 (read-only form fields).
// v12 added bounded attachment filename and binary payload fields to AnnotationItem for M4.
// v11 added textOutline to AnnotationItem (a FreeText box's text as glyph outlines, so any script can be drawn).
// v10 added fontSize to AnnotationItem (FreeText used to smuggle its font size through borderWidth).
// v9 added borderWidth to AnnotationItem for geometric and ink annotation stroke widths.
// v8 added compact PDF user-space glyph boxes to PageCharBox for exact annotation geometry.
// v7 added RemoveAnnotationRequest and RemoveAnnotationResponse (undo of an added annotation).
// v6 added AddAnnotationRequest, AddAnnotationResponse, SaveDocumentRequest, SaveDocumentResponse and WorkerOp::Save.
// v16 added uint64_t requestTag to ThumbnailRequest, ThumbnailResponse, and ThumbnailFailedResponse.
// v17 added PageSpec::sourceId, OrganizePagesRequest::secondaryCount, OrganizePagesResponse::outputPath and
//     secondaryCatalogDropped, and OrganizeStatus::SecondaryTooLarge for cross-document merge IPC.
// v18 added validated PageGeometry records; v19 marks page-local error placeholders.
// v20 adds persistent per-page rotate/crop mutations.
// v21 carries mediaBoxUnresolved on PageGeometry and adds SetPageGeometryAction::Resolve.
// v22 adds SignatureInfoRequest, SignatureInfoResponse, and WorkerOp::SignatureInfo (T60).
// Bump this whenever a serialised layout changes: the frame-level version check is the only thing
// that turns a wire mismatch into a clean rejection instead of silent garbage.
constexpr uint32_t IPC_PROTOCOL_VERSION = 22;
constexpr uint32_t MAX_IPC_PAYLOAD_SIZE = 64 * 1024 * 1024;

enum class WorkerOp : uint32_t {
    Idle = 0,
    Open,
    Tile,
    Thumbnail,
    Print,
    Extract,
    Search,
    Redact,
    Annotate,
    Save,
    Organize,
    SignatureInfo
};

enum class MessageType : uint32_t {
    // Control / Lifecycle
    Ping = 1,
    Pong = 2,

    // Document loading / closing
    OpenDocumentRequest = 10,
    OpenDocumentResponse = 11,
    CloseDocumentRequest = 12,

    // Outline / Bookmarks
    GetOutlineRequest = 20,
    GetOutlineResponse = 21,

    // Tile rendering
    RenderTileRequest = 30,
    TileRenderedResponse = 31,
    TileFailedResponse = 32,
    CancelRenderRequest = 33,
    SetGenerationRequest = 34,

    // Text extraction
    PageTextRequest = 40,
    PageTextResponse = 41,

    // Search
    StartSearchRequest = 50,
    CancelSearchRequest = 51,
    SearchMatchesFoundResponse = 52,
    SearchProgressResponse = 53,
    SearchCompletedResponse = 54,
    SharedMemoryAck = 55,
    WorkerControlRequest = 56,
    WorkerControlResponse = 57,

    // Thumbnails
    ThumbnailRequest = 60,
    ThumbnailResponse = 61,
    ThumbnailFailedResponse = 62,

    // Printing / Page Export
    RenderPageRequest = 70,
    RenderPageResponse = 71,
    RenderPageFailedResponse = 72,
    ExtractPagesRequest = 73,
    ExtractPagesResponse = 74,
    ExtractPagesFailedResponse = 75,

    // Redaction
    RedactDocumentRequest = 80,
    RedactDocumentResponse = 81,
    RedactDocumentFailedResponse = 82,

    // Annotations & Save Pipeline (Phase 2 M1 & M2)
    ListAnnotationsRequest = 90,
    ListAnnotationsResponse = 91,
    HitTestAnnotationRequest = 92,
    HitTestAnnotationResponse = 93,
    AddAnnotationRequest = 94,
    AddAnnotationResponse = 95,
    RemoveAnnotationRequest = 98,
    RemoveAnnotationResponse = 100,
    SaveDocumentRequest = 96,
    SaveDocumentResponse = 97,

    // AcroForms (Phase 2 M5)
    ListFormFieldsRequest = 110,
    ListFormFieldsResponse = 111,
    SetFormFieldTextRequest = 112,
    SetFormFieldTextResponse = 113,
    ToggleFormFieldRequest = 114,
    ToggleFormFieldResponse = 115,
    SetFormFieldChoiceRequest = 116,
    SetFormFieldChoiceResponse = 117,
    SetPageGeometryRequest = 118,
    SetPageGeometryResponse = 119,

    // Page Organization (M6)
    OrganizePagesRequest = 120,
    OrganizePagesResponse = 121,

    // Digital Signatures (T60)
    SignatureInfoRequest = 122,
    SignatureInfoResponse = 123,

    // Error / Diagnostic
    WorkerError = 99
};

#pragma pack(push, 1)
struct PacketHeader {
    uint32_t magic{IPC_MAGIC};
    uint32_t version{IPC_PROTOCOL_VERSION};
    uint32_t type{0};
    uint32_t payloadSize{0};
};
#pragma pack(pop)

} // namespace pdf::ipc

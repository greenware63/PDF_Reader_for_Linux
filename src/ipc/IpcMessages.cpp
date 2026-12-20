#include "ipc/IpcMessages.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace pdf {
namespace {

constexpr quint32 MAX_PAGE_COUNT = 100000;
constexpr quint32 MIN_PAGE_GEOMETRY_BYTES = 71;
constexpr quint32 MAX_OUTLINE_ITEMS = 10000;
constexpr quint32 MAX_PAGE_CHARACTERS = 4000000;
constexpr quint32 IPC_MAX_SEARCH_MATCHES = 10000;
constexpr quint32 MAX_MATCH_RECTS = 1000000;
constexpr int MAX_OUTLINE_DEPTH = 128;
constexpr quint32 MIN_OUTLINE_ITEM_BYTES = 21;
thread_local quint32 outlineNodeCount = 0;

bool validateCount(QDataStream& stream, quint32 count, quint32 limit) {
    if (count <= limit) {
        return true;
    }
    stream.setStatus(QDataStream::ReadCorruptData);
    return false;
}

bool validateCollection(QDataStream& stream, quint32 count, quint32 limit,
                        quint32 minimumItemBytes) {
    if (!validateCount(stream, count, limit) || stream.status() != QDataStream::Ok ||
        !stream.device() ||
        static_cast<quint64>(count) * minimumItemBytes >
            static_cast<quint64>(std::max<qint64>(0, stream.device()->bytesAvailable()))) {
        stream.setStatus(QDataStream::ReadCorruptData);
        return false;
    }
    return true;
}

void writePageGeometry(QDataStream& out, const PageGeometry& geometry) {
    out << geometry.left << geometry.bottom << geometry.right << geometry.top
        << geometry.mediaLeft << geometry.mediaBottom << geometry.mediaRight << geometry.mediaTop
        << static_cast<qint32>(geometry.rotation)
        << static_cast<quint8>(geometry.isPlaceholder ? 1 : 0)
        << static_cast<quint8>(geometry.hasExplicitCrop ? 1 : 0)
        << static_cast<quint8>(geometry.mediaBoxUnresolved ? 1 : 0);
}

bool readPageGeometry(QDataStream& in, PageGeometry& geometry) {
    qint32 rotation = 0;
    quint8 isPlaceholder = 0;
    quint8 hasExplicitCrop = 0;
    quint8 mediaBoxUnresolved = 0;
    in >> geometry.left >> geometry.bottom >> geometry.right >> geometry.top
       >> geometry.mediaLeft >> geometry.mediaBottom >> geometry.mediaRight >> geometry.mediaTop
       >> rotation >> isPlaceholder >> hasExplicitCrop >> mediaBoxUnresolved;
    if (in.status() != QDataStream::Ok || isPlaceholder > 1 || hasExplicitCrop > 1 ||
        mediaBoxUnresolved > 1) {
        in.setStatus(QDataStream::ReadCorruptData);
        return false;
    }
    geometry.rotation = rotation;
    geometry.isPlaceholder = isPlaceholder != 0;
    geometry.hasExplicitCrop = hasExplicitCrop != 0;
    geometry.mediaBoxUnresolved = mediaBoxUnresolved != 0;
    return true;
}

} // namespace

// DocumentError
QDataStream& operator<<(QDataStream& out, const DocumentError& err) {
    out << static_cast<quint32>(err);
    return out;
}

QDataStream& operator>>(QDataStream& in, DocumentError& err) {
    quint32 val = 0;
    in >> val;
    err = static_cast<DocumentError>(val);
    return in;
}

// OpenResult
QDataStream& operator<<(QDataStream& out, const OpenResult& res) {
    out << res.error;
    out << static_cast<qint32>(res.pageCount);
    out << static_cast<quint32>(res.pageGeometries.size());
    for (const auto& geometry : res.pageGeometries) {
        writePageGeometry(out, geometry);
    }
    out << static_cast<quint32>(res.pageLabels.size());
    for (const auto& label : res.pageLabels) {
        out << QString::fromStdString(label);
    }
    return out;
}

QDataStream& operator>>(QDataStream& in, OpenResult& res) {
    in >> res.error;
    qint32 count = 0;
    in >> count;
    res.pageCount = count;
    if (count < 0 || static_cast<quint32>(count) > MAX_PAGE_COUNT) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }
    quint32 sizeCount = 0;
    in >> sizeCount;
    res.pageGeometries.clear();
    if (sizeCount != static_cast<quint32>(count)) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }
    if (!validateCollection(in, sizeCount, MAX_PAGE_COUNT, MIN_PAGE_GEOMETRY_BYTES)) {
        return in;
    }
    res.pageGeometries.reserve(sizeCount);
    for (quint32 i = 0; i < sizeCount; ++i) {
        PageGeometry geometry;
        if (!readPageGeometry(in, geometry) || !geometry.isValid()) {
            in.setStatus(QDataStream::ReadCorruptData);
            return in;
        }
        res.pageGeometries.push_back(geometry);
    }
    quint32 labelCount = 0;
    in >> labelCount;
    res.pageLabels.clear();
    if (!validateCollection(in, labelCount, MAX_PAGE_COUNT, 4)) {
        return in;
    }
    res.pageLabels.reserve(labelCount);
    for (quint32 i = 0; i < labelCount; ++i) {
        QString s;
        in >> s;
        res.pageLabels.push_back(s.toStdString());
    }
    return in;
}

// TileKey
QDataStream& operator<<(QDataStream& out, const TileKey& key) {
    out << static_cast<qint64>(key.documentId);
    out << static_cast<qint32>(key.pageIndex);
    out << static_cast<qint32>(key.col);
    out << static_cast<qint32>(key.row);
    out << static_cast<qint32>(key.scaleMilli);
    out << static_cast<qint32>(key.dprMilli);
    out << static_cast<qint32>(key.rotation);
    return out;
}

QDataStream& operator>>(QDataStream& in, TileKey& key) {
    qint64 docId = 0;
    qint32 page = 0, col = 0, row = 0, sm = 0, dm = 0;
    in >> docId >> page >> col >> row >> sm >> dm;
    key.documentId = docId;
    key.pageIndex = page;
    key.col = col;
    key.row = row;
    key.scaleMilli = sm;
    key.dprMilli = dm;
    // rotation is a mandatory field of the v3 wire format. Do not probe atEnd():
    // it reports the end of the enclosing message, not of this nested struct, so a
    // guard here would consume the *next* field of the parent on an older payload.
    qint32 rot = 0;
    in >> rot;
    key.rotation = rot;
    return in;
}

// PixelRect
QDataStream& operator<<(QDataStream& out, const PixelRect& rect) {
    out << static_cast<qint32>(rect.x);
    out << static_cast<qint32>(rect.y);
    out << static_cast<qint32>(rect.width);
    out << static_cast<qint32>(rect.height);
    return out;
}

QDataStream& operator>>(QDataStream& in, PixelRect& rect) {
    qint32 x = 0, y = 0, w = 0, h = 0;
    in >> x >> y >> w >> h;
    rect.x = x;
    rect.y = y;
    rect.width = w;
    rect.height = h;
    return in;
}

// TileRenderRequest
QDataStream& operator<<(QDataStream& out, const TileRenderRequest& req) {
    out << static_cast<qint64>(req.documentId);
    out << static_cast<quint64>(req.generation);
    out << static_cast<qint32>(req.pageIndex);
    out << req.rect;
    out << req.scale;
    out << req.dpr;
    out << req.key;
    out << static_cast<qint32>(req.priority);
    out << static_cast<qint32>(req.rotation);
    return out;
}

QDataStream& operator>>(QDataStream& in, TileRenderRequest& req) {
    qint64 docId = 0;
    quint64 gen = 0;
    qint32 page = 0, prio = 0;
    in >> docId >> gen >> page >> req.rect >> req.scale >> req.dpr >> req.key >> prio;
    req.documentId = docId;
    req.generation = gen;
    req.pageIndex = page;
    req.priority = prio;
    qint32 rot = 0;
    in >> rot;
    req.rotation = (rot != 0) ? rot : req.key.rotation;
    return in;
}

// OutlineItem
QDataStream& operator<<(QDataStream& out, const OutlineItem& item) {
    out << item.title;
    out << static_cast<qint32>(item.pageIndex);
    out << item.targetYFraction;
    out << item.hasTargetY;
    out << static_cast<quint32>(item.children.size());
    for (const auto& child : item.children) {
        out << child;
    }
    return out;
}

QDataStream& operator>>(QDataStream& in, OutlineItem& item) {
    static thread_local int depth = 0;
    if (depth >= MAX_OUTLINE_DEPTH) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }
    if (outlineNodeCount >= MAX_OUTLINE_ITEMS) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }
    ++depth;
    ++outlineNodeCount;
    in >> item.title;
    qint32 page = 0;
    in >> page;
    item.pageIndex = page;
    in >> item.targetYFraction;
    in >> item.hasTargetY;
    quint32 childCount = 0;
    in >> childCount;
    item.children.clear();
    if (!validateCollection(in, childCount, MAX_OUTLINE_ITEMS, MIN_OUTLINE_ITEM_BYTES)) {
        --outlineNodeCount;
        --depth;
        return in;
    }
    item.children.reserve(childCount);
    for (quint32 i = 0; i < childCount; ++i) {
        OutlineItem child;
        in >> child;
        if (in.status() != QDataStream::Ok) {
            --outlineNodeCount;
            --depth;
            return in;
        }
        item.children.push_back(std::move(child));
    }
    --depth;
    return in;
}

// PageCharBox
QDataStream& operator<<(QDataStream& out, const PageCharBox& box) {
    out << box.left << box.top << box.right << box.bottom;
    const auto precision = out.floatingPointPrecision();
    out.setFloatingPointPrecision(QDataStream::SinglePrecision);
    out << box.userSpaceLeft << box.userSpaceRight << box.userSpaceBottom << box.userSpaceTop;
    out.setFloatingPointPrecision(precision);
    out << box.hasUserSpaceBox;
    out << static_cast<quint32>(box.unicode);
    return out;
}

QDataStream& operator>>(QDataStream& in, PageCharBox& box) {
    quint32 u = 0;
    in >> box.left >> box.top >> box.right >> box.bottom;
    const auto precision = in.floatingPointPrecision();
    in.setFloatingPointPrecision(QDataStream::SinglePrecision);
    in >> box.userSpaceLeft >> box.userSpaceRight >> box.userSpaceBottom >> box.userSpaceTop;
    in.setFloatingPointPrecision(precision);
    in >> box.hasUserSpaceBox >> u;
    box.unicode = static_cast<char32_t>(u);
    return in;
}

// PageText
QDataStream& operator<<(QDataStream& out, const PageText& text) {
    out << static_cast<qint32>(text.pageIndex);
    out << text.widthPoints << text.heightPoints;
    QString qstr = QString::fromStdU16String(text.text);
    out << qstr;
    out << static_cast<quint32>(text.chars.size());
    for (const auto& box : text.chars) {
        out << box;
    }
    return out;
}

QDataStream& operator>>(QDataStream& in, PageText& text) {
    qint32 p = 0;
    in >> p >> text.widthPoints >> text.heightPoints;
    text.pageIndex = p;
    QString qstr;
    in >> qstr;
    text.text = qstr.toStdU16String();
    quint32 count = 0;
    in >> count;
    text.chars.clear();
    if (!validateCollection(in, count, MAX_PAGE_CHARACTERS, 53)) {
        return in;
    }
    text.chars.reserve(count);
    for (quint32 i = 0; i < count; ++i) {
        PageCharBox box;
        in >> box;
        text.chars.push_back(box);
    }
    return in;
}

// SearchMatch
QDataStream& operator<<(QDataStream& out, const SearchMatch& match) {
    out << static_cast<qint32>(match.pageIndex);
    out << static_cast<qint32>(match.charStartIndex);
    out << static_cast<qint32>(match.charCount);
    out << static_cast<quint32>(match.rects.size());
    for (const auto& r : match.rects) {
        out << r;
    }
    out << match.snippet;
    out << static_cast<qint32>(match.snippetMatchStart);
    out << static_cast<qint32>(match.snippetMatchLength);
    return out;
}

QDataStream& operator>>(QDataStream& in, SearchMatch& match) {
    qint32 p = 0, start = 0, len = 0;
    in >> p >> start >> len;
    match.pageIndex = p;
    match.charStartIndex = start;
    match.charCount = len;
    quint32 count = 0;
    in >> count;
    match.rects.clear();
    if (!validateCollection(in, count, MAX_MATCH_RECTS, 53)) {
        return in;
    }
    match.rects.reserve(count);
    for (quint32 i = 0; i < count; ++i) {
        PageCharBox box;
        in >> box;
        match.rects.push_back(box);
    }
    qint32 snipStart = 0, snipLen = 0;
    in >> match.snippet >> snipStart >> snipLen;
    // The snippet is shown in the UI: reject out-of-bounds lengths and ranges outside the string.
    if (in.status() == QDataStream::Ok &&
        (match.snippet.size() > MAX_SEARCH_SNIPPET_CHARS + 2 /* ellipses */ ||
         snipStart < 0 || snipLen < 0 ||
         static_cast<qint64>(snipStart) + snipLen > match.snippet.size())) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    if (in.status() != QDataStream::Ok) {
        match.snippet.clear();
        snipStart = snipLen = 0;
    }
    match.snippetMatchStart = snipStart;
    match.snippetMatchLength = snipLen;
    return in;
}


// AnnotationPoint
QDataStream& operator<<(QDataStream& out, const AnnotationPoint& p) {
    out << p.x << p.y;
    return out;
}

QDataStream& operator>>(QDataStream& in, AnnotationPoint& p) {
    in >> p.x >> p.y;
    if (!p.isValid()) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// AnnotationQuad
QDataStream& operator<<(QDataStream& out, const AnnotationQuad& q) {
    out << q.x1 << q.y1 << q.x2 << q.y2 << q.x3 << q.y3 << q.x4 << q.y4;
    return out;
}

QDataStream& operator>>(QDataStream& in, AnnotationQuad& q) {
    in >> q.x1 >> q.y1 >> q.x2 >> q.y2 >> q.x3 >> q.y3 >> q.x4 >> q.y4;
    if (!q.isValid()) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// AnnotationItem
QDataStream& operator<<(QDataStream& out, const AnnotationItem& item) {
    if (!isValidAnnotationPayload(item)) {
        out.setStatus(QDataStream::WriteFailed);
        return out;
    }
    out << static_cast<qint32>(item.pageIndex)
        << static_cast<qint32>(item.annotIndex)
        << static_cast<quint32>(item.subtype)
        << item.left << item.top << item.right << item.bottom
        << item.contents << item.author << item.name << item.modificationDate
        << static_cast<quint32>(item.flags)
        << static_cast<quint32>(item.colorArgb)
        << item.hasColor
        << static_cast<quint32>(item.quadPoints.size());
    for (const auto& q : item.quadPoints) {
        out << q;
    }
    out << item.uri;
    out << item.borderWidth;
    out << static_cast<quint32>(item.inkStrokes.size());
    for (const auto& stroke : item.inkStrokes) {
        out << static_cast<quint32>(stroke.size());
        for (const auto& pt : stroke) {
            out << pt;
        }
    }
    out << item.fontSize;
    out << static_cast<quint32>(item.textOutline.size());
    for (const auto& e : item.textOutline) {
        out << static_cast<quint8>(e.kind) << e.x << e.y;
    }
    out << item.attachmentFileName << item.binaryPayload;
    return out;
}

QDataStream& operator>>(QDataStream& in, AnnotationItem& item) {
    qint32 pageIdx = 0, annotIdx = 0;
    quint32 subtypeVal = 0;
    in >> pageIdx >> annotIdx >> subtypeVal;
    item.pageIndex = pageIdx;
    item.annotIndex = annotIdx;
    item.subtype = (subtypeVal <= static_cast<quint32>(AnnotationSubtype::Redact))
                   ? static_cast<AnnotationSubtype>(subtypeVal)
                   : AnnotationSubtype::Unknown;

    in >> item.left >> item.top >> item.right >> item.bottom;
    if (!item.isValid()) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }

    in >> item.contents >> item.author >> item.name >> item.modificationDate;
    if (item.contents.size() > 32768 || item.author.size() > 256 ||
        item.name.size() > 1024 || item.modificationDate.size() > 256) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }

    quint32 flags = 0, colorArgb = 0;
    in >> flags >> colorArgb >> item.hasColor;
    item.flags = flags;
    item.colorArgb = colorArgb;

    quint32 qCount = 0;
    in >> qCount;
    if (!validateCollection(in, qCount, 4096, 64)) {
        return in;
    }
    item.quadPoints.clear();
    item.quadPoints.reserve(qCount);
    for (quint32 i = 0; i < qCount; ++i) {
        AnnotationQuad q;
        in >> q;
        if (!q.isValid()) {
            in.setStatus(QDataStream::ReadCorruptData);
            return in;
        }
        item.quadPoints.push_back(q);
    }

    in >> item.uri;
    if (item.uri.size() > 4096) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }

    in >> item.borderWidth;
    if (std::isnan(item.borderWidth) || std::isinf(item.borderWidth) || item.borderWidth < 0.0 || item.borderWidth > 100.0) {
        item.borderWidth = 0.0;
    }

    quint32 strokeCount = 0;
    in >> strokeCount;
    if (strokeCount > kMaxInkStrokes || !validateCollection(in, strokeCount, kMaxInkStrokes, 4)) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }
    item.inkStrokes.clear();
    item.inkStrokes.reserve(strokeCount);
    uint64_t totalPoints = 0;
    for (quint32 s = 0; s < strokeCount; ++s) {
        quint32 ptCount = 0;
        in >> ptCount;
        totalPoints += ptCount;
        if (totalPoints > kMaxInkPoints || !validateCollection(in, ptCount, kMaxInkPoints, 16)) {
            in.setStatus(QDataStream::ReadCorruptData);
            return in;
        }
        std::vector<AnnotationPoint> stroke;
        stroke.reserve(ptCount);
        for (quint32 p = 0; p < ptCount; ++p) {
            AnnotationPoint pt;
            in >> pt;
            if (!pt.isValid() || std::fabs(pt.x) > 1.0e6 || std::fabs(pt.y) > 1.0e6) {
                in.setStatus(QDataStream::ReadCorruptData);
                return in;
            }
            stroke.push_back(pt);
        }
        item.inkStrokes.push_back(std::move(stroke));
    }

    in >> item.fontSize;
    if (std::isnan(item.fontSize) || std::isinf(item.fontSize) || item.fontSize < 0.0 || item.fontSize > 144.0) {
        item.fontSize = 0.0;
    }

    quint32 outlineCount = 0;
    in >> outlineCount;
    item.textOutline.clear();
    const quint32 outlineLimit = item.subtype == AnnotationSubtype::Stamp
        ? static_cast<quint32>(kMaxStampVectorElements)
        : static_cast<quint32>(kMaxTextOutlineElements);
    if (!validateCollection(in, outlineCount, outlineLimit, 17)) {
        return in;
    }
    item.textOutline.reserve(outlineCount);
    for (quint32 i = 0; i < outlineCount; ++i) {
        quint8 kind = 0;
        AnnotationPathElement e;
        in >> kind >> e.x >> e.y;
        if (in.status() != QDataStream::Ok || kind > static_cast<quint8>(AnnotationPathElement::Kind::CurveTo)) {
            in.setStatus(QDataStream::ReadCorruptData);
            return in;
        }
        e.kind = static_cast<AnnotationPathElement::Kind>(kind);
        item.textOutline.push_back(e);
    }
    if (!isValidTextOutline(item.textOutline)) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }
    in >> item.attachmentFileName;
    quint32 payloadSize = 0;
    in >> payloadSize;
    const bool nullPayload = payloadSize == std::numeric_limits<quint32>::max();
    if (nullPayload) {
        payloadSize = 0;
    }
    if (in.status() != QDataStream::Ok || payloadSize > static_cast<quint32>(kMaxAnnotationAttachmentBytes) ||
        !in.device() || static_cast<quint64>(payloadSize) >
            static_cast<quint64>(std::max<qint64>(0, in.device()->bytesAvailable()))) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }
    item.binaryPayload.resize(static_cast<qsizetype>(payloadSize));
    if (payloadSize > 0 && in.readRawData(item.binaryPayload.data(), static_cast<int>(payloadSize)) !=
                               static_cast<int>(payloadSize)) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }
    if (in.status() != QDataStream::Ok || !isValidAnnotationPayload(item)) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// FormFieldItem
QDataStream& operator<<(QDataStream& out, const FormFieldItem& item) {
    out << static_cast<qint32>(item.pageIndex)
        << item.fieldName
        << static_cast<qint32>(item.controlIndex)
        << static_cast<quint32>(item.type)
        << static_cast<quint32>(item.flags)
        << item.left
        << item.top
        << item.right
        << item.bottom
        << item.value
        << item.isChecked
        << static_cast<quint32>(item.options.size());
    for (const auto& opt : item.options) {
        out << opt;
    }
    out << static_cast<quint32>(item.selectedIndices.size());
    for (int idx : item.selectedIndices) {
        out << static_cast<qint32>(idx);
    }
    return out;
}

QDataStream& operator>>(QDataStream& in, FormFieldItem& item) {
    qint32 pageIdx = 0, ctrlIdx = 0;
    quint32 typeVal = 0, flags = 0;
    in >> pageIdx >> item.fieldName >> ctrlIdx >> typeVal >> flags;
    item.pageIndex = pageIdx;
    item.controlIndex = ctrlIdx;
    item.type = (typeVal <= static_cast<quint32>(FormFieldType::Signature))
                ? static_cast<FormFieldType>(typeVal)
                : FormFieldType::Unknown;
    item.flags = flags;

    in >> item.left >> item.top >> item.right >> item.bottom;
    if (!item.isValid()) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }

    in >> item.value >> item.isChecked;
    if (item.fieldName.size() > static_cast<qsizetype>(kMaxFormFieldNameChars) ||
        item.value.size() > static_cast<qsizetype>(kMaxFormFieldTextCodeUnits)) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }

    quint32 optCount = 0;
    in >> optCount;
    if (!validateCollection(in, optCount, static_cast<quint32>(kMaxFormFieldOptions), 4)) {
        return in;
    }
    item.options.clear();
    item.options.reserve(optCount);
    for (quint32 i = 0; i < optCount; ++i) {
        QString opt;
        in >> opt;
        if (opt.size() > static_cast<qsizetype>(kMaxFormFieldOptionChars)) {
            in.setStatus(QDataStream::ReadCorruptData);
            return in;
        }
        item.options.push_back(std::move(opt));
    }

    quint32 selCount = 0;
    in >> selCount;
    if (!validateCollection(in, selCount, static_cast<quint32>(kMaxFormFieldOptions), 4)) {
        return in;
    }
    item.selectedIndices.clear();
    item.selectedIndices.reserve(selCount);
    for (quint32 i = 0; i < selCount; ++i) {
        qint32 idx = 0;
        in >> idx;
        if (idx < 0 || (optCount > 0 && static_cast<quint32>(idx) >= optCount) || (optCount == 0 && selCount > 0)) {
            in.setStatus(QDataStream::ReadCorruptData);
            return in;
        }
        item.selectedIndices.push_back(idx);
    }
    return in;
}

} // namespace pdf

namespace pdf::ipc {

// OpenDocumentRequest
QDataStream& operator<<(QDataStream& out, const OpenDocumentRequest& req) {
    out << static_cast<qint64>(req.documentId) << req.filePath << req.password;
    return out;
}

QDataStream& operator>>(QDataStream& in, OpenDocumentRequest& req) {
    qint64 id = 0;
    in >> id >> req.filePath >> req.password;
    req.documentId = id;
    return in;
}

// OpenDocumentResponse
QDataStream& operator<<(QDataStream& out, const OpenDocumentResponse& res) {
    out << static_cast<qint64>(res.documentId) << res.result;
    return out;
}

QDataStream& operator>>(QDataStream& in, OpenDocumentResponse& res) {
    qint64 id = 0;
    in >> id >> res.result;
    res.documentId = id;
    return in;
}

// CloseDocumentRequest
QDataStream& operator<<(QDataStream& out, const CloseDocumentRequest& req) {
    out << static_cast<qint64>(req.documentId);
    return out;
}

QDataStream& operator>>(QDataStream& in, CloseDocumentRequest& req) {
    qint64 id = 0;
    in >> id;
    req.documentId = id;
    return in;
}

// GetOutlineRequest
QDataStream& operator<<(QDataStream& out, const GetOutlineRequest& req) {
    out << static_cast<qint64>(req.documentId);
    return out;
}

QDataStream& operator>>(QDataStream& in, GetOutlineRequest& req) {
    qint64 id = 0;
    in >> id;
    req.documentId = id;
    return in;
}

// GetOutlineResponse
QDataStream& operator<<(QDataStream& out, const GetOutlineResponse& res) {
    out << static_cast<qint64>(res.documentId);
    out << static_cast<quint32>(res.outline.size());
    for (const auto& item : res.outline) {
        out << item;
    }
    return out;
}

QDataStream& operator>>(QDataStream& in, GetOutlineResponse& res) {
    qint64 id = 0;
    in >> id;
    res.documentId = id;
    quint32 count = 0;
    in >> count;
    res.outline.clear();
    if (!validateCollection(in, count, MAX_OUTLINE_ITEMS, MIN_OUTLINE_ITEM_BYTES)) {
        return in;
    }
    outlineNodeCount = 0;
    res.outline.reserve(count);
    for (quint32 i = 0; i < count; ++i) {
        OutlineItem item;
        in >> item;
        if (in.status() != QDataStream::Ok) {
            break;
        }
        res.outline.push_back(std::move(item));
    }
    outlineNodeCount = 0;
    return in;
}

// RenderTileRequest
QDataStream& operator<<(QDataStream& out, const RenderTileRequest& req) {
    out << req.request;
    return out;
}

QDataStream& operator>>(QDataStream& in, RenderTileRequest& req) {
    in >> req.request;
    return in;
}

// TileRenderedResponse
QDataStream& operator<<(QDataStream& out, const TileRenderedResponse& res) {
    out << static_cast<qint64>(res.documentId);
    out << static_cast<quint64>(res.generation);
    out << res.key;
    out << static_cast<qint32>(res.width);
    out << static_cast<qint32>(res.height);
    out << static_cast<qint32>(res.stride);
    out << static_cast<quint32>(res.format);
    out << res.isShm;
    out << res.shmKey;
    out << res.pixelData;
    return out;
}

QDataStream& operator>>(QDataStream& in, TileRenderedResponse& res) {
    qint64 docId = 0;
    quint64 gen = 0;
    qint32 w = 0, h = 0, stride = 0;
    quint32 fmt = 0;
    in >> docId >> gen >> res.key >> w >> h >> stride >> fmt >> res.isShm >> res.shmKey >> res.pixelData;
    res.documentId = docId;
    res.generation = gen;
    res.width = w;
    res.height = h;
    res.stride = stride;
    res.format = fmt;
    return in;
}

// TileFailedResponse
QDataStream& operator<<(QDataStream& out, const TileFailedResponse& res) {
    out << static_cast<qint64>(res.documentId);
    out << static_cast<quint64>(res.generation);
    out << res.key;
    return out;
}

QDataStream& operator>>(QDataStream& in, TileFailedResponse& res) {
    qint64 docId = 0;
    quint64 gen = 0;
    in >> docId >> gen >> res.key;
    res.documentId = docId;
    res.generation = gen;
    return in;
}

// CancelRenderRequest
QDataStream& operator<<(QDataStream& out, const CancelRenderRequest& req) {
    out << static_cast<qint64>(req.documentId);
    return out;
}

QDataStream& operator>>(QDataStream& in, CancelRenderRequest& req) {
    qint64 id = 0;
    in >> id;
    req.documentId = id;
    return in;
}

// SetGenerationRequest
QDataStream& operator<<(QDataStream& out, const SetGenerationRequest& req) {
    out << static_cast<quint64>(req.generation);
    return out;
}

QDataStream& operator>>(QDataStream& in, SetGenerationRequest& req) {
    quint64 gen = 0;
    in >> gen;
    req.generation = gen;
    return in;
}

// PageTextRequest
QDataStream& operator<<(QDataStream& out, const PageTextRequest& req) {
    out << static_cast<qint64>(req.documentId);
    out << static_cast<qint32>(req.pageIndex);
    return out;
}

QDataStream& operator>>(QDataStream& in, PageTextRequest& req) {
    qint64 id = 0;
    qint32 p = 0;
    in >> id >> p;
    req.documentId = id;
    req.pageIndex = p;
    return in;
}

// PageTextResponse
QDataStream& operator<<(QDataStream& out, const PageTextResponse& res) {
    out << static_cast<qint64>(res.documentId);
    out << static_cast<qint32>(res.pageIndex);
    out << res.success;
    out << res.pageText;
    return out;
}

QDataStream& operator>>(QDataStream& in, PageTextResponse& res) {
    qint64 id = 0;
    qint32 p = 0;
    in >> id >> p >> res.success >> res.pageText;
    res.documentId = id;
    res.pageIndex = p;
    return in;
}

// StartSearchRequest
QDataStream& operator<<(QDataStream& out, const StartSearchRequest& req) {
    out << static_cast<qint64>(req.documentId);
    out << static_cast<qint64>(req.searchId);
    out << req.query;
    out << req.matchCase;
    out << static_cast<qint32>(req.totalPages);
    out << static_cast<qint32>(req.startPage);
    return out;
}

QDataStream& operator>>(QDataStream& in, StartSearchRequest& req) {
    qint64 docId = 0, sId = 0;
    qint32 total = 0, start = 0;
    in >> docId >> sId >> req.query >> req.matchCase >> total >> start;
    req.documentId = docId;
    req.searchId = sId;
    req.totalPages = total;
    req.startPage = start;
    return in;
}

// CancelSearchRequest
QDataStream& operator<<(QDataStream& out, const CancelSearchRequest& req) {
    out << static_cast<qint64>(req.searchId);
    return out;
}

QDataStream& operator>>(QDataStream& in, CancelSearchRequest& req) {
    qint64 id = 0;
    in >> id;
    req.searchId = id;
    return in;
}

// SearchMatchesFoundResponse
QDataStream& operator<<(QDataStream& out, const SearchMatchesFoundResponse& res) {
    out << static_cast<qint64>(res.documentId);
    out << static_cast<qint64>(res.searchId);
    out << static_cast<qint32>(res.pageIndex);
    out << static_cast<quint32>(res.matches.size());
    for (const auto& m : res.matches) {
        out << m;
    }
    return out;
}

QDataStream& operator>>(QDataStream& in, SearchMatchesFoundResponse& res) {
    qint64 docId = 0, sId = 0;
    qint32 p = 0;
    in >> docId >> sId >> p;
    res.documentId = docId;
    res.searchId = sId;
    res.pageIndex = p;
    quint32 count = 0;
    in >> count;
    res.matches.clear();
    if (!validateCollection(in, count, IPC_MAX_SEARCH_MATCHES, 28)) {
        return in;
    }
    res.matches.reserve(count);
    for (quint32 i = 0; i < count; ++i) {
        SearchMatch m;
        in >> m;
        res.matches.push_back(std::move(m));
    }
    return in;
}

// SearchProgressResponse
QDataStream& operator<<(QDataStream& out, const SearchProgressResponse& res) {
    out << static_cast<qint64>(res.documentId);
    out << static_cast<qint64>(res.searchId);
    out << static_cast<qint32>(res.pagesSearched);
    out << static_cast<qint32>(res.totalPages);
    return out;
}

QDataStream& operator>>(QDataStream& in, SearchProgressResponse& res) {
    qint64 docId = 0, sId = 0;
    qint32 searched = 0, total = 0;
    in >> docId >> sId >> searched >> total;
    res.documentId = docId;
    res.searchId = sId;
    res.pagesSearched = searched;
    res.totalPages = total;
    return in;
}

// SearchCompletedResponse
QDataStream& operator<<(QDataStream& out, const SearchCompletedResponse& res) {
    out << static_cast<qint64>(res.documentId);
    out << static_cast<qint64>(res.searchId);
    out << static_cast<qint32>(res.totalMatches);
    out << res.truncated;
    return out;
}

QDataStream& operator>>(QDataStream& in, SearchCompletedResponse& res) {
    qint64 docId = 0, sId = 0;
    qint32 matches = 0;
    in >> docId >> sId >> matches >> res.truncated;
    res.documentId = docId;
    res.searchId = sId;
    res.totalMatches = matches;
    return in;
}

// PingRequest
QDataStream& operator<<(QDataStream& out, const PingRequest& req) {
    out << static_cast<quint64>(req.seq);
    return out;
}

QDataStream& operator>>(QDataStream& in, PingRequest& req) {
    quint64 s = 0;
    in >> s;
    req.seq = s;
    return in;
}

// PongResponse
QDataStream& operator<<(QDataStream& out, const PongResponse& res) {
    out << static_cast<quint64>(res.seq)
        << static_cast<qint64>(res.lastProgressEpochMs)
        << static_cast<quint32>(res.currentOp);
    return out;
}

QDataStream& operator>>(QDataStream& in, PongResponse& res) {
    quint64 s = 0;
    qint64 prog = 0;
    quint32 op = 0;
    in >> s >> prog >> op;
    res.seq = s;
    res.lastProgressEpochMs = prog;
    res.currentOp = op;
    return in;
}

// WorkerErrorResponse
QDataStream& operator<<(QDataStream& out, const WorkerErrorResponse& res) {
    out << static_cast<qint64>(res.documentId) << res.errorMessage;
    return out;
}

QDataStream& operator>>(QDataStream& in, WorkerErrorResponse& res) {
    qint64 id = 0;
    in >> id >> res.errorMessage;
    res.documentId = id;
    return in;
}

QDataStream& operator<<(QDataStream& out, const SharedMemoryAck& ack) {
    out << ack.shmKey;
    return out;
}

QDataStream& operator>>(QDataStream& in, SharedMemoryAck& ack) {
    in >> ack.shmKey;
    return in;
}

QDataStream& operator<<(QDataStream& out, const WorkerControlRequest& request) {
    out << request.requestId
        << static_cast<qint32>(request.renderDelayMs)
        << static_cast<qint32>(request.openDelayMs)
        << request.waitForIdle
        << request.queryStatus;
#ifdef PDF_WORKER_TEST_HOOKS
    out << request.hangEngine
        << static_cast<qint32>(request.organizePreReadDelayMs)
        << static_cast<qint32>(request.organizeChunkDelayMs);
#endif
    return out;
}

QDataStream& operator>>(QDataStream& in, WorkerControlRequest& request) {
    in >> request.requestId;
    qint32 renderDelay = -1;
    qint32 openDelay = -1;
    in >> renderDelay >> openDelay >> request.waitForIdle >> request.queryStatus;
    request.renderDelayMs = renderDelay;
    request.openDelayMs = openDelay;
#ifdef PDF_WORKER_TEST_HOOKS
    if (!in.atEnd()) {
        qint32 preReadDelay = -1;
        qint32 chunkDelay = -1;
        in >> request.hangEngine >> preReadDelay >> chunkDelay;
        request.organizePreReadDelayMs = preReadDelay;
        request.organizeChunkDelayMs = chunkDelay;
    }
#endif
    return in;
}

QDataStream& operator<<(QDataStream& out, const WorkerControlResponse& response) {
    out << response.requestId << response.pendingCount << response.cachedPageCount;
    return out;
}

QDataStream& operator>>(QDataStream& in, WorkerControlResponse& response) {
    in >> response.requestId >> response.pendingCount >> response.cachedPageCount;
    return in;
}

// ThumbnailRequest
QDataStream& operator<<(QDataStream& out, const ThumbnailRequest& req) {
    out << static_cast<qint64>(req.documentId)
        << static_cast<qint32>(req.pageIndex)
        << static_cast<qint32>(req.targetWidth)
        << static_cast<qint32>(req.rotation)
        << static_cast<quint64>(req.requestTag);
    return out;
}

QDataStream& operator>>(QDataStream& in, ThumbnailRequest& req) {
    qint64 docId = 0;
    qint32 pIdx = 0;
    qint32 tW = 0;
    qint32 rot = 0;
    quint64 tag = 0;
    in >> docId >> pIdx >> tW >> rot >> tag;
    req.documentId = docId;
    req.pageIndex = pIdx;
    req.targetWidth = tW;
    req.rotation = rot;
    req.requestTag = tag;
    return in;
}

// ThumbnailResponse
QDataStream& operator<<(QDataStream& out, const ThumbnailResponse& res) {
    out << static_cast<qint64>(res.documentId)
        << static_cast<qint32>(res.pageIndex)
        << static_cast<qint32>(res.width)
        << static_cast<qint32>(res.height)
        << static_cast<qint32>(res.stride)
        << res.pixelData
        << static_cast<quint64>(res.requestTag);
    return out;
}

QDataStream& operator>>(QDataStream& in, ThumbnailResponse& res) {
    qint64 docId = 0;
    qint32 pIdx = 0, w = 0, h = 0, s = 0;
    quint64 tag = 0;
    in >> docId >> pIdx >> w >> h >> s >> res.pixelData >> tag;
    res.documentId = docId;
    res.pageIndex = pIdx;
    res.width = w;
    res.height = h;
    res.stride = s;
    res.requestTag = tag;
    return in;
}

// ThumbnailFailedResponse
QDataStream& operator<<(QDataStream& out, const ThumbnailFailedResponse& res) {
    out << static_cast<qint64>(res.documentId)
        << static_cast<qint32>(res.pageIndex)
        << static_cast<quint64>(res.requestTag);
    return out;
}

QDataStream& operator>>(QDataStream& in, ThumbnailFailedResponse& res) {
    qint64 docId = 0;
    qint32 pIdx = 0;
    quint64 tag = 0;
    in >> docId >> pIdx >> tag;
    res.documentId = docId;
    res.pageIndex = pIdx;
    res.requestTag = tag;
    return in;
}

// RenderPageRequest
QDataStream& operator<<(QDataStream& out, const RenderPageRequest& req) {
    out << static_cast<qint64>(req.documentId)
        << static_cast<qint32>(req.pageIndex)
        << req.scale
        << req.dpr
        << static_cast<qint32>(req.rotation);
    return out;
}

QDataStream& operator>>(QDataStream& in, RenderPageRequest& req) {
    qint64 docId = 0;
    qint32 pIdx = 0;
    qint32 rot = 0;
    in >> docId >> pIdx >> req.scale >> req.dpr >> rot;
    req.documentId = docId;
    req.pageIndex = pIdx;
    req.rotation = rot;
    return in;
}

// RenderPageResponse
QDataStream& operator<<(QDataStream& out, const RenderPageResponse& res) {
    out << static_cast<qint64>(res.documentId)
        << static_cast<qint32>(res.pageIndex)
        << static_cast<qint32>(res.width)
        << static_cast<qint32>(res.height)
        << static_cast<qint32>(res.stride)
        << res.pixelData;
    return out;
}

QDataStream& operator>>(QDataStream& in, RenderPageResponse& res) {
    qint64 docId = 0;
    qint32 pIdx = 0, w = 0, h = 0, s = 0;
    in >> docId >> pIdx >> w >> h >> s >> res.pixelData;
    res.documentId = docId;
    res.pageIndex = pIdx;
    res.width = w;
    res.height = h;
    res.stride = s;
    return in;
}

// RenderPageFailedResponse
QDataStream& operator<<(QDataStream& out, const RenderPageFailedResponse& res) {
    out << static_cast<qint64>(res.documentId)
        << static_cast<qint32>(res.pageIndex);
    return out;
}

QDataStream& operator>>(QDataStream& in, RenderPageFailedResponse& res) {
    qint64 docId = 0;
    qint32 pIdx = 0;
    in >> docId >> pIdx;
    res.documentId = docId;
    res.pageIndex = pIdx;
    return in;
}

// ExtractPagesRequest / Response / Failed
QDataStream& operator<<(QDataStream& out, const ExtractPagesRequest& req) {
    out << static_cast<qint64>(req.documentId) << static_cast<qint32>(req.firstPage)
        << static_cast<qint32>(req.lastPage) << req.flatten;
    return out;
}
QDataStream& operator>>(QDataStream& in, ExtractPagesRequest& req) {
    qint64 docId = 0; qint32 a = 0, b = 0;
    bool fl = false;
    in >> docId >> a >> b >> fl;
    req.documentId = docId; req.firstPage = a; req.lastPage = b; req.flatten = fl;
    return in;
}
QDataStream& operator<<(QDataStream& out, const ExtractPagesResponse& res) {
    out << static_cast<qint64>(res.documentId) << static_cast<qint32>(res.firstPage)
        << static_cast<qint32>(res.lastPage) << res.pdfBytes;
    return out;
}
QDataStream& operator>>(QDataStream& in, ExtractPagesResponse& res) {
    qint64 docId = 0; qint32 a = 0, b = 0;
    in >> docId >> a >> b >> res.pdfBytes;
    res.documentId = docId; res.firstPage = a; res.lastPage = b;
    return in;
}
QDataStream& operator<<(QDataStream& out, const ExtractPagesFailedResponse& res) {
    out << static_cast<qint64>(res.documentId) << static_cast<qint32>(res.firstPage) << static_cast<qint32>(res.lastPage);
    return out;
}
QDataStream& operator>>(QDataStream& in, ExtractPagesFailedResponse& res) {
    qint64 docId = 0; qint32 a = 0, b = 0;
    in >> docId >> a >> b;
    res.documentId = docId; res.firstPage = a; res.lastPage = b;
    return in;
}

// RedactRect
QDataStream& operator<<(QDataStream& out, const RedactRect& r) {
    out << r.left << r.top << r.right << r.bottom;
    return out;
}
QDataStream& operator>>(QDataStream& in, RedactRect& r) {
    in >> r.left >> r.top >> r.right >> r.bottom;
    return in;
}

// PageRedactionItem
QDataStream& operator<<(QDataStream& out, const PageRedactionItem& item) {
    out << static_cast<qint32>(item.pageIndex) << static_cast<quint32>(item.rects.size());
    for (const auto& r : item.rects) {
        out << r;
    }
    return out;
}
QDataStream& operator>>(QDataStream& in, PageRedactionItem& item) {
    qint32 pageIdx = 0;
    quint32 count = 0;
    in >> pageIdx >> count;
    item.pageIndex = pageIdx;
    if (count > 100000) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }
    item.rects.clear();
    item.rects.reserve(count);
    for (quint32 i = 0; i < count; ++i) {
        RedactRect r;
        in >> r;
        item.rects.push_back(r);
    }
    return in;
}

// RedactDocumentRequest
QDataStream& operator<<(QDataStream& out, const RedactDocumentRequest& req) {
    out << static_cast<qint64>(req.documentId)
        << static_cast<quint32>(req.redactions.size());
    for (const auto& item : req.redactions) {
        out << item;
    }
    out << req.dpi << static_cast<qint32>(req.edgeGrowPx);
    return out;
}
QDataStream& operator>>(QDataStream& in, RedactDocumentRequest& req) {
    qint64 docId = 0;
    quint32 count = 0;
    in >> docId >> count;
    req.documentId = docId;
    if (count > 10000) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }
    req.redactions.clear();
    req.redactions.reserve(count);
    for (quint32 i = 0; i < count; ++i) {
        PageRedactionItem item;
        in >> item;
        req.redactions.push_back(std::move(item));
    }
    qint32 eg = 0;
    in >> req.dpi >> eg;
    req.edgeGrowPx = eg;
    return in;
}

// RedactDocumentResponse
QDataStream& operator<<(QDataStream& out, const RedactDocumentResponse& res) {
    out << static_cast<qint64>(res.documentId)
        << res.success
        << res.errorMessage
        << res.pdfBytes
        << static_cast<qint32>(res.pageCount)
        << static_cast<qint32>(res.sourceSignatureCount)
        << static_cast<qint32>(res.sourceAttachmentCount)
        << res.sourceWasEncrypted;

    out << static_cast<quint32>(res.warnings.size());
    for (const auto& w : res.warnings) {
        out << w;
    }
    out << static_cast<quint32>(res.verification.size());
    for (const auto& v : res.verification) {
        out << v;
    }
    return out;
}
QDataStream& operator>>(QDataStream& in, RedactDocumentResponse& res) {
    qint64 docId = 0;
    qint32 pc = 0, sigs = 0, atts = 0;
    in >> docId >> res.success >> res.errorMessage >> res.pdfBytes >> pc >> sigs >> atts >> res.sourceWasEncrypted;
    res.documentId = docId;
    res.pageCount = pc;
    res.sourceSignatureCount = sigs;
    res.sourceAttachmentCount = atts;

    quint32 warnCount = 0;
    in >> warnCount;
    if (warnCount > 1000) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }
    res.warnings.clear();
    res.warnings.reserve(warnCount);
    for (quint32 i = 0; i < warnCount; ++i) {
        QString w;
        in >> w;
        res.warnings.push_back(std::move(w));
    }

    quint32 verifCount = 0;
    in >> verifCount;
    if (verifCount > 1000) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }
    res.verification.clear();
    res.verification.reserve(verifCount);
    for (quint32 i = 0; i < verifCount; ++i) {
        QString v;
        in >> v;
        res.verification.push_back(std::move(v));
    }
    return in;
}

// RedactDocumentFailedResponse
QDataStream& operator<<(QDataStream& out, const RedactDocumentFailedResponse& res) {
    out << static_cast<qint64>(res.documentId) << res.errorMessage;
    return out;
}
QDataStream& operator>>(QDataStream& in, RedactDocumentFailedResponse& res) {
    qint64 docId = 0;
    in >> docId >> res.errorMessage;
    res.documentId = docId;
    return in;
}


using pdf::validateCollection;

// ListAnnotationsRequest
QDataStream& operator<<(QDataStream& out, const ListAnnotationsRequest& req) {
    out << static_cast<qint64>(req.documentId) << static_cast<qint32>(req.pageIndex);
    return out;
}

QDataStream& operator>>(QDataStream& in, ListAnnotationsRequest& req) {
    qint64 docId = 0;
    qint32 pageIdx = 0;
    in >> docId >> pageIdx;
    req.documentId = docId;
    req.pageIndex = pageIdx;
    if (pageIdx < 0) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// ListAnnotationsResponse
QDataStream& operator<<(QDataStream& out, const ListAnnotationsResponse& res) {
    for (const auto& a : res.annotations) {
        if (!a.binaryPayload.isEmpty()) {
            out.setStatus(QDataStream::WriteFailed);
            return out;
        }
    }
    out << static_cast<qint64>(res.documentId)
        << static_cast<qint32>(res.pageIndex)
        << res.success
        << res.truncated
        << static_cast<quint32>(res.annotations.size());
    for (const auto& a : res.annotations) {
        out << a;
    }
    return out;
}

QDataStream& operator>>(QDataStream& in, ListAnnotationsResponse& res) {
    qint64 docId = 0;
    qint32 pageIdx = 0;
    in >> docId >> pageIdx >> res.success >> res.truncated;
    res.documentId = docId;
    res.pageIndex = pageIdx;

    quint32 count = 0;
    in >> count;
    if (!validateCollection(in, count, 10000, 32)) {
        return in;
    }
    res.annotations.clear();
    res.annotations.reserve(std::min<quint32>(count, 256));
    uint64_t budgetUsed = 0;
    for (quint32 i = 0; i < count; ++i) {
        AnnotationItem item;
        in >> item;
        if (in.status() != QDataStream::Ok) {
            return in;
        }
        if (!item.binaryPayload.isEmpty()) {
            in.setStatus(QDataStream::ReadCorruptData);
            return in;
        }
        budgetUsed += annotationBudgetCost(item);
        if (budgetUsed > kMaxAnnotationListBytes) {
            in.setStatus(QDataStream::ReadCorruptData);
            return in;
        }
        res.annotations.push_back(std::move(item));
    }
    return in;
}

// HitTestAnnotationRequest
QDataStream& operator<<(QDataStream& out, const HitTestAnnotationRequest& req) {
    out << static_cast<qint64>(req.documentId)
        << static_cast<qint32>(req.pageIndex)
        << req.xPoints
        << req.yPoints;
    return out;
}

QDataStream& operator>>(QDataStream& in, HitTestAnnotationRequest& req) {
    qint64 docId = 0;
    qint32 pageIdx = 0;
    in >> docId >> pageIdx >> req.xPoints >> req.yPoints;
    req.documentId = docId;
    req.pageIndex = pageIdx;
    if (pageIdx < 0 || std::isnan(req.xPoints) || std::isnan(req.yPoints) ||
        std::isinf(req.xPoints) || std::isinf(req.yPoints)) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// HitTestAnnotationResponse
QDataStream& operator<<(QDataStream& out, const HitTestAnnotationResponse& res) {
    out << static_cast<qint64>(res.documentId)
        << static_cast<qint32>(res.pageIndex)
        << res.hit
        << res.annotation;
    return out;
}

QDataStream& operator>>(QDataStream& in, HitTestAnnotationResponse& res) {
    qint64 docId = 0;
    qint32 pageIdx = 0;
    in >> docId >> pageIdx >> res.hit >> res.annotation;
    res.documentId = docId;
    res.pageIndex = pageIdx;
    return in;
}

// AddAnnotationRequest
QDataStream& operator<<(QDataStream& out, const AddAnnotationRequest& req) {
    if (!isValidNewAnnotationPayload(req.annotation)) {
        out.setStatus(QDataStream::WriteFailed);
        return out;
    }
    out << static_cast<qint64>(req.documentId)
        << static_cast<qint32>(req.pageIndex)
        << req.annotation;
    return out;
}

QDataStream& operator>>(QDataStream& in, AddAnnotationRequest& req) {
    qint64 docId = 0;
    qint32 pageIdx = 0;
    in >> docId >> pageIdx >> req.annotation;
    req.documentId = docId;
    req.pageIndex = pageIdx;
    if (pageIdx < 0 || !req.annotation.isValid() || !isValidNewAnnotationPayload(req.annotation)) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// AddAnnotationResponse
QDataStream& operator<<(QDataStream& out, const AddAnnotationResponse& res) {
    out << static_cast<qint64>(res.documentId)
        << static_cast<qint32>(res.pageIndex)
        << res.success
        << res.annotationName
        << res.errorMessage;
    return out;
}

QDataStream& operator>>(QDataStream& in, AddAnnotationResponse& res) {
    qint64 docId = 0;
    qint32 pageIdx = 0;
    in >> docId >> pageIdx >> res.success >> res.annotationName >> res.errorMessage;
    res.documentId = docId;
    res.pageIndex = pageIdx;
    if (res.annotationName.size() > 1024 || res.errorMessage.size() > 4096) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// RemoveAnnotationRequest
QDataStream& operator<<(QDataStream& out, const RemoveAnnotationRequest& req) {
    out << static_cast<qint64>(req.documentId)
        << static_cast<qint32>(req.pageIndex)
        << req.annotationName;
    return out;
}

QDataStream& operator>>(QDataStream& in, RemoveAnnotationRequest& req) {
    qint64 docId = 0;
    qint32 pageIdx = 0;
    in >> docId >> pageIdx >> req.annotationName;
    req.documentId = docId;
    req.pageIndex = pageIdx;
    if (pageIdx < 0 || req.annotationName.isEmpty() || req.annotationName.size() > 256) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// RemoveAnnotationResponse
QDataStream& operator<<(QDataStream& out, const RemoveAnnotationResponse& res) {
    out << static_cast<qint64>(res.documentId)
        << static_cast<qint32>(res.pageIndex)
        << res.success
        << static_cast<qint32>(res.removedCount)
        << res.errorMessage;
    return out;
}

QDataStream& operator>>(QDataStream& in, RemoveAnnotationResponse& res) {
    qint64 docId = 0;
    qint32 pageIdx = 0, removed = 0;
    in >> docId >> pageIdx >> res.success >> removed >> res.errorMessage;
    res.documentId = docId;
    res.pageIndex = pageIdx;
    res.removedCount = removed;
    if (removed < 0 || res.errorMessage.size() > 4096) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// SaveDocumentRequest
QDataStream& operator<<(QDataStream& out, const SaveDocumentRequest& req) {
    out << static_cast<qint64>(req.documentId)
        << req.tempFilePath
        << req.incremental;
    return out;
}

QDataStream& operator>>(QDataStream& in, SaveDocumentRequest& req) {
    qint64 docId = 0;
    in >> docId >> req.tempFilePath >> req.incremental;
    req.documentId = docId;
    if (req.tempFilePath.size() > 4096) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// SaveDocumentResponse
QDataStream& operator<<(QDataStream& out, const SaveDocumentResponse& res) {
    out << static_cast<qint64>(res.documentId)
        << res.success
        << static_cast<quint64>(res.bytesWritten)
        << res.errorMessage;
    return out;
}

QDataStream& operator>>(QDataStream& in, SaveDocumentResponse& res) {
    qint64 docId = 0;
    quint64 bytes = 0;
    in >> docId >> res.success >> bytes >> res.errorMessage;
    res.documentId = docId;
    res.bytesWritten = bytes;
    if (res.errorMessage.size() > 4096) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// OrganizePagesRequest
QDataStream& operator<<(QDataStream& out, const OrganizePagesRequest& req) {
    out << static_cast<qint64>(req.documentId)
        << static_cast<quint32>(req.pages.size());
    for (const auto& spec : req.pages) {
        out << static_cast<qint32>(spec.sourceIndex)
            << static_cast<qint32>(spec.rotationDegrees)
            << static_cast<qint32>(spec.sourceId);
    }
    out << req.allowInvalidateSignatures
        << req.allowDecrypt
        << static_cast<quint32>(req.secondaryCount);
    return out;
}

QDataStream& operator>>(QDataStream& in, OrganizePagesRequest& req) {
    qint64 docId = 0;
    quint32 count = 0;
    in >> docId >> count;
    if (in.status() != QDataStream::Ok || count > pdf::kMaxOrganizedPages) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }
    req.documentId = docId;
    req.pages.clear();
    req.pages.reserve(count);
    for (quint32 i = 0; i < count; ++i) {
        qint32 srcIdx = 0;
        qint32 rot = 0;
        qint32 srcId = 0;
        in >> srcIdx >> rot >> srcId;
        if (in.status() != QDataStream::Ok) {
            req.pages.clear();
            return in;
        }
        req.pages.push_back({srcIdx, rot, srcId});
    }
    quint32 secCount = 0;
    in >> req.allowInvalidateSignatures >> req.allowDecrypt >> secCount;
    if (in.status() != QDataStream::Ok || secCount > pdf::kMaxSecondarySources) {
        req.pages.clear();
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }
    req.secondaryCount = secCount;
    return in;
}

// OrganizePagesResponse
QDataStream& operator<<(QDataStream& out, const OrganizePagesResponse& res) {
    out << static_cast<qint64>(res.documentId)
        << res.success
        << static_cast<quint32>(res.status)
        << static_cast<quint64>(res.bytesWritten)
        << static_cast<qint32>(res.danglingOutlineCount)
        << static_cast<qint32>(res.danglingLinkCount)
        << res.catalogEntriesDropped
        << res.errorMessage
        << res.secondaryCatalogDropped
        << static_cast<quint32>(res.outputPath);
    return out;
}

QDataStream& operator>>(QDataStream& in, OrganizePagesResponse& res) {
    qint64 docId = 0;
    quint32 statusVal = 0;
    quint64 bytes = 0;
    qint32 danglingOutlines = 0;
    qint32 danglingLinks = 0;
    quint32 outputPathVal = 0;
    in >> docId >> res.success >> statusVal >> bytes
       >> danglingOutlines >> danglingLinks >> res.catalogEntriesDropped >> res.errorMessage
       >> res.secondaryCatalogDropped >> outputPathVal;
    if (in.status() != QDataStream::Ok ||
        statusVal > static_cast<quint32>(pdf::OrganizeStatus::InternalError) ||
        outputPathVal > static_cast<quint32>(pdf::OrganizeOutputPath::FreshCreate) ||
        res.errorMessage.size() > 4096) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }
    res.documentId = docId;
    res.status = static_cast<pdf::OrganizeStatus>(statusVal);
    res.bytesWritten = bytes;
    res.danglingOutlineCount = danglingOutlines;
    res.danglingLinkCount = danglingLinks;
    res.outputPath = static_cast<pdf::OrganizeOutputPath>(outputPathVal);
    return in;
}

// ListFormFieldsRequest
QDataStream& operator<<(QDataStream& out, const ListFormFieldsRequest& req) {
    out << static_cast<qint64>(req.documentId) << static_cast<qint32>(req.pageIndex);
    return out;
}

QDataStream& operator>>(QDataStream& in, ListFormFieldsRequest& req) {
    qint64 docId = 0;
    qint32 pageIdx = 0;
    in >> docId >> pageIdx;
    req.documentId = docId;
    req.pageIndex = pageIdx;
    if (pageIdx < 0) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// ListFormFieldsResponse
QDataStream& operator<<(QDataStream& out, const ListFormFieldsResponse& res) {
    out << static_cast<qint64>(res.documentId)
        << static_cast<qint32>(res.pageIndex)
        << res.success
        << res.truncated
        << static_cast<quint32>(res.fields.size());
    for (const auto& f : res.fields) {
        out << f;
    }
    return out;
}

QDataStream& operator>>(QDataStream& in, ListFormFieldsResponse& res) {
    qint64 docId = 0;
    qint32 pageIdx = 0;
    in >> docId >> pageIdx >> res.success >> res.truncated;
    res.documentId = docId;
    res.pageIndex = pageIdx;

    quint32 count = 0;
    in >> count;
    if (!validateCollection(in, count, static_cast<quint32>(kMaxFormFieldsPerPage), 32)) {
        return in;
    }
    res.fields.clear();
    res.fields.reserve(std::min<quint32>(count, 256));
    uint64_t budgetUsed = 0;
    for (quint32 i = 0; i < count; ++i) {
        FormFieldItem item;
        in >> item;
        if (in.status() != QDataStream::Ok) {
            return in;
        }
        budgetUsed += formFieldBudgetCost(item);
        if (budgetUsed > kMaxFormFieldListBytes) {
            in.setStatus(QDataStream::ReadCorruptData);
            return in;
        }
        res.fields.push_back(std::move(item));
    }
    return in;
}

// SetFormFieldTextRequest
QDataStream& operator<<(QDataStream& out, const SetFormFieldTextRequest& req) {
    out << static_cast<qint64>(req.documentId)
        << static_cast<qint32>(req.pageIndex)
        << req.fieldName
        << static_cast<qint32>(req.controlIndex)
        << req.text
        << static_cast<quint32>(req.vectorOutlines.size());
    for (const auto& e : req.vectorOutlines) {
        out << static_cast<quint8>(e.kind) << e.x << e.y;
    }
    return out;
}

QDataStream& operator>>(QDataStream& in, SetFormFieldTextRequest& req) {
    qint64 docId = 0;
    qint32 pageIdx = 0;
    qint32 controlIdx = 0;
    in >> docId >> pageIdx >> req.fieldName >> controlIdx >> req.text;
    req.documentId = docId;
    req.pageIndex = pageIdx;
    req.controlIndex = controlIdx;

    if (pageIdx < 0 || controlIdx < 0 ||
        req.fieldName.size() > static_cast<qsizetype>(kMaxFormFieldNameChars) ||
        req.text.size() > static_cast<qsizetype>(kMaxFormFieldTextCodeUnits)) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }

    quint32 outlineCount = 0;
    in >> outlineCount;
    req.vectorOutlines.clear();
    if (!validateCollection(in, outlineCount, static_cast<quint32>(kMaxTextOutlineElements), 17)) {
        return in;
    }
    req.vectorOutlines.reserve(outlineCount);
    for (quint32 i = 0; i < outlineCount; ++i) {
        quint8 kind = 0;
        AnnotationPathElement e;
        in >> kind >> e.x >> e.y;
        if (in.status() != QDataStream::Ok || kind > static_cast<quint8>(AnnotationPathElement::Kind::CurveTo)) {
            in.setStatus(QDataStream::ReadCorruptData);
            return in;
        }
        e.kind = static_cast<AnnotationPathElement::Kind>(kind);
        req.vectorOutlines.push_back(e);
    }
    if (!req.vectorOutlines.empty() && !isValidTextOutline(req.vectorOutlines)) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }
    return in;
}

// SetFormFieldTextResponse
QDataStream& operator<<(QDataStream& out, const SetFormFieldTextResponse& res) {
    out << static_cast<qint64>(res.documentId)
        << static_cast<qint32>(res.pageIndex)
        << res.fieldName
        << static_cast<qint32>(res.controlIndex)
        << res.success
        << res.errorMessage;
    return out;
}

QDataStream& operator>>(QDataStream& in, SetFormFieldTextResponse& res) {
    qint64 docId = 0;
    qint32 pageIdx = 0;
    qint32 controlIdx = 0;
    in >> docId >> pageIdx >> res.fieldName >> controlIdx >> res.success >> res.errorMessage;
    res.documentId = docId;
    res.pageIndex = pageIdx;
    res.controlIndex = controlIdx;
    if (pageIdx < 0 || controlIdx < 0 ||
        res.fieldName.size() > static_cast<qsizetype>(kMaxFormFieldNameChars) ||
        res.errorMessage.size() > 4096) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// ToggleFormFieldRequest
QDataStream& operator<<(QDataStream& out, const ToggleFormFieldRequest& req) {
    out << static_cast<qint64>(req.documentId)
        << static_cast<qint32>(req.pageIndex)
        << req.fieldName
        << static_cast<qint32>(req.controlIndex)
        << req.checked;
    return out;
}

QDataStream& operator>>(QDataStream& in, ToggleFormFieldRequest& req) {
    qint64 docId = 0;
    qint32 pageIdx = 0;
    qint32 controlIdx = 0;
    in >> docId >> pageIdx >> req.fieldName >> controlIdx >> req.checked;
    req.documentId = docId;
    req.pageIndex = pageIdx;
    req.controlIndex = controlIdx;
    if (pageIdx < 0 || controlIdx < 0 ||
        req.fieldName.size() > static_cast<qsizetype>(kMaxFormFieldNameChars)) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// ToggleFormFieldResponse
QDataStream& operator<<(QDataStream& out, const ToggleFormFieldResponse& res) {
    out << static_cast<qint64>(res.documentId)
        << static_cast<qint32>(res.pageIndex)
        << res.fieldName
        << static_cast<qint32>(res.controlIndex)
        << res.success
        << res.errorMessage;
    return out;
}

QDataStream& operator>>(QDataStream& in, ToggleFormFieldResponse& res) {
    qint64 docId = 0;
    qint32 pageIdx = 0;
    qint32 controlIdx = 0;
    in >> docId >> pageIdx >> res.fieldName >> controlIdx >> res.success >> res.errorMessage;
    res.documentId = docId;
    res.pageIndex = pageIdx;
    res.controlIndex = controlIdx;
    if (pageIdx < 0 || controlIdx < 0 ||
        res.fieldName.size() > static_cast<qsizetype>(kMaxFormFieldNameChars) ||
        res.errorMessage.size() > 4096) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// SetFormFieldChoiceRequest
QDataStream& operator<<(QDataStream& out, const SetFormFieldChoiceRequest& req) {
    out << static_cast<qint64>(req.documentId)
        << static_cast<qint32>(req.pageIndex)
        << req.fieldName
        << static_cast<qint32>(req.controlIndex)
        << static_cast<quint32>(req.selectedIndices.size());
    for (int idx : req.selectedIndices) {
        out << static_cast<qint32>(idx);
    }
    return out;
}

QDataStream& operator>>(QDataStream& in, SetFormFieldChoiceRequest& req) {
    qint64 docId = 0;
    qint32 pageIdx = 0;
    qint32 controlIdx = 0;
    in >> docId >> pageIdx >> req.fieldName >> controlIdx;
    req.documentId = docId;
    req.pageIndex = pageIdx;
    req.controlIndex = controlIdx;

    if (pageIdx < 0 || controlIdx < 0 ||
        req.fieldName.size() > static_cast<qsizetype>(kMaxFormFieldNameChars)) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }

    quint32 count = 0;
    in >> count;
    req.selectedIndices.clear();
    if (!validateCollection(in, count, static_cast<quint32>(kMaxFormFieldOptions), 4)) {
        return in;
    }
    req.selectedIndices.reserve(count);
    std::unordered_set<int> seen;
    for (quint32 i = 0; i < count; ++i) {
        qint32 idx = 0;
        in >> idx;
        if (in.status() != QDataStream::Ok || idx < 0 || !seen.insert(idx).second) {
            in.setStatus(QDataStream::ReadCorruptData);
            return in;
        }
        req.selectedIndices.push_back(idx);
    }
    return in;
}

// SetFormFieldChoiceResponse
QDataStream& operator<<(QDataStream& out, const SetFormFieldChoiceResponse& res) {
    out << static_cast<qint64>(res.documentId)
        << static_cast<qint32>(res.pageIndex)
        << res.fieldName
        << static_cast<qint32>(res.controlIndex)
        << res.success
        << res.errorMessage;
    return out;
}

QDataStream& operator>>(QDataStream& in, SetFormFieldChoiceResponse& res) {
    qint64 docId = 0;
    qint32 pageIdx = 0;
    qint32 controlIdx = 0;
    in >> docId >> pageIdx >> res.fieldName >> controlIdx >> res.success >> res.errorMessage;
    res.documentId = docId;
    res.pageIndex = pageIdx;
    res.controlIndex = controlIdx;
    if (pageIdx < 0 || controlIdx < 0 ||
        res.fieldName.size() > static_cast<qsizetype>(kMaxFormFieldNameChars) ||
        res.errorMessage.size() > 4096) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// SetPageGeometryRequest
QDataStream& operator<<(QDataStream& out, const SetPageGeometryRequest& req) {
    out << static_cast<qint64>(req.documentId)
        << static_cast<qint32>(req.pageIndex)
        << static_cast<quint32>(req.action)
        << static_cast<qint32>(req.rotationDegrees)
        << req.cropBox.left << req.cropBox.bottom
        << req.cropBox.right << req.cropBox.top;
    return out;
}

QDataStream& operator>>(QDataStream& in, SetPageGeometryRequest& req) {
    qint64 documentId = 0;
    qint32 pageIndex = 0;
    quint32 action = 0;
    qint32 rotation = 0;
    in >> documentId >> pageIndex >> action >> rotation
       >> req.cropBox.left >> req.cropBox.bottom
       >> req.cropBox.right >> req.cropBox.top;
    req.documentId = documentId;
    req.pageIndex = pageIndex;
    req.rotationDegrees = rotation;
    if (action > static_cast<quint32>(SetPageGeometryAction::Resolve)) {
        in.setStatus(QDataStream::ReadCorruptData);
        return in;
    }
    req.action = static_cast<SetPageGeometryAction>(action);
    if (pageIndex < 0 || !std::isfinite(req.cropBox.left) ||
        !std::isfinite(req.cropBox.bottom) || !std::isfinite(req.cropBox.right) ||
        !std::isfinite(req.cropBox.top)) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// SetPageGeometryResponse
QDataStream& operator<<(QDataStream& out, const SetPageGeometryResponse& res) {
    out << static_cast<qint64>(res.documentId)
        << static_cast<qint32>(res.pageIndex)
        << res.success << res.errorMessage;
    writePageGeometry(out, res.geometry);
    return out;
}

QDataStream& operator>>(QDataStream& in, SetPageGeometryResponse& res) {
    qint64 documentId = 0;
    qint32 pageIndex = 0;
    in >> documentId >> pageIndex >> res.success >> res.errorMessage;
    res.documentId = documentId;
    res.pageIndex = pageIndex;
    if (!readPageGeometry(in, res.geometry) || pageIndex < -1 ||
        (res.success && pageIndex < 0) || res.errorMessage.size() > 4096 ||
        (res.success && !res.geometry.isValid())) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

namespace {

bool writeBoundedUtf8(QDataStream& out, const std::string& s, size_t maxBytes) {
    if (s.size() > maxBytes) {
        out.setStatus(QDataStream::WriteFailed);
        return false;
    }
    out << static_cast<quint32>(s.size());
    if (!s.empty()) {
        const int written = out.writeRawData(s.data(), static_cast<int>(s.size()));
        if (written != static_cast<int>(s.size())) {
            out.setStatus(QDataStream::WriteFailed);
            return false;
        }
    }
    return out.status() == QDataStream::Ok;
}

bool readBoundedUtf8(QDataStream& in, std::string& out, size_t maxBytes) {
    out.clear();
    quint32 len = 0;
    in >> len;
    if (in.status() != QDataStream::Ok || len > maxBytes) {
        in.setStatus(QDataStream::ReadCorruptData);
        return false;
    }
    if (len == 0) {
        return true;
    }
    if (in.device() && in.device()->bytesAvailable() < static_cast<qint64>(len)) {
        in.setStatus(QDataStream::ReadCorruptData);
        return false;
    }
    out.resize(len);
    const int got = in.readRawData(out.data(), static_cast<int>(len));
    if (got != static_cast<int>(len)) {
        out.clear();
        in.setStatus(QDataStream::ReadCorruptData);
        return false;
    }
    return true;
}

bool isValidSignatureInfoResponse(const SignatureInfoResponse& res) noexcept {
    if (res.totalCount < 0 || res.signatures.size() > pdf::kMaxSignatureMetadataEntries ||
        res.errorMessage.size() > 4096) {
        return false;
    }
    if (static_cast<uint64_t>(res.signatures.size()) > static_cast<uint64_t>(res.totalCount)) {
        return false;
    }
    if (res.success) {
        if (res.documentId <= 0) {
            return false;
        }
        const size_t expectedCount =
            std::min<size_t>(static_cast<size_t>(res.totalCount), pdf::kMaxSignatureMetadataEntries);
        if (res.signatures.size() != expectedCount) {
            return false;
        }
        for (size_t i = 0; i < res.signatures.size(); ++i) {
            if (res.signatures[i].index != static_cast<int>(i) ||
                !res.signatures[i].isValidForWire()) {
                return false;
            }
        }
    } else {
        if (res.totalCount != 0 || !res.signatures.empty()) {
            return false;
        }
    }
    return true;
}

}  // namespace

// SignatureInfoRequest
QDataStream& operator<<(QDataStream& out, const SignatureInfoRequest& req) {
    if (req.documentId <= 0) {
        out.setStatus(QDataStream::WriteFailed);
        return out;
    }
    out << static_cast<qint64>(req.documentId);
    return out;
}

QDataStream& operator>>(QDataStream& in, SignatureInfoRequest& req) {
    qint64 documentId = 0;
    in >> documentId;
    req.documentId = documentId;
    if (in.status() != QDataStream::Ok || documentId <= 0) {
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

// SignatureInfoResponse
QDataStream& operator<<(QDataStream& out, const SignatureInfoResponse& res) {
    if (!isValidSignatureInfoResponse(res)) {
        out.setStatus(QDataStream::WriteFailed);
        return out;
    }
    out << static_cast<qint64>(res.documentId)
        << res.success
        << static_cast<qint32>(res.totalCount)
        << res.errorMessage
        << static_cast<quint32>(res.signatures.size());
    for (const auto& sig : res.signatures) {
        out << sig;
        if (out.status() != QDataStream::Ok) {
            return out;
        }
    }
    return out;
}

QDataStream& operator>>(QDataStream& in, SignatureInfoResponse& res) {
    qint64 documentId = 0;
    qint32 totalCount = 0;
    in >> documentId >> res.success >> totalCount >> res.errorMessage;
    res.documentId = documentId;
    res.totalCount = totalCount;

    quint32 entryCount = 0;
    in >> entryCount;
    res.signatures.clear();
    if (in.status() != QDataStream::Ok || totalCount < 0 || res.errorMessage.size() > 4096 ||
        !validateCollection(in, entryCount, static_cast<quint32>(pdf::kMaxSignatureMetadataEntries), 16)) {
        if (in.status() == QDataStream::Ok) {
            in.setStatus(QDataStream::ReadCorruptData);
        }
        return in;
    }
    res.signatures.reserve(entryCount);
    for (quint32 i = 0; i < entryCount; ++i) {
        pdf::SignatureMetadata meta;
        in >> meta;
        if (in.status() != QDataStream::Ok) {
            return in;
        }
        res.signatures.push_back(std::move(meta));
    }
    if (!isValidSignatureInfoResponse(res)) {
        res.signatures.clear();
        in.setStatus(QDataStream::ReadCorruptData);
    }
    return in;
}

} // namespace pdf::ipc

namespace pdf {

QDataStream& operator<<(QDataStream& out, const SignatureMetadata& meta) {
    if (!meta.isValidForWire()) {
        out.setStatus(QDataStream::WriteFailed);
        return out;
    }
    out << static_cast<qint32>(meta.index)
        << meta.hasValidByteRange
        << static_cast<qint64>(meta.byteRange[0])
        << static_cast<qint64>(meta.byteRange[1])
        << static_cast<qint64>(meta.byteRange[2])
        << static_cast<qint64>(meta.byteRange[3])
        << static_cast<quint32>(meta.docMdpPermission);
    if (!pdf::ipc::writeBoundedUtf8(out, meta.subFilter, kMaxSignatureSubFilterBytes) ||
        !pdf::ipc::writeBoundedUtf8(out, meta.reason, kMaxSignatureReasonBytes) ||
        !pdf::ipc::writeBoundedUtf8(out, meta.claimedTime, kMaxSignatureTimeBytes)) {
        return out;
    }
    return out;
}

QDataStream& operator>>(QDataStream& in, SignatureMetadata& meta) {
    meta = SignatureMetadata{};
    qint32 idx = 0;
    qint64 br0 = 0, br1 = 0, br2 = 0, br3 = 0;
    quint32 docMdp = 0;
    in >> idx >> meta.hasValidByteRange >> br0 >> br1 >> br2 >> br3 >> docMdp;
    meta.index = idx;
    meta.byteRange = {br0, br1, br2, br3};
    meta.docMdpPermission = docMdp;
    if (in.status() != QDataStream::Ok ||
        !pdf::ipc::readBoundedUtf8(in, meta.subFilter, kMaxSignatureSubFilterBytes) ||
        !pdf::ipc::readBoundedUtf8(in, meta.reason, kMaxSignatureReasonBytes) ||
        !pdf::ipc::readBoundedUtf8(in, meta.claimedTime, kMaxSignatureTimeBytes) ||
        !meta.isValidForWire()) {
        if (in.status() == QDataStream::Ok) {
            in.setStatus(QDataStream::ReadCorruptData);
        }
    }
    return in;
}

} // namespace pdf

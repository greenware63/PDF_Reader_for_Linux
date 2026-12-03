#include "PdfiumPage.h"
#include "PdfiumMutex.h"
#include "layout/DocumentLayout.h"
#include <fpdf_text.h>
#include <fpdf_annot.h>
#include <fpdf_edit.h>
#include <fpdf_transformpage.h>
#include <fpdf_doc.h>
#include <fpdf_attachment.h>
#include <fpdf_flatten.h>
#include <vector>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_set>
#include <iostream>
#include <QHash>
#include <QRegularExpression>

namespace pdf {

static std::atomic<bool> s_simulateGetTextFailureForTesting{false};
static std::atomic<bool> s_forceAppearanceVerificationFailureForTesting{false};

void PdfiumPage::setSimulateGetTextFailureForTesting(bool simulate) noexcept {
    s_simulateGetTextFailureForTesting.store(simulate);
}

void PdfiumPage::setForceAppearanceVerificationFailureForTesting(bool force) noexcept {
    s_forceAppearanceVerificationFailureForTesting.store(force);
}

// Safety bounds applied ONLY to whole-page renders to prevent bad_alloc / OOM
static constexpr int MAX_WHOLE_PAGE_DIM = 8192;
static constexpr int64_t MAX_WHOLE_PAGE_PIXELS = 16 * 1024 * 1024; // 16 MP max per single buffer (~64 MB)

// Safety bounds on individual tile requests
static constexpr int MAX_TILE_DIM = 4096;
static constexpr int64_t MAX_TILE_PIXELS = 16 * 1024 * 1024;

// Caller holds the PDFium mutex. Whether a Square/Circle paints its interior, i.e. whether a click inside it should
// select it. PDFium builds an appearance stream for every shape that lacks one as soon as the page is loaded, and
// from then on FPDFAnnot_GetColor refuses to report /IC (it only answers for annotations without an /AP), so the
// appearance itself is inspected: any path object that is filled makes the shape filled. That also covers shapes
// whose own appearance (made by another application) fills the inside.
static bool shapePaintsInterior(FPDF_ANNOTATION annot) {
    // /CA 0 makes the whole annotation invisible, so there is no visible fill to click on either.
    float opacity = 1.0f;
    if (FPDFAnnot_GetNumberValue(annot, "CA", &opacity) && opacity <= 0.0f) {
        return false;
    }

    constexpr int kMaxObjectsInspected = 64;
    const int objectCount = FPDFAnnot_GetObjectCount(annot);
    for (int i = 0; i < objectCount && i < kMaxObjectsInspected; ++i) {
        FPDF_PAGEOBJECT object = FPDFAnnot_GetObject(annot, i);
        int fillMode = FPDF_FILLMODE_NONE;
        FPDF_BOOL stroke = false;
        if (object && FPDFPageObj_GetType(object) == FPDF_PAGEOBJ_PATH &&
            FPDFPath_GetDrawMode(object, &fillMode, &stroke) && fillMode != FPDF_FILLMODE_NONE) {
            return true;
        }
    }
    if (objectCount > 0) {
        return false;   // it has an appearance and that appearance draws no fill
    }

    // No appearance at all (the page was loaded without a form environment): /IC is still readable.
    unsigned int r = 0, g = 0, b = 0, a = 0;
    return FPDFAnnot_HasKey(annot, "IC") &&
           FPDFAnnot_GetColor(annot, FPDFANNOT_COLORTYPE_InteriorColor, &r, &g, &b, &a) && a > 0;
}

// PDFium draws a FreeText box's text itself with the built-in Helvetica when no appearance is supplied. That font
// holds Latin-1 only and PDFium puts the whole text on one line: any other character is silently left out and line
// breaks vanish. Such a box is refused instead of being created with text missing; the UI supplies the text as glyph
// outlines and never takes this path.
static bool drawableByBuiltInFont(const QString& text) {
    for (const QChar ch : text) {
        const char16_t u = ch.unicode();
        if (u > 0xFF || (u < 0x20 && u != u'\t') || (u >= 0x7F && u < 0xA0)) {
            return false;
        }
    }
    return true;
}

// A number for a PDF content stream: fixed point with up to three decimals, no exponent, no trailing zeros.
static QByteArray pdfNumber(double v) {
    QByteArray s = QByteArray::number(v, 'f', 3);
    if (s.contains('.')) {
        while (s.endsWith('0')) {
            s.chop(1);
        }
        if (s.endsWith('.')) {
            s.chop(1);
        }
    }
    return (s == "-0") ? QByteArray("0") : s;
}

// Content stream of the appearance of a FreeText box whose text is given as filled glyph outlines. The form's
// /BBox is the annotation's /Rect, so the outline's page coordinates are used as they are. Glyph outlines are
// designed for the non-zero winding rule: contours that overlap must not cut holes into each other.
static QByteArray freeTextAppearanceContent(const AnnotationItem& item, double r, double g, double b) {
    QByteArray out;
    out.reserve(static_cast<qsizetype>(item.textOutline.size()) * 14 + 128);
    out += "q\n";
    const QByteArray color = pdfNumber(r) + ' ' + pdfNumber(g) + ' ' + pdfNumber(b);
    if (item.borderWidth > 0.0 && item.borderWidth <= 100.0 && std::isfinite(item.borderWidth)) {
        // The frame is stroked inside the box: half the line width in from every edge.
        const double half = item.borderWidth / 2.0;
        const double w = (item.right - item.left) - item.borderWidth;
        const double h = (item.top - item.bottom) - item.borderWidth;
        if (w > 0.0 && h > 0.0) {
            out += color + " RG " + pdfNumber(item.borderWidth) + " w " + pdfNumber(item.left + half) + ' ' +
                   pdfNumber(item.bottom + half) + ' ' + pdfNumber(w) + ' ' + pdfNumber(h) + " re S\n";
        }
    }
    out += color + " rg\n";
    const auto& path = item.textOutline;
    for (size_t i = 0; i < path.size();) {
        const auto& e = path[i];
        if (e.kind == AnnotationPathElement::Kind::CurveTo) {
            // isValidTextOutline() guarantees that three elements follow.
            out += pdfNumber(path[i].x) + ' ' + pdfNumber(path[i].y) + ' ' + pdfNumber(path[i + 1].x) + ' ' +
                   pdfNumber(path[i + 1].y) + ' ' + pdfNumber(path[i + 2].x) + ' ' + pdfNumber(path[i + 2].y) + " c\n";
            i += 3;
        } else {
            out += pdfNumber(e.x) + ' ' + pdfNumber(e.y) +
                   (e.kind == AnnotationPathElement::Kind::MoveTo ? " m\n" : " l\n");
            ++i;
        }
    }
    out += "f\nQ\n";
    return out;
}

static QByteArray formFieldAppearanceContent(const std::vector<AnnotationPathElement>& path,
                                             double r, double g, double b,
                                             const FS_RECTF& rect) {
    QByteArray out;
    out.reserve(static_cast<qsizetype>(path.size()) * 14 + 128);
    out += "q\n";
    const double minX = std::min(rect.left, rect.right);
    const double minY = std::min(rect.bottom, rect.top);
    const double w = std::abs(rect.right - rect.left);
    const double h = std::abs(rect.top - rect.bottom);
    if (w > 0.0 && h > 0.0) {
        out += pdfNumber(minX) + ' ' + pdfNumber(minY) + ' ' +
               pdfNumber(w) + ' ' + pdfNumber(h) + " re W n\n";
    }
    const QByteArray color = pdfNumber(r) + ' ' + pdfNumber(g) + ' ' + pdfNumber(b);
    out += color + " rg\n";
    for (size_t i = 0; i < path.size();) {
        const auto& e = path[i];
        if (e.kind == AnnotationPathElement::Kind::CurveTo) {
            out += pdfNumber(path[i].x) + ' ' + pdfNumber(path[i].y) + ' ' + pdfNumber(path[i + 1].x) + ' ' +
                   pdfNumber(path[i + 1].y) + ' ' + pdfNumber(path[i + 2].x) + ' ' + pdfNumber(path[i + 2].y) + " c\n";
            i += 3;
        } else {
            out += pdfNumber(e.x) + ' ' + pdfNumber(e.y) +
                   (e.kind == AnnotationPathElement::Kind::MoveTo ? " m\n" : " l\n");
            ++i;
        }
    }
    out += "f\nQ\n";
    return out;
}

PdfiumPage::PdfiumPage(DocumentHandle doc, int pageIndex, std::shared_ptr<FormEnv> form)
    : m_doc(std::move(doc)), m_form(std::move(form)), m_pageIndex(pageIndex) {
    if (m_doc) {
        std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
        m_page = FPDF_LoadPage(m_doc.get(), pageIndex);
        if (m_page && m_form && m_form->handle) {
            FORM_OnAfterLoadPage(m_page, m_form->handle);
        }
        if (m_page) {
            FS_RECTF visible{};
            float mediaLeft = 0.0f, mediaBottom = 0.0f, mediaRight = 0.0f, mediaTop = 0.0f;
            if (FPDF_GetPageBoundingBox(m_page, &visible) &&
                FPDFPage_GetMediaBox(m_page, &mediaLeft, &mediaBottom, &mediaRight, &mediaTop)) {
                m_geometry.left = visible.left;
                m_geometry.bottom = visible.bottom;
                m_geometry.right = visible.right;
                m_geometry.top = visible.top;
                m_geometry.mediaLeft = mediaLeft;
                m_geometry.mediaBottom = mediaBottom;
                m_geometry.mediaRight = mediaRight;
                m_geometry.mediaTop = mediaTop;
                m_geometry.rotation = FPDFPage_GetRotation(m_page);
            }
            if (m_geometry.isValid()) {
                m_width = m_geometry.displayWidthPoints();
                m_height = m_geometry.displayHeightPoints();
            } else {
                const auto placeholder = placeholderPageGeometry(
                    FPDF_GetPageWidthF(m_page), FPDF_GetPageHeightF(m_page));
                m_width = placeholder.displayWidthPoints();
                m_height = placeholder.displayHeightPoints();
            }
        }
    }
}

PdfiumPage::~PdfiumPage() {
    if (m_page) {
        std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
        if (m_form && m_form->handle) {
            FORM_OnBeforeClosePage(m_page, m_form->handle);
        }
        FPDF_ClosePage(m_page);
        m_page = nullptr;
    }
}

// Caller holds the PDFium mutex. Draws widget (form field) appearances on top of the page render, using exactly
// the same placement/rotation/flags as the FPDF_RenderPageBitmap call it follows.
void PdfiumPage::drawFormFields(FPDF_BITMAP bitmap, int startX, int startY, int sizeX, int sizeY, int rotate, int flags) {
    if (m_form && m_form->handle) {
        FPDF_FFLDraw(m_form->handle, bitmap, m_page, startX, startY, sizeX, sizeY, rotate, flags);
    }
}

void PdfiumPage::getPixelDimensions(double scale, double devicePixelRatio, int& outWidth, int& outHeight) const {
    // Single canonical calculation shared with DocumentLayout
    layout::computePagePixelDimensions(m_width, m_height, scale, devicePixelRatio, outWidth, outHeight);
}

PixelBuffer PdfiumPage::renderTile(const PixelRect& rect, double scale, double devicePixelRatio, int rotation) {
    if (!m_page || m_width <= 0.0 || m_height <= 0.0 || !rect.isValid()) {
        return {};
    }

    // Guard requested tile dimensions against oversized requests
    if (rect.width > MAX_TILE_DIM || rect.height > MAX_TILE_DIM ||
        (static_cast<int64_t>(rect.width) * rect.height > MAX_TILE_PIXELS)) {
        return {};
    }

    const int rot = (rotation % 360 + 360) % 360;
    int pdfiumRotate = 0;
    if (rot == 90) pdfiumRotate = 1;
    else if (rot == 180) pdfiumRotate = 2;
    else if (rot == 270) pdfiumRotate = 3;

    int unrotatedW = 0;
    int unrotatedH = 0;
    getPixelDimensions(scale, devicePixelRatio, unrotatedW, unrotatedH);

    const int fullPageW = (pdfiumRotate == 1 || pdfiumRotate == 3) ? unrotatedH : unrotatedW;
    const int fullPageH = (pdfiumRotate == 1 || pdfiumRotate == 3) ? unrotatedW : unrotatedH;

    // Intersect requested rect with valid page pixel coordinates
    int x0 = std::clamp(rect.x, 0, fullPageW);
    int y0 = std::clamp(rect.y, 0, fullPageH);
    int x1 = std::clamp(rect.x + rect.width, 0, fullPageW);
    int y1 = std::clamp(rect.y + rect.height, 0, fullPageH);

    int tileW = x1 - x0;
    int tileH = y1 - y0;

    if (tileW <= 0 || tileH <= 0) {
        return {};
    }

    if (tileW > MAX_TILE_DIM || tileH > MAX_TILE_DIM || (static_cast<int64_t>(tileW) * tileH > MAX_TILE_PIXELS)) {
        return {};
    }

    PixelBuffer buffer = PixelBuffer::allocate(tileW, tileH, PixelFormat::BGRX8888);
    if (!buffer.isValid()) {
        return {};
    }

    // Pre-fill with opaque white (0xFFFFFFFF in 32-bit little-endian)
    std::memset(buffer.data(), 0xFF, buffer.sizeBytes());

    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    FPDF_BITMAP bitmap = FPDFBitmap_CreateEx(
        tileW,
        tileH,
        FPDFBitmap_BGRx,
        buffer.data(),
        buffer.stride()
    );

    if (!bitmap) {
        return {};
    }

    // Offset origin by (-x0, -y0) so the tile region aligns at (0, 0) in the bitmap.
    // Drop FPDF_LCD_TEXT to avoid sub-pixel color fringing on scaled tiles.
    const int flags = FPDF_ANNOT;
    FPDF_RenderPageBitmap(
        bitmap,
        m_page,
        -x0,
        -y0,
        fullPageW,
        fullPageH,
        pdfiumRotate,
        flags
    );
    drawFormFields(bitmap, -x0, -y0, fullPageW, fullPageH, pdfiumRotate, flags);

    FPDFBitmap_Destroy(bitmap);
    return buffer;
}

PixelBuffer PdfiumPage::renderWholePage(double scale, double devicePixelRatio, int rotation) {
    if (!m_page || m_width <= 0.0 || m_height <= 0.0) {
        return {};
    }

    const int rot = (rotation % 360 + 360) % 360;
    int pdfiumRotate = 0;
    if (rot == 90) pdfiumRotate = 1;
    else if (rot == 180) pdfiumRotate = 2;
    else if (rot == 270) pdfiumRotate = 3;

    int unrotatedW = 0;
    int unrotatedH = 0;
    getPixelDimensions(scale, devicePixelRatio, unrotatedW, unrotatedH);

    int pixelW = (pdfiumRotate == 1 || pdfiumRotate == 3) ? unrotatedH : unrotatedW;
    int pixelH = (pdfiumRotate == 1 || pdfiumRotate == 3) ? unrotatedW : unrotatedH;

    // Apply safety caps ONLY to single-buffer whole-page renders
    int64_t totalPixels = static_cast<int64_t>(pixelW) * pixelH;
    if (pixelW > MAX_WHOLE_PAGE_DIM || pixelH > MAX_WHOLE_PAGE_DIM || totalPixels > MAX_WHOLE_PAGE_PIXELS) {
        double factorW = (pixelW > MAX_WHOLE_PAGE_DIM) ? static_cast<double>(MAX_WHOLE_PAGE_DIM) / static_cast<double>(pixelW) : 1.0;
        double factorH = (pixelH > MAX_WHOLE_PAGE_DIM) ? static_cast<double>(MAX_WHOLE_PAGE_DIM) / static_cast<double>(pixelH) : 1.0;
        double factorTotal = (totalPixels > MAX_WHOLE_PAGE_PIXELS) ? std::sqrt(static_cast<double>(MAX_WHOLE_PAGE_PIXELS) / static_cast<double>(totalPixels)) : 1.0;
        double factor = std::min({factorW, factorH, factorTotal});

        pixelW = std::max(1, static_cast<int>(std::floor(pixelW * factor)));
        pixelH = std::max(1, static_cast<int>(std::floor(pixelH * factor)));
        if (pixelW > MAX_WHOLE_PAGE_DIM) pixelW = MAX_WHOLE_PAGE_DIM;
        if (pixelH > MAX_WHOLE_PAGE_DIM) pixelH = MAX_WHOLE_PAGE_DIM;
        while (static_cast<int64_t>(pixelW) * pixelH > MAX_WHOLE_PAGE_PIXELS && pixelW > 1 && pixelH > 1) {
            if (pixelW >= pixelH) --pixelW;
            else --pixelH;
        }
    }

    PixelBuffer buffer = PixelBuffer::allocate(pixelW, pixelH, PixelFormat::BGRX8888);
    if (!buffer.isValid()) {
        return {};
    }

    std::memset(buffer.data(), 0xFF, buffer.sizeBytes());

    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    FPDF_BITMAP bitmap = FPDFBitmap_CreateEx(
        pixelW,
        pixelH,
        FPDFBitmap_BGRx,
        buffer.data(),
        buffer.stride()
    );

    if (!bitmap) {
        return {};
    }

    const int flags = FPDF_ANNOT;
    FPDF_RenderPageBitmap(bitmap, m_page, 0, 0, pixelW, pixelH, pdfiumRotate, flags);
    drawFormFields(bitmap, 0, 0, pixelW, pixelH, pdfiumRotate, flags);

    FPDFBitmap_Destroy(bitmap);
    return buffer;
}

PixelBuffer PdfiumPage::renderThumbnail(int targetWidth, int rotation) {
    if (!m_page || m_width <= 0.0 || m_height <= 0.0 || targetWidth <= 0) {
        return {};
    }

    const int normalizedRotate = ((rotation % 360) + 360) % 360;
    const bool swapDimensions = (normalizedRotate == 90 || normalizedRotate == 270);
    const double dispW = swapDimensions ? m_height : m_width;
    const double dispH = swapDimensions ? m_width : m_height;

    const int targetW = std::clamp(targetWidth, 16, 1024);
    const double scale = static_cast<double>(targetW) / dispW;
    const double scaledHeight = dispH * scale;
    constexpr int MAX_THUMBNAIL_DIM = 2048;
    constexpr int64_t MAX_THUMBNAIL_PIXELS = 4 * 1024 * 1024;
    if (!std::isfinite(scaledHeight) || scaledHeight <= 0.0 ||
        scaledHeight > MAX_THUMBNAIL_DIM ||
        static_cast<int64_t>(targetW) * static_cast<int64_t>(std::ceil(scaledHeight)) > MAX_THUMBNAIL_PIXELS) {
        return {};
    }
    const int targetH = std::max(1, static_cast<int>(std::round(scaledHeight)));

    PixelBuffer buffer = PixelBuffer::allocate(targetW, targetH, PixelFormat::BGRX8888);
    if (!buffer.isValid()) {
        return {};
    }

    std::memset(buffer.data(), 0xFF, buffer.sizeBytes());

    int pdfiumRotate = 0;
    switch (normalizedRotate) {
        case 90:  pdfiumRotate = 1; break;
        case 180: pdfiumRotate = 2; break;
        case 270: pdfiumRotate = 3; break;
        default:  pdfiumRotate = 0; break;
    }

    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
    FPDF_BITMAP bitmap = FPDFBitmap_CreateEx(
        targetW,
        targetH,
        FPDFBitmap_BGRx,
        buffer.data(),
        buffer.stride()
    );

    if (!bitmap) {
        return {};
    }

    FPDF_RenderPageBitmap(bitmap, m_page, 0, 0, targetW, targetH, pdfiumRotate, FPDF_ANNOT);
    drawFormFields(bitmap, 0, 0, targetW, targetH, pdfiumRotate, FPDF_ANNOT);
    FPDFBitmap_Destroy(bitmap);
    return buffer;
}

PageText PdfiumPage::extractText() {
    PageText result;
    result.pageIndex = m_pageIndex;
    result.widthPoints = m_width;
    result.heightPoints = m_height;

    if (!m_page) {
        return result;
    }

    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    FPDF_TEXTPAGE textPage = FPDFText_LoadPage(m_page);
    if (!textPage) {
        return result;
    }

    const int count = FPDFText_CountChars(textPage);
    if (count <= 0) {
        FPDFText_ClosePage(textPage);
        return result;
    }

    result.chars.reserve(count);

    std::vector<unsigned short> buffer(count * 2 + 1, 0);
    int extracted = s_simulateGetTextFailureForTesting.load() ? 0 : FPDFText_GetText(textPage, 0, count, buffer.data());
    if (extracted > 1) {
        result.text.assign(reinterpret_cast<const char16_t*>(buffer.data()), extracted - 1);
    }

    auto userRectToTopDown = [&](double l, double r, double b, double t, PageCharBox& out) -> bool {
        out.userSpaceLeft = static_cast<float>(std::min(l, r));
        out.userSpaceRight = static_cast<float>(std::max(l, r));
        out.userSpaceBottom = static_cast<float>(std::min(b, t));
        out.userSpaceTop = static_cast<float>(std::max(b, t));
        out.hasUserSpaceBox = out.userSpaceRight > out.userSpaceLeft && out.userSpaceTop > out.userSpaceBottom;
        PageRect display;
        if (!userToDisplay(m_geometry, PageRect{out.userSpaceLeft, out.userSpaceBottom,
                                                 out.userSpaceRight, out.userSpaceTop}, display)) {
            return false;
        }
        out.left = display.left;
        out.right = display.right;
        out.top = display.top;
        out.bottom = display.bottom;
        return out.isValid();
    };

    for (int i = 0; i < count; ++i) {
        unsigned int u = FPDFText_GetUnicode(textPage, i);
        PageCharBox box;
        box.unicode = u;
        double left = 0.0, right = 0.0, bottom = 0.0, top = 0.0;
        if (FPDFText_GetCharBox(textPage, i, &left, &right, &bottom, &top)) {
            if (std::abs(top - bottom) < 1e-4) {
                FS_RECTF looseRect{};
                if (FPDFText_GetLooseCharBox(textPage, i, &looseRect) && std::abs(looseRect.top - looseRect.bottom) >= 1e-4) {
                    bottom = looseRect.bottom;
                    top = looseRect.top;
                } else {
                    double fontSize = FPDFText_GetFontSize(textPage, i);
                    if (fontSize <= 0.0) fontSize = 12.0;
                    top = bottom + fontSize * 0.8;
                    bottom = bottom - fontSize * 0.2;
                }
            }
            userRectToTopDown(left, right, bottom, top, box);
        }

        // If this character is a high surrogate and the following character is a low surrogate,
        // merge them into a single 32-bit Unicode code point so that selection indexes match glyphs.
        if (u >= 0xD800 && u <= 0xDBFF && (i + 1) < count) {
            unsigned int nextU = FPDFText_GetUnicode(textPage, i + 1);
            if (nextU >= 0xDC00 && nextU <= 0xDFFF) {
                box.unicode = 0x10000 + ((u - 0xD800) << 10) + (nextU - 0xDC00);
                double l2 = 0.0, r2 = 0.0, b2 = 0.0, t2 = 0.0;
                PageCharBox low;
                if (FPDFText_GetCharBox(textPage, i + 1, &l2, &r2, &b2, &t2)) {
                    if (std::abs(t2 - b2) < 1e-4) {
                        FS_RECTF looseRect{};
                        if (FPDFText_GetLooseCharBox(textPage, i + 1, &looseRect) && std::abs(looseRect.top - looseRect.bottom) >= 1e-4) {
                            b2 = looseRect.bottom;
                            t2 = looseRect.top;
                        }
                    }
                    if (userRectToTopDown(l2, r2, b2, t2, low)) {
                        box.left = std::min(box.left, low.left);
                        box.right = std::max(box.right, low.right);
                        box.top = std::min(box.top, low.top);
                        box.bottom = std::max(box.bottom, low.bottom);
                        if (low.hasUserSpaceBox) {
                            if (box.hasUserSpaceBox) {
                                box.userSpaceLeft = std::min(box.userSpaceLeft, low.userSpaceLeft);
                                box.userSpaceRight = std::max(box.userSpaceRight, low.userSpaceRight);
                                box.userSpaceBottom = std::min(box.userSpaceBottom, low.userSpaceBottom);
                                box.userSpaceTop = std::max(box.userSpaceTop, low.userSpaceTop);
                            } else {
                                box.userSpaceLeft = low.userSpaceLeft;
                                box.userSpaceRight = low.userSpaceRight;
                                box.userSpaceBottom = low.userSpaceBottom;
                                box.userSpaceTop = low.userSpaceTop;
                                box.hasUserSpaceBox = true;
                            }
                        }
                    }
                }
                ++i; // consume low surrogate
            }
        }

        result.chars.push_back(box);
    }

    // Spaces (and similar glyphs) come back from PDFium with a zero-thickness box: zero height on
    // horizontal text, zero width on text rotated by 90/270 degrees. Give them the extent of the nearest
    // neighbouring glyph across the line so word gaps can be hit-tested and highlighted like any other
    // character.
    for (size_t i = 0; i < result.chars.size(); ++i) {
        auto& c = result.chars[i];
        if (c.isValid()) {
            continue;
        }
        const bool flatVertically = c.right > c.left && !(c.bottom > c.top);
        const bool flatHorizontally = c.bottom > c.top && !(c.right > c.left);
        if (!flatVertically && !flatHorizontally) {
            continue; // no geometry at all (e.g. generated line break): leave as is
        }
        const PageCharBox* donor = nullptr;
        if (i > 0 && result.chars[i - 1].isValid()) {
            donor = &result.chars[i - 1];
        } else if (i + 1 < result.chars.size() && result.chars[i + 1].isValid()) {
            donor = &result.chars[i + 1];
        }
        if (!donor) {
            if (flatVertically) {
                double fontSize = FPDFText_GetFontSize(textPage, static_cast<int>(i));
                if (fontSize <= 0.0) fontSize = 12.0;
                c.bottom = c.top + fontSize;
            }
            continue;
        }
        if (flatVertically) {
            c.top = donor->top;
            c.bottom = donor->bottom;
        } else {
            c.left = donor->left;
            c.right = donor->right;
        }
    }

    if (result.text.empty() && !result.chars.empty()) {
        result.text.reserve(result.chars.size() * 2);
        for (const auto& ch : result.chars) {
            char32_t cp = ch.unicode;
            if (cp == 0) {
                continue;
            }
            if (cp <= 0xFFFF) {
                result.text.push_back(static_cast<char16_t>(cp));
            } else if (cp <= 0x10FFFF) {
                cp -= 0x10000;
                result.text.push_back(static_cast<char16_t>(0xD800 + ((cp >> 10) & 0x3FF)));
                result.text.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
            }
        }
    }

    FPDFText_ClosePage(textPage);
    return result;
}


std::vector<AnnotationItem> PdfiumPage::listAnnotations(bool* truncated) {
    bool clippedAny = false;
    uint64_t budgetUsed = 0;
    struct TruncGuard {
        bool* out; const bool& flag;
        ~TruncGuard() { if (out) *out = flag; }
    } truncGuard{truncated, clippedAny};
    if (!m_page) {
        return {};
    }

    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    int annotCount = FPDFPage_GetAnnotCount(m_page);
    if (annotCount <= 0) {
        return {};
    }
    // Hard bound against hostile-PDF resource exhaustion (RFC §6: reply <= 10 000 items)
    if (annotCount > 10000) {
        annotCount = 10000;
        clippedAny = true;
    }

    std::vector<AnnotationItem> result;
    result.reserve(static_cast<size_t>(annotCount));

    for (int i = 0; i < annotCount; ++i) {
        FPDF_ANNOTATION annot = FPDFPage_GetAnnot(m_page, i);
        if (!annot) {
            continue;
        }

        AnnotationItem item;
        item.pageIndex = m_pageIndex;
        item.annotIndex = i;

        FPDF_ANNOTATION_SUBTYPE st = FPDFAnnot_GetSubtype(annot);
        switch (st) {
            case FPDF_ANNOT_TEXT: item.subtype = AnnotationSubtype::Text; break;
            case FPDF_ANNOT_LINK: item.subtype = AnnotationSubtype::Link; break;
            case FPDF_ANNOT_FREETEXT: item.subtype = AnnotationSubtype::FreeText; break;
            case FPDF_ANNOT_LINE: item.subtype = AnnotationSubtype::Line; break;
            case FPDF_ANNOT_SQUARE: item.subtype = AnnotationSubtype::Square; break;
            case FPDF_ANNOT_CIRCLE: item.subtype = AnnotationSubtype::Circle; break;
            case FPDF_ANNOT_POLYGON: item.subtype = AnnotationSubtype::Polygon; break;
            case FPDF_ANNOT_POLYLINE: item.subtype = AnnotationSubtype::Polyline; break;
            case FPDF_ANNOT_HIGHLIGHT: item.subtype = AnnotationSubtype::Highlight; break;
            case FPDF_ANNOT_UNDERLINE: item.subtype = AnnotationSubtype::Underline; break;
            case FPDF_ANNOT_SQUIGGLY: item.subtype = AnnotationSubtype::Squiggly; break;
            case FPDF_ANNOT_STRIKEOUT: item.subtype = AnnotationSubtype::StrikeOut; break;
            case FPDF_ANNOT_STAMP: item.subtype = AnnotationSubtype::Stamp; break;
            case FPDF_ANNOT_CARET: item.subtype = AnnotationSubtype::Caret; break;
            case FPDF_ANNOT_INK: item.subtype = AnnotationSubtype::Ink; break;
            case FPDF_ANNOT_POPUP: item.subtype = AnnotationSubtype::Popup; break;
            case FPDF_ANNOT_FILEATTACHMENT: item.subtype = AnnotationSubtype::FileAttachment; break;
            case FPDF_ANNOT_SOUND: item.subtype = AnnotationSubtype::Sound; break;
            case FPDF_ANNOT_MOVIE: item.subtype = AnnotationSubtype::Movie; break;
            case FPDF_ANNOT_WIDGET: item.subtype = AnnotationSubtype::Widget; break;
            case FPDF_ANNOT_SCREEN: item.subtype = AnnotationSubtype::Screen; break;
            case FPDF_ANNOT_PRINTERMARK: item.subtype = AnnotationSubtype::PrinterMark; break;
            case FPDF_ANNOT_TRAPNET: item.subtype = AnnotationSubtype::TrapNet; break;
            case FPDF_ANNOT_WATERMARK: item.subtype = AnnotationSubtype::Watermark; break;
            case FPDF_ANNOT_THREED: item.subtype = AnnotationSubtype::ThreeD; break;
            case FPDF_ANNOT_RICHMEDIA: item.subtype = AnnotationSubtype::RichMedia; break;
            case FPDF_ANNOT_XFAWIDGET: item.subtype = AnnotationSubtype::XfaWidget; break;
            case FPDF_ANNOT_REDACT: item.subtype = AnnotationSubtype::Redact; break;
            default: item.subtype = AnnotationSubtype::Unknown; break;
        }

        FS_RECTF rect{};
        if (FPDFAnnot_GetRect(annot, &rect)) {
            item.left = rect.left;
            item.top = rect.top;
            item.right = rect.right;
            item.bottom = rect.bottom;
        }

        item.flags = static_cast<uint32_t>(FPDFAnnot_GetFlags(annot));

        unsigned int r = 0, g = 0, b = 0, a = 0;
        if (FPDFAnnot_GetColor(annot, FPDFANNOT_COLORTYPE_Color, &r, &g, &b, &a)) {
            item.hasColor = true;
            item.colorArgb = (static_cast<uint32_t>(a) << 24) |
                             (static_cast<uint32_t>(r) << 16) |
                             (static_cast<uint32_t>(g) << 8) |
                             (static_cast<uint32_t>(b));
        }

        if (item.subtype == AnnotationSubtype::Square || item.subtype == AnnotationSubtype::Circle) {
            item.interiorFilled = shapePaintsInterior(annot);
        }

        float hRadius = 0.0f, vRadius = 0.0f, bWidth = 0.0f;
        if (FPDFAnnot_GetBorder(annot, &hRadius, &vRadius, &bWidth)) {
            if (std::isfinite(bWidth) && bWidth >= 0.0f && bWidth <= 100.0f) {
                item.borderWidth = static_cast<double>(bWidth);
            }
        }

        auto readStringKey = [&](const char* key, size_t maxChars) -> QString {
            unsigned long reqLen = FPDFAnnot_GetStringValue(annot, key, nullptr, 0);
            if (reqLen <= 2) {
                return {};
            }
            // Defense against unbounded hostile allocations (cap at 1 MiB)
            if (reqLen > 1024 * 1024) {
                clippedAny = true;
                return {};
            }
            std::vector<unsigned char> buf(reqLen, 0);
            unsigned long actual = FPDFAnnot_GetStringValue(annot, key, reinterpret_cast<FPDF_WCHAR*>(buf.data()), reqLen);
            if (actual != reqLen || actual <= 2 || actual > buf.size()) {
                clippedAny = true;
                return {};
            }
            const char16_t* u16 = reinterpret_cast<const char16_t*>(buf.data());
            size_t charCount = (actual - 2) / sizeof(char16_t);
            QString str = QString::fromUtf16(u16, static_cast<qsizetype>(charCount));
            if (static_cast<size_t>(str.size()) > maxChars) {
                clippedAny = true;
                str.truncate(static_cast<qsizetype>(maxChars));
            }
            return str;
        };

        item.contents = readStringKey("Contents", 32768);
        item.author = readStringKey("T", 256);
        item.name = readStringKey("NM", 1024);
        item.modificationDate = readStringKey("M", 256);

        if (item.subtype == AnnotationSubtype::Ink) {
            unsigned long sCount = FPDFAnnot_GetInkListCount(annot);
            if (sCount > kMaxInkStrokes) {
                sCount = static_cast<unsigned long>(kMaxInkStrokes);
                clippedAny = true;
            }
            size_t totalPts = 0;
            item.inkStrokes.reserve(sCount);
            for (unsigned long s = 0; s < sCount; ++s) {
                unsigned long pCount = FPDFAnnot_GetInkListPath(annot, s, nullptr, 0);
                if (totalPts + pCount > kMaxInkPoints) {
                    pCount = (kMaxInkPoints > totalPts) ? static_cast<unsigned long>(kMaxInkPoints - totalPts) : 0;
                    clippedAny = true;
                }
                if (pCount > 0) {
                    std::vector<FS_POINTF> ptBuf(pCount);
                    unsigned long readCount = FPDFAnnot_GetInkListPath(annot, s, ptBuf.data(), pCount);
                    if (readCount > pCount) readCount = pCount;
                    std::vector<AnnotationPoint> stroke;
                    stroke.reserve(readCount);
                    for (unsigned long p = 0; p < readCount; ++p) {
                        stroke.push_back({ptBuf[p].x, ptBuf[p].y});
                    }
                    totalPts += stroke.size();
                    item.inkStrokes.push_back(std::move(stroke));
                }
                if (totalPts >= kMaxInkPoints) {
                    clippedAny = true;
                    break;
                }
            }
        }

        if (FPDFAnnot_HasAttachmentPoints(annot)) {
            size_t qCount = FPDFAnnot_CountAttachmentPoints(annot);
            if (qCount > 4096) { qCount = 4096; clippedAny = true; }
            item.quadPoints.reserve(qCount);
            for (size_t q = 0; q < qCount; ++q) {
                FS_QUADPOINTSF quad{};
                if (FPDFAnnot_GetAttachmentPoints(annot, q, &quad)) {
                    AnnotationQuad aq{quad.x1, quad.y1, quad.x2, quad.y2, quad.x3, quad.y3, quad.x4, quad.y4};
                    if (aq.isValid()) {
                        item.quadPoints.push_back(aq);
                    }
                }
            }
        }

        if (item.subtype == AnnotationSubtype::FileAttachment) {
            FPDF_ATTACHMENT att = FPDFAnnot_GetFileAttachment(annot);
            if (att) {
                unsigned long nameLen = FPDFAttachment_GetName(att, nullptr, 0);
                if (nameLen > 2) {
                    if (nameLen <= 1024) {
                        std::vector<unsigned char> nameBuf(nameLen, 0);
                        const unsigned long actual = FPDFAttachment_GetName(
                            att, reinterpret_cast<FPDF_WCHAR*>(nameBuf.data()), nameLen);
                        if (actual == nameLen) {
                            const char16_t* u16 = reinterpret_cast<const char16_t*>(nameBuf.data());
                            const size_t charCount = (actual - 2) / sizeof(char16_t);
                            const QString candidate = QString::fromUtf16(u16, static_cast<qsizetype>(charCount));
                            if (!setExistingAttachmentFileName(item, candidate)) {
                                // The filename came from an untrusted PDF. Keep the annotation list usable,
                                // but omit metadata that cannot safely cross the UI/IPC boundary.
                                clippedAny = true;
                            }
                        } else {
                            clippedAny = true;
                        }
                    } else {
                        clippedAny = true;
                    }
                }
            }
        }

        if (item.subtype == AnnotationSubtype::Link && m_doc) {
            FPDF_LINK link = FPDFAnnot_GetLink(annot);
            if (link) {
                FPDF_ACTION act = FPDFLink_GetAction(link);
                if (act && FPDFAction_GetType(act) == PDFACTION_URI) {
                    unsigned long uriLen = FPDFAction_GetURIPath(m_doc.get(), act, nullptr, 0);
                    if (uriLen > 1 && uriLen <= 4096) {
                        std::vector<char> uriBuf(uriLen, 0);
                        unsigned long actualUri = FPDFAction_GetURIPath(m_doc.get(), act, uriBuf.data(), uriLen);
                        if (actualUri > 0 && actualUri <= uriBuf.size()) {
                            item.uri = QString::fromUtf8(uriBuf.data(), static_cast<qsizetype>(std::min<size_t>(actualUri, uriBuf.size()) - 1));
                        }
                    }
                }
            }
        }

        FPDFPage_CloseAnnot(annot);

        if (item.isValid()) {
            const uint64_t cost = annotationBudgetCost(item);
            if (budgetUsed + cost > kMaxAnnotationListBytes) {
                clippedAny = true;   // stop here: the rest would not fit in one IPC frame
                break;
            }
            budgetUsed += cost;
            result.push_back(std::move(item));
        }
    }

    return result;
}

std::vector<FormFieldItem> PdfiumPage::listFormFields(bool* truncated) {
    bool clippedAny = false;
    uint64_t budgetUsed = 0;
    struct TruncGuard {
        bool* out; const bool& flag;
        ~TruncGuard() { if (out) *out = flag; }
    } truncGuard{truncated, clippedAny};

    if (!m_page || !m_form || !m_form->handle) {
        return {};
    }

    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    int annotCount = FPDFPage_GetAnnotCount(m_page);
    if (annotCount <= 0) {
        return {};
    }

    std::vector<FormFieldItem> result;
    QHash<QString, int> fieldNameToControlIndex;

    auto readWideField = [&](auto&& getter, size_t maxChars) -> QString {
        unsigned long reqLen = getter(nullptr, 0);
        if (reqLen <= 2) {
            return {};
        }
        if (reqLen > 1024 * 1024) {
            clippedAny = true;
            return {};
        }
        std::vector<unsigned char> buf(reqLen + 2, 0);
        unsigned long actual = getter(reinterpret_cast<FPDF_WCHAR*>(buf.data()), reqLen);
        if (actual == 0 || actual <= 2) {
            return {};
        }
        const char16_t* u16 = reinterpret_cast<const char16_t*>(buf.data());
        size_t charCount = (actual - 2) / sizeof(char16_t);
        QString str = QString::fromUtf16(u16, static_cast<qsizetype>(charCount));
        if (static_cast<size_t>(str.size()) > maxChars) {
            clippedAny = true;
            str.truncate(static_cast<qsizetype>(maxChars));
        }
        return str;
    };

    for (int i = 0; i < annotCount; ++i) {
        FPDF_ANNOTATION annot = FPDFPage_GetAnnot(m_page, i);
        if (!annot) {
            continue;
        }

        if (FPDFAnnot_GetSubtype(annot) != FPDF_ANNOT_WIDGET) {
            FPDFPage_CloseAnnot(annot);
            continue;
        }

        if (result.size() >= kMaxFormFieldsPerPage) {
            clippedAny = true;
            FPDFPage_CloseAnnot(annot);
            break;
        }

        FormFieldItem item;
        item.pageIndex = m_pageIndex;

        FS_RECTF rect{};
        if (!FPDFAnnot_GetRect(annot, &rect) ||
            !std::isfinite(rect.left) || !std::isfinite(rect.top) ||
            !std::isfinite(rect.right) || !std::isfinite(rect.bottom)) {
            clippedAny = true;
            FPDFPage_CloseAnnot(annot);
            continue;
        }
        item.left = rect.left;
        item.top = rect.top;
        item.right = rect.right;
        item.bottom = rect.bottom;

        int rawType = FPDFAnnot_GetFormFieldType(m_form->handle, annot);
        switch (rawType) {
            case FPDF_FORMFIELD_PUSHBUTTON:  item.type = FormFieldType::PushButton; break;
            case FPDF_FORMFIELD_CHECKBOX:    item.type = FormFieldType::CheckBox; break;
            case FPDF_FORMFIELD_RADIOBUTTON: item.type = FormFieldType::RadioButton; break;
            case FPDF_FORMFIELD_COMBOBOX:    item.type = FormFieldType::ComboBox; break;
            case FPDF_FORMFIELD_LISTBOX:     item.type = FormFieldType::ListBox; break;
            case FPDF_FORMFIELD_TEXTFIELD:   item.type = FormFieldType::TextField; break;
            case FPDF_FORMFIELD_SIGNATURE:   item.type = FormFieldType::Signature; break;
            default:                         item.type = FormFieldType::Unknown; break;
        }

        int flags = FPDFAnnot_GetFormFieldFlags(m_form->handle, annot);
        if (flags > 0) {
            item.flags = static_cast<uint32_t>(flags);
        }

        item.fieldName = readWideField([&](FPDF_WCHAR* b, unsigned long l) {
            return FPDFAnnot_GetFormFieldName(m_form->handle, annot, b, l);
        }, kMaxFormFieldNameChars);

        item.controlIndex = fieldNameToControlIndex[item.fieldName]++;

        item.value = readWideField([&](FPDF_WCHAR* b, unsigned long l) {
            return FPDFAnnot_GetFormFieldValue(m_form->handle, annot, b, l);
        }, kMaxFormFieldTextCodeUnits);

        if (item.type == FormFieldType::CheckBox || item.type == FormFieldType::RadioButton) {
            item.isChecked = (FPDFAnnot_IsChecked(m_form->handle, annot) != 0);
        }

        if (item.type == FormFieldType::ComboBox || item.type == FormFieldType::ListBox) {
            int optCount = FPDFAnnot_GetOptionCount(m_form->handle, annot);
            if (optCount > 0) {
                if (static_cast<size_t>(optCount) > kMaxFormFieldOptions) {
                    clippedAny = true;
                    optCount = static_cast<int>(kMaxFormFieldOptions);
                }
                item.options.reserve(static_cast<size_t>(optCount));
                for (int o = 0; o < optCount; ++o) {
                    QString optStr = readWideField([&](FPDF_WCHAR* b, unsigned long l) {
                        return FPDFAnnot_GetOptionLabel(m_form->handle, annot, o, b, l);
                    }, kMaxFormFieldOptionChars);
                    item.options.push_back(std::move(optStr));

                    if (FPDFAnnot_IsOptionSelected(m_form->handle, annot, o)) {
                        item.selectedIndices.push_back(o);
                    }
                }
            }
        }

        FPDFPage_CloseAnnot(annot);

        if (item.isValid()) {
            const uint64_t cost = formFieldBudgetCost(item);
            if (budgetUsed + cost > kMaxFormFieldListBytes) {
                clippedAny = true;
                break;
            }
            budgetUsed += cost;
            result.push_back(std::move(item));
        } else {
            clippedAny = true;
        }
    }

    return result;
}

namespace {

FPDF_ANNOTATION findWidgetAnnot(FPDF_PAGE page, FPDF_FORMHANDLE form, const QString& fieldName, int controlIndex) {
    if (!page || !form || fieldName.isEmpty() || controlIndex < 0) {
        return nullptr;
    }
    const int count = FPDFPage_GetAnnotCount(page);
    QHash<QString, int> controlIndices;
    for (int i = 0; i < count; ++i) {
        FPDF_ANNOTATION annot = FPDFPage_GetAnnot(page, i);
        if (!annot) continue;
        if (FPDFAnnot_GetSubtype(annot) != FPDF_ANNOT_WIDGET) {
            FPDFPage_CloseAnnot(annot);
            continue;
        }
        unsigned long reqLen = FPDFAnnot_GetFormFieldName(form, annot, nullptr, 0);
        QString name;
        if (reqLen > 2 && reqLen <= 1024 * 1024) {
            std::vector<unsigned char> buf(reqLen + 2, 0);
            unsigned long actual = FPDFAnnot_GetFormFieldName(form, annot, reinterpret_cast<FPDF_WCHAR*>(buf.data()), reqLen);
            if (actual > 2) {
                const char16_t* u16 = reinterpret_cast<const char16_t*>(buf.data());
                size_t charCount = (actual - 2) / sizeof(char16_t);
                name = QString::fromUtf16(u16, static_cast<qsizetype>(charCount));
            }
        }
        int cIdx = controlIndices[name]++;
        if (name == fieldName && cIdx == controlIndex) {
            return annot;
        }
        FPDFPage_CloseAnnot(annot);
    }
    return nullptr;
}

QString readFormFieldAppearance(FPDF_ANNOTATION annot) {
    constexpr unsigned long kMaxAppearanceBytes = 1024 * 1024;
    const unsigned long length = FPDFAnnot_GetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL, nullptr, 0);
    if (length <= sizeof(FPDF_WCHAR) || length > kMaxAppearanceBytes) {
        return {};
    }

    std::vector<unsigned short> buffer(length / sizeof(unsigned short) + 1, 0);
    const unsigned long actual = FPDFAnnot_GetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL,
                                                  reinterpret_cast<FPDF_WCHAR*>(buffer.data()), length);
    if (actual <= sizeof(FPDF_WCHAR) || actual > length) {
        return {};
    }
    return QString::fromUtf16(reinterpret_cast<const char16_t*>(buffer.data()),
                              static_cast<qsizetype>((actual - sizeof(FPDF_WCHAR)) / sizeof(FPDF_WCHAR)));
}

QString formAppearanceText(const QString& appearance) {
    QString result;
    for (qsizetype i = 0; i < appearance.size(); ++i) {
        if (appearance.at(i) != QLatin1Char('(')) {
            continue;
        }

        QString literal;
        int depth = 1;
        while (++i < appearance.size() && depth > 0) {
            const QChar ch = appearance.at(i);
            if (ch == QLatin1Char('\\')) {
                if (++i >= appearance.size()) {
                    break;
                }
                const QChar escaped = appearance.at(i);
                if (escaped == QLatin1Char('n')) literal += QLatin1Char('\n');
                else if (escaped == QLatin1Char('r')) literal += QLatin1Char('\r');
                else if (escaped == QLatin1Char('t')) literal += QLatin1Char('\t');
                else if (escaped == QLatin1Char('b')) literal += QLatin1Char('\b');
                else if (escaped == QLatin1Char('f')) literal += QLatin1Char('\f');
                else if (escaped == QLatin1Char('\n')) continue;
                else if (escaped == QLatin1Char('\r')) {
                    if (i + 1 < appearance.size() && appearance.at(i + 1) == QLatin1Char('\n')) ++i;
                    continue;
                } else if (escaped >= QLatin1Char('0') && escaped <= QLatin1Char('7')) {
                    unsigned int octal = escaped.unicode() - QLatin1Char('0').unicode();
                    int digits = 1;
                    while (digits < 3 && i + 1 < appearance.size() &&
                           appearance.at(i + 1) >= QLatin1Char('0') && appearance.at(i + 1) <= QLatin1Char('7')) {
                        octal = octal * 8 + appearance.at(++i).unicode() - QLatin1Char('0').unicode();
                        ++digits;
                    }
                    literal += QChar(static_cast<ushort>(octal));
                } else {
                    literal += escaped;
                }
                continue;
            }
            if (ch == QLatin1Char('(')) {
                ++depth;
                literal += ch;
            } else if (ch == QLatin1Char(')')) {
                if (--depth > 0) literal += ch;
            } else {
                literal += ch;
            }
        }

        if (depth != 0) {
            return {};
        }
        while (i + 1 < appearance.size() && appearance.at(i + 1).isSpace()) ++i;
        if (appearance.mid(i + 1, 2) == QStringLiteral("Tj")) {
            result += literal;
        }
    }
    return result;
}

QString compactFormText(const QString& text) {
    QString compact;
    compact.reserve(text.size());
    for (const QChar ch : text) {
        if (!ch.isSpace()) {
            compact += ch;
        }
    }
    return compact;
}

QString normalizedFormFieldText(QString text) {
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    text.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    return text;
}

bool formAppearanceContainsText(const QString& appearance, const QString& text) {
    if (appearance.isEmpty() || !appearance.contains(QStringLiteral("Tj"))) {
        return false;
    }
    const QString expected = compactFormText(text);
    return expected.isEmpty() || compactFormText(formAppearanceText(appearance)).contains(expected);
}

QString readFormFieldDefaultAppearance(FPDF_ANNOTATION annot) {
    const unsigned long length = FPDFAnnot_GetStringValue(annot, "DA", nullptr, 0);
    if (length <= sizeof(FPDF_WCHAR) || length > 65536) {
        return {};
    }
    std::vector<unsigned short> buffer(length / sizeof(unsigned short) + 1, 0);
    const unsigned long actual = FPDFAnnot_GetStringValue(annot, "DA", reinterpret_cast<FPDF_WCHAR*>(buffer.data()), length);
    if (actual <= sizeof(FPDF_WCHAR) || actual > length) {
        return {};
    }
    return QString::fromUtf16(reinterpret_cast<const char16_t*>(buffer.data()),
                              static_cast<qsizetype>((actual - sizeof(FPDF_WCHAR)) / sizeof(FPDF_WCHAR)));
}

QByteArray minimalSingleLineAppearance(FPDF_FORMHANDLE form, FPDF_ANNOTATION annot, const QString& text) {
    QString literal;
    literal.reserve(text.size() + 8);
    for (const QChar ch : text) {
        const ushort code = ch.unicode();
        if (code < 0x20 || code > 0x7E) {
            return {};
        }
        if (ch == QLatin1Char('\\') || ch == QLatin1Char('(') || ch == QLatin1Char(')')) {
            literal += QLatin1Char('\\');
        }
        literal += ch;
    }

    static const QRegularExpression fontExpression(QStringLiteral("/([A-Za-z0-9_.+-]+)\\s+([-+]?[0-9]*\\.?[0-9]+)\\s+Tf"));
    const QRegularExpressionMatch fontMatch = fontExpression.match(readFormFieldDefaultAppearance(annot));
    if (!fontMatch.hasMatch()) {
        return {};
    }

    FS_RECTF rect{};
    if (!FPDFAnnot_GetRect(annot, &rect)) {
        return {};
    }
    const double width = std::abs(static_cast<double>(rect.right) - rect.left);
    const double height = std::abs(static_cast<double>(rect.top) - rect.bottom);
    if (!std::isfinite(width) || !std::isfinite(height) || width <= 0.0 || height <= 0.0) {
        return {};
    }

    float fontSize = 0.0f;
    if (!FPDFAnnot_GetFontSize(form, annot, &fontSize) || !std::isfinite(fontSize) || fontSize < 0.0f) {
        return {};
    }
    if (fontSize == 0.0f) {
        fontSize = static_cast<float>(std::min(12.0, height * 0.8));
    }
    if (fontSize <= 0.0f || fontSize > 1000.0f) {
        return {};
    }

    unsigned int red = 0, green = 0, blue = 0;
    FPDFAnnot_GetFontColor(form, annot, &red, &green, &blue);
    const double baseline = std::max(0.0, (height - fontSize) / 2.0 + fontSize * 0.15);
    return "q\n0 0 " + pdfNumber(width) + ' ' + pdfNumber(height) + " re W n\n" +
           pdfNumber(red / 255.0) + ' ' + pdfNumber(green / 255.0) + ' ' + pdfNumber(blue / 255.0) +
           " rg\nBT\n/" + fontMatch.captured(1).toLatin1() + ' ' + pdfNumber(fontSize) + " Tf\n1 " +
           pdfNumber(baseline) + " Td\n(" + literal.toLatin1() + ") Tj\nET\nQ\n";
}

} // namespace

bool PdfiumPage::setFormFieldText(const QString& fieldName, int controlIndex, const QString& text,
                                  const std::vector<AnnotationPathElement>& vectorOutlines) {
    if (!m_page || !m_form || !m_form->handle || fieldName.isEmpty() || controlIndex < 0 ||
        text.size() > static_cast<qsizetype>(kMaxFormFieldTextCodeUnits)) {
        return false;
    }
    if (!vectorOutlines.empty() && !isValidTextOutline(vectorOutlines)) {
        return false;
    }
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    FPDF_ANNOTATION annot = findWidgetAnnot(m_page, m_form->handle, fieldName, controlIndex);
    if (!annot) {
        return false;
    }

    int flags = FPDFAnnot_GetFormFieldFlags(m_form->handle, annot);
    if (flags & FormFieldFlag::ReadOnly) {
        FPDFPage_CloseAnnot(annot);
        return false;
    }
    if (flags & FormFieldFlag::Password) {
        FPDFPage_CloseAnnot(annot);
        return false;
    }

    int rawType = FPDFAnnot_GetFormFieldType(m_form->handle, annot);
    const bool isTextField = (rawType == FPDF_FORMFIELD_TEXTFIELD);
    const bool isEditableCombo = (rawType == FPDF_FORMFIELD_COMBOBOX && (flags & FormFieldFlag::Edit));
    const bool isPasswordField = isTextField && (flags & FormFieldFlag::Password);
    if (!isTextField && !isEditableCombo) {
        FPDFPage_CloseAnnot(annot);
        return false;
    }

    std::vector<unsigned short> wideText(text.size() + 1, 0);
    for (int i = 0; i < text.size(); ++i) {
        wideText[i] = text.at(i).unicode();
    }

    // Capture prior value for rollback in case a later commit or verification step fails
    unsigned long origLen = FPDFAnnot_GetFormFieldValue(m_form->handle, annot, nullptr, 0);
    QString originalVal;
    if (origLen > 2) {
        std::vector<unsigned char> origBuf(origLen + 2, 0);
        unsigned long actual = FPDFAnnot_GetFormFieldValue(m_form->handle, annot,
            reinterpret_cast<FPDF_WCHAR*>(origBuf.data()), origLen);
        if (actual > 2) {
            const char16_t* u16 = reinterpret_cast<const char16_t*>(origBuf.data());
            originalVal = QString::fromUtf16(u16, static_cast<qsizetype>((actual - 2) / sizeof(char16_t)));
        }
    }

    // Capture prior AP for rollback
    unsigned long origApLen = FPDFAnnot_GetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL, nullptr, 0);
    std::vector<unsigned short> origApWide;
    if (origApLen > 2) {
        origApWide.resize(origApLen / sizeof(unsigned short) + 1, 0);
        FPDFAnnot_GetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL,
                        reinterpret_cast<FPDF_WCHAR*>(origApWide.data()), origApLen);
    }

    auto restoreOriginalAp = [&]() {
        if (origApLen > sizeof(FPDF_WCHAR) && !origApWide.empty()) {
            FPDFAnnot_SetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL,
                            reinterpret_cast<FPDF_WIDESTRING>(origApWide.data()));
        } else {
            FPDFAnnot_SetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL, nullptr);
        }
    };

    bool killed = false;

    if (isEditableCombo) {
        FORM_ForceToKillFocus(m_form->handle);
        FPDFAnnot_SetStringValue(annot, "V", reinterpret_cast<FPDF_WIDESTRING>(wideText.data()));
        killed = true;
    } else {
        if (!FORM_SetFocusedAnnot(m_form->handle, annot)) {
            restoreOriginalAp();
            FPDFPage_CloseAnnot(annot);
            return false;
        }

        if (!FORM_SelectAllText(m_form->handle, m_page)) {
            FORM_ForceToKillFocus(m_form->handle);
            restoreOriginalAp();
            FPDFPage_CloseAnnot(annot);
            return false;
        }

        FORM_ReplaceSelection(m_form->handle, m_page, wideText.data());
        killed = (FORM_ForceToKillFocus(m_form->handle) != 0);
    }

    // Verify the commit succeeded by reading back the field value
    unsigned long reqLen = FPDFAnnot_GetFormFieldValue(m_form->handle, annot, nullptr, 0);
    QString committedVal;
    if (reqLen > 2) {
        std::vector<unsigned char> valBuf(reqLen + 2, 0);
        unsigned long actual = FPDFAnnot_GetFormFieldValue(m_form->handle, annot,
            reinterpret_cast<FPDF_WCHAR*>(valBuf.data()), reqLen);
        if (actual > 2) {
            const char16_t* u16 = reinterpret_cast<const char16_t*>(valBuf.data());
            committedVal = QString::fromUtf16(u16, static_cast<qsizetype>((actual - 2) / sizeof(char16_t)));
        }
    }

    bool apOk = true;
    if (!vectorOutlines.empty()) {
        unsigned int fontR = 0, fontG = 0, fontB = 0;
        double rf = 0.0, gf = 0.0, bf = 0.0;
        if (FPDFAnnot_GetFontColor(m_form->handle, annot, &fontR, &fontG, &fontB)) {
            rf = fontR / 255.0;
            gf = fontG / 255.0;
            bf = fontB / 255.0;
        }
        FS_RECTF rect{};
        FPDFAnnot_GetRect(annot, &rect);
        const QByteArray apContent = formFieldAppearanceContent(vectorOutlines, rf, gf, bf, rect);
        const std::u16string apU16 = QString::fromLatin1(apContent).toStdU16String();
        apOk = (FPDFAnnot_SetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL,
                                reinterpret_cast<FPDF_WIDESTRING>(apU16.c_str())) != 0);
    } else if (!isPasswordField) {
        QString appearance = readFormFieldAppearance(annot);
        const bool forceVerificationFailure =
            s_forceAppearanceVerificationFailureForTesting.load();
        apOk = !forceVerificationFailure && formAppearanceContainsText(appearance, text);
        if (!forceVerificationFailure && !apOk &&
            !text.contains(QLatin1Char('\n')) && !text.contains(QLatin1Char('\r'))) {
            const QByteArray fallback = minimalSingleLineAppearance(m_form->handle, annot, text);
            if (!fallback.isEmpty()) {
                const std::u16string fallbackU16 = QString::fromLatin1(fallback).toStdU16String();
                apOk = FPDFAnnot_SetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL,
                                       reinterpret_cast<FPDF_WIDESTRING>(fallbackU16.c_str())) != 0;
                if (apOk) {
                    appearance = readFormFieldAppearance(annot);
                    apOk = formAppearanceContainsText(appearance, text);
                }
            }
        }
    } else {
        apOk = !readFormFieldAppearance(annot).isEmpty();
    }

    const bool success = (killed && normalizedFormFieldText(committedVal) == normalizedFormFieldText(text) && apOk);
    if (!success) {
        // Rollback to prior value and /AP to avoid leaving an unlogged mutation
        std::vector<unsigned short> origWide(originalVal.size() + 1, 0);
        for (int i = 0; i < originalVal.size(); ++i) {
            origWide[i] = originalVal.at(i).unicode();
        }

        restoreOriginalAp();

        bool rollbackOk = false;
        if (isEditableCombo) {
            FORM_ForceToKillFocus(m_form->handle);
            FPDFAnnot_SetStringValue(annot, "V", reinterpret_cast<FPDF_WIDESTRING>(origWide.data()));

            unsigned long rbLen = FPDFAnnot_GetFormFieldValue(m_form->handle, annot, nullptr, 0);
            QString restoredVal;
            if (rbLen > 2) {
                std::vector<unsigned char> rbBuf(rbLen + 2, 0);
                unsigned long actual = FPDFAnnot_GetFormFieldValue(m_form->handle, annot,
                    reinterpret_cast<FPDF_WCHAR*>(rbBuf.data()), rbLen);
                if (actual > 2) {
                    const char16_t* u16 = reinterpret_cast<const char16_t*>(rbBuf.data());
                    restoredVal = QString::fromUtf16(u16, static_cast<qsizetype>((actual - 2) / sizeof(char16_t)));
                }
            }
            rollbackOk = (normalizedFormFieldText(restoredVal) == normalizedFormFieldText(originalVal));
        } else {
            bool rbFocused = (FORM_SetFocusedAnnot(m_form->handle, annot) != 0);
            bool rbSelected = rbFocused && (FORM_SelectAllText(m_form->handle, m_page) != 0);
            if (rbSelected) {
                FORM_ReplaceSelection(m_form->handle, m_page, origWide.data());
            }
            bool rbKilled = (FORM_ForceToKillFocus(m_form->handle) != 0);

            // Verify that the restored value actually matches originalVal
            unsigned long rbLen = FPDFAnnot_GetFormFieldValue(m_form->handle, annot, nullptr, 0);
            QString restoredVal;
            if (rbLen > 2) {
                std::vector<unsigned char> rbBuf(rbLen + 2, 0);
                unsigned long actual = FPDFAnnot_GetFormFieldValue(m_form->handle, annot,
                    reinterpret_cast<FPDF_WCHAR*>(rbBuf.data()), rbLen);
                if (actual > 2) {
                    const char16_t* u16 = reinterpret_cast<const char16_t*>(rbBuf.data());
                    restoredVal = QString::fromUtf16(u16, static_cast<qsizetype>((actual - 2) / sizeof(char16_t)));
                }
            }

            rollbackOk = (rbFocused && rbSelected && rbKilled &&
                          normalizedFormFieldText(restoredVal) == normalizedFormFieldText(originalVal));
        }

        if (!rollbackOk) {
            std::cerr << "[PdfiumPage] FATAL: Form field rollback failed for '"
                      << fieldName.toStdString() << "'. Inconsistent worker state. Aborting to prevent unlogged mutation."
                      << std::endl;
            FPDFPage_CloseAnnot(annot);
            std::abort();
        }

        FPDFPage_CloseAnnot(annot);
        return false;
    }

    FPDFPage_CloseAnnot(annot);
    return true;
}

bool PdfiumPage::toggleFormField(const QString& fieldName, int controlIndex, bool checked) {
    if (!m_page || !m_form || !m_form->handle || fieldName.isEmpty() || controlIndex < 0) {
        return false;
    }
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    FPDF_ANNOTATION annot = findWidgetAnnot(m_page, m_form->handle, fieldName, controlIndex);
    if (!annot) {
        return false;
    }

    int flags = FPDFAnnot_GetFormFieldFlags(m_form->handle, annot);
    if (flags & FormFieldFlag::ReadOnly) {
        FPDFPage_CloseAnnot(annot);
        return false;
    }

    int rawType = FPDFAnnot_GetFormFieldType(m_form->handle, annot);
    if (rawType != FPDF_FORMFIELD_CHECKBOX && rawType != FPDF_FORMFIELD_RADIOBUTTON) {
        FPDFPage_CloseAnnot(annot);
        return false;
    }

    bool currentlyChecked = (FPDFAnnot_IsChecked(m_form->handle, annot) != 0);

    if (rawType == FPDF_FORMFIELD_RADIOBUTTON) {
        if (!checked && (flags & FormFieldFlag::NoToggleToOff)) {
            // Cannot directly turn off a radio button in a group with NoToggleToOff
            FPDFPage_CloseAnnot(annot);
            return false;
        }
        if (checked == currentlyChecked) {
            FPDFPage_CloseAnnot(annot);
            return true;
        }
    } else { // CheckBox
        if (checked == currentlyChecked) {
            FPDFPage_CloseAnnot(annot);
            return true;
        }
    }

    FS_RECTF rect{};
    if (!FPDFAnnot_GetRect(annot, &rect)) {
        FPDFPage_CloseAnnot(annot);
        return false;
    }

    double cx = (rect.left + rect.right) / 2.0;
    double cy = (rect.top + rect.bottom) / 2.0;

    FORM_OnLButtonDown(m_form->handle, m_page, 0, cx, cy);
    FORM_OnLButtonUp(m_form->handle, m_page, 0, cx, cy);
    FORM_ForceToKillFocus(m_form->handle);

    bool newChecked = (FPDFAnnot_IsChecked(m_form->handle, annot) != 0);
    FPDFPage_CloseAnnot(annot);

    if (rawType == FPDF_FORMFIELD_RADIOBUTTON && checked) {
        if (!newChecked) {
            return false;
        }
        // Verify siblings in the same radio group on this page are no longer checked
        const int annotCount = FPDFPage_GetAnnotCount(m_page);
        QHash<QString, int> controlIndices;
        for (int i = 0; i < annotCount; ++i) {
            FPDF_ANNOTATION sib = FPDFPage_GetAnnot(m_page, i);
            if (!sib) continue;
            if (FPDFAnnot_GetSubtype(sib) != FPDF_ANNOT_WIDGET) {
                FPDFPage_CloseAnnot(sib);
                continue;
            }
            unsigned long reqLen = FPDFAnnot_GetFormFieldName(m_form->handle, sib, nullptr, 0);
            QString name;
            if (reqLen > 2 && reqLen <= 1024 * 1024) {
                std::vector<unsigned char> buf(reqLen + 2, 0);
                unsigned long actual = FPDFAnnot_GetFormFieldName(m_form->handle, sib, reinterpret_cast<FPDF_WCHAR*>(buf.data()), reqLen);
                if (actual > 2) {
                    const char16_t* u16 = reinterpret_cast<const char16_t*>(buf.data());
                    size_t charCount = (actual - 2) / sizeof(char16_t);
                    name = QString::fromUtf16(u16, static_cast<qsizetype>(charCount));
                }
            }
            int cIdx = controlIndices[name]++;
            if (name == fieldName && cIdx != controlIndex) {
                if (FPDFAnnot_IsChecked(m_form->handle, sib) != 0) {
                    FPDFPage_CloseAnnot(sib);
                    return false;
                }
            }
            FPDFPage_CloseAnnot(sib);
        }
    }

    return (newChecked == checked);
}

bool PdfiumPage::setFormFieldChoice(const QString& fieldName, int controlIndex,
                                    const std::vector<int>& selectedIndices) {
    if (!m_page || !m_form || !m_form->handle || fieldName.isEmpty() || controlIndex < 0 ||
        selectedIndices.size() > kMaxFormFieldOptions) {
        return false;
    }
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    FPDF_ANNOTATION annot = findWidgetAnnot(m_page, m_form->handle, fieldName, controlIndex);
    if (!annot) {
        return false;
    }

    int flags = FPDFAnnot_GetFormFieldFlags(m_form->handle, annot);
    if (flags & FormFieldFlag::ReadOnly) {
        FPDFPage_CloseAnnot(annot);
        return false;
    }

    int rawType = FPDFAnnot_GetFormFieldType(m_form->handle, annot);
    if (rawType != FPDF_FORMFIELD_COMBOBOX && rawType != FPDF_FORMFIELD_LISTBOX) {
        FPDFPage_CloseAnnot(annot);
        return false;
    }

    int optCount = FPDFAnnot_GetOptionCount(m_form->handle, annot);
    if (optCount < 0) optCount = 0;

    if (!(flags & FormFieldFlag::MultiSelect) && selectedIndices.size() > 1) {
        FPDFPage_CloseAnnot(annot);
        return false;
    }

    std::unordered_set<int> seen;
    for (int idx : selectedIndices) {
        if (idx < 0 || idx >= optCount || !seen.insert(idx).second) {
            FPDFPage_CloseAnnot(annot);
            return false;
        }
    }

    // Capture prior selection for rollback in case commit or verification fails
    std::unordered_set<int> origSelected;
    for (int i = 0; i < optCount; ++i) {
        if (FPDFAnnot_IsOptionSelected(m_form->handle, annot, i)) {
            origSelected.insert(i);
        }
    }

    if (!FORM_SetFocusedAnnot(m_form->handle, annot)) {
        FPDFPage_CloseAnnot(annot);
        return false;
    }

    for (int i = 0; i < optCount; ++i) {
        bool sel = (seen.find(i) != seen.end());
        FORM_SetIndexSelected(m_form->handle, m_page, i, sel);
    }
    const bool killed = (FORM_ForceToKillFocus(m_form->handle) != 0);

    // Verify selection commit succeeded
    bool selectionVerified = true;
    for (int i = 0; i < optCount; ++i) {
        bool expected = (seen.find(i) != seen.end());
        bool actual = (FPDFAnnot_IsOptionSelected(m_form->handle, annot, i) != 0);
        if (expected != actual) {
            selectionVerified = false;
            break;
        }
    }

    if (!killed || !selectionVerified) {
        // Rollback to prior selection
        bool rbFocused = (FORM_SetFocusedAnnot(m_form->handle, annot) != 0);
        if (rbFocused) {
            for (int i = 0; i < optCount; ++i) {
                bool sel = (origSelected.find(i) != origSelected.end());
                FORM_SetIndexSelected(m_form->handle, m_page, i, sel);
            }
            FORM_ForceToKillFocus(m_form->handle);
        }
        bool rbVerified = true;
        for (int i = 0; i < optCount; ++i) {
            bool expected = (origSelected.find(i) != origSelected.end());
            bool actual = (FPDFAnnot_IsOptionSelected(m_form->handle, annot, i) != 0);
            if (expected != actual) {
                rbVerified = false;
                break;
            }
        }
        if (!rbFocused || !rbVerified) {
            std::cerr << "[PdfiumPage] FATAL: Form field choice rollback failed for '"
                      << fieldName.toStdString() << "'. Inconsistent worker state. Aborting."
                      << std::endl;
            FPDFPage_CloseAnnot(annot);
            std::abort();
        }
        FPDFPage_CloseAnnot(annot);
        return false;
    }

    FPDFPage_CloseAnnot(annot);
    return true;
}

bool PdfiumPage::hitTestAnnotation(double xPoints, double yPoints, AnnotationItem& out) {
    if (!m_page || std::isnan(xPoints) || std::isnan(yPoints) || std::isinf(xPoints) || std::isinf(yPoints)) {
        return false;
    }

    // List all annotations on the page
    const auto annotations = listAnnotations();
    // Hit-test in reverse order: the topmost annotation (drawn last) wins
    for (auto it = annotations.rbegin(); it != annotations.rend(); ++it) {
        if (it->contains(xPoints, yPoints)) {
            out = *it;
            return true;
        }
    }
    return false;
}

bool PdfiumPage::addMarkupAnnotation(const AnnotationItem& item) {
    if (!m_page || !item.isValid()) {
        return false;
    }

    FPDF_ANNOTATION_SUBTYPE pdfiumSubtype = FPDF_ANNOT_UNKNOWN;
    switch (item.subtype) {
        case AnnotationSubtype::Highlight:
            pdfiumSubtype = FPDF_ANNOT_HIGHLIGHT;
            break;
        case AnnotationSubtype::Underline:
            pdfiumSubtype = FPDF_ANNOT_UNDERLINE;
            break;
        case AnnotationSubtype::StrikeOut:
            pdfiumSubtype = FPDF_ANNOT_STRIKEOUT;
            break;
        case AnnotationSubtype::Squiggly:
            pdfiumSubtype = FPDF_ANNOT_SQUIGGLY;
            break;
        default:
            return false;
    }

    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    // 1. Create the annotation in PDFium
    FPDF_ANNOTATION annot = FPDFPage_CreateAnnot(m_page, pdfiumSubtype);
    if (!annot) {
        return false;
    }
    const int annotIndex = FPDFPage_GetAnnotCount(m_page) - 1;
    auto failMarkup = [&]() {
        FPDFPage_CloseAnnot(annot);
        FPDFPage_RemoveAnnot(m_page, annotIndex);
        return false;
    };

    // 2. Set /Rect before the attachment points.
    FS_RECTF rect{};
    rect.left = static_cast<float>(item.left);
    rect.top = static_cast<float>(item.top);
    rect.right = static_cast<float>(item.right);
    rect.bottom = static_cast<float>(item.bottom);
    if (!FPDFAnnot_SetRect(annot, &rect)) {
        return failMarkup();
    }

    // 3. Set QuadPoints (Rule 3: Poppler requires quadpoints for text markup)
    if (!item.quadPoints.empty()) {
        for (const auto& q : item.quadPoints) {
            FS_QUADPOINTSF qp{};
            qp.x1 = static_cast<float>(q.x1);
            qp.y1 = static_cast<float>(q.y1);
            qp.x2 = static_cast<float>(q.x2);
            qp.y2 = static_cast<float>(q.y2);
            qp.x3 = static_cast<float>(q.x3);
            qp.y3 = static_cast<float>(q.y3);
            qp.x4 = static_cast<float>(q.x4);
            qp.y4 = static_cast<float>(q.y4);
            if (!FPDFAnnot_AppendAttachmentPoints(annot, &qp)) return failMarkup();
        }
    } else {
        FS_QUADPOINTSF qp{};
        qp.x1 = rect.left;  qp.y1 = rect.top;
        qp.x2 = rect.right; qp.y2 = rect.top;
        qp.x3 = rect.left;  qp.y3 = rect.bottom;
        qp.x4 = rect.right; qp.y4 = rect.bottom;
        if (!FPDFAnnot_AppendAttachmentPoints(annot, &qp)) return failMarkup();
    }

    // 4. Set Color (/C)
    uint32_t a = (item.colorArgb >> 24) & 0xFF;
    uint32_t r = (item.colorArgb >> 16) & 0xFF;
    uint32_t g = (item.colorArgb >> 8) & 0xFF;
    uint32_t b = item.colorArgb & 0xFF;
    if (a == 0 && item.colorArgb == 0) {
        switch (item.subtype) {
            case AnnotationSubtype::Highlight:
                r = 255; g = 255; b = 0; a = 128; // Yellow, 50% opacity
                break;
            case AnnotationSubtype::Underline:
                r = 0; g = 170; b = 0; a = 255; // Green, 100% opacity
                break;
            case AnnotationSubtype::StrikeOut:
                r = 255; g = 0; b = 0; a = 255; // Red, 100% opacity
                break;
            case AnnotationSubtype::Squiggly:
                r = 255; g = 0; b = 0; a = 255; // Red, 100% opacity
                break;
            default:
                r = 255; g = 255; b = 0; a = 128;
                break;
        }
    }
    if (!FPDFAnnot_SetColor(annot, FPDFANNOT_COLORTYPE_Color, r, g, b, a)) return failMarkup();

    // 5. Set Flags (/F)
    uint32_t flags = item.flags ? item.flags : FPDF_ANNOT_FLAG_PRINT;
    if (!FPDFAnnot_SetFlags(annot, flags)) return failMarkup();

    // 6. Set /NM (unique identifier string)
    if (!item.name.isEmpty()) {
        const std::u16string u16 = item.name.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "NM", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) return failMarkup();
    }

    // 7. Set /Contents
    if (!item.contents.isEmpty()) {
        const std::u16string u16 = item.contents.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "Contents", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) return failMarkup();
    }

    // 8. Set /T (Author)
    if (!item.author.isEmpty()) {
        const std::u16string u16 = item.author.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "T", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) return failMarkup();
    }

    // Rendering the annotation list makes PDFium synthesize a translucent appearance stream
    // from /QuadPoints, /C and /CA, even when the user saves before the viewport renders.
    FPDF_BITMAP appearanceBitmap = FPDFBitmap_Create(1, 1, 0);
    if (!appearanceBitmap) return failMarkup();
    FPDF_RenderPageBitmap(appearanceBitmap, m_page, 0, 0, 1, 1, 0, FPDF_ANNOT);
    FPDFBitmap_Destroy(appearanceBitmap);
    if (FPDFAnnot_GetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL, nullptr, 0) <= sizeof(FPDF_WCHAR)) {
        return failMarkup();
    }

    FPDFPage_CloseAnnot(annot);
    return true;
}

bool PdfiumPage::addHighlightAnnotation(const AnnotationItem& item) {
    AnnotationItem copy = item;
    copy.subtype = AnnotationSubtype::Highlight;
    return addMarkupAnnotation(copy);
}

bool PdfiumPage::addTextAnnotation(const AnnotationItem& item) {
    if (!m_page || !item.isValid()) {
        return false;
    }

    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    // 1. Create the annotation in PDFium
    FPDF_ANNOTATION annot = FPDFPage_CreateAnnot(m_page, FPDF_ANNOT_TEXT);
    if (!annot) {
        return false;
    }
    const int annotIndex = FPDFPage_GetAnnotCount(m_page) - 1;
    auto failText = [&]() {
        FPDFPage_CloseAnnot(annot);
        FPDFPage_RemoveAnnot(m_page, annotIndex);
        return false;
    };

    // 2. Set /Rect
    FS_RECTF rect{};
    rect.left = static_cast<float>(item.left);
    rect.top = static_cast<float>(item.top);
    rect.right = static_cast<float>(item.right);
    rect.bottom = static_cast<float>(item.bottom);
    if (!FPDFAnnot_SetRect(annot, &rect)) {
        return failText();
    }

    // 3. Set Color (/C)
    uint32_t a = (item.colorArgb >> 24) & 0xFF;
    uint32_t r = (item.colorArgb >> 16) & 0xFF;
    uint32_t g = (item.colorArgb >> 8) & 0xFF;
    uint32_t b = item.colorArgb & 0xFF;
    if (a == 0 && item.colorArgb == 0) {
        // Default Sticky Note color: Gold/Yellow #FFD700
        r = 255; g = 215; b = 0; a = 255;
    }
    if (!FPDFAnnot_SetColor(annot, FPDFANNOT_COLORTYPE_Color, r, g, b, a)) {
        return failText();
    }

    // 4. Set Flags (/F)
    uint32_t flags = item.flags ? item.flags : (FPDF_ANNOT_FLAG_PRINT | FPDF_ANNOT_FLAG_NOZOOM | FPDF_ANNOT_FLAG_NOROTATE);
    if (!FPDFAnnot_SetFlags(annot, flags)) {
        return failText();
    }

    // 5. Set /NM (unique identifier string)
    if (!item.name.isEmpty()) {
        const std::u16string u16 = item.name.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "NM", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) {
            return failText();
        }
    }

    // 6. Set /Contents (the note text)
    if (!item.contents.isEmpty()) {
        const std::u16string u16 = item.contents.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "Contents", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) {
            return failText();
        }
    }

    // 7. Set /T (Author)
    if (!item.author.isEmpty()) {
        const std::u16string u16 = item.author.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "T", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) {
            return failText();
        }
    }

    // 8. Set /Name (icon name: default "Comment")
    const std::u16string iconName = u"Comment";
    FPDFAnnot_SetStringValue(annot, "Name", reinterpret_cast<FPDF_WIDESTRING>(iconName.c_str()));

    // 9. Generate appearance stream
    FPDF_BITMAP appearanceBitmap = FPDFBitmap_Create(1, 1, 0);
    if (!appearanceBitmap) return failText();
    FPDF_RenderPageBitmap(appearanceBitmap, m_page, 0, 0, 1, 1, 0, FPDF_ANNOT);
    FPDFBitmap_Destroy(appearanceBitmap);
    if (FPDFAnnot_GetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL, nullptr, 0) <= sizeof(FPDF_WCHAR)) {
        return failText();
    }

    FPDFPage_CloseAnnot(annot);
    return true;
}

bool PdfiumPage::addGeometricAnnotation(const AnnotationItem& item, double borderWidth) {
    if (!m_page || !item.isValid()) {
        return false;
    }

    FPDF_ANNOTATION_SUBTYPE pdfiumSubtype = FPDF_ANNOT_UNKNOWN;
    if (item.subtype == AnnotationSubtype::Square) {
        pdfiumSubtype = FPDF_ANNOT_SQUARE;
    } else if (item.subtype == AnnotationSubtype::Circle) {
        pdfiumSubtype = FPDF_ANNOT_CIRCLE;
    } else {
        return false;
    }

    // /Rect is stored as floats and drives the generated appearance stream. A value that is non-finite as a float
    // (1e39), absurdly large, or a degenerate box would write nan/inf/1e+30 tokens into the /AP and /Rect and
    // corrupt the saved file, so reject it before touching the document.
    constexpr double kMaxCoord = 1.0e6;
    constexpr double kMinExtent = 0.5;
    const double coords[4] = {item.left, item.top, item.right, item.bottom};
    for (const double v : coords) {
        if (!std::isfinite(v) || std::fabs(v) > kMaxCoord) {
            return false;
        }
    }
    // Reject reversed rectangles (right < left or top < bottom) and degenerate/hairline boxes (< 0.5 pt)
    if (item.right < item.left || item.top < item.bottom) {
        return false;
    }
    if ((item.right - item.left) < kMinExtent || (item.top - item.bottom) < kMinExtent) {
        return false;
    }

    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    // 1. Create the annotation in PDFium
    FPDF_ANNOTATION annot = FPDFPage_CreateAnnot(m_page, pdfiumSubtype);
    if (!annot) {
        return false;
    }
    const int annotIndex = FPDFPage_GetAnnotCount(m_page) - 1;
    auto failGeometric = [&]() {
        FPDFPage_CloseAnnot(annot);
        FPDFPage_RemoveAnnot(m_page, annotIndex);
        return false;
    };

    // 2. Set /Rect
    FS_RECTF rect{};
    rect.left = static_cast<float>(item.left);
    rect.top = static_cast<float>(item.top);
    rect.right = static_cast<float>(item.right);
    rect.bottom = static_cast<float>(item.bottom);
    if (!FPDFAnnot_SetRect(annot, &rect)) {
        return failGeometric();
    }

    // 3. Set Stroke Color (/C)
    uint32_t a = (item.colorArgb >> 24) & 0xFF;
    uint32_t r = (item.colorArgb >> 16) & 0xFF;
    uint32_t g = (item.colorArgb >> 8) & 0xFF;
    uint32_t b = item.colorArgb & 0xFF;
    if (a == 0 && item.colorArgb == 0) {
        if (item.subtype == AnnotationSubtype::Square) {
            r = 255; g = 0; b = 0; a = 255; // Default Red
        } else {
            r = 0; g = 0; b = 255; a = 255; // Default Blue
        }
    }
    if (!FPDFAnnot_SetColor(annot, FPDFANNOT_COLORTYPE_Color, r, g, b, a)) {
        return failGeometric();
    }

    // 4. Set Border (/BS)
    double effectiveBorderWidth = (item.borderWidth > 0.0) ? item.borderWidth : borderWidth;
    if (effectiveBorderWidth <= 0.0 || effectiveBorderWidth > 100.0 || !std::isfinite(effectiveBorderWidth)) {
        effectiveBorderWidth = 2.0;
    }
    FPDFAnnot_SetBorder(annot, 0.0f, 0.0f, static_cast<float>(effectiveBorderWidth));

    // 5. Set Flags (/F)
    uint32_t flags = item.flags ? item.flags : FPDF_ANNOT_FLAG_PRINT;
    if (!FPDFAnnot_SetFlags(annot, flags)) {
        return failGeometric();
    }

    // 6. Set /NM (unique identifier string)
    if (!item.name.isEmpty()) {
        const std::u16string u16 = item.name.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "NM", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) {
            return failGeometric();
        }
    }

    // 7. Set /Contents
    if (!item.contents.isEmpty()) {
        const std::u16string u16 = item.contents.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "Contents", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) {
            return failGeometric();
        }
    }

    // 8. Set /T (Author)
    if (!item.author.isEmpty()) {
        const std::u16string u16 = item.author.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "T", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) {
            return failGeometric();
        }
    }

    // 9. Generate appearance stream (/AP)
    FPDF_BITMAP appearanceBitmap = FPDFBitmap_Create(1, 1, 0);
    if (!appearanceBitmap) return failGeometric();
    FPDF_RenderPageBitmap(appearanceBitmap, m_page, 0, 0, 1, 1, 0, FPDF_ANNOT);
    FPDFBitmap_Destroy(appearanceBitmap);
    if (FPDFAnnot_GetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL, nullptr, 0) <= sizeof(FPDF_WCHAR)) {
        return failGeometric();
    }

    FPDFPage_CloseAnnot(annot);
    return true;
}

bool PdfiumPage::addInkAnnotation(const AnnotationItem& item, double borderWidth) {
    if (!m_page || !item.isValid() || item.subtype != AnnotationSubtype::Ink) {
        return false;
    }
    if (item.inkStrokes.empty() || item.inkStrokes.size() > kMaxInkStrokes) {
        return false;
    }

    constexpr double kMaxCoord = 1.0e6;
    size_t totalPoints = 0;
    double minX = 1e9, maxX = -1e9, minY = 1e9, maxY = -1e9;
    bool hasAnyPoint = false;

    for (const auto& stroke : item.inkStrokes) {
        if (stroke.empty()) {
            return false;
        }
        totalPoints += stroke.size();
        if (totalPoints > kMaxInkPoints) {
            return false;
        }
        for (const auto& pt : stroke) {
            if (!pt.isValid() || std::fabs(pt.x) > kMaxCoord || std::fabs(pt.y) > kMaxCoord) {
                return false;
            }
            hasAnyPoint = true;
            minX = std::min(minX, pt.x);
            maxX = std::max(maxX, pt.x);
            minY = std::min(minY, pt.y);
            maxY = std::max(maxY, pt.y);
        }
    }
    if (!hasAnyPoint) {
        return false;
    }

    double effBw = (item.borderWidth > 0.0) ? item.borderWidth : borderWidth;
    if (effBw <= 0.0 || effBw > 100.0 || !std::isfinite(effBw)) {
        effBw = 2.0;
    }

    // Determine rect: either user provided or computed from stroke bounding box
    double rLeft = item.left, rBottom = item.bottom, rRight = item.right, rTop = item.top;
    if (rRight <= rLeft || rTop <= rBottom || std::fabs(rRight - rLeft) < 0.5 || std::fabs(rTop - rBottom) < 0.5) {
        rLeft = minX - effBw;
        rRight = maxX + effBw;
        rBottom = minY - effBw;
        rTop = maxY + effBw;
    }
    if (rRight <= rLeft || rTop <= rBottom) {
        rRight = rLeft + 1.0;
        rTop = rBottom + 1.0;
    }

    // Validate the final rectangle before converting it to floats for PDFium. Ink strokes may
    // be valid while a caller-supplied /Rect is finite but enormous; casting such bounds can
    // produce infinities in the PDF object. This also checks stroke-derived bounds after padding.
    const double rectCoords[4] = {rLeft, rBottom, rRight, rTop};
    for (const double v : rectCoords) {
        if (!std::isfinite(v) || std::fabs(v) > kMaxCoord) {
            return false;
        }
    }
    if (rRight <= rLeft || rTop <= rBottom ||
        (rRight - rLeft) < 0.5 || (rTop - rBottom) < 0.5) {
        return false;
    }

    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    // 1. Create annotation
    FPDF_ANNOTATION annot = FPDFPage_CreateAnnot(m_page, FPDF_ANNOT_INK);
    if (!annot) {
        return false;
    }
    const int annotIndex = FPDFPage_GetAnnotCount(m_page) - 1;
    auto failInk = [&]() {
        FPDFPage_CloseAnnot(annot);
        FPDFPage_RemoveAnnot(m_page, annotIndex);
        return false;
    };

    // 2. Set /Rect
    FS_RECTF rect{};
    rect.left = static_cast<float>(rLeft);
    rect.top = static_cast<float>(rTop);
    rect.right = static_cast<float>(rRight);
    rect.bottom = static_cast<float>(rBottom);
    if (!FPDFAnnot_SetRect(annot, &rect)) {
        return failInk();
    }

    // 3. Set Stroke Color (/C)
    uint32_t a = (item.colorArgb >> 24) & 0xFF;
    uint32_t r = (item.colorArgb >> 16) & 0xFF;
    uint32_t g = (item.colorArgb >> 8) & 0xFF;
    uint32_t b = item.colorArgb & 0xFF;
    if (a == 0 && item.colorArgb == 0) {
        // Default Ink color: Black
        r = 0; g = 0; b = 0; a = 255;
    }
    if (!FPDFAnnot_SetColor(annot, FPDFANNOT_COLORTYPE_Color, r, g, b, a)) {
        return failInk();
    }

    // 4. Set Border width (/BS)
    FPDFAnnot_SetBorder(annot, 0.0f, 0.0f, static_cast<float>(effBw));

    // 5. Add Ink strokes (/InkList)
    for (const auto& stroke : item.inkStrokes) {
        std::vector<FS_POINTF> pts;
        pts.reserve(stroke.size());
        for (const auto& pt : stroke) {
            pts.push_back({static_cast<float>(pt.x), static_cast<float>(pt.y)});
        }
        if (FPDFAnnot_AddInkStroke(annot, pts.data(), pts.size()) < 0) {
            return failInk();
        }
    }

    // 6. Set Flags (/F)
    uint32_t flags = item.flags ? item.flags : FPDF_ANNOT_FLAG_PRINT;
    if (!FPDFAnnot_SetFlags(annot, flags)) {
        return failInk();
    }

    // 7. Set /NM (unique identifier string)
    if (!item.name.isEmpty()) {
        const std::u16string u16 = item.name.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "NM", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) {
            return failInk();
        }
    }

    // 8. Set /Contents
    if (!item.contents.isEmpty()) {
        const std::u16string u16 = item.contents.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "Contents", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) {
            return failInk();
        }
    }

    // 9. Set /T (Author)
    if (!item.author.isEmpty()) {
        const std::u16string u16 = item.author.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "T", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) {
            return failInk();
        }
    }

    // 10. Generate appearance stream (/AP)
    FPDF_BITMAP appearanceBitmap = FPDFBitmap_Create(1, 1, 0);
    if (!appearanceBitmap) return failInk();
    FPDF_RenderPageBitmap(appearanceBitmap, m_page, 0, 0, 1, 1, 0, FPDF_ANNOT);
    FPDFBitmap_Destroy(appearanceBitmap);
    if (FPDFAnnot_GetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL, nullptr, 0) <= sizeof(FPDF_WCHAR)) {
        return failInk();
    }

    FPDFPage_CloseAnnot(annot);
    return true;
}

bool PdfiumPage::addFreeTextAnnotation(const AnnotationItem& item, double fontSize) {
    if (!m_page || !item.isValid() || item.subtype != AnnotationSubtype::FreeText) {
        return false;
    }

    constexpr double kMaxCoord = 1.0e6;
    const double coords[4] = {item.left, item.bottom, item.right, item.top};
    for (const double v : coords) {
        if (!std::isfinite(v) || std::fabs(v) > kMaxCoord) {
            return false;
        }
    }
    if (item.right <= item.left || item.top <= item.bottom ||
        (item.right - item.left) < 0.5 || (item.top - item.bottom) < 0.5) {
        return false;
    }

    if (item.contents.isEmpty() || item.contents.size() > 32768) {
        return false;
    }

    // Text that comes with its own outlines is drawn from them; any other text must be something PDFium's built-in
    // font can draw, or the box would be created with part of its text missing.
    const bool drawnFromOutline = !item.textOutline.empty();
    if (!isValidTextOutline(item.textOutline) || (!drawnFromOutline && !drawableByBuiltInFont(item.contents))) {
        return false;
    }

    double effFontSize = (fontSize > 0.0 && fontSize <= 144.0 && std::isfinite(fontSize)) ? fontSize : 12.0;

    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    // 1. Create annotation
    FPDF_ANNOTATION annot = FPDFPage_CreateAnnot(m_page, FPDF_ANNOT_FREETEXT);
    if (!annot) {
        return false;
    }
    const int annotIndex = FPDFPage_GetAnnotCount(m_page) - 1;
    auto failFreeText = [&]() {
        FPDFPage_CloseAnnot(annot);
        FPDFPage_RemoveAnnot(m_page, annotIndex);
        return false;
    };

    // 2. Set /Rect
    FS_RECTF rect{};
    rect.left = static_cast<float>(item.left);
    rect.bottom = static_cast<float>(item.bottom);
    rect.right = static_cast<float>(item.right);
    rect.top = static_cast<float>(item.top);
    if (!FPDFAnnot_SetRect(annot, &rect)) {
        return failFreeText();
    }

    // 3. Set Color (/C)
    uint32_t a = (item.colorArgb >> 24) & 0xFF;
    uint32_t r = (item.colorArgb >> 16) & 0xFF;
    uint32_t g = (item.colorArgb >> 8) & 0xFF;
    uint32_t b = item.colorArgb & 0xFF;
    if (a == 0 && item.colorArgb == 0) {
        // Default text color: Black
        r = 0; g = 0; b = 0; a = 255;
    }
    // NOTE: /C on a FreeText annotation is the BACKGROUND fill, not the text colour (that lives in /DA below).
    // Setting it to the text colour painted an opaque block of the same colour over the page and hid the text.
    (void)a;

    // 4. Set Default Appearance (/DA)
    double rf = r / 255.0;
    double gf = g / 255.0;
    double bf = b / 255.0;
    QString daString = QStringLiteral("/Helv %1 Tf %2 %3 %4 rg")
        .arg(effFontSize)
        .arg(rf, 0, 'f', 3)
        .arg(gf, 0, 'f', 3)
        .arg(bf, 0, 'f', 3);
    const std::u16string daU16 = daString.toStdU16String();
    if (!FPDFAnnot_SetStringValue(annot, "DA", reinterpret_cast<FPDF_WIDESTRING>(daU16.c_str()))) {
        return failFreeText();
    }

    // 5. Set Border width (/BS) if specified
    if (item.borderWidth > 0.0 && item.borderWidth <= 100.0 && std::isfinite(item.borderWidth)) {
        FPDFAnnot_SetBorder(annot, 0.0f, 0.0f, static_cast<float>(item.borderWidth));
    }

    // 6. Set Flags (/F)
    uint32_t flags = item.flags ? item.flags : FPDF_ANNOT_FLAG_PRINT;
    if (!FPDFAnnot_SetFlags(annot, flags)) {
        return failFreeText();
    }

    // 7. Set /NM (unique identifier string)
    if (!item.name.isEmpty()) {
        const std::u16string u16 = item.name.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "NM", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) {
            return failFreeText();
        }
    }

    // 8. Set /Contents
    const std::u16string contentsU16 = item.contents.toStdU16String();
    if (!FPDFAnnot_SetStringValue(annot, "Contents", reinterpret_cast<FPDF_WIDESTRING>(contentsU16.c_str()))) {
        return failFreeText();
    }

    // 9. Set /T (Author)
    if (!item.author.isEmpty()) {
        const std::u16string u16 = item.author.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "T", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) {
            return failFreeText();
        }
    }

    // 10. Appearance stream (/AP)
    if (drawnFromOutline) {
        // Our own appearance: once /AP exists PDFium does not generate one (so none of its Helvetica limits apply).
        const QByteArray content = freeTextAppearanceContent(item, rf, gf, bf);
        const std::u16string contentU16 = QString::fromLatin1(content).toStdU16String();
        if (!FPDFAnnot_SetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL,
                             reinterpret_cast<FPDF_WIDESTRING>(contentU16.c_str()))) {
            return failFreeText();
        }
    } else {
        // PDFium generates the appearance from /Contents and /DA while the page is rendered.
        FPDF_BITMAP appearanceBitmap = FPDFBitmap_Create(1, 1, 0);
        if (!appearanceBitmap) return failFreeText();
        FPDF_RenderPageBitmap(appearanceBitmap, m_page, 0, 0, 1, 1, 0, FPDF_ANNOT);
        FPDFBitmap_Destroy(appearanceBitmap);
    }
    if (FPDFAnnot_GetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL, nullptr, 0) <= sizeof(FPDF_WCHAR)) {
        return failFreeText();
    }

    FPDFPage_CloseAnnot(annot);
    return true;
}

static QByteArray stampAppearanceContent(const AnnotationItem& item, double r, double g, double b) {
    QByteArray out;
    out.reserve(static_cast<qsizetype>(item.textOutline.size()) * 14 + 256);
    out += "q\n";
    const QByteArray color = pdfNumber(r) + " " + pdfNumber(g) + " " + pdfNumber(b);
    const double bw = (item.borderWidth > 0.0 && item.borderWidth <= 100.0 && std::isfinite(item.borderWidth))
                      ? item.borderWidth : 2.0;
    const double half = bw / 2.0;
    const double w = (item.right - item.left) - bw;
    const double h = (item.top - item.bottom) - bw;
    if (w > 0.0 && h > 0.0) {
        out += color + " RG " + pdfNumber(bw) + " w " + pdfNumber(item.left + half) + " " +
               pdfNumber(item.bottom + half) + " " + pdfNumber(w) + " " + pdfNumber(h) + " re S\n";
    }
    out += color + " rg\n";
    const auto& path = item.textOutline;
    for (size_t i = 0; i < path.size();) {
        const auto& e = path[i];
        if (e.kind == AnnotationPathElement::Kind::CurveTo) {
            out += pdfNumber(path[i].x) + " " + pdfNumber(path[i].y) + " " + pdfNumber(path[i + 1].x) + " " +
                   pdfNumber(path[i + 1].y) + " " + pdfNumber(path[i + 2].x) + " " + pdfNumber(path[i + 2].y) + " c\n";
            i += 3;
        } else {
            out += pdfNumber(e.x) + " " + pdfNumber(e.y) +
                   (e.kind == AnnotationPathElement::Kind::MoveTo ? " m\n" : " l\n");
            ++i;
        }
    }
    if (!path.empty()) {
        out += "f\n";
    }
    out += "Q\n";
    return out;
}

bool PdfiumPage::addStampAnnotation(const AnnotationItem& item) {
    if (!m_page || !item.isValid() || item.subtype != AnnotationSubtype::Stamp) {
        return false;
    }
    if (!isValidNewAnnotationPayload(item)) {
        return false;
    }

    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    const int annotIndex = FPDFPage_GetAnnotCount(m_page);
    FPDF_ANNOTATION annot = FPDFPage_CreateAnnot(m_page, FPDF_ANNOT_STAMP);
    if (!annot) {
        return false;
    }

    auto failStamp = [this, annotIndex, annot]() {
        FPDFPage_CloseAnnot(annot);
        FPDFPage_RemoveAnnot(m_page, annotIndex);
        return false;
    };

    // 1. Set /Rect (left, top, right, bottom order in FS_RECTF)
    FS_RECTF rect{};
    rect.left = static_cast<float>(item.left);
    rect.top = static_cast<float>(item.top);
    rect.right = static_cast<float>(item.right);
    rect.bottom = static_cast<float>(item.bottom);
    if (!FPDFAnnot_SetRect(annot, &rect)) {
        return failStamp();
    }

    // 2. Set Stroke/Fill Color (/C)
    double r = 0.0, g = 0.0, b = 0.0;
    if (item.hasColor) {
        r = ((item.colorArgb >> 16) & 0xFF) / 255.0;
        g = ((item.colorArgb >> 8) & 0xFF) / 255.0;
        b = (item.colorArgb & 0xFF) / 255.0;
        unsigned int ri = (item.colorArgb >> 16) & 0xFF;
        unsigned int gi = (item.colorArgb >> 8) & 0xFF;
        unsigned int bi = item.colorArgb & 0xFF;
        unsigned int ai = (item.colorArgb >> 24) & 0xFF;
        FPDFAnnot_SetColor(annot, FPDFANNOT_COLORTYPE_Color, ri, gi, bi, ai);
    } else {
        // Default stamp color: Red
        r = 0.8; g = 0.0; b = 0.0;
        FPDFAnnot_SetColor(annot, FPDFANNOT_COLORTYPE_Color, 204, 0, 0, 255);
    }

    // 3. Set Flags (/F)
    uint32_t flags = item.flags ? item.flags : FPDF_ANNOT_FLAG_PRINT;
    if (!FPDFAnnot_SetFlags(annot, flags)) {
        return failStamp();
    }

    // 4. Set /NM
    if (!item.name.isEmpty()) {
        const std::u16string u16 = item.name.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "NM", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) {
            return failStamp();
        }
    }

    // 5. Set /Contents
    if (!item.contents.isEmpty()) {
        const std::u16string u16 = item.contents.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "Contents", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) {
            return failStamp();
        }
    }

    // 6. Set /T (Author)
    if (!item.author.isEmpty()) {
        const std::u16string u16 = item.author.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "T", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) {
            return failStamp();
        }
    }

    // 7. Write appearance stream (/AP) in page coordinates
    const QByteArray apContent = stampAppearanceContent(item, r, g, b);
    const std::u16string apU16 = QString::fromLatin1(apContent).toStdU16String();
    if (!FPDFAnnot_SetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL,
                         reinterpret_cast<FPDF_WIDESTRING>(apU16.c_str()))) {
        return failStamp();
    }

    if (FPDFAnnot_GetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL, nullptr, 0) <= sizeof(FPDF_WCHAR)) {
        return failStamp();
    }

    FPDFPage_CloseAnnot(annot);
    return true;
}

bool PdfiumPage::addFileAttachmentAnnotation(const AnnotationItem& item) {
    if (!m_page || !m_doc || !item.isValid() || item.subtype != AnnotationSubtype::FileAttachment) {
        return false;
    }
    if (!isValidNewAnnotationPayload(item)) {
        return false;
    }

    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    const int annotIndex = FPDFPage_GetAnnotCount(m_page);
    FPDF_ANNOTATION annot = FPDFPage_CreateAnnot(m_page, FPDF_ANNOT_FILEATTACHMENT);
    if (!annot) {
        return false;
    }

    auto failAttachment = [this, annotIndex, annot]() {
        FPDFPage_CloseAnnot(annot);
        FPDFPage_RemoveAnnot(m_page, annotIndex);
        return false;
    };

    // 1. Set /Rect
    FS_RECTF rect{};
    rect.left = static_cast<float>(item.left);
    rect.top = static_cast<float>(item.top);
    rect.right = static_cast<float>(item.right);
    rect.bottom = static_cast<float>(item.bottom);
    if (!FPDFAnnot_SetRect(annot, &rect)) {
        return failAttachment();
    }

    // 2. Set Color (/C)
    if (item.hasColor) {
        unsigned int r = (item.colorArgb >> 16) & 0xFF;
        unsigned int g = (item.colorArgb >> 8) & 0xFF;
        unsigned int b = item.colorArgb & 0xFF;
        unsigned int a = (item.colorArgb >> 24) & 0xFF;
        FPDFAnnot_SetColor(annot, FPDFANNOT_COLORTYPE_Color, r, g, b, a);
    }

    // 3. Set Flags (/F)
    uint32_t flags = item.flags ? item.flags : (FPDF_ANNOT_FLAG_PRINT | FPDF_ANNOT_FLAG_NOZOOM | FPDF_ANNOT_FLAG_NOROTATE);
    if (!FPDFAnnot_SetFlags(annot, flags)) {
        return failAttachment();
    }

    // 4. Set /NM
    if (!item.name.isEmpty()) {
        const std::u16string u16 = item.name.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "NM", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) {
            return failAttachment();
        }
    }

    // 5. Set /Contents
    if (!item.contents.isEmpty()) {
        const std::u16string u16 = item.contents.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "Contents", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) {
            return failAttachment();
        }
    }

    // 6. Set /T (Author)
    if (!item.author.isEmpty()) {
        const std::u16string u16 = item.author.toStdU16String();
        if (!FPDFAnnot_SetStringValue(annot, "T", reinterpret_cast<FPDF_WIDESTRING>(u16.c_str()))) {
            return failAttachment();
        }
    }

    // 7. Add File Attachment payload
    const std::u16string fileNameU16 = item.attachmentFileName.toStdU16String();
    FPDF_ATTACHMENT att = FPDFAnnot_AddFileAttachment(annot, reinterpret_cast<FPDF_WIDESTRING>(fileNameU16.c_str()));
    if (!att) {
        return failAttachment();
    }

    if (!FPDFAttachment_SetFile(att, m_doc.get(), item.binaryPayload.constData(), static_cast<unsigned long>(item.binaryPayload.size()))) {
        return failAttachment();
    }

    FPDFPage_CloseAnnot(annot);
    return true;
}

int PdfiumPage::removeAnnotationByName(const QString& name) {
    if (!m_page || name.isEmpty() || name.size() > 256) {
        return 0;
    }
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    const std::u16string wanted = name.toStdU16String();
    int removed = 0;
    // Walk backwards so removal does not shift the indices still to be visited.
    for (int i = FPDFPage_GetAnnotCount(m_page) - 1; i >= 0; --i) {
        FPDF_ANNOTATION annot = FPDFPage_GetAnnot(m_page, i);
        if (!annot) {
            continue;
        }
        bool match = false;
        if (FPDFAnnot_HasKey(annot, "NM")) {
            const unsigned long needed = FPDFAnnot_GetStringValue(annot, "NM", nullptr, 0);
            // Only compare values of the expected size; anything else cannot equal `wanted`.
            if (needed == (wanted.size() + 1) * 2) {
                std::vector<unsigned short> buf(needed / 2 + 1, 0);
                const unsigned long got = FPDFAnnot_GetStringValue(annot, "NM", reinterpret_cast<FPDF_WCHAR*>(buf.data()),
                                                                   static_cast<unsigned long>(buf.size() * 2));
                match = (got == needed) &&
                        std::u16string(reinterpret_cast<const char16_t*>(buf.data()), wanted.size()) == wanted;
            }
        }
        FPDFPage_CloseAnnot(annot);
        if (match && FPDFPage_RemoveAnnot(m_page, i)) {
            ++removed;
        }
    }
    return removed;
}

FlattenResult PdfiumPage::flatten(FlattenMode mode) {
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
    if (!m_page) {
        return FlattenResult::Failed;
    }
    if (m_form && m_form->handle) {
        FORM_ForceToKillFocus(m_form->handle);
    }
    const int flag = (mode == FlattenMode::Print) ? FLAT_PRINT : FLAT_NORMALDISPLAY;
    const int res = FPDFPage_Flatten(m_page, flag);
    if (res == FLATTEN_SUCCESS) {
        return FlattenResult::Success;
    } else if (res == FLATTEN_NOTHINGTODO) {
        return FlattenResult::NothingToDo;
    }
    return FlattenResult::Failed;
}

} // namespace pdf

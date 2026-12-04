#pragma once

#include "engine/PageGeometry.h"
#include <fpdf_edit.h>
#include <fpdf_ppo.h>
#include <fpdf_transformpage.h>
#include <fpdfview.h>
#include <cmath>

namespace pdf {

inline bool readPdfiumPageGeometry(FPDF_PAGE page, PageGeometry& geometry,
                                   FPDF_DOCUMENT doc = nullptr, int pageIndex = -1,
                                   bool resolveInheritedMediaBox = true,
                                   const PageRect* cachedInheritedMediaBox = nullptr,
                                   bool* outResolvedInheritedMediaBox = nullptr) {
    if (outResolvedInheritedMediaBox) {
        *outResolvedInheritedMediaBox = false;
    }
    if (!page) {
        return false;
    }
    FS_RECTF visible{};
    if (!FPDF_GetPageBoundingBox(page, &visible)) {
        return false;
    }

    float mediaLeft = 0.0f;
    float mediaBottom = 0.0f;
    float mediaRight = 0.0f;
    float mediaTop = 0.0f;
    bool hasMedia =
        FPDFPage_GetMediaBox(page, &mediaLeft, &mediaBottom, &mediaRight, &mediaTop) != 0;
    bool mediaBoxUnresolved = false;

    if (!hasMedia && cachedInheritedMediaBox) {
        mediaLeft = static_cast<float>(cachedInheritedMediaBox->left);
        mediaBottom = static_cast<float>(cachedInheritedMediaBox->bottom);
        mediaRight = static_cast<float>(cachedInheritedMediaBox->right);
        mediaTop = static_cast<float>(cachedInheritedMediaBox->top);
        hasMedia = true;
    } else if (!hasMedia && resolveInheritedMediaBox && doc && pageIndex >= 0) {
        FPDF_DOCUMENT tmpDoc = FPDF_CreateNewDocument();
        if (tmpDoc) {
            int idx = pageIndex;
            if (FPDF_ImportPagesByIndex(tmpDoc, doc, &idx, 1, 0)) {
                FPDF_PAGE imported = FPDF_LoadPage(tmpDoc, 0);
                if (imported) {
                    hasMedia = FPDFPage_GetMediaBox(imported, &mediaLeft, &mediaBottom,
                                                    &mediaRight, &mediaTop) != 0;
                    FPDF_ClosePage(imported);
                }
            }
            FPDF_CloseDocument(tmpDoc);
        }
        if (hasMedia && outResolvedInheritedMediaBox) {
            *outResolvedInheritedMediaBox = true;
        }
    }

    if (!hasMedia) {
        mediaLeft = visible.left;
        mediaBottom = visible.bottom;
        mediaRight = visible.right;
        mediaTop = visible.top;
        if (!resolveInheritedMediaBox) {
            mediaBoxUnresolved = true;
        }
    }

    geometry.left = visible.left;
    geometry.bottom = visible.bottom;
    geometry.right = visible.right;
    geometry.top = visible.top;
    geometry.mediaLeft = mediaLeft;
    geometry.mediaBottom = mediaBottom;
    geometry.mediaRight = mediaRight;
    geometry.mediaTop = mediaTop;
    geometry.rotation = FPDFPage_GetRotation(page);

    float cropLeft = 0.0f;
    float cropBottom = 0.0f;
    float cropRight = 0.0f;
    float cropTop = 0.0f;
    const bool hasOwnCrop =
        FPDFPage_GetCropBox(page, &cropLeft, &cropBottom, &cropRight, &cropTop) != 0;
    constexpr double kEps = 1e-4;
    const bool differsFromMedia =
        std::abs(geometry.left - geometry.mediaLeft) > kEps ||
        std::abs(geometry.bottom - geometry.mediaBottom) > kEps ||
        std::abs(geometry.right - geometry.mediaRight) > kEps ||
        std::abs(geometry.top - geometry.mediaTop) > kEps;
    geometry.hasExplicitCrop = hasOwnCrop || differsFromMedia;
    geometry.mediaBoxUnresolved = mediaBoxUnresolved;
    geometry.isPlaceholder = false;
    return geometry.isValid();
}

} // namespace pdf

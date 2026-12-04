#include "ViewerCropController.h"
#include "engine/PageCrop.h"

#include <QPainterPath>
#include <QPen>
#include <algorithm>
#include <cmath>

namespace ui {

bool ViewerCropController::setMode(bool enabled) noexcept {
    if (m_mode == enabled) {
        return false;
    }
    m_mode = enabled;
    resetDrag();
    clearPending();
    return true;
}

pdf::PageRect ViewerCropController::pendingDisplayRect() const noexcept {
    if (!m_hasPending) {
        return {};
    }
    return pdf::PageRect{
        m_pendingRect.left(),
        m_pendingRect.bottom(),
        m_pendingRect.right(),
        m_pendingRect.top()
    };
}

void ViewerCropController::beginDrag(int page, const QPointF& docPos) noexcept {
    clearPending();
    m_isDragging = true;
    m_dragStartPage = page;
    m_dragStartDocPos = docPos;
    m_dragCurrentDocPos = docPos;
}

void ViewerCropController::updateDrag(const QPointF& docPos) noexcept {
    m_dragCurrentDocPos = docPos;
}

void ViewerCropController::resetDrag() noexcept {
    m_isDragging = false;
    m_dragStartPage = -1;
}

void ViewerCropController::clearPending() noexcept {
    m_hasPending = false;
    m_pendingPage = -1;
    m_pendingRect = QRectF();
}

bool ViewerCropController::computeClampedPageRect(const layout::DocumentLayout& layout, int page,
                                                  const QPointF& startDocPos, const QPointF& endDocPos,
                                                  QRectF& outPageRect) noexcept {
    if (page < 0 || page >= layout.pageCount()) {
        return false;
    }
    const auto sx = static_cast<int64_t>(std::round(startDocPos.x()));
    const auto sy = static_cast<int64_t>(std::round(startDocPos.y()));
    const auto ex = static_cast<int64_t>(std::round(endDocPos.x()));
    const auto ey = static_cast<int64_t>(std::round(endDocPos.y()));

    double ax = 0.0;
    double ay = 0.0;
    double bx = 0.0;
    double by = 0.0;
    if (!layout.documentToPagePoints(page, sx, sy, ax, ay) ||
        !layout.documentToPagePoints(page, ex, ey, bx, by)) {
        return false;
    }

    const auto& pl = layout.getPageLayout(page);
    const double x0 = std::clamp(std::min(ax, bx), 0.0, pl.widthPoints);
    const double y0 = std::clamp(std::min(ay, by), 0.0, pl.heightPoints);
    const double x1 = std::clamp(std::max(ax, bx), 0.0, pl.widthPoints);
    const double y1 = std::clamp(std::max(ay, by), 0.0, pl.heightPoints);
    outPageRect = QRectF(x0, y0, x1 - x0, y1 - y0);
    return true;
}

bool ViewerCropController::finishDrag(const layout::DocumentLayout& layout, bool documentOpen,
                                      bool* outTooSmall) noexcept {
    if (outTooSmall) {
        *outTooSmall = false;
    }
    const int page = m_dragStartPage;
    resetDrag();
    if (!documentOpen || page < 0 || page >= layout.pageCount()) {
        clearPending();
        return false;
    }

    QRectF pageRect;
    if (!computeClampedPageRect(layout, page, m_dragStartDocPos, m_dragCurrentDocPos, pageRect)) {
        clearPending();
        return false;
    }

    if (pageRect.width() < kMinUiCropPoints || pageRect.height() < kMinUiCropPoints) {
        if (outTooSmall && (pageRect.width() >= 2.0 || pageRect.height() >= 2.0)) {
            *outTooSmall = true;
        }
        clearPending();
        return false;
    }

    const auto& pl = layout.getPageLayout(page);
    pdf::PageRect candidateCrop;
    const pdf::PageRect displayRect{pageRect.left(), pageRect.bottom(), pageRect.right(), pageRect.top()};
    if (!pdf::displayRectToCropBox(pl.geometry, displayRect, candidateCrop)) {
        clearPending();
        return false;
    }

    m_hasPending = true;
    m_pendingPage = page;
    m_pendingRect = pageRect;
    return true;
}

bool ViewerCropController::mapPageRectToViewport(const layout::DocumentLayout& layout, int page,
                                                 const QRectF& pageRect, int64_t scrollDocX,
                                                 int64_t scrollDocY, QRectF& outBox) noexcept {
    int64_t d0x = 0;
    int64_t d0y = 0;
    int64_t d1x = 0;
    int64_t d1y = 0;
    if (!layout.pagePointsToDocument(page, pageRect.left(), pageRect.top(), d0x, d0y) ||
        !layout.pagePointsToDocument(page, pageRect.right(), pageRect.bottom(), d1x, d1y)) {
        return false;
    }
    const int64_t minX = std::min(d0x, d1x);
    const int64_t maxX = std::max(d0x, d1x);
    const int64_t minY = std::min(d0y, d1y);
    const int64_t maxY = std::max(d0y, d1y);
    outBox = QRectF(static_cast<qreal>(minX - scrollDocX),
                    static_cast<qreal>(minY - scrollDocY),
                    static_cast<qreal>(maxX - minX),
                    static_cast<qreal>(maxY - minY));
    return true;
}

void ViewerCropController::drawOverlays(QPainter& painter, const layout::DocumentLayout& layout,
                                        const layout::ViewportRange& visPages,
                                        int64_t scrollDocX, int64_t scrollDocY) const {
    if (!m_mode || !visPages.isValid()) {
        return;
    }

    int targetPage = -1;
    QRectF targetRect;
    bool meetsMinSize = true;
    bool isActiveDrag = false;

    if (m_isDragging && m_dragStartPage >= 0) {
        if (!computeClampedPageRect(layout, m_dragStartPage, m_dragStartDocPos,
                                    m_dragCurrentDocPos, targetRect)) {
            return;
        }
        targetPage = m_dragStartPage;
        meetsMinSize = (targetRect.width() >= kMinUiCropPoints &&
                        targetRect.height() >= kMinUiCropPoints);
        isActiveDrag = true;
    } else if (m_hasPending && m_pendingPage >= 0) {
        targetPage = m_pendingPage;
        targetRect = m_pendingRect;
    } else {
        return;
    }

    if (targetPage < visPages.firstVisiblePage || targetPage > visPages.lastVisiblePage ||
        targetPage >= layout.pageCount()) {
        return;
    }

    const auto& pl = layout.getPageLayout(targetPage);
    QRectF pageBox;
    QRectF cropBox;
    if (!mapPageRectToViewport(layout, targetPage,
                               QRectF(0.0, 0.0, pl.widthPoints, pl.heightPoints),
                               scrollDocX, scrollDocY, pageBox) ||
        !mapPageRectToViewport(layout, targetPage, targetRect, scrollDocX, scrollDocY, cropBox)) {
        return;
    }

    painter.save();
    QPainterPath dimPath;
    dimPath.setFillRule(Qt::OddEvenFill);
    dimPath.addRect(pageBox);
    dimPath.addRect(cropBox);
    painter.fillPath(dimPath, QColor(0, 0, 0, isActiveDrag ? 128 : 144));

    const QColor strokeColor = meetsMinSize ? QColor(25, 118, 210) : QColor(211, 47, 47);
    QPen pen(strokeColor, 2.0, isActiveDrag ? Qt::DashLine : Qt::SolidLine);
    painter.setPen(pen);
    painter.drawRect(cropBox);

    if (!isActiveDrag && meetsMinSize) {
        constexpr qreal handleHalf = 4.0;
        const QPointF corners[4] = {
            cropBox.topLeft(), cropBox.topRight(), cropBox.bottomLeft(), cropBox.bottomRight()
        };
        painter.setBrush(Qt::white);
        painter.setPen(QPen(strokeColor, 1.5));
        for (const QPointF& corner : corners) {
            painter.drawRect(QRectF(corner.x() - handleHalf, corner.y() - handleHalf,
                                    handleHalf * 2.0, handleHalf * 2.0));
        }
    }
    painter.restore();
}

} // namespace ui

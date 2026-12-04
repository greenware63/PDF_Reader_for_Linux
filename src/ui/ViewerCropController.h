#pragma once

#include "engine/PageGeometry.h"
#include "layout/DocumentLayout.h"

#include <QPainter>
#include <QPointF>
#include <QRectF>
#include <cstdint>

namespace ui {

/**
 * @brief Encapsulates interactive page-crop mode state, drag-selection math,
 * preview overlay rendering, and the >= 10 pt UI crop threshold.
 */
class ViewerCropController {
public:
    static constexpr double kMinUiCropPoints = 10.0;

    ViewerCropController() = default;
    ~ViewerCropController() = default;

    bool isMode() const noexcept { return m_mode; }
    bool setMode(bool enabled) noexcept;

    bool isDragging() const noexcept { return m_isDragging; }
    bool hasPendingCrop() const noexcept { return m_hasPending; }
    int pendingPage() const noexcept { return m_pendingPage; }
    pdf::PageRect pendingDisplayRect() const noexcept;

    void beginDrag(int page, const QPointF& docPos) noexcept;
    void updateDrag(const QPointF& docPos) noexcept;
    void resetDrag() noexcept;
    void clearPending() noexcept;

    bool finishDrag(const layout::DocumentLayout& layout, bool documentOpen,
                    bool* outTooSmall = nullptr) noexcept;

    void drawOverlays(QPainter& painter, const layout::DocumentLayout& layout,
                      const layout::ViewportRange& visPages,
                      int64_t scrollDocX, int64_t scrollDocY) const;

private:
    static bool computeClampedPageRect(const layout::DocumentLayout& layout, int page,
                                       const QPointF& startDocPos, const QPointF& endDocPos,
                                       QRectF& outPageRect) noexcept;
    static bool mapPageRectToViewport(const layout::DocumentLayout& layout, int page,
                                      const QRectF& pageRect, int64_t scrollDocX,
                                      int64_t scrollDocY, QRectF& outBox) noexcept;

    bool m_mode{false};
    bool m_isDragging{false};
    int m_dragStartPage{-1};
    QPointF m_dragStartDocPos;
    QPointF m_dragCurrentDocPos;

    bool m_hasPending{false};
    int m_pendingPage{-1};
    QRectF m_pendingRect;
};

} // namespace ui

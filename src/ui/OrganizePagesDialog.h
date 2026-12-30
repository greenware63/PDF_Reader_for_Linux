#pragma once

#include "PageOrganizePlan.h"
#include <QDialog>
#include <QIcon>
#include <QImage>
#include <QPointer>
#include <cstddef>
#include <cstdint>
#include <list>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

class QLabel;
class QListWidget;
class QListWidgetItem;
class QPushButton;
class QDialogButtonBox;

namespace ui {

class PdfViewerWidget;

/**
 * @brief Modal dialog for staging page reorder, delete, and rotation operations.
 * Requests unrotated thumbnails lazily only for visible items, shares a single placeholder icon,
 * and bounds decoded raw thumbnails with an LRU cache.
 */
class OrganizePagesDialog : public QDialog {
    Q_OBJECT

public:
    static constexpr size_t kMaxCachedThumbnails = 256;

    explicit OrganizePagesDialog(PdfViewerWidget* viewer, QWidget* parent = nullptr);
    ~OrganizePagesDialog() override;

    const std::vector<pdf::PageSpec>& pageSpecs() const noexcept { return m_plan.pageSpecs(); }
    const PageOrganizePlan& plan() const noexcept { return m_plan; }
    void setSignatureImpactNotice(const QString& notice);
    QString signatureImpactNotice() const;
    size_t rawThumbnailCacheSize() const noexcept { return m_rawThumbnails.size(); }
    size_t requestedThumbnailCount() const noexcept { return m_requestedThumbnails.size(); }
    void injectThumbnailForTesting(int pageIndex, const QImage& image);
    bool insertSecondaryPagesForTesting(const QString& path, const QString& canonicalPath,
                                        const QString& displayName, int pageCount,
                                        int firstPageZeroBased, int lastPageZeroBased,
                                        int insertPosition);

protected:
    void showEvent(QShowEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;

private Q_SLOTS:
    void requestVisibleThumbnails();
    void onThumbnailReady(int pageIndex, const QImage& image);
    void onThumbnailFailed(int pageIndex);
    void onRotateClockwise();
    void onRotateCounterClockwise();
    void onDeleteSelected();
    void onResetPlan();
    void onInsertPagesFromFile();
    void onRowsMoved();
    void updateControls();

private:
    bool stageSecondaryPageRange(const QString& path, const QString& canonicalPath,
                                 const QString& displayName, int pageCount,
                                 int firstPageZeroBased, int lastPageZeroBased,
                                 int insertPosition, QString* errorTitle = nullptr,
                                 QString* errorMessage = nullptr);
    void rebuildListFromPlan();
    void updateSourcesList();
    void updateItemVisual(QListWidgetItem* item, const pdf::PageSpec& spec);
    void cacheThumbnail(int pageIndex, const QImage& image);
    std::vector<int> selectedRowsDescending() const;
    std::vector<int> selectedRowsAscending() const;

    QPointer<PdfViewerWidget> m_viewer;
    uint64_t m_organizeTag{0};
    PageOrganizePlan m_plan;
    QIcon m_placeholderIcon;
    QIcon m_importedPlaceholderIcon;
    QListWidget* m_listWidget{nullptr};
    QListWidget* m_sourcesList{nullptr};
    QPushButton* m_insertBtn{nullptr};
    QPushButton* m_rotateCcwBtn{nullptr};
    QPushButton* m_rotateCwBtn{nullptr};
    QPushButton* m_deleteBtn{nullptr};
    QPushButton* m_resetBtn{nullptr};
    QLabel* m_signatureNoticeLabel{nullptr};
    QDialogButtonBox* m_buttonBox{nullptr};

    std::list<int> m_thumbnailLru;
    std::unordered_map<int, std::pair<QImage, std::list<int>::iterator>> m_rawThumbnails;
    std::unordered_set<int> m_requestedThumbnails;
};

} // namespace ui

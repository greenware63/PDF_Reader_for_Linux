#include "OrganizePagesDialog.h"
#include "PdfViewerWidget.h"
#include "SecondaryDocumentProbe.h"

#include <QAbstractItemView>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QMessageBox>
#include <QPainter>
#include <QPixmap>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollBar>
#include <QStandardItem>
#include <QStandardItemModel>
#include <QSpinBox>
#include <QTimer>
#include <QTransform>
#include <QVBoxLayout>
#include <algorithm>

namespace ui {

OrganizePagesDialog::OrganizePagesDialog(PdfViewerWidget* viewer, QWidget* parent)
    : QDialog(parent)
    , m_viewer(viewer)
    , m_plan(viewer ? viewer->pageCount() : 0) {
    setWindowTitle(tr("Organize Pages"));
    resize(760, 540);

    QPixmap placeholder(100, 130);
    placeholder.fill(QColor(245, 245, 245));
    QPainter painter(&placeholder);
    painter.setPen(QColor(180, 180, 180));
    painter.drawRect(0, 0, placeholder.width() - 1, placeholder.height() - 1);
    m_placeholderIcon = QIcon(placeholder);

    QPixmap importedPlaceholder(100, 130);
    importedPlaceholder.fill(QColor(235, 242, 250));
    QPainter importedPainter(&importedPlaceholder);
    importedPainter.setPen(QColor(105, 145, 190));
    importedPainter.drawRect(0, 0, importedPlaceholder.width() - 1, importedPlaceholder.height() - 1);
    m_importedPlaceholderIcon = QIcon(importedPlaceholder);

    auto* root = new QVBoxLayout(this);

    auto* toolbar = new QHBoxLayout();
    m_insertBtn = new QPushButton(tr("Insert Pages from File…"), this);
    m_insertBtn->setAccessibleName(tr("Insert pages from another PDF file"));
    m_rotateCcwBtn = new QPushButton(tr("Rotate &Left (CCW)"), this);
    m_rotateCcwBtn->setAccessibleName(tr("Rotate selected pages counter-clockwise"));
    m_rotateCwBtn = new QPushButton(tr("Rotate &Right (CW)"), this);
    m_rotateCwBtn->setAccessibleName(tr("Rotate selected pages clockwise"));
    m_deleteBtn = new QPushButton(tr("&Delete"), this);
    m_deleteBtn->setAccessibleName(tr("Delete selected pages"));
    m_resetBtn = new QPushButton(tr("Re&set"), this);
    m_resetBtn->setAccessibleName(tr("Reset page organization plan"));
    toolbar->addWidget(m_insertBtn);
    toolbar->addWidget(m_rotateCcwBtn);
    toolbar->addWidget(m_rotateCwBtn);
    toolbar->addWidget(m_deleteBtn);
    toolbar->addStretch();
    toolbar->addWidget(m_resetBtn);
    root->addLayout(toolbar);

    root->addWidget(new QLabel(tr("Imported sources:"), this));
    m_sourcesList = new QListWidget(this);
    m_sourcesList->setAccessibleName(tr("Imported secondary PDF sources"));
    m_sourcesList->setSelectionMode(QAbstractItemView::NoSelection);
    m_sourcesList->setMaximumHeight(78);
    root->addWidget(m_sourcesList);

    m_listWidget = new QListWidget(this);
    m_listWidget->setAccessibleName(tr("Document pages to organize"));
    m_listWidget->setViewMode(QListView::IconMode);
    m_listWidget->setIconSize(QSize(128, 160));
    m_listWidget->setGridSize(QSize(152, 200));
    m_listWidget->setMovement(QListView::Snap);
    m_listWidget->setDragDropMode(QAbstractItemView::InternalMove);
    m_listWidget->setDefaultDropAction(Qt::MoveAction);
    m_listWidget->setDragEnabled(true);
    m_listWidget->setAcceptDrops(true);
    m_listWidget->setDropIndicatorShown(true);
    m_listWidget->setResizeMode(QListView::Adjust);
    m_listWidget->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_listWidget->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_listWidget->setWordWrap(true);
    root->addWidget(m_listWidget, 1);

    m_signatureNoticeLabel = new QLabel(this);
    m_signatureNoticeLabel->setObjectName(QStringLiteral("organizeSignatureNotice"));
    m_signatureNoticeLabel->setTextFormat(Qt::PlainText);
    m_signatureNoticeLabel->setWordWrap(true);
    m_signatureNoticeLabel->setAccessibleName(tr("Signed document notice"));
    m_signatureNoticeLabel->setStyleSheet(QStringLiteral(
        "QLabel#organizeSignatureNotice {"
        "  background-color: #fff4e5;"
        "  color: #5c3c00;"
        "  border: 1px solid #d9822b;"
        "  border-radius: 4px;"
        "  padding: 6px 8px;"
        "}"));
    m_signatureNoticeLabel->hide();
    root->addWidget(m_signatureNoticeLabel);

    auto* noteLabel = new QLabel(
        tr("Drag pages to reorder, or select pages to rotate or delete. Organizing writes a new PDF copy."),
        this);
    noteLabel->setTextFormat(Qt::PlainText);
    noteLabel->setWordWrap(true);
    root->addWidget(noteLabel);

    m_buttonBox = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    if (auto* okBtn = m_buttonBox->button(QDialogButtonBox::Ok)) {
        okBtn->setAccessibleName(tr("Continue organizing pages"));
    }
    if (auto* cancelBtn = m_buttonBox->button(QDialogButtonBox::Cancel)) {
        cancelBtn->setAccessibleName(tr("Cancel organizing pages"));
    }
    root->addWidget(m_buttonBox);

    QWidget::setTabOrder(m_insertBtn, m_rotateCcwBtn);
    QWidget::setTabOrder(m_rotateCcwBtn, m_rotateCwBtn);
    QWidget::setTabOrder(m_rotateCwBtn, m_deleteBtn);
    QWidget::setTabOrder(m_deleteBtn, m_resetBtn);
    QWidget::setTabOrder(m_resetBtn, m_listWidget);
    QWidget::setTabOrder(m_listWidget, m_buttonBox);

    connect(m_rotateCcwBtn, &QPushButton::clicked, this, &OrganizePagesDialog::onRotateCounterClockwise);
    connect(m_rotateCwBtn, &QPushButton::clicked, this, &OrganizePagesDialog::onRotateClockwise);
    connect(m_deleteBtn, &QPushButton::clicked, this, &OrganizePagesDialog::onDeleteSelected);
    connect(m_resetBtn, &QPushButton::clicked, this, &OrganizePagesDialog::onResetPlan);
    connect(m_insertBtn, &QPushButton::clicked, this, &OrganizePagesDialog::onInsertPagesFromFile);
    connect(m_buttonBox, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(m_buttonBox, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(m_listWidget, &QListWidget::itemSelectionChanged, this, &OrganizePagesDialog::updateControls);
    connect(m_listWidget->model(), &QAbstractItemModel::rowsMoved, this, &OrganizePagesDialog::onRowsMoved);

    if (m_listWidget->verticalScrollBar()) {
        connect(m_listWidget->verticalScrollBar(), &QScrollBar::valueChanged, this, [this]() {
            QTimer::singleShot(10, this, &OrganizePagesDialog::requestVisibleThumbnails);
        });
    }

    if (m_viewer) {
        m_organizeTag = m_viewer->beginOrganizeThumbnailSession();
        connect(m_viewer, &PdfViewerWidget::organizeThumbnailReady,
                this, &OrganizePagesDialog::onThumbnailReady);
        connect(m_viewer, &PdfViewerWidget::organizeThumbnailFailed,
                this, &OrganizePagesDialog::onThumbnailFailed);
        connect(m_viewer, &PdfViewerWidget::pageGeometryChanged,
                this, [this](int pageIndex, const pdf::PageGeometry&) {
            if (auto it = m_rawThumbnails.find(pageIndex); it != m_rawThumbnails.end()) {
                m_thumbnailLru.erase(it->second.second);
                m_rawThumbnails.erase(it);
            }
            m_requestedThumbnails.erase(pageIndex);
            const auto& specs = m_plan.pageSpecs();
            for (int i = 0; i < m_listWidget->count() && i < static_cast<int>(specs.size()); ++i) {
                if (specs[static_cast<size_t>(i)].sourceId == 0 &&
                    specs[static_cast<size_t>(i)].sourceIndex == pageIndex) {
                    m_listWidget->item(i)->setIcon(m_placeholderIcon);
                }
            }
            requestVisibleThumbnails();
        });
    }

    rebuildListFromPlan();
    updateSourcesList();
    updateControls();
}

OrganizePagesDialog::~OrganizePagesDialog() {
    if (m_viewer && m_organizeTag != 0) {
        m_viewer->endOrganizeThumbnailSession(m_organizeTag);
    }
}

void OrganizePagesDialog::setSignatureImpactNotice(const QString& notice) {
    if (!m_signatureNoticeLabel) {
        return;
    }
    const QString clean = notice.trimmed();
    m_signatureNoticeLabel->setText(clean);
    m_signatureNoticeLabel->setVisible(!clean.isEmpty());
}

QString OrganizePagesDialog::signatureImpactNotice() const {
    return m_signatureNoticeLabel ? m_signatureNoticeLabel->text() : QString();
}

void OrganizePagesDialog::showEvent(QShowEvent* event) {
    QDialog::showEvent(event);
    requestVisibleThumbnails();
}

void OrganizePagesDialog::resizeEvent(QResizeEvent* event) {
    QDialog::resizeEvent(event);
    QTimer::singleShot(10, this, &OrganizePagesDialog::requestVisibleThumbnails);
}

void OrganizePagesDialog::rebuildListFromPlan() {
    m_listWidget->clear();
    const auto& specs = m_plan.pageSpecs();
    for (const auto& spec : specs) {
        auto* item = new QListWidgetItem(m_listWidget);
        item->setData(Qt::UserRole, spec.sourceIndex);
        item->setData(Qt::UserRole + 1, spec.sourceId);
        item->setFlags((item->flags() | Qt::ItemIsDragEnabled | Qt::ItemIsSelectable | Qt::ItemIsEnabled) &
                       ~Qt::ItemIsDropEnabled);
        updateItemVisual(item, spec);
    }
}

void OrganizePagesDialog::updateSourcesList() {
    m_sourcesList->clear();
    for (const auto& source : m_plan.secondarySources()) {
        m_sourcesList->addItem(tr("%1 (%2 pages available)")
                                   .arg(QString::fromStdString(source.displayName))
                                   .arg(source.pageCount));
    }
}

void OrganizePagesDialog::updateItemVisual(QListWidgetItem* item, const pdf::PageSpec& spec) {
    if (!item) {
        return;
    }
    QString text;
    if (spec.sourceId > 0 && spec.sourceId <= static_cast<int>(m_plan.secondarySources().size())) {
        const auto& source = m_plan.secondarySources()[static_cast<size_t>(spec.sourceId - 1)];
        text = tr("%1\nPage %2\nImported")
                   .arg(QString::fromStdString(source.displayName))
                   .arg(spec.sourceIndex + 1);
        if (spec.rotationDegrees != 0) {
            text += tr(" (%1°)").arg(spec.rotationDegrees);
        }
        item->setText(text);
        item->setIcon(m_importedPlaceholderIcon);
        item->setToolTip(tr("Imported from %1, page %2")
                             .arg(QString::fromStdString(source.displayName))
                             .arg(spec.sourceIndex + 1));
        return;
    }

    text = tr("Page %1").arg(spec.sourceIndex + 1);
    if (spec.rotationDegrees != 0) {
        text += tr(" (%1°)").arg(spec.rotationDegrees);
    }
    item->setText(text);
    item->setToolTip(text);

    auto it = m_rawThumbnails.find(spec.sourceIndex);
    if (it != m_rawThumbnails.end() && !it->second.first.isNull()) {
        m_thumbnailLru.splice(m_thumbnailLru.begin(), m_thumbnailLru, it->second.second);
        QImage img = it->second.first;
        if (spec.rotationDegrees != 0) {
            QTransform xf;
            xf.rotate(spec.rotationDegrees);
            img = img.transformed(xf, Qt::SmoothTransformation);
        }
        item->setIcon(QIcon(QPixmap::fromImage(img)));
    } else {
        item->setIcon(m_placeholderIcon);
    }
}

void OrganizePagesDialog::cacheThumbnail(int pageIndex, const QImage& image) {
    auto existing = m_rawThumbnails.find(pageIndex);
    if (existing != m_rawThumbnails.end()) {
        existing->second.first = image;
        m_thumbnailLru.splice(m_thumbnailLru.begin(), m_thumbnailLru, existing->second.second);
        return;
    }
    while (m_rawThumbnails.size() >= kMaxCachedThumbnails && !m_thumbnailLru.empty()) {
        const int evictPage = m_thumbnailLru.back();
        m_thumbnailLru.pop_back();
        m_rawThumbnails.erase(evictPage);
    }
    m_thumbnailLru.push_front(pageIndex);
    m_rawThumbnails.emplace(pageIndex, std::make_pair(image, m_thumbnailLru.begin()));
}

void OrganizePagesDialog::injectThumbnailForTesting(int pageIndex, const QImage& image) {
    m_requestedThumbnails.insert(pageIndex);
    onThumbnailReady(pageIndex, image);
}

std::vector<int> OrganizePagesDialog::selectedRowsDescending() const {
    auto rows = selectedRowsAscending();
    std::reverse(rows.begin(), rows.end());
    return rows;
}

std::vector<int> OrganizePagesDialog::selectedRowsAscending() const {
    std::vector<int> rows;
    for (int i = 0; i < m_listWidget->count(); ++i) {
        if (auto* it = m_listWidget->item(i); it && it->isSelected()) {
            rows.push_back(i);
        }
    }
    return rows;
}

void OrganizePagesDialog::onRotateClockwise() {
    const auto rows = selectedRowsAscending();
    bool changed = false;
    for (int row : rows) {
        if (m_plan.rotateClockwise(row)) {
            updateItemVisual(m_listWidget->item(row), m_plan.pageSpecs()[static_cast<size_t>(row)]);
            changed = true;
        }
    }
    if (changed) {
        updateControls();
    }
}

void OrganizePagesDialog::onRotateCounterClockwise() {
    const auto rows = selectedRowsAscending();
    bool changed = false;
    for (int row : rows) {
        if (m_plan.rotateCounterClockwise(row)) {
            updateItemVisual(m_listWidget->item(row), m_plan.pageSpecs()[static_cast<size_t>(row)]);
            changed = true;
        }
    }
    if (changed) {
        updateControls();
    }
}

void OrganizePagesDialog::onDeleteSelected() {
    const auto rows = selectedRowsAscending();
    const size_t sourceCountBefore = m_plan.secondarySources().size();
    if (!m_plan.deletePositions(rows)) {
        return;
    }
    for (auto it = rows.rbegin(); it != rows.rend(); ++it) {
        delete m_listWidget->takeItem(*it);
    }
    if (m_plan.secondarySources().size() != sourceCountBefore) {
        const auto& specs = m_plan.pageSpecs();
        for (int i = 0; i < m_listWidget->count() && i < static_cast<int>(specs.size()); ++i) {
            auto* item = m_listWidget->item(i);
            if (item && item->data(Qt::UserRole + 1).toInt() != specs[static_cast<size_t>(i)].sourceId) {
                item->setData(Qt::UserRole + 1, specs[static_cast<size_t>(i)].sourceId);
                updateItemVisual(item, specs[static_cast<size_t>(i)]);
            }
        }
        updateSourcesList();
    }
    updateControls();
    requestVisibleThumbnails();
}

void OrganizePagesDialog::onResetPlan() {
    m_plan.reset();
    rebuildListFromPlan();
    updateSourcesList();
    updateControls();
    requestVisibleThumbnails();
}

void OrganizePagesDialog::onInsertPagesFromFile() {
    if (m_plan.secondarySources().size() >= pdf::kMaxSecondarySources) {
        QMessageBox::warning(this, tr("Secondary Source Limit"),
                             tr("A maximum of 8 secondary PDFs can be used in one organization plan."));
        return;
    }

    const QString path = QFileDialog::getOpenFileName(
        this, tr("Insert Pages from File"), QString(), tr("PDF Files (*.pdf);;All Files (*)"));
    if (path.isEmpty()) {
        return;
    }

    QFileInfo fileInfo(path);
    QString canonicalPath = fileInfo.canonicalFilePath();
    if (canonicalPath.isEmpty()) {
        canonicalPath = fileInfo.absoluteFilePath();
    }
    const std::string canonicalPathBytes = canonicalPath.toStdString();
    for (const auto& source : m_plan.secondarySources()) {
        if (source.canonicalPath == canonicalPathBytes) {
            QMessageBox::warning(this, tr("File Already Added"),
                                 tr("This PDF is already used as a secondary source."));
            return;
        }
    }

    SecondaryDocumentProbe::Result probe;
    {
        struct ProbeUiGuard {
            OrganizePagesDialog* dlg;
            explicit ProbeUiGuard(OrganizePagesDialog* d) : dlg(d) {
                dlg->setEnabled(false);
                QGuiApplication::setOverrideCursor(Qt::WaitCursor);
            }
            ~ProbeUiGuard() {
                QGuiApplication::restoreOverrideCursor();
                dlg->setEnabled(true);
            }
        } probeGuard(this);
        probe = SecondaryDocumentProbe::probe(path);
    }
    if (probe.status != SecondaryDocumentProbe::Status::Ok) {
        QMessageBox::warning(this, tr("Could Not Read PDF"), probe.errorMessage);
        return;
    }

    QDialog rangeDialog(this);
    rangeDialog.setWindowTitle(tr("Insert Pages"));
    auto* form = new QFormLayout(&rangeDialog);
    auto* allPages = new QRadioButton(tr("All pages (%1)").arg(probe.pageCount), &rangeDialog);
    auto* pageRange = new QRadioButton(tr("Page range"), &rangeDialog);
    allPages->setChecked(true);
    auto* fromPage = new QSpinBox(&rangeDialog);
    auto* toPage = new QSpinBox(&rangeDialog);
    fromPage->setRange(1, probe.pageCount);
    toPage->setRange(1, probe.pageCount);
    toPage->setValue(probe.pageCount);
    fromPage->setEnabled(false);
    toPage->setEnabled(false);
    connect(pageRange, &QRadioButton::toggled, fromPage, &QWidget::setEnabled);
    connect(pageRange, &QRadioButton::toggled, toPage, &QWidget::setEnabled);

    auto* rangeRow = new QWidget(&rangeDialog);
    auto* rangeLayout = new QHBoxLayout(rangeRow);
    rangeLayout->setContentsMargins(0, 0, 0, 0);
    rangeLayout->addWidget(fromPage);
    rangeLayout->addWidget(new QLabel(tr("through"), rangeRow));
    rangeLayout->addWidget(toPage);

    auto* position = new QComboBox(&rangeDialog);
    const bool hasSelection = !selectedRowsAscending().empty();
    auto* positionModel = new QStandardItemModel(position);
    auto* afterSelectionItem = new QStandardItem(tr("After the selection"));
    afterSelectionItem->setData(0, Qt::UserRole);
    afterSelectionItem->setEnabled(hasSelection);
    positionModel->appendRow(afterSelectionItem);
    auto* endItem = new QStandardItem(tr("At the end"));
    endItem->setData(1, Qt::UserRole);
    positionModel->appendRow(endItem);
    position->setModel(positionModel);
    if (!hasSelection) {
        position->setCurrentIndex(1);
    }

    form->addRow(allPages);
    form->addRow(pageRange, rangeRow);
    form->addRow(tr("Insert position:"), position);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &rangeDialog);
    form->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &rangeDialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &rangeDialog, &QDialog::reject);
    if (rangeDialog.exec() != QDialog::Accepted) {
        return;
    }

    const int first = allPages->isChecked() ? 0 : fromPage->value() - 1;
    const int last = allPages->isChecked() ? probe.pageCount - 1 : toPage->value() - 1;
    int insertPosition = m_plan.count();
    if (position->currentData().toInt() == 0) {
        const auto selectedRows = selectedRowsAscending();
        if (!selectedRows.empty()) {
            insertPosition = selectedRows.back() + 1;
        }
    }

    QString errorTitle;
    QString errorMessage;
    if (!stageSecondaryPageRange(fileInfo.absoluteFilePath(), canonicalPath, fileInfo.fileName(),
                                 probe.pageCount, first, last, insertPosition,
                                 &errorTitle, &errorMessage)) {
        QMessageBox::warning(this, errorTitle, errorMessage);
    }
}

bool OrganizePagesDialog::insertSecondaryPagesForTesting(const QString& path, const QString& canonicalPath,
                                                         const QString& displayName, int pageCount,
                                                         int firstPageZeroBased, int lastPageZeroBased,
                                                         int insertPosition) {
    return stageSecondaryPageRange(path, canonicalPath, displayName, pageCount,
                                   firstPageZeroBased, lastPageZeroBased, insertPosition);
}

bool OrganizePagesDialog::stageSecondaryPageRange(const QString& path, const QString& canonicalPath,
                                                  const QString& displayName, int pageCount,
                                                  int firstPageZeroBased, int lastPageZeroBased,
                                                  int insertPosition, QString* errorTitle,
                                                  QString* errorMessage) {
    auto setError = [&](const QString& title, const QString& msg) {
        if (errorTitle) {
            *errorTitle = title;
        }
        if (errorMessage) {
            *errorMessage = msg;
        }
        return false;
    };

    if (lastPageZeroBased < firstPageZeroBased || firstPageZeroBased < 0 || lastPageZeroBased >= pageCount) {
        return setError(tr("Invalid Page Range"),
                        tr("The ending page must not be before the starting page."));
    }
    const size_t insertCount = static_cast<size_t>(lastPageZeroBased - firstPageZeroBased + 1);
    if (insertCount > pdf::kMaxOrganizedPages -
                          std::min(static_cast<size_t>(m_plan.count()), pdf::kMaxOrganizedPages)) {
        return setError(tr("Page Limit"),
                        tr("An organization plan can contain at most 10,000 pages."));
    }

    std::vector<int> sourceIndices;
    sourceIndices.reserve(insertCount);
    for (int page = firstPageZeroBased; page <= lastPageZeroBased; ++page) {
        sourceIndices.push_back(page);
    }

    const int sourceId = m_plan.addSecondarySource(
        path.toStdString(), canonicalPath.toStdString(), displayName.toStdString(), pageCount);
    if (sourceId == 0) {
        return setError(tr("Could Not Add PDF"),
                        tr("The secondary source limit was reached or this path is already present."));
    }

    if (!m_plan.insertPages(insertPosition, sourceId, sourceIndices)) {
        m_plan.discardUnusedSecondarySources();
        updateSourcesList();
        return setError(tr("Could Not Insert Pages"),
                        tr("The selected pages could not be inserted into the current plan."));
    }

    rebuildListFromPlan();
    updateSourcesList();
    updateControls();
    requestVisibleThumbnails();
    return true;
}

void OrganizePagesDialog::onRowsMoved() {
    std::vector<std::pair<int, int>> newOrder;
    newOrder.reserve(static_cast<size_t>(m_listWidget->count()));
    for (int i = 0; i < m_listWidget->count(); ++i) {
        if (auto* it = m_listWidget->item(i)) {
            newOrder.emplace_back(it->data(Qt::UserRole + 1).toInt(), it->data(Qt::UserRole).toInt());
        }
    }
    if (!m_plan.reorderBySourcePairs(newOrder)) {
        rebuildListFromPlan();
    }
    updateControls();
}

void OrganizePagesDialog::updateControls() {
    const auto rows = selectedRowsAscending();
    const bool hasSelection = !rows.empty();
    const bool canDelete = hasSelection && (m_plan.count() - static_cast<int>(rows.size()) >= 1);
    m_rotateCcwBtn->setEnabled(hasSelection);
    m_rotateCwBtn->setEnabled(hasSelection);
    m_deleteBtn->setEnabled(canDelete);
    m_resetBtn->setEnabled(!m_plan.isUnchanged());
    m_insertBtn->setEnabled(m_plan.secondarySources().size() < pdf::kMaxSecondarySources);
    if (auto* okBtn = m_buttonBox->button(QDialogButtonBox::Ok)) {
        okBtn->setEnabled(!m_plan.isUnchanged() && !m_plan.empty());
    }
}

void OrganizePagesDialog::requestVisibleThumbnails() {
    if (!m_viewer || m_organizeTag == 0 || m_listWidget->count() == 0) {
        return;
    }
    const QRect vpRect = m_listWidget->viewport()->rect();
    const bool hasLayout = vpRect.isValid() && vpRect.width() > 0 && vpRect.height() > 0;
    const QRect prefetchRect = hasLayout
        ? vpRect.adjusted(0, -250, 0, 250)
        : QRect(0, 0, 400, 800);

    int startIndex = 0;
    int endIndex = m_listWidget->count() - 1;
    if (m_listWidget->verticalScrollBar()) {
        const int itemH = std::max(1, m_listWidget->gridSize().height());
        const int itemW = std::max(1, m_listWidget->gridSize().width());
        const int vpW = hasLayout ? vpRect.width() : 720;
        const int vpH = hasLayout ? vpRect.height() : 420;
        const int cols = std::max(1, vpW / itemW);
        const int scrollY = m_listWidget->verticalScrollBar()->value();
        const int startRow = std::max(0, (scrollY - 250) / itemH);
        const int endRow = (scrollY + vpH + 250) / itemH + 1;
        startIndex = std::clamp(startRow * cols, 0, m_listWidget->count() - 1);
        endIndex = std::clamp(endRow * cols + cols, startIndex, m_listWidget->count() - 1);
    }

    for (int i = startIndex; i <= endIndex; ++i) {
        auto* it = m_listWidget->item(i);
        if (!it) {
            continue;
        }
        if (it->data(Qt::UserRole + 1).toInt() != 0) {
            continue;
        }
        const QRect rect = m_listWidget->visualItemRect(it);
        if (!hasLayout || rect.intersects(prefetchRect)) {
            const int srcIdx = it->data(Qt::UserRole).toInt();
            if (m_rawThumbnails.find(srcIdx) == m_rawThumbnails.end() &&
                m_requestedThumbnails.insert(srcIdx).second) {
                m_viewer->requestUnrotatedThumbnail(srcIdx, 128, m_organizeTag);
            }
        }
    }
}

void OrganizePagesDialog::onThumbnailReady(int pageIndex, const QImage& image) {
    if (m_requestedThumbnails.find(pageIndex) == m_requestedThumbnails.end()) {
        return;
    }
    m_requestedThumbnails.erase(pageIndex);
    cacheThumbnail(pageIndex, image);

    const auto& specs = m_plan.pageSpecs();
    for (int i = 0; i < m_listWidget->count() && i < static_cast<int>(specs.size()); ++i) {
        if (specs[static_cast<size_t>(i)].sourceId == 0 &&
            specs[static_cast<size_t>(i)].sourceIndex == pageIndex) {
            updateItemVisual(m_listWidget->item(i), specs[static_cast<size_t>(i)]);
        }
    }
}

void OrganizePagesDialog::onThumbnailFailed(int pageIndex) {
    m_requestedThumbnails.erase(pageIndex);
}

} // namespace ui

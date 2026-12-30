#include "PdfViewerWidget.h"
#include "engine/PageCrop.h"
#include "ImageUtils.h"
#include "FreeTextLayout.h"
#include "ViewerAnnotationBuilder.h"
#include <QFileInfo>
#include <QFileDialog>
#include <QMenu>
#include <QContextMenuEvent>

namespace {

constexpr qint64 MAX_VALIDATED_PDF_BYTES = 512LL * 1024 * 1024;

bool rotateRectPointsForDisplay(const pdf::PageCharBox& r, const pdf::PageGeometry& geometry,
                                int rotation, double& outPx, double& outPy,
                                double& outPw, double& outPh) {
    pdf::PageRect display;
    if (!pdf::rotateDisplayRectForView(geometry, {r.left, r.bottom, r.right, r.top},
                                       rotation, display)) {
        return false;
    }
    outPx = display.left;
    outPy = display.top;
    outPw = display.right - display.left;
    outPh = display.bottom - display.top;
    return true;
}

} // namespace
#include <QPainter>
#include <QFont>
#include <QFontMetrics>
#include <QWheelEvent>
#include <QMouseEvent>
#include <QKeyEvent>
#include <QFileInfo>
#include <QScrollBar>
#include <QTemporaryFile>
#include <QSaveFile>
#include <QUuid>
#include <QTimer>
#include <QDir>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QApplication>
#include <QClipboard>
#include <QScopedValueRollback>
#include <QToolTip>
#include <QInputDialog>
#include <QHelpEvent>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QComboBox>
#include <QListWidget>
#include <algorithm>
#include <iostream>
#include <cmath>
#include <limits>
#include <unordered_set>

namespace ui {

PdfViewerWidget::PdfViewerWidget(QWidget* parent)
    : QAbstractScrollArea(parent),
      m_layoutController(),
      m_cache(256 * 1024 * 1024), // 256 MB Tile Cache byte budget
      m_renderWorker(this),
      m_signatureService(this)
{
    viewport()->setAttribute(Qt::WA_OpaquePaintEvent);
    viewport()->setAttribute(Qt::WA_NoSystemBackground);
    viewport()->setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    viewport()->setFocusPolicy(Qt::StrongFocus);

    connect(verticalScrollBar(), &QScrollBar::valueChanged, this, &PdfViewerWidget::onScrollValueChanged);
    connect(horizontalScrollBar(), &QScrollBar::valueChanged, this, &PdfViewerWidget::onScrollValueChanged);

    connect(&m_renderWorker, &pdf::ipc::WorkerClient::tileReady, this, &PdfViewerWidget::onTileReady);
    connect(&m_renderWorker, &pdf::ipc::WorkerClient::tileFailed, this, &PdfViewerWidget::onTileFailed);
    connect(&m_renderWorker, &pdf::ipc::WorkerClient::documentOpened, this, &PdfViewerWidget::onDocumentOpened);
    connect(&m_renderWorker, &pdf::ipc::WorkerClient::documentOutlineReady, this, &PdfViewerWidget::onDocumentOutlineReady);
    connect(&m_renderWorker, &pdf::ipc::WorkerClient::signatureInfoReady, this, &PdfViewerWidget::onSignatureInfoReady);
    connect(&m_signatureService, &SignatureVerificationService::verificationFinished,
            this, &PdfViewerWidget::onSignatureVerificationFinished);
    connect(&m_signatureService, &SignatureVerificationService::verificationProgress, this,
            [this](int64_t documentId, uint64_t generation, int completed, int total) {
                if (m_hasDocument && documentId == m_currentDocumentId &&
                    generation == m_activeSignatureGeneration) {
                    Q_EMIT signatureVerificationProgress(completed, total);
                }
            });
    connect(&m_renderWorker, &pdf::ipc::WorkerClient::pageTextReady, this, &PdfViewerWidget::onPageTextReady);
    connect(&m_renderWorker, &pdf::ipc::WorkerClient::searchMatchesFound, this, &PdfViewerWidget::onSearchMatchesFound);
    connect(&m_renderWorker, &pdf::ipc::WorkerClient::searchProgress, this, &PdfViewerWidget::onSearchProgress);
    connect(&m_renderWorker, &pdf::ipc::WorkerClient::searchCompleted, this, &PdfViewerWidget::onSearchCompleted);
    connect(&m_renderWorker, &pdf::ipc::WorkerClient::thumbnailReady, this,
            [this](int64_t documentId, int pageIndex, const pdf::PixelBuffer& buffer, uint64_t requestTag) {
                if (documentId == m_currentDocumentId && buffer.isValid()) {
                    QImage img(reinterpret_cast<const uchar*>(buffer.data()),
                               buffer.width(), buffer.height(), static_cast<qsizetype>(buffer.stride()),
                               QImage::Format_RGB32);
                    if (requestTag == 0) {
                        Q_EMIT thumbnailReady(pageIndex, img.copy());
                    } else if (m_activeOrganizeTag != 0 && requestTag == m_activeOrganizeTag) {
                        Q_EMIT organizeThumbnailReady(pageIndex, img.copy());
                    }
                }
            });
    connect(&m_renderWorker, &pdf::ipc::WorkerClient::thumbnailFailed, this,
            [this](int64_t documentId, int pageIndex, uint64_t requestTag) {
                if (documentId == m_currentDocumentId) {
                    if (requestTag == 0) {
                        Q_EMIT thumbnailFailed(pageIndex);
                    } else if (m_activeOrganizeTag != 0 && requestTag == m_activeOrganizeTag) {
                        Q_EMIT organizeThumbnailFailed(pageIndex);
                    }
                }
            });
    connect(&m_renderWorker, &pdf::ipc::WorkerClient::formFieldsReady, this,
            [this](int64_t documentId, int pageIndex, const std::vector<pdf::FormFieldItem>& fields, bool truncated) {
                if (documentId == m_currentDocumentId && pageIndex >= 0 && pageIndex < m_pageCount) {
                    auto& entry = m_formFieldsCache[pageIndex];
                    entry.requested = false;
                    entry.loaded = true;
                    entry.truncated = truncated;
                    entry.fields = fields;
                    Q_EMIT formFieldsLoaded(pageIndex);
                }
            });
    connect(&m_renderWorker, &pdf::ipc::WorkerClient::formFieldsFailed, this,
            [this](int64_t documentId, int pageIndex) {
                if (documentId == m_currentDocumentId && pageIndex >= 0 && pageIndex < m_pageCount) {
                    auto& entry = m_formFieldsCache[pageIndex];
                    entry.requested = false;
                    entry.loaded = true;
                    entry.truncated = false;
                    entry.fields.clear();
                }
            });
    connect(&m_renderWorker, &pdf::ipc::WorkerClient::workerFailed, this, [this](const QString& message) {
        // Unsaved edits live in the UI-owned edit log; remember where to reopen the document so they can be
        // re-applied to a fresh worker (RFC section 3.1). Only one recovery attempt per failure.
        const bool wantRecovery = !m_recovering && m_hasDocument && !m_loading &&
                                  !m_currentFilePath.isEmpty() && m_editLog.isDirty();
        if (wantRecovery) {
            m_recoveryPath = m_currentFilePath;
        }
        const QString failedPath = m_pendingOpenPath;
        if (m_loading) {
            m_loading = false;
            m_pendingOpenId = 0;
            m_pendingOpenPath.clear();
            m_pendingOpenPassword.clear();
            m_pendingOpenFd.close();
            Q_EMIT loadingChanged(false, QFileInfo(failedPath).fileName());
            Q_EMIT documentOpenFailed(failedPath, pdf::DocumentError::InvalidFormat);
        }
        resetSignatureMetadata();
        resetSignatureVerification(/*emitIfPreviouslyReported=*/false);
        m_retainedDocFd.close();
        m_workerErrorMessage = message;
        m_hasDocument = false;
        m_currentFilePath.clear();
        m_pageCount = 0;
        m_tileController.clearInFlight();
        Q_EMIT loadError(message);
        viewport()->update();
        if (wantRecovery) {
            QTimer::singleShot(0, this, &PdfViewerWidget::recoverAfterWorkerFailure);
        }
    });

    setStyleSheet(QStringLiteral("QAbstractScrollArea { background-color: #323639; border: none; }"));
}

PdfViewerWidget::~PdfViewerWidget() {
    // Clean teardown: cancel & join signature verification and close retained FDs before stopping worker.
    m_signatureService.cancelAndWait();
    m_pendingOpenFd.close();
    m_retainedDocFd.close();
    m_renderWorker.stop();
    m_cache.clear();
    m_tileController.clearInFlight();
    m_selectionController.clearTextCache();
}

void PdfViewerWidget::setDevicePixelRatioOverride(double dpr) {
    m_dprOverride = dpr > 0.0 ? dpr : 0.0;
    updateLayoutGeometry();
}

double PdfViewerWidget::effectiveDpr() const {
    return (m_dprOverride > 0.0) ? m_dprOverride : pdf::quantizeDpr(devicePixelRatioF());
}

void PdfViewerWidget::retryFailedTiles() {
    m_tileController.retryFailedTiles(m_cache);
    m_transformedPixmapCache.clear();
    viewport()->update();
}

void PdfViewerWidget::waitForRendering() {
    m_renderWorker.waitForIdle();
    QCoreApplication::processEvents();
}

QString PdfViewerWidget::openErrorMessage(pdf::DocumentError error, const QString& filePath) const {
    switch (error) {
        case pdf::DocumentError::FileNotFound:
            return tr("File not found: %1").arg(filePath);
        case pdf::DocumentError::PasswordRequired:
            return tr("Document is password protected.");
        case pdf::DocumentError::BadPassword:
            return tr("Incorrect password entered.");
        case pdf::DocumentError::EmptyDocument:
            return tr("Document contains no pages.");
        case pdf::DocumentError::InvalidFormat:
        default:
            return tr("Corrupted or unsupported PDF format.");
    }
}

void PdfViewerWidget::applyOpenedDocument(int64_t nextDocId, const QString& filePath, const QString& password,
                                          const pdf::OpenResult& openResult, RetainedDocumentFd retainedFd) {
    m_workerErrorMessage.clear();
    // Cancel any previous signature verification and swap the retained open-time descriptor atomically.
    m_signatureService.cancel();
    m_signatureMetadataPending = false;
    m_activeSignatureGeneration = 0;
    m_signatureReport = SignatureReport{};
    resetSignatureMetadata();
    if (!m_preserveEditLogOnOpen) {
        ++m_documentSessionId;
    }
    m_retainedDocFd = std::move(retainedFd);

    // Success: atomically cancel worker work, flush previous cache, and advance epochs
    m_renderWorker.cancelAll();
    m_cache.invalidateDocument(m_currentDocumentId);
    m_tileController.clearInFlight();
    m_selectionController.clearTextCache();
    m_transformedPixmapCache.clear();
    if (!m_preserveEditLogOnOpen) {
        clearFormFieldsCache();
        m_inkController.resetStroke();
        clearStagedRedactions();
        m_redactionController.resetDrag();
        setCropMode(false);
    }
    clearSelection();
    clearSearch();
    if (!m_preserveEditLogOnOpen) {
        m_editLog.clear();
    }
    m_currentDocumentId = nextDocId;
    ++m_currentGeneration;
    m_renderWorker.setGeneration(m_currentGeneration);

    m_hasDocument = true;
    m_currentFilePath = filePath;
    m_currentPassword = password;
    const QFileInfo sourceInfo(filePath);
    m_sourceFileSize = sourceInfo.exists() ? sourceInfo.size() : -1;
    m_sourceFileModified = sourceInfo.exists() ? sourceInfo.lastModified() : QDateTime();
    m_pageCount = openResult.pageCount;
    m_layoutController.setDocument(m_pageCount, openResult.pageGeometries);
    m_pageLabels.clear();
    m_pageLabels.reserve(m_pageCount);
    if (!openResult.pageLabels.empty() && static_cast<int>(openResult.pageLabels.size()) == m_pageCount) {
        for (const auto& l : openResult.pageLabels) {
            m_pageLabels.push_back(QString::fromStdString(l));
        }
    } else {
        for (int i = 0; i < m_pageCount; ++i) {
            m_pageLabels.push_back(QString::number(i + 1));
        }
    }
    Q_EMIT pageLabelsReady(m_pageLabels);
    m_outline.clear();
    m_outlineRequestPending = true;

    m_tileController.clearFallbackScales(); // tiles of the previous document are gone; nothing to stand in

    updateLayoutGeometry();
    verticalScrollBar()->setValue(0);
    horizontalScrollBar()->setValue(0);

    Q_EMIT documentLoaded(QFileInfo(filePath).fileName(), m_pageCount);
    Q_EMIT pageChanged(1, m_pageCount);
    Q_EMIT zoomChanged(1.0);

    if (!m_recovering) {
        if (m_signatureVerificationEnabled) {
            startSignatureVerification();
        } else {
            if (m_hadCompletedSignatureReport) {
                m_hadCompletedSignatureReport = false;
                Q_EMIT signatureReportChanged();
            }
            requestSignatureMetadata(/*startVerification=*/false);
        }
    }

    viewport()->update();
}

pdf::DocumentError PdfViewerWidget::openDocument(const QString& filePath, const QString& password) {
    if (filePath.isEmpty()) {
        return pdf::DocumentError::FileNotFound;
    }
    if (m_saveInProgress || m_editInProgress ||
        (m_editLog.isDirty() && !m_preserveEditLogOnOpen)) {
        Q_EMIT loadError(tr("Save or discard the current edits before opening another document."));
        return pdf::DocumentError::InvalidFormat;
    }

    // A synchronous open supersedes any asynchronous open that is pending or queued.
    cancelPendingOpen();
    QScopedValueRollback<bool> openGuard(m_editInProgress, true);

    RetainedDocumentFd nextFd;
    pdf::DocumentError openErr = pdf::DocumentError::None;
    std::string absPath;
    if (!RetainedDocumentFd::openRegularFile(filePath, nextFd, openErr, &absPath)) {
        Q_EMIT loadError(openErrorMessage(openErr, filePath));
        return openErr;
    }

    const int64_t nextDocId = m_currentDocumentId + 1;
    // Open serially on the engine worker thread using a duplicate of the UI-retained descriptor
    // so verification is strictly bound to the exact inode/open file the worker parsed.
#ifdef Q_OS_LINUX
    const int workerFd = nextFd.dupCloexec();
    if (workerFd < 0) {
        Q_EMIT loadError(openErrorMessage(pdf::DocumentError::InvalidFormat, filePath));
        return pdf::DocumentError::InvalidFormat;
    }
    auto openResult = m_renderWorker.openDocumentFromFdSync(nextDocId, workerFd, absPath, password.toStdString());
#else
    auto openResult = m_renderWorker.openDocumentSync(nextDocId, filePath.toStdString(), password.toStdString());
#endif
    if (openResult.error != pdf::DocumentError::None) {
        Q_EMIT loadError(openErrorMessage(openResult.error, filePath));
        return openResult.error; // Existing document state and retained descriptor remain intact on failure
    }

    applyOpenedDocument(nextDocId, filePath, password, openResult, std::move(nextFd));
    return pdf::DocumentError::None;
}

void PdfViewerWidget::openDocumentAsync(const QString& filePath, const QString& password) {
    if (filePath.isEmpty()) {
        Q_EMIT loadError(openErrorMessage(pdf::DocumentError::FileNotFound, filePath));
        return;
    }
    if (m_saveInProgress || m_editInProgress ||
        (m_editLog.isDirty() && !m_preserveEditLogOnOpen)) {
        Q_EMIT loadError(tr("Save or discard the current edits before opening another document."));
        return;
    }
    if (m_loading) {
        // Coalesce: only the most recent request made during a load is opened afterwards
        m_queuedOpenPath = filePath;
        m_queuedOpenPassword = password;
        m_hasQueuedOpen = true;
        return;
    }
    startAsyncOpen(filePath, password);
}

void PdfViewerWidget::startAsyncOpen(const QString& filePath, const QString& password) {
    m_workerErrorMessage.clear();
    m_pendingOpenFd.close();
    m_loading = true;
    m_pendingOpenId = m_currentDocumentId + 1;
    m_pendingOpenPath = filePath;
    m_pendingOpenPassword = password;
    Q_EMIT loadingChanged(true, QFileInfo(filePath).fileName());
    viewport()->update();

    RetainedDocumentFd pendingFd;
    pdf::DocumentError openErr = pdf::DocumentError::None;
    std::string absPath;
    if (!RetainedDocumentFd::openRegularFile(filePath, pendingFd, openErr, &absPath)) {
        const int64_t failedId = m_pendingOpenId;
        QTimer::singleShot(0, this, [this, failedId, openErr]() {
            pdf::OpenResult res;
            res.error = openErr;
            onDocumentOpened(failedId, std::move(res));
        });
        return;
    }

#ifdef Q_OS_LINUX
    const int workerFd = pendingFd.dupCloexec();
    if (workerFd < 0) {
        const int64_t failedId = m_pendingOpenId;
        QTimer::singleShot(0, this, [this, failedId]() {
            pdf::OpenResult res;
            res.error = pdf::DocumentError::InvalidFormat;
            onDocumentOpened(failedId, std::move(res));
        });
        return;
    }
    m_pendingOpenFd = std::move(pendingFd);
    m_renderWorker.openDocumentFromFdAsync(m_pendingOpenId, workerFd, absPath, password.toStdString());
#else
    m_renderWorker.openDocumentAsync(m_pendingOpenId, filePath.toStdString(), password.toStdString());
#endif
}

void PdfViewerWidget::cancelPendingOpen() {
    const bool wasLoading = m_loading;
    const QString name = QFileInfo(m_pendingOpenPath).fileName();
    m_loading = false;
    m_pendingOpenId = 0; // any result still in flight is ignored by onDocumentOpened()
    m_pendingOpenPath.clear();
    m_pendingOpenPassword.clear();
    m_pendingOpenFd.close();
    m_hasQueuedOpen = false;
    m_queuedOpenPath.clear();
    m_queuedOpenPassword.clear();
    if (wasLoading) {
        Q_EMIT loadingChanged(false, name);
        viewport()->update();
    }
}

void PdfViewerWidget::onDocumentOpened(int64_t documentId, pdf::OpenResult result) {
    if (!m_loading || documentId != m_pendingOpenId) {
        return; // cancelled by closeDocument()/openDocument() while the load was running
    }

    const QString path = m_pendingOpenPath;
    const QString password = m_pendingOpenPassword;
    RetainedDocumentFd openedFd = std::move(m_pendingOpenFd);
    m_loading = false;
    m_pendingOpenId = 0;
    m_pendingOpenPath.clear();
    m_pendingOpenPassword.clear();

    if (result.error != pdf::DocumentError::None) {
        Q_EMIT documentOpenFailed(path, result.error);
        Q_EMIT loadError(openErrorMessage(result.error, path));
    } else {
        applyOpenedDocument(documentId, path, password, result, std::move(openedFd));
    }

    if (m_hasQueuedOpen) {
        const QString next = m_queuedOpenPath;
        const QString nextPassword = m_queuedOpenPassword;
        m_hasQueuedOpen = false;
        m_queuedOpenPath.clear();
        m_queuedOpenPassword.clear();
        startAsyncOpen(next, nextPassword); // stays "loading"; no intermediate loadingChanged(false)
        return;
    }

    Q_EMIT loadingChanged(false, QFileInfo(path).fileName());
    viewport()->update();
}

void PdfViewerWidget::closeDocument() {
    if (m_saveInProgress || m_editInProgress || m_recovering) {
        return;
    }
    QScopedValueRollback<bool> closeGuard(m_editInProgress, true);
    ++m_documentSessionId;
    resetSignatureMetadata();
    resetSignatureVerification(/*emitIfPreviouslyReported=*/true);
    m_pendingOpenFd.close();
    m_retainedDocFd.close();
    clearStagedRedactions();
    m_redactionController.resetDrag();
    setCropMode(false);
    m_inkController.resetStroke();
    m_workerErrorMessage.clear();
    cancelPendingOpen();
    // Close document and page cache serially on worker thread
    m_renderWorker.closeDocumentSync();

    m_cache.invalidateDocument(m_currentDocumentId);
    m_tileController.clearInFlight();
    m_selectionController.clearTextCache();
    m_transformedPixmapCache.clear();
    clearFormFieldsCache();
    clearSelection();
    clearSearch();
    ++m_currentDocumentId;
    ++m_currentGeneration;

    m_layoutController.resetDocument();
    Q_EMIT rotationChanged(0);

    m_hasDocument = false;
    m_editLog.clear();
    m_currentFilePath.clear();
    m_currentPassword.clear();
    m_sourceFileSize = -1;
    m_sourceFileModified = QDateTime();
    m_tileController.clearFallbackScales();
    m_pageCount = 0;
    m_outline.clear();
    m_outlineRequestPending = false;
    m_pageLabels.clear();

    updateScrollBars();
    viewport()->update();
    Q_EMIT pageChanged(0, 0);
    Q_EMIT outlineReady(m_outline);
}

void PdfViewerWidget::setColorMode(ColorMode mode) {
    if (m_colorMode == mode) {
        return;
    }
    const bool wasDark = isDarkMode();
    m_colorMode = mode;
    m_darkMode = (m_colorMode == ColorMode::Inverted || m_colorMode == ColorMode::HighContrast);
    m_transformedPixmapCache.clear();
    const bool nowDark = isDarkMode();
    if (wasDark != nowDark) {
        Q_EMIT darkModeChanged(nowDark);
    }
    Q_EMIT colorModeChanged(m_colorMode);
    viewport()->update();
}

void PdfViewerWidget::setDarkMode(bool enabled) {
    setColorMode(enabled ? ColorMode::Inverted : ColorMode::Normal);
}

void PdfViewerWidget::toggleDarkMode() {
    setColorMode(m_colorMode == ColorMode::Normal ? ColorMode::Inverted : ColorMode::Normal);
}

ViewportGeometry PdfViewerWidget::currentViewportGeometry() const {
    const double dpr = effectiveDpr();
    return {
        static_cast<int64_t>(std::round(viewport()->width() * dpr)),
        static_cast<int64_t>(std::round(viewport()->height() * dpr)),
        dpr
    };
}

void PdfViewerWidget::applyLayoutResult(const LayoutChangeResult& result) {
    if (result.clearTransformedPixmaps) {
        m_transformedPixmapCache.clear();
    }
    if (result.recordFallbackScale) {
        rememberFallbackScale(result.fallbackScale);
    }
    if (result.generationIncremented) {
        ++m_currentGeneration;
        m_tileController.clearInFlight();
        m_renderWorker.setGeneration(m_currentGeneration);
    }
    if (result.scrollBarsChanged) {
        QSignalBlocker blockV(verticalScrollBar());
        QSignalBlocker blockH(horizontalScrollBar());
        if (result.verticalScroll.hasRange) {
            verticalScrollBar()->setRange(result.verticalScroll.min, result.verticalScroll.max);
            verticalScrollBar()->setPageStep(result.verticalScroll.pageStep);
            verticalScrollBar()->setSingleStep(result.verticalScroll.singleStep);
        }
        if (result.horizontalScroll.hasRange) {
            horizontalScrollBar()->setRange(result.horizontalScroll.min, result.horizontalScroll.max);
            horizontalScrollBar()->setPageStep(result.horizontalScroll.pageStep);
            horizontalScrollBar()->setSingleStep(result.horizontalScroll.singleStep);
        }
        if (result.verticalScroll.hasValue) {
            verticalScrollBar()->setValue(result.verticalScroll.value);
        }
        if (result.horizontalScroll.hasValue) {
            horizontalScrollBar()->setValue(result.horizontalScroll.value);
        }
    }
    if (result.updateFormEditorGeometry) {
        updateActiveFormFieldEditorGeometry();
    }
    if (result.needsRepaint) {
        viewport()->update();
    }
    if (result.emitPageChanged) {
        Q_EMIT pageChanged(result.newCurrentPage + 1, result.totalPages);
    }
    if (result.emitViewModeChanged) {
        Q_EMIT viewModeChanged(result.newViewMode);
    }
    if (result.emitRotationChanged) {
        Q_EMIT rotationChanged(result.newRotation);
    }
    if (result.emitZoomChanged) {
        Q_EMIT zoomChanged(result.zoomRatio);
    }
}

void PdfViewerWidget::restoreReadingPosition(int pageIndex, double zoom, int64_t scrollX, int64_t scrollY) {
    if (!isDocumentOpen()) {
        return;
    }
    auto result = m_layoutController.restoreReadingPosition(pageIndex, zoom, scrollX, scrollY, currentViewportGeometry());
    applyLayoutResult(result);
}

void PdfViewerWidget::restoreReadingPosition(int pageIndex, double zoom, double fractionX, double fractionY,
                                            int64_t fallbackScrollX, int64_t fallbackScrollY) {
    if (!isDocumentOpen()) {
        return;
    }
    auto result = m_layoutController.restoreReadingPosition(pageIndex, zoom, fractionX, fractionY, fallbackScrollX, fallbackScrollY, currentViewportGeometry());
    applyLayoutResult(result);
}

bool PdfViewerWidget::getReadingPosition(int& outPage, double& outFractionX, double& outFractionY) const {
    if (!isDocumentOpen() || pageCount() <= 0) {
        return false;
    }
    return m_layoutController.getReadingPosition(outPage, outFractionX, outFractionY);
}

QString PdfViewerWidget::pageLabel(int pageIndex) const {
    if (pageIndex >= 0 && pageIndex < static_cast<int>(m_pageLabels.size())) {
        return m_pageLabels[static_cast<size_t>(pageIndex)];
    }
    return QString::number(pageIndex + 1);
}

void PdfViewerWidget::requestThumbnail(int pageIndex, int targetWidth) {
    if (m_hasDocument && pageIndex >= 0 && pageIndex < m_pageCount) {
        m_renderWorker.requestThumbnail(m_currentDocumentId, pageIndex, targetWidth, rotation(), 0);
    }
}

uint64_t PdfViewerWidget::beginOrganizeThumbnailSession() noexcept {
    m_activeOrganizeTag = m_nextOrganizeTag++;
    if (m_activeOrganizeTag == 0) {
        m_activeOrganizeTag = m_nextOrganizeTag++;
    }
    return m_activeOrganizeTag;
}

void PdfViewerWidget::endOrganizeThumbnailSession(uint64_t tag) noexcept {
    if (m_activeOrganizeTag == tag) {
        m_activeOrganizeTag = 0;
    }
}

void PdfViewerWidget::requestUnrotatedThumbnail(int pageIndex, int targetWidth, uint64_t requestTag) {
    if (m_hasDocument && pageIndex >= 0 && pageIndex < m_pageCount && requestTag != 0) {
        m_renderWorker.requestThumbnail(m_currentDocumentId, pageIndex, targetWidth, 0, requestTag);
    }
}

void PdfViewerWidget::nextPage() {
    if (!isDocumentOpen()) {
        return;
    }
    auto result = m_layoutController.nextPage(currentViewportGeometry());
    applyLayoutResult(result);
}

void PdfViewerWidget::previousPage() {
    if (!isDocumentOpen()) {
        return;
    }
    auto result = m_layoutController.previousPage(currentViewportGeometry());
    applyLayoutResult(result);
}

void PdfViewerWidget::ensurePageShown(int pageIndex) {
    LayoutChangeResult result;
    m_layoutController.ensurePageShown(pageIndex, currentViewportGeometry(), result);
    applyLayoutResult(result);
}

void PdfViewerWidget::setViewMode(layout::ViewMode mode) {
    auto result = m_layoutController.setViewMode(mode, currentViewportGeometry());
    applyLayoutResult(result);
}

void PdfViewerWidget::setRotation(int degrees) {
    auto result = m_layoutController.setRotation(degrees, currentViewportGeometry());
    applyLayoutResult(result);
}

void PdfViewerWidget::rotateClockwise() {
    setRotation(rotation() + 90);
}

void PdfViewerWidget::rotateCounterClockwise() {
    setRotation(rotation() - 90);
}

QImage PdfViewerWidget::renderPageForPrint(int pageIndex, double scale, double dpr) {
    if (!isDocumentOpen() || pageIndex < 0 || pageIndex >= m_pageCount) {
        return {};
    }
    if (m_activeFormEditor) {
        if (!commitActiveFormFieldEditor()) {
            return {};
        }
    }
    pdf::PixelBuffer buf = m_renderWorker.renderPageForPrintSync(m_currentDocumentId, pageIndex, scale, dpr, rotation());
    return toQImage(buf, dpr).copy();
}

QByteArray PdfViewerWidget::extractPagesPdf(int firstPage, int lastPage, bool flatten) {
    if (!isDocumentOpen() || firstPage < 0 || lastPage < firstPage || lastPage >= m_pageCount) {
        return {};
    }
    if (m_activeFormEditor) {
        if (!commitActiveFormFieldEditor()) {
            return {};
        }
    }
    return m_renderWorker.extractPagesSync(m_currentDocumentId, firstPage, lastPage, flatten);
}

QByteArray PdfViewerWidget::exportFlattenedPagesPdf(int firstPage, int lastPage) {
    if (!isDocumentOpen() || m_pageCount <= 0) {
        return {};
    }
    const int start = (firstPage >= 0) ? std::clamp(firstPage, 0, m_pageCount - 1) : 0;
    const int end = (lastPage >= 0) ? std::clamp(lastPage, start, m_pageCount - 1) : (m_pageCount - 1);
    return extractPagesPdf(start, end, true);
}

void PdfViewerWidget::goToPage(int pageIndex) {
    goToPageImpl(pageIndex, std::nullopt);
}

void PdfViewerWidget::goToPage(int pageIndex, double targetYFraction) {
    goToPageImpl(pageIndex, targetYFraction);
}

void PdfViewerWidget::goToPageImpl(int pageIndex, std::optional<double> targetYFraction) {
    if (!isDocumentOpen()) {
        return;
    }
    auto result = m_layoutController.goToPage(pageIndex, targetYFraction, currentViewportGeometry());
    applyLayoutResult(result);
}

void PdfViewerWidget::setZoom(double zoom, const QPoint* anchorWidgetPos) {
    if (!isDocumentOpen()) {
        return;
    }
    auto result = m_layoutController.setZoom(zoom, anchorWidgetPos, currentViewportGeometry());
    applyLayoutResult(result);
}

void PdfViewerWidget::zoomIn() {
    setZoom(currentZoom() * ZOOM_STEP);
}

void PdfViewerWidget::zoomOut() {
    setZoom(currentZoom() / ZOOM_STEP);
}

void PdfViewerWidget::zoomReset() {
    setZoom(DESKTOP_100_PERCENT_SCALE);
}

void PdfViewerWidget::zoomFitWidth() {
    if (!isDocumentOpen() || pageCount() == 0) {
        return;
    }
    auto result = m_layoutController.zoomFitWidth(currentViewportGeometry());
    applyLayoutResult(result);
}

void PdfViewerWidget::zoomFitPage() {
    if (!isDocumentOpen() || pageCount() == 0) {
        return;
    }
    auto result = m_layoutController.zoomFitPage(currentViewportGeometry());
    applyLayoutResult(result);
}

void PdfViewerWidget::onScrollValueChanged() {
    if (!isDocumentOpen()) {
        return;
    }
    auto result = m_layoutController.onScrollValueChanged(
        horizontalScrollBar()->value(),
        verticalScrollBar()->value(),
        currentViewportGeometry());
    applyLayoutResult(result);
}

void PdfViewerWidget::onTileReady(int64_t documentId, uint64_t /*generation*/, const pdf::TileKey& key, const pdf::PixelBuffer& buffer) {
    if (m_tileController.handleTileReady(documentId, m_currentDocumentId, key, buffer, m_cache)) {
        viewport()->update();
    }
}

void PdfViewerWidget::onTileFailed(int64_t documentId, uint64_t /*generation*/, const pdf::TileKey& key) {
    if (m_tileController.handleTileFailed(documentId, m_currentDocumentId, key, m_cache)) {
        viewport()->update();
    }
}

void PdfViewerWidget::onPageTextReady(int64_t documentId, int pageIndex, std::shared_ptr<pdf::PageText> text) {
    if (m_selectionController.handlePageTextReady(documentId, m_currentDocumentId, pageIndex, std::move(text), currentPage())) {
        viewport()->update();
    }
}

void PdfViewerWidget::trimPageTextCache() {
    m_selectionController.trimPageTextCache(currentPage());
}

void PdfViewerWidget::ensurePageTextRequested(int pageIndex) {
    if (!isDocumentOpen() || pageIndex < 0 || pageIndex >= m_pageCount) {
        return;
    }
    m_selectionController.ensurePageTextRequested(pageIndex, isDocumentOpen(), m_currentDocumentId, m_renderWorker);
}

void PdfViewerWidget::resizeEvent(QResizeEvent* event) {
    QAbstractScrollArea::resizeEvent(event);
    updateLayoutGeometry();
    updateActiveFormFieldEditorGeometry();
}

void PdfViewerWidget::wheelEvent(QWheelEvent* event) {
    if (event->modifiers() & Qt::ControlModifier) {
        m_wheelDeltaAccumulator += event->angleDelta().y();
        constexpr int DELTA_THRESHOLD = 120; // 1 mouse wheel click step

        QPoint pos = event->position().toPoint();
        while (m_wheelDeltaAccumulator >= DELTA_THRESHOLD) {
            setZoom(currentZoom() * ZOOM_STEP, &pos);
            m_wheelDeltaAccumulator -= DELTA_THRESHOLD;
        }
        while (m_wheelDeltaAccumulator <= -DELTA_THRESHOLD) {
            setZoom(currentZoom() / ZOOM_STEP, &pos);
            m_wheelDeltaAccumulator += DELTA_THRESHOLD;
        }
        event->accept();
    } else if (viewMode() == layout::ViewMode::SinglePage && isDocumentOpen() &&
               event->angleDelta().y() != 0) {
        auto* vbar = verticalScrollBar();
        const bool atBottom = vbar->value() >= vbar->maximum();
        const bool atTop = vbar->value() <= vbar->minimum();
        auto flip = m_layoutController.handleWheelPageFlip(event->angleDelta().y(), atTop, atBottom);
        if (flip.action == WheelFlipAction::FlipForward) {
            goToPage(flip.targetPage);
            event->accept();
        } else if (flip.action == WheelFlipAction::FlipBackward) {
            goToPage(flip.targetPage);
            vbar->setValue(vbar->maximum()); // arrive at the bottom of the previous page
            event->accept();
        } else {
            QAbstractScrollArea::wheelEvent(event);
        }
    } else {
        QAbstractScrollArea::wheelEvent(event);
    }
}

void PdfViewerWidget::setDocScrollPosition(int64_t docX, int64_t docY) {
    LayoutChangeResult result;
    m_layoutController.setDocScrollPosition(docX, docY, currentViewportGeometry(), result);
    applyLayoutResult(result);
}

void PdfViewerWidget::updateScrollBars() {
    LayoutChangeResult result;
    m_layoutController.updateScrollBars(currentViewportGeometry(), result);
    applyLayoutResult(result);
}

void PdfViewerWidget::updateLayoutGeometry() {
    if (!isDocumentOpen()) {
        return;
    }
    auto result = m_layoutController.updateLayoutGeometry(currentViewportGeometry());
    applyLayoutResult(result);
}

void PdfViewerWidget::drawErrorPlaceholder(QPainter& painter, const QRectF& rect) {
    const bool isDark = isDarkMode();
    painter.fillRect(rect, isDark ? QColor(60, 20, 20) : QColor(245, 225, 225));
    painter.setPen(QPen(QColor(220, 60, 60), 1, Qt::DashLine));
    painter.drawRect(rect);
    painter.setPen(isDark ? QColor(255, 120, 120) : QColor(180, 30, 30));
    painter.drawText(rect, Qt::AlignCenter, tr("Page display error"));
}

void PdfViewerWidget::drawPendingPlaceholder(QPainter& painter, const QRectF& rect) {
    QColor placeholderColor;
    switch (m_colorMode) {
        case ColorMode::Inverted:     placeholderColor = Qt::black; break;
        case ColorMode::HighContrast: placeholderColor = QColor("#121212"); break;
        case ColorMode::Sepia:        placeholderColor = QColor("#fbf0d9"); break;
        case ColorMode::Normal:
        default:                      placeholderColor = QColor(252, 252, 252); break;
    }
    painter.fillRect(rect, placeholderColor);
}

void PdfViewerWidget::drawWorkerErrorBanner(QPainter& painter) {
    const int vpW = viewport()->width();
    const int vpH = viewport()->height();

    const int boxW = std::min(560, std::max(280, vpW - 40));
    const int boxH = 150;
    const QRect boxRect((vpW - boxW) / 2, (vpH - boxH) / 2, boxW, boxH);

    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setBrush(QColor(40, 44, 48));
    painter.setPen(QPen(QColor(220, 80, 80), 1.5));
    painter.drawRoundedRect(boxRect, 8, 8);

    QFont titleFont = painter.font();
    titleFont.setBold(true);
    titleFont.setPointSizeF(titleFont.pointSizeF() * 1.15);
    painter.setFont(titleFont);
    painter.setPen(QColor(240, 100, 100));
    painter.drawText(boxRect.adjusted(20, 16, -20, -90), Qt::AlignLeft | Qt::AlignVCenter,
                     tr("Isolated Renderer Terminated"));

    QFont bodyFont = painter.font();
    bodyFont.setBold(false);
    bodyFont.setPointSizeF(bodyFont.pointSizeF() * 0.85);
    painter.setFont(bodyFont);
    painter.setPen(QColor(210, 215, 220));
    painter.drawText(boxRect.adjusted(20, 46, -20, -35), Qt::AlignLeft | Qt::TextWordWrap,
                     m_workerErrorMessage.isEmpty()
                         ? tr("The isolated rendering worker process crashed or exited unexpectedly. The main application was protected.")
                         : m_workerErrorMessage);

    painter.setPen(QColor(150, 155, 160));
    painter.drawText(boxRect.adjusted(20, 105, -20, -12), Qt::AlignLeft | Qt::AlignVCenter,
                     tr("Open another document or reload to restart the worker process."));
}

void PdfViewerWidget::drawLoadingOverlay(QPainter& painter) {
    if (!m_loading) {
        return;
    }
    const QString text = tr("Opening %1\u2026").arg(QFileInfo(m_pendingOpenPath).fileName());
    QFont font = painter.font();
    font.setPointSizeF(font.pointSizeF() * 1.2);
    painter.setFont(font);

    const QFontMetrics fm(font);
    const QRect textRect = fm.boundingRect(text);
    QRect box(0, 0, textRect.width() + 40, textRect.height() + 24);
    box.moveCenter(viewport()->rect().center());

    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(20, 22, 24, 220));
    painter.drawRoundedRect(box, 8, 8);
    painter.setPen(QColor(235, 235, 235));
    painter.drawText(box, Qt::AlignCenter, text);
}

void PdfViewerWidget::rememberFallbackScale(double previousScale) {
    m_tileController.rememberFallbackScale(previousScale);
}

bool PdfViewerWidget::drawFallbackTile(QPainter& painter, const layout::VisibleTile& t, const QRectF& tileRect, double qScale, double qDpr) {
    auto slices = m_tileController.selectFallbackTiles(t, tileRect, qScale, qDpr, rotation(), m_currentDocumentId, m_cache);
    if (slices.empty()) {
        return false;
    }

    painter.save();
    painter.setClipRect(tileRect);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);

    for (const auto& slice : slices) {
        auto buf = m_cache.get(slice.key);
        if (!buf.has_value()) {
            continue;
        }
        if (m_colorMode == ColorMode::Normal) {
            painter.drawImage(slice.dstRect, toQImage(*buf), slice.srcRect);
        } else {
            QImage transformed = applyColorMode(toQImage(*buf), m_colorMode);
            painter.drawImage(slice.dstRect, transformed, slice.srcRect);
        }
    }

    painter.restore();
    m_tileController.recordFallbackTileDrawn();
    return true;
}

void PdfViewerWidget::drawSelection(QPainter& painter, int pageIndex, const layout::PageLayout& pl, int64_t scrollDocX, int64_t scrollDocY, double effScale) {
    m_selectionController.drawSelection(painter, pageIndex, pl, scrollDocX, scrollDocY, effScale, m_colorMode, rotation());
}

bool PdfViewerWidget::hasSelection() const noexcept {
    return m_selectionController.hasSelection();
}

QString PdfViewerWidget::selectedText() const {
    return m_selectionController.selectedText();
}

void PdfViewerWidget::clearSelection() {
    if (m_selectionController.clearSelection()) {
        viewport()->update();
        Q_EMIT selectionChanged();
    }
}

void PdfViewerWidget::copySelection() {
    QString text = selectedText();
    if (!text.isEmpty()) {
        QGuiApplication::clipboard()->setText(text);
    }
}

std::shared_ptr<const pdf::PageText> PdfViewerWidget::getPageText(int pageIndex) const {
    return m_selectionController.getPageText(pageIndex);
}

void PdfViewerWidget::drawSearchHighlights(QPainter& painter, int pageIndex, const layout::PageLayout& pl, int64_t scrollDocX, int64_t scrollDocY, double effScale) {
    if (!m_searchController.hasMatches() || effScale <= 0.0) {
        return;
    }

    const QColor matchColor(255, 235, 59, 130);      // translucent yellow for all matches
    const QColor activeMatchColor(255, 152, 0, 190);  // vivid orange for active match
    const QColor activeBorderColor(230, 81, 0, 240);  // strong outline for active match

    const auto& matches = m_searchController.matches();
    const int activeIndex = m_searchController.currentIndex();
    for (size_t i = 0; i < matches.size(); ++i) {
        const auto& match = matches[i];
        if (match.pageIndex != pageIndex) {
            continue;
        }

        const bool isActive = (static_cast<int>(i) == activeIndex);
        for (const auto& r : match.rects) {
            double px = 0.0, py = 0.0, pw = 0.0, ph = 0.0;
            if (!rotateRectPointsForDisplay(r, pl.geometry, rotation(), px, py, pw, ph)) continue;
            QRectF selRect(
                static_cast<qreal>(static_cast<double>(pl.leftPixel - scrollDocX) + px * effScale),
                static_cast<qreal>(static_cast<double>(pl.topPixel - scrollDocY) + py * effScale),
                static_cast<qreal>(pw * effScale),
                static_cast<qreal>(ph * effScale)
            );
            if (isActive) {
                painter.fillRect(selRect, activeMatchColor);
                painter.setPen(QPen(activeBorderColor, 1.5));
                painter.drawRect(selRect);
            } else {
                painter.fillRect(selRect, matchColor);
            }
        }
    }
}

void PdfViewerWidget::scrollToMatch(const pdf::SearchMatch& match) {
    if (!isDocumentOpen() || match.pageIndex < 0 || match.pageIndex >= pageCount()) {
        return;
    }
    ensurePageShown(match.pageIndex);
    const auto& pl = layout().getPageLayout(match.pageIndex);
    const double dpr = effectiveDpr();
    const double effScale = pdf::quantizeScale(currentZoom()) * dpr;
    const int64_t vpW = static_cast<int64_t>(std::round(viewport()->width() * dpr));
    const int64_t vpH = static_cast<int64_t>(std::round(viewport()->height() * dpr));

    double matchLeftPt = 0.0, matchRightPt = 20.0, matchTopPt = 0.0, matchBottomPt = 20.0;
    if (!match.rects.empty()) {
        matchLeftPt = 1e9; matchRightPt = -1e9; matchTopPt = 1e9; matchBottomPt = -1e9;
        for (const auto& rect : match.rects) {
            double px = 0.0, py = 0.0, pw = 0.0, ph = 0.0;
            if (!rotateRectPointsForDisplay(rect, pl.geometry, rotation(), px, py, pw, ph)) continue;
            matchLeftPt = std::min(matchLeftPt, px);
            matchRightPt = std::max(matchRightPt, px + pw);
            matchTopPt = std::min(matchTopPt, py);
            matchBottomPt = std::max(matchBottomPt, py + ph);
        }
    }
    const int64_t matchDocX = pl.leftPixel + static_cast<int64_t>(std::round(matchLeftPt * effScale));
    const int64_t matchDocW = static_cast<int64_t>(std::round((matchRightPt - matchLeftPt) * effScale));
    int64_t matchDocY = pl.topPixel + static_cast<int64_t>(std::round(matchTopPt * effScale));
    int64_t matchDocH = static_cast<int64_t>(std::round((matchBottomPt - matchTopPt) * effScale));

    constexpr int64_t margin = 40;
    bool visibleX = (matchDocX >= currentDocScrollX() + margin) &&
                    (matchDocX + matchDocW <= currentDocScrollX() + vpW - margin);
    bool visibleY = (matchDocY >= currentDocScrollY() + margin) &&
                    (matchDocY + matchDocH <= currentDocScrollY() + vpH - margin);

    if (!visibleX || !visibleY) {
        int64_t targetX = currentDocScrollX();
        if (!visibleX) {
            targetX = matchDocX - margin;
            targetX = std::clamp<int64_t>(targetX, 0, std::max<int64_t>(0, layout().maxDocumentWidth() - vpW));
        }
        int64_t targetY = matchDocY - (vpH / 3);
        targetY = std::clamp<int64_t>(targetY, 0, std::max<int64_t>(0, layout().totalDocumentHeight() - vpH));
        const int64_t oldScrollX = currentDocScrollX();
        const int64_t oldScrollY = currentDocScrollY();
        m_layoutController.setNavigating(true);
        setDocScrollPosition(targetX, targetY);
        m_layoutController.setNavigating(false);
        if (currentDocScrollX() != oldScrollX || currentDocScrollY() != oldScrollY) {
            ++m_currentGeneration;
            m_tileController.clearInFlight();
            m_renderWorker.setGeneration(m_currentGeneration);
        }
        if (currentPage() != match.pageIndex) {
            m_layoutController.setCurrentPage(match.pageIndex);
            Q_EMIT pageChanged(currentPage() + 1, pageCount());
        }
        viewport()->update();
    }
}

void PdfViewerWidget::findText(const QString& query, bool matchCase) {
    const int64_t searchId = m_searchController.beginSearch(query, matchCase, currentPage());
    m_renderWorker.cancelSearch();

    if (query.trimmed().isEmpty() || !isDocumentOpen() || pageCount() <= 0) {
        Q_EMIT searchResultsChanged(0, 0);
        Q_EMIT searchProgressChanged(0, 0);
        Q_EMIT searchFinished(false);
        viewport()->update();
        return;
    }

    Q_EMIT searchProgressChanged(0, pageCount());
    m_renderWorker.startSearch(m_currentDocumentId, searchId, query, matchCase, pageCount(), currentPage());
    Q_EMIT searchResultsChanged(0, 0);
    viewport()->update();
}

void PdfViewerWidget::findNext() {
    const auto* match = m_searchController.next();
    if (!match) {
        return;
    }
    scrollToMatch(*match);
    Q_EMIT searchResultsChanged(m_searchController.currentIndex() + 1, static_cast<int>(m_searchController.matches().size()));
    viewport()->update();
}

void PdfViewerWidget::findPrevious() {
    const auto* match = m_searchController.previous();
    if (!match) {
        return;
    }
    scrollToMatch(*match);
    Q_EMIT searchResultsChanged(m_searchController.currentIndex() + 1, static_cast<int>(m_searchController.matches().size()));
    viewport()->update();
}

void PdfViewerWidget::goToSearchMatch(int index) {
    const auto* match = m_searchController.goTo(index);
    if (!match) {
        return;
    }
    scrollToMatch(*match);
    Q_EMIT searchResultsChanged(m_searchController.currentIndex() + 1, static_cast<int>(m_searchController.matches().size()));
    viewport()->update();
}

void PdfViewerWidget::clearSearch() {
    m_searchController.clear();
    m_renderWorker.cancelSearch();
    Q_EMIT searchResultsChanged(0, 0);
    Q_EMIT searchProgressChanged(0, 0);
    Q_EMIT searchFinished(false);
    viewport()->update();
}

void PdfViewerWidget::onSearchMatchesFound(int64_t documentId, int64_t searchId, int /*pageIndex*/, const std::vector<pdf::SearchMatch>& matches) {
    if (!m_searchController.acceptsReply(documentId, m_currentDocumentId, searchId)) {
        return;
    }

    const auto result = m_searchController.addMatches(matches, pageCount());
    if (result.scrollTarget) {
        scrollToMatch(*result.scrollTarget);
    }

    Q_EMIT searchResultsChanged(m_searchController.currentIndex() + 1, static_cast<int>(m_searchController.matches().size()));
    viewport()->update();
}

void PdfViewerWidget::onSearchProgress(int64_t documentId, int64_t searchId, int pagesSearched, int totalPages) {
    if (!m_searchController.acceptsReply(documentId, m_currentDocumentId, searchId)) {
        return;
    }
    Q_EMIT searchProgressChanged(pagesSearched, totalPages);
}

void PdfViewerWidget::onSearchCompleted(int64_t documentId, int64_t searchId, int totalMatches, bool truncated) {
    if (!m_searchController.acceptsReply(documentId, m_currentDocumentId, searchId)) {
        return;
    }
    const int cur = m_searchController.completedDisplayIndex();
    Q_EMIT searchResultsChanged(cur, std::min(totalMatches, pdf::MAX_SEARCH_MATCHES));
    Q_EMIT searchFinished(truncated);
    viewport()->update();
}

void PdfViewerWidget::onDocumentOutlineReady(int64_t documentId, const std::vector<pdf::OutlineItem>& outline) {
    if (documentId != m_currentDocumentId) {
        return;
    }
    m_outline = outline;
    Q_EMIT outlineReady(m_outline);
}

void PdfViewerWidget::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton && isDocumentOpen()) {
        const double dpr = effectiveDpr();
        const int64_t docX = currentDocScrollX() + static_cast<int64_t>(std::round(event->position().x() * dpr));
        const int64_t docY = currentDocScrollY() + static_cast<int64_t>(std::round(event->position().y() * dpr));

        if (m_inkController.isMode()) {
            if (m_inkController.beginStroke(layout(), docX, docY)) {
                viewport()->update();
                event->accept();
                return;
            }
        }

        if (m_redactionController.isMode()) {
            int page = layout().getPageAt(docX, docY);
            if (page >= 0) {
                m_redactionController.beginDrag(page, QPointF(static_cast<qreal>(docX), static_cast<qreal>(docY)));
                viewport()->update();
                event->accept();
                return;
            }
        }
        if (m_cropController.isMode()) {
            int page = layout().getPageAt(docX, docY);
            if (page >= 0) {
                const bool hadPending = m_cropController.hasPendingCrop();
                m_cropController.beginDrag(page, QPointF(static_cast<qreal>(docX), static_cast<qreal>(docY)));
                if (hadPending) {
                    Q_EMIT cropPendingChanged(false);
                }
                viewport()->update();
                event->accept();
                return;
            }
        }
        if (m_activeFormEditor) {
            const QPoint vpPt = event->position().toPoint();
            if (!m_activeFormEditor->geometry().contains(vpPt)) {
                if (!commitActiveFormFieldEditor()) {
                    event->accept();
                    return;
                }
            }
        }

        int formHitPage = -1;
        const auto* hitField = hitTestFormField(docX, docY, &formHitPage);
        if (hitField && formHitPage >= 0) {
            if (hitField->isReadOnly()) {
                event->accept();
                return;
            }
            switch (hitField->type) {
                case pdf::FormFieldType::PushButton:
                    event->accept();
                    return;
                case pdf::FormFieldType::CheckBox:
                    toggleFormField(formHitPage, hitField->fieldName, hitField->controlIndex, !hitField->isChecked);
                    event->accept();
                    return;
                case pdf::FormFieldType::RadioButton:
                    if (!hitField->isChecked) {
                        toggleFormField(formHitPage, hitField->fieldName, hitField->controlIndex, true);
                    }
                    event->accept();
                    return;
                case pdf::FormFieldType::TextField:
                case pdf::FormFieldType::ComboBox:
                case pdf::FormFieldType::ListBox:
                    activateFormFieldEditor(formHitPage, *hitField);
                    event->accept();
                    return;
                default:
                    break;
            }
        }

        int page = layout().getPageAt(docX, docY);
        if (page >= 0) {
            double px = 0.0, py = 0.0;
            if (layout().documentToPagePoints(page, docX, docY, px, py)) {
                if (m_selectionController.startSelection(page, px, py)) {
                    viewport()->update();
                    Q_EMIT selectionChanged();
                    event->accept();
                    return;
                }
            }
        }
        clearSelection();
    }
    QAbstractScrollArea::mousePressEvent(event);
}

void PdfViewerWidget::mouseMoveEvent(QMouseEvent* event) {
    if (m_inkController.isDrawing() && isDocumentOpen() && m_inkController.currentPage() >= 0) {
        const double dpr = effectiveDpr();
        const int64_t docX = currentDocScrollX() + static_cast<int64_t>(std::round(event->position().x() * dpr));
        const int64_t docY = currentDocScrollY() + static_cast<int64_t>(std::round(event->position().y() * dpr));
        if (m_inkController.extendStroke(layout(), docX, docY)) {
            viewport()->update();
        }
        event->accept();
        return;
    }
    if (m_redactionController.isDragging() && isDocumentOpen()) {
        const double dpr = effectiveDpr();
        const int64_t docX = currentDocScrollX() + static_cast<int64_t>(std::round(event->position().x() * dpr));
        const int64_t docY = currentDocScrollY() + static_cast<int64_t>(std::round(event->position().y() * dpr));
        m_redactionController.updateDrag(QPointF(static_cast<qreal>(docX), static_cast<qreal>(docY)));
        viewport()->update();
        event->accept();
        return;
    }
    if (m_cropController.isDragging() && isDocumentOpen()) {
        const double dpr = effectiveDpr();
        const int64_t docX = currentDocScrollX() + static_cast<int64_t>(std::round(event->position().x() * dpr));
        const int64_t docY = currentDocScrollY() + static_cast<int64_t>(std::round(event->position().y() * dpr));
        m_cropController.updateDrag(QPointF(static_cast<qreal>(docX), static_cast<qreal>(docY)));
        viewport()->update();
        event->accept();
        return;
    }
    if (m_selectionController.isSelecting() && isDocumentOpen()) {
        const double dpr = effectiveDpr();
        const int64_t docX = currentDocScrollX() + static_cast<int64_t>(std::round(event->position().x() * dpr));
        const int64_t docY = currentDocScrollY() + static_cast<int64_t>(std::round(event->position().y() * dpr));

        int page = layout().getPageAt(docX, docY);
        if (page < 0 && m_pageCount > 0) {
            // Find closest page vertically to gracefully handle inter-page gaps and outer margins
            for (int p = 0; p < m_pageCount; ++p) {
                const auto& pl = layout().getPageLayout(p);
                if (docY >= pl.topPixel && docY <= pl.bottomPixel()) {
                    page = p;
                    break;
                }
            }
            if (page < 0) {
                if (docY < layout().getPageLayout(0).topPixel) {
                    page = 0;
                } else if (docY > layout().getPageLayout(m_pageCount - 1).bottomPixel()) {
                    page = m_pageCount - 1;
                } else {
                    for (int p = 0; p + 1 < m_pageCount; ++p) {
                        if (docY > layout().getPageLayout(p).bottomPixel() &&
                            docY < layout().getPageLayout(p + 1).topPixel) {
                            page = (p >= m_selectionController.selectionStart().pageIndex) ? (p + 1) : p;
                            break;
                        }
                    }
                }
            }
        }

        if (page >= 0 && page < m_pageCount) {
            double px = 0.0, py = 0.0;
            if (layout().documentToPagePoints(page, docX, docY, px, py)) {
                bool changed = false;
                if (m_selectionController.updateSelectionEnd(page, px, py, changed)) {
                    if (changed) {
                        viewport()->update();
                        Q_EMIT selectionChanged();
                    }
                    event->accept();
                    return;
                }
            }
        }
    } else if (isDocumentOpen()) {
        const double dpr = effectiveDpr();
        const int64_t docX = currentDocScrollX() + static_cast<int64_t>(std::round(event->position().x() * dpr));
        const int64_t docY = currentDocScrollY() + static_cast<int64_t>(std::round(event->position().y() * dpr));

        int formHitPage = -1;
        const auto* hitField = hitTestFormField(docX, docY, &formHitPage);
        if (hitField) {
            if (hitField->isReadOnly()) {
                viewport()->setCursor(Qt::ForbiddenCursor);
            } else if (hitField->type == pdf::FormFieldType::TextField) {
                viewport()->setCursor(Qt::IBeamCursor);
            } else if (hitField->type == pdf::FormFieldType::CheckBox ||
                       hitField->type == pdf::FormFieldType::RadioButton ||
                       hitField->type == pdf::FormFieldType::ComboBox ||
                       hitField->type == pdf::FormFieldType::ListBox ||
                       hitField->type == pdf::FormFieldType::PushButton) {
                viewport()->setCursor(Qt::PointingHandCursor);
            } else {
                viewport()->setCursor(Qt::ArrowCursor);
            }
            QAbstractScrollArea::mouseMoveEvent(event);
            return;
        }

        int page = layout().getPageAt(docX, docY);
        bool overText = false;
        if (page >= 0) {
            double px = 0.0, py = 0.0;
            if (layout().documentToPagePoints(page, docX, docY, px, py)) {
                overText = m_selectionController.isOverText(page, px, py);
            }
        }
        viewport()->setCursor(overText ? Qt::IBeamCursor : Qt::ArrowCursor);
    }
    QAbstractScrollArea::mouseMoveEvent(event);
}

void PdfViewerWidget::mouseReleaseEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton && m_inkController.isDrawing()) {
        int page = -1;
        std::vector<pdf::AnnotationPoint> stroke;
        if (m_inkController.finishStroke(page, stroke)) {
            addInkAnnotation(page, {std::move(stroke)}, m_inkController.color(), m_inkController.borderWidth());
        }
        viewport()->update();
        event->accept();
        return;
    }
    if (event->button() == Qt::LeftButton && m_redactionController.isDragging()) {
        int page = -1;
        pdf::ipc::RedactRect rect;
        if (m_redactionController.finishDrag(layout(), isDocumentOpen(), page, rect)) {
            addStagedRedaction(page, rect);
        }
        viewport()->update();
        event->accept();
        return;
    }
    if (event->button() == Qt::LeftButton && m_cropController.isDragging()) {
        bool tooSmall = false;
        const bool ok = m_cropController.finishDrag(layout(), isDocumentOpen(), &tooSmall);
        if (!ok && tooSmall) {
            Q_EMIT loadError(tr("Crop area must be at least 10 x 10 pt."));
        }
        Q_EMIT cropPendingChanged(m_cropController.hasPendingCrop());
        viewport()->update();
        event->accept();
        return;
    }
    bool cleared = false;
    if (event->button() == Qt::LeftButton && m_selectionController.finishSelection(cleared)) {
        if (cleared) {
            clearSelection();
        }
        event->accept();
        return;
    }
    QAbstractScrollArea::mouseReleaseEvent(event);
}

void PdfViewerWidget::keyPressEvent(QKeyEvent* event) {
    if (event->matches(QKeySequence::Copy)) {
        copySelection();
        event->accept();
        return;
    }

    if (!isDocumentOpen()) {
        QAbstractScrollArea::keyPressEvent(event);
        return;
    }

    const int key = event->key();
    const Qt::KeyboardModifiers mods = event->modifiers();

    if (key == Qt::Key_Tab && !(mods & Qt::ControlModifier)) {
        if (navigateFormField(true)) {
            event->accept();
            return;
        }
    } else if (key == Qt::Key_Backtab || (key == Qt::Key_Tab && (mods & Qt::ShiftModifier))) {
        if (navigateFormField(false)) {
            event->accept();
            return;
        }
    } else if (key == Qt::Key_Escape && m_activeFormEditor) {
        cancelActiveFormFieldEditor();
        event->accept();
        return;
    } else if (key == Qt::Key_Escape &&
               (m_cropController.isMode() || m_cropController.hasPendingCrop() || m_cropController.isDragging())) {
        cancelCropMode();
        event->accept();
        return;
    } else if ((key == Qt::Key_Return || key == Qt::Key_Enter) &&
               m_cropController.isMode() && m_cropController.hasPendingCrop()) {
        applyPendingCrop();
        event->accept();
        return;
    }

    const int singleStepY = verticalScrollBar()->singleStep() > 0 ? verticalScrollBar()->singleStep() : 40;
    const int singleStepX = horizontalScrollBar()->singleStep() > 0 ? horizontalScrollBar()->singleStep() : 40;
    const int pageStepY = verticalScrollBar()->pageStep() > 0 ? verticalScrollBar()->pageStep() : viewport()->height();

    // 1b. SinglePage mode: paging past the edge of the page flips to the neighbouring page,
    //     and Left/Right flip when the page has no horizontal scroll range.
    if (layout().viewMode() == layout::ViewMode::SinglePage) {
        const bool forward = (key == Qt::Key_PageDown) || (key == Qt::Key_Space && !(mods & Qt::ShiftModifier));
        const bool backward = (key == Qt::Key_PageUp) || (key == Qt::Key_Space && (mods & Qt::ShiftModifier));
        auto* vbar = verticalScrollBar();
        if (forward && vbar->value() >= vbar->maximum()) {
            nextPage();
            event->accept();
            return;
        }
        if (backward && vbar->value() <= vbar->minimum()) {
            if (currentPage() > 0) {
                goToPage(currentPage() - 1);
                vbar->setValue(vbar->maximum());
            }
            event->accept();
            return;
        }
        const bool noHScroll = horizontalScrollBar()->maximum() == 0;
        if (noHScroll && mods == Qt::NoModifier && key == Qt::Key_Right) {
            nextPage();
            event->accept();
            return;
        }
        if (noHScroll && mods == Qt::NoModifier && key == Qt::Key_Left) {
            previousPage();
            event->accept();
            return;
        }
    }

    // 1. Home / End bounds navigation
    if (key == Qt::Key_Home && (mods == Qt::NoModifier || mods == Qt::ControlModifier)) {
        goToPage(0);
        event->accept();
        return;
    }
    if (key == Qt::Key_End && (mods == Qt::NoModifier || mods == Qt::ControlModifier)) {
        if (pageCount() > 0) {
            goToPage(pageCount() - 1);
        }
        event->accept();
        return;
    }

    // 2. PageDown / Space (forward) and PageUp / Shift+Space (backward)
    if (key == Qt::Key_PageDown) {
        verticalScrollBar()->setValue(verticalScrollBar()->value() + pageStepY);
        event->accept();
        return;
    }
    if (key == Qt::Key_PageUp) {
        verticalScrollBar()->setValue(verticalScrollBar()->value() - pageStepY);
        event->accept();
        return;
    }
    if (key == Qt::Key_Space) {
        if (mods & Qt::ShiftModifier) {
            verticalScrollBar()->setValue(verticalScrollBar()->value() - pageStepY);
        } else {
            verticalScrollBar()->setValue(verticalScrollBar()->value() + pageStepY);
        }
        event->accept();
        return;
    }

    // 3. Arrow keys & Vim navigation (J / K / L / H)
    if (key == Qt::Key_Down || (key == Qt::Key_J && (mods == Qt::NoModifier || mods == Qt::KeypadModifier))) {
        verticalScrollBar()->setValue(verticalScrollBar()->value() + singleStepY);
        event->accept();
        return;
    }
    if (key == Qt::Key_Up || (key == Qt::Key_K && (mods == Qt::NoModifier || mods == Qt::KeypadModifier))) {
        verticalScrollBar()->setValue(verticalScrollBar()->value() - singleStepY);
        event->accept();
        return;
    }
    if (key == Qt::Key_Right || (key == Qt::Key_L && (mods == Qt::NoModifier || mods == Qt::KeypadModifier))) {
        horizontalScrollBar()->setValue(horizontalScrollBar()->value() + singleStepX);
        event->accept();
        return;
    }
    if (key == Qt::Key_Left || (key == Qt::Key_H && (mods == Qt::NoModifier || mods == Qt::KeypadModifier))) {
        horizontalScrollBar()->setValue(horizontalScrollBar()->value() - singleStepX);
        event->accept();
        return;
    }

    QAbstractScrollArea::keyPressEvent(event);
}

void PdfViewerWidget::paintEvent(QPaintEvent* /*event*/) {
    QPainter painter(viewport());
    QColor vpBg;
    switch (m_colorMode) {
        case ColorMode::Inverted:     vpBg = QColor("#181818"); break;
        case ColorMode::HighContrast: vpBg = QColor("#0a0a0a"); break;
        case ColorMode::Sepia:        vpBg = QColor("#342c24"); break;
        case ColorMode::Normal:
        default:                      vpBg = QColor("#323639"); break;
    }
    painter.fillRect(viewport()->rect(), vpBg);

    if (!isDocumentOpen()) {
        if (!m_workerErrorMessage.isEmpty()) {
            drawWorkerErrorBanner(painter);
        } else {
            drawLoadingOverlay(painter);
        }
        return;
    }

    const double qDpr = effectiveDpr();
    const double qScale = pdf::quantizeScale(currentZoom());

    const int64_t scrollDocX = currentDocScrollX();
    const int64_t scrollDocY = currentDocScrollY();
    const int64_t vpWidthDevice = static_cast<int64_t>(std::round(viewport()->width() * qDpr));
    const int64_t vpHeightDevice = static_cast<int64_t>(std::round(viewport()->height() * qDpr));

    layout::Rect64 vpRectDevice{scrollDocX, scrollDocY, vpWidthDevice, vpHeightDevice};

    // Scale painter coordinates so all operations map directly 1:1 into device pixels using quantized DPR
    painter.save();
    painter.scale(1.0 / qDpr, 1.0 / qDpr);

    // 1. Draw page paper background and drop-shadows
    auto visPages = layout().getVisiblePages(scrollDocY, vpHeightDevice);
    if (visPages.isValid()) {
        for (int p = visPages.firstVisiblePage; p <= visPages.lastVisiblePage; ++p) {
            ensurePageTextRequested(p);
            requestFormFieldsForPage(p);

            const auto& pl = layout().getPageLayout(p);
            QRectF pageRect(
                static_cast<qreal>(pl.leftPixel - scrollDocX),
                static_cast<qreal>(pl.topPixel - scrollDocY),
                static_cast<qreal>(pl.widthPixel),
                static_cast<qreal>(pl.heightPixel)
            );

            QColor pageBg;
            QColor pageBorder;
            QColor shadowColor;
            switch (m_colorMode) {
                case ColorMode::Inverted:
                    pageBg = Qt::black;
                    pageBorder = QColor(50, 50, 50);
                    shadowColor = QColor(0, 0, 0, 140);
                    break;
                case ColorMode::HighContrast:
                    pageBg = QColor("#121212");
                    pageBorder = QColor(60, 60, 60);
                    shadowColor = QColor(0, 0, 0, 180);
                    break;
                case ColorMode::Sepia:
                    pageBg = QColor("#fbf0d9");
                    pageBorder = QColor(190, 175, 150);
                    shadowColor = QColor(0, 0, 0, 90);
                    break;
                case ColorMode::Normal:
                default:
                    pageBg = Qt::white;
                    pageBorder = QColor(180, 180, 180);
                    shadowColor = QColor(0, 0, 0, 80);
                    break;
            }

            // Drop shadow
            QRectF shadowRect = pageRect.adjusted(3, 3, 5, 5);
            painter.fillRect(shadowRect, shadowColor);

            // Paper background
            painter.fillRect(pageRect, pageBg);

            // Subtle border
            painter.setPen(pageBorder);
            painter.drawRect(pageRect);
        }
    }

    // 2. Query visible tiles from layout
    auto tiles = layout().getVisibleTiles(vpRectDevice, 512);

    // 3. Atomically pin visible tiles in TileCache
    std::vector<pdf::TileKey> visibleKeys;
    visibleKeys.reserve(tiles.size());
    for (const auto& t : tiles) {
        visibleKeys.push_back(pdf::TileKey::create(m_currentDocumentId, t.pageIndex, t.col, t.row, qScale, qDpr, rotation()));
    }
    m_cache.setPinnedKeys(visibleKeys);

    // 4. Draw cached tiles or placeholders, and collect pending worker requests
    std::vector<pdf::TileRenderRequest> pendingRequests;
    const int64_t vpCenterX = vpWidthDevice / 2;
    const int64_t vpCenterY = vpHeightDevice / 2;

    for (size_t i = 0; i < tiles.size(); ++i) {
        const auto& t = tiles[i];
        const auto& key = visibleKeys[i];
        const int64_t tileVpX = t.docX - scrollDocX;
        const int64_t tileVpY = t.docY - scrollDocY;
        QRectF tileRect(
            static_cast<qreal>(tileVpX),
            static_cast<qreal>(tileVpY),
            static_cast<qreal>(t.tileWidth),
            static_cast<qreal>(t.tileHeight)
        );

        if (layout().getPageLayout(t.pageIndex).geometry.isPlaceholder) {
            drawErrorPlaceholder(painter, tileRect);
            continue;
        }

        std::optional<pdf::PixelBuffer> cachedBuf;
        auto action = m_tileController.evaluateVisibleTile(
            key, t, tileVpX, tileVpY, vpCenterX, vpCenterY,
            m_currentDocumentId, m_currentGeneration, qScale, qDpr, rotation(),
            m_cache, pendingRequests, &cachedBuf);

        if (action == VisibleTileAction::DrawCached && cachedBuf.has_value()) {
            if (m_colorMode == ColorMode::Normal) {
                QImage img = toQImage(*cachedBuf);
                painter.drawImage(QPointF(static_cast<qreal>(tileVpX), static_cast<qreal>(tileVpY)), img);
            } else {
                auto it = m_transformedPixmapCache.find(key);
                if (it != m_transformedPixmapCache.end()) {
                    painter.drawPixmap(QPointF(static_cast<qreal>(tileVpX), static_cast<qreal>(tileVpY)), it->second);
                } else {
                    QImage img = applyColorMode(toQImage(*cachedBuf), m_colorMode);
                    QPixmap pixmap = QPixmap::fromImage(img);
                    if (m_transformedPixmapCache.size() >= 32) {
                        // Prune entries outside the visible set to strictly bound cache memory
                        for (auto iter = m_transformedPixmapCache.begin(); iter != m_transformedPixmapCache.end(); ) {
                            if (std::find(visibleKeys.begin(), visibleKeys.end(), iter->first) == visibleKeys.end()) {
                                iter = m_transformedPixmapCache.erase(iter);
                            } else {
                                ++iter;
                            }
                        }
                        if (m_transformedPixmapCache.size() >= 32) {
                            m_transformedPixmapCache.clear();
                        }
                    }
                    m_transformedPixmapCache.emplace(key, pixmap);
                    painter.drawPixmap(QPointF(static_cast<qreal>(tileVpX), static_cast<qreal>(tileVpY)), pixmap);
                }
            }
        } else if (action == VisibleTileAction::DrawError) {
            drawErrorPlaceholder(painter, tileRect);
        } else if (action == VisibleTileAction::DrawPendingNoFallback) {
            drawPendingPlaceholder(painter, tileRect);
        } else {
            // DrawPendingWithFallback: draw placeholder (plus a scaled earlier-zoom stand-in if we have one)
            drawPendingPlaceholder(painter, tileRect);
            if (!m_tileController.fallbackScales().empty()) {
                drawFallbackTile(painter, t, tileRect, qScale, qDpr);
            }
        }
    }

    // 5. Prefetch ring: one viewport height above and below the visible area
    if (m_tileController.isPrefetchEnabled() && !tiles.empty()) {
        const int64_t ringTop = std::max<int64_t>(0, scrollDocY - vpHeightDevice);
        const int64_t ringBottom = std::min<int64_t>(layout().totalDocumentHeight(), scrollDocY + 2 * vpHeightDevice);
        if (ringBottom > ringTop) {
            std::unordered_set<pdf::TileKey, pdf::TileKeyHash> visibleSet(visibleKeys.begin(), visibleKeys.end());
            const auto ringTiles = layout().getVisibleTiles({scrollDocX, ringTop, vpWidthDevice, ringBottom - ringTop}, 512);
            m_tileController.schedulePrefetch(
                ringTiles, visibleSet, scrollDocX, scrollDocY, vpCenterX, vpCenterY,
                m_currentDocumentId, m_currentGeneration, qScale, qDpr, rotation(),
                m_cache, pendingRequests);
        }
    }

    if (!pendingRequests.empty()) {
        m_tileController.submitRequests(std::move(pendingRequests), m_renderWorker);
    }
    if (m_outlineRequestPending && !tiles.empty()) {
        m_outlineRequestPending = false;
        m_renderWorker.requestDocumentOutline(m_currentDocumentId);
    }

    // 6. Draw selection highlights over rendered pages
    if (visPages.isValid() && (hasSelection() || m_searchController.hasMatches())) {
        const double effScale = qScale * qDpr;
        for (int p = visPages.firstVisiblePage; p <= visPages.lastVisiblePage; ++p) {
            const auto& pl = layout().getPageLayout(p);
            drawSearchHighlights(painter, p, pl, scrollDocX, scrollDocY, effScale);
            if (hasSelection()) {
                drawSelection(painter, p, pl, scrollDocX, scrollDocY, effScale);
            }
        }
    }

    // 7. Draw staged redactions and active redaction rubber-band
    if (visPages.isValid()) {
        const double effScale = qScale * qDpr;
        m_redactionController.drawOverlays(painter, layout(), visPages, scrollDocX, scrollDocY, effScale);
        m_cropController.drawOverlays(painter, layout(), visPages, scrollDocX, scrollDocY);
    }

    // 8. Draw active ink drawing stroke
    m_inkController.drawActiveStroke(painter, layout(), m_pageCount, scrollDocX, scrollDocY);

    painter.restore();

    drawLoadingOverlay(painter);
}

void PdfViewerWidget::setRedactionMode(bool enabled) {
    if (!m_redactionController.setMode(enabled)) {
        return;
    }
    if (m_redactionController.isMode()) {
        if (m_cropController.isMode()) {
            setCropMode(false);
        }
        if (m_inkController.isMode()) {
            setInkDrawingMode(false);
        }
        clearSelection();
    }
    viewport()->setCursor(m_redactionController.isMode() ? Qt::CrossCursor : Qt::IBeamCursor);
    viewport()->update();
    Q_EMIT redactionModeChanged(m_redactionController.isMode());
}

void PdfViewerWidget::setInkDrawingMode(bool enabled) {
    if (!m_inkController.setMode(enabled)) {
        return;
    }
    if (m_inkController.isMode()) {
        if (m_cropController.isMode()) {
            setCropMode(false);
        }
        if (m_redactionController.isMode()) {
            setRedactionMode(false);
        }
        clearSelection();
    }
    viewport()->setCursor(m_inkController.isMode() ? Qt::CrossCursor : Qt::IBeamCursor);
    viewport()->update();
    Q_EMIT inkDrawingModeChanged(m_inkController.isMode());
}

void PdfViewerWidget::setCropMode(bool enabled) {
    if (enabled && (!m_hasDocument || m_pageCount <= 0)) {
        return;
    }
    if (enabled && hasStagedRedactions()) {
        Q_EMIT loadError(tr("Clear staged redaction marks before cropping a page."));
        return;
    }
    const bool hadPending = m_cropController.hasPendingCrop();
    if (enabled) {
        if (m_redactionController.isMode()) {
            setRedactionMode(false);
        }
        m_inkController.resetStroke();
        if (m_inkController.isMode()) {
            setInkDrawingMode(false);
        }
        if (m_activeFormEditor) {
            if (!commitActiveFormFieldEditor()) {
                cancelActiveFormFieldEditor();
            }
        }
        clearSelection();
    }
    if (!m_cropController.setMode(enabled)) {
        return;
    }
    if (!enabled) {
        viewport()->setCursor(
            (m_redactionController.isMode() || m_inkController.isMode()) ? Qt::CrossCursor : Qt::IBeamCursor);
    } else {
        viewport()->setCursor(Qt::CrossCursor);
    }
    viewport()->update();
    if (hadPending || !enabled) {
        Q_EMIT cropPendingChanged(false);
    }
    Q_EMIT cropModeChanged(m_cropController.isMode());
}

void PdfViewerWidget::cancelCropMode() {
    setCropMode(false);
}

bool PdfViewerWidget::applyPendingCrop() {
    if (!m_cropController.isMode() || !m_cropController.hasPendingCrop()) {
        return false;
    }
    const int page = m_cropController.pendingPage();
    const pdf::PageRect rect = m_cropController.pendingDisplayRect();
    if (!cropPage(page, rect)) {
        return false;
    }
    setCropMode(false);
    return true;
}

bool PdfViewerWidget::ensurePageMediaBoxResolved(int pageIndex) {
    if (pageIndex < 0 || pageIndex >= m_pageCount) {
        return false;
    }
    const pdf::PageGeometry current = layout().getPageLayout(pageIndex).geometry;
    if (!current.isValid() || current.isPlaceholder) {
        return false;
    }
    if (!current.mediaBoxUnresolved) {
        return true;
    }
    const auto response = m_renderWorker.setPageGeometrySync(
        m_currentDocumentId, pageIndex,
        pdf::ipc::SetPageGeometryAction::Resolve, 0, {});
    if (!response.success || !response.geometry.isValid() || response.geometry.isPlaceholder ||
        response.geometry.mediaBoxUnresolved) {
        Q_EMIT loadError(tr("Could not resolve page bounds: %1").arg(response.errorMessage));
        return false;
    }
    const auto layoutResult =
        m_layoutController.setPageGeometry(pageIndex, response.geometry, currentViewportGeometry());
    applyLayoutResult(layoutResult);
    return true;
}

bool PdfViewerWidget::preparePageGeometryMutation(int& pageIndex) {
    if (!m_hasDocument || m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    if (pageIndex < 0) {
        pageIndex = currentPage();
    }
    if (pageIndex < 0 || pageIndex >= m_pageCount) {
        return false;
    }
    if (hasStagedRedactions()) {
        Q_EMIT loadError(tr("Clear staged redaction marks before rotating or cropping a page."));
        return false;
    }
    m_inkController.resetStroke();
    if (m_activeFormEditor) {
        if (!commitActiveFormFieldEditor()) {
            cancelActiveFormFieldEditor();
        }
    }
    if (m_cropController.hasPendingCrop() || m_cropController.isDragging()) {
        m_cropController.resetDrag();
        m_cropController.clearPending();
        Q_EMIT cropPendingChanged(false);
    }
    return ensurePageMediaBoxResolved(pageIndex);
}

void PdfViewerWidget::applyPageGeometryUpdate(int pageIndex, const pdf::PageGeometry& geometry) {
    if (!geometry.isValid() || geometry.isPlaceholder) {
        return;
    }
    const auto layoutResult =
        m_layoutController.setPageGeometry(pageIndex, geometry, currentViewportGeometry());
    applyLayoutResult(layoutResult);
    m_cache.invalidatePage(m_currentDocumentId, pageIndex);
    m_transformedPixmapCache.clear();
    m_tileController.clearInFlight();
    m_selectionController.invalidatePageText(pageIndex);
    clearSelection();
    m_formFieldsCache.erase(pageIndex);

    const QString activeQuery = m_searchController.searchQuery();
    if (!activeQuery.trimmed().isEmpty()) {
        findText(activeQuery, m_searchController.matchCase());
    }
    viewport()->update();
    Q_EMIT pageGeometryChanged(pageIndex, geometry);
}

bool PdfViewerWidget::rotatePageClockwise(int pageIndex) {
    if (!preparePageGeometryMutation(pageIndex)) {
        return false;
    }
    const pdf::PageGeometry before = layout().getPageLayout(pageIndex).geometry;
    if (!before.isValid() || before.isPlaceholder) {
        return false;
    }
    const int beforeDeg = ((before.rotation % 4) + 4) % 4 * 90;
    return setPageRotationPersistent(pageIndex, (beforeDeg + 90) % 360);
}

bool PdfViewerWidget::rotatePageCounterClockwise(int pageIndex) {
    if (!preparePageGeometryMutation(pageIndex)) {
        return false;
    }
    const pdf::PageGeometry before = layout().getPageLayout(pageIndex).geometry;
    if (!before.isValid() || before.isPlaceholder) {
        return false;
    }
    const int beforeDeg = ((before.rotation % 4) + 4) % 4 * 90;
    return setPageRotationPersistent(pageIndex, (beforeDeg + 270) % 360);
}

bool PdfViewerWidget::setPageRotationPersistent(int pageIndex, int rotationDegrees) {
    if (!preparePageGeometryMutation(pageIndex)) {
        return false;
    }
    if (rotationDegrees != 0 && rotationDegrees != 90 &&
        rotationDegrees != 180 && rotationDegrees != 270) {
        Q_EMIT loadError(tr("Invalid page rotation angle."));
        return false;
    }
    const pdf::PageGeometry before = layout().getPageLayout(pageIndex).geometry;
    if (!before.isValid() || before.isPlaceholder) {
        return false;
    }
    QScopedValueRollback<bool> editGuard(m_editInProgress, true);
    const int beforeDeg = ((before.rotation % 4) + 4) % 4 * 90;
    const auto response = m_renderWorker.setPageGeometrySync(
        m_currentDocumentId, pageIndex,
        pdf::ipc::SetPageGeometryAction::Rotate, rotationDegrees, {});
    if (!response.success) {
        Q_EMIT loadError(tr("Could not rotate page: %1").arg(response.errorMessage));
        return false;
    }
    const int afterDeg = ((response.geometry.rotation % 4) + 4) % 4 * 90;
    m_editLog.recordRotatePage(pageIndex, beforeDeg, afterDeg);
    applyPageGeometryUpdate(pageIndex, response.geometry);
    return true;
}

bool PdfViewerWidget::cropPage(int pageIndex, const pdf::PageRect& displayRect) {
    if (!preparePageGeometryMutation(pageIndex)) {
        return false;
    }
    const pdf::PageGeometry before = layout().getPageLayout(pageIndex).geometry;
    pdf::PageRect cropBox;
    if (!pdf::displayRectToCropBox(before, displayRect, cropBox)) {
        Q_EMIT loadError(tr("Selected crop box is invalid or out of bounds."));
        return false;
    }
    QScopedValueRollback<bool> editGuard(m_editInProgress, true);
    const auto response = m_renderWorker.setPageGeometrySync(
        m_currentDocumentId, pageIndex,
        pdf::ipc::SetPageGeometryAction::Crop, 0, cropBox);
    if (!response.success) {
        Q_EMIT loadError(tr("Could not crop page: %1").arg(response.errorMessage));
        return false;
    }
    const pdf::PageRect cropBefore{before.left, before.bottom, before.right, before.top};
    const pdf::PageRect cropAfter{response.geometry.left, response.geometry.bottom,
                                  response.geometry.right, response.geometry.top};
    m_editLog.recordSetPageCrop(pageIndex, cropBefore, cropAfter,
                                before.hasExplicitCrop, response.geometry.hasExplicitCrop);
    applyPageGeometryUpdate(pageIndex, response.geometry);
    return true;
}

bool PdfViewerWidget::resetPageCrop(int pageIndex) {
    if (!preparePageGeometryMutation(pageIndex)) {
        return false;
    }
    const pdf::PageGeometry before = layout().getPageLayout(pageIndex).geometry;
    if (!before.isValid() || before.isPlaceholder) {
        return false;
    }
    QScopedValueRollback<bool> editGuard(m_editInProgress, true);
    const auto response = m_renderWorker.setPageGeometrySync(
        m_currentDocumentId, pageIndex,
        pdf::ipc::SetPageGeometryAction::ResetCrop, 0, {});
    if (!response.success) {
        Q_EMIT loadError(tr("Could not reset page crop: %1").arg(response.errorMessage));
        return false;
    }
    const pdf::PageRect cropBefore{before.left, before.bottom, before.right, before.top};
    const pdf::PageRect mediaRect{before.mediaLeft, before.mediaBottom,
                                  before.mediaRight, before.mediaTop};
    m_editLog.recordSetPageCrop(pageIndex, cropBefore, mediaRect,
                                before.hasExplicitCrop, false);
    applyPageGeometryUpdate(pageIndex, response.geometry);
    return true;
}

bool PdfViewerWidget::applyGeometryHistoryCommand(bool undo, const pdf::EditCommand& cmd) {
    pdf::ipc::SetPageGeometryResponse response;
    if (cmd.type == pdf::EditCommandType::RotatePage) {
        const int targetRotation = undo ? cmd.rotationBefore : cmd.rotationAfter;
        response = m_renderWorker.setPageGeometrySync(
            m_currentDocumentId, cmd.pageIndex,
            pdf::ipc::SetPageGeometryAction::Rotate, targetRotation, {});
    } else if (cmd.type == pdf::EditCommandType::SetPageCrop) {
        const bool explicitTarget = undo ? cmd.hadExplicitCropBefore : cmd.hadExplicitCropAfter;
        const pdf::PageRect targetBox = undo ? cmd.cropBefore : cmd.cropAfter;
        response = m_renderWorker.setPageGeometrySync(
            m_currentDocumentId, cmd.pageIndex,
            explicitTarget ? pdf::ipc::SetPageGeometryAction::Crop
                           : pdf::ipc::SetPageGeometryAction::ResetCrop,
            0, targetBox);
    } else {
        return false;
    }
    if (!response.success) {
        Q_EMIT loadError(tr("Could not %1 page geometry: %2")
                             .arg(undo ? tr("undo") : tr("redo"), response.errorMessage));
        return false;
    }
    applyPageGeometryUpdate(cmd.pageIndex, response.geometry);
    return true;
}

void PdfViewerWidget::clearStagedRedactions() {
    if (!m_redactionController.clear()) {
        return;
    }
    viewport()->update();
    Q_EMIT redactionMarksChanged();
}

void PdfViewerWidget::addStagedRedaction(int pageIndex, const pdf::ipc::RedactRect& rect) {
    if (!m_redactionController.addStaged(pageIndex, rect, m_pageCount)) {
        return;
    }
    viewport()->update();
    Q_EMIT redactionMarksChanged();
}

bool PdfViewerWidget::markSelectionForRedaction() {
    if (!hasSelection() || !isDocumentOpen()) {
        return false;
    }
    bool forward = (m_selectionController.selectionStart().pageIndex < m_selectionController.selectionEnd().pageIndex) ||
                   (m_selectionController.selectionStart().pageIndex == m_selectionController.selectionEnd().pageIndex && m_selectionController.selectionStart().charIndex <= m_selectionController.selectionEnd().charIndex);
    int p0 = forward ? m_selectionController.selectionStart().pageIndex : m_selectionController.selectionEnd().pageIndex;
    int p1 = forward ? m_selectionController.selectionEnd().pageIndex : m_selectionController.selectionStart().pageIndex;
    int c0 = forward ? m_selectionController.selectionStart().charIndex : m_selectionController.selectionEnd().charIndex;
    int c1 = forward ? m_selectionController.selectionEnd().charIndex : m_selectionController.selectionStart().charIndex;

    // Redaction must never be silently partial: every page in the range needs its text. Pages the
    // LRU text cache evicted (or that are still in flight) are fetched synchronously; if any page
    // still cannot be obtained, nothing is staged and the caller is told.
    std::vector<std::pair<int, std::shared_ptr<const pdf::PageText>>> texts;
    for (int p = p0; p <= p1; ++p) {
        std::shared_ptr<const pdf::PageText> pt = m_selectionController.getPageText(p);
        if (!pt) {
            pt = m_renderWorker.getPageTextSync(m_currentDocumentId, p);
            if (!pt) {
                return false;
            }
        }
        texts.emplace_back(p, std::move(pt));
    }

    bool addedAny = false;
    for (const auto& [p, ptr] : texts) {
        const auto& pt = *ptr;
        const int startChar = (p == p0) ? c0 : 0;
        const int endChar = (p == p1) ? c1 : static_cast<int>(pt.charCount()) - 1;
        const auto& pl = layout().getPageLayout(p);
        // Selection rectangles are already canonical page points (unrotated, top-left origin).
        for (const auto& r : pt.getSelectionRects(startChar, endChar)) {
            if (m_redactionController.stageSelectionRect(p, r, pl.widthPoints, pl.heightPoints)) {
                addedAny = true;
            }
        }
    }
    clearSelection();
    if (addedAny) {
        viewport()->update();
        Q_EMIT redactionMarksChanged();
    }
    return true;
}

bool PdfViewerWidget::markupSelection(pdf::AnnotationSubtype subtype, uint32_t colorArgb) {
    if (!hasSelection() || !m_hasDocument || m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    QScopedValueRollback<bool> editGuard(m_editInProgress, true);

    bool forward = (m_selectionController.selectionStart().pageIndex < m_selectionController.selectionEnd().pageIndex) ||
                   (m_selectionController.selectionStart().pageIndex == m_selectionController.selectionEnd().pageIndex && m_selectionController.selectionStart().charIndex <= m_selectionController.selectionEnd().charIndex);
    int p0 = forward ? m_selectionController.selectionStart().pageIndex : m_selectionController.selectionEnd().pageIndex;
    int p1 = forward ? m_selectionController.selectionEnd().pageIndex : m_selectionController.selectionStart().pageIndex;
    int c0 = forward ? m_selectionController.selectionStart().charIndex : m_selectionController.selectionEnd().charIndex;
    int c1 = forward ? m_selectionController.selectionEnd().charIndex : m_selectionController.selectionStart().charIndex;

    bool anyAdded = false;

    for (int p = p0; p <= p1; ++p) {
        auto textPtr = m_selectionController.getPageText(p);
        if (!textPtr) {
            continue;
        }
        const auto& pt = *textPtr;
        int startChar = (p == p0) ? c0 : 0;
        int endChar = (p == p1) ? c1 : static_cast<int>(pt.charCount()) - 1;
        auto rects = pt.getSelectionRects(startChar, endChar);
        if (rects.empty()) {
            continue;
        }

        const auto built = ViewerAnnotationBuilder::buildMarkup(pt, p, startChar, endChar, subtype, colorArgb);
        if (built.error == ViewerAnnotationBuilder::BuildError::MarkupNoCoordinates) {
            Q_EMIT loadError(tr("Could not determine PDF coordinates for the selected text."));
            continue;
        }
        if (built.error != ViewerAnnotationBuilder::BuildError::None) {
            continue;
        }

        const auto response = m_renderWorker.addAnnotationSync(m_currentDocumentId, p, built.item);
        if (!response.success) {
            Q_EMIT loadError(tr("Could not apply markup on page %1: %2").arg(p + 1).arg(response.errorMessage));
            continue;
        }
        m_editLog.recordAddAnnotation(p, built.item);
        anyAdded = true;
    }

    if (anyAdded) {
        clearSelection();
        m_cache.clear();
        m_tileController.clearInFlight();
        ++m_currentGeneration;
        m_renderWorker.setGeneration(m_currentGeneration);
        viewport()->update();
    }
    return anyAdded;
}

bool PdfViewerWidget::highlightSelection(uint32_t colorArgb) {
    return markupSelection(pdf::AnnotationSubtype::Highlight, colorArgb);
}

bool PdfViewerWidget::underlineSelection(uint32_t colorArgb) {
    return markupSelection(pdf::AnnotationSubtype::Underline, colorArgb);
}

bool PdfViewerWidget::strikeOutSelection(uint32_t colorArgb) {
    return markupSelection(pdf::AnnotationSubtype::StrikeOut, colorArgb);
}

bool PdfViewerWidget::squigglySelection(uint32_t colorArgb) {
    return markupSelection(pdf::AnnotationSubtype::Squiggly, colorArgb);
}

bool PdfViewerWidget::addTextAnnotation(int pageIndex, double userX, double userY, const QString& contents, uint32_t colorArgb) {
    if (!m_hasDocument || m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    if (pageIndex < 0 || pageIndex >= m_pageCount) {
        return false;
    }
    QScopedValueRollback<bool> editGuard(m_editInProgress, true);

    const auto built = ViewerAnnotationBuilder::buildText(pageIndex, userX, userY, contents, colorArgb);
    if (built.error != ViewerAnnotationBuilder::BuildError::None) {
        return false;
    }

    const auto response = m_renderWorker.addAnnotationSync(m_currentDocumentId, pageIndex, built.item);
    if (!response.success) {
        Q_EMIT loadError(tr("Could not add sticky note: %1").arg(response.errorMessage));
        return false;
    }

    m_editLog.recordAddAnnotation(pageIndex, built.item);
    refreshAfterEdit();
    return true;
}

bool PdfViewerWidget::addSquareAnnotation(int pageIndex, const QRectF& pagePointsRect, uint32_t colorArgb, double borderWidth) {
    if (!m_hasDocument || m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    if (pageIndex < 0 || pageIndex >= m_pageCount) {
        return false;
    }
    const auto built = ViewerAnnotationBuilder::buildSquare(pageIndex, pagePointsRect, colorArgb, borderWidth);
    if (built.error != ViewerAnnotationBuilder::BuildError::None) {
        return false;
    }
    QScopedValueRollback<bool> editGuard(m_editInProgress, true);

    const auto response = m_renderWorker.addAnnotationSync(m_currentDocumentId, pageIndex, built.item);
    if (!response.success) {
        Q_EMIT loadError(tr("Could not add square annotation: %1").arg(response.errorMessage));
        return false;
    }

    m_editLog.recordAddAnnotation(pageIndex, built.item);
    refreshAfterEdit();
    return true;
}

bool PdfViewerWidget::addCircleAnnotation(int pageIndex, const QRectF& pagePointsRect, uint32_t colorArgb, double borderWidth) {
    if (!m_hasDocument || m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    if (pageIndex < 0 || pageIndex >= m_pageCount) {
        return false;
    }
    const auto built = ViewerAnnotationBuilder::buildCircle(pageIndex, pagePointsRect, colorArgb, borderWidth);
    if (built.error != ViewerAnnotationBuilder::BuildError::None) {
        return false;
    }
    QScopedValueRollback<bool> editGuard(m_editInProgress, true);

    const auto response = m_renderWorker.addAnnotationSync(m_currentDocumentId, pageIndex, built.item);
    if (!response.success) {
        Q_EMIT loadError(tr("Could not add circle annotation: %1").arg(response.errorMessage));
        return false;
    }

    m_editLog.recordAddAnnotation(pageIndex, built.item);
    refreshAfterEdit();
    return true;
}

bool PdfViewerWidget::addInkAnnotation(int pageIndex, const std::vector<std::vector<pdf::AnnotationPoint>>& strokes, uint32_t colorArgb, double borderWidth) {
    if (!m_hasDocument || m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    if (pageIndex < 0 || pageIndex >= m_pageCount) {
        return false;
    }
    const auto built = ViewerAnnotationBuilder::buildInk(pageIndex, strokes, colorArgb, borderWidth);
    if (built.error != ViewerAnnotationBuilder::BuildError::None) {
        return false;
    }
    QScopedValueRollback<bool> editGuard(m_editInProgress, true);

    const auto response = m_renderWorker.addAnnotationSync(m_currentDocumentId, pageIndex, built.item);
    if (!response.success) {
        Q_EMIT loadError(tr("Could not add ink annotation: %1").arg(response.errorMessage));
        return false;
    }

    m_editLog.recordAddAnnotation(pageIndex, built.item);
    refreshAfterEdit();
    return true;
}

bool PdfViewerWidget::addFreeTextAnnotation(int pageIndex, const QRectF& pagePointsRect, const QString& contents, uint32_t colorArgb, double fontSize) {
    if (!m_hasDocument || m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    if (pageIndex < 0 || pageIndex >= m_pageCount) {
        return false;
    }
    const auto built = ViewerAnnotationBuilder::buildFreeText(pageIndex, pagePointsRect, contents, colorArgb, fontSize);
    if (built.error != ViewerAnnotationBuilder::BuildError::None) {
        switch (built.error) {
            case ViewerAnnotationBuilder::BuildError::Invalid:
                return false;
            case ViewerAnnotationBuilder::BuildError::TextUndrawable:
                Q_EMIT loadError(tr("Could not add text box: no installed font can draw %1. Use a sticky note for this text.")
                                     .arg(built.detail));
                return false;
            case ViewerAnnotationBuilder::BuildError::TextTooLarge:
                Q_EMIT loadError(tr("Could not add text box: the text is too long for a text box. Use a sticky note for long text."));
                return false;
            case ViewerAnnotationBuilder::BuildError::TextNothingToDraw:
                Q_EMIT loadError(tr("Could not add text box: the text has nothing to draw."));
                return false;
            default:
                return false;
        }
    }
    QScopedValueRollback<bool> editGuard(m_editInProgress, true);

    const auto response = m_renderWorker.addAnnotationSync(m_currentDocumentId, pageIndex, built.item);
    if (!response.success) {
        Q_EMIT loadError(tr("Could not add text box: %1").arg(response.errorMessage));
        return false;
    }

    m_editLog.recordAddAnnotation(pageIndex, built.item);
    refreshAfterEdit();
    return true;
}

bool PdfViewerWidget::addStampAnnotation(int pageIndex, const QRectF& pagePointsRect, const QString& stampText, uint32_t colorArgb) {
    if (!m_hasDocument || m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    if (pageIndex < 0 || pageIndex >= m_pageCount) {
        return false;
    }
    const auto built = ViewerAnnotationBuilder::buildStamp(pageIndex, pagePointsRect, stampText, colorArgb);
    if (built.error != ViewerAnnotationBuilder::BuildError::None) {
        switch (built.error) {
            case ViewerAnnotationBuilder::BuildError::Invalid:
                return false;
            case ViewerAnnotationBuilder::BuildError::StampTextTooLong:
                Q_EMIT loadError(tr("Could not add stamp: stamp text exceeds %1 characters.").arg(pdf::kMaxStampTextCharacters));
                return false;
            case ViewerAnnotationBuilder::BuildError::StampLayoutFailed:
                Q_EMIT loadError(tr("Could not add stamp: stamp text could not be laid out into vector outlines."));
                return false;
            default:
                return false;
        }
    }
    QScopedValueRollback<bool> editGuard(m_editInProgress, true);

    const auto response = m_renderWorker.addAnnotationSync(m_currentDocumentId, pageIndex, built.item);
    if (!response.success) {
        Q_EMIT loadError(tr("Could not add stamp: %1").arg(response.errorMessage));
        return false;
    }

    m_editLog.recordAddAnnotation(pageIndex, built.item);
    refreshAfterEdit();
    return true;
}

bool PdfViewerWidget::addFileAttachmentAnnotation(int pageIndex, double userX, double userY, const QString& fileName, const QByteArray& data, uint32_t colorArgb) {
    if (!m_hasDocument || m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    if (pageIndex < 0 || pageIndex >= m_pageCount) {
        return false;
    }

    const auto& pl = layout().getPageLayout(pageIndex);

    const auto built = ViewerAnnotationBuilder::buildFileAttachment(
        pageIndex, userX, userY, fileName, data, colorArgb, pl.geometry);
    if (built.error != ViewerAnnotationBuilder::BuildError::None) {
        switch (built.error) {
            case ViewerAnnotationBuilder::BuildError::AttachmentBadFileName:
                Q_EMIT loadError(tr("Could not attach file: invalid attachment filename."));
                return false;
            case ViewerAnnotationBuilder::BuildError::AttachmentBadPayload:
                Q_EMIT loadError(tr("Could not attach file: attachment payload must be between 1 byte and 16 MiB."));
                return false;
            case ViewerAnnotationBuilder::BuildError::Invalid:
                return false;
            default:
                return false;
        }
    }

    QScopedValueRollback<bool> editGuard(m_editInProgress, true);

    const auto response = m_renderWorker.addAnnotationSync(m_currentDocumentId, pageIndex, built.item);
    if (!response.success) {
        Q_EMIT loadError(tr("Could not attach file: %1").arg(response.errorMessage));
        return false;
    }

    m_editLog.recordAddAnnotation(pageIndex, built.item);
    refreshAfterEdit();
    return true;
}

QRectF PdfViewerWidget::placeOnPage(const QPointF& anchor, const QSizeF& size, const QSizeF& pageSizePoints) {
    return ViewerAnnotationBuilder::placeOnPage(anchor, size, pageSizePoints);
}

bool PdfViewerWidget::addDefaultAnnotationAt(int pageIndex, pdf::AnnotationSubtype subtype, double userX, double userY,
                                             const QString& contents) {
    if (!m_hasDocument || pageIndex < 0 || pageIndex >= m_pageCount) {
        return false;
    }
    const auto& pl = layout().getPageLayout(pageIndex);
    const QSizeF pageSize(pl.geometry.widthPoints(), pl.geometry.heightPoints());
    const QSizeF size = ViewerAnnotationBuilder::defaultAnnotationSize(subtype, pageSize, contents);
    if (size.isEmpty()) {
        return false;
    }
    const QRectF rect = ViewerAnnotationBuilder::placeOnPage(
        QPointF(userX, userY), size, pl.geometry);
    if (rect.isEmpty()) {
        return false;
    }
    switch (subtype) {
        case pdf::AnnotationSubtype::Text:     return addTextAnnotation(pageIndex, rect.left(), rect.bottom(), contents);
        case pdf::AnnotationSubtype::Square:   return addSquareAnnotation(pageIndex, rect);
        case pdf::AnnotationSubtype::Circle:   return addCircleAnnotation(pageIndex, rect);
        case pdf::AnnotationSubtype::FreeText: return addFreeTextAnnotation(pageIndex, rect, contents);
        case pdf::AnnotationSubtype::Stamp:    return addStampAnnotation(pageIndex, rect, contents.isEmpty() ? QStringLiteral("DRAFT") : contents);
        default: return false;
    }
}

bool PdfViewerWidget::deleteAnnotation(int pageIndex, const pdf::AnnotationItem& item) {
    if (!m_hasDocument || m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    if (item.name.isEmpty() || pageIndex < 0 || pageIndex >= m_pageCount) {
        return false;
    }
    QScopedValueRollback<bool> editGuard(m_editInProgress, true);

    const auto response = m_renderWorker.removeAnnotationSync(m_currentDocumentId, pageIndex, item.name);
    if (!response.success || response.removedCount == 0) {
        Q_EMIT loadError(tr("Could not delete annotation: %1").arg(response.errorMessage));
        return false;
    }

    // The worker lists a text box without its outline, but undoing the deletion has to draw it again (the worker refuses
    // a text box whose text its own font cannot draw). So the deletion is recorded with the whole item when this
    // session made the box, and otherwise with the text laid out afresh. A box whose text no font can draw stays as it
    // was listed.
    pdf::AnnotationItem recorded = item;
    if (item.subtype == pdf::AnnotationSubtype::FreeText && item.textOutline.empty()) {
        bool fromLog = false;
        const auto commands = m_editLog.activeCommands();
        for (auto it = commands.rbegin(); it != commands.rend() && !fromLog; ++it) {
            const bool made = it->type == pdf::EditCommandType::AddAnnotation || it->type == pdf::EditCommandType::ModifyAnnotation;
            if (made && it->pageIndex == pageIndex && it->after.name == item.name && !it->after.textOutline.empty()) {
                recorded = it->after;
                fromLog = true;
            }
        }
        if (!fromLog) {
            pdf::AnnotationItem laidOut = item;
            if (ViewerAnnotationBuilder::fitTextBoxOutline(laidOut) == ViewerAnnotationBuilder::TextBoxFit::Ok) {
                recorded = std::move(laidOut);
            }
        }
    }
    if (item.subtype == pdf::AnnotationSubtype::Stamp && item.textOutline.empty() && !item.contents.trimmed().isEmpty()) {
        bool fromLog = false;
        const auto commands = m_editLog.activeCommands();
        for (auto it = commands.rbegin(); it != commands.rend() && !fromLog; ++it) {
            const bool made = it->type == pdf::EditCommandType::AddAnnotation || it->type == pdf::EditCommandType::ModifyAnnotation;
            if (made && it->pageIndex == pageIndex && it->after.name == item.name && !it->after.textOutline.empty()) {
                recorded = it->after;
                fromLog = true;
            }
        }
        if (!fromLog) {
            const double innerW = std::abs(item.right - item.left) - 8.0;
            const double innerH = std::abs(item.top - item.bottom) - 8.0;
            const double targetFontSize = std::clamp(innerH * 0.5, 8.0, 72.0);
            FreeTextLayoutResult laid = layoutFreeText(item.contents, targetFontSize, innerW > 0.0 ? innerW : 100.0);
            if (!laid.outline.empty() && laid.outline.size() <= pdf::kMaxStampVectorElements) {
                const double midX = item.left + 4.0 + (innerW - laid.size.width()) / 2.0;
                const double midY = item.top - 4.0 - (innerH - laid.size.height()) / 2.0;
                translateOutline(laid.outline, midX > item.left ? midX : item.left + 4.0,
                                 midY < item.top ? midY : item.top - 4.0);
                recorded.textOutline = std::move(laid.outline);
            }
        }
    }
    if (item.subtype == pdf::AnnotationSubtype::FileAttachment && item.binaryPayload.isEmpty()) {
        const auto commands = m_editLog.activeCommands();
        for (auto it = commands.rbegin(); it != commands.rend(); ++it) {
            const bool made = it->type == pdf::EditCommandType::AddAnnotation || it->type == pdf::EditCommandType::ModifyAnnotation;
            if (made && it->pageIndex == pageIndex && it->after.name == item.name && !it->after.binaryPayload.isEmpty()) {
                recorded = it->after;
                break;
            }
        }
    }

    m_editLog.recordDeleteAnnotation(pageIndex, recorded);
    refreshAfterEdit();
    return true;
}

namespace {
// The annotation requests below wait for the worker inside a nested event loop. How long they may wait depends on
// who is waiting: a tooltip is only a convenience and must give up quickly (a busy worker, for example one rendering
// tiles, would otherwise leave a tooltip pending for seconds), a context menu or a double click is an explicit action,
// and listing a page's annotations before a delete is allowed to take as long as a hostile, very large page needs
// (parsing 24 ink annotations of 100,000 points took about 6 s cold, against the previous 10 s limit).
constexpr int kHoverHitTestTimeoutMs = 400;
constexpr int kExplicitHitTestTimeoutMs = 2000;
constexpr int kAnnotationListTimeoutMs = 30000;
} // namespace

QString PdfViewerWidget::annotationTooltipHtml(const QString& author, const QString& contents) {
    return ViewerAnnotationBuilder::annotationTooltipHtml(author, contents);
}

bool PdfViewerWidget::deleteAnnotationByName(int pageIndex, const QString& annotationName) {
    if (!m_hasDocument || m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    if (annotationName.isEmpty() || pageIndex < 0 || pageIndex >= m_pageCount) {
        return false;
    }

    pdf::AnnotationItem item;
    bool found = false;
    for (const auto& cmd : m_editLog.activeCommands()) {
        if (cmd.pageIndex == pageIndex) {
            if (cmd.type == pdf::EditCommandType::AddAnnotation && cmd.after.name == annotationName) {
                item = cmd.after;
                found = true;
                break;
            } else if (cmd.type == pdf::EditCommandType::ModifyAnnotation && cmd.after.name == annotationName) {
                item = cmd.after;
                found = true;
                break;
            }
        }
    }
    if (!found) {
        const auto list = m_renderWorker.listAnnotationsSync(m_currentDocumentId, pageIndex, kAnnotationListTimeoutMs);
        if (!list.success || list.truncated) {
            Q_EMIT loadError(tr("Could not delete annotation because its complete details could not be loaded."));
            return false;
        }
        for (const auto& a : list.annotations) {
            if (a.name == annotationName) {
                item = a;
                found = true;
                break;
            }
        }
    }
    if (!found) {
        return false;
    }

    return deleteAnnotation(pageIndex, item);
}

bool PdfViewerWidget::modifyTextAnnotation(int pageIndex, const pdf::AnnotationItem& before, const QString& newContents) {
    if (!m_hasDocument || m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    if (pageIndex < 0 || pageIndex >= m_pageCount || before.name.isEmpty()) {
        return false;
    }
    QScopedValueRollback<bool> editGuard(m_editInProgress, true);

    pdf::AnnotationItem after = before;
    after.contents = newContents;
    after.name = QStringLiteral("pdfr-") + QUuid::createUuid().toString(QUuid::WithoutBraces);

    const auto remResp = m_renderWorker.removeAnnotationSync(m_currentDocumentId, pageIndex, before.name);
    if (!remResp.success || remResp.removedCount == 0) {
        Q_EMIT loadError(tr("Could not update note: %1").arg(remResp.errorMessage));
        return false;
    }

    const auto addResp = m_renderWorker.addAnnotationSync(m_currentDocumentId, pageIndex, after);
    if (!addResp.success) {
        m_renderWorker.addAnnotationSync(m_currentDocumentId, pageIndex, before);
        Q_EMIT loadError(tr("Could not add updated note: %1").arg(addResp.errorMessage));
        return false;
    }

    m_editLog.recordModifyAnnotation(pageIndex, before, after);
    refreshAfterEdit();
    return true;
}

void PdfViewerWidget::contextMenuEvent(QContextMenuEvent* event) {
    if (!isDocumentOpen()) {
        QAbstractScrollArea::contextMenuEvent(event);
        return;
    }

    const double dpr = effectiveDpr();
    const int64_t docX = currentDocScrollX() + static_cast<int64_t>(std::round(event->pos().x() * dpr));
    const int64_t docY = currentDocScrollY() + static_cast<int64_t>(std::round(event->pos().y() * dpr));
    const int clickPage = layout().getPageAt(docX, docY);

    QMenu menu(this);
    if (hasSelection()) {
        QAction* copyAct = menu.addAction(tr("&Copy"), this, &PdfViewerWidget::copySelection);
        copyAct->setShortcut(QKeySequence::Copy);
        menu.addSeparator();
        menu.addAction(tr("&Highlight"), this, [this]() { highlightSelection(); });
        menu.addAction(tr("&Underline"), this, [this]() { underlineSelection(); });
        menu.addAction(tr("&Strikeout"), this, [this]() { strikeOutSelection(); });
        menu.addAction(tr("S&quiggly"), this, [this]() { squigglySelection(); });
        menu.addSeparator();
    }

    if (clickPage >= 0) {
        double ax = 0.0, ay = 0.0;
        if (layout().documentToPagePoints(clickPage, docX, docY, ax, ay)) {
            const auto& pl = layout().getPageLayout(clickPage);
            pdf::PagePoint user;
            if (!pdf::displayToUser(pl.geometry, {ax, ay}, user)) {
                event->accept();
                return;
            }
            const double userX = user.x;
            const double userY = user.y;

            auto hit = m_renderWorker.hitTestAnnotationSync(m_currentDocumentId, clickPage, userX, userY, kExplicitHitTestTimeoutMs);
            if (hit.hit && !hit.annotation.name.isEmpty()) {
                const auto hitItem = hit.annotation;
                menu.addAction(tr("&Delete Annotation"), this, [this, clickPage, hitItem]() {
                    deleteAnnotation(clickPage, hitItem);
                });
                menu.addSeparator();
            }

            menu.addAction(tr("&Add Sticky Note Here"), this, [this, clickPage, userX, userY]() {
                bool ok = false;
                const QString text = QInputDialog::getMultiLineText(
                    this, tr("Add Sticky Note"), tr("Note text:"), QString(), &ok);
                if (ok && !text.trimmed().isEmpty()) {
                    addDefaultAnnotationAt(clickPage, pdf::AnnotationSubtype::Text, userX, userY, text);
                }
            });
            menu.addAction(tr("Add &Rectangle Here"), this, [this, clickPage, userX, userY]() {
                addDefaultAnnotationAt(clickPage, pdf::AnnotationSubtype::Square, userX, userY);
            });
            menu.addAction(tr("Add &Circle Here"), this, [this, clickPage, userX, userY]() {
                addDefaultAnnotationAt(clickPage, pdf::AnnotationSubtype::Circle, userX, userY);
            });
            menu.addAction(tr("Add &Text Box Here"), this, [this, clickPage, userX, userY]() {
                bool ok = false;
                const QString text = QInputDialog::getMultiLineText(
                    this, tr("Add Text Box"), tr("Text:"), QString(), &ok);
                if (ok && !text.trimmed().isEmpty()) {
                    addDefaultAnnotationAt(clickPage, pdf::AnnotationSubtype::FreeText, userX, userY, text);
                }
            });
            menu.addAction(tr("&Draw Freehand Ink"), this, [this]() {
                setInkDrawingMode(true);
            });
            menu.addAction(tr("Add &Stamp Here..."), this, [this, clickPage, userX, userY]() {
                bool ok = false;
                const QString stamp = QInputDialog::getItem(
                    this, tr("Add Stamp"), tr("Stamp text:"),
                    {QStringLiteral("DRAFT"), QStringLiteral("APPROVED"), QStringLiteral("CONFIDENTIAL"),
                     QStringLiteral("REJECTED"), QStringLiteral("FINAL")},
                    0, true, &ok);
                if (ok && !stamp.trimmed().isEmpty()) {
                    addDefaultAnnotationAt(clickPage, pdf::AnnotationSubtype::Stamp, userX, userY, stamp);
                }
            });
            menu.addAction(tr("Attach &File Here..."), this, [this, clickPage, userX, userY]() {
                const QString filePath = QFileDialog::getOpenFileName(
                    this, tr("Select File to Attach"), QString(), tr("All Files (*.*)"));
                if (!filePath.isEmpty()) {
                    QFile file(filePath);
                    if (file.open(QIODevice::ReadOnly)) {
                        const QByteArray data = file.read(pdf::kMaxAnnotationAttachmentBytes + 1);
                        addFileAttachmentAnnotation(clickPage, userX, userY, QFileInfo(filePath).fileName(), data);
                    }
                }
            });
        }
    }

    if (!menu.isEmpty()) {
        menu.exec(event->globalPos());
    }
}

void PdfViewerWidget::mouseDoubleClickEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton && isDocumentOpen()) {
        const double dpr = effectiveDpr();
        const int64_t docX = currentDocScrollX() + static_cast<int64_t>(std::round(event->position().x() * dpr));
        const int64_t docY = currentDocScrollY() + static_cast<int64_t>(std::round(event->position().y() * dpr));
        const int clickPage = layout().getPageAt(docX, docY);
        if (clickPage >= 0) {
            double ax = 0.0, ay = 0.0;
            if (layout().documentToPagePoints(clickPage, docX, docY, ax, ay)) {
                const auto& pl = layout().getPageLayout(clickPage);
                pdf::PagePoint user;
                if (!pdf::displayToUser(pl.geometry, {ax, ay}, user)) {
                    event->accept();
                    return;
                }
                const double userX = user.x;
                const double userY = user.y;

                auto hit = m_renderWorker.hitTestAnnotationSync(m_currentDocumentId, clickPage, userX, userY, kExplicitHitTestTimeoutMs);
                if (hit.hit && hit.annotation.subtype == pdf::AnnotationSubtype::Text) {
                    bool ok = false;
                    const QString title = hit.annotation.author.isEmpty() ? tr("Sticky Note") : tr("Sticky Note - %1").arg(hit.annotation.author);
                    const QString newText = QInputDialog::getMultiLineText(
                        this, title, tr("Note Content:"), hit.annotation.contents, &ok);
                    if (ok && newText != hit.annotation.contents) {
                        modifyTextAnnotation(clickPage, hit.annotation, newText);
                    }
                    event->accept();
                    return;
                }
            }
        }
    }
    QAbstractScrollArea::mouseDoubleClickEvent(event);
}

bool PdfViewerWidget::viewportEvent(QEvent* event) {
    if (event->type() == QEvent::ToolTip && isDocumentOpen()) {
        auto* helpEvent = static_cast<QHelpEvent*>(event);
        const double dpr = effectiveDpr();
        const int64_t docX = currentDocScrollX() + static_cast<int64_t>(std::round(helpEvent->pos().x() * dpr));
        const int64_t docY = currentDocScrollY() + static_cast<int64_t>(std::round(helpEvent->pos().y() * dpr));

        int formHitPage = -1;
        const auto* hitField = hitTestFormField(docX, docY, &formHitPage);
        if (hitField) {
            const QString tip = formFieldTooltipHtml(*hitField);
            if (!tip.isEmpty()) {
                QToolTip::showText(helpEvent->globalPos(), tip, viewport());
                return true;
            }
        }

        const int page = layout().getPageAt(docX, docY);
        if (page >= 0) {
            double ax = 0.0, ay = 0.0;
            if (layout().documentToPagePoints(page, docX, docY, ax, ay)) {
                const auto& pl = layout().getPageLayout(page);
                pdf::PagePoint user;
                if (!pdf::displayToUser(pl.geometry, {ax, ay}, user)) {
                    event->ignore();
                    return true;
                }
                const double userX = user.x;
                const double userY = user.y;
                // Tooltips repeat while the pointer rests; do not stack a second wait on top of one still pending.
                if (m_hoverHitTestPending) {
                    event->ignore();
                    return true;
                }
                QScopedValueRollback<bool> hoverGuard(m_hoverHitTestPending, true);
                auto hit = m_renderWorker.hitTestAnnotationSync(m_currentDocumentId, page, userX, userY, kHoverHitTestTimeoutMs);
                if (hit.hit && !hit.annotation.contents.isEmpty()) {
                    const QString tip = annotationTooltipHtml(hit.annotation.author, hit.annotation.contents);
                    QToolTip::showText(helpEvent->globalPos(), tip, viewport());
                    return true;
                }
            }
        }
        QToolTip::hideText();
        event->ignore();
        return true;
    }
    return QAbstractScrollArea::viewportEvent(event);
}

void PdfViewerWidget::refreshAfterEdit() {
    m_cache.clear();
    m_tileController.clearInFlight();
    ++m_currentGeneration;
    m_renderWorker.setGeneration(m_currentGeneration);
    viewport()->update();
}

bool PdfViewerWidget::undoEdit() {
    if (m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    QScopedValueRollback<bool> editGuard(m_editInProgress, true);
    pdf::EditCommand cmd;
    if (!m_hasDocument || !m_editLog.undo(cmd)) {
        return false;
    }
    if (cmd.type == pdf::EditCommandType::AddAnnotation) {
        const auto response = m_renderWorker.removeAnnotationSync(m_currentDocumentId, cmd.pageIndex, cmd.after.name);
        if (!response.success || response.removedCount == 0) {
            pdf::EditCommand restored;
            m_editLog.redo(restored);
            Q_EMIT loadError(tr("Could not undo the annotation: %1").arg(response.errorMessage));
            return false;
        }
    } else if (cmd.type == pdf::EditCommandType::DeleteAnnotation) {
        const auto response = m_renderWorker.addAnnotationSync(m_currentDocumentId, cmd.pageIndex, cmd.before);
        if (!response.success) {
            pdf::EditCommand restored;
            m_editLog.redo(restored);
            Q_EMIT loadError(tr("Could not undo deletion: %1").arg(response.errorMessage));
            return false;
        }
    } else if (cmd.type == pdf::EditCommandType::ModifyAnnotation) {
        m_renderWorker.removeAnnotationSync(m_currentDocumentId, cmd.pageIndex, cmd.after.name);
        const auto response = m_renderWorker.addAnnotationSync(m_currentDocumentId, cmd.pageIndex, cmd.before);
        if (!response.success) {
            pdf::EditCommand restored;
            m_editLog.redo(restored);
            Q_EMIT loadError(tr("Could not undo modification: %1").arg(response.errorMessage));
            return false;
        }
    } else if (cmd.type == pdf::EditCommandType::SetFormFieldText) {
        const auto response = m_renderWorker.setFormFieldTextSync(m_currentDocumentId, cmd.pageIndex, cmd.fieldName, cmd.controlIndex, cmd.textBefore, cmd.vectorOutlinesBefore);
        if (!response.success) {
            pdf::EditCommand restored;
            m_editLog.redo(restored);
            Q_EMIT loadError(tr("Could not undo form text change: %1").arg(response.errorMessage));
            return false;
        }
        auto it = m_formFieldsCache.find(cmd.pageIndex);
        if (it != m_formFieldsCache.end() && it->second.loaded) {
            for (auto& f : it->second.fields) {
                if (f.fieldName == cmd.fieldName && f.controlIndex == cmd.controlIndex) {
                    f.value = cmd.textBefore;
                    if (f.type == pdf::FormFieldType::ComboBox) {
                        f.selectedIndices.clear();
                        for (size_t optIdx = 0; optIdx < f.options.size(); ++optIdx) {
                            if (f.options[optIdx] == cmd.textBefore) {
                                f.selectedIndices.push_back(static_cast<int>(optIdx));
                                break;
                            }
                        }
                    }
                    break;
                }
            }
        }
    } else if (cmd.type == pdf::EditCommandType::ToggleFormField) {
        int targetControlIndex = cmd.controlIndex;
        bool targetChecked = cmd.checkedBefore;
        if (cmd.priorCheckedControlIndex >= 0 && !cmd.checkedBefore && cmd.checkedAfter) {
            targetControlIndex = cmd.priorCheckedControlIndex;
            targetChecked = true;
        }
        const auto response = m_renderWorker.toggleFormFieldSync(m_currentDocumentId, cmd.pageIndex, cmd.fieldName, targetControlIndex, targetChecked);
        if (!response.success) {
            pdf::EditCommand restored;
            m_editLog.redo(restored);
            Q_EMIT loadError(tr("Could not undo toggle: %1").arg(response.errorMessage));
            return false;
        }
        auto it = m_formFieldsCache.find(cmd.pageIndex);
        if (it != m_formFieldsCache.end() && it->second.loaded) {
            for (auto& f : it->second.fields) {
                if (f.fieldName == cmd.fieldName) {
                    if (f.controlIndex == targetControlIndex) {
                        f.isChecked = targetChecked;
                    } else if (f.type == pdf::FormFieldType::RadioButton && targetChecked) {
                        f.isChecked = false;
                    }
                }
            }
        }
    } else if (cmd.type == pdf::EditCommandType::SetFormFieldChoice) {
        const auto response = m_renderWorker.setFormFieldChoiceSync(m_currentDocumentId, cmd.pageIndex, cmd.fieldName, cmd.controlIndex, cmd.choiceBefore);
        if (!response.success) {
            pdf::EditCommand restored;
            m_editLog.redo(restored);
            Q_EMIT loadError(tr("Could not undo choice change: %1").arg(response.errorMessage));
            return false;
        }
        auto it = m_formFieldsCache.find(cmd.pageIndex);
        if (it != m_formFieldsCache.end() && it->second.loaded) {
            for (auto& f : it->second.fields) {
                if (f.fieldName == cmd.fieldName && f.controlIndex == cmd.controlIndex) {
                    f.selectedIndices = cmd.choiceBefore;
                    if (!cmd.choiceBefore.empty() && cmd.choiceBefore[0] >= 0 &&
                        cmd.choiceBefore[0] < static_cast<int>(f.options.size())) {
                        f.value = f.options[cmd.choiceBefore[0]];
                    }
                    break;
                }
            }
        }
    } else if (cmd.type == pdf::EditCommandType::RotatePage ||
               cmd.type == pdf::EditCommandType::SetPageCrop) {
        if (!applyGeometryHistoryCommand(true, cmd)) {
            pdf::EditCommand restored;
            m_editLog.redo(restored);
            return false;
        }
        return true;
    }
    refreshAfterEdit();
    return true;
}

bool PdfViewerWidget::redoEdit() {
    if (m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    QScopedValueRollback<bool> editGuard(m_editInProgress, true);
    pdf::EditCommand cmd;
    if (!m_hasDocument || !m_editLog.redo(cmd)) {
        return false;
    }
    if (cmd.type == pdf::EditCommandType::AddAnnotation) {
        const auto response = m_renderWorker.addAnnotationSync(m_currentDocumentId, cmd.pageIndex, cmd.after);
        if (!response.success) {
            pdf::EditCommand restored;
            m_editLog.undo(restored);
            Q_EMIT loadError(tr("Could not redo the annotation: %1").arg(response.errorMessage));
            return false;
        }
    } else if (cmd.type == pdf::EditCommandType::DeleteAnnotation) {
        const auto response = m_renderWorker.removeAnnotationSync(m_currentDocumentId, cmd.pageIndex, cmd.before.name);
        if (!response.success || response.removedCount == 0) {
            pdf::EditCommand restored;
            m_editLog.undo(restored);
            Q_EMIT loadError(tr("Could not redo deletion: %1").arg(response.errorMessage));
            return false;
        }
    } else if (cmd.type == pdf::EditCommandType::ModifyAnnotation) {
        m_renderWorker.removeAnnotationSync(m_currentDocumentId, cmd.pageIndex, cmd.before.name);
        const auto response = m_renderWorker.addAnnotationSync(m_currentDocumentId, cmd.pageIndex, cmd.after);
        if (!response.success) {
            pdf::EditCommand restored;
            m_editLog.undo(restored);
            Q_EMIT loadError(tr("Could not redo modification: %1").arg(response.errorMessage));
            return false;
        }
    } else if (cmd.type == pdf::EditCommandType::SetFormFieldText) {
        const auto response = m_renderWorker.setFormFieldTextSync(m_currentDocumentId, cmd.pageIndex, cmd.fieldName, cmd.controlIndex, cmd.textAfter, cmd.vectorOutlines);
        if (!response.success) {
            pdf::EditCommand restored;
            m_editLog.undo(restored);
            Q_EMIT loadError(tr("Could not redo form text change: %1").arg(response.errorMessage));
            return false;
        }
        auto it = m_formFieldsCache.find(cmd.pageIndex);
        if (it != m_formFieldsCache.end() && it->second.loaded) {
            for (auto& f : it->second.fields) {
                if (f.fieldName == cmd.fieldName && f.controlIndex == cmd.controlIndex) {
                    f.value = cmd.textAfter;
                    if (f.type == pdf::FormFieldType::ComboBox) {
                        f.selectedIndices.clear();
                        for (size_t optIdx = 0; optIdx < f.options.size(); ++optIdx) {
                            if (f.options[optIdx] == cmd.textAfter) {
                                f.selectedIndices.push_back(static_cast<int>(optIdx));
                                break;
                            }
                        }
                    }
                    break;
                }
            }
        }
    } else if (cmd.type == pdf::EditCommandType::ToggleFormField) {
        const auto response = m_renderWorker.toggleFormFieldSync(m_currentDocumentId, cmd.pageIndex, cmd.fieldName, cmd.controlIndex, cmd.checkedAfter);
        if (!response.success) {
            pdf::EditCommand restored;
            m_editLog.undo(restored);
            Q_EMIT loadError(tr("Could not redo toggle: %1").arg(response.errorMessage));
            return false;
        }
        auto it = m_formFieldsCache.find(cmd.pageIndex);
        if (it != m_formFieldsCache.end() && it->second.loaded) {
            for (auto& f : it->second.fields) {
                if (f.fieldName == cmd.fieldName) {
                    if (f.controlIndex == cmd.controlIndex) {
                        f.isChecked = cmd.checkedAfter;
                    } else if (f.type == pdf::FormFieldType::RadioButton && cmd.checkedAfter) {
                        f.isChecked = false;
                    }
                }
            }
        }
    } else if (cmd.type == pdf::EditCommandType::SetFormFieldChoice) {
        const auto response = m_renderWorker.setFormFieldChoiceSync(m_currentDocumentId, cmd.pageIndex, cmd.fieldName, cmd.controlIndex, cmd.choiceAfter);
        if (!response.success) {
            pdf::EditCommand restored;
            m_editLog.undo(restored);
            Q_EMIT loadError(tr("Could not redo choice change: %1").arg(response.errorMessage));
            return false;
        }
        auto it = m_formFieldsCache.find(cmd.pageIndex);
        if (it != m_formFieldsCache.end() && it->second.loaded) {
            for (auto& f : it->second.fields) {
                if (f.fieldName == cmd.fieldName && f.controlIndex == cmd.controlIndex) {
                    f.selectedIndices = cmd.choiceAfter;
                    if (!cmd.choiceAfter.empty() && cmd.choiceAfter[0] >= 0 &&
                        cmd.choiceAfter[0] < static_cast<int>(f.options.size())) {
                        f.value = f.options[cmd.choiceAfter[0]];
                    }
                    break;
                }
            }
        }
    } else if (cmd.type == pdf::EditCommandType::RotatePage ||
               cmd.type == pdf::EditCommandType::SetPageCrop) {
        if (!applyGeometryHistoryCommand(false, cmd)) {
            pdf::EditCommand restored;
            m_editLog.undo(restored);
            return false;
        }
        return true;
    }
    refreshAfterEdit();
    return true;
}

void PdfViewerWidget::recoverAfterWorkerFailure() {
    if (m_recovering || m_recoveryPath.isEmpty()) {
        return;
    }
    m_recovering = true;
    const QString path = m_recoveryPath;
    m_recoveryPath.clear();

    m_preserveEditLogOnOpen = true;
    const pdf::DocumentError err = openDocument(path, m_currentPassword);   // restarts the worker; the file on disk is the saved state
    m_preserveEditLogOnOpen = false;
    if (err != pdf::DocumentError::None) {
        m_recovering = false;
        Q_EMIT loadError(tr("The viewer process stopped and the document could not be reopened. "
                            "Unsaved annotations were not restored."));
        return;
    }

    QScopedValueRollback<bool> editGuard(m_editInProgress, true);
    int applied = 0;
    bool ok = true;
    for (const auto& op : m_editLog.opsSinceSave()) {
        bool done = false;
        switch (op.kind) {
            case pdf::EditOp::Kind::AddAnnotation:
                done = m_renderWorker.addAnnotationSync(m_currentDocumentId, op.pageIndex, op.item).success;
                break;
            case pdf::EditOp::Kind::RemoveAnnotation: {
                const auto response = m_renderWorker.removeAnnotationSync(m_currentDocumentId, op.pageIndex, op.name);
                done = response.success && response.removedCount > 0;
                break;
            }
            case pdf::EditOp::Kind::SetFormFieldText:
                done = m_renderWorker.setFormFieldTextSync(m_currentDocumentId, op.pageIndex, op.fieldName, op.controlIndex, op.text, op.vectorOutlines).success;
                break;
            case pdf::EditOp::Kind::ToggleFormField:
                done = m_renderWorker.toggleFormFieldSync(m_currentDocumentId, op.pageIndex, op.fieldName, op.controlIndex, op.checked).success;
                break;
            case pdf::EditOp::Kind::SetFormFieldChoice:
                done = m_renderWorker.setFormFieldChoiceSync(m_currentDocumentId, op.pageIndex, op.fieldName, op.controlIndex, op.selectedIndices).success;
                break;
            case pdf::EditOp::Kind::SetPageRotation: {
                const auto response = m_renderWorker.setPageGeometrySync(
                    m_currentDocumentId, op.pageIndex,
                    pdf::ipc::SetPageGeometryAction::Rotate, op.rotation, {});
                done = response.success;
                if (done) {
                    applyPageGeometryUpdate(op.pageIndex, response.geometry);
                }
                break;
            }
            case pdf::EditOp::Kind::SetPageCrop: {
                const auto response = m_renderWorker.setPageGeometrySync(
                    m_currentDocumentId, op.pageIndex,
                    op.resetCrop ? pdf::ipc::SetPageGeometryAction::ResetCrop
                                 : pdf::ipc::SetPageGeometryAction::Crop,
                    0, op.cropBox);
                done = response.success;
                if (done) {
                    applyPageGeometryUpdate(op.pageIndex, response.geometry);
                }
                break;
            }
        }
        if (!done) {
            ok = false;
            break;
        }
        ++applied;
    }
    refreshAfterEdit();
    m_recovering = false;
    if (ok) {
        if (m_signatureVerificationEnabled) {
            startSignatureVerification();
        } else {
            requestSignatureMetadata(/*startVerification=*/false);
        }
        Q_EMIT editsRecovered(applied);
    } else {
        resetSignatureMetadata();
        resetSignatureVerification(/*emitIfPreviouslyReported=*/false);
        m_retainedDocFd.close();
        m_hasDocument = false;
        Q_EMIT loadError(tr("The viewer process stopped; only some unsaved annotations could be restored."));
    }
}

namespace {
uint32_t computeStrictestDocMdpPermission(const std::vector<pdf::SignatureMetadata>& signatures) noexcept {
    uint32_t strictest = 0;
    for (const auto& sig : signatures) {
        if (sig.docMdpPermission >= 1 && sig.docMdpPermission <= 3) {
            if (strictest == 0 || sig.docMdpPermission < strictest) {
                strictest = sig.docMdpPermission;
            }
        }
    }
    return strictest;
}
}  // namespace

void PdfViewerWidget::setSignatureVerificationEnabled(bool enabled) {
    if (m_signatureVerificationEnabled == enabled) {
        return;
    }
    m_signatureVerificationEnabled = enabled;
    if (!enabled) {
        resetSignatureVerification(/*emitIfPreviouslyReported=*/true);
    } else if (m_hasDocument && !m_recovering) {
        startSignatureVerification();
    }
}

void PdfViewerWidget::resetSignatureMetadata() {
    m_knownSignatureCount = 0;
    m_knownDocMdpPermission = 0;
    m_signatureMetadataLoaded = false;
}

void PdfViewerWidget::resetSignatureVerification(bool emitIfPreviouslyReported) {
    m_signatureService.cancel();
    m_activeSignatureGeneration = 0;
    const bool hadCompleted = m_hadCompletedSignatureReport;
    m_hadCompletedSignatureReport = false;
    m_signatureReport = SignatureReport{};
    if (emitIfPreviouslyReported && hadCompleted) {
        Q_EMIT signatureReportChanged();
    }
}

void PdfViewerWidget::requestSignatureMetadata(bool startVerification) {
    if (!m_hasDocument || m_recovering) {
        return;
    }
    if (startVerification) {
        m_signatureService.cancel();
        m_activeSignatureGeneration = 0;
        m_signatureReport = SignatureReport{};
        m_signatureReport.status = SignatureReportStatus::InProgress;
        m_signatureReport.documentId = m_currentDocumentId;
        m_signatureReport.openIdentity = m_retainedDocFd.identity();
    }
    m_signatureMetadataPending = true;
    m_renderWorker.requestSignatureInfo(m_currentDocumentId);
}

void PdfViewerWidget::startSignatureVerification() {
    if (!m_hasDocument || !m_signatureVerificationEnabled || m_recovering) {
        return;
    }
    requestSignatureMetadata(/*startVerification=*/true);
}

void PdfViewerWidget::ensureSignatureMetadataLoaded() {
    if (!m_hasDocument || m_signatureMetadataLoaded || m_recovering ||
        m_saveInProgress || m_editInProgress) {
        return;
    }
    const auto response = m_renderWorker.signatureInfoSync(m_currentDocumentId);
    if (!m_hasDocument || response.documentId != m_currentDocumentId) {
        return;
    }
    const int nextCount = response.success ? std::max(0, response.totalCount) : 0;
    const uint32_t nextDocMdp = response.success
                                    ? computeStrictestDocMdpPermission(response.signatures)
                                    : 0;
    m_knownSignatureCount = nextCount;
    m_knownDocMdpPermission = nextDocMdp;
    m_signatureMetadataLoaded = true;
    Q_EMIT signatureMetadataReady(m_knownSignatureCount, m_knownDocMdpPermission);
}

void PdfViewerWidget::onSignatureInfoReady(const pdf::ipc::SignatureInfoResponse& response) {
    if (!m_hasDocument || !m_signatureMetadataPending ||
        response.documentId != m_currentDocumentId) {
        return;
    }
    m_signatureMetadataPending = false;

    const int nextCount = response.success ? std::max(0, response.totalCount) : 0;
    const uint32_t nextDocMdp = response.success
                                    ? computeStrictestDocMdpPermission(response.signatures)
                                    : 0;
    const bool metadataChanged = !m_signatureMetadataLoaded ||
                                 m_knownSignatureCount != nextCount ||
                                 m_knownDocMdpPermission != nextDocMdp;
    m_knownSignatureCount = nextCount;
    m_knownDocMdpPermission = nextDocMdp;
    m_signatureMetadataLoaded = true;
    if (metadataChanged) {
        Q_EMIT signatureMetadataReady(m_knownSignatureCount, m_knownDocMdpPermission);
    }

    if (!m_signatureVerificationEnabled) {
        return;
    }

    if (!response.success) {
        m_signatureReport = SignatureReport{};
        m_signatureReport.status = SignatureReportStatus::MetadataFailed;
        m_signatureReport.documentId = m_currentDocumentId;
        m_signatureReport.openIdentity = m_retainedDocFd.identity();
        m_signatureReport.documentBadge = pdf::sig::TopLevelBadge::CannotVerify;
        m_signatureReport.documentBadgeLabel = "Signature cannot be verified";
        m_signatureReport.summaryDetail = "Failed to query signature metadata from PDF worker";
        m_hadCompletedSignatureReport = true;
        Q_EMIT signatureReportChanged();
        return;
    }

    if (response.totalCount <= 0) {
        const bool hadCompleted = m_hadCompletedSignatureReport;
        m_hadCompletedSignatureReport = false;
        m_signatureReport = SignatureReport{};
        m_signatureReport.status = SignatureReportStatus::NoSignatures;
        m_signatureReport.documentId = m_currentDocumentId;
        m_signatureReport.totalSignatureCount = 0;
        m_signatureReport.openIdentity = m_retainedDocFd.identity();
        if (hadCompleted) {
            Q_EMIT signatureReportChanged();
        }
        return;
    }

    const int jobFd = m_retainedDocFd.dupCloexec();
    m_signatureReport.totalSignatureCount = response.totalCount;
    m_activeSignatureGeneration = m_signatureService.verifyDocument(
        m_currentDocumentId, jobFd, m_retainedDocFd.identity(),
        response.totalCount, response.signatures);
    m_signatureReport.generation = m_activeSignatureGeneration;
    Q_EMIT signatureVerificationProgress(0, static_cast<int>(response.signatures.size()));
}

void PdfViewerWidget::onSignatureVerificationFinished(const ui::SignatureReport& report) {
    if (!m_hasDocument || !m_signatureVerificationEnabled ||
        report.documentId != m_currentDocumentId ||
        report.generation != m_activeSignatureGeneration) {
        return;
    }
    m_signatureReport = report;
    m_hadCompletedSignatureReport = true;
    Q_EMIT signatureReportChanged();
}

bool PdfViewerWidget::saveDocument(const QString& targetPath) {
    if (!m_hasDocument || m_currentDocumentId == 0 || m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    if (m_activeFormEditor) {
        if (!commitActiveFormFieldEditor()) {
            return false;
        }
    }
    QScopedValueRollback<bool> saveGuard(m_saveInProgress, true);
    QString destPath = targetPath.isEmpty() ? m_currentFilePath : targetPath;
    if (destPath.isEmpty()) {
        return false;
    }

    QFileInfo destInfo(destPath);
    QTemporaryFile tempFile(destInfo.absoluteDir().filePath(QStringLiteral("save_XXXXXX.tmp")));
    if (!tempFile.open()) {
        return false;
    }
    QString tempPath = tempFile.fileName();

    // Preserve the source PDF's existing objects and signatures for every save based on a file,
    // including Save As. A full rewrite is only appropriate for documents without a source path.
    const bool incremental = !m_currentFilePath.isEmpty();
    QByteArray origBytes;
    if (incremental) {
        const QFileInfo currentSourceInfo(m_currentFilePath);
        if (!currentSourceInfo.exists() || currentSourceInfo.size() != m_sourceFileSize ||
            currentSourceInfo.lastModified() != m_sourceFileModified) {
            tempFile.remove();
            return false;
        }
        QFile origFile(m_currentFilePath);
        if (!origFile.open(QIODevice::ReadOnly) || origFile.size() <= 0 || origFile.size() > MAX_VALIDATED_PDF_BYTES) {
            tempFile.remove();
            return false;
        }
        origBytes = origFile.readAll();
        origFile.close();
        if (origBytes.isEmpty()) {
            tempFile.remove();
            return false;
        }
    }
    int tempFd = -1;
#ifdef Q_OS_LINUX
    tempFd = ::dup(tempFile.handle());
    if (tempFd < 0) {
        tempFile.remove();
        return false;
    }
#else
    tempFile.close();
#endif
    auto saveResp = m_renderWorker.saveDocumentSync(m_currentDocumentId, tempFd, incremental, tempPath);
    if (!saveResp.success || saveResp.bytesWritten == 0) {
        tempFile.remove();
        return false;
    }

#ifdef PDF_WORKER_TEST_HOOKS
    if (m_beforeValidationHook) {
        m_beforeValidationHook(tempPath);
    }
#endif

    QFile checkFile(tempPath);
    if (!checkFile.open(QIODevice::ReadOnly)) {
        tempFile.remove();
        return false;
    }
    const qint64 outputSize = checkFile.size();
    if (outputSize <= 0 || outputSize > MAX_VALIDATED_PDF_BYTES ||
        static_cast<uint64_t>(outputSize) != saveResp.bytesWritten) {
        checkFile.close();
        tempFile.remove();
        return false;
    }
    QByteArray checkBytes = checkFile.readAll();
    const bool completeRead = checkBytes.size() == outputSize && checkFile.error() == QFileDevice::NoError;
    checkFile.close();
    if (!completeRead) {
        tempFile.remove();
        return false;
    }

    if (!checkBytes.startsWith("%PDF-")) {
        tempFile.remove();
        return false;
    }

    if (incremental) {
        if (!checkBytes.startsWith(origBytes)) {
            tempFile.remove();
            return false;
        }
    }

    // Reject malformed envelopes cheaply before spending time starting the independent parser worker.
    if (checkBytes.size() < 16) {
        tempFile.remove();
        return false;
    }
    qsizetype eofIdx = checkBytes.lastIndexOf("%%EOF");
    if (eofIdx == -1 || checkBytes.size() - eofIdx > 1024) {
        tempFile.remove();
        return false;
    }

    // Reopen the exact byte snapshot in a new confined worker before committing. This proves the
    // output parses independently and that persisted annotations survived serialization.
    std::vector<size_t> expectedAnnotationCounts;
    expectedAnnotationCounts.reserve(static_cast<size_t>(m_pageCount));
    for (int page = 0; page < m_pageCount; ++page) {
        const auto response = m_renderWorker.listAnnotationsSync(m_currentDocumentId, page, 15000);
        if (!response.success || response.truncated) {
            tempFile.remove();
            return false;
        }
        expectedAnnotationCounts.push_back(response.annotations.size());
    }

    QTemporaryFile snapshot;
    if (!snapshot.open() || snapshot.write(checkBytes) != checkBytes.size() || !snapshot.flush()) {
        tempFile.remove();
        return false;
    }
    const QString snapshotPath = snapshot.fileName();
    snapshot.close();
    pdf::ipc::WorkerClient verifier;
    const auto reopened = verifier.openDocumentSync(1, snapshotPath.toStdString(), m_currentPassword.toStdString());
    bool verified = reopened.error == pdf::DocumentError::None && reopened.pageCount == m_pageCount;
    if (verified) {
        for (int page = 0; page < m_pageCount; ++page) {
            const auto response = verifier.listAnnotationsSync(1, page, 15000);
            if (!response.success || response.truncated ||
                response.annotations.size() != expectedAnnotationCounts[static_cast<size_t>(page)]) {
                verified = false;
                break;
            }
        }
    }
    verifier.stop();
    if (!verified) {
        tempFile.remove();
        return false;
    }

    // Refuse a commit if another process replaced or changed the source while validation ran.
    if (incremental) {
        const QFileInfo currentSourceInfo(m_currentFilePath);
        if (!currentSourceInfo.exists() || currentSourceInfo.size() != m_sourceFileSize ||
            currentSourceInfo.lastModified() != m_sourceFileModified) {
            tempFile.remove();
            return false;
        }
    }

#ifdef PDF_WORKER_TEST_HOOKS
    if (m_beforeCommitHook) {
        m_beforeCommitHook(tempPath);
    }
#endif

    // Recheck both metadata and bytes as late as possible. This narrows the conflict window and
    // catches source changes made while output validation (or a test hook) was running.
    if (incremental) {
        const QFileInfo currentSourceInfo(m_currentFilePath);
        QFile currentSource(m_currentFilePath);
        if (!currentSourceInfo.exists() || currentSourceInfo.size() != m_sourceFileSize ||
            currentSourceInfo.lastModified() != m_sourceFileModified ||
            !currentSource.open(QIODevice::ReadOnly) || currentSource.readAll() != origBytes) {
            tempFile.remove();
            return false;
        }
    }

    // Commit exactly the bytes that were validated above - never re-read the worker-written temp file, whose
    // descriptor a compromised worker may still hold. QSaveFile writes a sibling temp file and renames it over
    // the target (atomic), follows a symlink to its target, and keeps the existing file's permissions.
    // No ".bak" is created or deleted.
    QSaveFile out(destPath);
    out.setDirectWriteFallback(false);
    if (!out.open(QIODevice::WriteOnly) || out.write(checkBytes) != checkBytes.size() || !out.commit()) {
        out.cancelWriting();
        tempFile.remove();
        return false;
    }
    tempFile.remove();

    m_currentFilePath = destPath;
    const QFileInfo savedInfo(destPath);
    m_sourceFileSize = savedInfo.exists() ? savedInfo.size() : -1;
    m_sourceFileModified = savedInfo.exists() ? savedInfo.lastModified() : QDateTime();
    m_editLog.markSaved();

    // The worker must use the committed revision as its base for the next incremental save.
    // Keep the edit history (now clean) so undo remains available after saving, and bind a fresh
    // retained descriptor + FileIdentity so signature verification re-runs on the saved file.
    const int64_t rebasedDocumentId = m_currentDocumentId + 1;
    RetainedDocumentFd rebasedFd;
    pdf::DocumentError rebasedOpenErr = pdf::DocumentError::None;
    std::string rebasedAbsPath;
    pdf::OpenResult rebased;
    rebased.error = pdf::DocumentError::InvalidFormat;
    if (RetainedDocumentFd::openRegularFile(destPath, rebasedFd, rebasedOpenErr, &rebasedAbsPath)) {
#ifdef Q_OS_LINUX
        const int workerFd = rebasedFd.dupCloexec();
        if (workerFd >= 0) {
            rebased = m_renderWorker.openDocumentFromFdSync(
                rebasedDocumentId, workerFd, rebasedAbsPath, m_currentPassword.toStdString());
        }
#else
        rebased = m_renderWorker.openDocumentSync(
            rebasedDocumentId, destPath.toStdString(), m_currentPassword.toStdString());
#endif
    } else {
        rebased.error = rebasedOpenErr;
    }
    if (rebased.error != pdf::DocumentError::None) {
        resetSignatureMetadata();
        resetSignatureVerification(/*emitIfPreviouslyReported=*/false);
        m_retainedDocFd.close();
        m_hasDocument = false;
        m_workerErrorMessage = openErrorMessage(rebased.error, destPath);
        Q_EMIT loadError(tr("The PDF was saved, but the viewer could not reload the saved revision. Reopen the file to continue."));
        return true;
    }
    const int savedPage = currentPage();
    const double savedZoom = currentZoom();
    const int64_t savedScrollX = currentDocScrollX();
    const int64_t savedScrollY = currentDocScrollY();
    m_preserveEditLogOnOpen = true;
    applyOpenedDocument(rebasedDocumentId, destPath, m_currentPassword, rebased, std::move(rebasedFd));
    m_preserveEditLogOnOpen = false;
    restoreReadingPosition(savedPage, savedZoom, savedScrollX, savedScrollY);
    return true;
}

const std::vector<pdf::FormFieldItem>* PdfViewerWidget::cachedFormFields(int pageIndex) const {
    auto it = m_formFieldsCache.find(pageIndex);
    if (it != m_formFieldsCache.end() && it->second.loaded) {
        return &it->second.fields;
    }
    return nullptr;
}

bool PdfViewerWidget::isFormFieldsTruncated(int pageIndex) const {
    auto it = m_formFieldsCache.find(pageIndex);
    if (it != m_formFieldsCache.end() && it->second.loaded) {
        return it->second.truncated;
    }
    return false;
}

void PdfViewerWidget::requestFormFieldsForPage(int pageIndex) {
    if (!m_hasDocument || pageIndex < 0 || pageIndex >= m_pageCount) {
        return;
    }
    auto it = m_formFieldsCache.find(pageIndex);
    if (it != m_formFieldsCache.end() && (it->second.loaded || it->second.requested)) {
        return;
    }
    m_formFieldsCache[pageIndex].requested = true;
    m_renderWorker.requestListFormFields(m_currentDocumentId, pageIndex);
}

void PdfViewerWidget::clearFormFieldsCache() {
    cancelActiveFormFieldEditor();
    m_formFieldsCache.clear();
}

namespace {

static bool isDrawableByBuiltInFont(const QString& text) {
    for (const QChar ch : text) {
        const char16_t u = ch.unicode();
        if (u > 0xFF || (u < 0x20 && u != u'\t' && u != u'\n' && u != u'\r') ||
            (u >= 0x7F && u < 0xA0)) {
            return false;
        }
    }
    return true;
}

enum class FormFieldOutlineResult {
    NotNeeded,  // Plain Latin text, standard PDF font can be used
    Success,    // Synthesized valid vector outlines
    Failed      // Generation failed (unsupported glyphs, too large, invalid outlines, or widget too small)
};

static FormFieldOutlineResult generateFormFieldOutlines(const pdf::FormFieldItem& f, const QString& text,
                                                        std::vector<pdf::AnnotationPathElement>& out) {
    out.clear();
    if (text.isEmpty() || isDrawableByBuiltInFont(text)) {
        return FormFieldOutlineResult::NotNeeded;
    }
    const double fLeft = std::min(f.left, f.right);
    const double fRight = std::max(f.left, f.right);
    const double fBottom = std::min(f.bottom, f.top);
    const double fTop = std::max(f.bottom, f.top);
    const double fieldW = fRight - fLeft;
    const double fieldH = fTop - fBottom;
    if (fieldW <= 4.0 || fieldH <= 4.0) {
        return FormFieldOutlineResult::Failed;
    }

    constexpr double kPadding = 2.0;
    const double availW = std::max(1.0, fieldW - 2.0 * kPadding);
    const double availH = std::max(1.0, fieldH - 2.0 * kPadding);

    const bool isMulti = f.isMultiline();
    const double wrapWidthPt = isMulti ? availW : 0.0;
    const double fontSizePt = isMulti ? 12.0 : std::clamp(availH * 0.72, 8.0, 14.0);

    ui::FreeTextLayoutResult laid = ui::layoutFreeText(text, fontSizePt, wrapWidthPt, true);
    if (laid.tooLarge || laid.outline.empty() || !laid.undrawable.isEmpty() || !pdf::isValidTextOutline(laid.outline)) {
        return FormFieldOutlineResult::Failed;
    }

    double originX = fLeft + kPadding;
    if (!isMulti && text.isRightToLeft()) {
        if (laid.size.width() < availW) {
            originX = fRight - kPadding - laid.size.width();
        }
    }

    double originY = fTop - kPadding;
    if (!isMulti) {
        const double textH = laid.size.height();
        if (textH < fieldH) {
            originY = fTop - (fieldH - textH) / 2.0;
        }
    }

    ui::translateOutline(laid.outline, originX, originY);
    out = std::move(laid.outline);
    return FormFieldOutlineResult::Success;
}

} // namespace

bool PdfViewerWidget::setFormFieldText(int pageIndex, const QString& fieldName, int controlIndex, const QString& text) {
    if (!m_hasDocument || m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    if (pageIndex < 0 || pageIndex >= m_pageCount || fieldName.isEmpty() || controlIndex < 0) {
        return false;
    }
    if (text.size() > static_cast<qsizetype>(pdf::kMaxFormFieldTextCodeUnits)) {
        return false;
    }
    QScopedValueRollback<bool> editGuard(m_editInProgress, true);

    QString oldValue;
    const pdf::FormFieldItem* targetField = nullptr;
    auto cacheIt = m_formFieldsCache.find(pageIndex);
    if (cacheIt != m_formFieldsCache.end() && cacheIt->second.loaded) {
        for (const auto& f : cacheIt->second.fields) {
            if (f.fieldName == fieldName && f.controlIndex == controlIndex) {
                if (f.isReadOnly()) return false;
                if (f.isPassword()) return false;
                oldValue = f.value;
                targetField = &f;
                break;
            }
        }
    }

    std::vector<pdf::AnnotationPathElement> newOutlines;
    std::vector<pdf::AnnotationPathElement> oldOutlines;
    if (targetField) {
        const auto res = generateFormFieldOutlines(*targetField, text, newOutlines);
        if (res == FormFieldOutlineResult::Failed) {
            Q_EMIT loadError(tr("Could not generate vector appearance for text in form field '%1'.").arg(fieldName));
            return false;
        }
        const auto oldRes = generateFormFieldOutlines(*targetField, oldValue, oldOutlines);
        if (oldRes == FormFieldOutlineResult::Failed) {
            Q_EMIT loadError(tr("Could not generate vector appearance for existing text in form field '%1'.").arg(fieldName));
            return false;
        }
    } else if (!isDrawableByBuiltInFont(text) || !isDrawableByBuiltInFont(oldValue)) {
        Q_EMIT loadError(tr("Field '%1' geometry unavailable for vector text appearance.").arg(fieldName));
        return false;
    }

    const auto response = m_renderWorker.setFormFieldTextSync(m_currentDocumentId, pageIndex, fieldName, controlIndex, text, newOutlines);
    if (!response.success) {
        Q_EMIT loadError(tr("Could not set form field text: %1").arg(response.errorMessage));
        return false;
    }

    m_editLog.recordSetFormFieldText(pageIndex, fieldName, controlIndex, oldValue, text, newOutlines, oldOutlines);

    if (cacheIt != m_formFieldsCache.end() && cacheIt->second.loaded) {
        for (auto& f : cacheIt->second.fields) {
            if (f.fieldName == fieldName && f.controlIndex == controlIndex) {
                f.value = text;
                if (f.type == pdf::FormFieldType::ComboBox) {
                    f.selectedIndices.clear();
                    for (size_t optIdx = 0; optIdx < f.options.size(); ++optIdx) {
                        if (f.options[optIdx] == text) {
                            f.selectedIndices.push_back(static_cast<int>(optIdx));
                            break;
                        }
                    }
                }
                break;
            }
        }
    }

    refreshAfterEdit();
    Q_EMIT formFieldEdited(pageIndex, fieldName, controlIndex);
    return true;
}

bool PdfViewerWidget::toggleFormField(int pageIndex, const QString& fieldName, int controlIndex, bool checked) {
    if (!m_hasDocument || m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    if (pageIndex < 0 || pageIndex >= m_pageCount || fieldName.isEmpty() || controlIndex < 0) {
        return false;
    }
    QScopedValueRollback<bool> editGuard(m_editInProgress, true);

    bool oldChecked = false;
    bool isRadio = false;
    int priorCheckedControlIndex = -1;
    auto cacheIt = m_formFieldsCache.find(pageIndex);
    if (cacheIt != m_formFieldsCache.end() && cacheIt->second.loaded) {
        for (const auto& f : cacheIt->second.fields) {
            if (f.fieldName == fieldName) {
                if (f.controlIndex == controlIndex) {
                    if (f.isReadOnly()) return false;
                    oldChecked = f.isChecked;
                    isRadio = (f.type == pdf::FormFieldType::RadioButton);
                } else if (f.type == pdf::FormFieldType::RadioButton && f.isChecked) {
                    priorCheckedControlIndex = f.controlIndex;
                }
            }
        }
    }

    const auto response = m_renderWorker.toggleFormFieldSync(m_currentDocumentId, pageIndex, fieldName, controlIndex, checked);
    if (!response.success) {
        Q_EMIT loadError(tr("Could not toggle form field: %1").arg(response.errorMessage));
        return false;
    }

    m_editLog.recordToggleFormField(pageIndex, fieldName, controlIndex, oldChecked, checked, priorCheckedControlIndex);

    if (cacheIt != m_formFieldsCache.end() && cacheIt->second.loaded) {
        for (auto& f : cacheIt->second.fields) {
            if (f.fieldName == fieldName) {
                if (f.controlIndex == controlIndex) {
                    f.isChecked = checked;
                } else if (isRadio && checked && f.type == pdf::FormFieldType::RadioButton) {
                    f.isChecked = false;
                }
            }
        }
    }

    refreshAfterEdit();
    Q_EMIT formFieldEdited(pageIndex, fieldName, controlIndex);
    return true;
}

bool PdfViewerWidget::setFormFieldChoice(int pageIndex, const QString& fieldName, int controlIndex, const std::vector<int>& selectedIndices) {
    if (!m_hasDocument || m_saveInProgress || m_editInProgress || m_loading || m_recovering) {
        return false;
    }
    if (pageIndex < 0 || pageIndex >= m_pageCount || fieldName.isEmpty() || controlIndex < 0) {
        return false;
    }
    QScopedValueRollback<bool> editGuard(m_editInProgress, true);

    std::vector<int> oldIndices;
    auto cacheIt = m_formFieldsCache.find(pageIndex);
    if (cacheIt != m_formFieldsCache.end() && cacheIt->second.loaded) {
        for (const auto& f : cacheIt->second.fields) {
            if (f.fieldName == fieldName && f.controlIndex == controlIndex) {
                if (f.isReadOnly()) return false;
                oldIndices = f.selectedIndices;
                break;
            }
        }
    }

    const auto response = m_renderWorker.setFormFieldChoiceSync(m_currentDocumentId, pageIndex, fieldName, controlIndex, selectedIndices);
    if (!response.success) {
        Q_EMIT loadError(tr("Could not set form field choice: %1").arg(response.errorMessage));
        return false;
    }

    m_editLog.recordSetFormFieldChoice(pageIndex, fieldName, controlIndex, oldIndices, selectedIndices);

    if (cacheIt != m_formFieldsCache.end() && cacheIt->second.loaded) {
        for (auto& f : cacheIt->second.fields) {
            if (f.fieldName == fieldName && f.controlIndex == controlIndex) {
                f.selectedIndices = selectedIndices;
                if (!selectedIndices.empty() && selectedIndices[0] >= 0 &&
                    selectedIndices[0] < static_cast<int>(f.options.size())) {
                    f.value = f.options[selectedIndices[0]];
                }
                break;
            }
        }
    }

    refreshAfterEdit();
    Q_EMIT formFieldEdited(pageIndex, fieldName, controlIndex);
    return true;
}

const pdf::FormFieldItem* PdfViewerWidget::hitTestFormField(int64_t docX, int64_t docY, int* outPageIndex) const {
    if (!isDocumentOpen()) {
        return nullptr;
    }
    int page = layout().getPageAt(docX, docY);
    if (page < 0) {
        return nullptr;
    }
    double px = 0.0, py = 0.0;
    if (!layout().documentToPagePoints(page, docX, docY, px, py)) {
        return nullptr;
    }
    const auto& pl = layout().getPageLayout(page);
    pdf::PagePoint user;
    if (!pdf::displayToUser(pl.geometry, {px, py}, user)) {
        return nullptr;
    }

    const auto* fields = cachedFormFields(page);
    if (!fields) {
        return nullptr;
    }
    for (auto it = fields->rbegin(); it != fields->rend(); ++it) {
        if (it->contains(user.x, user.y)) {
            if (outPageIndex) {
                *outPageIndex = page;
            }
            return &(*it);
        }
    }
    return nullptr;
}

QRectF PdfViewerWidget::formFieldWidgetRect(int pageIndex, const pdf::FormFieldItem& field) const {
    if (pageIndex < 0 || pageIndex >= m_pageCount || !field.isValid()) {
        return QRectF();
    }
    const auto& pl = layout().getPageLayout(pageIndex);
    const double minX = std::min(field.left, field.right);
    const double maxX = std::max(field.left, field.right);
    const double minY = std::min(field.bottom, field.top);
    const double maxY = std::max(field.bottom, field.top);

    pdf::PageRect display;
    if (!pdf::userToDisplay(pl.geometry, pdf::PageRect{minX, minY, maxX, maxY}, display)) {
        return QRectF();
    }

    int64_t d0x = 0, d0y = 0, d1x = 0, d1y = 0;
    if (!layout().pagePointsToDocument(pageIndex, display.left, display.top, d0x, d0y) ||
        !layout().pagePointsToDocument(pageIndex, display.right, display.bottom, d1x, d1y)) {
        return QRectF();
    }

    const double dpr = effectiveDpr();
    const double docMinX = static_cast<double>(std::min(d0x, d1x));
    const double docMaxX = static_cast<double>(std::max(d0x, d1x));
    const double docMinY = static_cast<double>(std::min(d0y, d1y));
    const double docMaxY = static_cast<double>(std::max(d0y, d1y));

    const double vx = (docMinX - static_cast<double>(currentDocScrollX())) / dpr;
    const double vy = (docMinY - static_cast<double>(currentDocScrollY())) / dpr;
    const double vw = (docMaxX - docMinX) / dpr;
    const double vh = (docMaxY - docMinY) / dpr;

    return QRectF(vx, vy, vw, vh);
}

void PdfViewerWidget::activateFormFieldEditor(int pageIndex, const pdf::FormFieldItem& field) {
    if (pageIndex < 0 || pageIndex >= m_pageCount || field.isReadOnly()) {
        return;
    }
    if (m_activeFormEditor) {
        if (!commitActiveFormFieldEditor()) {
            return;
        }
    }

    const QRectF wRect = formFieldWidgetRect(pageIndex, field);
    if (wRect.isEmpty() || wRect.width() < 4.0 || wRect.height() < 4.0) {
        return;
    }

    m_activeEditorPage = pageIndex;
    m_activeEditorFieldName = field.fieldName;
    m_activeEditorControlIndex = field.controlIndex;
    m_activeEditorType = field.type;
    m_activeEditorInitialText = field.value;
    m_activeEditorInitialChoices = field.selectedIndices;

    if (field.type == pdf::FormFieldType::TextField) {
        if (field.isMultiline()) {
            auto* edit = new QPlainTextEdit(viewport());
            edit->setPlainText(field.value);
            edit->selectAll();
            edit->setGeometry(wRect.toRect());
            edit->installEventFilter(this);
            edit->show();
            edit->setFocus();
            m_activeFormEditor = edit;
        } else {
            auto* lineEdit = new QLineEdit(viewport());
            lineEdit->setText(field.value);
            if (field.isPassword()) {
                lineEdit->setEchoMode(QLineEdit::Password);
            }
            lineEdit->selectAll();
            lineEdit->setGeometry(wRect.toRect());
            lineEdit->installEventFilter(this);
            connect(lineEdit, &QLineEdit::returnPressed, this, &PdfViewerWidget::commitActiveFormFieldEditor);
            lineEdit->show();
            lineEdit->setFocus();
            m_activeFormEditor = lineEdit;
        }
    } else if (field.type == pdf::FormFieldType::ComboBox) {
        auto* combo = new QComboBox(viewport());
        for (const auto& opt : field.options) {
            combo->addItem(opt);
        }
        if (!field.selectedIndices.empty() && field.selectedIndices[0] >= 0 &&
            field.selectedIndices[0] < combo->count()) {
            combo->setCurrentIndex(field.selectedIndices[0]);
        }
        const bool isEditable = (field.flags & pdf::FormFieldFlag::Edit) != 0;
        if (isEditable) {
            combo->setEditable(true);
            if (combo->lineEdit()) {
                combo->lineEdit()->setText(field.value);
                combo->lineEdit()->selectAll();
                combo->lineEdit()->installEventFilter(this);
                connect(combo->lineEdit(), &QLineEdit::returnPressed, this, &PdfViewerWidget::commitActiveFormFieldEditor);
            }
        }
        combo->setGeometry(wRect.toRect());
        combo->installEventFilter(this);
        connect(combo, &QComboBox::activated, this, [this](int) {
            commitActiveFormFieldEditor();
        });
        combo->show();
        combo->setFocus();
        if (!isEditable) {
            combo->showPopup();
        }
        m_activeFormEditor = combo;
    } else if (field.type == pdf::FormFieldType::ListBox) {
        auto* listWidget = new QListWidget(viewport());
        for (const auto& opt : field.options) {
            listWidget->addItem(opt);
        }
        const bool isMulti = (field.flags & pdf::FormFieldFlag::MultiSelect) != 0;
        listWidget->setSelectionMode(isMulti ? QAbstractItemView::ExtendedSelection
                                             : QAbstractItemView::SingleSelection);
        for (int idx : field.selectedIndices) {
            if (idx >= 0 && idx < listWidget->count()) {
                listWidget->item(idx)->setSelected(true);
            }
        }
        listWidget->setGeometry(wRect.toRect());
        listWidget->installEventFilter(this);
        if (!isMulti) {
            connect(listWidget, &QListWidget::itemActivated, this, [this](QListWidgetItem*) {
                commitActiveFormFieldEditor();
            });
        }
        listWidget->show();
        listWidget->setFocus();
        m_activeFormEditor = listWidget;
    }
}

bool PdfViewerWidget::commitActiveFormFieldEditor() {
    if (!m_activeFormEditor) {
        return true;
    }
    QWidget* editor = m_activeFormEditor.data();
    const int page = m_activeEditorPage;
    const QString fieldName = m_activeEditorFieldName;
    const int controlIdx = m_activeEditorControlIndex;
    const auto type = m_activeEditorType;
    const QString initialText = m_activeEditorInitialText;
    const auto initialChoices = m_activeEditorInitialChoices;

    bool commitOk = true;

    if (type == pdf::FormFieldType::TextField) {
        QString newText;
        if (auto* lineEdit = qobject_cast<QLineEdit*>(editor)) {
            newText = lineEdit->text();
        } else if (auto* plainText = qobject_cast<QPlainTextEdit*>(editor)) {
            newText = plainText->toPlainText();
        }
        if (newText != initialText) {
            commitOk = setFormFieldText(page, fieldName, controlIdx, newText);
        }
    } else if (type == pdf::FormFieldType::ComboBox) {
        if (auto* combo = qobject_cast<QComboBox*>(editor)) {
            if (combo->isEditable()) {
                const QString newText = (combo->lineEdit() ? combo->lineEdit()->text() : combo->currentText());
                if (newText != initialText) {
                    commitOk = setFormFieldText(page, fieldName, controlIdx, newText);
                }
            } else {
                const int idx = combo->currentIndex();
                if (idx >= 0) {
                    std::vector<int> newIndices = {idx};
                    if (newIndices != initialChoices) {
                        commitOk = setFormFieldChoice(page, fieldName, controlIdx, newIndices);
                    }
                }
            }
        }
    } else if (type == pdf::FormFieldType::ListBox) {
        if (auto* listWidget = qobject_cast<QListWidget*>(editor)) {
            std::vector<int> newIndices;
            for (int i = 0; i < listWidget->count(); ++i) {
                if (listWidget->item(i)->isSelected()) {
                    newIndices.push_back(i);
                }
            }
            if (newIndices != initialChoices) {
                commitOk = setFormFieldChoice(page, fieldName, controlIdx, newIndices);
            }
        }
    }

    if (!commitOk) {
        // Keep the editor open with the user's uncommitted text/selection available to correct
        if (editor) {
            editor->setFocus();
        }
        return false;
    }

    m_activeFormEditor.clear();
    m_activeEditorPage = -1;
    m_activeEditorFieldName.clear();
    m_activeEditorControlIndex = -1;
    m_activeEditorType = pdf::FormFieldType::Unknown;
    m_activeEditorInitialText.clear();
    m_activeEditorInitialChoices.clear();

    if (editor) {
        editor->deleteLater();
    }
    viewport()->setFocus();
    return true;
}

void PdfViewerWidget::cancelActiveFormFieldEditor() {
    if (!m_activeFormEditor) {
        return;
    }
    QWidget* editor = m_activeFormEditor.data();
    m_activeFormEditor.clear();
    m_activeEditorPage = -1;
    m_activeEditorFieldName.clear();
    m_activeEditorControlIndex = -1;
    m_activeEditorType = pdf::FormFieldType::Unknown;
    m_activeEditorInitialText.clear();
    m_activeEditorInitialChoices.clear();

    editor->deleteLater();
    viewport()->setFocus();
}

void PdfViewerWidget::updateActiveFormFieldEditorGeometry() {
    if (!m_activeFormEditor || m_activeEditorPage < 0) {
        return;
    }
    const auto* fields = cachedFormFields(m_activeEditorPage);
    if (!fields) {
        commitActiveFormFieldEditor();
        return;
    }
    const pdf::FormFieldItem* target = nullptr;
    for (const auto& f : *fields) {
        if (f.fieldName == m_activeEditorFieldName && f.controlIndex == m_activeEditorControlIndex) {
            target = &f;
            break;
        }
    }
    if (!target) {
        commitActiveFormFieldEditor();
        return;
    }
    QRectF r = formFieldWidgetRect(m_activeEditorPage, *target);
    if (r.bottom() < 0 || r.top() > viewport()->height() || r.right() < 0 || r.left() > viewport()->width()) {
        commitActiveFormFieldEditor();
        return;
    }
    m_activeFormEditor->setGeometry(r.toRect());
}

bool PdfViewerWidget::eventFilter(QObject* watched, QEvent* event) {
    if (m_activeFormEditor && (watched == m_activeFormEditor.data() ||
                               (watched->isWidgetType() && m_activeFormEditor->isAncestorOf(static_cast<QWidget*>(watched))))) {
        if (event->type() == QEvent::KeyPress) {
            auto* keyEvent = static_cast<QKeyEvent*>(event);
            if (keyEvent->key() == Qt::Key_Escape) {
                cancelActiveFormFieldEditor();
                return true;
            } else if (keyEvent->key() == Qt::Key_Tab && !(keyEvent->modifiers() & Qt::ControlModifier)) {
                navigateFormField(true);
                return true;
            } else if (keyEvent->key() == Qt::Key_Backtab || (keyEvent->key() == Qt::Key_Tab && (keyEvent->modifiers() & Qt::ShiftModifier))) {
                navigateFormField(false);
                return true;
            } else if ((keyEvent->key() == Qt::Key_Return || keyEvent->key() == Qt::Key_Enter) &&
                       qobject_cast<QListWidget*>(m_activeFormEditor.data())) {
                commitActiveFormFieldEditor();
                return true;
            }
        } else if (event->type() == QEvent::FocusOut) {
            QWidget* fw = QApplication::focusWidget();
            if (m_activeFormEditor) {
                bool isChild = (fw && (fw == m_activeFormEditor.data() || m_activeFormEditor->isAncestorOf(fw)));
                if (!isChild) {
                    if (auto* combo = qobject_cast<QComboBox*>(m_activeFormEditor.data())) {
                        if (combo->view() && combo->view()->window() &&
                            (combo->view()->window() == fw || combo->view()->window()->isAncestorOf(fw))) {
                            isChild = true;
                        }
                    }
                }
                if (!isChild) {
                    commitActiveFormFieldEditor();
                }
            }
        }
    }
    return QAbstractScrollArea::eventFilter(watched, event);
}

bool PdfViewerWidget::navigateFormField(bool forward) {
    if (!m_hasDocument || m_pageCount == 0) {
        return false;
    }
    if (m_activeFormEditor) {
        if (!commitActiveFormFieldEditor()) {
            return false;
        }
    }
    struct FieldRef {
        int page;
        const pdf::FormFieldItem* field;
    };
    std::vector<FieldRef> navigable;

    for (int p = 0; p < m_pageCount; ++p) {
        const auto* fields = cachedFormFields(p);
        if (fields) {
            for (const auto& f : *fields) {
                if (!f.isReadOnly() &&
                    (f.type == pdf::FormFieldType::TextField ||
                     f.type == pdf::FormFieldType::ComboBox ||
                     f.type == pdf::FormFieldType::ListBox)) {
                    navigable.push_back({p, &f});
                }
            }
        }
    }
    if (navigable.empty()) {
        return false;
    }

    int curIdx = -1;
    if (m_activeEditorPage >= 0) {
        for (size_t i = 0; i < navigable.size(); ++i) {
            if (navigable[i].page == m_activeEditorPage &&
                navigable[i].field->fieldName == m_activeEditorFieldName &&
                navigable[i].field->controlIndex == m_activeEditorControlIndex) {
                curIdx = static_cast<int>(i);
                break;
            }
        }
    }

    int nextIdx = 0;
    if (curIdx >= 0) {
        if (forward) {
            nextIdx = (curIdx + 1) % static_cast<int>(navigable.size());
        } else {
            nextIdx = (curIdx - 1 + static_cast<int>(navigable.size())) % static_cast<int>(navigable.size());
        }
    } else {
        nextIdx = forward ? 0 : static_cast<int>(navigable.size()) - 1;
    }

    const auto& target = navigable[nextIdx];
    ensurePageShown(target.page);
    activateFormFieldEditor(target.page, *target.field);
    return true;
}

QString PdfViewerWidget::formFieldTooltipHtml(const pdf::FormFieldItem& field) {
    if (field.fieldName.isEmpty() && field.value.isEmpty()) {
        return QString();
    }
    constexpr qsizetype kMaxTipChars = 1000;
    auto prep = [](QString s) {
        if (s.size() > kMaxTipChars) s = s.left(kMaxTipChars) + QStringLiteral("…");
        return s.toHtmlEscaped().replace(QLatin1Char('\n'), QStringLiteral("<br>"));
    };
    QString tip;
    if (!field.fieldName.isEmpty()) {
        tip += QStringLiteral("<b>") + prep(field.fieldName) + QStringLiteral("</b>");
    }
    if (field.isReadOnly()) {
        tip += QStringLiteral(" <i>(Read-Only)</i>");
    }
    if (field.isRequired()) {
        tip += QStringLiteral(" <i>(Required)</i>");
    }
    if (!field.value.isEmpty() && !field.isPassword()) {
        if (!tip.isEmpty()) tip += QStringLiteral("<br>");
        tip += prep(field.value);
    }
    return tip;
}

} // namespace ui

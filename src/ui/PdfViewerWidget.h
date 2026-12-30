#pragma once

#include <QAbstractScrollArea>
#include <QString>
#include <memory>
#include <functional>
#include <optional>
#include <vector>
#include <map>
#include <cstdint>
#include <unordered_set>
#include <unordered_map>
#include <QPixmap>
#include <QDateTime>
#include <QContextMenuEvent>
#include <QPointer>
#include "ColorMode.h"
#include "layout/DocumentLayout.h"
#include "layout/ScrollMapper.h"
#include "ViewerLayoutController.h"
#include "ViewerTileController.h"
#include "ViewerSelectionController.h"
#include "ViewerSearchController.h"
#include "ViewerRedactionController.h"
#include "ViewerCropController.h"
#include "ViewerInkController.h"
#include "SignatureVerificationService.h"
#include "cache/TileCache.h"
#include "ipc/WorkerClient.h"
#include "engine/PageText.h"
#include "engine/SearchTypes.h"
#include "engine/EditLog.h"
#include "engine/FormFieldTypes.h"

namespace ui {

/**
 * @brief Professional, high-performance Qt6 PDF Viewer widget.
 * Implements continuous document scrolling, smooth zooming, exact 64-bit coordinate space,
 * compressed scrollbar mapping, sub-pixel rounding-safe fit-width, asynchronous background rendering,
 * background text extraction with cursor hit-testing, selection highlighting, clipboard copy,
 * background asynchronous page-by-page text search with match highlighting and cycling,
 * reversible Dark Mode night inversion shader, and comprehensive keyboard navigation.
 * All PDFium operations run in the separate pdf_worker process; the UI process never loads PDFium.
 */
class PdfViewerWidget : public QAbstractScrollArea {
    Q_OBJECT

public:
    static constexpr double DESKTOP_100_PERCENT_SCALE = 96.0 / 72.0; // 1.3333333333333333
    static constexpr double ZOOM_STEP = 1.25;                         // one zoom button click or wheel notch
    static constexpr size_t MAX_CACHED_TEXT_PAGES = ViewerSelectionController::MAX_CACHED_TEXT_PAGES; // extracted-text pages kept in memory

    explicit PdfViewerWidget(QWidget* parent = nullptr);
    ~PdfViewerWidget() override;

    /**
     * @brief Opens a document synchronously (blocks the caller until the worker has loaded it).
     * Cancels any pending openDocumentAsync(). Prefer openDocumentAsync() for interactive use.
     */
    pdf::DocumentError openDocument(const QString& filePath, const QString& password = QString());

    /**
     * @brief Opens a document without blocking the UI thread.
     * The currently open document stays visible and interactive while the file loads; on success the
     * viewer switches to the new document and emits documentLoaded(), on failure it emits loadError()
     * and keeps the current document. Calls made while an open is in progress are coalesced:
     * only the most recent pending path/password is opened after the current one finishes.
     * loadingChanged() is emitted when loading starts and when the last queued open finishes.
     */
    void openDocumentAsync(const QString& filePath, const QString& password = QString());

    /// @return true while an asynchronous open is in progress or queued.
    bool isLoading() const noexcept { return m_loading; }

    void closeDocument();

    bool isDocumentOpen() const noexcept { return m_hasDocument; }
    bool isSaveInProgress() const noexcept { return m_saveInProgress; }
    bool isEditInProgress() const noexcept { return m_editInProgress || m_recovering; }
    QString currentFilePath() const noexcept { return m_currentFilePath; }
    int pageCount() const noexcept { return m_pageCount; }

    /// Latest offline digital signature verification report for the currently open document.
    /// Verification defaults to enabled and runs asynchronously after a signed document opens.
    const SignatureReport& signatureReport() const noexcept { return m_signatureReport; }
    bool isSignatureVerificationEnabled() const noexcept { return m_signatureVerificationEnabled; }
    void setSignatureVerificationEnabled(bool enabled);

    /// Signature count and strictest declared DocMDP permission (1=no changes, 2=forms/sign, 3=annots, 0=none)
    /// from the worker metadata call, populated even when verification is disabled or the helper is unavailable.
    int signatureCount() const noexcept { return m_knownSignatureCount; }
    uint32_t docMdpPermission() const noexcept { return m_knownDocMdpPermission; }
    bool hasCertificationNoChanges() const noexcept { return m_knownDocMdpPermission == 1; }
    bool isSignatureMetadataReady() const noexcept { return m_signatureMetadataLoaded; }
    /// Ensures signature count and DocMDP level are populated for the open document (no-op if already ready).
    void ensureSignatureMetadataLoaded();
    /// Monotonic document session counter: increments on each fresh open/close and is preserved across
    /// incremental save-rebase and crash recovery of the same document.
    uint64_t documentSessionId() const noexcept { return m_documentSessionId; }
    int currentPage() const noexcept { return m_layoutController.currentPage(); }
    double currentZoom() const noexcept { return m_layoutController.currentZoom(); }
    int64_t currentDocumentId() const noexcept { return m_currentDocumentId; }
    uint64_t currentGeneration() const noexcept { return m_currentGeneration; }

    int64_t currentDocScrollX() const noexcept { return m_layoutController.currentDocScrollX(); }
    int64_t currentDocScrollY() const noexcept { return m_layoutController.currentDocScrollY(); }

    void setZoom(double zoom, const QPoint* anchorWidgetPos = nullptr);
    void zoomIn();
    void zoomOut();
    void zoomReset();
    void zoomFitWidth();
    /// Fits the whole current page (or spread, in the two-page modes) into the viewport.
    void zoomFitPage();

    /// Page arrangement: continuous, single page, two-page spreads (optionally with a stand-alone cover).
    void setViewMode(layout::ViewMode mode);
    layout::ViewMode viewMode() const noexcept { return m_layoutController.viewMode(); }

    /// Page rotation APIs: 0, 90, 180, 270 degrees clockwise
    int rotation() const noexcept { return m_layoutController.rotation(); }
    void setRotation(int degrees);
    void rotateClockwise();
    void rotateCounterClockwise();

    void goToPage(int pageIndex);
    /// Navigates to a normalized vertical position in the displayed page.
    void goToPage(int pageIndex, double targetYFraction);
    void nextPage();
    void previousPage();

    /// Color mode / dark mode / night inversion APIs
    ColorMode colorMode() const noexcept { return m_colorMode; }
    void setColorMode(ColorMode mode);
    bool isDarkMode() const noexcept { return m_colorMode == ColorMode::Inverted || m_colorMode == ColorMode::HighContrast; }
    void setDarkMode(bool enabled);
    void toggleDarkMode();

    /// Reading position restoration & scroll positioning
    void restoreReadingPosition(int pageIndex, double zoom, int64_t scrollX, int64_t scrollY);
    void restoreReadingPosition(int pageIndex, double zoom, double fractionX, double fractionY,
                                int64_t fallbackScrollX = 0, int64_t fallbackScrollY = 0);
    bool getReadingPosition(int& outPage, double& outFractionX, double& outFractionY) const;
    void setDocScrollPosition(int64_t docX, int64_t docY);

    /**
     * @brief Renders a single page synchronously via the isolated worker for printing or export.
     */
    QImage renderPageForPrint(int pageIndex, double scale = 1.0, double dpr = 2.0);

    /// Returns a standalone vector PDF containing pages [firstPage, lastPage] (0-based), or empty on failure.
    /// If flatten is true, burns annotations and form fields into static page graphics.
    QByteArray extractPagesPdf(int firstPage, int lastPage, bool flatten = false);

    /// Exports pages [firstPage, lastPage] (-1 for entire document) as a flattened PDF.
    QByteArray exportFlattenedPagesPdf(int firstPage = -1, int lastPage = -1);

    /**
     * @brief Manually triggers retry of all currently failed tiles in the viewport.
     */
    void retryFailedTiles();

    /**
     * @brief Injects an explicit Device Pixel Ratio override (for high-DPI testing and simulation).
     * Passing 0.0 or negative resets back to system devicePixelRatioF().
     */
    void setDevicePixelRatioOverride(double dpr);
    double effectiveDpr() const;

    /**
     * @brief Blocks until the background render worker has finished all pending requests and in-flight renders.
     * Useful for deterministic testing and flush operations.
     */
    void waitForRendering();

    pdf::ipc::WorkerClient& renderWorker() noexcept { return m_renderWorker; }
    pdf::TileCache& cache() noexcept { return m_cache; }
    const layout::DocumentLayout& layout() const noexcept { return m_layoutController.layout(); }
    size_t inFlightCount() const noexcept { return m_tileController.inFlightCount(); }
    size_t transformedCacheSize() const noexcept { return m_transformedPixmapCache.size(); }

    /// Tiles drawn from a previous zoom level (scaled) because the current-zoom tile was not ready yet.
    size_t fallbackTilesDrawn() const noexcept { return m_tileController.fallbackTilesDrawn(); }
    /// Number of pages whose extracted text is currently held in memory (bounded by MAX_CACHED_TEXT_PAGES
    /// plus any pages protected by the current selection).
    size_t cachedTextPageCount() const noexcept { return m_selectionController.cachedTextPageCount(); }
    /// Prefetch (off-screen) tile requests handed to the worker so far.
    size_t prefetchRequestsIssued() const noexcept { return m_tileController.prefetchRequestsIssued(); }
    /// Enables/disables the off-screen prefetch ring (enabled by default).
    void setPrefetchEnabled(bool enabled) noexcept { m_tileController.setPrefetchEnabled(enabled); }

    pdf::EditLog& editLog() noexcept { return m_editLog; }
    const pdf::EditLog& editLog() const noexcept { return m_editLog; }

    bool markupSelection(pdf::AnnotationSubtype subtype, uint32_t colorArgb = 0);
    bool highlightSelection(uint32_t colorArgb = 0x80FFFF00);
    bool underlineSelection(uint32_t colorArgb = 0xFF00AA00);
    bool strikeOutSelection(uint32_t colorArgb = 0xFFFF0000);
    bool squigglySelection(uint32_t colorArgb = 0xFFFF0000);
    bool addTextAnnotation(int pageIndex, double userX, double userY, const QString& contents, uint32_t colorArgb = 0xFFFFD700);
    bool addSquareAnnotation(int pageIndex, const QRectF& pagePointsRect, uint32_t colorArgb = 0xFFFF0000, double borderWidth = 2.0);
    bool addCircleAnnotation(int pageIndex, const QRectF& pagePointsRect, uint32_t colorArgb = 0xFF0000FF, double borderWidth = 2.0);
    bool addInkAnnotation(int pageIndex, const std::vector<std::vector<pdf::AnnotationPoint>>& strokes, uint32_t colorArgb = 0xFF000000, double borderWidth = 2.0);
    bool addFreeTextAnnotation(int pageIndex, const QRectF& pagePointsRect, const QString& contents, uint32_t colorArgb = 0xFF000000, double fontSize = 12.0);
    bool addStampAnnotation(int pageIndex, const QRectF& pagePointsRect, const QString& stampText, uint32_t colorArgb = 0xFFCC0000);
    bool addFileAttachmentAnnotation(int pageIndex, double userX, double userY, const QString& fileName, const QByteArray& data, uint32_t colorArgb = 0xFF336699);
    /// Where a new note, shape or text box goes when the user only picked a point: `size` big with its top-left
    /// corner at `anchor`, moved left and down as far as needed to lie on a page of `pageSizePoints`, and shrunk if
    /// the page is smaller. Everything is in PDF points in user space (origin bottom-left, y up); as with
    /// QRectF(userX, userY - h, w, h) the returned rectangle's top() is its LOWER edge and bottom() its upper edge.
    /// Empty when an argument is not finite or the page has no area.
    static QRectF placeOnPage(const QPointF& anchor, const QSizeF& size, const QSizeF& pageSizePoints);
    /// Adds a sticky note, rectangle, circle or text box of the default size with its top-left corner at the given
    /// point of the page (PDF user space), moved so that it lies fully on the page. `contents` is the note or text
    /// box text. Returns false for any other subtype.
    bool addDefaultAnnotationAt(int pageIndex, pdf::AnnotationSubtype subtype, double userX, double userY,
                                const QString& contents = QString());
    bool deleteAnnotation(int pageIndex, const pdf::AnnotationItem& item);
    bool deleteAnnotationByName(int pageIndex, const QString& annotationName);
    bool modifyTextAnnotation(int pageIndex, const pdf::AnnotationItem& before, const QString& newContents);
    /// Rich-text tooltip for an annotation. Qt auto-detects HTML in tooltip text, and the author and contents come
    /// from the (untrusted) PDF, so both are escaped and length-capped: markup in a note is shown literally.
    static QString annotationTooltipHtml(const QString& author, const QString& contents);
    bool saveDocument(const QString& targetPath = QString());
    bool saveDocumentAs(const QString& targetPath) { return saveDocument(targetPath); }

    /// Undo / redo the last annotation edit. The worker document is changed too (the annotation is removed /
    /// re-added), so what is saved always matches what the edit log says.
    bool undoEdit();
    bool redoEdit();

    // AcroForm cached field list (M5 Slice 1)
    const std::vector<pdf::FormFieldItem>* cachedFormFields(int pageIndex) const;
    bool isFormFieldsTruncated(int pageIndex) const;
    void requestFormFieldsForPage(int pageIndex);
    void clearFormFieldsCache();

    // AcroForm UI interaction & mutations (M5 Slice 3)
    bool setFormFieldText(int pageIndex, const QString& fieldName, int controlIndex, const QString& text);
    bool toggleFormField(int pageIndex, const QString& fieldName, int controlIndex, bool checked);
    bool setFormFieldChoice(int pageIndex, const QString& fieldName, int controlIndex, const std::vector<int>& selectedIndices);

    const pdf::FormFieldItem* hitTestFormField(int64_t docX, int64_t docY, int* outPageIndex = nullptr) const;
    QRectF formFieldWidgetRect(int pageIndex, const pdf::FormFieldItem& field) const;

    void activateFormFieldEditor(int pageIndex, const pdf::FormFieldItem& field);
    bool commitActiveFormFieldEditor();
    void cancelActiveFormFieldEditor();
    bool hasActiveFormFieldEditor() const noexcept { return m_activeFormEditor != nullptr; }

    bool navigateFormField(bool forward = true);
    static QString formFieldTooltipHtml(const pdf::FormFieldItem& field);

#ifdef PDF_WORKER_TEST_HOOKS
    /// Kills the worker process as a crash would (recovery is exercised by tests).
    void simulateWorkerCrashForTesting() { m_renderWorker.killWorkerForTesting(); }
    /// Called with the worker-written temp file's path after validation and before the destination is written.
    void setBeforeCommitHookForTesting(std::function<void(const QString&)> hook) { m_beforeCommitHook = std::move(hook); }
    void setBeforeValidationHookForTesting(std::function<void(const QString&)> hook) { m_beforeValidationHook = std::move(hook); }
    SignatureVerificationService& signatureServiceForTesting() noexcept { return m_signatureService; }
    int retainedDocumentFdForTesting() const noexcept { return m_retainedDocFd.fd(); }
    const pdf::sig::FileIdentity& retainedDocumentIdentityForTesting() const noexcept { return m_retainedDocFd.identity(); }
#endif

    // Text selection & copy APIs
    bool hasSelection() const noexcept;
    QString selectedText() const;
    void clearSelection();
    void copySelection();
    std::shared_ptr<const pdf::PageText> getPageText(int pageIndex) const;

    // Text search APIs
    void findText(const QString& query, bool matchCase = false);
    void findNext();
    void findPrevious();
    /// Makes hit `index` (into searchMatches()) the current hit and scrolls to it. Out-of-range is ignored.
    void goToSearchMatch(int index);
    void clearSearch();
    int searchMatchCount() const noexcept { return static_cast<int>(m_searchController.matches().size()); }
    int currentSearchMatchIndex() const noexcept { return m_searchController.currentIndex(); }
    const std::vector<pdf::SearchMatch>& searchMatches() const noexcept { return m_searchController.matches(); }
    const std::vector<pdf::OutlineItem>& outline() const noexcept { return m_outline; }
    bool hasWorkerError() const noexcept { return !m_workerErrorMessage.isEmpty(); }
    QString workerErrorMessage() const noexcept { return m_workerErrorMessage; }
    QString pageLabel(int pageIndex) const;
    const std::vector<QString>& pageLabels() const noexcept { return m_pageLabels; }
    void requestThumbnail(int pageIndex, int targetWidth = 140);
    uint64_t beginOrganizeThumbnailSession() noexcept;
    void endOrganizeThumbnailSession(uint64_t tag) noexcept;
    void requestUnrotatedThumbnail(int pageIndex, int targetWidth, uint64_t requestTag);
    // Redaction APIs
    bool isRedactionMode() const noexcept { return m_redactionController.isMode(); }
    void setRedactionMode(bool enabled);
    void toggleRedactionMode() { setRedactionMode(!m_redactionController.isMode()); }
    void clearStagedRedactions();
    bool hasStagedRedactions() const noexcept { return !m_redactionController.empty(); }
    int stagedRedactionCount() const noexcept { return m_redactionController.count(); }
    const std::map<int, std::vector<pdf::ipc::RedactRect>>& stagedRedactions() const noexcept { return m_redactionController.marks(); }
    void addStagedRedaction(int pageIndex, const pdf::ipc::RedactRect& rect);

    // Persistent per-page crop and rotation APIs (T53b)
    bool isCropMode() const noexcept { return m_cropController.isMode(); }
    bool hasPendingCrop() const noexcept { return m_cropController.hasPendingCrop(); }
    int pendingCropPage() const noexcept { return m_cropController.pendingPage(); }
    pdf::PageRect pendingCropDisplayRect() const noexcept { return m_cropController.pendingDisplayRect(); }
    void setCropMode(bool enabled);
    void toggleCropMode() { setCropMode(!m_cropController.isMode()); }
    bool applyPendingCrop();
    void cancelCropMode();
    bool rotatePageClockwise(int pageIndex = -1);
    bool rotatePageCounterClockwise(int pageIndex = -1);
    bool setPageRotationPersistent(int pageIndex, int rotationDegrees);
    bool cropPage(int pageIndex, const pdf::PageRect& displayRect);
    bool resetPageCrop(int pageIndex = -1);
    /// Stages canonical-page-space marks for the current selection. Returns false (staging nothing)
    /// if the text of any selected page could not be obtained: redaction is never silently partial.
    bool markSelectionForRedaction();
    // Ink drawing APIs
    bool isInkDrawingMode() const noexcept { return m_inkController.isMode(); }
    void setInkDrawingMode(bool enabled);
    void toggleInkDrawingMode() { setInkDrawingMode(!m_inkController.isMode()); }
    void setInkColor(uint32_t colorArgb) noexcept { m_inkController.setColor(colorArgb); }
    uint32_t inkColor() const noexcept { return m_inkController.color(); }
    void setInkBorderWidth(double width) noexcept { m_inkController.setBorderWidth(width); }
    double inkBorderWidth() const noexcept { return m_inkController.borderWidth(); }


Q_SIGNALS:
    /// Emitted after a worker crash was recovered by reopening the file and re-applying unsaved edits.
    void editsRecovered(int appliedOperations);
    void documentLoaded(const QString& title, int pages);
    void pageLabelsReady(const std::vector<QString>& labels);
    void thumbnailReady(int pageIndex, const QImage& image);
    void thumbnailFailed(int pageIndex);
    void organizeThumbnailReady(int pageIndex, const QImage& image);
    void organizeThumbnailFailed(int pageIndex);
    void loadError(const QString& errorMessage);
    void documentOpenFailed(const QString& filePath, pdf::DocumentError error);
    void loadingChanged(bool loading, const QString& fileName);
    void pageChanged(int currentPage, int totalPages);
    void zoomChanged(double zoomRatio);
    void selectionChanged();
    void searchResultsChanged(int currentMatch, int totalMatches);
    void searchProgressChanged(int pagesSearched, int totalPages);
    void searchFinished(bool truncated);
    void outlineReady(const std::vector<pdf::OutlineItem>& outline);
    void darkModeChanged(bool isDark);
    void colorModeChanged(ui::ColorMode mode);
    void viewModeChanged(layout::ViewMode mode);
    void rotationChanged(int degrees);
    void redactionModeChanged(bool enabled);
    void redactionMarksChanged();
    void inkDrawingModeChanged(bool enabled);
    void cropModeChanged(bool enabled);
    void cropPendingChanged(bool hasPending);
    void pageGeometryChanged(int pageIndex, const pdf::PageGeometry& geometry);
    void formFieldsLoaded(int pageIndex);
    void formFieldEdited(int pageIndex, const QString& fieldName, int controlIndex);
    void signatureReportChanged();
    void signatureVerificationProgress(int completedSignatures, int totalSignatures);
    void signatureMetadataReady(int signatureCount, uint32_t docMdpPermission);

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    bool viewportEvent(QEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private Q_SLOTS:
    void onScrollValueChanged();
    void onTileReady(int64_t documentId, uint64_t generation, const pdf::TileKey& key, const pdf::PixelBuffer& buffer);
    void onTileFailed(int64_t documentId, uint64_t generation, const pdf::TileKey& key);
    void onDocumentOpened(int64_t documentId, pdf::OpenResult result);
    void onPageTextReady(int64_t documentId, int pageIndex, std::shared_ptr<pdf::PageText> text);
    void onSearchMatchesFound(int64_t documentId, int64_t searchId, int pageIndex, const std::vector<pdf::SearchMatch>& matches);
    void onSearchProgress(int64_t documentId, int64_t searchId, int pagesSearched, int totalPages);
    void onSearchCompleted(int64_t documentId, int64_t searchId, int totalMatches, bool truncated);
    void onDocumentOutlineReady(int64_t documentId, const std::vector<pdf::OutlineItem>& outline);
    void onSignatureInfoReady(const pdf::ipc::SignatureInfoResponse& response);
    void onSignatureVerificationFinished(const ui::SignatureReport& report);

private:
    using TextPosition = ui::TextPosition;

    void updateLayoutGeometry();
    void updateScrollBars();

    void goToPageImpl(int pageIndex, std::optional<double> targetYFraction);
    /// SinglePage mode: makes `pageIndex` the focus page (relayout) so it is reachable. No-op otherwise.
    void ensurePageShown(int pageIndex);
    ViewportGeometry currentViewportGeometry() const;
    void applyLayoutResult(const LayoutChangeResult& result);

    void drawErrorPlaceholder(QPainter& painter, const QRectF& rect);
    void drawPendingPlaceholder(QPainter& painter, const QRectF& rect);
    void drawLoadingOverlay(QPainter& painter);
    void drawWorkerErrorBanner(QPainter& painter);
    bool drawFallbackTile(QPainter& painter, const layout::VisibleTile& tile, const QRectF& tileRect, double qScale, double qDpr);
    void rememberFallbackScale(double previousScale);
    void ensurePageTextRequested(int pageIndex);
    void trimPageTextCache();
    void drawSelection(QPainter& painter, int pageIndex, const layout::PageLayout& pl, int64_t scrollDocX, int64_t scrollDocY, double effScale);
    void drawSearchHighlights(QPainter& painter, int pageIndex, const layout::PageLayout& pl, int64_t scrollDocX, int64_t scrollDocY, double effScale);
    void scrollToMatch(const pdf::SearchMatch& match);

    QString openErrorMessage(pdf::DocumentError error, const QString& filePath) const;
    void applyOpenedDocument(int64_t newDocumentId, const QString& filePath, const QString& password,
                             const pdf::OpenResult& result, RetainedDocumentFd retainedFd = {});
    void startAsyncOpen(const QString& filePath, const QString& password);
    void cancelPendingOpen();
    void startSignatureVerification();
    void requestSignatureMetadata(bool startVerification);
    void resetSignatureVerification(bool emitIfPreviouslyReported);
    void resetSignatureMetadata();

    ViewerLayoutController m_layoutController;
    pdf::TileCache m_cache;
    pdf::ipc::WorkerClient m_renderWorker;

    // Asynchronous open state (UI thread only)
    bool m_loading{false};
    int64_t m_pendingOpenId{0};
    QString m_pendingOpenPath;
    QString m_pendingOpenPassword;
    RetainedDocumentFd m_pendingOpenFd;
    bool m_hasQueuedOpen{false};
    QString m_queuedOpenPath;
    QString m_queuedOpenPassword;

    RetainedDocumentFd m_retainedDocFd;
    SignatureVerificationService m_signatureService;
    SignatureReport m_signatureReport;
    bool m_signatureVerificationEnabled{true};
    bool m_signatureMetadataPending{false};
    bool m_hadCompletedSignatureReport{false};
    uint64_t m_activeSignatureGeneration{0};
    int m_knownSignatureCount{0};
    uint32_t m_knownDocMdpPermission{0};
    bool m_signatureMetadataLoaded{false};
    uint64_t m_documentSessionId{0};

    bool m_hasDocument{false};
    bool m_outlineRequestPending{false};
    uint64_t m_activeOrganizeTag{0};
    uint64_t m_nextOrganizeTag{1};
    int m_pageCount{0};
    int64_t m_currentDocumentId{1};
    uint64_t m_currentGeneration{1};
    double m_dprOverride{0.0};
    int m_wheelDeltaAccumulator{0};

    ViewerTileController m_tileController;
    ViewerSelectionController m_selectionController;
    ViewerSearchController m_searchController;
    ViewerRedactionController m_redactionController;
    ViewerCropController m_cropController;

    std::vector<pdf::OutlineItem> m_outline;
    QString m_workerErrorMessage;
    std::vector<QString> m_pageLabels;
    QString m_currentFilePath;
    QString m_currentPassword;
    qint64 m_sourceFileSize{-1};
    QDateTime m_sourceFileModified;

    // Color mode / dark mode / night inversion state
    ColorMode m_colorMode{ColorMode::Normal};
    bool m_darkMode{false};
    mutable std::unordered_map<pdf::TileKey, QPixmap, pdf::TileKeyHash> m_transformedPixmapCache;
    ViewerInkController m_inkController;

    pdf::EditLog m_editLog;
    bool m_saveInProgress{false};
    bool m_editInProgress{false};
    bool m_hoverHitTestPending{false};   // a tooltip hit test is waiting for the worker; further ones are skipped

    struct PageFormFieldCache {
        bool requested{false};
        bool loaded{false};
        bool truncated{false};
        std::vector<pdf::FormFieldItem> fields;
    };
    mutable std::unordered_map<int, PageFormFieldCache> m_formFieldsCache;

    void updateActiveFormFieldEditorGeometry();
    bool ensurePageMediaBoxResolved(int pageIndex);
    bool preparePageGeometryMutation(int& pageIndex);
    void applyPageGeometryUpdate(int pageIndex, const pdf::PageGeometry& geometry);
    bool applyGeometryHistoryCommand(bool undo, const pdf::EditCommand& cmd);

    QPointer<QWidget> m_activeFormEditor;
    int m_activeEditorPage{-1};
    QString m_activeEditorFieldName;
    int m_activeEditorControlIndex{-1};
    pdf::FormFieldType m_activeEditorType{pdf::FormFieldType::Unknown};
    QString m_activeEditorInitialText;
    std::vector<int> m_activeEditorInitialChoices;

    void refreshAfterEdit();
    void recoverAfterWorkerFailure();
    QString m_recoveryPath;
    bool m_recovering{false};
    bool m_preserveEditLogOnOpen{false};
#ifdef PDF_WORKER_TEST_HOOKS
    std::function<void(const QString&)> m_beforeCommitHook;
    std::function<void(const QString&)> m_beforeValidationHook;
#endif
};

} // namespace ui

#pragma once

#include <QMainWindow>
#include <QLabel>
#include <QPointer>
#include <QStringList>
#include <functional>
#include <optional>
#include <system_error>
#include <unordered_map>
#include "engine/IDocument.h"
#include "PdfViewerWidget.h"
#include "PageSplitPlan.h"
#include "FindBar.h"
#include "ThumbnailListWidget.h"
#include "SearchResultsWidget.h"
#include "SignatureImpactAdvisor.h"
#include "SignaturesPanelWidget.h"

class QDialog;
class QFrame;
class QLineEdit;
class QLabel;
class QPushButton;
class QDockWidget;
class QTabWidget;
class QTreeView;
class QStandardItemModel;
class QStackedWidget;
class QModelIndex;
class QMenu;
class QToolBar;

namespace ui {

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    static constexpr int MAX_RECENT_FILES = 10;

    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

    /// Starts a non-blocking open. If inNewTab is true, opens in a newly created tab.
    bool openFile(const QString& filePath, bool inNewTab = false);

    /// Opens a document in a new tab. @return index of the new tab.
    int openFileInNewTab(const QString& filePath);

    /// Creates an empty untitled tab. @return index of the new tab.
    int addNewTab();

    /// Closes the tab at index.
    void closeTab(int index);

    /// Closes the currently active tab.
    void closeCurrentTab();

    /// Cycles to the next document tab.
    void selectNextTab();

    /// Cycles to the previous document tab.
    void selectPreviousTab();

    /// Number of open document tabs.
    int tabCount() const noexcept;

    /// Currently active PdfViewerWidget.
    PdfViewerWidget* currentViewer() const;

    /// PdfViewerWidget at specific tab index.
    PdfViewerWidget* viewerAt(int index) const;

    /// Creates and adds a new document viewer tab.
    PdfViewerWidget* createViewerTab(const QString& title = QString());

    /// Exports the currently active document to a PDF file. @return true on success.
    bool exportDocumentToPdf(const QString& outputPath, int fromPage = -1, int toPage = -1);

    /// Exports the currently active document to a flattened PDF file (all interactive forms burned in). @return true on success.
    bool exportFlattenedPdf(const QString& outputPath, int fromPage = -1, int toPage = -1);

    /// Result details from organizeDocumentToFile().
    struct OrganizeOutcome {
        pdf::OrganizeStatus status{pdf::OrganizeStatus::InternalError};
        uint64_t bytesWritten{0};
        uint64_t workerTempInode{0};
        uint64_t committedInode{0};
        int danglingOutlineCount{0};
        int danglingLinkCount{0};
        bool catalogEntriesDropped{false};
        bool secondaryCatalogDropped{false};
        bool dirtyEditLogRefused{false};
        bool validationFailed{false};
        QString errorMessage;
    };

    struct SplitOutcome {
        pdf::OrganizeStatus status{pdf::OrganizeStatus::InternalError};
        bool success{false};
        int partsWritten{0};
        int totalPages{0};
        int danglingOutlineCount{0};
        int danglingLinkCount{0};
        bool catalogEntriesDropped{false};
        int failedPartIndex{0}; // one-based; zero means failure before processing parts
        QStringList outputPaths;
        QStringList conflictingPaths;
        QString errorMessage;
    };

    /// Organizes pages of the currently active document into @p outputPath via a temp fd + validation + atomic commit.
    bool organizeDocumentToFile(const QString& outputPath,
                                const std::vector<pdf::PageSpec>& specs,
                                const pdf::OrganizeOptions& options = {},
                                OrganizeOutcome* outcome = nullptr);

    /// Organizes pages while importing secondary PDFs in source-ID order.
    bool organizeDocumentToFile(const QString& outputPath,
                                const std::vector<pdf::PageSpec>& specs,
                                const std::vector<QString>& secondaryPaths,
                                const pdf::OrganizeOptions& options,
                                OrganizeOutcome* outcome);

    /// Attempts organizeDocumentToFile() and runs signature/encryption consent prompts on refusal, retrying once per flag.
    bool runOrganizeWithConsent(const QString& outputPath,
                                const std::vector<pdf::PageSpec>& specs,
                                OrganizeOutcome* outcome = nullptr);
    bool runOrganizeWithConsent(const QString& outputPath,
                                const std::vector<pdf::PageSpec>& specs,
                                const std::vector<QString>& secondaryPaths,
                                OrganizeOutcome* outcome);

    /// Splits the active document into new files, never replacing existing output paths.
    bool splitDocumentToFiles(const QString& outputDirectory,
                              const QString& baseName,
                              const std::vector<PageSplitPlan::Part>& parts,
                              const pdf::OrganizeOptions& options = {},
                              SplitOutcome* outcome = nullptr);

#ifdef PDF_WORKER_TEST_HOOKS
    enum class SignatureImpactPromptChoice {
        Cancel = 0,
        Confirm = 1,
        SaveCopy = 2,
    };
    using OrganizeConsentPrompt = std::function<bool(pdf::OrganizeStatus)>;
    void setOrganizeConsentPromptForTesting(OrganizeConsentPrompt prompt) { m_organizeConsentPromptForTesting = std::move(prompt); }
    void setOrganizeBeforeValidationHookForTesting(std::function<void()> hook) { m_organizeBeforeValidationHookForTesting = std::move(hook); }
    using SplitBetweenPartsHook = std::function<void(int, const QString&)>;
    void setSplitBetweenPartsHookForTesting(SplitBetweenPartsHook hook) { m_splitBetweenPartsHookForTesting = std::move(hook); }
    using SplitBeforePublishHook = std::function<void(int, const QString&)>;
    void setSplitBeforePublishHookForTesting(SplitBeforePublishHook hook) { m_splitBeforePublishHookForTesting = std::move(hook); }
    using SplitHardLinker = std::function<std::error_code(const QString&, const QString&)>;
    void setSplitHardLinkerForTesting(SplitHardLinker linker) { m_splitHardLinkerForTesting = std::move(linker); }
    using SignatureImpactPromptHook = std::function<SignatureImpactPromptChoice(SignatureOperationKind, const SignatureImpactAdvice&)>;
    void setSignatureImpactPromptForTesting(SignatureImpactPromptHook hook) { m_signatureImpactPromptForTesting = std::move(hook); }
    using SavePathPromptHook = std::function<QString(const QString& title, const QString& defaultPath)>;
    void setSavePathPromptForTesting(SavePathPromptHook hook) { m_savePathPromptForTesting = std::move(hook); }
    using RedactionUnsignedPromptHook = std::function<bool(const QString& title, const QString& body)>;
    void setRedactionUnsignedPromptForTesting(RedactionUnsignedPromptHook hook) { m_redactionUnsignedPromptForTesting = std::move(hook); }
    void setSuppressCompletionDialogsForTesting(bool suppress) { m_suppressCompletionDialogsForTesting = suppress; }
    void setSignatureReportForTesting(const SignatureReport& report);
    void clearSignatureReportOverrideForTesting() { m_signatureReportOverrideForTesting.reset(); }
    SignatureImpactSummary currentSignatureImpactSummaryForTesting(bool ensureMetadata = true);
    QString buildDialogSignatureNoticeForTesting(SignatureOperationKind operation);
    bool saveCurrentDocumentWithImpactForTesting(bool forceSaveAs = false);
    QFrame* signedEditInfoBarForTesting() const noexcept { return m_signedEditInfoBar; }
    QLabel* signedEditInfoLabelForTesting() const noexcept { return m_signedEditInfoLabel; }
    QPushButton* signedEditDismissButtonForTesting() const noexcept { return m_signedEditDismissBtn; }
#endif

    /// Validates a worker-written organized PDF file before atomic commit.
    static bool validateOrganizedOutput(const QString& filePath,
                                        uint64_t expectedBytes,
                                        int expectedPageCount,
                                        QByteArray& outBytes,
                                        QString* error = nullptr);

    bool isWorkerBusy() const noexcept { return m_workerBusyDepth > 0; }

    /// Color mode / dark mode / reading theme status.
    ColorMode colorMode() const noexcept { return m_colorMode; }
    void setColorMode(ColorMode mode);
    bool isDarkMode() const noexcept { return m_colorMode == ColorMode::Inverted || m_colorMode == ColorMode::HighContrast; }
    layout::ViewMode viewMode() const noexcept { return m_viewMode; }
    /// Applies the page arrangement to every open tab and to tabs opened later; remembered across sessions.
    void setViewMode(layout::ViewMode mode);
    void setDarkMode(bool enabled);

    /// Reading position persistence across documents and sessions.
    void saveReadingPosition(PdfViewerWidget* viewer);
    void restoreReadingPosition(PdfViewerWidget* viewer, const QString& filePath);
    void clearReadingHistory();
    static QString readingPositionKey(const QString& filePath);
    static QString documentFingerprint(const QString& filePath);

    QTabWidget* documentTabs() const noexcept { return m_docTabs; }
    QDockWidget* sidebarDock() const noexcept { return m_sidebarDock; }
    QTabWidget* sidebarTabs() const noexcept { return m_sidebarTabs; }
    ThumbnailListWidget* thumbnailWidget() const noexcept { return m_thumbnailWidget; }
    SearchResultsWidget* searchResultsWidget() const noexcept { return m_searchResultsWidget; }
    SignaturesPanelWidget* signaturesPanel() const noexcept { return m_signaturesPanel; }
    QPushButton* signatureStatusButton() const noexcept { return m_signatureStatusButton; }
    QAction* verifySignaturesAction() const noexcept { return m_verifySignaturesAction; }
    bool isSignatureVerificationEnabled() const noexcept { return m_verifySignaturesEnabled; }
    void setSignatureVerificationEnabled(bool enabled);
    void showSignaturesPanel();
    QTreeView* outlineView() const noexcept { return m_outlineView; }
    QStandardItemModel* outlineModel() const noexcept { return m_outlineModel; }
    QMenu* recentFilesMenu() const noexcept { return m_recentFilesMenu; }
    QStringList recentFiles() const { return m_recentFiles; }

    void addRecentFile(const QString& filePath);
    void clearRecentFiles();

public Q_SLOTS:
    void openFileDialog();
    void openFileInNewTabDialog();
    void showFindBar();
    void printDocument();
    void exportAsPdf();
    void exportFlattenedPdfAction();
    void organizePages();
    void splitPdf();
    void toggleRedactionMode();
    void markSelectionForRedaction();
    void clearRedactionMarks();
    void applyAndSaveRedactions();
    void rotateCurrentPageClockwise();
    void rotateCurrentPageCounterClockwise();
    void toggleCropMode();
    void applyPendingCrop();
    void cancelCropMode();
    void resetCurrentPageCrop();
    void saveDocument();
    void saveDocumentAs();
    void highlightSelection();
    void underlineSelection();
    void strikeOutSelection();
    void squigglySelection();
    void addStickyNote();
    void addRectangle();
    void addCircle();
    void toggleInkDrawing();
    void addFreeText();
    void addStamp();
    void addFileAttachment();
    void undoEdit();
    void redoEdit();

protected:
    void closeEvent(QCloseEvent* event) override;

private Q_SLOTS:
    void onDocumentLoaded(const QString& title, int totalPages);
    void onPageChanged(int currentPage, int totalPages);
    void onZoomChanged(double zoomRatio);
    void onLoadError(const QString& errorMessage);
    void onLoadingChanged(bool loading, const QString& fileName);
    void onDocumentOpenFailed(const QString& filePath, pdf::DocumentError error);
    void onOutlineReady(const std::vector<pdf::OutlineItem>& outline);
    void onOutlineItemClicked(const QModelIndex& index);
    void onCurrentTabChanged(int index);
    void onRedactionModeChanged(bool enabled);
    void onRedactionMarksChanged();
    void onCropModeChanged(bool enabled);
    void onCropPendingChanged(bool hasPending);
    void onEditLogDirtyChanged(bool dirty);
    void onSignatureReportChanged();
    void onSignatureMetadataReady(int signatureCount, uint32_t docMdpPermission);
    void onSignatureVerificationProgress(int completed, int total);

private:
    class WorkerBusyGuard;
    class SplitPartPermissionGuard;
    struct ViewerSignatureImpactState {
        uint64_t acknowledgedSaveSessionId{0};
        QString acknowledgedSavePath;
        bool acknowledgedSaveInPlace{false};
        SignatureImpactSummary acknowledgedSaveInPlaceSummary{};
        bool acknowledgedSaveAs{false};
        SignatureImpactSummary acknowledgedSaveAsSummary{};

        uint64_t firstEditBannerShownSessionId{0};
        bool firstEditBannerVisible{false};
        QString firstEditBannerText;
    };
    enum class ImpactDialogChoice {
        Cancel = 0,
        Confirm = 1,
        SaveCopy = 2,
    };

    void setupUi();
    void setupActions();
    void updateSignatureUiFromReport(const SignatureReport& report, bool isProgress = false,
                                     int completed = 0, int total = 0);
    SignatureImpactSummary buildSignatureImpactSummary(PdfViewerWidget* viewer, bool ensureMetadata = true) const;
    ImpactDialogChoice promptSignatureImpact(SignatureOperationKind operation, const SignatureImpactAdvice& advice);
    QString promptSaveFilePath(const QString& title, const QString& defaultPath, const QString& filter);
    bool isSaveImpactAlreadyAcknowledged(const PdfViewerWidget* viewer,
                                         SignatureOperationKind operation,
                                         const SignatureImpactSummary& summary) const;
    void recordSaveImpactAcknowledged(PdfViewerWidget* viewer,
                                      SignatureOperationKind operation,
                                      const SignatureImpactSummary& summary);
    bool saveViewerWithConfirmation(PdfViewerWidget* viewer, bool forceSaveAs = false);
    bool confirmDirtyDocument(PdfViewerWidget* viewer);
    void maybeShowSignedEditInfoBar(PdfViewerWidget* viewer);
    void refreshVisibleSignedEditInfoBar(PdfViewerWidget* viewer);
    void syncSignedEditInfoBarForCurrentViewer();
    void applySignedEditInfoBarStyle();
    void showPasswordDialog(const QString& filePath, bool incorrectPassword);
    void closePasswordDialog();
    void loadRecentFiles();
    void updateRecentFilesMenu();
    void connectViewer(PdfViewerWidget* viewer);
    void updateStickyNoteAction();
    bool runOrganizeWithConsentInternal(const QString& outputPath,
                                        const std::vector<pdf::PageSpec>& specs,
                                        const std::vector<QString>& secondaryPaths,
                                        const pdf::OrganizeOptions& initialOptions,
                                        OrganizeOutcome* outcome,
                                        pdf::OrganizeOptions* acceptedOptions,
                                        SignatureOperationKind signatureOperation = SignatureOperationKind::Organize);

    FindBar* m_findBar{nullptr};
    QFrame* m_signedEditInfoBar{nullptr};
    QLabel* m_signedEditInfoLabel{nullptr};
    QPushButton* m_signedEditDismissBtn{nullptr};
    std::unordered_map<const PdfViewerWidget*, ViewerSignatureImpactState> m_viewerSigImpactState;
    QTabWidget* m_docTabs{nullptr};
    PdfViewerWidget* m_viewer{nullptr};
    QLabel* m_pageStatusLabel{nullptr};
    QLabel* m_zoomStatusLabel{nullptr};
    QPointer<QDialog> m_passwordDialog;
    QLineEdit* m_passwordInput{nullptr};
    QLabel* m_passwordWarning{nullptr};
    QString m_passwordFilePath;
    QDockWidget* m_sidebarDock{nullptr};
    QTabWidget* m_sidebarTabs{nullptr};
    ThumbnailListWidget* m_thumbnailWidget{nullptr};
    SearchResultsWidget* m_searchResultsWidget{nullptr};
    SignaturesPanelWidget* m_signaturesPanel{nullptr};
    QPushButton* m_signatureStatusButton{nullptr};
    QAction* m_verifySignaturesAction{nullptr};
    bool m_verifySignaturesEnabled{true};
    SignatureReport m_lastDisplayedSignatureReport{};
    bool m_lastSignatureProgressActive{false};
    int m_lastSignatureProgressCompleted{0};
    int m_lastSignatureProgressTotal{0};
    QStackedWidget* m_sidebarStack{nullptr};
    QTreeView* m_outlineView{nullptr};
    QStandardItemModel* m_outlineModel{nullptr};
    QLabel* m_outlineEmptyLabel{nullptr};
    QAction* m_toggleSidebarAction{nullptr};
    QMenu* m_colorMenu{nullptr};
    QAction* m_colorModeActions[4]{nullptr, nullptr, nullptr, nullptr};
    QAction* m_darkModeAction{nullptr};
    QMenu* m_recentFilesMenu{nullptr};
    QStringList m_recentFiles;
    bool m_sidebarUserHidden{false};
    ColorMode m_colorMode{ColorMode::Normal};
    bool m_darkMode{false};
    layout::ViewMode m_viewMode{layout::ViewMode::Continuous};
    QAction* m_viewModeActions[4]{nullptr, nullptr, nullptr, nullptr};
    QAction* m_redactToggleAction{nullptr};
    QToolBar* m_redactToolBar{nullptr};
    QAction* m_markSelectionRedactAction{nullptr};
    QAction* m_clearRedactionsAction{nullptr};
    QAction* m_applyRedactionsAction{nullptr};
    void updateOrganizePagesAction();

    QLabel* m_redactStatusLabel{nullptr};
    int m_workerBusyDepth{0};
    bool m_splitPartInProgress{false};
    QAction* m_organizePagesAction{nullptr};
    QAction* m_splitPdfAction{nullptr};
#ifdef PDF_WORKER_TEST_HOOKS
    OrganizeConsentPrompt m_organizeConsentPromptForTesting;
    std::function<void()> m_organizeBeforeValidationHookForTesting;
    SplitBetweenPartsHook m_splitBetweenPartsHookForTesting;
    SplitBeforePublishHook m_splitBeforePublishHookForTesting;
    SplitHardLinker m_splitHardLinkerForTesting;
    SignatureImpactPromptHook m_signatureImpactPromptForTesting;
    SavePathPromptHook m_savePathPromptForTesting;
    RedactionUnsignedPromptHook m_redactionUnsignedPromptForTesting;
    bool m_suppressCompletionDialogsForTesting{false};
    std::optional<SignatureReport> m_signatureReportOverrideForTesting;
#endif
    QAction* m_saveAction{nullptr};
    QAction* m_saveAsAction{nullptr};
    QAction* m_undoAction{nullptr};
    QAction* m_redoAction{nullptr};
    QAction* m_highlightAction{nullptr};
    QAction* m_underlineAction{nullptr};
    QAction* m_strikeOutAction{nullptr};
    QAction* m_squigglyAction{nullptr};
    QAction* m_addNoteAction{nullptr};
    QAction* m_addRectangleAction{nullptr};
    QAction* m_addCircleAction{nullptr};
    QAction* m_drawInkAction{nullptr};
    QAction* m_addFreeTextAction{nullptr};
    QAction* m_addStampAction{nullptr};
    QAction* m_addAttachmentAction{nullptr};

    QAction* m_rotatePageCwAction{nullptr};
    QAction* m_rotatePageCcwAction{nullptr};
    QAction* m_cropPageAction{nullptr};
    QAction* m_resetPageCropAction{nullptr};
    QAction* m_applyCropAction{nullptr};
    QAction* m_cancelCropAction{nullptr};
    QToolBar* m_cropToolBar{nullptr};
    QLabel* m_cropStatusLabel{nullptr};
};

} // namespace ui

#include "MainWindow.h"
#include "AppSettings.h"
#include "ThumbnailListWidget.h"
#include <QCoreApplication>
#include <QDockWidget>
#include <QTabWidget>
#include <QTabBar>
#include <QTreeView>
#include <QStandardItemModel>
#include <QStandardItem>
#include <QStackedWidget>
#include <QHeaderView>
#include <QToolBar>
#include <QToolButton>
#include <QFileDialog>
#include <QApplication>
#include <QMessageBox>
#include <QInputDialog>
#include <QSaveFile>
#include <QStatusBar>
#include <QMenuBar>
#include <QAction>
#include <QActionGroup>
#include <QDialog>
#include <QDialogButtonBox>
#include <QCloseEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QPushButton>
#include <QVBoxLayout>
#include <QSettings>
#include <QDir>
#include <QDateTime>
#include <QPrinter>
#include <QPrintDialog>
#include <QProgressDialog>
#include <QPainter>
#include <cmath>
#include <QPointer>
#include <QFileInfo>
#include <QFile>
#include <QTemporaryFile>
#include <QTemporaryDir>
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QUrl>
#include <array>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <unordered_set>
#include "OrganizePagesDialog.h"
#include "SplitPagesDialog.h"
#include "RedactionFileSafety.h"
#include <sys/stat.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <share.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace ui {

namespace {

bool sameDestinationFile(const QString& first, const QString& second) {
    const QFileInfo a(first), b(second);
    const QString ac = a.canonicalFilePath();
    const QString bc = b.canonicalFilePath();
    if (!ac.isEmpty() && !bc.isEmpty()) return ac == bc;
    return a.absoluteFilePath() == b.absoluteFilePath();
}

using SplitLinker = std::function<std::error_code(const QString&, const QString&)>;

std::error_code createHardLinkWithoutReplace(const QString& source, const QString& destination) {
#ifdef _WIN32
    const std::filesystem::path sourcePath(source.toStdWString());
    const std::filesystem::path destinationPath(destination.toStdWString());
#else
    const std::filesystem::path sourcePath(QFile::encodeName(source).constData());
    const std::filesystem::path destinationPath(QFile::encodeName(destination).constData());
#endif
    std::error_code ec;
    std::filesystem::create_hard_link(sourcePath, destinationPath, ec);
    return ec;
}

void closeFileDescriptor(int fd) noexcept {
    if (fd < 0) {
        return;
    }
#ifdef _WIN32
    ::_close(fd);
#else
    ::close(fd);
#endif
}

int closeFileDescriptorChecked(int fd) noexcept {
#ifdef _WIN32
    return ::_close(fd);
#else
    return ::close(fd);
#endif
}

class ScopedFileDescriptor {
public:
    explicit ScopedFileDescriptor(int fd = -1) noexcept : m_fd(fd) {}
    ~ScopedFileDescriptor() { reset(); }
    ScopedFileDescriptor(const ScopedFileDescriptor&) = delete;
    ScopedFileDescriptor& operator=(const ScopedFileDescriptor&) = delete;

    int get() const noexcept { return m_fd; }
    int release() noexcept {
        const int fd = m_fd;
        m_fd = -1;
        return fd;
    }
    void reset(int fd = -1) noexcept {
        closeFileDescriptor(m_fd);
        m_fd = fd;
    }

private:
    int m_fd{-1};
};

bool isUnsupportedHardLinkError(const std::error_code& error) {
#ifdef _WIN32
    return error == std::errc::operation_not_permitted ||
           error == std::errc::operation_not_supported ||
           error == std::errc::function_not_supported;
#else
    return error.value() == EPERM || error.value() == ENOSYS ||
           error.value() == ENOTSUP || error.value() == EOPNOTSUPP;
#endif
}

int openStagedFileForCopy(const QString& path) {
#ifdef _WIN32
    const std::wstring nativePath = path.toStdWString();
    return ::_wopen(nativePath.c_str(), _O_RDONLY | _O_BINARY);
#else
    const QByteArray nativePath = QFile::encodeName(path);
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    return ::open(nativePath.constData(), flags);
#endif
}

int createExclusiveOutputFile(const QString& path) {
#ifdef _WIN32
    const std::wstring nativePath = path.toStdWString();
    int fd = -1;
    const errno_t result = ::_wsopen_s(&fd, nativePath.c_str(),
                                       _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                                       _SH_DENYRW, _S_IREAD | _S_IWRITE);
    if (result != 0) {
        errno = static_cast<int>(result);
        return -1;
    }
    return fd;
#else
    const QByteArray nativePath = QFile::encodeName(path);
    int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#else
    errno = ENOTSUP;
    return -1;
#endif
    return ::open(nativePath.constData(), flags, S_IRUSR | S_IWUSR);
#endif
}

int readCopyChunk(int fd, char* buffer, size_t capacity) {
#ifdef _WIN32
    return ::_read(fd, buffer, static_cast<unsigned int>(capacity));
#else
    return static_cast<int>(::read(fd, buffer, capacity));
#endif
}

int writeCopyChunk(int fd, const char* buffer, size_t length) {
#ifdef _WIN32
    return ::_write(fd, buffer, static_cast<unsigned int>(length));
#else
    return static_cast<int>(::write(fd, buffer, length));
#endif
}

int syncCopiedFile(int fd) {
#ifdef _WIN32
    return ::_commit(fd);
#else
    return ::fsync(fd);
#endif
}

bool copyStagedFileToExclusiveOutput(const QString& source,
                                     const QString& destination,
                                     QString* error) {
    const int sourceFd = openStagedFileForCopy(source);
    if (sourceFd < 0) {
        if (error) *error = QString::fromLocal8Bit(std::strerror(errno));
        return false;
    }
    ScopedFileDescriptor input(sourceFd);

    const int destinationFd = createExclusiveOutputFile(destination);
    if (destinationFd < 0) {
        if (error) *error = QString::fromLocal8Bit(std::strerror(errno));
        return false;
    }
    ScopedFileDescriptor output(destinationFd);
    bool destinationCreated = true;
    auto fail = [&](const QString& reason) {
        output.reset();
        input.reset();
        if (destinationCreated) {
            QFile::remove(destination);
            destinationCreated = false;
        }
        if (error) *error = reason;
        return false;
    };

    std::array<char, 64 * 1024> buffer{};
    for (;;) {
        const int bytesRead = readCopyChunk(input.get(), buffer.data(), buffer.size());
        if (bytesRead < 0) {
            if (errno == EINTR) continue;
            return fail(QString::fromLocal8Bit(std::strerror(errno)));
        }
        if (bytesRead == 0) break;

        int offset = 0;
        while (offset < bytesRead) {
            const int bytesWritten = writeCopyChunk(output.get(), buffer.data() + offset,
                                                    static_cast<size_t>(bytesRead - offset));
            if (bytesWritten < 0) {
                if (errno == EINTR) continue;
                return fail(QString::fromLocal8Bit(std::strerror(errno)));
            }
            if (bytesWritten == 0) {
                return fail(QObject::tr("The output copy made no write progress."));
            }
            offset += bytesWritten;
        }
    }

    if (syncCopiedFile(output.get()) != 0) {
        return fail(QString::fromLocal8Bit(std::strerror(errno)));
    }
    const int outputToClose = output.release();
    if (closeFileDescriptorChecked(outputToClose) != 0) {
        return fail(QString::fromLocal8Bit(std::strerror(errno)));
    }
    destinationCreated = false;
    return true;
}

bool publishStagedFileWithoutReplace(const QString& source,
                                     const QString& destination,
                                     const SplitLinker& linker,
                                     QString* error) {
    const std::error_code linkError = linker ? linker(source, destination)
                                             : createHardLinkWithoutReplace(source, destination);
    if (!linkError) {
        return true;
    }
    if (!isUnsupportedHardLinkError(linkError)) {
        if (error) *error = QString::fromStdString(linkError.message());
        return false;
    }
    return copyStagedFileToExclusiveOutput(source, destination, error);
}

class ScopedFileDescriptorList {
public:
    ~ScopedFileDescriptorList() {
        for (int fd : m_fds) {
            closeFileDescriptor(fd);
        }
    }
    ScopedFileDescriptorList(const ScopedFileDescriptorList&) = delete;
    ScopedFileDescriptorList& operator=(const ScopedFileDescriptorList&) = delete;
    ScopedFileDescriptorList() = default;

    void add(int fd) { m_fds.push_back(fd); }
    std::vector<int> release() {
        auto fds = std::move(m_fds);
        m_fds.clear();
        return fds;
    }

private:
    std::vector<int> m_fds;
};

bool confirmInPlaceSave(QWidget* parent, const QString& path) {
    const QString name = QFileInfo(path).fileName();
    return QMessageBox::question(parent, QObject::tr("Overwrite Original PDF"),
                                 QObject::tr("Save changes to \"%1\" in place? This overwrites the existing PDF.").arg(name),
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
}

std::string qtSignatureImpactTranslate(const char* sourceText) {
    if (!sourceText || sourceText[0] == '\0') {
        return {};
    }
    return QCoreApplication::translate("ui::SignatureImpactAdvisor", sourceText).toStdString();
}

QString canonicalOrCleanPath(const QString& path) {
    if (path.isEmpty()) {
        return QString();
    }
    const QString canonical = QFileInfo(path).canonicalFilePath();
    return canonical.isEmpty() ? QDir::cleanPath(path) : canonical;
}

QString dialogSignatureNoticeText(const SignatureImpactAdvice& advice) {
    QString text = QString::fromStdString(advice.body);
    text.replace(QStringLiteral("\n\n"), QStringLiteral(" "));
    return text.trimmed();
}

class PasswordDialog final : public QDialog {
public:
    using QDialog::QDialog;

    void reject() override {
        if (m_dismissible) {
            QDialog::reject();
        }
    }

    void setDismissible(bool dismissible) {
        m_dismissible = dismissible;
    }

private:
    void closeEvent(QCloseEvent* event) override {
        if (m_dismissible) {
            QDialog::closeEvent(event);
        } else {
            event->ignore();
        }
    }

    bool m_dismissible{true};
};

static void addOutlineItemsRecursive(QStandardItem* parent, const std::vector<pdf::OutlineItem>& items) {
    for (const auto& item : items) {
        auto* treeItem = new QStandardItem(item.title);
        treeItem->setData(item.pageIndex, Qt::UserRole);
        treeItem->setData(item.targetYFraction, Qt::UserRole + 1);
        treeItem->setData(item.hasTargetY, Qt::UserRole + 2);
        treeItem->setToolTip(item.isValid()
                                 ? QObject::tr("%1 (Page %2)").arg(item.title).arg(item.pageIndex + 1)
                                 : item.title);
        if (!item.children.empty()) {
            addOutlineItemsRecursive(treeItem, item.children);
        }
        parent->appendRow(treeItem);
    }
}

static QStandardItem* findBestOutlineItem(QStandardItem* parent, int currentPage) {
    QStandardItem* best = nullptr;
    for (int r = 0; r < parent->rowCount(); ++r) {
        auto* child = parent->child(r);
        int page = child->data(Qt::UserRole).toInt();
        if (page >= 0 && page <= currentPage && (!best || page >= best->data(Qt::UserRole).toInt())) {
            best = child;
        }
        if (child->hasChildren()) {
            auto* deeper = findBestOutlineItem(child, currentPage);
            if (deeper && (!best || deeper->data(Qt::UserRole).toInt() >= best->data(Qt::UserRole).toInt())) {
                best = deeper;
            }
        }
    }
    return best;
}

} // namespace

class MainWindow::WorkerBusyGuard {
public:
    explicit WorkerBusyGuard(MainWindow* window)
        : m_window(window), m_restoreEnabled(window->isEnabled()) {
        ++m_window->m_workerBusyDepth;
        m_window->setEnabled(false);
        m_window->updateOrganizePagesAction();
    }

    ~WorkerBusyGuard() {
        if (m_window->m_workerBusyDepth > 0) {
            --m_window->m_workerBusyDepth;
        }
        if (m_window->m_workerBusyDepth == 0) {
            m_window->setEnabled(m_restoreEnabled);
        }
        m_window->updateOrganizePagesAction();
    }

    WorkerBusyGuard(const WorkerBusyGuard&) = delete;
    WorkerBusyGuard& operator=(const WorkerBusyGuard&) = delete;

private:
    MainWindow* m_window;
    bool m_restoreEnabled;
};

class MainWindow::SplitPartPermissionGuard {
public:
    explicit SplitPartPermissionGuard(MainWindow* window)
        : m_window(window), m_previous(window->m_splitPartInProgress) {
        m_window->m_splitPartInProgress = true;
    }
    ~SplitPartPermissionGuard() { m_window->m_splitPartInProgress = m_previous; }
    SplitPartPermissionGuard(const SplitPartPermissionGuard&) = delete;
    SplitPartPermissionGuard& operator=(const SplitPartPermissionGuard&) = delete;

private:
    MainWindow* m_window;
    bool m_previous;
};

QString MainWindow::readingPositionKey(const QString& filePath) {
    if (filePath.isEmpty()) {
        return QString();
    }
    QString canonical = QFileInfo(filePath).canonicalFilePath();
    if (canonical.isEmpty()) {
        canonical = QDir::cleanPath(filePath);
    }
    return QString::fromUtf8(canonical.toUtf8().toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
}

QString MainWindow::documentFingerprint(const QString& filePath) {
    if (filePath.isEmpty()) {
        return QString();
    }
    QFileInfo fi(filePath);
    if (!fi.exists() || !fi.isFile()) {
        return QString();
    }
    const qint64 size = fi.size();
    if (size <= 0) {
        return QString();
    }
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        return QString();
    }

    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArrayView(reinterpret_cast<const char*>(&size), sizeof(size)));

    constexpr qint64 kChunkSize = 4096;
    if (size <= kChunkSize * 2) {
        hash.addData(file.readAll());
    } else {
        QByteArray header = file.read(kChunkSize);
        hash.addData(header);
        if (file.seek(size - kChunkSize)) {
            QByteArray trailer = file.read(kChunkSize);
            hash.addData(trailer);
        }
    }
    return QString::fromUtf8(hash.result().toHex());
}

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent) {
    QSettings settings = makeAppSettings();
    if (settings.contains(QStringLiteral("colorMode"))) {
        const int savedColorMode = settings.value(QStringLiteral("colorMode"), 0).toInt();
        if (savedColorMode >= 0 && savedColorMode <= static_cast<int>(ColorMode::HighContrast)) {
            m_colorMode = static_cast<ColorMode>(savedColorMode);
        }
    } else {
        m_colorMode = settings.value(QStringLiteral("darkMode"), false).toBool() ? ColorMode::Inverted : ColorMode::Normal;
    }
    m_darkMode = (m_colorMode == ColorMode::Inverted || m_colorMode == ColorMode::HighContrast);
    {
        const int savedMode = settings.value(QStringLiteral("viewMode"), 0).toInt();
        if (savedMode >= 0 && savedMode <= static_cast<int>(layout::ViewMode::TwoPageCover)) {
            m_viewMode = static_cast<layout::ViewMode>(savedMode);
        }
    }
    m_verifySignaturesEnabled = settings.value(QStringLiteral("verifySignatures"), true).toBool();

    setupUi();
    setupActions();
    loadRecentFiles();
    connect(m_docTabs, &QTabWidget::currentChanged, this, &MainWindow::onCurrentTabChanged);
    setWindowTitle(tr("PDF Reader - Linux Prototype"));
    resize(1024, 768);
}

MainWindow::~MainWindow() {
    if (m_docTabs) {
        for (int i = 0; i < m_docTabs->count(); ++i) {
            if (auto* v = qobject_cast<PdfViewerWidget*>(m_docTabs->widget(i))) {
                saveReadingPosition(v);
            }
        }
    }
    // The dock and tabs are destroyed by ~QMainWindow, after this object's own destructor has finished.
    if (m_sidebarDock) {
        QObject::disconnect(m_sidebarDock, nullptr, this, nullptr);
    }
    if (m_docTabs) {
        QObject::disconnect(m_docTabs, nullptr, this, nullptr);
    }
}

void MainWindow::closeEvent(QCloseEvent* event) {
    if (isWorkerBusy()) {
        // A worker operation (redaction or page organization) is in flight and holds this window's viewer.
        event->ignore();
        return;
    }
    if (m_docTabs) {
        for (int i = 0; i < m_docTabs->count(); ++i) {
            if (auto* v = qobject_cast<PdfViewerWidget*>(m_docTabs->widget(i))) {
                if (v->isSaveInProgress() || v->isEditInProgress() || !confirmDirtyDocument(v)) {
                    event->ignore();
                    return;
                }
                saveReadingPosition(v);
            }
        }
    }
    QMainWindow::closeEvent(event);
}

void MainWindow::setupUi() {
    auto* central = new QWidget(this);
    auto* layout = new QVBoxLayout(central);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    m_findBar = new FindBar(central);
    m_findBar->hide();
    layout->addWidget(m_findBar);

    m_signedEditInfoBar = new QFrame(central);
    m_signedEditInfoBar->setObjectName(QStringLiteral("SignedEditInfoBar"));
    m_signedEditInfoBar->setAccessibleName(tr("Signed document edit notice"));
    auto* infoBarLayout = new QHBoxLayout(m_signedEditInfoBar);
    infoBarLayout->setContentsMargins(10, 6, 10, 6);
    infoBarLayout->setSpacing(10);
    m_signedEditInfoLabel = new QLabel(m_signedEditInfoBar);
    m_signedEditInfoLabel->setObjectName(QStringLiteral("SignedEditInfoLabel"));
    m_signedEditInfoLabel->setTextFormat(Qt::PlainText);
    m_signedEditInfoLabel->setWordWrap(true);
    m_signedEditInfoLabel->setAccessibleName(tr("Signed document edit notice text"));
    m_signedEditDismissBtn = new QPushButton(tr("Dismiss"), m_signedEditInfoBar);
    m_signedEditDismissBtn->setObjectName(QStringLiteral("SignedEditDismissButton"));
    m_signedEditDismissBtn->setAccessibleName(tr("Dismiss signed document edit notice"));
    connect(m_signedEditDismissBtn, &QPushButton::clicked, this, [this]() {
        if (auto* v = currentViewer()) {
            m_viewerSigImpactState[v].firstEditBannerVisible = false;
        }
        if (m_signedEditInfoBar) {
            m_signedEditInfoBar->hide();
        }
    });
    infoBarLayout->addWidget(m_signedEditInfoLabel, 1);
    infoBarLayout->addWidget(m_signedEditDismissBtn, 0, Qt::AlignVCenter);
    applySignedEditInfoBarStyle();
    m_signedEditInfoBar->hide();
    layout->addWidget(m_signedEditInfoBar);

    connect(m_findBar, &FindBar::searchRequested, this, [this](const QString& q, bool mc) {
        if (auto* v = currentViewer()) v->findText(q, mc);
        // If the sidebar is already open, show the hit list; never pop the sidebar open on its own.
        if (m_sidebarDock && m_sidebarDock->isVisible() && m_sidebarTabs && m_searchResultsWidget &&
            !q.trimmed().isEmpty()) {
            m_sidebarTabs->setCurrentWidget(m_searchResultsWidget);
        }
    });
    connect(m_findBar, &FindBar::findNextRequested, this, [this]() {
        if (auto* v = currentViewer()) v->findNext();
    });
    connect(m_findBar, &FindBar::findPreviousRequested, this, [this]() {
        if (auto* v = currentViewer()) v->findPrevious();
    });
    connect(m_findBar, &FindBar::closed, this, [this]() {
        if (auto* v = currentViewer()) {
            v->clearSearch();
            v->setFocus();
        }
    });

    // Multi-document tab widget in central area
    m_docTabs = new QTabWidget(central);
    m_docTabs->setObjectName(QStringLiteral("DocumentTabs"));
    m_docTabs->setTabsClosable(true);
    m_docTabs->setMovable(true);
    m_docTabs->setDocumentMode(true);
    m_docTabs->setStyleSheet(QStringLiteral(
        "QTabWidget::pane {"
        "    border: none;"
        "    background-color: #323639;"
        "}"
        "QTabBar::tab {"
        "    background: #25282a;"
        "    color: #a0a0a0;"
        "    padding: 6px 14px;"
        "    border-top-left-radius: 4px;"
        "    border-top-right-radius: 4px;"
        "    margin-right: 2px;"
        "}"
        "QTabBar::tab:selected {"
        "    background: #323639;"
        "    color: #ffffff;"
        "    font-weight: bold;"
        "}"
        "QTabBar::tab:hover:!selected {"
        "    background: #2b2e31;"
        "    color: #d0d0d0;"
        "}"
    ));

    connect(m_docTabs, &QTabWidget::tabCloseRequested, this, &MainWindow::closeTab);

    // Initial default viewer tab
    m_viewer = createViewerTab(tr("Untitled"));
    layout->addWidget(m_docTabs, 1);
    setCentralWidget(central);

    // Sidebar dock with tabs: Thumbnails & Document Outline / Bookmarks
    m_sidebarDock = new QDockWidget(tr("Bookmarks"), this);
    m_sidebarDock->setObjectName(QStringLiteral("BookmarksDock"));
    m_sidebarDock->setAllowedAreas(Qt::LeftDockWidgetArea | Qt::RightDockWidgetArea);

    m_sidebarTabs = new QTabWidget(m_sidebarDock);
    m_sidebarTabs->setObjectName(QStringLiteral("SidebarTabs"));

    m_thumbnailWidget = new ThumbnailListWidget(m_sidebarTabs);
    m_thumbnailWidget->setViewer(m_viewer);

    m_sidebarStack = new QStackedWidget(m_sidebarTabs);

    m_outlineEmptyLabel = new QLabel(tr("No bookmarks in document"), m_sidebarStack);
    m_outlineEmptyLabel->setObjectName(QStringLiteral("OutlineEmptyLabel"));
    m_outlineEmptyLabel->setAlignment(Qt::AlignCenter);
    m_outlineEmptyLabel->setStyleSheet(QStringLiteral("color: #888; font-size: 13px; padding: 20px;"));

    m_outlineView = new QTreeView(m_sidebarStack);
    m_outlineView->setObjectName(QStringLiteral("OutlineView"));
    m_outlineView->setHeaderHidden(true);
    m_outlineView->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_outlineView->setUniformRowHeights(true);
    m_outlineModel = new QStandardItemModel(this);
    m_outlineView->setModel(m_outlineModel);

    connect(m_outlineView, &QTreeView::clicked, this, &MainWindow::onOutlineItemClicked);

    m_sidebarStack->addWidget(m_outlineEmptyLabel); // index 0: empty
    m_sidebarStack->addWidget(m_outlineView);       // index 1: tree
    m_sidebarStack->setCurrentWidget(m_outlineEmptyLabel);

    m_sidebarTabs->addTab(m_thumbnailWidget, tr("Pages"));
    m_sidebarTabs->addTab(m_sidebarStack, tr("Bookmarks"));

    m_searchResultsWidget = new SearchResultsWidget(m_sidebarTabs);
    m_searchResultsWidget->setViewer(m_viewer);
    m_sidebarTabs->addTab(m_searchResultsWidget, tr("Search"));

    // Signatures panel lives in the left dock (inserted dynamically next to Pages/Bookmarks only
    // when the active document contains signatures; parented to m_sidebarDock so detaching never leaks).
    m_signaturesPanel = new SignaturesPanelWidget(m_sidebarDock);
    m_signaturesPanel->setColorMode(m_colorMode);
    m_signaturesPanel->hide();

    connect(m_searchResultsWidget, &SearchResultsWidget::resultCountChanged, this, [this](int count) {
        const int idx = m_sidebarTabs->indexOf(m_searchResultsWidget);
        if (idx >= 0) {
            m_sidebarTabs->setTabText(idx, count > 0 ? tr("Search (%1)").arg(count) : tr("Search"));
        }
    });

    connect(m_sidebarTabs, &QTabWidget::currentChanged, this, [this](int index) {
        if (m_sidebarTabs->widget(index) == m_thumbnailWidget) {
            m_thumbnailWidget->requestVisibleThumbnails();
        }
    });

    m_sidebarDock->setWidget(m_sidebarTabs);
    addDockWidget(Qt::LeftDockWidgetArea, m_sidebarDock);
    m_sidebarDock->hide();
    connect(m_sidebarDock, &QDockWidget::visibilityChanged, this, [this](bool visible) {
        m_sidebarUserHidden = !visible;
        if (visible && m_sidebarTabs->currentWidget() == m_thumbnailWidget) {
            m_thumbnailWidget->requestVisibleThumbnails();
        }
    });

    m_signatureStatusButton = new QPushButton(this);
    m_signatureStatusButton->setObjectName(QStringLiteral("SignatureStatusBadge"));
    m_signatureStatusButton->setProperty("signatureBadge", true);
    m_signatureStatusButton->setCursor(Qt::PointingHandCursor);
    m_signatureStatusButton->setToolTip(tr("Open the Signatures panel"));
    m_signatureStatusButton->setAccessibleName(tr("Document signature status"));
    connect(m_signatureStatusButton, &QPushButton::clicked, this, &MainWindow::showSignaturesPanel);
    m_signatureStatusButton->hide();
    statusBar()->addPermanentWidget(m_signatureStatusButton);

    statusBar()->showMessage(tr("Ready - Open a PDF to begin"));
}

PdfViewerWidget* MainWindow::createViewerTab(const QString& title) {
    auto* viewer = new PdfViewerWidget(m_docTabs);
    viewer->setColorMode(m_colorMode);
    viewer->setViewMode(m_viewMode);
    viewer->setSignatureVerificationEnabled(m_verifySignaturesEnabled);
    connectViewer(viewer);
    const QString tabTitle = title.isEmpty() ? tr("Untitled") : title;
    m_docTabs->addTab(viewer, tabTitle);
    return viewer;
}

void MainWindow::connectViewer(PdfViewerWidget* viewer) {
    connect(viewer, &PdfViewerWidget::documentLoaded, this, &MainWindow::onDocumentLoaded);
    connect(viewer, &PdfViewerWidget::pageChanged, this, [this, viewer](int currentPage, int totalPages) {
        if (viewer == currentViewer()) {
            onPageChanged(currentPage, totalPages);
        }
    });
    connect(viewer, &PdfViewerWidget::zoomChanged, this, [this, viewer](double zoomRatio) {
        if (viewer == currentViewer()) {
            onZoomChanged(zoomRatio);
        }
    });
    connect(viewer, &PdfViewerWidget::loadError, this, [this, viewer](const QString& errorMessage) {
        if (viewer == currentViewer()) {
            onLoadError(errorMessage);
        }
    });
    connect(viewer, &PdfViewerWidget::documentOpenFailed, this, &MainWindow::onDocumentOpenFailed);
    connect(viewer, &PdfViewerWidget::loadingChanged, this, [this, viewer](bool loading, const QString& fileName) {
        if (viewer == currentViewer()) {
            onLoadingChanged(loading, fileName);
        }
    });
    connect(viewer, &PdfViewerWidget::outlineReady, this, [this, viewer](const std::vector<pdf::OutlineItem>& outline) {
        if (viewer == currentViewer()) {
            onOutlineReady(outline);
        }
    });
    connect(viewer, &PdfViewerWidget::searchResultsChanged, this, [this, viewer](int cur, int tot) {
        if (viewer == currentViewer()) {
            if (m_findBar) m_findBar->setMatchCount(cur, tot);
        }
    });
    connect(viewer, &PdfViewerWidget::searchProgressChanged, this, [this, viewer](int searched, int total) {
        if (viewer == currentViewer()) {
            if (m_findBar) m_findBar->setSearchingProgress(searched, total);
        }
    });
    connect(viewer, &PdfViewerWidget::searchFinished, this, [this, viewer](bool trunc) {
        if (viewer == currentViewer()) {
            if (m_findBar) m_findBar->finishSearch(trunc);
        }
    });
    connect(viewer, &PdfViewerWidget::redactionModeChanged, this, [this, viewer](bool enabled) {
        if (viewer == currentViewer()) {
            onRedactionModeChanged(enabled);
        }
    });
    connect(viewer, &PdfViewerWidget::inkDrawingModeChanged, this, [this, viewer](bool enabled) {
        if (viewer == currentViewer() && m_drawInkAction) {
            m_drawInkAction->setChecked(enabled);
        }
    });
    connect(viewer, &PdfViewerWidget::redactionMarksChanged, this, [this, viewer]() {
        if (viewer == currentViewer()) {
            onRedactionMarksChanged();
        }
    });
    connect(viewer, &PdfViewerWidget::cropModeChanged, this, [this, viewer](bool enabled) {
        if (viewer == currentViewer()) {
            onCropModeChanged(enabled);
        }
    });
    connect(viewer, &PdfViewerWidget::cropPendingChanged, this, [this, viewer](bool hasPending) {
        if (viewer == currentViewer()) {
            onCropPendingChanged(hasPending);
        }
    });
    connect(viewer, &QObject::destroyed, this, [this, viewer]() {
        m_viewerSigImpactState.erase(viewer);
    });
    connect(&viewer->editLog(), &pdf::EditLog::dirtyChanged, this, [this, viewer](bool dirty) {
        if (viewer == currentViewer()) {
            onEditLogDirtyChanged(dirty);
        }
        if (dirty) {
            maybeShowSignedEditInfoBar(viewer);
        } else {
            auto it = m_viewerSigImpactState.find(viewer);
            if (it != m_viewerSigImpactState.end()) {
                it->second.firstEditBannerVisible = false;
            }
            if (viewer == currentViewer()) {
                syncSignedEditInfoBarForCurrentViewer();
            }
        }
        int idx = m_docTabs ? m_docTabs->indexOf(viewer) : -1;
        if (idx >= 0) {
            QString title = QFileInfo(viewer->currentFilePath()).fileName();
            if (title.isEmpty()) title = tr("Untitled");
            if (dirty) {
                m_docTabs->setTabText(idx, title + QStringLiteral(" *"));
            } else {
                m_docTabs->setTabText(idx, title);
            }
        }
    });
    connect(viewer, &PdfViewerWidget::selectionChanged, this, [this]() {
        auto* v = currentViewer();
        const bool canMarkup = (v && v->hasSelection());
        if (m_highlightAction) m_highlightAction->setEnabled(canMarkup);
        if (m_underlineAction) m_underlineAction->setEnabled(canMarkup);
        if (m_strikeOutAction) m_strikeOutAction->setEnabled(canMarkup);
        if (m_squigglyAction) m_squigglyAction->setEnabled(canMarkup);
        updateStickyNoteAction();
    });
    connect(viewer, &PdfViewerWidget::signatureReportChanged, this, [this, viewer]() {
        if (viewer == currentViewer()) {
            onSignatureReportChanged();
        }
    });
    connect(viewer, &PdfViewerWidget::signatureMetadataReady, this,
            [this, viewer](int signatureCount, uint32_t docMdpPermission) {
                if (viewer->editLog().isDirty() && signatureCount > 0) {
                    maybeShowSignedEditInfoBar(viewer);
                }
                if (viewer == currentViewer()) {
                    onSignatureMetadataReady(signatureCount, docMdpPermission);
                }
            });
    connect(viewer, &PdfViewerWidget::signatureVerificationProgress, this,
            [this, viewer](int completed, int total) {
                if (viewer == currentViewer()) {
                    onSignatureVerificationProgress(completed, total);
                }
            });
}

void MainWindow::setupActions() {
    // Menu Bar
    QMenu* fileMenu = menuBar()->addMenu(tr("&File"));
    QAction* newTabAction = fileMenu->addAction(tr("&New Tab"), this, &MainWindow::addNewTab);
    newTabAction->setShortcut(QKeySequence::AddTab);

    QAction* openAction = fileMenu->addAction(tr("&Open PDF..."), this, &MainWindow::openFileDialog);
    openAction->setShortcut(QKeySequence::Open);

    QAction* openNewTabAction = fileMenu->addAction(tr("Open in &New Tab..."), this, &MainWindow::openFileInNewTabDialog);
    openNewTabAction->setShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_O));

    m_recentFilesMenu = fileMenu->addMenu(tr("Open &Recent"));

    fileMenu->addSeparator();
    m_saveAction = fileMenu->addAction(tr("&Save"), this, &MainWindow::saveDocument);
    m_saveAction->setShortcut(QKeySequence::Save);
    m_saveAction->setEnabled(false);

    m_saveAsAction = fileMenu->addAction(tr("Save &As..."), this, &MainWindow::saveDocumentAs);
    m_saveAsAction->setShortcut(QKeySequence::SaveAs);

    fileMenu->addSeparator();
    QAction* printAction = fileMenu->addAction(tr("&Print..."), this, &MainWindow::printDocument);
    printAction->setShortcut(QKeySequence::Print);

    QAction* exportPdfAction = fileMenu->addAction(tr("&Export as PDF..."), this, &MainWindow::exportAsPdf);
    exportPdfAction->setShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_P));

    fileMenu->addAction(tr("Export &Flattened PDF..."), this, &MainWindow::exportFlattenedPdfAction);

    m_organizePagesAction = fileMenu->addAction(tr("&Organize Pages..."), this, &MainWindow::organizePages);
    m_organizePagesAction->setEnabled(false);
    m_splitPdfAction = fileMenu->addAction(tr("&Split PDF…"), this, &MainWindow::splitPdf);
    m_splitPdfAction->setEnabled(false);

    fileMenu->addSeparator();
    QAction* closeAction = fileMenu->addAction(tr("&Close Tab"), this, &MainWindow::closeCurrentTab);
    closeAction->setShortcut(QKeySequence::Close);

    fileMenu->addSeparator();
    QAction* exitAction = fileMenu->addAction(tr("E&xit"), this, &QWidget::close);
    exitAction->setShortcut(QKeySequence::Quit);

    QMenu* editMenu = menuBar()->addMenu(tr("&Edit"));
    m_undoAction = editMenu->addAction(tr("&Undo"), this, &MainWindow::undoEdit);
    m_undoAction->setShortcut(QKeySequence::Undo);

    m_redoAction = editMenu->addAction(tr("&Redo"), this, &MainWindow::redoEdit);
    m_redoAction->setShortcut(QKeySequence::Redo);

    editMenu->addSeparator();

    m_highlightAction = editMenu->addAction(tr("&Highlight Selection"), this, &MainWindow::highlightSelection);
    m_highlightAction->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_H));
    m_highlightAction->setEnabled(false);

    m_underlineAction = editMenu->addAction(tr("&Underline Selection"), this, &MainWindow::underlineSelection);
    m_underlineAction->setShortcut(QKeySequence::Underline);
    m_underlineAction->setEnabled(false);

    m_strikeOutAction = editMenu->addAction(tr("&Strikeout Selection"), this, &MainWindow::strikeOutSelection);
    m_strikeOutAction->setShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_S));
    m_strikeOutAction->setEnabled(false);

    m_squigglyAction = editMenu->addAction(tr("S&quiggly Selection"), this, &MainWindow::squigglySelection);
    m_squigglyAction->setEnabled(false);

    m_addNoteAction = editMenu->addAction(tr("Add &Sticky Note..."), this, &MainWindow::addStickyNote);
    m_addNoteAction->setObjectName(QStringLiteral("addStickyNoteAction"));
    m_addNoteAction->setShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_N));
    m_addNoteAction->setEnabled(false);

    m_addRectangleAction = editMenu->addAction(tr("Add &Rectangle"), this, &MainWindow::addRectangle);
    m_addRectangleAction->setObjectName(QStringLiteral("addRectangleAction"));
    m_addRectangleAction->setEnabled(false);

    m_addCircleAction = editMenu->addAction(tr("Add &Circle"), this, &MainWindow::addCircle);
    m_addCircleAction->setObjectName(QStringLiteral("addCircleAction"));
    m_addCircleAction->setEnabled(false);

    m_drawInkAction = editMenu->addAction(tr("Draw &Ink"), this, &MainWindow::toggleInkDrawing);
    m_drawInkAction->setObjectName(QStringLiteral("drawInkAction"));
    m_drawInkAction->setCheckable(true);
    m_drawInkAction->setEnabled(false);

    m_addFreeTextAction = editMenu->addAction(tr("Add &Text Box..."), this, &MainWindow::addFreeText);
    m_addFreeTextAction->setObjectName(QStringLiteral("addFreeTextAction"));
    m_addFreeTextAction->setEnabled(false);

    m_addStampAction = editMenu->addAction(tr("Add &Stamp..."), this, &MainWindow::addStamp);
    m_addStampAction->setObjectName(QStringLiteral("addStampAction"));
    m_addStampAction->setEnabled(false);

    m_addAttachmentAction = editMenu->addAction(tr("Attach &File..."), this, &MainWindow::addFileAttachment);
    m_addAttachmentAction->setObjectName(QStringLiteral("addAttachmentAction"));
    m_addAttachmentAction->setEnabled(false);

    editMenu->addSeparator();
    m_rotatePageCwAction = editMenu->addAction(
        tr("Rotate Page &Clockwise (Persistent)"), this, &MainWindow::rotateCurrentPageClockwise);
    m_rotatePageCwAction->setObjectName(QStringLiteral("rotatePageCwAction"));
    m_rotatePageCwAction->setShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_Right));
    m_rotatePageCwAction->setEnabled(false);

    m_rotatePageCcwAction = editMenu->addAction(
        tr("Rotate Page Counter-C&lockwise (Persistent)"), this, &MainWindow::rotateCurrentPageCounterClockwise);
    m_rotatePageCcwAction->setObjectName(QStringLiteral("rotatePageCcwAction"));
    m_rotatePageCcwAction->setShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_Left));
    m_rotatePageCcwAction->setEnabled(false);

    m_cropPageAction = editMenu->addAction(
        tr("Cr&op Page..."), this, &MainWindow::toggleCropMode);
    m_cropPageAction->setObjectName(QStringLiteral("cropPageAction"));
    m_cropPageAction->setCheckable(true);
    m_cropPageAction->setShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_C));
    m_cropPageAction->setToolTip(
        tr("Crop the current page box (changes the visible box only; content outside remains in the file and is not removed)."));
    m_cropPageAction->setEnabled(false);

    m_resetPageCropAction = editMenu->addAction(
        tr("Reset Page Cro&p"), this, &MainWindow::resetCurrentPageCrop);
    m_resetPageCropAction->setObjectName(QStringLiteral("resetPageCropAction"));
    m_resetPageCropAction->setShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_0));
    m_resetPageCropAction->setToolTip(
        tr("Reset the current page CropBox to its MediaBox."));
    m_resetPageCropAction->setEnabled(false);

    m_applyCropAction = new QAction(tr("&Apply Crop"), this);
    m_applyCropAction->setObjectName(QStringLiteral("applyCropAction"));
    m_applyCropAction->setToolTip(
        tr("Apply crop rectangle (changes the visible box only; content outside stays in the file)."));
    m_applyCropAction->setEnabled(false);
    connect(m_applyCropAction, &QAction::triggered, this, &MainWindow::applyPendingCrop);

    m_cancelCropAction = new QAction(tr("Cancel Crop"), this);
    m_cancelCropAction->setObjectName(QStringLiteral("cancelCropAction"));
    m_cancelCropAction->setEnabled(false);
    connect(m_cancelCropAction, &QAction::triggered, this, &MainWindow::cancelCropMode);

    editMenu->addSeparator();
    QAction* copyAction = editMenu->addAction(tr("&Copy"), this, [this]() {
        if (auto* v = currentViewer()) {
            v->copySelection();
        }
    });
    copyAction->setShortcut(QKeySequence::Copy);
    copyAction->setEnabled(false);

    QAction* findAction = editMenu->addAction(tr("&Find..."), this, &MainWindow::showFindBar);
    findAction->setShortcut(QKeySequence::Find);
    QAction* findNextAction = editMenu->addAction(tr("Find &Next"), this, [this]() {
        if (auto* v = currentViewer()) v->findNext();
    });
    findNextAction->setShortcut(QKeySequence(Qt::Key_F3));
    QAction* findPreviousAction = editMenu->addAction(tr("Find &Previous"), this, [this]() {
        if (auto* v = currentViewer()) v->findPrevious();
    });
    findPreviousAction->setShortcut(QKeySequence(Qt::SHIFT | Qt::Key_F3));

    editMenu->addSeparator();
    m_redactToggleAction = editMenu->addAction(tr("&Redact Mode"), this, &MainWindow::toggleRedactionMode);
    m_redactToggleAction->setCheckable(true);
    m_redactToggleAction->setShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_R));
    m_markSelectionRedactAction = editMenu->addAction(tr("Mark &Selection for Redaction"), this, &MainWindow::markSelectionForRedaction);
    m_clearRedactionsAction = editMenu->addAction(tr("Clear Redaction &Marks"), this, &MainWindow::clearRedactionMarks);
    m_applyRedactionsAction = editMenu->addAction(tr("&Apply and Save Redacted Copy..."), this, &MainWindow::applyAndSaveRedactions);

    QMenu* viewMenu = menuBar()->addMenu(tr("&View"));
    m_toggleSidebarAction = viewMenu->addAction(tr("&Sidebar"), this, [this]() {
        if (m_sidebarDock) m_sidebarDock->setVisible(!m_sidebarDock->isVisible());
    });
    m_toggleSidebarAction->setShortcut(QKeySequence(Qt::Key_F4));

    m_verifySignaturesAction = viewMenu->addAction(tr("&Verify Signatures"));
    m_verifySignaturesAction->setObjectName(QStringLiteral("verifySignaturesAction"));
    m_verifySignaturesAction->setCheckable(true);
    m_verifySignaturesAction->setChecked(m_verifySignaturesEnabled);
    m_verifySignaturesAction->setToolTip(tr("Verify digital signatures offline when opening PDF documents"));
    connect(m_verifySignaturesAction, &QAction::toggled, this, &MainWindow::setSignatureVerificationEnabled);

    m_colorMenu = viewMenu->addMenu(tr("&Color Mode"));
    auto* colorGroup = new QActionGroup(this);
    colorGroup->setExclusive(true);

    struct ColorEntry { ColorMode mode; const char* text; const char* shortcut; };
    const ColorEntry colorEntries[] = {
        {ColorMode::Normal,       QT_TR_NOOP("&Normal (Light)"),         ""},
        {ColorMode::Inverted,     QT_TR_NOOP("&Dark Mode / Invert"),     "Ctrl+I"},
        {ColorMode::Sepia,        QT_TR_NOOP("&Sepia (Warm Reading)"),   "Ctrl+Alt+S"},
        {ColorMode::HighContrast, QT_TR_NOOP("&High Contrast"),          "Ctrl+Alt+H"},
    };

    for (const auto& e : colorEntries) {
        QAction* a = m_colorMenu->addAction(tr(e.text));
        a->setCheckable(true);
        if (e.shortcut && e.shortcut[0] != '\0') {
            a->setShortcut(QKeySequence(QString::fromLatin1(e.shortcut)));
        }
        a->setChecked(e.mode == m_colorMode);
        colorGroup->addAction(a);
        m_colorModeActions[static_cast<int>(e.mode)] = a;
        const ColorMode mode = e.mode;
        connect(a, &QAction::triggered, this, [this, mode]() { setColorMode(mode); });
    }
    m_darkModeAction = m_colorModeActions[static_cast<int>(ColorMode::Inverted)];

    viewMenu->addSeparator();
    {
        struct ModeEntry { layout::ViewMode mode; const char* text; int key; };
        const ModeEntry entries[] = {
            {layout::ViewMode::Continuous,    QT_TR_NOOP("&Continuous"),                 Qt::Key_1},
            {layout::ViewMode::SinglePage,    QT_TR_NOOP("Single &Page"),                Qt::Key_2},
            {layout::ViewMode::TwoPage,       QT_TR_NOOP("&Two Pages"),                  Qt::Key_3},
            {layout::ViewMode::TwoPageCover,  QT_TR_NOOP("Two Pages with Co&ver Page"),  Qt::Key_4},
        };
        auto* group = new QActionGroup(this);
        group->setExclusive(true);
        for (const auto& e : entries) {
            QAction* a = viewMenu->addAction(tr(e.text));
            a->setCheckable(true);
            a->setShortcut(QKeySequence(Qt::CTRL | static_cast<Qt::Key>(e.key)));
            a->setChecked(e.mode == m_viewMode);
            group->addAction(a);
            m_viewModeActions[static_cast<int>(e.mode)] = a;
            const layout::ViewMode mode = e.mode;
            connect(a, &QAction::triggered, this, [this, mode]() { setViewMode(mode); });
        }
    }
    viewMenu->addSeparator();
    {
        QAction* fitWidth = viewMenu->addAction(tr("Fit &Width"), this, [this]() {
            if (auto* v = currentViewer()) v->zoomFitWidth();
        });
        fitWidth->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_8));
        QAction* fitPage = viewMenu->addAction(tr("&Fit Page"), this, [this]() {
            if (auto* v = currentViewer()) v->zoomFitPage();
        });
        fitPage->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_9));
    }
    viewMenu->addSeparator();
    {
        QAction* rotateCw = viewMenu->addAction(tr("Rotate &Clockwise"), this, [this]() {
            if (auto* v = currentViewer()) v->rotateClockwise();
        });
        rotateCw->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_R));

        QAction* rotateCcw = viewMenu->addAction(tr("Rotate Counter-&Clockwise"), this, [this]() {
            if (auto* v = currentViewer()) v->rotateCounterClockwise();
        });
        rotateCcw->setShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_R));
    }

    // Tab navigation shortcuts
    auto* nextTabAction = new QAction(this);
    nextTabAction->setShortcut(QKeySequence::NextChild);
    connect(nextTabAction, &QAction::triggered, this, &MainWindow::selectNextTab);
    addAction(nextTabAction);

    auto* prevTabAction = new QAction(this);
    prevTabAction->setShortcut(QKeySequence::PreviousChild);
    connect(prevTabAction, &QAction::triggered, this, &MainWindow::selectPreviousTab);
    addAction(prevTabAction);

    // Toolbar
    QToolBar* toolbar = addToolBar(tr("Main Toolbar"));
    toolbar->setMovable(false);

    toolbar->addAction(openAction);
    QAction* redactBtn = toolbar->addAction(tr("🛡️ Redact"), this, &MainWindow::toggleRedactionMode);
    redactBtn->setCheckable(true);
    redactBtn->setToolTip(tr("Toggle Burn-in Redaction Mode (Ctrl+Alt+R)"));
    QAction* printToolbarAction = toolbar->addAction(tr("\U0001f5b6 Print"), this, &MainWindow::printDocument);
    printToolbarAction->setToolTip(tr("Print Document (Ctrl+P)"));
    toolbar->addSeparator();

    // Page navigation controls
    QAction* prevAction = toolbar->addAction(tr("\u25c0 Prev"), this, [this]() {
        if (auto* v = currentViewer()) v->previousPage();
    });
    prevAction->setShortcut(QKeySequence(Qt::Key_PageUp));

    m_pageStatusLabel = new QLabel(tr(" Page 0 / 0 "), this);
    toolbar->addWidget(m_pageStatusLabel);

    QAction* nextAction = toolbar->addAction(tr("Next \u25b6"), this, [this]() {
        if (auto* v = currentViewer()) v->nextPage();
    });
    nextAction->setShortcut(QKeySequence(Qt::Key_PageDown));

    toolbar->addSeparator();

    // Zoom controls
    QAction* zoomOutAction = toolbar->addAction(tr("Zoom -"), this, [this]() {
        if (auto* v = currentViewer()) v->zoomOut();
    });
    zoomOutAction->setShortcut(QKeySequence::ZoomOut);

    m_zoomStatusLabel = new QLabel(tr(" 100% "), this);
    toolbar->addWidget(m_zoomStatusLabel);

    QAction* zoomInAction = toolbar->addAction(tr("Zoom +"), this, [this]() {
        if (auto* v = currentViewer()) v->zoomIn();
    });
    zoomInAction->setShortcut(QKeySequence::ZoomIn);

    toolbar->addAction(tr("Fit Width"), this, [this]() {
        if (auto* v = currentViewer()) v->zoomFitWidth();
    });
    toolbar->addAction(tr("Fit Page"), this, [this]() {
        if (auto* v = currentViewer()) v->zoomFitPage();
    });
    toolbar->addAction(tr("100%"), this, [this]() {
        if (auto* v = currentViewer()) v->zoomReset();
    });

    toolbar->addSeparator();
    QAction* rotateCwToolbarAction = toolbar->addAction(tr("Rotate CW"), this, [this]() {
        if (auto* v = currentViewer()) v->rotateClockwise();
    });
    rotateCwToolbarAction->setToolTip(tr("Rotate Clockwise (Ctrl+R)"));

    QAction* rotateCcwToolbarAction = toolbar->addAction(tr("Rotate CCW"), this, [this]() {
        if (auto* v = currentViewer()) v->rotateCounterClockwise();
    });
    rotateCcwToolbarAction->setToolTip(tr("Rotate Counter-Clockwise (Ctrl+Shift+R)"));

    // Contextual Redaction Toolbar
    m_redactToolBar = addToolBar(tr("Redaction"));
    m_redactToolBar->setMovable(false);
    m_redactStatusLabel = new QLabel(tr(" Redact Mode: Draw boxes or select text to mark "), this);
    m_redactToolBar->addWidget(m_redactStatusLabel);
    m_redactToolBar->addAction(m_markSelectionRedactAction);
    m_redactToolBar->addAction(m_clearRedactionsAction);
    m_redactToolBar->addSeparator();
    m_redactToolBar->addAction(m_applyRedactionsAction);
    m_redactToolBar->hide();

    // Contextual Crop Toolbar
    m_cropToolBar = addToolBar(tr("Page Crop"));
    m_cropToolBar->setObjectName(QStringLiteral("cropToolBar"));
    m_cropToolBar->setMovable(false);
    m_cropStatusLabel = new QLabel(
        tr(" Crop Mode: Drag rectangle to crop (visible box only; content outside stays in file and is not removed) "),
        this);
    m_cropToolBar->addWidget(m_cropStatusLabel);
    m_cropToolBar->addAction(m_applyCropAction);
    m_cropToolBar->addAction(m_cancelCropAction);
    m_cropToolBar->addSeparator();
    m_cropToolBar->addAction(m_resetPageCropAction);
    m_cropToolBar->hide();

    toolbar->addSeparator();
    auto* themeButton = new QToolButton(toolbar);
    themeButton->setText(tr("🌙 Theme"));
    themeButton->setToolTip(tr("Color Mode / Reading Themes (Ctrl+I to toggle Dark Mode)"));
    if (m_colorMenu) {
        themeButton->setMenu(m_colorMenu);
        themeButton->setPopupMode(QToolButton::MenuButtonPopup);
    }
    connect(themeButton, &QToolButton::clicked, this, [this]() {
        if (m_colorMode == ColorMode::Normal) {
            setColorMode(ColorMode::Inverted);
        } else {
            setColorMode(ColorMode::Normal);
        }
    });
    toolbar->addWidget(themeButton);
}

void MainWindow::setColorMode(ColorMode mode) {
    m_colorMode = mode;
    m_darkMode = (m_colorMode == ColorMode::Inverted || m_colorMode == ColorMode::HighContrast);
    const int idx = static_cast<int>(mode);
    if (idx >= 0 && idx < 4 && m_colorModeActions[idx] && !m_colorModeActions[idx]->isChecked()) {
        m_colorModeActions[idx]->setChecked(true);
    }
    QSettings settings = makeAppSettings();
    settings.setValue(QStringLiteral("colorMode"), static_cast<int>(m_colorMode));
    settings.setValue(QStringLiteral("darkMode"), m_darkMode);

    for (int i = 0; i < tabCount(); ++i) {
        if (auto* v = viewerAt(i)) {
            v->setColorMode(mode);
        }
    }
    if (m_signaturesPanel) {
        m_signaturesPanel->setColorMode(mode);
    }
    applySignedEditInfoBarStyle();
    if (m_signatureStatusButton && m_signatureStatusButton->isVisible()) {
        updateSignatureUiFromReport(m_lastDisplayedSignatureReport,
                                    m_lastSignatureProgressActive,
                                    m_lastSignatureProgressCompleted,
                                    m_lastSignatureProgressTotal);
    }
}

void MainWindow::setDarkMode(bool enabled) {
    setColorMode(enabled ? ColorMode::Inverted : ColorMode::Normal);
}

void MainWindow::setViewMode(layout::ViewMode mode) {
    m_viewMode = mode;
    const int idx = static_cast<int>(mode);
    if (idx >= 0 && idx < 4 && m_viewModeActions[idx] && !m_viewModeActions[idx]->isChecked()) {
        m_viewModeActions[idx]->setChecked(true);
    }
    QSettings settings = makeAppSettings();
    settings.setValue(QStringLiteral("viewMode"), idx);
    for (int i = 0; i < tabCount(); ++i) {
        if (auto* v = viewerAt(i)) {
            v->setViewMode(mode);
        }
    }
}

void MainWindow::saveReadingPosition(PdfViewerWidget* viewer) {
    if (!viewer || !viewer->isDocumentOpen() || viewer->currentFilePath().isEmpty()) {
        return;
    }
    const QString filePath = viewer->currentFilePath();
    const QString key = readingPositionKey(filePath);
    if (key.isEmpty()) {
        return;
    }

    int savedPage = viewer->currentPage();
    double fractionX = 0.0;
    double fractionY = 0.0;
    viewer->getReadingPosition(savedPage, fractionX, fractionY);

    const QString fingerprint = documentFingerprint(filePath);

    QSettings settings = makeAppSettings();
    settings.beginGroup(QStringLiteral("readingHistory/") + key);
    settings.setValue(QStringLiteral("filePath"), filePath);
    settings.setValue(QStringLiteral("page"), savedPage);
    settings.setValue(QStringLiteral("zoom"), viewer->currentZoom());
    settings.setValue(QStringLiteral("pageFractionX"), fractionX);
    settings.setValue(QStringLiteral("pageFractionY"), fractionY);
    // Scroll offsets are only meaningful in the continuous layout; other view modes restore by page.
    const bool continuous = viewer->viewMode() == layout::ViewMode::Continuous;
    settings.setValue(QStringLiteral("scrollX"), static_cast<qlonglong>(continuous ? viewer->currentDocScrollX() : 0));
    settings.setValue(QStringLiteral("scrollY"), static_cast<qlonglong>(continuous ? viewer->currentDocScrollY() : 0));
    if (!fingerprint.isEmpty()) {
        settings.setValue(QStringLiteral("fingerprint"), fingerprint);
    }
    settings.setValue(QStringLiteral("timestamp"), QDateTime::currentSecsSinceEpoch());
    settings.endGroup();

    if (!fingerprint.isEmpty()) {
        settings.setValue(QStringLiteral("readingHistoryByFingerprint/") + fingerprint, key);
    }
}

void MainWindow::restoreReadingPosition(PdfViewerWidget* viewer, const QString& filePath) {
    if (!viewer || filePath.isEmpty()) {
        return;
    }
    const QString key = readingPositionKey(filePath);
    if (key.isEmpty()) {
        return;
    }
    QSettings settings = makeAppSettings();
    QString group = QStringLiteral("readingHistory/") + key;

    // If path-based entry doesn't exist, try fingerprint-based lookup (e.g. moved or renamed file)
    if (!settings.contains(group + QStringLiteral("/page"))) {
        const QString fingerprint = documentFingerprint(filePath);
        if (!fingerprint.isEmpty()) {
            const QString fpKey = QStringLiteral("readingHistoryByFingerprint/") + fingerprint;
            if (settings.contains(fpKey)) {
                const QString mappedKey = settings.value(fpKey).toString();
                if (!mappedKey.isEmpty() && settings.contains(QStringLiteral("readingHistory/") + mappedKey + QStringLiteral("/page"))) {
                    group = QStringLiteral("readingHistory/") + mappedKey;
                    // Associate current key so subsequent lookups hit path key directly
                    settings.setValue(QStringLiteral("readingHistoryByFingerprint/") + fingerprint, key);
                }
            }
        }
    }

    if (!settings.contains(group + QStringLiteral("/page"))) {
        return;
    }

    settings.beginGroup(group);
    int savedPage = settings.value(QStringLiteral("page"), 0).toInt();
    double savedZoom = settings.value(QStringLiteral("zoom"), viewer->currentZoom()).toDouble();
    const bool hasFraction = settings.contains(QStringLiteral("pageFractionY"));
    double fractionX = settings.value(QStringLiteral("pageFractionX"), 0.0).toDouble();
    double fractionY = settings.value(QStringLiteral("pageFractionY"), 0.0).toDouble();
    int64_t scrollX = settings.value(QStringLiteral("scrollX"), 0).toLongLong();
    int64_t scrollY = settings.value(QStringLiteral("scrollY"), 0).toLongLong();
    settings.endGroup();

    if (hasFraction) {
        viewer->restoreReadingPosition(savedPage, savedZoom, fractionX, fractionY, scrollX, scrollY);
    } else {
        viewer->restoreReadingPosition(savedPage, savedZoom, scrollX, scrollY);
    }
}

void MainWindow::clearReadingHistory() {
    QSettings settings = makeAppSettings();
    settings.remove(QStringLiteral("readingHistory"));
    settings.remove(QStringLiteral("readingHistoryByFingerprint"));
}

PdfViewerWidget* MainWindow::currentViewer() const {
    if (m_docTabs && m_docTabs->currentIndex() >= 0) {
        if (auto* v = qobject_cast<PdfViewerWidget*>(m_docTabs->currentWidget())) {
            return v;
        }
    }
    return m_viewer;
}

PdfViewerWidget* MainWindow::viewerAt(int index) const {
    if (m_docTabs && index >= 0 && index < m_docTabs->count()) {
        return qobject_cast<PdfViewerWidget*>(m_docTabs->widget(index));
    }
    return nullptr;
}

int MainWindow::tabCount() const noexcept {
    return m_docTabs ? m_docTabs->count() : 0;
}

void MainWindow::showFindBar() {
    if (auto* v = currentViewer()) {
        if (v->isDocumentOpen() && m_findBar) {
            m_findBar->focusSearch();
        }
    }
}

bool MainWindow::openFile(const QString& filePath, bool inNewTab) {
    if (filePath.isEmpty()) {
        return false;
    }
    if (inNewTab) {
        openFileInNewTab(filePath);
        return true;
    }
    auto* viewer = currentViewer();
    if (!viewer) {
        viewer = createViewerTab();
    }
    if (viewer->isSaveInProgress() || viewer->isEditInProgress()) {
        return false;
    }
    if (viewer->editLog().isDirty()) {
        QString name = QFileInfo(viewer->currentFilePath()).fileName();
        if (name.isEmpty()) name = tr("Untitled");
        const auto result = QMessageBox::question(
            this, tr("Unsaved Changes"),
            tr("The document \"%1\" has unsaved edits.\nDo you want to save before opening another document?").arg(name),
            QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Save);
        if (result == QMessageBox::Save) {
            if (!saveViewerWithConfirmation(viewer)) return false;
        } else if (result == QMessageBox::Discard) {
            viewer->closeDocument();
        } else {
            return false;
        }
    }
    viewer->openDocumentAsync(filePath);
    return true;
}

int MainWindow::openFileInNewTab(const QString& filePath) {
    if (filePath.isEmpty()) {
        return -1;
    }
    const QString title = QFileInfo(filePath).fileName();
    auto* viewer = createViewerTab(title);
    const int newIndex = m_docTabs->indexOf(viewer);
    m_docTabs->setCurrentIndex(newIndex);
    viewer->openDocumentAsync(filePath);
    return newIndex;
}

int MainWindow::addNewTab() {
    auto* viewer = createViewerTab(tr("Untitled"));
    const int newIndex = m_docTabs->indexOf(viewer);
    m_docTabs->setCurrentIndex(newIndex);
    return newIndex;
}

void MainWindow::closeCurrentTab() {
    if (m_docTabs) {
        closeTab(m_docTabs->currentIndex());
    }
}

void MainWindow::closeTab(int index) {
    if (isWorkerBusy()) {
        return;
    }
    if (!m_docTabs || index < 0 || index >= m_docTabs->count()) {
        return;
    }
    auto* viewer = qobject_cast<PdfViewerWidget*>(m_docTabs->widget(index));
    if (viewer && (viewer->isSaveInProgress() || viewer->isEditInProgress() || !confirmDirtyDocument(viewer))) {
        return;
    }
    if (viewer) {
        saveReadingPosition(viewer);
    }
    if (m_docTabs->count() > 1) {
        if (viewer) {
            viewer->closeDocument();
        }
        m_docTabs->removeTab(index);
        if (viewer) {
            viewer->deleteLater();
        }
    } else {
        // Last remaining tab: keep it as empty/untitled
        m_docTabs->setTabText(0, tr("Untitled"));
        m_docTabs->setTabToolTip(0, QString());
        if (viewer) {
            viewer->closeDocument();
        }
        onCurrentTabChanged(0);
    }
}

void MainWindow::selectNextTab() {
    if (m_docTabs && m_docTabs->count() > 1) {
        m_docTabs->setCurrentIndex((m_docTabs->currentIndex() + 1) % m_docTabs->count());
    }
}

void MainWindow::selectPreviousTab() {
    if (m_docTabs && m_docTabs->count() > 1) {
        m_docTabs->setCurrentIndex((m_docTabs->currentIndex() - 1 + m_docTabs->count()) % m_docTabs->count());
    }
}

void MainWindow::onCurrentTabChanged(int index) {
    if (index < 0 || !m_docTabs) {
        updateStickyNoteAction();
        onEditLogDirtyChanged(false);
        updateOrganizePagesAction();
        return;
    }
    if (m_viewer && m_viewer->isDocumentOpen()) {
        saveReadingPosition(m_viewer);
    }
    m_viewer = qobject_cast<PdfViewerWidget*>(m_docTabs->widget(index));
    if (!m_viewer) {
        updateStickyNoteAction();
        onEditLogDirtyChanged(false);
        updateOrganizePagesAction();
        return;
    }
    onEditLogDirtyChanged(m_viewer->editLog().isDirty());
    updateOrganizePagesAction();

    if (m_thumbnailWidget) {
        m_thumbnailWidget->setViewer(m_viewer);
    }
    if (m_searchResultsWidget) {
        m_searchResultsWidget->setViewer(m_viewer);
    }

    if (m_viewer->isDocumentOpen()) {
        const QString fileName = QFileInfo(m_viewer->currentFilePath()).fileName();
        setWindowTitle(tr("%1 - PDF Reader").arg(fileName.isEmpty() ? m_docTabs->tabText(index) : fileName));
        if (m_pageStatusLabel) {
            onPageChanged(m_viewer->currentPage() + 1, m_viewer->pageCount());
        }
        if (m_zoomStatusLabel) {
            onZoomChanged(m_viewer->currentZoom());
        }
        if (m_thumbnailWidget) {
            m_thumbnailWidget->setDocument(m_viewer->pageCount(), m_viewer->pageLabels());
            m_thumbnailWidget->setCurrentPage(m_viewer->currentPage());
        }
        onOutlineReady(m_viewer->outline());
        onRedactionModeChanged(m_viewer->isRedactionMode());
        onRedactionMarksChanged();
        onCropModeChanged(m_viewer->isCropMode());
        onCropPendingChanged(m_viewer->hasPendingCrop());
    } else {
        setWindowTitle(tr("PDF Reader - Linux Prototype"));
        if (m_pageStatusLabel) {
            m_pageStatusLabel->setText(tr(" Page 0 / 0 "));
        }
        if (m_zoomStatusLabel) {
            m_zoomStatusLabel->setText(tr(" 100% "));
        }
        if (m_thumbnailWidget) {
            m_thumbnailWidget->clearDocument();
        }
        if (m_outlineModel) {
            m_outlineModel->clear();
        }
        if (m_outlineEmptyLabel) {
            m_outlineEmptyLabel->setText(tr("No bookmarks in document"));
        }
        if (m_sidebarStack && m_outlineEmptyLabel) {
            m_sidebarStack->setCurrentWidget(m_outlineEmptyLabel);
        }
    }

    const bool canMarkup = (m_viewer && m_viewer->hasSelection());
    if (m_highlightAction) m_highlightAction->setEnabled(canMarkup);
    if (m_underlineAction) m_underlineAction->setEnabled(canMarkup);
    if (m_strikeOutAction) m_strikeOutAction->setEnabled(canMarkup);
    if (m_squigglyAction) m_squigglyAction->setEnabled(canMarkup);
    updateStickyNoteAction();

    if (m_findBar && m_findBar->isVisible()) {
        m_findBar->clear();
        m_viewer->clearSearch();
    }
    onSignatureReportChanged();
    syncSignedEditInfoBarForCurrentViewer();
}

void MainWindow::loadRecentFiles() {
    QSettings settings = makeAppSettings();
    m_recentFiles = settings.value(QStringLiteral("recentFiles")).toStringList();
    m_recentFiles.erase(std::remove_if(m_recentFiles.begin(), m_recentFiles.end(),
        [](const QString& path) {
            return path.isEmpty() || !QFileInfo::exists(path);
        }), m_recentFiles.end());
    updateRecentFilesMenu();
}

void MainWindow::addRecentFile(const QString& filePath) {
    if (filePath.isEmpty() || !QFileInfo::exists(filePath)) {
        return;
    }
    QString canonical = QFileInfo(filePath).canonicalFilePath();
    if (canonical.isEmpty()) {
        canonical = QDir::cleanPath(filePath);
    }
    m_recentFiles.removeAll(canonical);
    m_recentFiles.prepend(canonical);
    while (m_recentFiles.size() > MAX_RECENT_FILES) {
        m_recentFiles.removeLast();
    }
    QSettings settings = makeAppSettings();
    settings.setValue(QStringLiteral("recentFiles"), m_recentFiles);
    updateRecentFilesMenu();
}

void MainWindow::clearRecentFiles() {
    m_recentFiles.clear();
    QSettings settings = makeAppSettings();
    settings.setValue(QStringLiteral("recentFiles"), m_recentFiles);
    updateRecentFilesMenu();
}

void MainWindow::updateRecentFilesMenu() {
    if (!m_recentFilesMenu) {
        return;
    }
    m_recentFilesMenu->clear();
    if (m_recentFiles.isEmpty()) {
        auto* emptyAction = m_recentFilesMenu->addAction(tr("No Recent Files"));
        emptyAction->setEnabled(false);
        return;
    }

    for (int i = 0; i < m_recentFiles.size(); ++i) {
        const QString& path = m_recentFiles[i];
        QString text = tr("&%1 %2").arg(i + 1).arg(QFileInfo(path).fileName());
        auto* action = m_recentFilesMenu->addAction(text, this, [this, path]() {
            openFile(path);
        });
        action->setToolTip(path);
        action->setData(path);
    }

    m_recentFilesMenu->addSeparator();
    m_recentFilesMenu->addAction(tr("&Clear Recent Files"), this, &MainWindow::clearRecentFiles);
}

void MainWindow::onLoadingChanged(bool loading, const QString& fileName) {
    if (m_passwordDialog) {
        auto* dialog = static_cast<PasswordDialog*>(m_passwordDialog.data());
        dialog->setDismissible(!loading);
        if (m_passwordInput) {
            m_passwordInput->setEnabled(!loading);
        }
        if (auto* buttons = dialog->findChild<QDialogButtonBox*>()) {
            if (auto* cancel = buttons->button(QDialogButtonBox::Cancel)) {
                cancel->setEnabled(!loading);
            }
            if (auto* open = buttons->button(QDialogButtonBox::Ok)) {
                open->setEnabled(!loading);
            }
        }
    }
    if (loading) {
        statusBar()->showMessage(tr("Opening '%1'…").arg(fileName));
        setCursor(Qt::BusyCursor);
    } else {
        unsetCursor();
    }
}

void MainWindow::openFileDialog() {
    QString file = QFileDialog::getOpenFileName(
        this,
        tr("Open PDF Document"),
        QString(),
        tr("PDF Files (*.pdf)")
    );

    if (!file.isEmpty()) {
        openFile(file);
    }
}

void MainWindow::openFileInNewTabDialog() {
    QString file = QFileDialog::getOpenFileName(
        this,
        tr("Open PDF in New Tab"),
        QString(),
        tr("PDF Files (*.pdf)")
    );

    if (!file.isEmpty()) {
        openFile(file, true);
    }
}

bool MainWindow::exportDocumentToPdf(const QString& outputPath, int fromPage, int toPage) {
    auto* viewer = currentViewer();
    if (!viewer || !viewer->isDocumentOpen() || viewer->pageCount() <= 0) {
        return false;
    }
    if (outputPath.isEmpty()) {
        return false;
    }

    const int totalPages = viewer->pageCount();
    const int start = (fromPage >= 0) ? std::clamp(fromPage, 0, totalPages - 1) : 0;
    const int end = (toPage >= 0) ? std::clamp(toPage, start, totalPages - 1) : (totalPages - 1);

    QSaveFile out(outputPath);
    if (!out.open(QIODevice::WriteOnly)) {
        return false;
    }

    if (start == 0 && end == totalPages - 1 && !viewer->currentFilePath().isEmpty()) {
        // Whole document: copy the original bytes. This is lossless (outlines, forms, metadata,
        // encryption) and avoids pushing the entire file through the IPC channel.
        const QString source = viewer->currentFilePath();
        if (QFileInfo(source).canonicalFilePath() == QFileInfo(outputPath).canonicalFilePath()) {
            return false;
        }
        QFile in(source);
        if (!in.open(QIODevice::ReadOnly)) {
            return false;
        }
        while (!in.atEnd()) {
            const QByteArray chunk = in.read(1 << 20);
            if (chunk.isEmpty() || out.write(chunk) != chunk.size()) {
                return false;
            }
        }
    } else {
        // Page subset: PDFium copies the selected pages into a new document in the sandboxed worker.
        // The worker cannot write to user-chosen paths (Landlock), so the bytes come back over IPC.
        const QByteArray pdfBytes = viewer->extractPagesPdf(start, end);
        if (pdfBytes.isEmpty() || out.write(pdfBytes) != pdfBytes.size()) {
            return false;
        }
    }
    return out.commit();
}

bool MainWindow::exportFlattenedPdf(const QString& outputPath, int fromPage, int toPage) {
    auto* viewer = currentViewer();
    if (!viewer || !viewer->isDocumentOpen() || viewer->pageCount() <= 0) {
        return false;
    }
    if (outputPath.isEmpty()) {
        return false;
    }

    const int totalPages = viewer->pageCount();
    const int start = (fromPage >= 0) ? std::clamp(fromPage, 0, totalPages - 1) : 0;
    const int end = (toPage >= 0) ? std::clamp(toPage, start, totalPages - 1) : (totalPages - 1);

    QSaveFile out(outputPath);
    if (!out.open(QIODevice::WriteOnly)) {
        return false;
    }

    const QByteArray pdfBytes = viewer->exportFlattenedPagesPdf(start, end);
    if (pdfBytes.isEmpty() || out.write(pdfBytes) != pdfBytes.size()) {
        return false;
    }
    return out.commit();
}

void MainWindow::printDocument() {
    auto* viewer = currentViewer();
    if (!viewer || !viewer->isDocumentOpen() || viewer->pageCount() <= 0) {
        return;
    }

    QPrinter printer(QPrinter::HighResolution);
    printer.setDocName(QFileInfo(viewer->currentFilePath()).fileName());
    printer.setFromTo(1, viewer->pageCount());

    QPrintDialog dialog(&printer, this);
    dialog.setWindowTitle(tr("Print Document"));
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    int fromPage = 0;
    int toPage = viewer->pageCount() - 1;
    if (printer.printRange() == QPrinter::PageRange) {
        fromPage = std::clamp(printer.fromPage() - 1, 0, viewer->pageCount() - 1);
        toPage = std::clamp(printer.toPage() - 1, fromPage, viewer->pageCount() - 1);
    } else if (printer.printRange() == QPrinter::CurrentPage) {
        fromPage = viewer->currentPage();
        toPage = viewer->currentPage();
    }

    const int numPages = toPage - fromPage + 1;
    QProgressDialog progress(tr("Printing document..."), tr("Cancel"), 0, numPages, this);
    progress.setWindowModality(Qt::WindowModal);
    progress.setMinimumDuration(200);

    QPainter painter;
    if (!painter.begin(&printer)) {
        statusBar()->showMessage(tr("Printing failed: Could not initialize printer."), 5000);
        return;
    }

    int step = 0;
    for (int p = fromPage; p <= toPage; ++p) {
        progress.setValue(step++);
        progress.setLabelText(tr("Printing page %1 of %2...").arg(p + 1).arg(viewer->pageCount()));
        QCoreApplication::processEvents();
        if (progress.wasCanceled()) {
            break;
        }

        if (p > fromPage) {
            printer.newPage();
        }

        QImage pageImg = viewer->renderPageForPrint(p, 1.0, 2.0);
        if (pageImg.isNull()) {
            continue;
        }

        const QRect targetRect = printer.pageLayout().paintRectPixels(printer.resolution());
        QImage scaled = pageImg.scaled(targetRect.size(), Qt::KeepAspectRatio, Qt::SmoothTransformation);
        int x = targetRect.left() + (targetRect.width() - scaled.width()) / 2;
        int y = targetRect.top() + (targetRect.height() - scaled.height()) / 2;
        painter.drawImage(x, y, scaled);
    }
    painter.end();
    if (progress.wasCanceled()) {
        statusBar()->showMessage(tr("Printing canceled."), 3000);
        return;
    }
    progress.setValue(numPages);
    statusBar()->showMessage(tr("Document printed successfully."), 4000);
}

void MainWindow::exportAsPdf() {
    auto* viewer = currentViewer();
    if (!viewer || !viewer->isDocumentOpen() || viewer->pageCount() <= 0) {
        return;
    }

    QString defaultName = QFileInfo(viewer->currentFilePath()).completeBaseName() + QStringLiteral("_export.pdf");
    QString savePath = QFileDialog::getSaveFileName(
        this,
        tr("Export as PDF"),
        defaultName,
        tr("PDF Files (*.pdf)")
    );

    if (savePath.isEmpty()) {
        return;
    }

    if (!savePath.endsWith(QStringLiteral(".pdf"), Qt::CaseInsensitive)) {
        savePath += QStringLiteral(".pdf");
    }

    statusBar()->showMessage(tr("Exporting to '%1'…").arg(QFileInfo(savePath).fileName()));
    bool ok = exportDocumentToPdf(savePath);
    if (ok) {
        statusBar()->showMessage(tr("Successfully exported PDF to '%1'").arg(savePath), 5000);
    } else {
        statusBar()->showMessage(tr("Export failed."), 5000);
    }
}

void MainWindow::exportFlattenedPdfAction() {
    auto* viewer = currentViewer();
    if (!viewer || !viewer->isDocumentOpen() || viewer->pageCount() <= 0) {
        return;
    }

    const SignatureImpactSummary sigSummary = buildSignatureImpactSummary(viewer, /*ensureMetadata=*/true);
    if (sigSummary.signatureCount > 0) {
        const SignatureImpactAdvice advice =
            adviseSignatureImpact(SignatureOperationKind::ExportFlattened, sigSummary, qtSignatureImpactTranslate);
        if (advice.confirmationRequired &&
            promptSignatureImpact(SignatureOperationKind::ExportFlattened, advice) != ImpactDialogChoice::Confirm) {
            return;
        }
    }

    QString defaultName = QFileInfo(viewer->currentFilePath()).completeBaseName() + QStringLiteral("_flattened.pdf");
    QString savePath = promptSaveFilePath(
        tr("Export Flattened PDF"),
        defaultName,
        tr("PDF Files (*.pdf)")
    );

    if (savePath.isEmpty()) {
        return;
    }

    if (!savePath.endsWith(QStringLiteral(".pdf"), Qt::CaseInsensitive)) {
        savePath += QStringLiteral(".pdf");
    }

    statusBar()->showMessage(tr("Exporting flattened PDF to '%1'…").arg(QFileInfo(savePath).fileName()));
    bool ok = exportFlattenedPdf(savePath);
    if (ok) {
        statusBar()->showMessage(tr("Successfully exported flattened PDF to '%1'").arg(savePath), 5000);
    } else {
        statusBar()->showMessage(tr("Export failed."), 5000);
    }
}

void MainWindow::onDocumentLoaded(const QString& title, int totalPages) {
    auto* senderViewer = qobject_cast<PdfViewerWidget*>(sender());
    if (!senderViewer) {
        senderViewer = currentViewer();
    }

    // Update tab title and tooltip for this viewer
    if (m_docTabs && senderViewer) {
        int idx = m_docTabs->indexOf(senderViewer);
        if (idx >= 0) {
            m_docTabs->setTabText(idx, title);
            m_docTabs->setTabToolTip(idx, senderViewer->currentFilePath());
        }
    }

    // Record into recent files & restore reading position
    if (senderViewer && !senderViewer->currentFilePath().isEmpty()) {
        addRecentFile(senderViewer->currentFilePath());
        restoreReadingPosition(senderViewer, senderViewer->currentFilePath());
    }

    if (senderViewer) {
        auto it = m_viewerSigImpactState.find(senderViewer);
        if (it != m_viewerSigImpactState.end() &&
            it->second.firstEditBannerShownSessionId != senderViewer->documentSessionId()) {
            it->second.firstEditBannerVisible = false;
            it->second.firstEditBannerText.clear();
        }
    }

    if (senderViewer == currentViewer()) {
#ifdef PDF_WORKER_TEST_HOOKS
        m_signatureReportOverrideForTesting.reset();
#endif
        syncSignedEditInfoBarForCurrentViewer();
        updateStickyNoteAction();
        updateOrganizePagesAction();
        closePasswordDialog();
        if (m_findBar) {
            m_findBar->clear();
            m_findBar->hide();
        }
        if (m_outlineModel) {
            m_outlineModel->clear();
        }
        if (m_outlineEmptyLabel) {
            m_outlineEmptyLabel->setText(tr("Loading bookmarks…"));
        }
        if (m_sidebarStack && m_outlineEmptyLabel) {
            m_sidebarStack->setCurrentWidget(m_outlineEmptyLabel);
        }
        if (m_thumbnailWidget) {
            m_thumbnailWidget->setDocument(totalPages, senderViewer->pageLabels());
            m_thumbnailWidget->setCurrentPage(senderViewer->currentPage());
        }
        if (m_pageStatusLabel) {
            onPageChanged(senderViewer->currentPage() + 1, totalPages);
        }
        if (m_zoomStatusLabel) {
            onZoomChanged(senderViewer->currentZoom());
        }
        setWindowTitle(tr("%1 - PDF Reader").arg(title));
        statusBar()->showMessage(tr("Loaded '%1' (%2 pages)").arg(title).arg(totalPages));
    }
}

void MainWindow::onPageChanged(int currentPage, int totalPages) {
    if (totalPages > 0) {
        if (m_pageStatusLabel) {
            m_pageStatusLabel->setText(tr(" Page %1 / %2 ").arg(currentPage).arg(totalPages));
        }
        const int zeroBasedPage = currentPage - 1;
        if (m_thumbnailWidget) {
            m_thumbnailWidget->setCurrentPage(zeroBasedPage);
        }
        if (m_outlineModel && m_outlineModel->rowCount() > 0 && m_outlineView) {
            auto* item = findBestOutlineItem(m_outlineModel->invisibleRootItem(), zeroBasedPage);
            if (item) {
                m_outlineView->blockSignals(true);
                m_outlineView->setCurrentIndex(item->index());
                m_outlineView->blockSignals(false);
            }
        }
    } else {
        if (m_pageStatusLabel) {
            m_pageStatusLabel->setText(tr(" Page 0 / 0 "));
        }
        setWindowTitle(tr("PDF Reader - Linux Prototype"));
        if (m_thumbnailWidget) {
            m_thumbnailWidget->clearDocument();
        }
    }
}

void MainWindow::onZoomChanged(double zoomRatio) {
    if (m_zoomStatusLabel) {
        int percentage = static_cast<int>(std::round(zoomRatio * 100.0));
        m_zoomStatusLabel->setText(tr(" %1% ").arg(percentage));
    }
}

void MainWindow::onLoadError(const QString& errorMessage) {
    updateStickyNoteAction();
    if (m_passwordDialog) {
        return;
    }
    statusBar()->showMessage(errorMessage, 6000);
}

void MainWindow::updateStickyNoteAction() {
    const auto* viewer = (m_docTabs && m_docTabs->currentIndex() >= 0)
        ? qobject_cast<PdfViewerWidget*>(m_docTabs->currentWidget())
        : nullptr;
    const bool open = (viewer && viewer->isDocumentOpen());
    if (m_addNoteAction) {
        m_addNoteAction->setEnabled(open);
    }
    if (m_addRectangleAction) {
        m_addRectangleAction->setEnabled(open);
    }
    if (m_addCircleAction) {
        m_addCircleAction->setEnabled(open);
    }
    if (m_drawInkAction) {
        m_drawInkAction->setEnabled(open);
        m_drawInkAction->setChecked(viewer && viewer->isInkDrawingMode());
    }
    if (m_addFreeTextAction) {
        m_addFreeTextAction->setEnabled(open);
    }
    if (m_addStampAction) {
        m_addStampAction->setEnabled(open);
    }
    if (m_addAttachmentAction) {
        m_addAttachmentAction->setEnabled(open);
    }
    if (m_rotatePageCwAction) {
        m_rotatePageCwAction->setEnabled(open);
    }
    if (m_rotatePageCcwAction) {
        m_rotatePageCcwAction->setEnabled(open);
    }
    if (m_cropPageAction) {
        m_cropPageAction->setEnabled(open);
        m_cropPageAction->setChecked(viewer && viewer->isCropMode());
    }
    if (m_resetPageCropAction) {
        m_resetPageCropAction->setEnabled(open);
    }
    if (!open) {
        onCropModeChanged(false);
        onCropPendingChanged(false);
    }
}

void MainWindow::onDocumentOpenFailed(const QString& filePath, pdf::DocumentError error) {
    if (error == pdf::DocumentError::PasswordRequired || error == pdf::DocumentError::BadPassword) {
        showPasswordDialog(filePath, error == pdf::DocumentError::BadPassword);
    } else {
        closePasswordDialog();
    }
}

void MainWindow::showPasswordDialog(const QString& filePath, bool incorrectPassword) {
    if (!m_passwordDialog || m_passwordFilePath != filePath) {
        closePasswordDialog();
        auto* dialog = new PasswordDialog(this);
        dialog->setObjectName(QStringLiteral("passwordDialog"));
        dialog->setWindowTitle(tr("Password Required"));
        dialog->setModal(true);
        dialog->setAttribute(Qt::WA_DeleteOnClose);

        auto* prompt = new QLabel(tr("Enter the password for this PDF:"), dialog);
        m_passwordInput = new QLineEdit(dialog);
        m_passwordInput->setObjectName(QStringLiteral("passwordInput"));
        m_passwordInput->setEchoMode(QLineEdit::Password);
        m_passwordWarning = new QLabel(dialog);
        m_passwordWarning->setObjectName(QStringLiteral("passwordWarning"));
        m_passwordWarning->setStyleSheet(QStringLiteral("color: #b00020;"));
        m_passwordWarning->setVisible(false);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, dialog);
        buttons->button(QDialogButtonBox::Ok)->setText(tr("Open"));

        auto* layout = new QVBoxLayout(dialog);
        layout->addWidget(prompt);
        layout->addWidget(m_passwordInput);
        layout->addWidget(m_passwordWarning);
        layout->addWidget(buttons);

        connect(buttons, &QDialogButtonBox::accepted, dialog, [this]() {
            const QString password = m_passwordInput->text();
            m_passwordInput->clear();
            m_passwordWarning->clear();
            m_passwordWarning->hide();
            if (auto* v = currentViewer()) {
                v->openDocumentAsync(m_passwordFilePath, password);
            }
        });
        connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
        connect(dialog, &QDialog::finished, this, [this]() {
            m_passwordDialog = nullptr;
            m_passwordInput = nullptr;
            m_passwordWarning = nullptr;
            m_passwordFilePath.clear();
        });

        m_passwordDialog = dialog;
        m_passwordFilePath = filePath;
    }

    m_passwordWarning->setText(incorrectPassword ? tr("Incorrect password") : QString());
    m_passwordWarning->setVisible(incorrectPassword);
    m_passwordInput->clear();
    m_passwordInput->setEnabled(true);
    m_passwordDialog->show();
    m_passwordInput->setFocus();
}

void MainWindow::closePasswordDialog() {
    if (m_passwordDialog) {
        static_cast<PasswordDialog*>(m_passwordDialog.data())->setDismissible(true);
        m_passwordDialog->reject();
    }
}

void MainWindow::onOutlineReady(const std::vector<pdf::OutlineItem>& outline) {
    if (!m_outlineModel || !m_outlineEmptyLabel || !m_sidebarStack || !m_outlineView || !m_sidebarTabs) {
        return;
    }
    m_outlineModel->clear();
    if (outline.empty()) {
        m_outlineEmptyLabel->setText(tr("No bookmarks in document"));
        m_sidebarStack->setCurrentWidget(m_outlineEmptyLabel);
        return;
    }

    addOutlineItemsRecursive(m_outlineModel->invisibleRootItem(), outline);
    m_sidebarStack->setCurrentWidget(m_outlineView);
    if (m_sidebarTabs->currentWidget() != m_thumbnailWidget) {
        m_sidebarTabs->setCurrentWidget(m_sidebarStack);
    }
    m_outlineView->expandToDepth(0);
    if (auto* v = currentViewer()) {
        if (v->pageCount() > 0) {
            onPageChanged(v->currentPage() + 1, v->pageCount());
        }
    }
    if (!m_sidebarUserHidden && m_sidebarDock) {
        m_sidebarDock->show();
    }
}

void MainWindow::onOutlineItemClicked(const QModelIndex& index) {
    if (!index.isValid()) {
        return;
    }
    auto* v = currentViewer();
    if (!v) {
        return;
    }
    int pageIndex = index.data(Qt::UserRole).toInt();
    if (pageIndex >= 0 && pageIndex < v->pageCount()) {
        if (index.data(Qt::UserRole + 2).toBool()) {
            v->goToPage(pageIndex, index.data(Qt::UserRole + 1).toDouble());
        } else {
            v->goToPage(pageIndex);
        }
        m_outlineView->setCurrentIndex(index);
        v->setFocus();
    }
}

void MainWindow::toggleRedactionMode() {
    if (auto* v = currentViewer()) {
        v->toggleRedactionMode();
    }
}

void MainWindow::markSelectionForRedaction() {
    if (auto* v = currentViewer()) {
        if (!v->markSelectionForRedaction() && v->hasSelection()) {
            QMessageBox::warning(this, tr("Redaction"),
                                 tr("The text of every selected page could not be loaded, so nothing was marked. "
                                    "Select a smaller range and try again."));
        }
    }
}

void MainWindow::clearRedactionMarks() {
    if (auto* v = currentViewer()) {
        v->clearStagedRedactions();
    }
}

void MainWindow::onRedactionModeChanged(bool enabled) {
    if (m_redactToggleAction) {
        m_redactToggleAction->setChecked(enabled);
    }
    if (m_redactToolBar) {
        m_redactToolBar->setVisible(enabled);
    }
    onRedactionMarksChanged();
}

void MainWindow::rotateCurrentPageClockwise() {
    auto* v = currentViewer();
    if (!v || !v->isDocumentOpen()) {
        return;
    }
    v->rotatePageClockwise();
}

void MainWindow::rotateCurrentPageCounterClockwise() {
    auto* v = currentViewer();
    if (!v || !v->isDocumentOpen()) {
        return;
    }
    v->rotatePageCounterClockwise();
}

void MainWindow::toggleCropMode() {
    auto* v = currentViewer();
    if (!v || !v->isDocumentOpen()) {
        if (m_cropPageAction) {
            m_cropPageAction->setChecked(false);
        }
        return;
    }
    v->toggleCropMode();
    if (m_cropPageAction) {
        m_cropPageAction->setChecked(v->isCropMode());
    }
}

void MainWindow::applyPendingCrop() {
    auto* v = currentViewer();
    if (!v || !v->isDocumentOpen()) {
        return;
    }
    v->applyPendingCrop();
}

void MainWindow::cancelCropMode() {
    auto* v = currentViewer();
    if (v) {
        v->cancelCropMode();
    } else {
        onCropModeChanged(false);
        onCropPendingChanged(false);
    }
}

void MainWindow::resetCurrentPageCrop() {
    auto* v = currentViewer();
    if (!v || !v->isDocumentOpen()) {
        return;
    }
    v->resetPageCrop();
}

void MainWindow::onCropModeChanged(bool enabled) {
    if (m_cropPageAction) {
        m_cropPageAction->setChecked(enabled);
    }
    if (m_cropToolBar) {
        m_cropToolBar->setVisible(enabled);
    }
    if (m_cancelCropAction) {
        m_cancelCropAction->setEnabled(enabled);
    }
    onCropPendingChanged(currentViewer() && currentViewer()->hasPendingCrop());
}

void MainWindow::onCropPendingChanged(bool hasPending) {
    const auto* v = currentViewer();
    const bool active = v && v->isDocumentOpen() && v->isCropMode();
    if (m_applyCropAction) {
        m_applyCropAction->setEnabled(active && hasPending);
    }
    if (m_cropStatusLabel) {
        if (!active) {
            m_cropStatusLabel->setText(
                tr(" Crop Mode: Drag rectangle to crop (visible box only; content outside stays in file and is not removed) "));
        } else if (hasPending) {
            const pdf::PageRect r = v->pendingCropDisplayRect();
            const double w = std::max(0.0, r.right - r.left);
            const double h = std::max(0.0, r.bottom - r.top);
            m_cropStatusLabel->setText(
                tr(" Crop Preview (%1 x %2 pt) - visible box only; content outside stays in file. Click Apply Crop or Esc to cancel. ")
                    .arg(QString::number(w, 'f', 1), QString::number(h, 'f', 1)));
        } else {
            m_cropStatusLabel->setText(
                tr(" Crop Mode: Drag a >= 10 pt rectangle on a page (visible box only; content outside stays in file). "));
        }
    }
}

void MainWindow::onRedactionMarksChanged() {
    auto* v = currentViewer();
    const int count = v ? v->stagedRedactionCount() : 0;
    if (m_redactStatusLabel) {
        if (count == 0) {
            m_redactStatusLabel->setText(tr(" Redact Mode: Click & drag on page, or select text and click 'Mark Selection' "));
        } else {
            m_redactStatusLabel->setText(tr(" Redact Mode: %1 mark%2 staged ").arg(count).arg(count == 1 ? "" : "s"));
        }
    }
    if (m_clearRedactionsAction) {
        m_clearRedactionsAction->setEnabled(count > 0);
    }
    if (m_applyRedactionsAction) {
        m_applyRedactionsAction->setEnabled(count > 0);
    }
}

void MainWindow::applyAndSaveRedactions() {
    auto* viewer = currentViewer();
    if (!viewer || !viewer->isDocumentOpen() || viewer->pageCount() <= 0) {
        return;
    }
    if (!viewer->hasStagedRedactions()) {
        QMessageBox::information(this, tr("Redaction"), tr("No redaction marks have been drawn. Click and drag on pages or use 'Mark Selection' first."));
        return;
    }

    // Confirmation & Warning Dialog (normative guarantees G8, G9, G10 in docs/REDACTION.md).
    // Uses SignatureImpactAdvisor when the document has signatures so wording reflects verified status
    // without ever embedding PDF-derived text.
    const SignatureImpactSummary sigSummary = buildSignatureImpactSummary(viewer, /*ensureMetadata=*/true);
    if (sigSummary.signatureCount > 0) {
        const SignatureImpactAdvice advice =
            adviseSignatureImpact(SignatureOperationKind::Redaction, sigSummary, qtSignatureImpactTranslate);
        if (promptSignatureImpact(SignatureOperationKind::Redaction, advice) != ImpactDialogChoice::Confirm) {
            return;
        }
    } else {
        const QString title = tr("Confirm Burn-in Redaction");
        const QString body = tr(
            "Apply burn-in redactions?\n\n"
            "The entire document (all pages) will be permanently rasterized into image-only pages. "
            "Underlying selectable text, vector graphics, form fields, and metadata will be permanently "
            "removed across all pages. Attachments will be removed.\n\n"
            "A new sanitized PDF will be written to the chosen destination; your original file is never modified.");
        bool confirmed = false;
#ifdef PDF_WORKER_TEST_HOOKS
        if (m_redactionUnsignedPromptForTesting) {
            confirmed = m_redactionUnsignedPromptForTesting(title, body);
        } else
#endif
        {
            QMessageBox warningBox(this);
            warningBox.setIcon(QMessageBox::Warning);
            warningBox.setTextFormat(Qt::PlainText);
            warningBox.setWindowTitle(title);
            warningBox.setAccessibleName(title);
            warningBox.setText(body);
            QPushButton* applyBtn = warningBox.addButton(tr("Apply Redactions"), QMessageBox::AcceptRole);
            applyBtn->setAccessibleName(tr("Apply Redactions"));
            QPushButton* cancelBtn = warningBox.addButton(tr("Cancel"), QMessageBox::RejectRole);
            cancelBtn->setAccessibleName(tr("Cancel"));
            warningBox.setDefaultButton(cancelBtn);
            warningBox.setEscapeButton(cancelBtn);
            warningBox.exec();
            confirmed = (warningBox.clickedButton() == applyBtn);
        }
        if (!confirmed) {
            return;
        }
    }

    const QString sourcePath = viewer->currentFilePath();
    const QFileInfo sourceInfo(sourcePath);

    const QString defaultName = sourceInfo.completeBaseName() + QStringLiteral("_redacted.pdf");
    QString savePath;
    for (;;) {
        savePath = promptSaveFilePath(tr("Save Redacted PDF Copy"), defaultName, tr("PDF Files (*.pdf)"));
        if (savePath.isEmpty()) {
            return;
        }
        if (!savePath.endsWith(QStringLiteral(".pdf"), Qt::CaseInsensitive)) {
            savePath += QStringLiteral(".pdf");
        }
        if (!safety::isSameFile(sourcePath, savePath)) {
            break;
        }
        QMessageBox::warning(this, tr("Choose a Different File"),
                             tr("The redacted copy cannot replace the original document. "
                                "Please choose a different file name or folder."));
    }

    // Collect redactions
    std::vector<pdf::ipc::PageRedactionItem> ipcRedactions;
    for (const auto& [page, rects] : viewer->stagedRedactions()) {
        pdf::ipc::PageRedactionItem item;
        item.pageIndex = page;
        item.rects = rects;
        ipcRedactions.push_back(std::move(item));
    }

    // Everything needed after the wait is captured first: the sync call spins a nested event loop, so
    // the window is disabled and tab/window closing is refused until it returns (closeTab/closeEvent).
    const QPointer<PdfViewerWidget> viewerGuard(viewer);
    const int64_t documentId = viewer->currentDocumentId();

    pdf::ipc::RedactDocumentResponse response;
    {
        WorkerBusyGuard busy(this);
        statusBar()->showMessage(tr("Applying burn-in redaction in sandboxed worker…"));
        QApplication::setOverrideCursor(Qt::WaitCursor);
        response = viewer->renderWorker().redactDocumentSync(documentId, ipcRedactions, 150.0, 1);
        QApplication::restoreOverrideCursor();
    }

    if (!response.success) {
        QMessageBox::critical(this, tr("Redaction Failed"),
                              tr("Failed to apply redactions:\n%1").arg(response.errorMessage));
        statusBar()->showMessage(tr("Redaction failed."), 5000);
        return;
    }

    // All-or-nothing write (see RedactionFileSafety.h): a full disk or I/O error can never leave a
    // truncated or half-written "redacted" PDF at the destination.
    QString writeError;
    if (!safety::writeFileAtomically(savePath, response.pdfBytes, &writeError)) {
        QMessageBox::critical(this, tr("File Error"),
                              tr("Failed to write the complete redacted PDF to:\n%1\n\nError: %2\n\nNothing was saved.")
                                  .arg(savePath, writeError));
        statusBar()->showMessage(tr("Save failed."), 5000);
        return;
    }

    statusBar()->showMessage(tr("Successfully saved redacted copy: %1").arg(savePath), 6000);

    // Summary report dialog (plain text)
    QString summary = tr("Redacted PDF saved successfully.\n\n"
                         "Pages: %1\n"
                         "Signatures removed: %2\n"
                         "Attachments removed: %3")
                          .arg(response.pageCount)
                          .arg(response.sourceSignatureCount)
                          .arg(response.sourceAttachmentCount);
    if (!response.warnings.empty()) {
        QStringList wList;
        for (const auto& w : response.warnings) {
            wList << w;
        }
        summary += tr("\n\nWarnings:\n%1").arg(wList.join(QLatin1Char('\n')));
    }
#ifdef PDF_WORKER_TEST_HOOKS
    if (!m_suppressCompletionDialogsForTesting)
#endif
    {
        QMessageBox infoBox(this);
        infoBox.setIcon(QMessageBox::Information);
        infoBox.setTextFormat(Qt::PlainText);
        infoBox.setWindowTitle(tr("Redaction Complete"));
        infoBox.setText(summary);
        infoBox.setStandardButtons(QMessageBox::Ok);
        infoBox.exec();
    }

    if (viewerGuard) {
        viewerGuard->clearStagedRedactions();
    }
}


void MainWindow::saveDocument() {
    auto* v = currentViewer();
    if (!v || !v->isDocumentOpen()) return;
    if (v->currentFilePath().isEmpty()) {
        saveDocumentAs();
        return;
    }
    saveViewerWithConfirmation(v, /*forceSaveAs=*/false);
}

void MainWindow::saveDocumentAs() {
    auto* v = currentViewer();
    if (!v || !v->isDocumentOpen()) return;
    saveViewerWithConfirmation(v, /*forceSaveAs=*/true);
}

void MainWindow::highlightSelection() {
    auto* v = currentViewer();
    if (v && v->hasSelection()) {
        v->highlightSelection();
    }
}

void MainWindow::underlineSelection() {
    auto* v = currentViewer();
    if (v && v->hasSelection()) {
        v->underlineSelection();
    }
}

void MainWindow::strikeOutSelection() {
    auto* v = currentViewer();
    if (v && v->hasSelection()) {
        v->strikeOutSelection();
    }
}

void MainWindow::squigglySelection() {
    auto* v = currentViewer();
    if (v && v->hasSelection()) {
        v->squigglySelection();
    }
}

namespace {
// Where the toolbar and menu actions put a new note, shape or text box: one inch from the top-left corner of the
// current page (PDF user space, origin bottom-left). PdfViewerWidget::addDefaultAnnotationAt moves it onto the page
// when the page is too small for that.
QPointF defaultAnnotationAnchor(const ui::PdfViewerWidget& viewer, int page) {
    const auto& pl = viewer.layout().getPageLayout(page);
    pdf::PagePoint user;
    if (!pdf::displayToUser(pl.geometry, {72.0, 72.0}, user)) {
        return QPointF();
    }
    return QPointF(user.x, user.y);
}
} // namespace

void MainWindow::addStickyNote() {
    auto* v = currentViewer();
    if (!v || !v->isDocumentOpen()) return;
    bool ok = false;
    const QString text = QInputDialog::getMultiLineText(
        this, tr("Add Sticky Note"), tr("Note text:"), QString(), &ok);
    if (!ok || text.trimmed().isEmpty()) return;

    const int page = v->currentPage();
    const QPointF at = defaultAnnotationAnchor(*v, page);
    v->addDefaultAnnotationAt(page, pdf::AnnotationSubtype::Text, at.x(), at.y(), text);
}

void MainWindow::addRectangle() {
    auto* v = currentViewer();
    if (!v || !v->isDocumentOpen()) return;
    const int page = v->currentPage();
    const QPointF at = defaultAnnotationAnchor(*v, page);
    v->addDefaultAnnotationAt(page, pdf::AnnotationSubtype::Square, at.x(), at.y());
}

void MainWindow::addCircle() {
    auto* v = currentViewer();
    if (!v || !v->isDocumentOpen()) return;
    const int page = v->currentPage();
    const QPointF at = defaultAnnotationAnchor(*v, page);
    v->addDefaultAnnotationAt(page, pdf::AnnotationSubtype::Circle, at.x(), at.y());
}

void MainWindow::toggleInkDrawing() {
    auto* v = currentViewer();
    if (!v || !v->isDocumentOpen()) return;
    v->toggleInkDrawingMode();
    if (m_drawInkAction) {
        m_drawInkAction->setChecked(v->isInkDrawingMode());
    }
}

void MainWindow::addFreeText() {
    auto* v = currentViewer();
    if (!v || !v->isDocumentOpen()) return;
    bool ok = false;
    const QString text = QInputDialog::getMultiLineText(
        this, tr("Add Text Box"), tr("Text:"), QString(), &ok);
    if (!ok || text.trimmed().isEmpty()) return;

    const int page = v->currentPage();
    const QPointF at = defaultAnnotationAnchor(*v, page);
    v->addDefaultAnnotationAt(page, pdf::AnnotationSubtype::FreeText, at.x(), at.y(), text);
}

void MainWindow::addStamp() {
    auto* v = currentViewer();
    if (!v || !v->isDocumentOpen()) return;
    bool ok = false;
    const QString stamp = QInputDialog::getItem(
        this, tr("Add Stamp"), tr("Stamp text:"),
        {QStringLiteral("DRAFT"), QStringLiteral("APPROVED"), QStringLiteral("CONFIDENTIAL"),
         QStringLiteral("REJECTED"), QStringLiteral("FINAL")},
        0, true, &ok);
    if (!ok || stamp.trimmed().isEmpty()) return;

    const int page = v->currentPage();
    const QPointF at = defaultAnnotationAnchor(*v, page);
    v->addDefaultAnnotationAt(page, pdf::AnnotationSubtype::Stamp, at.x(), at.y(), stamp);
}

void MainWindow::addFileAttachment() {
    auto* v = currentViewer();
    if (!v || !v->isDocumentOpen()) return;
    const QString filePath = QFileDialog::getOpenFileName(
        this, tr("Select File to Attach"), QString(), tr("All Files (*.*)"));
    if (filePath.isEmpty()) return;

    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) return;
    const QByteArray data = file.read(pdf::kMaxAnnotationAttachmentBytes + 1);

    const int page = v->currentPage();
    const QPointF at = defaultAnnotationAnchor(*v, page);
    v->addFileAttachmentAnnotation(page, at.x(), at.y(), QFileInfo(filePath).fileName(), data);
}

void MainWindow::undoEdit() {
    auto* v = currentViewer();
    if (v) {
        v->undoEdit();
    }
}

void MainWindow::redoEdit() {
    auto* v = currentViewer();
    if (v) {
        v->redoEdit();
    }
}

void MainWindow::onEditLogDirtyChanged(bool dirty) {
    if (m_saveAction) {
        m_saveAction->setEnabled(dirty);
    }
    updateOrganizePagesAction();
}

void MainWindow::updateOrganizePagesAction() {
    auto* v = currentViewer();
    const bool enabled = v && v->isDocumentOpen() &&
                         !v->isSaveInProgress() && !v->isEditInProgress() && !isWorkerBusy();
    if (m_organizePagesAction) {
        m_organizePagesAction->setEnabled(enabled);
    }
    if (m_splitPdfAction) {
        m_splitPdfAction->setEnabled(enabled);
    }
}

bool MainWindow::validateOrganizedOutput(const QString& filePath,
                                         uint64_t expectedBytes,
                                         int expectedPageCount,
                                         QByteArray& outBytes,
                                         QString* error) {
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error) *error = tr("Failed to open organized temporary file for validation.");
        return false;
    }
    outBytes = f.readAll();
    const qsizetype tailStart = std::max<qsizetype>(0, outBytes.size() - 1024);
    const bool hasEofNearEnd = outBytes.indexOf("%%EOF", tailStart) >= 0;
    if (outBytes.size() < 16 || static_cast<uint64_t>(outBytes.size()) != expectedBytes ||
        !outBytes.startsWith("%PDF-") || !hasEofNearEnd) {
        if (error) *error = tr("Organized output failed PDF structure validation.");
        outBytes.clear();
        return false;
    }

    pdf::ipc::WorkerClient verifyClient;
    const auto openRes = verifyClient.openDocumentSync(1, filePath.toStdString());
    verifyClient.closeDocumentSync();
    verifyClient.stop();
    if (openRes.error != pdf::DocumentError::None || openRes.pageCount != expectedPageCount) {
        if (error) *error = tr("Organized output failed re-parse verification in a fresh worker.");
        outBytes.clear();
        return false;
    }
    return true;
}

bool MainWindow::organizeDocumentToFile(const QString& outputPath,
                                        const std::vector<pdf::PageSpec>& specs,
                                        const pdf::OrganizeOptions& options,
                                        OrganizeOutcome* outcome) {
    return organizeDocumentToFile(outputPath, specs, {}, options, outcome);
}

bool MainWindow::organizeDocumentToFile(const QString& outputPath,
                                        const std::vector<pdf::PageSpec>& specs,
                                        const std::vector<QString>& secondaryPaths,
                                        const pdf::OrganizeOptions& options,
                                        OrganizeOutcome* outcome) {
    OrganizeOutcome localOutcome;
    auto finish = [&](bool ok) -> bool {
        if (outcome) {
            *outcome = localOutcome;
        }
        return ok;
    };

    auto* viewer = currentViewer();
    if (!viewer || !viewer->isDocumentOpen() || outputPath.isEmpty() ||
        viewer->isSaveInProgress() || viewer->isEditInProgress() ||
        (isWorkerBusy() && !m_splitPartInProgress)) {
        localOutcome.errorMessage = tr("No document is ready for page organization.");
        return finish(false);
    }

    if (viewer->editLog().isDirty()) {
        localOutcome.status = pdf::OrganizeStatus::InvalidSpec;
        localOutcome.dirtyEditLogRefused = true;
        localOutcome.errorMessage = tr("Unsaved edits must be saved before organizing pages.");
        return finish(false);
    }

    const QString sourcePath = viewer->currentFilePath();
    if (!sourcePath.isEmpty() && safety::isSameFile(sourcePath, outputPath)) {
        localOutcome.status = pdf::OrganizeStatus::InvalidSpec;
        localOutcome.errorMessage = tr("Organized output cannot overwrite the open source document.");
        return finish(false);
    }

    if (secondaryPaths.size() > pdf::kMaxSecondarySources) {
        localOutcome.status = pdf::OrganizeStatus::TooManySources;
        localOutcome.errorMessage = tr("A maximum of 8 secondary PDFs can be used in one organization plan.");
        return finish(false);
    }
    if (specs.empty() || specs.size() > pdf::kMaxOrganizedPages) {
        localOutcome.status = pdf::OrganizeStatus::InvalidSpec;
        localOutcome.errorMessage = tr("An organization plan must contain between 1 and 10,000 pages.");
        return finish(false);
    }

    std::unordered_set<std::string> canonicalSecondaryPaths;
    for (const QString& secondaryPath : secondaryPaths) {
        const QFileInfo secondaryInfo(secondaryPath);
        const QString canonical = secondaryInfo.canonicalFilePath().isEmpty()
            ? secondaryInfo.absoluteFilePath()
            : secondaryInfo.canonicalFilePath();
        const std::string canonicalBytes = canonical.toStdString();
        if (secondaryPath.isEmpty() || !canonicalSecondaryPaths.insert(canonicalBytes).second) {
            localOutcome.status = pdf::OrganizeStatus::SecondaryInvalid;
            localOutcome.errorMessage = tr("A secondary PDF path is empty or duplicates another source.");
            return finish(false);
        }
        if ((!sourcePath.isEmpty() && safety::isSameFile(sourcePath, secondaryPath)) ||
            safety::isSameFile(secondaryPath, outputPath)) {
            localOutcome.status = pdf::OrganizeStatus::InvalidSpec;
            localOutcome.errorMessage = tr("The open document cannot also be a secondary source, and input PDFs cannot be overwritten.");
            return finish(false);
        }
    }
    for (const auto& spec : specs) {
        if (spec.sourceId < 0 || spec.sourceId > static_cast<int>(secondaryPaths.size())) {
            localOutcome.status = pdf::OrganizeStatus::InvalidSpec;
            localOutcome.errorMessage = tr("The page plan refers to a secondary source that is not available.");
            return finish(false);
        }
    }

    QTemporaryFile tempFile(QDir::tempPath() + QStringLiteral("/pdf_org_XXXXXX.pdf"));
    if (!tempFile.open()) {
        localOutcome.status = pdf::OrganizeStatus::SaveFailed;
        localOutcome.errorMessage = tr("Failed to create temporary file for page organization.");
        return finish(false);
    }

#ifdef _WIN32
    const int dupFd = ::_dup(tempFile.handle());
#else
    const int dupFd = ::fcntl(tempFile.handle(), F_DUPFD_CLOEXEC, 0);
#endif
    if (dupFd < 0) {
        localOutcome.status = pdf::OrganizeStatus::SaveFailed;
        localOutcome.errorMessage = tr("Failed to duplicate temporary file descriptor.");
        return finish(false);
    }
    ScopedFileDescriptor outputDescriptor(dupFd);

    const int64_t documentId = viewer->currentDocumentId();
    WorkerBusyGuard busy(this);

    ScopedFileDescriptorList secondaryDescriptors;
    uint64_t totalSecondaryBytes = 0;
    for (const QString& secondaryPath : secondaryPaths) {
        const QByteArray encodedPath = QFile::encodeName(QFileInfo(secondaryPath).absoluteFilePath());
#ifdef _WIN32
        ScopedFileDescriptor descriptor(::_open(encodedPath.constData(), _O_RDONLY | _O_BINARY));
#else
        ScopedFileDescriptor descriptor(::open(encodedPath.constData(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK));
#endif
        if (descriptor.get() < 0) {
            localOutcome.status = pdf::OrganizeStatus::SecondaryInvalid;
            localOutcome.errorMessage = tr("Could not open secondary PDF: %1").arg(secondaryPath);
            return finish(false);
        }

#ifdef _WIN32
        struct _stat64i32 secondaryStat {};
        const int statResult = ::_fstat(descriptor.get(), &secondaryStat);
        const bool regularFile = statResult == 0 &&
            (secondaryStat.st_mode & _S_IFMT) == _S_IFREG;
#else
        struct stat secondaryStat {};
        const int statResult = ::fstat(descriptor.get(), &secondaryStat);
        const bool regularFile = statResult == 0 && S_ISREG(secondaryStat.st_mode);
#endif
        if (!regularFile || secondaryStat.st_size < 0) {
            localOutcome.status = pdf::OrganizeStatus::SecondaryInvalid;
            localOutcome.errorMessage = tr("Secondary source is not a regular file: %1").arg(secondaryPath);
            return finish(false);
        }

        const uint64_t fileBytes = static_cast<uint64_t>(secondaryStat.st_size);
        if (fileBytes > pdf::kMaxSecondaryFileBytes) {
            localOutcome.status = pdf::OrganizeStatus::SecondaryTooLarge;
            localOutcome.errorMessage = tr("Each secondary PDF must be 128 MiB or smaller.");
            return finish(false);
        }
        if (fileBytes > pdf::kMaxTotalSecondaryBytes - totalSecondaryBytes) {
            localOutcome.status = pdf::OrganizeStatus::SecondaryTooLarge;
            localOutcome.errorMessage = tr("Secondary PDFs may use at most 256 MiB in total.");
            return finish(false);
        }
        totalSecondaryBytes += fileBytes;

#ifndef _WIN32
        const int descriptorFlags = ::fcntl(descriptor.get(), F_GETFL);
        if (descriptorFlags < 0 ||
            ::fcntl(descriptor.get(), F_SETFL, descriptorFlags & ~O_NONBLOCK) < 0) {
            localOutcome.status = pdf::OrganizeStatus::SecondaryInvalid;
            localOutcome.errorMessage = tr("Could not prepare secondary PDF for safe reading: %1").arg(secondaryPath);
            return finish(false);
        }
#endif
        secondaryDescriptors.add(descriptor.release());
    }

    statusBar()->showMessage(tr("Organizing pages in sandboxed worker…"));
    QApplication::setOverrideCursor(Qt::WaitCursor);
    const int workerOutputFd = outputDescriptor.release();
    std::vector<int> workerSecondaryFds = secondaryDescriptors.release();
    const pdf::ipc::OrganizePagesResponse response =
        viewer->renderWorker().organizePagesSync(documentId, specs, options,
                                                 workerOutputFd, workerSecondaryFds);
    QApplication::restoreOverrideCursor();

    localOutcome.status = response.status;
    localOutcome.bytesWritten = response.bytesWritten;
    localOutcome.danglingOutlineCount = response.danglingOutlineCount;
    localOutcome.danglingLinkCount = response.danglingLinkCount;
    localOutcome.catalogEntriesDropped = response.catalogEntriesDropped;
    localOutcome.secondaryCatalogDropped = response.secondaryCatalogDropped;
    localOutcome.errorMessage = response.errorMessage;

    if (response.status == pdf::OrganizeStatus::WidgetPagesUnsupported) {
        localOutcome.errorMessage = tr("Secondary PDFs containing interactive form widgets cannot be imported.");
    } else if (response.status == pdf::OrganizeStatus::SecondaryEncrypted) {
        localOutcome.errorMessage = tr("Encrypted secondary PDFs are not supported; remove the password first.");
    } else if (response.status == pdf::OrganizeStatus::SecondaryInvalid) {
        localOutcome.errorMessage = tr("A secondary PDF is corrupt or could not be read.");
    } else if (response.status == pdf::OrganizeStatus::SecondaryTooLarge) {
        localOutcome.errorMessage = tr("Secondary PDFs must be at most 128 MiB each and 256 MiB combined.");
    } else if (response.status == pdf::OrganizeStatus::TooManySources) {
        localOutcome.errorMessage = tr("A maximum of 8 secondary PDFs can be used in one organization plan.");
    }

    if (!response.success) {
        statusBar()->showMessage(tr("Page organization failed."), 5000);
        return finish(false);
    }

#ifdef PDF_WORKER_TEST_HOOKS
    if (m_organizeBeforeValidationHookForTesting) {
        m_organizeBeforeValidationHookForTesting();
    }
#endif

    // Validate the worker's output before reading/committing fresh bytes.
    if (!tempFile.flush()) {
        localOutcome.status = pdf::OrganizeStatus::SaveFailed;
        localOutcome.validationFailed = true;
        localOutcome.errorMessage = tr("Failed to flush organized temporary file.");
        return finish(false);
    }

    {
        struct stat tempSt{};
        if (::stat(tempFile.fileName().toLocal8Bit().constData(), &tempSt) == 0) {
            localOutcome.workerTempInode = static_cast<uint64_t>(tempSt.st_ino);
        }
    }

    QByteArray bytes;
    QString valError;
    if (!validateOrganizedOutput(tempFile.fileName(), response.bytesWritten,
                                 static_cast<int>(specs.size()), bytes, &valError)) {
        localOutcome.status = pdf::OrganizeStatus::SaveFailed;
        localOutcome.validationFailed = true;
        localOutcome.errorMessage = valError;
        return finish(false);
    }

    QString writeError;
    if (!safety::writeFileAtomically(outputPath, bytes, &writeError)) {
        localOutcome.status = pdf::OrganizeStatus::SaveFailed;
        localOutcome.errorMessage = writeError;
        return finish(false);
    }

    {
        struct stat outSt{};
        if (::stat(outputPath.toLocal8Bit().constData(), &outSt) == 0) {
            localOutcome.committedInode = static_cast<uint64_t>(outSt.st_ino);
        }
    }

    statusBar()->showMessage(tr("Organized PDF saved to: %1").arg(outputPath), 6000);
    return finish(true);
}

bool MainWindow::runOrganizeWithConsent(const QString& outputPath,
                                        const std::vector<pdf::PageSpec>& specs,
                                        OrganizeOutcome* outcome) {
    return runOrganizeWithConsent(outputPath, specs, {}, outcome);
}

bool MainWindow::runOrganizeWithConsent(const QString& outputPath,
                                        const std::vector<pdf::PageSpec>& specs,
                                        const std::vector<QString>& secondaryPaths,
                                        OrganizeOutcome* outcome) {
    return runOrganizeWithConsentInternal(outputPath, specs, secondaryPaths, {}, outcome, nullptr);
}

bool MainWindow::runOrganizeWithConsentInternal(const QString& outputPath,
                                                const std::vector<pdf::PageSpec>& specs,
                                                const std::vector<QString>& secondaryPaths,
                                                const pdf::OrganizeOptions& initialOptions,
                                                OrganizeOutcome* outcome,
                                                pdf::OrganizeOptions* acceptedOptions,
                                                SignatureOperationKind signatureOperation) {
    pdf::OrganizeOptions opts = initialOptions;
    OrganizeOutcome localOutcome;
    bool ok = organizeDocumentToFile(outputPath, specs, secondaryPaths, opts, &localOutcome);

    auto askConsent = [this, signatureOperation](pdf::OrganizeStatus status) -> bool {
        struct ConsentPromptEnableGuard {
            explicit ConsentPromptEnableGuard(MainWindow* window)
                : target(window), wasEnabled(window->isEnabled()) {
                target->setEnabled(true);
            }
            ~ConsentPromptEnableGuard() { target->setEnabled(wasEnabled); }
            MainWindow* target;
            bool wasEnabled;
        } enablePrompt(this);
#ifdef PDF_WORKER_TEST_HOOKS
        if (m_organizeConsentPromptForTesting) {
            return m_organizeConsentPromptForTesting(status);
        }
#endif
        if (status == pdf::OrganizeStatus::SignedNotAcknowledged) {
            SignatureImpactSummary summary = buildSignatureImpactSummary(currentViewer(), /*ensureMetadata=*/true);
            // The worker's SignedNotAcknowledged refusal is authoritative: consent is never bypassed.
            if (summary.signatureCount <= 0) {
                summary.signatureCount = 1;
            }
            const SignatureImpactAdvice advice =
                adviseSignatureImpact(signatureOperation, summary, qtSignatureImpactTranslate);
            return promptSignatureImpact(signatureOperation, advice) == ImpactDialogChoice::Confirm;
        }
        if (status == pdf::OrganizeStatus::EncryptedNotAcknowledged) {
            return QMessageBox::warning(
                       this,
                       tr("Encryption Removal & Catalog Notice"),
                       tr("This document is encrypted. Organizing pages will remove encryption in the output copy, "
                          "and bookmarks, page labels, and interactive forms will not carry over.\n\nContinue anyway?"),
                       QMessageBox::Yes | QMessageBox::No,
                       QMessageBox::No) == QMessageBox::Yes;
        }
        return false;
    };

    for (int attempt = 0; !ok && attempt < 2; ++attempt) {
        if (localOutcome.status == pdf::OrganizeStatus::SignedNotAcknowledged && !opts.allowInvalidateSignatures) {
            if (!askConsent(localOutcome.status)) {
                break;
            }
            opts.allowInvalidateSignatures = true;
            ok = organizeDocumentToFile(outputPath, specs, secondaryPaths, opts, &localOutcome);
        } else if (localOutcome.status == pdf::OrganizeStatus::EncryptedNotAcknowledged && !opts.allowDecrypt) {
            if (!askConsent(localOutcome.status)) {
                break;
            }
            opts.allowDecrypt = true;
            ok = organizeDocumentToFile(outputPath, specs, secondaryPaths, opts, &localOutcome);
        } else {
            break;
        }
    }

    if (outcome) {
        *outcome = localOutcome;
    }
    if (acceptedOptions) {
        *acceptedOptions = opts;
    }
    return ok;
}

bool MainWindow::splitDocumentToFiles(const QString& outputDirectory,
                                     const QString& baseName,
                                     const std::vector<PageSplitPlan::Part>& parts,
                                     const pdf::OrganizeOptions& options,
                                     SplitOutcome* outcome) {
    SplitOutcome localOutcome;
    auto finish = [&](bool ok) -> bool {
        localOutcome.success = ok;
        if (ok) {
            localOutcome.status = pdf::OrganizeStatus::Ok;
        }
        if (outcome) {
            *outcome = localOutcome;
        }
        return ok;
    };

    auto* viewer = currentViewer();
    if (!viewer || !viewer->isDocumentOpen() || viewer->pageCount() <= 0 ||
        viewer->isSaveInProgress() || viewer->isEditInProgress() || isWorkerBusy()) {
        localOutcome.status = pdf::OrganizeStatus::InvalidSpec;
        localOutcome.errorMessage = tr("No document is ready to split.");
        return finish(false);
    }
    if (viewer->editLog().isDirty()) {
        localOutcome.status = pdf::OrganizeStatus::InvalidSpec;
        localOutcome.errorMessage = tr("Save or discard unsaved edits before splitting this document.");
        return finish(false);
    }
    if (parts.empty() || parts.size() > PageSplitPlan::kMaxParts) {
        localOutcome.status = pdf::OrganizeStatus::InvalidSpec;
        localOutcome.errorMessage = tr("A split must contain between 1 and 500 parts.");
        return finish(false);
    }

    const QFileInfo directoryInfo(outputDirectory.trimmed());
    if (outputDirectory.trimmed().isEmpty() || !directoryInfo.exists() ||
        !directoryInfo.isDir() || !directoryInfo.isWritable()) {
        localOutcome.status = pdf::OrganizeStatus::SaveFailed;
        localOutcome.errorMessage = tr("Choose an existing writable output folder.");
        return finish(false);
    }
    const QString absoluteDirectory = directoryInfo.absoluteFilePath();
    const QByteArray baseBytes = baseName.toUtf8();
    std::vector<QString> targetPaths;
    targetPaths.reserve(parts.size());
    for (size_t i = 0; i < parts.size(); ++i) {
        const auto& part = parts[i];
        if (part.firstPage < 0 || part.lastPage < part.firstPage || part.lastPage >= viewer->pageCount()) {
            localOutcome.status = pdf::OrganizeStatus::InvalidSpec;
            localOutcome.errorMessage = tr("Part %1 contains a page outside the source document.").arg(i + 1);
            return finish(false);
        }
        const std::string name = PageSplitPlan::fileName(
            std::string(baseBytes.constData(), static_cast<size_t>(baseBytes.size())),
            parts.size(), i + 1, part);
        if (name.empty()) {
            localOutcome.status = pdf::OrganizeStatus::InvalidSpec;
            localOutcome.errorMessage = tr("The split plan contains an invalid output name.");
            return finish(false);
        }
        const QString fileName = QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size()));
        targetPaths.push_back(QDir(absoluteDirectory).filePath(fileName));
    }

    // Check the whole target set before starting any worker request or creating any file.
    for (const QString& targetPath : targetPaths) {
        const QFileInfo targetInfo(targetPath);
        if (targetInfo.exists() || targetInfo.isSymLink()) {
            localOutcome.conflictingPaths.push_back(targetPath);
        }
    }
    if (!localOutcome.conflictingPaths.isEmpty()) {
        localOutcome.status = pdf::OrganizeStatus::InvalidSpec;
        localOutcome.errorMessage = tr("These output files already exist; nothing was created:\n%1")
                                        .arg(localOutcome.conflictingPaths.join(QLatin1Char('\n')));
        return finish(false);
    }

    WorkerBusyGuard busy(this);
    QTemporaryDir stagingDirectory(QDir(absoluteDirectory).filePath(QStringLiteral(".pdf_split_XXXXXX")));
    if (!stagingDirectory.isValid()) {
        localOutcome.status = pdf::OrganizeStatus::SaveFailed;
        localOutcome.errorMessage = tr("Could not create a private staging folder in the output directory.");
        return finish(false);
    }
    stagingDirectory.setAutoRemove(true);

    pdf::OrganizeOptions acceptedOptions = options;
    std::vector<QString> createdPaths;
    createdPaths.reserve(parts.size());
    auto rollback = [&]() {
        QStringList cleanupFailures;
        for (auto it = createdPaths.rbegin(); it != createdPaths.rend(); ++it) {
            if (!QFile::remove(*it) && QFileInfo::exists(*it)) {
                cleanupFailures.push_back(*it);
            }
        }
        localOutcome.outputPaths.clear();
        localOutcome.partsWritten = 0;
        localOutcome.totalPages = 0;
        localOutcome.danglingOutlineCount = 0;
        localOutcome.danglingLinkCount = 0;
        localOutcome.catalogEntriesDropped = false;
        if (!cleanupFailures.isEmpty()) {
            localOutcome.errorMessage += tr("\nRollback could not remove:\n%1")
                                             .arg(cleanupFailures.join(QLatin1Char('\n')));
        }
    };

    for (size_t i = 0; i < parts.size(); ++i) {
        const QString& targetPath = targetPaths[i];
        if (QFileInfo::exists(targetPath) || QFileInfo(targetPath).isSymLink()) {
            localOutcome.failedPartIndex = static_cast<int>(i + 1);
            localOutcome.status = pdf::OrganizeStatus::InvalidSpec;
            localOutcome.errorMessage = tr("Part %1 target already exists; refusing to overwrite: %2")
                                            .arg(i + 1).arg(targetPath);
            rollback();
            return finish(false);
        }

        const auto& part = parts[i];
        std::vector<pdf::PageSpec> specs;
        specs.reserve(static_cast<size_t>(part.pageCount()));
        for (int page = part.firstPage; page <= part.lastPage; ++page) {
            specs.push_back(pdf::PageSpec{page, 0, 0});
        }
        const QString stagingPath = QDir(stagingDirectory.path())
                                        .filePath(QStringLiteral("part_%1.pdf").arg(i + 1, 3, 10, QLatin1Char('0')));
        OrganizeOutcome partOutcome;
        bool partOk = false;
        {
            SplitPartPermissionGuard allowNestedPart(this);
            if (i == 0) {
                partOk = runOrganizeWithConsentInternal(stagingPath, specs, {}, options,
                                                        &partOutcome, &acceptedOptions,
                                                        SignatureOperationKind::Split);
            } else {
                partOk = organizeDocumentToFile(stagingPath, specs, acceptedOptions, &partOutcome);
            }
        }
        if (!partOk) {
            localOutcome.failedPartIndex = static_cast<int>(i + 1);
            localOutcome.status = partOutcome.status;
            const QString reason = partOutcome.errorMessage.isEmpty()
                ? tr("The organize operation failed.")
                : partOutcome.errorMessage;
            localOutcome.errorMessage = tr("Part %1 (pages %2–%3) failed: %4")
                                            .arg(i + 1).arg(part.firstPage + 1)
                                            .arg(part.lastPage + 1).arg(reason);
            rollback();
            return finish(false);
        }

        QString publishError;
        SplitLinker injectedLinker;
#ifdef PDF_WORKER_TEST_HOOKS
        if (m_splitBeforePublishHookForTesting) {
            m_splitBeforePublishHookForTesting(static_cast<int>(i + 1), targetPath);
        }
        injectedLinker = m_splitHardLinkerForTesting;
#endif
        if (!publishStagedFileWithoutReplace(stagingPath, targetPath, injectedLinker, &publishError)) {
            localOutcome.failedPartIndex = static_cast<int>(i + 1);
            localOutcome.status = pdf::OrganizeStatus::SaveFailed;
            localOutcome.errorMessage = tr("Part %1 was written, but its output could not be published without replacing an existing path: %2\n%3")
                                            .arg(i + 1).arg(targetPath, publishError);
            rollback();
            return finish(false);
        }

        createdPaths.push_back(targetPath);
        localOutcome.outputPaths.push_back(targetPath);
        if (!QFile::remove(stagingPath)) {
            localOutcome.failedPartIndex = static_cast<int>(i + 1);
            localOutcome.status = pdf::OrganizeStatus::SaveFailed;
            localOutcome.errorMessage = tr("Part %1 was published, but its staging copy could not be removed: %2")
                                            .arg(i + 1).arg(stagingPath);
            rollback();
            return finish(false);
        }
        ++localOutcome.partsWritten;
        localOutcome.totalPages += part.pageCount();
        localOutcome.danglingOutlineCount += partOutcome.danglingOutlineCount;
        localOutcome.danglingLinkCount += partOutcome.danglingLinkCount;
        localOutcome.catalogEntriesDropped = localOutcome.catalogEntriesDropped || partOutcome.catalogEntriesDropped;

#ifdef PDF_WORKER_TEST_HOOKS
        if (i + 1 < parts.size() && m_splitBetweenPartsHookForTesting) {
            m_splitBetweenPartsHookForTesting(static_cast<int>(i + 1), targetPaths[i + 1]);
        }
#endif
    }

    return finish(true);
}

void MainWindow::organizePages() {
    auto* viewer = currentViewer();
    if (!viewer || !viewer->isDocumentOpen() ||
        viewer->isSaveInProgress() || viewer->isEditInProgress() || isWorkerBusy()) {
        return;
    }

    if (viewer->editLog().isDirty()) {
        const auto choice = QMessageBox::question(
            this,
            tr("Save Unsaved Edits First"),
            tr("This document has unsaved edits. Because page organization rebuilds from the saved file, "
               "unsaved edits would not appear in the organized output.\n\n"
               "Do you want to save your edits before organizing pages?"),
            QMessageBox::Save | QMessageBox::Cancel,
            QMessageBox::Save);
        if (choice != QMessageBox::Save || !saveViewerWithConfirmation(viewer) ||
            viewer->editLog().isDirty()) {
            return;
        }
    }

    OrganizePagesDialog dialog(viewer, this);
    const SignatureImpactSummary sigSummary = buildSignatureImpactSummary(viewer, /*ensureMetadata=*/true);
    if (sigSummary.signatureCount > 0) {
        const SignatureImpactAdvice advice =
            adviseSignatureImpact(SignatureOperationKind::Organize, sigSummary, qtSignatureImpactTranslate);
        dialog.setSignatureImpactNotice(dialogSignatureNoticeText(advice));
    }
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    const std::vector<pdf::PageSpec> specs = dialog.pageSpecs();
    std::vector<QString> secondaryPaths;
    secondaryPaths.reserve(dialog.plan().secondarySources().size());
    for (const auto& source : dialog.plan().secondarySources()) {
        secondaryPaths.push_back(QString::fromStdString(source.path));
    }

    const QString sourcePath = viewer->currentFilePath();
    const QFileInfo sourceInfo(sourcePath);
    const QString defaultName = sourceInfo.completeBaseName().isEmpty()
        ? QStringLiteral("organized.pdf")
        : sourceInfo.completeBaseName() + QStringLiteral("_organized.pdf");

    QString savePath;
    for (;;) {
        savePath = QFileDialog::getSaveFileName(this, tr("Save Organized PDF"), defaultName, tr("PDF Files (*.pdf)"));
        if (savePath.isEmpty()) {
            return;
        }
        if (!savePath.endsWith(QStringLiteral(".pdf"), Qt::CaseInsensitive)) {
            savePath += QStringLiteral(".pdf");
        }
        bool overwritesInput = !sourcePath.isEmpty() && safety::isSameFile(sourcePath, savePath);
        for (const QString& secondaryPath : secondaryPaths) {
            overwritesInput = overwritesInput || safety::isSameFile(secondaryPath, savePath);
        }
        if (!overwritesInput) {
            break;
        }
        QMessageBox::warning(this, tr("Choose a Different File"),
                             tr("Organizing pages writes a new PDF copy and cannot replace any input PDF."));
    }

    OrganizeOutcome outcome;
    if (!runOrganizeWithConsent(savePath, specs, secondaryPaths, &outcome)) {
        if ((outcome.status == pdf::OrganizeStatus::SignedNotAcknowledged ||
             outcome.status == pdf::OrganizeStatus::EncryptedNotAcknowledged)) {
            return;
        }
        QMessageBox::critical(this, tr("Organize Pages Failed"),
                              tr("Could not organize pages:\n%1").arg(outcome.errorMessage));
        return;
    }

    QString summary = tr("<p><b>Organized PDF saved successfully!</b></p>"
                         "<ul>"
                         "<li><b>Pages written:</b> %1</li>"
                         "<li><b>Dangling bookmarks:</b> %2</li>"
                         "<li><b>Dangling links:</b> %3</li>"
                         "</ul>")
                          .arg(specs.size())
                          .arg(outcome.danglingOutlineCount)
                          .arg(outcome.danglingLinkCount);
    if (outcome.catalogEntriesDropped) {
        summary += tr("<p><b>Warning:</b> Encryption was removed; bookmarks, page labels, and forms were not carried over.</p>");
    }
    if (outcome.secondaryCatalogDropped) {
        summary += tr("<p><b>Warning:</b> Imported bookmarks, page labels, and forms were not carried over.</p>");
    }
    summary += tr("<p><i>Note: PDF page labels are not remapped when pages are reordered or deleted.</i></p>");

    QMessageBox box(QMessageBox::Information, tr("Organize Pages Complete"), summary, QMessageBox::Ok, this);
    QPushButton* openNewTabBtn = box.addButton(tr("Open in New Tab"), QMessageBox::ActionRole);
    box.exec();
    if (box.clickedButton() == openNewTabBtn) {
        openFile(savePath, true);
    }
}

void MainWindow::splitPdf() {
    auto* viewer = currentViewer();
    if (!viewer || !viewer->isDocumentOpen() || viewer->isSaveInProgress() ||
        viewer->isEditInProgress() || isWorkerBusy()) {
        return;
    }
    if (viewer->editLog().isDirty()) {
        QMessageBox::warning(this, tr("Save Edits Before Splitting"),
                             tr("Save or discard unsaved edits before splitting this document."));
        return;
    }

    SplitPagesDialog dialog(viewer->pageCount(), viewer->currentFilePath(), this);
    const SignatureImpactSummary sigSummary = buildSignatureImpactSummary(viewer, /*ensureMetadata=*/true);
    if (sigSummary.signatureCount > 0) {
        const SignatureImpactAdvice advice =
            adviseSignatureImpact(SignatureOperationKind::Split, sigSummary, qtSignatureImpactTranslate);
        dialog.setSignatureImpactNotice(dialogSignatureNoticeText(advice));
    }
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    SplitOutcome outcome;
    if (!splitDocumentToFiles(dialog.outputDirectory(), dialog.baseName(),
                              dialog.plan().parts(), {}, &outcome)) {
        if (outcome.outputPaths.isEmpty() &&
            (outcome.status == pdf::OrganizeStatus::SignedNotAcknowledged ||
             outcome.status == pdf::OrganizeStatus::EncryptedNotAcknowledged)) {
            return;
        }
        QMessageBox::critical(this, tr("Split PDF Failed"), outcome.errorMessage);
        return;
    }

    QString summary = tr("<p><b>Split completed successfully.</b></p>"
                         "<ul>"
                         "<li><b>Parts written:</b> %1</li>"
                         "<li><b>Total pages:</b> %2</li>"
                         "<li><b>Dangling bookmarks:</b> %3</li>"
                         "<li><b>Dangling links:</b> %4</li>"
                         "</ul>")
                          .arg(outcome.partsWritten)
                          .arg(outcome.totalPages)
                          .arg(outcome.danglingOutlineCount)
                          .arg(outcome.danglingLinkCount);
    if (outcome.catalogEntriesDropped) {
        summary += tr("<p><b>Warning:</b> Encryption was removed; bookmarks, page labels, and forms were not carried over to the split outputs.</p>");
    }

    QMessageBox box(QMessageBox::Information, tr("Split PDF Complete"), summary, QMessageBox::Ok, this);
    QPushButton* openFolderButton = box.addButton(tr("Open Folder"), QMessageBox::ActionRole);
    box.exec();
    if (box.clickedButton() == openFolderButton) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(dialog.outputDirectory()));
    }
}

void MainWindow::setSignatureVerificationEnabled(bool enabled) {
    if (m_verifySignaturesEnabled != enabled) {
        m_verifySignaturesEnabled = enabled;
        QSettings settings = makeAppSettings();
        settings.setValue(QStringLiteral("verifySignatures"), enabled);
    }
    if (m_verifySignaturesAction && m_verifySignaturesAction->isChecked() != enabled) {
        const QSignalBlocker blocker(m_verifySignaturesAction);
        m_verifySignaturesAction->setChecked(enabled);
    }
    for (int i = 0; i < tabCount(); ++i) {
        if (auto* v = viewerAt(i)) {
            v->setSignatureVerificationEnabled(enabled);
        }
    }
    if (!enabled) {
        updateSignatureUiFromReport(SignatureReport{});
    } else {
        onSignatureReportChanged();
    }
    if (auto* v = currentViewer()) {
        refreshVisibleSignedEditInfoBar(v);
    }
}

void MainWindow::showSignaturesPanel() {
    if (!m_sidebarDock || !m_sidebarTabs || !m_signaturesPanel) {
        return;
    }
    const int idx = m_sidebarTabs->indexOf(m_signaturesPanel);
    if (idx < 0) {
        return;
    }
    m_sidebarDock->show();
    m_sidebarDock->raise();
    m_sidebarTabs->setCurrentIndex(idx);
}

void MainWindow::onSignatureReportChanged() {
    auto* viewer = currentViewer();
    if (!m_verifySignaturesEnabled || !viewer || !viewer->isDocumentOpen()) {
        updateSignatureUiFromReport(SignatureReport{});
        if (viewer) {
            refreshVisibleSignedEditInfoBar(viewer);
        }
        return;
    }
    updateSignatureUiFromReport(viewer->signatureReport());
    refreshVisibleSignedEditInfoBar(viewer);
}

void MainWindow::onSignatureMetadataReady(int /*signatureCount*/, uint32_t /*docMdpPermission*/) {
    if (auto* viewer = currentViewer()) {
        refreshVisibleSignedEditInfoBar(viewer);
    }
}

SignatureImpactSummary MainWindow::buildSignatureImpactSummary(PdfViewerWidget* viewer, bool ensureMetadata) const {
    SignatureImpactSummary summary{};
    if (!viewer || !viewer->isDocumentOpen()) {
        return summary;
    }
    if (ensureMetadata && !viewer->isSignatureMetadataReady()) {
        viewer->ensureSignatureMetadataLoaded();
    }

    const SignatureReport* reportPtr = &viewer->signatureReport();
#ifdef PDF_WORKER_TEST_HOOKS
    if (m_signatureReportOverrideForTesting.has_value()) {
        reportPtr = &(*m_signatureReportOverrideForTesting);
    }
#endif
    const SignatureReport& report = *reportPtr;

    summary.signatureCount = std::max(viewer->signatureCount(), report.totalSignatureCount);
    if (summary.signatureCount <= 0) {
        return summary;
    }

    summary.hasCertificationNoChanges = viewer->hasCertificationNoChanges();
    for (const auto& entry : report.signatures) {
        if (entry.docMdpPermission == 1) {
            summary.hasCertificationNoChanges = true;
            break;
        }
    }

    if (!m_verifySignaturesEnabled || !viewer->isSignatureVerificationEnabled()) {
        summary.verificationState = SignatureVerificationState::Disabled;
        return summary;
    }

    if (report.status == SignatureReportStatus::DocumentChanged || report.documentChangedOnDisk) {
        summary.verificationState = SignatureVerificationState::DocumentChangedOnDisk;
        return summary;
    }
    if (report.status == SignatureReportStatus::Unavailable ||
        report.verifierUnavailable ||
        report.status == SignatureReportStatus::MetadataFailed) {
        summary.verificationState = SignatureVerificationState::Unavailable;
        return summary;
    }
    if (report.status == SignatureReportStatus::Completed) {
        summary.verificationState = SignatureVerificationState::Complete;
        for (const auto& entry : report.signatures) {
            switch (entry.badgeResult.badge) {
                case pdf::sig::TopLevelBadge::VerifiedOffline:
                    ++summary.intactCount;
                    break;
                case pdf::sig::TopLevelBadge::ValidWithWarnings:
                    ++summary.warningCount;
                    break;
                case pdf::sig::TopLevelBadge::CannotVerify:
                    ++summary.cannotVerifyCount;
                    break;
                case pdf::sig::TopLevelBadge::Invalid:
                    ++summary.invalidCount;
                    break;
            }
        }
        return summary;
    }

    summary.verificationState = SignatureVerificationState::Running;
    return summary;
}

MainWindow::ImpactDialogChoice MainWindow::promptSignatureImpact(SignatureOperationKind operation,
                                                                 const SignatureImpactAdvice& advice) {
#ifdef PDF_WORKER_TEST_HOOKS
    if (m_signatureImpactPromptForTesting) {
        const auto choice = m_signatureImpactPromptForTesting(operation, advice);
        switch (choice) {
            case SignatureImpactPromptChoice::Confirm:
                return ImpactDialogChoice::Confirm;
            case SignatureImpactPromptChoice::SaveCopy:
                return ImpactDialogChoice::SaveCopy;
            case SignatureImpactPromptChoice::Cancel:
            default:
                return ImpactDialogChoice::Cancel;
        }
    }
#else
    (void)operation;
#endif

    QMessageBox box(this);
    box.setTextFormat(Qt::PlainText);
    const QString title = QString::fromStdString(advice.title);
    box.setWindowTitle(title);
    box.setAccessibleName(title);
    box.setText(QString::fromStdString(advice.body));
    switch (advice.severity) {
        case SignatureImpactSeverity::Destructive:
        case SignatureImpactSeverity::Warning:
            box.setIcon(QMessageBox::Warning);
            break;
        case SignatureImpactSeverity::Info:
        default:
            box.setIcon(QMessageBox::Information);
            break;
    }

    const QMessageBox::ButtonRole confirmRole =
        (advice.severity == SignatureImpactSeverity::Destructive)
            ? QMessageBox::DestructiveRole
            : QMessageBox::AcceptRole;
    QPushButton* confirmBtn = box.addButton(QString::fromStdString(advice.confirmButtonText), confirmRole);
    confirmBtn->setAccessibleName(confirmBtn->text());

    QPushButton* saveCopyBtn = nullptr;
    if (advice.offerSaveCopy && !advice.saveCopyButtonText.empty()) {
        saveCopyBtn = box.addButton(QString::fromStdString(advice.saveCopyButtonText), QMessageBox::ActionRole);
        saveCopyBtn->setAccessibleName(saveCopyBtn->text());
    }

    QPushButton* cancelBtn = box.addButton(QString::fromStdString(advice.cancelButtonText), QMessageBox::RejectRole);
    cancelBtn->setAccessibleName(cancelBtn->text());
    box.setDefaultButton(cancelBtn);
    box.setEscapeButton(cancelBtn);

    box.exec();
    if (box.clickedButton() == confirmBtn) {
        return ImpactDialogChoice::Confirm;
    }
    if (saveCopyBtn && box.clickedButton() == saveCopyBtn) {
        return ImpactDialogChoice::SaveCopy;
    }
    return ImpactDialogChoice::Cancel;
}

QString MainWindow::promptSaveFilePath(const QString& title, const QString& defaultPath, const QString& filter) {
#ifdef PDF_WORKER_TEST_HOOKS
    if (m_savePathPromptForTesting) {
        return m_savePathPromptForTesting(title, defaultPath);
    }
#endif
    return QFileDialog::getSaveFileName(this, title, defaultPath, filter);
}

bool MainWindow::isSaveImpactAlreadyAcknowledged(const PdfViewerWidget* viewer,
                                                 SignatureOperationKind operation,
                                                 const SignatureImpactSummary& summary) const {
    if (!viewer) {
        return false;
    }
    const auto it = m_viewerSigImpactState.find(viewer);
    if (it == m_viewerSigImpactState.end()) {
        return false;
    }
    const ViewerSignatureImpactState& st = it->second;
    const QString docPath = canonicalOrCleanPath(viewer->currentFilePath());
    if (st.acknowledgedSaveSessionId != viewer->documentSessionId() ||
        st.acknowledgedSavePath != docPath) {
        return false;
    }
    if (operation == SignatureOperationKind::SaveInPlace) {
        return st.acknowledgedSaveInPlace && (st.acknowledgedSaveInPlaceSummary == summary);
    }
    if (operation == SignatureOperationKind::SaveAs) {
        return (st.acknowledgedSaveAs && (st.acknowledgedSaveAsSummary == summary)) ||
               (st.acknowledgedSaveInPlace && (st.acknowledgedSaveInPlaceSummary == summary));
    }
    return false;
}

void MainWindow::recordSaveImpactAcknowledged(PdfViewerWidget* viewer,
                                              SignatureOperationKind operation,
                                              const SignatureImpactSummary& summary) {
    if (!viewer) {
        return;
    }
    ViewerSignatureImpactState& st = m_viewerSigImpactState[viewer];
    const QString docPath = canonicalOrCleanPath(viewer->currentFilePath());
    if (st.acknowledgedSaveSessionId != viewer->documentSessionId() ||
        st.acknowledgedSavePath != docPath) {
        st.acknowledgedSaveSessionId = viewer->documentSessionId();
        st.acknowledgedSavePath = docPath;
        st.acknowledgedSaveInPlace = false;
        st.acknowledgedSaveAs = false;
    }
    if (operation == SignatureOperationKind::SaveInPlace) {
        st.acknowledgedSaveInPlace = true;
        st.acknowledgedSaveInPlaceSummary = summary;
    } else if (operation == SignatureOperationKind::SaveAs) {
        st.acknowledgedSaveAs = true;
        st.acknowledgedSaveAsSummary = summary;
    }
}

bool MainWindow::saveViewerWithConfirmation(PdfViewerWidget* viewer, bool forceSaveAs) {
    if (!viewer || !viewer->isDocumentOpen() || viewer->isSaveInProgress() || viewer->isEditInProgress()) {
        return false;
    }
    const QString sourcePath = viewer->currentFilePath();
    const SignatureImpactSummary summary = buildSignatureImpactSummary(viewer, /*ensureMetadata=*/true);
    const QString pdfFilter = tr("PDF Documents (*.pdf)");

    if (summary.signatureCount <= 0) {
        QString destinationPath = forceSaveAs ? QString() : sourcePath;
        if (destinationPath.isEmpty()) {
            destinationPath = promptSaveFilePath(tr("Save PDF As"), sourcePath, pdfFilter);
            if (destinationPath.isEmpty()) {
                return false;
            }
        }
        if (viewer->editLog().isDirty() && !sourcePath.isEmpty() &&
            sameDestinationFile(destinationPath, sourcePath) && !confirmInPlaceSave(this, sourcePath)) {
            return false;
        }
        const bool saved = viewer->saveDocument(destinationPath);
        if (!saved) {
            QMessageBox::warning(this, tr("Save Error"),
                                 forceSaveAs ? tr("Failed to save document as %1.").arg(destinationPath)
                                             : tr("Failed to save document."));
        }
        return saved;
    }

    // Signed document flow: run SignatureImpactAdvisor once per document session unless the situation changes.
    QString destinationPath;
    if (!forceSaveAs && !sourcePath.isEmpty()) {
        destinationPath = sourcePath;
        if (!isSaveImpactAlreadyAcknowledged(viewer, SignatureOperationKind::SaveInPlace, summary)) {
            const SignatureImpactAdvice advice =
                adviseSignatureImpact(SignatureOperationKind::SaveInPlace, summary, qtSignatureImpactTranslate);
            const ImpactDialogChoice choice = promptSignatureImpact(SignatureOperationKind::SaveInPlace, advice);
            if (choice == ImpactDialogChoice::Cancel) {
                return false;
            }
            if (choice == ImpactDialogChoice::SaveCopy) {
                const QFileInfo fi(sourcePath);
                const QString defaultCopy = QDir(fi.absolutePath()).filePath(
                    fi.completeBaseName() + QStringLiteral("_copy.pdf"));
                const QString copyPath = promptSaveFilePath(tr("Save Copy of Signed PDF"), defaultCopy, pdfFilter);
                if (copyPath.isEmpty() || sameDestinationFile(copyPath, sourcePath)) {
                    return false;
                }
                recordSaveImpactAcknowledged(viewer, SignatureOperationKind::SaveAs, summary);
                destinationPath = copyPath;
            } else {
                recordSaveImpactAcknowledged(viewer, SignatureOperationKind::SaveInPlace, summary);
            }
        }
    } else {
        destinationPath = promptSaveFilePath(tr("Save PDF As"), sourcePath, pdfFilter);
        if (destinationPath.isEmpty()) {
            return false;
        }
        const bool inPlace = !sourcePath.isEmpty() && sameDestinationFile(destinationPath, sourcePath);
        const SignatureOperationKind op =
            inPlace ? SignatureOperationKind::SaveInPlace : SignatureOperationKind::SaveAs;
        if (!isSaveImpactAlreadyAcknowledged(viewer, op, summary)) {
            const SignatureImpactAdvice advice =
                adviseSignatureImpact(op, summary, qtSignatureImpactTranslate);
            const ImpactDialogChoice choice = promptSignatureImpact(op, advice);
            if (choice == ImpactDialogChoice::Cancel) {
                return false;
            }
            if (choice == ImpactDialogChoice::SaveCopy && inPlace) {
                const QFileInfo fi(sourcePath);
                const QString defaultCopy = QDir(fi.absolutePath()).filePath(
                    fi.completeBaseName() + QStringLiteral("_copy.pdf"));
                const QString copyPath = promptSaveFilePath(tr("Save Copy of Signed PDF"), defaultCopy, pdfFilter);
                if (copyPath.isEmpty() || sameDestinationFile(copyPath, sourcePath)) {
                    return false;
                }
                recordSaveImpactAcknowledged(viewer, SignatureOperationKind::SaveAs, summary);
                destinationPath = copyPath;
            } else {
                recordSaveImpactAcknowledged(viewer, op, summary);
            }
        }
    }

    const bool saved = viewer->saveDocument(destinationPath);
    if (!saved) {
        QMessageBox::warning(this, tr("Save Error"),
                             sameDestinationFile(destinationPath, sourcePath)
                                 ? tr("Failed to save document.")
                                 : tr("Failed to save document as %1.").arg(destinationPath));
    }
    return saved;
}

bool MainWindow::confirmDirtyDocument(PdfViewerWidget* viewer) {
    if (!viewer || !viewer->editLog().isDirty()) {
        return true;
    }
    QString name = QFileInfo(viewer->currentFilePath()).fileName();
    if (name.isEmpty()) name = tr("Untitled");
    const auto result = QMessageBox::question(
        this, tr("Unsaved Changes"),
        tr("The document \"%1\" has unsaved edits.\nDo you want to save before closing?").arg(name),
        QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Save);
    if (result == QMessageBox::Save) {
        return saveViewerWithConfirmation(viewer, /*forceSaveAs=*/false);
    }
    return result == QMessageBox::Discard;
}

void MainWindow::maybeShowSignedEditInfoBar(PdfViewerWidget* viewer) {
    if (!viewer || !viewer->isDocumentOpen()) {
        return;
    }
    const uint64_t sessionId = viewer->documentSessionId();
    ViewerSignatureImpactState& st = m_viewerSigImpactState[viewer];
    if (st.firstEditBannerShownSessionId == sessionId) {
        return;
    }
    // Never invoke synchronous IPC inside EditLog::dirtyChanged; wait for async signatureMetadataReady
    // if metadata is not yet loaded.
    if (!viewer->isSignatureMetadataReady()) {
        return;
    }
    const SignatureImpactSummary summary = buildSignatureImpactSummary(viewer, /*ensureMetadata=*/false);
    if (summary.signatureCount <= 0) {
        return;
    }
    const SignatureImpactAdvice advice =
        adviseSignatureImpact(SignatureOperationKind::FirstEdit, summary, qtSignatureImpactTranslate);
    st.firstEditBannerShownSessionId = sessionId;
    st.firstEditBannerVisible = true;
    st.firstEditBannerText = QString::fromStdString(advice.body);
    if (viewer == currentViewer()) {
        syncSignedEditInfoBarForCurrentViewer();
    }
}

void MainWindow::refreshVisibleSignedEditInfoBar(PdfViewerWidget* viewer) {
    if (!viewer || !viewer->isDocumentOpen()) {
        return;
    }
    auto it = m_viewerSigImpactState.find(viewer);
    if (it == m_viewerSigImpactState.end() || !it->second.firstEditBannerVisible ||
        it->second.firstEditBannerShownSessionId != viewer->documentSessionId()) {
        return;
    }
    const SignatureImpactSummary summary = buildSignatureImpactSummary(viewer, /*ensureMetadata=*/false);
    if (summary.signatureCount <= 0) {
        it->second.firstEditBannerVisible = false;
        it->second.firstEditBannerText.clear();
    } else {
        const SignatureImpactAdvice advice =
            adviseSignatureImpact(SignatureOperationKind::FirstEdit, summary, qtSignatureImpactTranslate);
        it->second.firstEditBannerText = QString::fromStdString(advice.body);
    }
    if (viewer == currentViewer()) {
        syncSignedEditInfoBarForCurrentViewer();
    }
}

void MainWindow::syncSignedEditInfoBarForCurrentViewer() {
    if (!m_signedEditInfoBar || !m_signedEditInfoLabel) {
        return;
    }
    auto* viewer = currentViewer();
    if (!viewer || !viewer->isDocumentOpen()) {
        m_signedEditInfoBar->hide();
        m_signedEditInfoLabel->clear();
        return;
    }
    const auto it = m_viewerSigImpactState.find(viewer);
    if (it == m_viewerSigImpactState.end() || !it->second.firstEditBannerVisible ||
        it->second.firstEditBannerShownSessionId != viewer->documentSessionId() ||
        it->second.firstEditBannerText.isEmpty()) {
        m_signedEditInfoBar->hide();
        m_signedEditInfoLabel->clear();
        return;
    }
    m_signedEditInfoLabel->setText(it->second.firstEditBannerText);
    m_signedEditInfoBar->show();
}

void MainWindow::applySignedEditInfoBarStyle() {
    if (!m_signedEditInfoBar) {
        return;
    }
    QString bg;
    QString fg;
    QString border;
    switch (m_colorMode) {
        case ColorMode::Inverted:
            bg = QStringLiteral("#3a2f16");
            fg = QStringLiteral("#f7e3b5");
            border = QStringLiteral("#b5852a");
            break;
        case ColorMode::HighContrast:
            bg = QStringLiteral("#000000");
            fg = QStringLiteral("#ffff00");
            border = QStringLiteral("#ffff00");
            break;
        case ColorMode::Sepia:
            bg = QStringLiteral("#f3e3c2");
            fg = QStringLiteral("#4a3410");
            border = QStringLiteral("#b8893c");
            break;
        case ColorMode::Normal:
        default:
            bg = QStringLiteral("#fff4e5");
            fg = QStringLiteral("#5c3c00");
            border = QStringLiteral("#d9822b");
            break;
    }
    m_signedEditInfoBar->setStyleSheet(QStringLiteral(
        "QFrame#SignedEditInfoBar {"
        "  background-color: %1;"
        "  border-bottom: 1px solid %3;"
        "}"
        "QLabel#SignedEditInfoLabel {"
        "  color: %2;"
        "}"
        "QPushButton#SignedEditDismissButton {"
        "  color: %2;"
        "  border: 1px solid %3;"
        "  border-radius: 3px;"
        "  padding: 2px 10px;"
        "}").arg(bg, fg, border));
}

void MainWindow::onSignatureVerificationProgress(int completed, int total) {
    auto* viewer = currentViewer();
    if (!m_verifySignaturesEnabled || !viewer || !viewer->isDocumentOpen() || total <= 0) {
        return;
    }
    SignatureReport prog = viewer->signatureReport();
    prog.status = SignatureReportStatus::InProgress;
    prog.totalSignatureCount = std::max(prog.totalSignatureCount, total);
    updateSignatureUiFromReport(prog, /*isProgress=*/true, completed, total);
}

void MainWindow::updateSignatureUiFromReport(const SignatureReport& report,
                                             bool isProgress,
                                             int completed,
                                             int total) {
    m_lastDisplayedSignatureReport = report;
    m_lastSignatureProgressActive = isProgress;
    m_lastSignatureProgressCompleted = completed;
    m_lastSignatureProgressTotal = total;

    if (!m_sidebarTabs || !m_signaturesPanel || !m_signatureStatusButton) {
        return;
    }

    const bool showSignaturesUi =
        (isProgress && total > 0) ||
        (report.status == SignatureReportStatus::InProgress && report.totalSignatureCount > 0) ||
        report.status == SignatureReportStatus::Completed ||
        report.status == SignatureReportStatus::DocumentChanged ||
        report.status == SignatureReportStatus::MetadataFailed ||
        (report.status == SignatureReportStatus::Unavailable &&
         (report.totalSignatureCount > 0 || !report.signatures.empty()));

    if (!showSignaturesUi) {
        const int existingIdx = m_sidebarTabs->indexOf(m_signaturesPanel);
        if (existingIdx >= 0) {
            m_sidebarTabs->removeTab(existingIdx);
            m_signaturesPanel->hide();
        }
        m_signaturesPanel->clearReport();
        m_signatureStatusButton->hide();
        return;
    }

    // Place the Signatures tab next to Pages (0) and Bookmarks (1), before Search.
    int tabIdx = m_sidebarTabs->indexOf(m_signaturesPanel);
    if (tabIdx < 0) {
        const int insertPos = std::min(2, m_sidebarTabs->count());
        tabIdx = m_sidebarTabs->insertTab(insertPos, m_signaturesPanel, tr("Signatures"));
    }
    const QString tabTitle = (report.totalSignatureCount > 0)
                                 ? tr("Signatures (%1)").arg(report.totalSignatureCount)
                                 : tr("Signatures");
    m_sidebarTabs->setTabText(tabIdx, tabTitle);

    SignatureBadgeVisualState badgeState = SignatureBadgeVisualState::CannotVerify;
    QString statusText;

    if (isProgress || report.status == SignatureReportStatus::InProgress) {
        const int effTotal = (total > 0) ? total : report.totalSignatureCount;
        m_signaturesPanel->setVerifyingProgress(completed, effTotal);
        badgeState = SignatureBadgeVisualState::InProgress;
        statusText = (effTotal > 0) ? tr("Verifying… (%1/%2)").arg(completed).arg(effTotal)
                                    : tr("Verifying…");
    } else {
        m_signaturesPanel->setReport(report);
        if (report.status == SignatureReportStatus::DocumentChanged || report.documentChangedOnDisk) {
            badgeState = SignatureBadgeVisualState::CannotVerify;
            statusText = tr("Document changed on disk");
        } else {
            badgeState = signatureBadgeVisualFor(report.documentBadge);
            statusText = signatureBadgeTextFor(report.documentBadge);
        }
    }

    m_signatureStatusButton->setIcon(createSignatureBadgeIcon(badgeState, m_colorMode, 14));
    m_signatureStatusButton->setText(statusText);
    m_signatureStatusButton->setAccessibleName(
        tr("Signature status: %1. Activate to open Signatures panel.").arg(statusText));
    m_signatureStatusButton->setStyleSheet(signatureStatusButtonStyleSheet(badgeState, m_colorMode));
    m_signatureStatusButton->show();
}

#ifdef PDF_WORKER_TEST_HOOKS
void MainWindow::setSignatureReportForTesting(const SignatureReport& report) {
    m_signatureReportOverrideForTesting = report;
    updateSignatureUiFromReport(report);
    if (auto* viewer = currentViewer()) {
        refreshVisibleSignedEditInfoBar(viewer);
    }
}

SignatureImpactSummary MainWindow::currentSignatureImpactSummaryForTesting(bool ensureMetadata) {
    return buildSignatureImpactSummary(currentViewer(), ensureMetadata);
}

QString MainWindow::buildDialogSignatureNoticeForTesting(SignatureOperationKind operation) {
    const SignatureImpactSummary summary = buildSignatureImpactSummary(currentViewer(), /*ensureMetadata=*/true);
    if (summary.signatureCount <= 0) {
        return QString();
    }
    const SignatureImpactAdvice advice =
        adviseSignatureImpact(operation, summary, qtSignatureImpactTranslate);
    return dialogSignatureNoticeText(advice);
}

bool MainWindow::saveCurrentDocumentWithImpactForTesting(bool forceSaveAs) {
    return saveViewerWithConfirmation(currentViewer(), forceSaveAs);
}
#endif

} // namespace ui

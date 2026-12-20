#include "PdfiumDocument.h"
#include "PdfiumPageGeometry.h"
#include "engine/PageCrop.h"
#include <fpdf_doc.h>
#include <fpdf_annot.h>
#include <fpdf_edit.h>
#include <fpdf_transformpage.h>
#include <fpdf_ppo.h>
#include <fpdf_save.h>
#include <fpdf_signature.h>
#include <fpdf_flatten.h>
#include <string>
#include "PdfiumMutex.h"
#include <mutex>
#include <cstring>
#include <unordered_set>
#include <unordered_map>
#include <vector>
#include <memory>
#include <cmath>
#include <cerrno>
#include <fstream>
#include <queue>

#ifdef _WIN32
#include <io.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#endif

namespace pdf {

static std::once_flag s_initFlag;
static constexpr size_t DEFAULT_DESCRIPTOR_STREAM_THRESHOLD = 512ULL * 1024ULL * 1024ULL; // 512 MiB
static std::atomic<size_t> s_streamThreshold{DEFAULT_DESCRIPTOR_STREAM_THRESHOLD};

void PdfiumDocument::setDescriptorStreamThresholdForTesting(size_t bytes) {
    s_streamThreshold.store(bytes);
}

void PdfiumDocument::resetDescriptorStreamThresholdForTesting() {
    s_streamThreshold.store(DEFAULT_DESCRIPTOR_STREAM_THRESHOLD);
}

namespace {

struct PreadDocumentSource {
    FPDF_FILEACCESS fileAccess{};
    int fd{-1};
    uint64_t fileSize{0};
    bool ownsFd{true};

    PreadDocumentSource(int inFd, uint64_t inSize, bool inOwnsFd)
        : fd(inFd), fileSize(inSize), ownsFd(inOwnsFd) {
        fileAccess.m_FileLen = static_cast<unsigned long>(fileSize);
        fileAccess.m_GetBlock = &PreadDocumentSource::getBlock;
        fileAccess.m_Param = this;
    }

    ~PreadDocumentSource() {
        if (ownsFd && fd >= 0) {
#ifdef _WIN32
            ::_close(fd);
#else
            ::close(fd);
#endif
            fd = -1;
        }
    }

    PreadDocumentSource(const PreadDocumentSource&) = delete;
    PreadDocumentSource& operator=(const PreadDocumentSource&) = delete;

    static int getBlock(void* param, unsigned long pos, unsigned char* pBuf, unsigned long size) {
        if (!param || !pBuf || size == 0) {
            return 0;
        }
        auto* self = static_cast<PreadDocumentSource*>(param);
        const uint64_t uPos = static_cast<uint64_t>(pos);
        const uint64_t uSize = static_cast<uint64_t>(size);

        // Offset overflow checks:
        if (uPos > self->fileSize || uSize > self->fileSize || uPos + uSize > self->fileSize) {
            return 0;
        }

        size_t totalRead = 0;
        while (totalRead < size) {
#ifdef _WIN32
            static std::mutex s_winSeekMutex;
            std::lock_guard<std::mutex> lk(s_winSeekMutex);
            if (::_lseeki64(self->fd, static_cast<__int64>(uPos + totalRead), SEEK_SET) == -1) {
                return 0;
            }
            int bytes = ::_read(self->fd, pBuf + totalRead, static_cast<unsigned int>(size - totalRead));
            if (bytes <= 0) {
                return 0;
            }
            totalRead += static_cast<size_t>(bytes);
#else
            const off_t targetOffset = static_cast<off_t>(uPos + totalRead);
            ssize_t bytes = ::pread(self->fd, pBuf + totalRead, size - totalRead, targetOffset);
            if (bytes < 0) {
                if (errno == EINTR) {
                    continue; // Interrupted by signal -> retry
                }
                return 0; // I/O or pread error
            }
            if (bytes == 0) {
                // Unexpected EOF (file truncated concurrently on disk)
                return 0;
            }
            totalRead += static_cast<size_t>(bytes);
#endif
        }
        return (totalRead == size) ? 1 : 0;
    }
};

} // namespace

namespace {
// Creates the render-only form-fill environment for a freshly opened document (caller holds the mutex).
std::shared_ptr<FormEnv> makeFormEnv(FPDF_DOCUMENT doc) {
    auto env = std::make_shared<FormEnv>();
    env->info.version = 1; // no callbacks installed, in particular no JS platform / submit / URI handlers
    env->handle = FPDFDOC_InitFormFillEnvironment(doc, &env->info);
    if (env->handle) {
        FPDF_SetFormFieldHighlightAlpha(env->handle, 0); // no blue field tint
    }
    return env;
}
} // namespace

void PdfiumDocument::ensureLibraryInitialized() {
    std::call_once(s_initFlag, []() {
        std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
        FPDF_LIBRARY_CONFIG config;
        config.version = 2;
        config.m_pUserFontPaths = nullptr;
        config.m_pIsolate = nullptr;
        config.m_v8EmbedderSlot = 0;
        FPDF_InitLibraryWithConfig(&config);
    });
}

DocumentError PdfiumDocument::mapPdfiumError(unsigned long fpdfError) {
    switch (fpdfError) {
        case FPDF_ERR_SUCCESS:
            return DocumentError::None;
        case FPDF_ERR_FILE:
            return DocumentError::FileNotFound;
        case FPDF_ERR_FORMAT:
            return DocumentError::InvalidFormat;
        case FPDF_ERR_PASSWORD:
            return DocumentError::PasswordRequired;
        default:
            return DocumentError::Unknown;
    }
}

PdfiumDocument::PdfiumDocument() {
    ensureLibraryInitialized();
}

PdfiumDocument::~PdfiumDocument() {
    close();
}

DocumentError PdfiumDocument::loadFromFile(const std::string& filePath, const std::string& password) {
    bool isStreamed = false;
    {
        std::ifstream ifs(filePath, std::ios::binary | std::ios::ate);
        if (ifs.good()) {
            const auto pos = ifs.tellg();
            if (pos > 0) {
                const auto sz = static_cast<size_t>(pos);
                if (sz > s_streamThreshold.load()) {
                    isStreamed = true;
                } else {
                    auto buf = std::make_shared<std::vector<uint8_t>>(sz);
                    ifs.seekg(0, std::ios::beg);
                    if (ifs.read(reinterpret_cast<char*>(buf->data()), static_cast<std::streamsize>(sz))) {
                        return loadFromBuffer(std::move(buf), password);
                    }
                }
            }
        }
    }

    const char* pwd = password.empty() ? nullptr : password.c_str();

    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    // Fallback for streamed sources (> threshold) or unreadable/empty files.
    FPDF_DOCUMENT newDoc = FPDF_LoadDocument(filePath.c_str(), pwd);
    if (!newDoc) {
        unsigned long err = FPDF_GetLastError();
        if (err == FPDF_ERR_PASSWORD && !password.empty()) {
            m_lastError = DocumentError::BadPassword;
        } else {
            m_lastError = mapPdfiumError(err);
        }
        return m_lastError;
    }

    int count = FPDF_GetPageCount(newDoc);
    if (count <= 0) {
        FPDF_CloseDocument(newDoc);
        m_lastError = DocumentError::EmptyDocument;
        return m_lastError;
    }

    // Success: atomically swap active document handle
    auto env = makeFormEnv(newDoc);
    m_doc = DocumentHandle(newDoc, [env](FPDF_DOCUMENT d) {
        if (d) {
            std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
            // The form-fill environment must be torn down BEFORE its document is closed.
            if (env && env->handle) { FPDFDOC_ExitFormFillEnvironment(env->handle); env->handle = nullptr; }
            FPDF_CloseDocument(d);
        }
    });
    m_form = env;
    m_sourceBuffer.reset();
    m_sourcePassword = password;
    m_isStreamedSource = isStreamed;
    m_lastError = DocumentError::None;
    return DocumentError::None;
}

DocumentError PdfiumDocument::loadFromMemory(const void* data, size_t size, const std::string& password) {
    if (!data || size == 0) {
        m_lastError = DocumentError::InvalidFormat;
        return m_lastError;
    }

    return loadFromBuffer(std::make_shared<const std::vector<uint8_t>>(
                              static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size),
                          password);
}

DocumentError PdfiumDocument::loadFromBuffer(std::shared_ptr<const std::vector<uint8_t>> bufferCopy,
                                             const std::string& password) {
    if (!bufferCopy || bufferCopy->empty()) {
        m_lastError = DocumentError::InvalidFormat;
        return m_lastError;
    }

    const char* pwd = password.empty() ? nullptr : password.c_str();

    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    FPDF_DOCUMENT newDoc = FPDF_LoadMemDocument64(bufferCopy->data(), bufferCopy->size(), pwd);
    if (!newDoc) {
        unsigned long err = FPDF_GetLastError();
        if (err == FPDF_ERR_PASSWORD && !password.empty()) {
            m_lastError = DocumentError::BadPassword;
        } else {
            m_lastError = mapPdfiumError(err);
        }
        return m_lastError;
    }

    int count = FPDF_GetPageCount(newDoc);
    if (count <= 0) {
        FPDF_CloseDocument(newDoc);
        m_lastError = DocumentError::EmptyDocument;
        return m_lastError;
    }

    // Tie memory buffer lifetime directly to DocumentHandle deleter.
    // Keeps memory valid as long as either PdfiumDocument or any PdfiumPage exists!
    auto env = makeFormEnv(newDoc);
    m_resolvedInheritedMediaBoxes.clear();
    m_sourceBuffer = bufferCopy;
    m_sourcePassword = password;
    m_isStreamedSource = false;
    m_doc = DocumentHandle(newDoc, [buf = std::move(bufferCopy), env](FPDF_DOCUMENT d) {
        if (d) {
            std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
            if (env && env->handle) { FPDFDOC_ExitFormFillEnvironment(env->handle); env->handle = nullptr; }
            FPDF_CloseDocument(d);
        }
        // buf is destroyed safely AFTER FPDF_CloseDocument completes
    });
    m_form = env;
    m_lastError = DocumentError::None;
    return DocumentError::None;
}

DocumentError PdfiumDocument::loadFromDescriptor(int fd, const std::string& password, bool takeOwnership) {
    if (fd < 0) {
        m_lastError = DocumentError::FileNotFound;
        return m_lastError;
    }

    uint64_t fileSize = 0;
#ifdef _WIN32
    struct _stat64 st{};
    if (::_fstat64(fd, &st) != 0) {
        if (takeOwnership) ::_close(fd);
        m_lastError = DocumentError::FileNotFound;
        return m_lastError;
    }
    if ((st.st_mode & _S_IFREG) == 0 || st.st_size < 4) {
        if (takeOwnership) ::_close(fd);
        m_lastError = DocumentError::InvalidFormat;
        return m_lastError;
    }
    fileSize = static_cast<uint64_t>(st.st_size);
#else
    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        if (takeOwnership) ::close(fd);
        m_lastError = DocumentError::FileNotFound;
        return m_lastError;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 4) {
        if (takeOwnership) ::close(fd);
        m_lastError = DocumentError::InvalidFormat;
        return m_lastError;
    }
    fileSize = static_cast<uint64_t>(st.st_size);
#endif

    const size_t threshold = s_streamThreshold.load();

    // Strategy 1: Heap Vector Pinning (fileSize <= threshold)
    // Copies file bytes into RAM to guarantee true immutability (immune to SIGBUS on truncation
    // and external tampering) and closes fd immediately.
    if (fileSize <= threshold) {
        auto buffer = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(fileSize));
        size_t totalRead = 0;
        while (totalRead < static_cast<size_t>(fileSize)) {
#ifdef _WIN32
            int bytes = ::_read(fd, buffer->data() + totalRead, static_cast<unsigned int>(fileSize - totalRead));
            if (bytes <= 0) break;
            totalRead += static_cast<size_t>(bytes);
#else
            ssize_t bytes = ::pread(fd, buffer->data() + totalRead, static_cast<size_t>(fileSize) - totalRead, static_cast<off_t>(totalRead));
            if (bytes < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (bytes == 0) break;
            totalRead += static_cast<size_t>(bytes);
#endif
        }

        if (takeOwnership) {
#ifdef _WIN32
            ::_close(fd);
#else
            ::close(fd);
#endif
        }

        if (totalRead != static_cast<size_t>(fileSize)) {
            m_lastError = DocumentError::InvalidFormat;
            return m_lastError;
        }

        return loadFromBuffer(std::move(buffer), password);
    }

    // Strategy 2: FPDF_FILEACCESS with pread (fileSize > threshold)
    auto source = std::make_shared<PreadDocumentSource>(fd, fileSize, takeOwnership);

    const char* pwd = password.empty() ? nullptr : password.c_str();
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());

    FPDF_DOCUMENT newDoc = FPDF_LoadCustomDocument(&source->fileAccess, pwd);
    if (!newDoc) {
        unsigned long err = FPDF_GetLastError();
        if (err == FPDF_ERR_PASSWORD && !password.empty()) {
            m_lastError = DocumentError::BadPassword;
        } else {
            m_lastError = mapPdfiumError(err);
        }
        return m_lastError;
    }

    int count = FPDF_GetPageCount(newDoc);
    if (count <= 0) {
        FPDF_CloseDocument(newDoc);
        m_lastError = DocumentError::EmptyDocument;
        return m_lastError;
    }

    // Tie PreadDocumentSource lifetime (owns fd and FPDF_FILEACCESS) directly to DocumentHandle deleter.
    m_doc = DocumentHandle(newDoc, [src = std::move(source)](FPDF_DOCUMENT d) {
        if (d) {
            std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
            FPDF_CloseDocument(d);
        }
    });
    m_resolvedInheritedMediaBoxes.clear();
    m_sourceBuffer.reset();
    m_sourcePassword = password;
    m_isStreamedSource = true;
    m_lastError = DocumentError::None;
    return DocumentError::None;
}

int PdfiumDocument::pageCount() const {
    if (!m_doc) return 0;
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
    return FPDF_GetPageCount(m_doc.get());
}

std::pair<double, double> PdfiumDocument::pageSizePoints(int pageIndex) const {
    if (!m_doc || pageIndex < 0 || pageIndex >= pageCount()) {
        return {0.0, 0.0};
    }
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
    FS_SIZEF size{0.0f, 0.0f};
    if (FPDF_GetPageSizeByIndexF(m_doc.get(), pageIndex, &size)) {
        return {static_cast<double>(size.width), static_cast<double>(size.height)};
    }
    return {0.0, 0.0};
}

PageGeometry PdfiumDocument::pageGeometry(int pageIndex) const {
    if (!m_doc || pageIndex < 0 || pageIndex >= pageCount()) {
        return placeholderPageGeometry();
    }
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
    FPDF_PAGE page = FPDF_LoadPage(m_doc.get(), pageIndex);
    if (!page) {
        FS_SIZEF size{0.0f, 0.0f};
        return FPDF_GetPageSizeByIndexF(m_doc.get(), pageIndex, &size)
            ? placeholderPageGeometry(size.width, size.height)
            : placeholderPageGeometry();
    }

    const auto cachedIt = m_resolvedInheritedMediaBoxes.find(pageIndex);
    const PageRect* cachedMediaBox =
        (cachedIt != m_resolvedInheritedMediaBoxes.end()) ? &cachedIt->second : nullptr;

    PageGeometry geometry;
    const bool valid =
        readPdfiumPageGeometry(page, geometry, m_doc.get(), pageIndex, false, cachedMediaBox);
    FPDF_ClosePage(page);
    if (valid) {
        return geometry;
    }
    FS_SIZEF size{0.0f, 0.0f};
    return FPDF_GetPageSizeByIndexF(m_doc.get(), pageIndex, &size)
        ? placeholderPageGeometry(size.width, size.height)
        : placeholderPageGeometry();
}

PageGeometry PdfiumDocument::resolvePageGeometry(int pageIndex) {
    if (!m_doc || pageIndex < 0 || pageIndex >= pageCount()) {
        return placeholderPageGeometry();
    }
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
    FPDF_PAGE page = FPDF_LoadPage(m_doc.get(), pageIndex);
    if (!page) {
        FS_SIZEF size{0.0f, 0.0f};
        return FPDF_GetPageSizeByIndexF(m_doc.get(), pageIndex, &size)
            ? placeholderPageGeometry(size.width, size.height)
            : placeholderPageGeometry();
    }

    const auto cachedIt = m_resolvedInheritedMediaBoxes.find(pageIndex);
    const PageRect* cachedMediaBox =
        (cachedIt != m_resolvedInheritedMediaBoxes.end()) ? &cachedIt->second : nullptr;

    PageGeometry geometry;
    bool resolvedInherited = false;
    const bool valid = readPdfiumPageGeometry(page, geometry, m_doc.get(), pageIndex,
                                              true, cachedMediaBox, &resolvedInherited);
    if (valid && resolvedInherited && !geometry.isPlaceholder && !geometry.mediaBoxUnresolved) {
        m_resolvedInheritedMediaBoxes[pageIndex] = PageRect{
            geometry.mediaLeft, geometry.mediaBottom, geometry.mediaRight, geometry.mediaTop};
    }
    FPDF_ClosePage(page);
    if (valid) {
        return geometry;
    }
    FS_SIZEF size{0.0f, 0.0f};
    return FPDF_GetPageSizeByIndexF(m_doc.get(), pageIndex, &size)
        ? placeholderPageGeometry(size.width, size.height)
        : placeholderPageGeometry();
}

bool PdfiumDocument::setPageRotation(int pageIndex, int rotationDegrees) {
    if (!m_doc || pageIndex < 0 || pageIndex >= pageCount()) {
        return false;
    }
    int quarterTurn = -1;
    switch (rotationDegrees) {
        case 0: quarterTurn = 0; break;
        case 90: quarterTurn = 1; break;
        case 180: quarterTurn = 2; break;
        case 270: quarterTurn = 3; break;
        default: return false;
    }

    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
    if (m_form && m_form->handle) {
        FORM_ForceToKillFocus(m_form->handle);
    }
    FPDF_PAGE page = FPDF_LoadPage(m_doc.get(), pageIndex);
    if (!page) {
        return false;
    }
    const PageGeometry geometry = resolvePageGeometry(pageIndex);
    if (!geometry.isValid() || geometry.isPlaceholder) {
        FPDF_ClosePage(page);
        return false;
    }
    FPDFPage_SetRotation(page, quarterTurn);
    FPDF_ClosePage(page);
    return pageGeometry(pageIndex).isValid();
}

bool PdfiumDocument::setPageCropBox(int pageIndex, const PageRect& cropBox) {
    if (!m_doc || pageIndex < 0 || pageIndex >= pageCount()) {
        return false;
    }
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
    if (m_form && m_form->handle) {
        FORM_ForceToKillFocus(m_form->handle);
    }
    FPDF_PAGE page = FPDF_LoadPage(m_doc.get(), pageIndex);
    if (!page) {
        return false;
    }
    const PageGeometry geometry = resolvePageGeometry(pageIndex);
    const float fLeft = static_cast<float>(cropBox.left);
    const float fBottom = static_cast<float>(cropBox.bottom);
    const float fRight = static_cast<float>(cropBox.right);
    const float fTop = static_cast<float>(cropBox.top);
    const PageRect floatCropBox{fLeft, fBottom, fRight, fTop};
    if (!validateCropBoxInMediaBox(cropBox, geometry) ||
        !validateCropBoxInMediaBox(floatCropBox, geometry)) {
        FPDF_ClosePage(page);
        return false;
    }
    FPDFPage_SetCropBox(page, fLeft, fBottom, fRight, fTop);
    FPDF_ClosePage(page);
    return pageGeometry(pageIndex).isValid();
}

std::unique_ptr<IPage> PdfiumDocument::getPage(int pageIndex) {
    if (!m_doc || pageIndex < 0 || pageIndex >= pageCount()) {
        return nullptr;
    }

    auto page = std::make_unique<PdfiumPage>(m_doc, pageIndex, m_form);
    if (!page->isValid()) {
        return nullptr;
    }
    return page;
}

namespace {

constexpr size_t MAX_OUTLINE_ITEMS = 10000;
constexpr size_t MAX_OUTLINE_DEPTH = 128;

struct OutlineExtractionState {
    std::unordered_set<FPDF_BOOKMARK> visited;
    std::unordered_map<int, pdf::PageGeometry> pageGeometry;
    size_t itemCount{0};
};

static bool getDisplayedYFraction(FPDF_DOCUMENT doc, int pageIndex, bool hasX, bool hasY,
                                  float x, float y, OutlineExtractionState& state,
                                  double& fraction) {
    if (pageIndex < 0 || !hasY || (hasX && !std::isfinite(x)) || !std::isfinite(y)) {
        return false;
    }

    auto geometryIt = state.pageGeometry.find(pageIndex);
    if (geometryIt == state.pageGeometry.end()) {
        FPDF_PAGE page = FPDF_LoadPage(doc, pageIndex);
        if (!page) {
            return false;
        }

        pdf::PageGeometry geometry;
        const bool valid = pdf::readPdfiumPageGeometry(page, geometry, doc, pageIndex, false);
        FPDF_ClosePage(page);
        if (!valid) {
            return false;
        }
        geometryIt = state.pageGeometry.emplace(pageIndex, geometry).first;
    }

    const auto& geometry = geometryIt->second;
    const double defaultX = geometry.rotation == 3 ? geometry.right : geometry.left;
    pdf::PagePoint display;
    if (!pdf::userToDisplay(geometry, {hasX ? static_cast<double>(x) : defaultX,
                                       static_cast<double>(y)}, display) ||
        !(geometry.displayHeightPoints() > 0.0)) {
        return false;
    }

    fraction = std::clamp(display.y / geometry.displayHeightPoints(), 0.0, 1.0);
    return true;
}

static OutlineItem extractBookmarkRecursive(FPDF_DOCUMENT doc, FPDF_BOOKMARK bookmark,
                                            size_t depth, OutlineExtractionState& state) {
    OutlineItem item;
    if (!bookmark || depth >= MAX_OUTLINE_DEPTH || state.itemCount >= MAX_OUTLINE_ITEMS ||
        !state.visited.insert(bookmark).second) {
        return item;
    }
    ++state.itemCount;

    unsigned long titleBytes = FPDFBookmark_GetTitle(bookmark, nullptr, 0);
    if (titleBytes > 2) {
        std::vector<char16_t> buf(titleBytes / 2);
        FPDFBookmark_GetTitle(bookmark, buf.data(), titleBytes);
        size_t charCount = (titleBytes / 2);
        if (charCount > 0 && buf[charCount - 1] == 0) {
            --charCount;
        }
        item.title = QString::fromUtf16(buf.data(), static_cast<qsizetype>(charCount));
    }

    FPDF_DEST dest = FPDFBookmark_GetDest(doc, bookmark);
    if (!dest) {
        FPDF_ACTION action = FPDFBookmark_GetAction(bookmark);
        if (action) {
            dest = FPDFAction_GetDest(doc, action);
        }
    }

    if (dest) {
        item.pageIndex = FPDFDest_GetDestPageIndex(doc, dest);
        FPDF_BOOL hasX = 0, hasY = 0, hasZoom = 0;
        FS_FLOAT xVal = 0.0f, yVal = 0.0f, zoomVal = 0.0f;
        if (FPDFDest_GetLocationInPage(dest, &hasX, &hasY, &hasZoom, &xVal, &yVal, &zoomVal)) {
            if (hasY) {
                item.hasTargetY = getDisplayedYFraction(doc, item.pageIndex, hasX != 0,
                                                        hasY != 0, xVal, yVal, state,
                                                        item.targetYFraction);
            }
        }
    }

    FPDF_BOOKMARK child = FPDFBookmark_GetFirstChild(doc, bookmark);
    while (child && state.itemCount < MAX_OUTLINE_ITEMS) {
        if (state.visited.find(child) != state.visited.end() || depth + 1 >= MAX_OUTLINE_DEPTH) {
            break;
        }
        item.children.push_back(extractBookmarkRecursive(doc, child, depth + 1, state));
        child = FPDFBookmark_GetNextSibling(doc, child);
    }

    return item;
}

} // namespace

std::vector<OutlineItem> PdfiumDocument::getOutline() const {
    if (!m_doc) {
        return {};
    }
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
    std::vector<OutlineItem> outline;
    OutlineExtractionState state;

    FPDF_BOOKMARK rootChild = FPDFBookmark_GetFirstChild(m_doc.get(), nullptr);
    while (rootChild && state.itemCount < MAX_OUTLINE_ITEMS) {
        if (state.visited.find(rootChild) != state.visited.end()) {
            break;
        }
        outline.push_back(extractBookmarkRecursive(m_doc.get(), rootChild, 0, state));
        rootChild = FPDFBookmark_GetNextSibling(m_doc.get(), rootChild);
    }

    return outline;
}

std::string PdfiumDocument::getPageLabel(int pageIndex) const {
    if (!m_doc || pageIndex < 0 || pageIndex >= pageCount()) {
        return "";
    }
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
    unsigned long length = FPDF_GetPageLabel(m_doc.get(), pageIndex, nullptr, 0);
    if (length > 2) {
        std::vector<char16_t> buf(length / 2);
        FPDF_GetPageLabel(m_doc.get(), pageIndex, buf.data(), length);
        size_t charCount = length / 2;
        if (charCount > 0 && buf[charCount - 1] == 0) {
            --charCount;
        }
        QString qLabel = QString::fromUtf16(buf.data(), static_cast<qsizetype>(charCount));
        if (!qLabel.isEmpty()) {
            return qLabel.toStdString();
        }
    }
    return std::to_string(pageIndex + 1);
}

std::vector<std::string> PdfiumDocument::getPageLabels() const {
    if (!m_doc) {
        return {};
    }
    const int count = pageCount();
    std::vector<std::string> labels;
    labels.reserve(count);
    for (int i = 0; i < count; ++i) {
        labels.push_back(getPageLabel(i));
    }
    return labels;
}

PixelBuffer PdfiumDocument::renderThumbnail(int pageIndex, int targetWidth) {
    if (!m_doc || pageIndex < 0 || pageIndex >= pageCount()) {
        return {};
    }
    auto page = getPage(pageIndex);
    if (!page) {
        return {};
    }
    return page->renderThumbnail(targetWidth);
}

void PdfiumDocument::close() {
    m_form.reset();
    m_doc.reset();
    m_resolvedInheritedMediaBoxes.clear();
    m_sourceBuffer.reset();
    m_sourcePassword.clear();
    m_isStreamedSource = false;
    m_lastError = DocumentError::None;
}

namespace {
struct MemoryWriter : FPDF_FILEWRITE {
    std::vector<uint8_t> data;
    bool failed{false};
    static constexpr size_t kMaxBytes = 512u * 1024u * 1024u;
    MemoryWriter() {
        version = 1;
        WriteBlock = &MemoryWriter::write;
    }
    static int write(FPDF_FILEWRITE* self, const void* buf, unsigned long size) {
        auto* w = static_cast<MemoryWriter*>(self);
        if (w->failed || w->data.size() + size > kMaxBytes) {
            w->failed = true;
            return 0;
        }
        const auto* p = static_cast<const uint8_t*>(buf);
        w->data.insert(w->data.end(), p, p + size);
        return 1;
    }
};
} // namespace

bool PdfiumDocument::extractPages(int firstPage, int lastPage, std::vector<uint8_t>& out,
                                  bool flatten, FlattenMode mode) const {
    out.clear();
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
    if (!m_doc) {
        return false;
    }
    if (m_form && m_form->handle) {
        FORM_ForceToKillFocus(m_form->handle);
    }
    const int total = FPDF_GetPageCount(m_doc.get());
    if (firstPage < 0 || lastPage < firstPage || lastPage >= total) {
        return false;
    }
    FPDF_DOCUMENT dest = FPDF_CreateNewDocument();
    if (!dest) {
        return false;
    }
    const std::string range = std::to_string(firstPage + 1) + "-" + std::to_string(lastPage + 1);
    bool ok = FPDF_ImportPages(dest, m_doc.get(), range.c_str(), 0) != 0;
    if (ok && flatten) {
        const int importedCount = FPDF_GetPageCount(dest);
        const int flag = (mode == FlattenMode::Print) ? FLAT_PRINT : FLAT_NORMALDISPLAY;
        for (int i = 0; i < importedCount; ++i) {
            FPDF_PAGE p = FPDF_LoadPage(dest, i);
            if (!p) {
                ok = false;
                break;
            }
            const int flattenRes = FPDFPage_Flatten(p, flag);
            FPDF_ClosePage(p);
            if (flattenRes == FLATTEN_FAIL) {
                ok = false;
                break;
            }
        }
    }
    MemoryWriter writer;
    if (ok) {
        ok = FPDF_SaveAsCopy(dest, &writer, 0) != 0 && !writer.failed && !writer.data.empty();
    }
    FPDF_CloseDocument(dest);
    if (ok) {
        out = std::move(writer.data);
    }
    return ok;
}

FlattenResult PdfiumDocument::flatten(FlattenMode mode) {
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
    if (!m_doc) {
        return FlattenResult::Failed;
    }
    if (m_form && m_form->handle) {
        FORM_ForceToKillFocus(m_form->handle);
    }
    const int count = FPDF_GetPageCount(m_doc.get());
    if (count <= 0) {
        return FlattenResult::NothingToDo;
    }
    bool anyFlattened = false;
    bool anyFailed = false;
    const int flag = (mode == FlattenMode::Print) ? FLAT_PRINT : FLAT_NORMALDISPLAY;
    for (int i = 0; i < count; ++i) {
        FPDF_PAGE p = FPDF_LoadPage(m_doc.get(), i);
        if (!p) {
            anyFailed = true;
            continue;
        }
        const int res = FPDFPage_Flatten(p, flag);
        if (res == FLATTEN_SUCCESS) {
            anyFlattened = true;
        } else if (res == FLATTEN_FAIL) {
            anyFailed = true;
        }
        FPDF_ClosePage(p);
    }
    if (anyFailed) {
        return FlattenResult::Failed;
    }
    return anyFlattened ? FlattenResult::Success : FlattenResult::NothingToDo;
}

namespace {

struct FdWriter : public FPDF_FILEWRITE {
    int fd{-1};
    uint64_t bytesWritten{0};
    bool failed{false};
    std::function<void(uint64_t)> progressCallback;

    FdWriter(int inFd, std::function<void(uint64_t)> progress)
        : fd(inFd), progressCallback(std::move(progress)) {
        version = 1;
        WriteBlock = &FdWriter::write;
    }

    static int write(FPDF_FILEWRITE* self, const void* buf, unsigned long size) {
        auto* w = static_cast<FdWriter*>(self);
        if (w->failed || w->fd < 0 || !buf || size == 0) {
            return (w->failed || w->fd < 0) ? 0 : 1;
        }
        const char* p = static_cast<const char*>(buf);
        unsigned long remaining = size;
        while (remaining > 0) {
#ifdef _WIN32
            int n = ::_write(w->fd, p, remaining);
#else
            ssize_t n = ::write(w->fd, p, remaining);
#endif
            if (n < 0) {
                if (errno == EINTR) continue;
                w->failed = true;
                return 0;
            }
            p += n;
            remaining -= static_cast<unsigned long>(n);
            w->bytesWritten += static_cast<uint64_t>(n);
        }
        if (w->progressCallback) {
            w->progressCallback(w->bytesWritten);
        }
        return 1;
    }
};

struct ScopedPdfDoc {
    FPDF_DOCUMENT handle{nullptr};

    ScopedPdfDoc() = default;
    explicit ScopedPdfDoc(FPDF_DOCUMENT doc) : handle(doc) {}
    ~ScopedPdfDoc() {
        if (handle) {
            FPDF_CloseDocument(handle);
        }
    }

    ScopedPdfDoc(const ScopedPdfDoc&) = delete;
    ScopedPdfDoc& operator=(const ScopedPdfDoc&) = delete;
    ScopedPdfDoc(ScopedPdfDoc&& other) noexcept : handle(other.handle) {
        other.handle = nullptr;
    }
    ScopedPdfDoc& operator=(ScopedPdfDoc&& other) noexcept {
        if (this != &other) {
            if (handle) {
                FPDF_CloseDocument(handle);
            }
            handle = other.handle;
            other.handle = nullptr;
        }
        return *this;
    }
};

struct ScopedPdfPage {
    FPDF_PAGE handle{nullptr};
    explicit ScopedPdfPage(FPDF_PAGE page) : handle(page) {}
    ~ScopedPdfPage() {
        if (handle) {
            FPDF_ClosePage(handle);
        }
    }
    ScopedPdfPage(const ScopedPdfPage&) = delete;
    ScopedPdfPage& operator=(const ScopedPdfPage&) = delete;
};

OrganizeStatus validateOrganizeSpec(int writeFd,
                                    int primaryPageCount,
                                    const std::vector<PageSpec>& pages,
                                    size_t secondaryBufferCount) {
    if (writeFd < 0 || primaryPageCount <= 0 || pages.empty() || pages.size() > kMaxOrganizedPages) {
        return OrganizeStatus::InvalidSpec;
    }
    if (secondaryBufferCount > kMaxSecondarySources) {
        return OrganizeStatus::TooManySources;
    }

    std::unordered_set<uint64_t> seenPairs;
    seenPairs.reserve(pages.size());
    for (const auto& spec : pages) {
        if (spec.sourceId < 0 || spec.sourceId > static_cast<int>(secondaryBufferCount)) {
            return OrganizeStatus::SourceOutOfRange;
        }
        if (spec.rotationDegrees != 0 && spec.rotationDegrees != 90 &&
            spec.rotationDegrees != 180 && spec.rotationDegrees != 270) {
            return OrganizeStatus::InvalidSpec;
        }
        if (spec.sourceIndex < 0) {
            return OrganizeStatus::InvalidSpec;
        }
        if (spec.sourceId == 0 && spec.sourceIndex >= primaryPageCount) {
            return OrganizeStatus::InvalidSpec;
        }
        const uint64_t pairKey = (static_cast<uint64_t>(static_cast<uint32_t>(spec.sourceId)) << 32) |
                                 static_cast<uint32_t>(spec.sourceIndex);
        if (!seenPairs.insert(pairKey).second) {
            return OrganizeStatus::InvalidSpec;
        }
    }
    return OrganizeStatus::Ok;
}

OrganizeStatus checkPrimaryGuards(FPDF_DOCUMENT doc,
                                  int secRev,
                                  bool isStreamedSource,
                                  const std::shared_ptr<const std::vector<uint8_t>>& sourceBuffer,
                                  const OrganizeOptions& options) {
    if (secRev != -1) {
        const unsigned long perms = FPDF_GetDocPermissions(doc);
        // ISO 32000-1 Table 22 (1-based bits): R3+ requires assemble (bit 11 = 1<<10); R2 requires modify (bit 4 = 1<<3).
        const unsigned long requiredBit = (secRev >= 3) ? (1UL << 10) : (1UL << 3);
        if ((perms & requiredBit) == 0) {
            return OrganizeStatus::PermissionDenied;
        }
    }

    if (FPDF_GetSignatureCount(doc) > 0 && !options.allowInvalidateSignatures) {
        return OrganizeStatus::SignedNotAcknowledged;
    }

    if (secRev != -1 && !options.allowDecrypt) {
        return OrganizeStatus::EncryptedNotAcknowledged;
    }

    if (isStreamedSource || !sourceBuffer || sourceBuffer->empty()) {
        return OrganizeStatus::StreamedSourceUnsupported;
    }

    return OrganizeStatus::Ok;
}

bool pageHasWidgetAnnotation(FPDF_PAGE page) {
    const int annotCount = FPDFPage_GetAnnotCount(page);
    for (int a = 0; a < annotCount; ++a) {
        FPDF_ANNOTATION annot = FPDFPage_GetAnnot(page, a);
        if (!annot) {
            continue;
        }
        const bool isWidget = (FPDFAnnot_GetSubtype(annot) == FPDF_ANNOT_WIDGET);
        FPDFPage_CloseAnnot(annot);
        if (isWidget) {
            return true;
        }
    }
    return false;
}

bool hasSecondaryCatalogEntries(FPDF_DOCUMENT doc,
                                int pageCount,
                                const std::function<void()>& pingProgress) {
    if (FPDFBookmark_GetFirstChild(doc, nullptr) != nullptr) {
        return true;
    }
    if (FPDF_CountNamedDests(doc) > 0) {
        return true;
    }
    for (int p = 0; p < pageCount; ++p) {
        if ((p & 63) == 63) {
            pingProgress();
        }
        if (FPDF_GetPageLabel(doc, p, nullptr, 0) > 2) {
            return true;
        }
    }
    return false;
}

OrganizeStatus loadAndValidateSecondaries(
    const std::vector<std::shared_ptr<const std::vector<uint8_t>>>& secondaryBuffers,
    const std::vector<PageSpec>& pages,
    const std::function<void()>& pingProgress,
    std::vector<ScopedPdfDoc>& outDocs,
    bool& outSecondaryCatalogDropped) {
    outSecondaryCatalogDropped = false;
    const size_t kCount = secondaryBuffers.size();
    outDocs.clear();
    outDocs.reserve(kCount);
    std::vector<int> secPageCounts(kCount, 0);
    std::vector<bool> secondaryUsed(kCount, false);

    for (size_t i = 0; i < kCount; ++i) {
        const auto& buf = secondaryBuffers[i];
        if (!buf || buf->empty()) {
            return OrganizeStatus::SecondaryInvalid;
        }
        FPDF_DOCUMENT rawDoc = FPDF_LoadMemDocument64(buf->data(), buf->size(), nullptr);
        if (!rawDoc) {
            const unsigned long err = FPDF_GetLastError();
            return (err == FPDF_ERR_PASSWORD) ? OrganizeStatus::SecondaryEncrypted
                                              : OrganizeStatus::SecondaryInvalid;
        }
        outDocs.emplace_back(rawDoc);
        if (FPDF_GetSecurityHandlerRevision(rawDoc) != -1) {
            return OrganizeStatus::SecondaryEncrypted;
        }
        const int secPages = FPDF_GetPageCount(rawDoc);
        if (secPages <= 0) {
            return OrganizeStatus::SecondaryInvalid;
        }
        secPageCounts[i] = secPages;
        pingProgress();
    }

    size_t scannedSecondaryPages = 0;
    for (const auto& spec : pages) {
        if (spec.sourceId == 0) {
            continue;
        }
        if ((scannedSecondaryPages & 63) == 63) {
            pingProgress();
        }
        ++scannedSecondaryPages;
        const size_t secIdx = static_cast<size_t>(spec.sourceId - 1);
        if (spec.sourceIndex >= secPageCounts[secIdx]) {
            return OrganizeStatus::InvalidSpec;
        }
        secondaryUsed[secIdx] = true;

        ScopedPdfPage pg(FPDF_LoadPage(outDocs[secIdx].handle, spec.sourceIndex));
        if (!pg.handle) {
            return OrganizeStatus::SecondaryInvalid;
        }
        if (pageHasWidgetAnnotation(pg.handle)) {
            return OrganizeStatus::WidgetPagesUnsupported;
        }
    }

    for (size_t i = 0; i < kCount; ++i) {
        if (secondaryUsed[i] &&
            hasSecondaryCatalogEntries(outDocs[i].handle, secPageCounts[i], pingProgress)) {
            outSecondaryCatalogDropped = true;
            break;
        }
    }
    return OrganizeStatus::Ok;
}

bool importSecondaryRuns(FPDF_DOCUMENT destDoc,
                         const std::vector<PageSpec>& pages,
                         const std::vector<ScopedPdfDoc>& secondaryDocs,
                         const std::function<void()>& pingProgress) {
    constexpr size_t kImportBatchSize = 64;
    size_t i = 0;
    int insertPos = 0;
    std::vector<int> runIndices;
    while (i < pages.size()) {
        if (pages[i].sourceId == 0) {
            ++i;
            ++insertPos;
            continue;
        }
        const int srcId = pages[i].sourceId;
        runIndices.clear();
        while (i < pages.size() && pages[i].sourceId == srcId &&
               runIndices.size() < kImportBatchSize) {
            runIndices.push_back(pages[i].sourceIndex);
            ++i;
        }
        FPDF_DOCUMENT secDoc = secondaryDocs[static_cast<size_t>(srcId - 1)].handle;
        if (!secDoc ||
            !FPDF_ImportPagesByIndex(destDoc,
                                     secDoc,
                                     runIndices.data(),
                                     static_cast<unsigned long>(runIndices.size()),
                                     insertPos)) {
            return false;
        }
        insertPos += static_cast<int>(runIndices.size());
        pingProgress();
    }
    return true;
}

bool applyPageRotations(FPDF_DOCUMENT doc,
                        const std::vector<PageSpec>& pages,
                        const std::function<void()>& pingProgress) {
    for (size_t i = 0; i < pages.size(); ++i) {
        if ((i & 63) == 63) {
            pingProgress();
        }
        const int deg = pages[i].rotationDegrees;
        if (deg == 0) {
            continue;
        }
        ScopedPdfPage pg(FPDF_LoadPage(doc, static_cast<int>(i)));
        if (!pg.handle) {
            return false;
        }
        int cur = FPDFPage_GetRotation(pg.handle);
        if (cur < 0) cur = 0;
        const int delta = deg / 90;
        FPDFPage_SetRotation(pg.handle, (cur + delta) % 4);
    }
    return true;
}

void scanDanglingOutlinesAndLinks(FPDF_DOCUMENT doc,
                                  int pageCount,
                                  const std::function<void()>& pingProgress,
                                  OrganizeResult& result) {
    constexpr int kMaxOutlineNodes = 10000;
    int outlineVisitedCount = 0;
    std::unordered_set<FPDF_BOOKMARK> visitedBookmarks;
    std::queue<FPDF_BOOKMARK> bmQueue;
    for (FPDF_BOOKMARK top = FPDFBookmark_GetFirstChild(doc, nullptr);
         top && outlineVisitedCount < kMaxOutlineNodes;
         top = FPDFBookmark_GetNextSibling(doc, top)) {
        if (visitedBookmarks.insert(top).second) {
            bmQueue.push(top);
            ++outlineVisitedCount;
        } else {
            break;
        }
    }
    while (!bmQueue.empty()) {
        FPDF_BOOKMARK bm = bmQueue.front();
        bmQueue.pop();
        if ((outlineVisitedCount & 63) == 0) {
            pingProgress();
        }

        FPDF_DEST dest = FPDFBookmark_GetDest(doc, bm);
        if (!dest) {
            FPDF_ACTION act = FPDFBookmark_GetAction(bm);
            if (act) {
                dest = FPDFAction_GetDest(doc, act);
            }
        }
        if (dest && FPDFDest_GetDestPageIndex(doc, dest) < 0) {
            ++result.danglingOutlineCount;
        }

        for (FPDF_BOOKMARK child = FPDFBookmark_GetFirstChild(doc, bm);
             child && outlineVisitedCount < kMaxOutlineNodes;
             child = FPDFBookmark_GetNextSibling(doc, child)) {
            if (visitedBookmarks.insert(child).second) {
                bmQueue.push(child);
                ++outlineVisitedCount;
            } else {
                break;
            }
        }
    }
    pingProgress();

    constexpr int kMaxLinkScanAnnotations = 50000;
    int scannedAnnots = 0;
    for (int i = 0; i < pageCount && scannedAnnots < kMaxLinkScanAnnotations; ++i) {
        if ((i & 63) == 0) {
            pingProgress();
        }
        ScopedPdfPage pg(FPDF_LoadPage(doc, i));
        if (!pg.handle) {
            continue;
        }
        const int annotCount = FPDFPage_GetAnnotCount(pg.handle);
        for (int a = 0; a < annotCount && scannedAnnots < kMaxLinkScanAnnotations; ++a) {
            ++scannedAnnots;
            FPDF_ANNOTATION annot = FPDFPage_GetAnnot(pg.handle, a);
            if (!annot) {
                continue;
            }
            if (FPDFAnnot_GetSubtype(annot) == FPDF_ANNOT_LINK) {
                FPDF_LINK link = FPDFAnnot_GetLink(annot);
                if (link) {
                    FPDF_DEST dest = FPDFLink_GetDest(doc, link);
                    if (!dest) {
                        FPDF_ACTION act = FPDFLink_GetAction(link);
                        if (act) {
                            dest = FPDFAction_GetDest(doc, act);
                        }
                    }
                    if (dest && FPDFDest_GetDestPageIndex(doc, dest) < 0) {
                        ++result.danglingLinkCount;
                    }
                }
            }
            FPDFPage_CloseAnnot(annot);
        }
    }
    pingProgress();
}

} // namespace

bool PdfiumDocument::saveAsCopy(int writeFd, bool incremental, uint64_t& outBytesWritten,
                                std::function<void(uint64_t)> progressCallback) {
    outBytesWritten = 0;
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
    if (!m_doc || writeFd < 0) {
        return false;
    }

    int sigs = FPDF_GetSignatureCount(m_doc.get());
    if (sigs > 0 && !incremental) {
        return false;
    }

    FdWriter writer(writeFd, std::move(progressCallback));
    unsigned long flags = incremental ? FPDF_INCREMENTAL : FPDF_NO_INCREMENTAL;
    int res = FPDF_SaveAsCopy(m_doc.get(), &writer, flags);
    if (res == 0 || writer.failed) {
        return false;
    }
    outBytesWritten = writer.bytesWritten;
    return outBytesWritten > 0;
}

namespace {

constexpr unsigned long kMaxRawSignatureAsciiBytes = 4096;
constexpr unsigned long kMaxRawSignatureReasonBytes = 512UL * 1024UL;  // 512 KiB UTF-16LE read cap

std::string truncateUtf8Boundary(const std::string& utf8, size_t maxBytes) {
    if (utf8.size() <= maxBytes) {
        return utf8;
    }
    size_t cut = maxBytes;
    while (cut > 0 && (static_cast<unsigned char>(utf8[cut]) & 0xC0U) == 0x80U) {
        --cut;
    }
    return utf8.substr(0, cut);
}

std::string trimAndCapAscii(const std::string& raw, size_t maxBytes) {
    const size_t nulPos = raw.find('\0');
    const size_t len = (nulPos == std::string::npos) ? raw.size() : nulPos;
    return raw.substr(0, std::min(len, maxBytes));
}

}  // namespace

int PdfiumDocument::signatureCount() const {
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
    if (!m_doc) return 0;
    return FPDF_GetSignatureCount(m_doc.get());
}

bool PdfiumDocument::signatureInfo(int index, SignatureMetadata& out) const {
    out = SignatureMetadata{};
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
    if (!m_doc || index < 0) {
        return false;
    }
    const int total = FPDF_GetSignatureCount(m_doc.get());
    if (total <= 0 || index >= total) {
        return false;
    }
    FPDF_SIGNATURE sig = FPDF_GetSignatureObject(m_doc.get(), index);
    if (!sig) {
        return false;
    }

    out.index = index;

    // 1. ByteRange (four integers; validate bounds/order/non-negativity; failure isolated to this field).
    {
        const unsigned long brCount = FPDFSignatureObj_GetByteRange(sig, nullptr, 0);
        if (brCount == 4UL) {
            int rawBr[4] = {0, 0, 0, 0};
            const unsigned long got = FPDFSignatureObj_GetByteRange(sig, rawBr, 4UL);
            if (got == 4UL) {
                uint64_t maxEnd = kMaxSignatureByteRangeOffset;
                if (!m_isStreamedSource && m_sourceBuffer && !m_sourceBuffer->empty()) {
                    maxEnd = std::min<uint64_t>(m_sourceBuffer->size(), kMaxSignatureByteRangeOffset);
                }
                const int64_t off0 = static_cast<int64_t>(rawBr[0]);
                const int64_t len0 = static_cast<int64_t>(rawBr[1]);
                const int64_t off1 = static_cast<int64_t>(rawBr[2]);
                const int64_t len1 = static_cast<int64_t>(rawBr[3]);
                if (isValidSignatureByteRange(off0, len0, off1, len1, maxEnd)) {
                    out.hasValidByteRange = true;
                    out.byteRange = {off0, len0, off1, len1};
                }
            }
        }
    }

    // 2. SubFilter (7-bit ASCII NUL-terminated; failure isolated to this field).
    {
        const unsigned long sfLen = FPDFSignatureObj_GetSubFilter(sig, nullptr, 0);
        if (sfLen > 1UL && sfLen <= kMaxRawSignatureAsciiBytes) {
            std::string buf(static_cast<size_t>(sfLen), '\0');
            if (FPDFSignatureObj_GetSubFilter(sig, buf.data(), sfLen) == sfLen) {
                out.subFilter = trimAndCapAscii(buf, kMaxSignatureSubFilterBytes);
            }
        }
    }

    // 3. Reason (UTF-16LE NUL-terminated -> UTF-8 capped cleanly at UTF-8 boundary; isolated).
    {
        const unsigned long reasonBytes = FPDFSignatureObj_GetReason(sig, nullptr, 0);
        if (reasonBytes > 2UL && reasonBytes <= kMaxRawSignatureReasonBytes && (reasonBytes % 2UL) == 0UL) {
            std::vector<uint8_t> raw(static_cast<size_t>(reasonBytes), 0);
            if (FPDFSignatureObj_GetReason(sig, raw.data(), reasonBytes) == reasonBytes) {
                const size_t codeUnits = raw.size() / 2;
                std::vector<char16_t> u16;
                u16.reserve(codeUnits);
                for (size_t i = 0; i < codeUnits; ++i) {
                    const char16_t ch = static_cast<char16_t>(
                        static_cast<uint16_t>(raw[2 * i]) |
                        (static_cast<uint16_t>(raw[2 * i + 1]) << 8U));
                    if (ch == 0) {
                        break;
                    }
                    u16.push_back(ch);
                }
                if (!u16.empty()) {
                    const QByteArray utf8 =
                        QString::fromUtf16(u16.data(), static_cast<qsizetype>(u16.size())).toUtf8();
                    out.reason = truncateUtf8Boundary(
                        std::string(utf8.constData(), static_cast<size_t>(utf8.size())),
                        kMaxSignatureReasonBytes);
                }
            }
        }
    }

    // 4. Claimed signing time string (7-bit ASCII NUL-terminated; isolated).
    {
        const unsigned long timeLen = FPDFSignatureObj_GetTime(sig, nullptr, 0);
        if (timeLen > 1UL && timeLen <= kMaxRawSignatureAsciiBytes) {
            std::string buf(static_cast<size_t>(timeLen), '\0');
            if (FPDFSignatureObj_GetTime(sig, buf.data(), timeLen) == timeLen) {
                out.claimedTime = trimAndCapAscii(buf, kMaxSignatureTimeBytes);
            }
        }
    }

    // 5. DocMDP permission (1..3, or 0 if absent/error; isolated).
    {
        const unsigned int perm = FPDFSignatureObj_GetDocMDPPermission(sig);
        out.docMdpPermission = (perm >= 1U && perm <= 3U) ? static_cast<uint32_t>(perm) : 0U;
    }

    // Never call FPDFSignatureObj_GetContents here: the UI reads `/Contents` directly from the file.
    return true;
}

OrganizeResult PdfiumDocument::organizePages(
    const std::vector<PageSpec>& pages,
    int writeFd,
    const OrganizeOptions& options,
    std::function<void(uint64_t)> progressCallback,
    const std::vector<std::shared_ptr<const std::vector<uint8_t>>>& secondaryBuffers) const {
    OrganizeResult result;
    std::lock_guard<std::recursive_mutex> lock(getPdfiumMutex());
    if (!m_doc) {
        result.status = OrganizeStatus::InternalError;
        return result;
    }

    // 1. Validate spec and fd before checking guards, loading secondaries, or touching writeFd.
    const int srcCount = FPDF_GetPageCount(m_doc.get());
    const OrganizeStatus specStatus =
        validateOrganizeSpec(writeFd, srcCount, pages, secondaryBuffers.size());
    if (specStatus != OrganizeStatus::Ok) {
        result.status = specStatus;
        return result;
    }

    // 2. Primary guards in order: permissions -> signatures -> encrypted -> streamed source.
    const int secRev = FPDF_GetSecurityHandlerRevision(m_doc.get());
    const OrganizeStatus guardStatus =
        checkPrimaryGuards(m_doc.get(), secRev, m_isStreamedSource, m_sourceBuffer, options);
    if (guardStatus != OrganizeStatus::Ok) {
        result.status = guardStatus;
        return result;
    }

    auto pingProgress = [&progressCallback]() {
        if (progressCallback) {
            progressCallback(0);
        }
    };

    // 3. Load and validate all secondary sources and refuse /Widget annotations on imported pages.
    std::vector<ScopedPdfDoc> secondaryDocs;
    const OrganizeStatus secStatus = loadAndValidateSecondaries(
        secondaryBuffers, pages, pingProgress, secondaryDocs, result.secondaryCatalogDropped);
    if (secStatus != OrganizeStatus::Ok) {
        result.status = secStatus;
        return result;
    }

    // Determine kept primary pages in output order.
    std::vector<bool> keepPrimary(static_cast<size_t>(srcCount), false);
    std::vector<int> keptPrimaryOrder;
    for (const auto& spec : pages) {
        if (spec.sourceId == 0) {
            keepPrimary[static_cast<size_t>(spec.sourceIndex)] = true;
            keptPrimaryOrder.push_back(spec.sourceIndex);
        }
    }

    // 4. Assemble output either from the primary scratch document (preserving primary catalog/forms)
    //    or into a fresh document when no primary pages are kept.
    ScopedPdfDoc scratchDoc;
    ScopedPdfDoc freshDoc;
    ScopedPdfDoc decryptedDoc;
    FPDF_DOCUMENT docToSave = nullptr;

    if (!keptPrimaryOrder.empty()) {
        result.outputPath = OrganizeOutputPath::PrimaryScratch;
        const char* pwd = m_sourcePassword.empty() ? nullptr : m_sourcePassword.c_str();
        scratchDoc = ScopedPdfDoc(FPDF_LoadMemDocument64(m_sourceBuffer->data(), m_sourceBuffer->size(), pwd));
        if (!scratchDoc.handle || FPDF_GetPageCount(scratchDoc.handle) != srcCount) {
            result.status = OrganizeStatus::InternalError;
            return result;
        }
        pingProgress();

        // 4a. Delete unlisted primary pages from highest index to lowest so remaining indices stay valid.
        for (int i = srcCount - 1; i >= 0; --i) {
            if (!keepPrimary[static_cast<size_t>(i)]) {
                FPDFPage_Delete(scratchDoc.handle, i);
            }
        }
        const int keptCount = static_cast<int>(keptPrimaryOrder.size());
        if (FPDF_GetPageCount(scratchDoc.handle) != keptCount) {
            result.status = OrganizeStatus::InternalError;
            return result;
        }
        pingProgress();

        // 4b. Reorder kept primary pages into their target relative order before inserting secondary runs.
        std::vector<int> postDeleteIndex(static_cast<size_t>(srcCount), -1);
        int nextIdx = 0;
        for (int i = 0; i < srcCount; ++i) {
            if (keepPrimary[static_cast<size_t>(i)]) {
                postDeleteIndex[static_cast<size_t>(i)] = nextIdx++;
            }
        }

        std::vector<int> targetOrder;
        targetOrder.reserve(keptPrimaryOrder.size());
        bool needsMove = false;
        for (int i = 0; i < keptCount; ++i) {
            const int mapped = postDeleteIndex[static_cast<size_t>(keptPrimaryOrder[static_cast<size_t>(i)])];
            if (mapped != i) {
                needsMove = true;
            }
            targetOrder.push_back(mapped);
        }
        if (needsMove &&
            !FPDF_MovePages(scratchDoc.handle,
                            targetOrder.data(),
                            static_cast<unsigned long>(targetOrder.size()),
                            0)) {
            result.status = OrganizeStatus::InternalError;
            return result;
        }

        // 4c. Import contiguous runs of secondary pages at their exact insertion offsets.
        if (!importSecondaryRuns(scratchDoc.handle, pages, secondaryDocs, pingProgress) ||
            FPDF_GetPageCount(scratchDoc.handle) != static_cast<int>(pages.size())) {
            result.status = OrganizeStatus::InternalError;
            return result;
        }

        docToSave = scratchDoc.handle;
    } else {
        result.outputPath = OrganizeOutputPath::FreshCreate;
        freshDoc = ScopedPdfDoc(FPDF_CreateNewDocument());
        if (!freshDoc.handle ||
            !importSecondaryRuns(freshDoc.handle, pages, secondaryDocs, pingProgress) ||
            FPDF_GetPageCount(freshDoc.handle) != static_cast<int>(pages.size())) {
            result.status = OrganizeStatus::InternalError;
            return result;
        }
        docToSave = freshDoc.handle;
    }

    // 5. Apply relative rotations across all output pages (both primary and imported secondary).
    if (!applyPageRotations(docToSave, pages, pingProgress)) {
        result.status = OrganizeStatus::InternalError;
        return result;
    }
    pingProgress();

    // 6. Post-pass: count dangling outlines and /Link annotations.
    scanDanglingOutlinesAndLinks(docToSave, static_cast<int>(pages.size()), pingProgress, result);

    // 7. Save non-incremental copy to writeFd.
    // Note: FPDF_SaveAsCopy on an encrypted scratchDoc preserves /Encrypt, so when allowDecrypt
    // is acknowledged for an encrypted primary source on PrimaryScratch, import into a fresh unencrypted doc.
    if (secRev != -1) {
        if (!keptPrimaryOrder.empty()) {
            decryptedDoc = ScopedPdfDoc(FPDF_CreateNewDocument());
            if (!decryptedDoc.handle ||
                !FPDF_ImportPagesByIndex(decryptedDoc.handle, docToSave, nullptr, 0, 0)) {
                result.status = OrganizeStatus::SaveFailed;
                return result;
            }
            docToSave = decryptedDoc.handle;
        }
        result.catalogEntriesDropped = true;
    }

    FdWriter writer(writeFd, std::move(progressCallback));
    if (FPDF_SaveAsCopy(docToSave, &writer, FPDF_NO_INCREMENTAL) == 0 ||
        writer.failed || writer.bytesWritten == 0) {
        result.status = OrganizeStatus::SaveFailed;
        return result;
    }

    result.status = OrganizeStatus::Ok;
    result.bytesWritten = writer.bytesWritten;
    return result;
}

std::unique_ptr<IDocument> createDocument() {
    return std::make_unique<PdfiumDocument>();
}

} // namespace pdf

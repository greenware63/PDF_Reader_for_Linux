#pragma once

#include "IPage.h"
#include "OutlineTypes.h"
#include "PageOrganizationTypes.h"
#include "PageGeometry.h"
#include "SignatureMetadata.h"
#include <memory>
#include <string>
#include <cstdint>
#include <utility>
#include <vector>
#include <functional>

namespace pdf {

/**
 * @brief Document loading error codes.
 */
enum class DocumentError {
    None,
    FileNotFound,
    InvalidFormat,
    PasswordRequired,
    BadPassword,
    EmptyDocument,
    Unknown
};

/**
 * @brief Pure C++ abstract interface representing a PDF document.
 * Decouples the UI / Viewport layer from PDFium or any future worker process.
 */
class IDocument {
public:
    virtual ~IDocument() = default;

    /**
     * @brief Opens a PDF file from disk without destroying the current document on failure.
     * @param filePath Absolute or relative path to the PDF file.
     * @param password Optional password for encrypted PDFs.
     * @return DocumentError indicating success or the specific failure cause.
     */
    virtual DocumentError loadFromFile(const std::string& filePath, const std::string& password = "") = 0;

    /**
     * @brief Opens a PDF document from an in-memory buffer without destroying current document on failure.
     * @param data Pointer to raw PDF bytes.
     * @param size Size in bytes.
     * @param password Optional password for encrypted PDFs.
     * @return DocumentError indicating success or the specific failure cause.
     */
    virtual DocumentError loadFromMemory(const void* data, size_t size, const std::string& password = "") = 0;

    /**
     * @brief Opens a document from a buffer the caller keeps sharing ownership of, without copying it.
     * The buffer stays alive for as long as the document (or any page of it) does, so the caller can hand
     * the very same immutable bytes to other consumers (e.g. redaction) and be sure they see what is displayed.
     * The default implementation copies via loadFromMemory().
     */
    virtual DocumentError loadFromBuffer(std::shared_ptr<const std::vector<uint8_t>> buffer,
                                         const std::string& password = "") {
        if (!buffer) {
            return loadFromMemory(nullptr, 0, password);
        }
        return loadFromMemory(buffer->data(), buffer->size(), password);
    }

    /**
     * @brief Opens a PDF document from an open read-only file descriptor.
     * For files <= 512 MiB, loads into an immutable pinned heap buffer and closes fd if owned.
     * For files > 512 MiB, streams via pread-backed custom file access without blowing memory budgets.
     * @param fd Open file descriptor.
     * @param password Optional password for encrypted PDFs.
     * @param takeOwnership If true, the document takes ownership and will close fd when done.
     * @return DocumentError indicating success or failure.
     */
    virtual DocumentError loadFromDescriptor(int fd, const std::string& password = "", bool takeOwnership = true) {
        (void)fd; (void)password; (void)takeOwnership;
        return DocumentError::Unknown;
    }

    /**
     * @return Total number of pages in the document.
     */
    virtual int pageCount() const = 0;

    /**
     * @brief Queries page dimensions in PDF points without fully loading/rasterizing the page.
     * @param pageIndex 0-based page index.
     * @return std::pair of {widthPoints, heightPoints}, or {0.0, 0.0} on failure.
     */
    virtual std::pair<double, double> pageSizePoints(int pageIndex) const = 0;

    /**
     * @brief Returns the effective visible box, media box, and intrinsic clockwise rotation.
     */
    virtual PageGeometry pageGeometry(int pageIndex) const = 0;

    /// Returns page geometry with any inherited MediaBox resolved from parent /Pages nodes.
    virtual PageGeometry resolvePageGeometry(int pageIndex) = 0;

    /// Applies a persistent intrinsic clockwise rotation to one page.
    virtual bool setPageRotation(int pageIndex, int rotationDegrees) = 0;

    /// Applies a persistent visible CropBox to one page in PDF user space.
    virtual bool setPageCropBox(int pageIndex, const PageRect& cropBox) = 0;

    /**
     * @brief Loads and returns a page object. Keeps document alive via shared ownership.
     * @param pageIndex 0-based page index.
     * @return Unique pointer to IPage, or nullptr if invalid or failed to load.
     */
    virtual std::unique_ptr<IPage> getPage(int pageIndex) = 0;

    /**
     * @brief Extracts the document outline (table of contents / bookmarks) hierarchy.
     * @return Vector of top-level OutlineItem nodes, each potentially containing nested children.
     */
    virtual std::vector<OutlineItem> getOutline() const = 0;

    /**
     * @brief Gets the page label for a given 0-based page index.
     * If the document does not define page labels, returns a 1-based decimal string (e.g. "1", "2").
     * @param pageIndex 0-based page index.
     * @return String label for the page.
     */
    virtual std::string getPageLabel(int pageIndex) const = 0;

    /**
     * @brief Extracts all page labels for the entire document.
     * @return Vector of string labels matching total pages.
     */
    virtual std::vector<std::string> getPageLabels() const = 0;

    /**
     * @brief Renders a thumbnail miniature of the specified page.
     * @param pageIndex 0-based page index.
     * @param targetWidth Desired thumbnail width in pixels (height scales to maintain aspect ratio).
     * @return PixelBuffer containing the rendered thumbnail.
     */
    virtual PixelBuffer renderThumbnail(int pageIndex, int targetWidth) = 0;

    /**
     * @brief Serializes pages [firstPage, lastPage] (0-based, inclusive) into a standalone PDF in memory.
     * The output keeps text, fonts, vectors and links of the copied pages (no rasterization).
     * @param flatten If true, flattens annotations and form fields into static page graphics.
     * @param mode NormalDisplay or Print.
     * @return true on success; the default implementation does not support extraction.
     */
    virtual bool extractPages(int firstPage, int lastPage, std::vector<uint8_t>& out,
                              bool flatten = false, FlattenMode mode = FlattenMode::NormalDisplay) const {
        (void)firstPage; (void)lastPage; (void)out; (void)flatten; (void)mode;
        return false;
    }

    /**
     * @brief Flattens annotations and form fields on all pages into static page contents.
     * @param mode NormalDisplay or Print.
     * @return FlattenResult.
     */
    virtual FlattenResult flatten(FlattenMode mode = FlattenMode::NormalDisplay) {
        (void)mode;
        return FlattenResult::NothingToDo;
    }

    /**
     * @brief Saves the current document state into an open writable file descriptor.
     * Streams output directly to the descriptor without blowing memory budgets.
     * @param writeFd Writable file descriptor.
     * @param incremental True to perform incremental save (FPDF_INCREMENTAL), false for full rewrite (FPDF_NO_INCREMENTAL).
     * @param outBytesWritten Receives the count of bytes written.
     * @param progressCallback Optional heartbeat callback invoked with bytes written.
     * @return true on success, false if save failed or signatures forbid full rewrite.
     */
    virtual bool saveAsCopy(int writeFd, bool incremental, uint64_t& outBytesWritten,
                            std::function<void(uint64_t)> progressCallback = nullptr) {
        (void)writeFd; (void)incremental; (void)outBytesWritten; (void)progressCallback;
        return false;
    }

    /**
     * @brief Reorders, subsets, rotates, and/or merges pages across documents into a new non-incremental PDF written to writeFd.
     * The live document is never modified.
     * @param pages Declarative output page list (sourceIndex, rotationDegrees, sourceId).
     * @param writeFd Writable file descriptor (caller retains ownership).
     * @param options Guard acknowledgment flags.
     * @param progressCallback Optional heartbeat callback invoked per imported batch and during save/scans.
     * @param secondaryBuffers Optional secondary PDF byte buffers referenced by sourceId 1..K (K <= kMaxSecondarySources).
     * @return OrganizeResult with status, bytes written, dangling/dropped metadata flags, and outputPath.
     */
    virtual OrganizeResult organizePages(
        const std::vector<PageSpec>& pages,
        int writeFd,
        const OrganizeOptions& options = {},
        std::function<void(uint64_t)> progressCallback = nullptr,
        const std::vector<std::shared_ptr<const std::vector<uint8_t>>>& secondaryBuffers = {}) const {
        (void)pages; (void)writeFd; (void)options; (void)progressCallback; (void)secondaryBuffers;
        OrganizeResult result;
        result.status = OrganizeStatus::InternalError;
        return result;
    }

    /**
     * @return Number of digital signatures present in the document.
     */
    virtual int signatureCount() const {
        return 0;
    }

    /**
     * @brief Reads metadata for the @p index-th signature (0-based) using engine accessors.
     * Never returns `/Contents` bytes; accessor errors are isolated per field.
     * @return true if the signature object exists, false if out of range or document closed.
     */
    virtual bool signatureInfo(int index, SignatureMetadata& out) const {
        (void)index;
        (void)out;
        return false;
    }

    /**
     * @brief Closes the open document and releases engine resources.
     */
    virtual void close() = 0;

    /**
     * @return true if a document is currently loaded.
     */
    virtual bool isOpen() const = 0;

    /**
     * @return Last error encountered.
     */
    virtual DocumentError lastError() const = 0;
};

/**
 * @brief Factory function to create the default engine document instance (PDFium).
 */
std::unique_ptr<IDocument> createDocument();

} // namespace pdf

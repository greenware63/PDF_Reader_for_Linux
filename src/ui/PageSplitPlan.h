#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace ui {

/** GUI-free page ranges and output naming for PDF split operations. */
class PageSplitPlan {
public:
    static constexpr size_t kMaxParts = 500;

    struct Part {
        int firstPage{0}; // zero-based, inclusive
        int lastPage{0};  // zero-based, inclusive

        int pageCount() const noexcept { return lastPage - firstPage + 1; }
    };

    static bool parseRanges(const std::string& text, int pageCount,
                            PageSplitPlan& out, std::string* error = nullptr);
    static bool everyNPages(int pageCount, int pagesPerPart,
                            PageSplitPlan& out, std::string* error = nullptr);

    const std::vector<Part>& parts() const noexcept { return m_parts; }
    bool empty() const noexcept { return m_parts.empty(); }

    static std::string sanitizeBaseName(const std::string& baseName);
    /// @p partNumber is one-based; page numbers in the output name are one-based.
    static std::string fileName(const std::string& baseName, size_t partCount,
                                size_t partNumber, const Part& part);

private:
    std::vector<Part> m_parts;
};

} // namespace ui

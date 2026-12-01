#include "PageSplitPlan.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstdint>
#include <set>
#include <string_view>

namespace ui {
namespace {

std::string_view trim(std::string_view value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
        value.remove_prefix(1);
    }
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
        value.remove_suffix(1);
    }
    return value;
}

bool parsePositiveInt(std::string_view text, int& value) {
    text = trim(text);
    if (text.empty()) {
        return false;
    }
    for (const unsigned char ch : text) {
        if (ch < '0' || ch > '9') {
            return false;
        }
    }
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size() && value > 0;
}

void setError(std::string* error, const char* message) {
    if (error) {
        *error = message;
    }
}

size_t digits(size_t value) {
    size_t count = 1;
    while (value >= 10) {
        value /= 10;
        ++count;
    }
    return count;
}

} // namespace

bool PageSplitPlan::parseRanges(const std::string& text, int pageCount,
                                PageSplitPlan& out, std::string* error) {
    out.m_parts.clear();
    if (pageCount <= 0) {
        setError(error, "The source document has no pages to split.");
        return false;
    }
    if (trim(text).empty()) {
        setError(error, "Enter at least one page range.");
        return false;
    }

    std::set<std::pair<int, int>> seen;
    size_t begin = 0;
    while (begin <= text.size()) {
        const size_t comma = text.find(',', begin);
        const size_t end = comma == std::string::npos ? text.size() : comma;
        const std::string_view token = trim(std::string_view(text).substr(begin, end - begin));
        if (token.empty()) {
            out.m_parts.clear();
            setError(error, "Each comma-separated token must name a page or page range.");
            return false;
        }

        const size_t dash = token.find('-');
        int first = 0;
        int last = 0;
        if (dash == std::string_view::npos) {
            if (!parsePositiveInt(token, first)) {
                out.m_parts.clear();
                setError(error, "Page ranges must contain positive page numbers.");
                return false;
            }
            last = first;
        } else {
            if (token.find('-', dash + 1) != std::string_view::npos ||
                !parsePositiveInt(token.substr(0, dash), first) ||
                !parsePositiveInt(token.substr(dash + 1), last)) {
                out.m_parts.clear();
                setError(error, "Use one page number or a range in the form a-b.");
                return false;
            }
            if (first > last) {
                out.m_parts.clear();
                setError(error, "A page range cannot end before it starts.");
                return false;
            }
        }
        if (first > pageCount || last > pageCount) {
            out.m_parts.clear();
            setError(error, "A page number is outside the source document.");
            return false;
        }
        const std::pair<int, int> key{first, last};
        if (!seen.insert(key).second) {
            out.m_parts.clear();
            setError(error, "Duplicate page ranges are not allowed.");
            return false;
        }
        if (out.m_parts.size() >= kMaxParts) {
            out.m_parts.clear();
            setError(error, "A split can contain at most 500 parts.");
            return false;
        }
        out.m_parts.push_back({first - 1, last - 1});

        if (comma == std::string::npos) {
            break;
        }
        begin = comma + 1;
    }
    if (error) {
        error->clear();
    }
    return true;
}

bool PageSplitPlan::everyNPages(int pageCount, int pagesPerPart,
                                PageSplitPlan& out, std::string* error) {
    out.m_parts.clear();
    if (pageCount <= 0 || pagesPerPart <= 0) {
        setError(error, "Page count and pages per part must be positive.");
        return false;
    }
    const int64_t partCount = (static_cast<int64_t>(pageCount) + pagesPerPart - 1) / pagesPerPart;
    if (partCount > static_cast<int64_t>(kMaxParts)) {
        setError(error, "A split can contain at most 500 parts.");
        return false;
    }
    out.m_parts.reserve(static_cast<size_t>(partCount));
    for (int64_t first = 0; first < pageCount; first += pagesPerPart) {
        const int64_t last = std::min<int64_t>(pageCount - 1, first + pagesPerPart - 1);
        out.m_parts.push_back({static_cast<int>(first), static_cast<int>(last)});
    }
    if (error) {
        error->clear();
    }
    return true;
}

std::string PageSplitPlan::sanitizeBaseName(const std::string& baseName) {
    std::string result;
    result.reserve(baseName.size());
    for (const unsigned char ch : baseName) {
        const bool control = ch < 0x20 || ch == 0x7f;
        const bool separatorOrInvalid = ch == '/' || ch == '\\' || ch == ':' || ch == '*' ||
                                        ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|';
        result.push_back(control || separatorOrInvalid ? '_' : static_cast<char>(ch));
    }
    while (!result.empty() && (result.back() == ' ' || result.back() == '.')) {
        result.pop_back();
    }
    while (!result.empty() && (result.front() == ' ' || result.front() == '.')) {
        result.erase(result.begin());
    }
    return result.empty() ? "split" : result;
}

std::string PageSplitPlan::fileName(const std::string& baseName, size_t partCount,
                                   size_t partNumber, const Part& part) {
    if (partCount == 0 || partCount > kMaxParts || partNumber == 0 || partNumber > partCount ||
        part.firstPage < 0 || part.lastPage < part.firstPage) {
        return {};
    }
    const size_t width = std::max<size_t>(2, digits(partCount));
    std::string number = std::to_string(partNumber);
    if (number.size() < width) {
        number.insert(number.begin(), width - number.size(), '0');
    }
    return sanitizeBaseName(baseName) + "_part" + number + "_p" +
           std::to_string(part.firstPage + 1) + "-" +
           std::to_string(part.lastPage + 1) + ".pdf";
}

} // namespace ui

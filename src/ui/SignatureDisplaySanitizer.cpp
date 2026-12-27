#include "ui/SignatureDisplaySanitizer.h"

#include <cctype>
#include <vector>

namespace ui {
namespace {

constexpr uint32_t kReplacementChar = 0xFFFDU;
constexpr uint32_t kHorizontalEllipsis = 0x2026U;

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7FU) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFU) {
        out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0xFFFFU) {
        out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0x10FFFFU) {
        out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
}

bool isCont(uint8_t b) noexcept {
    return (b & 0xC0U) == 0x80U;
}

// Strict RFC 3629 UTF-8 decoding with Unicode maximal-subpart ill-formed error recovery.
uint32_t decodeNextUtf8(std::string_view input, size_t& pos, bool& invalid) noexcept {
    invalid = false;
    const size_t n = input.size();
    const uint8_t b0 = static_cast<uint8_t>(input[pos]);

    if (b0 < 0x80U) {
        ++pos;
        return b0;
    }

    if (b0 >= 0xC2U && b0 <= 0xDFU) {
        if (pos + 1 < n) {
            const uint8_t b1 = static_cast<uint8_t>(input[pos + 1]);
            if (isCont(b1)) {
                pos += 2;
                return (static_cast<uint32_t>(b0 & 0x1FU) << 6U) | static_cast<uint32_t>(b1 & 0x3FU);
            }
        }
        ++pos;
        invalid = true;
        return kReplacementChar;
    }

    if (b0 >= 0xE0U && b0 <= 0xEFU) {
        const uint8_t b1Min = (b0 == 0xE0U) ? 0xA0U : 0x80U;
        const uint8_t b1Max = (b0 == 0xEDU) ? 0x9FU : 0xBFU;
        if (pos + 1 < n) {
            const uint8_t b1 = static_cast<uint8_t>(input[pos + 1]);
            if (b1 >= b1Min && b1 <= b1Max) {
                if (pos + 2 < n) {
                    const uint8_t b2 = static_cast<uint8_t>(input[pos + 2]);
                    if (isCont(b2)) {
                        pos += 3;
                        return (static_cast<uint32_t>(b0 & 0x0FU) << 12U) |
                               (static_cast<uint32_t>(b1 & 0x3FU) << 6U) |
                               static_cast<uint32_t>(b2 & 0x3FU);
                    }
                }
                // Maximal valid 2-byte prefix of an incomplete/broken 3-byte sequence.
                pos += 2;
                invalid = true;
                return kReplacementChar;
            }
        }
        ++pos;
        invalid = true;
        return kReplacementChar;
    }

    if (b0 >= 0xF0U && b0 <= 0xF4U) {
        const uint8_t b1Min = (b0 == 0xF0U) ? 0x90U : 0x80U;
        const uint8_t b1Max = (b0 == 0xF4U) ? 0x8FU : 0xBFU;
        if (pos + 1 < n) {
            const uint8_t b1 = static_cast<uint8_t>(input[pos + 1]);
            if (b1 >= b1Min && b1 <= b1Max) {
                if (pos + 2 < n) {
                    const uint8_t b2 = static_cast<uint8_t>(input[pos + 2]);
                    if (isCont(b2)) {
                        if (pos + 3 < n) {
                            const uint8_t b3 = static_cast<uint8_t>(input[pos + 3]);
                            if (isCont(b3)) {
                                pos += 4;
                                return (static_cast<uint32_t>(b0 & 0x07U) << 18U) |
                                       (static_cast<uint32_t>(b1 & 0x3FU) << 12U) |
                                       (static_cast<uint32_t>(b2 & 0x3FU) << 6U) |
                                       static_cast<uint32_t>(b3 & 0x3FU);
                            }
                        }
                        pos += 3;
                        invalid = true;
                        return kReplacementChar;
                    }
                }
                pos += 2;
                invalid = true;
                return kReplacementChar;
            }
        }
        ++pos;
        invalid = true;
        return kReplacementChar;
    }

    ++pos;
    invalid = true;
    return kReplacementChar;
}

bool isBidiControl(uint32_t cp) noexcept {
    return (cp >= 0x202AU && cp <= 0x202EU) ||  // LRE, RLE, PDF, LRO, RLO
           (cp >= 0x2066U && cp <= 0x2069U) ||  // LRI, RLI, FSI, PDI
           cp == 0x200EU ||                     // LRM
           cp == 0x200FU ||                     // RLM
           cp == 0x061CU;                       // ALM
}

bool isInvisibleChar(uint32_t cp) noexcept {
    return (cp >= 0x200BU && cp <= 0x200DU) ||  // ZWSP, ZWNJ, ZWJ
           (cp >= 0x2060U && cp <= 0x2064U) ||  // Word Joiner + invisible math operators
           cp == 0xFEFFU ||                     // BOM / ZWNBSP
           cp == 0x00ADU ||                     // Soft Hyphen
           cp == 0x034FU ||                     // Combining Grapheme Joiner
           cp == 0x180EU ||                     // Mongolian Vowel Separator
           (cp >= 0xFE00U && cp <= 0xFE0FU) ||  // Variation Selectors 1-16
           (cp >= 0xE0100U && cp <= 0xE01EFU) ||// Variation Selectors Supplement
           (cp >= 0xE0000U && cp <= 0xE007FU);  // Unicode Tag characters
}

bool isLineBreakOrTabControl(uint32_t cp) noexcept {
    return cp == 0x0009U ||  // TAB
           cp == 0x000AU ||  // LF
           cp == 0x000BU ||  // VT
           cp == 0x000CU ||  // FF
           cp == 0x000DU ||  // CR
           cp == 0x0085U ||  // NEL (C1)
           cp == 0x2028U ||  // Unicode Line Separator
           cp == 0x2029U;    // Unicode Paragraph Separator
}

bool isOtherControl(uint32_t cp) noexcept {
    return cp <= 0x001FU || cp == 0x007FU || (cp >= 0x0080U && cp <= 0x009FU);
}

bool isDisplayWhitespace(uint32_t cp) noexcept {
    return cp == 0x0020U ||
           cp == 0x00A0U ||
           cp == 0x1680U ||
           (cp >= 0x2000U && cp <= 0x200AU) ||
           cp == 0x202FU ||
           cp == 0x205FU ||
           cp == 0x3000U;
}

bool isLatinLetter(uint32_t cp) noexcept {
    return (cp >= 0x0041U && cp <= 0x005AU) ||
           (cp >= 0x0061U && cp <= 0x007AU) ||
           (cp >= 0x00C0U && cp <= 0x00D6U) ||
           (cp >= 0x00D8U && cp <= 0x00F6U) ||
           (cp >= 0x00F8U && cp <= 0x024FU) ||
           (cp >= 0x1E00U && cp <= 0x1EFFU);
}

bool isCyrillicLetter(uint32_t cp) noexcept {
    return (cp >= 0x0400U && cp <= 0x052FU) ||
           (cp >= 0x2DE0U && cp <= 0x2DFFU) ||
           (cp >= 0xA640U && cp <= 0xA69FU) ||
           (cp >= 0x1C80U && cp <= 0x1C8FU);
}

bool isGreekLetter(uint32_t cp) noexcept {
    return (cp >= 0x0370U && cp <= 0x03FFU) ||
           (cp >= 0x1F00U && cp <= 0x1FFFU);
}

int hexNibble(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool isCnAttributeType(std::string_view attrType) noexcept {
    if (attrType == "2.5.4.3") {
        return true;
    }
    if (attrType.size() != 2) {
        return false;
    }
    const char c0 = static_cast<char>(std::toupper(static_cast<unsigned char>(attrType[0])));
    const char c1 = static_cast<char>(std::toupper(static_cast<unsigned char>(attrType[1])));
    return c0 == 'C' && c1 == 'N';
}

std::string_view trimAsciiSpaces(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
        sv.remove_suffix(1);
    }
    return sv;
}

}  // namespace

SanitizedDisplayString sanitizeDisplayString(std::string_view rawUtf8, size_t maxCodePoints) {
    SanitizedDisplayString out{};
    std::vector<uint32_t> cleaned;
    cleaned.reserve(rawUtf8.size());

    bool hasLatin = false;
    bool hasCyrillic = false;
    bool hasGreek = false;
    bool pendingSpace = false;

    size_t pos = 0;
    while (pos < rawUtf8.size()) {
        bool invalid = false;
        const uint32_t cp = decodeNextUtf8(rawUtf8, pos, invalid);
        if (invalid) {
            out.hadInvalidUtf8 = true;
            out.wasModified = true;
            if (pendingSpace && !cleaned.empty()) {
                cleaned.push_back(0x0020U);
            }
            pendingSpace = false;
            cleaned.push_back(kReplacementChar);
            continue;
        }

        if (isBidiControl(cp)) {
            out.hadBidi = true;
            out.wasModified = true;
            continue;
        }

        if (isInvisibleChar(cp)) {
            out.hadInvisible = true;
            out.wasModified = true;
            continue;
        }

        if (isLineBreakOrTabControl(cp)) {
            out.hadControls = true;
            out.wasModified = true;
            pendingSpace = true;
            continue;
        }

        if (isOtherControl(cp)) {
            out.hadControls = true;
            out.wasModified = true;
            continue;
        }

        if (isDisplayWhitespace(cp)) {
            if (cp != 0x0020U) {
                out.wasModified = true;
            }
            pendingSpace = true;
            continue;
        }

        if (pendingSpace && !cleaned.empty()) {
            cleaned.push_back(0x0020U);
        }
        pendingSpace = false;

        if (isLatinLetter(cp)) {
            hasLatin = true;
        } else if (isCyrillicLetter(cp)) {
            hasCyrillic = true;
        } else if (isGreekLetter(cp)) {
            hasGreek = true;
        }

        cleaned.push_back(cp);
    }

    out.mixedScripts = hasLatin && (hasCyrillic || hasGreek);

    if (cleaned.size() > maxCodePoints) {
        out.truncated = true;
        out.wasModified = true;
        if (maxCodePoints == 0) {
            cleaned.clear();
        } else if (maxCodePoints == 1) {
            cleaned.assign(1, kHorizontalEllipsis);
        } else {
            cleaned.resize(maxCodePoints - 1);
            while (!cleaned.empty() && cleaned.back() == 0x0020U) {
                cleaned.pop_back();
            }
            cleaned.push_back(kHorizontalEllipsis);
        }
    }

    out.text.reserve(cleaned.size());
    for (uint32_t cp : cleaned) {
        appendUtf8(out.text, cp);
    }

    if (out.text != rawUtf8) {
        out.wasModified = true;
    }

    return out;
}

ExtractedCommonName extractCommonNameFromSubject(std::string_view rawSubjectUtf8, size_t maxCodePoints) {
    ExtractedCommonName result{};
    if (rawSubjectUtf8.empty()) {
        return result;
    }

    auto fallbackToFullSubject = [&]() -> ExtractedCommonName {
        ExtractedCommonName fb{};
        fb.extractedCn = false;
        fb.sanitized = sanitizeDisplayString(rawSubjectUtf8, maxCodePoints);
        fb.displayName = fb.sanitized.text;
        return fb;
    };

    std::vector<std::string> cnValues;
    size_t pos = 0;
    const size_t n = rawSubjectUtf8.size();

    while (pos < n) {
        while (pos < n && (rawSubjectUtf8[pos] == ' ' || rawSubjectUtf8[pos] == '\t')) {
            ++pos;
        }
        if (pos >= n) {
            break;
        }

        // Parse attribute type up to '='.
        const size_t typeStart = pos;
        while (pos < n && rawSubjectUtf8[pos] != '=' &&
               rawSubjectUtf8[pos] != ',' && rawSubjectUtf8[pos] != '+') {
            ++pos;
        }
        if (pos >= n || rawSubjectUtf8[pos] != '=') {
            return fallbackToFullSubject();
        }
        const std::string_view attrType = trimAsciiSpaces(rawSubjectUtf8.substr(typeStart, pos - typeStart));
        if (attrType.empty()) {
            return fallbackToFullSubject();
        }

        ++pos;  // consume '='
        while (pos < n && (rawSubjectUtf8[pos] == ' ' || rawSubjectUtf8[pos] == '\t')) {
            ++pos;
        }

        std::string value;
        bool parseOk = true;
        bool isBerHex = false;

        if (pos < n && rawSubjectUtf8[pos] == '#') {
            // Hex-encoded BER attribute value: advance to next unescaped separator; cannot decode CN directly.
            isBerHex = true;
            ++pos;
            while (pos < n && rawSubjectUtf8[pos] != ',' && rawSubjectUtf8[pos] != '+') {
                ++pos;
            }
        } else if (pos < n && rawSubjectUtf8[pos] == '"') {
            // Quoted RFC 1779 value.
            ++pos;
            bool closed = false;
            while (pos < n) {
                const char ch = rawSubjectUtf8[pos];
                if (ch == '"') {
                    ++pos;
                    closed = true;
                    break;
                }
                if (ch == '\\') {
                    if (pos + 1 >= n) {
                        parseOk = false;
                        break;
                    }
                    if (pos + 2 < n) {
                        const int hi = hexNibble(rawSubjectUtf8[pos + 1]);
                        const int lo = hexNibble(rawSubjectUtf8[pos + 2]);
                        if (hi >= 0 && lo >= 0) {
                            value.push_back(static_cast<char>((hi << 4) | lo));
                            pos += 3;
                            continue;
                        }
                    }
                    value.push_back(rawSubjectUtf8[pos + 1]);
                    pos += 2;
                    continue;
                }
                value.push_back(ch);
                ++pos;
            }
            if (!closed || !parseOk) {
                return fallbackToFullSubject();
            }
            while (pos < n && (rawSubjectUtf8[pos] == ' ' || rawSubjectUtf8[pos] == '\t')) {
                ++pos;
            }
            if (pos < n && rawSubjectUtf8[pos] != ',' && rawSubjectUtf8[pos] != '+') {
                return fallbackToFullSubject();
            }
        } else {
            // Standard RFC 2253 / OpenSSL oneline attribute value with backslash escapes.
            size_t minKeepLen = 0;
            while (pos < n) {
                const char ch = rawSubjectUtf8[pos];
                if (ch == ',' || ch == '+') {
                    break;
                }
                if (ch == '\\') {
                    if (pos + 1 >= n) {
                        return fallbackToFullSubject();
                    }
                    if (pos + 2 < n) {
                        const int hi = hexNibble(rawSubjectUtf8[pos + 1]);
                        const int lo = hexNibble(rawSubjectUtf8[pos + 2]);
                        if (hi >= 0 && lo >= 0) {
                            value.push_back(static_cast<char>((hi << 4) | lo));
                            minKeepLen = value.size();
                            pos += 3;
                            continue;
                        }
                    }
                    value.push_back(rawSubjectUtf8[pos + 1]);
                    minKeepLen = value.size();
                    pos += 2;
                    continue;
                }
                value.push_back(ch);
                ++pos;
            }
            // Trim unescaped trailing spaces/tabs before the RDN/AVA delimiter.
            while (value.size() > minKeepLen && (value.back() == ' ' || value.back() == '\t')) {
                value.pop_back();
            }
        }

        if (isCnAttributeType(attrType)) {
            if (isBerHex) {
                return fallbackToFullSubject();
            }
            cnValues.push_back(std::move(value));
        }

        if (pos < n) {
            if (rawSubjectUtf8[pos] == ',' || rawSubjectUtf8[pos] == '+') {
                ++pos;
                if (pos >= n) {
                    // Trailing separator with no following AVA -> malformed.
                    return fallbackToFullSubject();
                }
            } else {
                return fallbackToFullSubject();
            }
        }
    }

    if (cnValues.size() != 1) {
        return fallbackToFullSubject();
    }

    SanitizedDisplayString sanCn = sanitizeDisplayString(cnValues[0], maxCodePoints);
    if (sanCn.text.empty()) {
        return fallbackToFullSubject();
    }

    result.extractedCn = true;
    result.displayName = sanCn.text;
    result.sanitized = std::move(sanCn);
    return result;
}

}  // namespace ui

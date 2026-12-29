#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace ui {

inline constexpr size_t kDefaultMaxDisplayCodePoints = 256;
inline constexpr size_t kMaxCombiningMarksPerBase = 3;

/// Result of sanitizing untrusted PDF or X.509 certificate text for plain-text UI display.
/// Pure C++20, zero Qt dependencies. Never interprets markup.
struct SanitizedDisplayString {
    std::string text;
    bool wasModified{false};
    bool hadControls{false};
    bool hadBidi{false};
    bool hadInvisible{false};
    bool hadExcessCombiningMarks{false};
    bool mixedScripts{false};
    bool truncated{false};
    bool hadInvalidUtf8{false};

    [[nodiscard]] bool hasAnyNotice() const noexcept {
        return wasModified || hadControls || hadBidi || hadInvisible || hadExcessCombiningMarks ||
               mixedScripts || truncated || hadInvalidUtf8;
    }
};

/// Strictly decodes @p rawUtf8 (replacing invalid byte sequences with U+FFFD), removes C0/C1 controls
/// (converting newlines and tabs to ASCII spaces), strips all Unicode bidirectional controls and
/// invisible/zero-width/tag/variation-selector characters, collapses runs of whitespace to single
/// ASCII spaces (trimming ends), flags mixed Latin + Cyrillic/Greek lookalike scripts, and caps the
/// result to @p maxCodePoints Unicode scalar values (appending U+2026 when truncated).
[[nodiscard]] SanitizedDisplayString sanitizeDisplayString(
    std::string_view rawUtf8,
    size_t maxCodePoints = kDefaultMaxDisplayCodePoints);

/// Result of extracting Common Name (CN) from an RFC 2253 / OpenSSL oneline subject string.
struct ExtractedCommonName {
    std::string displayName;
    bool extractedCn{false};
    SanitizedDisplayString sanitized;
};

/// Parses an RFC 2253 / OpenSSL oneline X.509 subject string, properly handling escaped commas (`\,`),
/// escaped plus signs (`\+`), hex escapes (`\XX`), and quoted values, and returns the sanitized `CN`
/// (or OID `2.5.4.3`). If no unambiguous, valid, non-empty `CN` can be extracted, falls back to the
/// full sanitized subject string (`extractedCn == false`).
[[nodiscard]] ExtractedCommonName extractCommonNameFromSubject(
    std::string_view rawSubjectUtf8,
    size_t maxCodePoints = kDefaultMaxDisplayCodePoints);

}  // namespace ui

#include "sig/ContentsExtractor.h"
#include "sig/ByteRangeValidator.h"

#include <algorithm>
#include <array>

namespace pdf::sig {
namespace {

constexpr uint64_t kMaxRawGapBytes = static_cast<uint64_t>(kMaxCmsBlobBytes) * 4ULL + 2ULL;

bool isPdfWhitespace(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f';
}

int hexNibble(uint8_t c) {
    if (c >= '0' && c <= '9') return static_cast<int>(c - '0');
    if (c >= 'A' && c <= 'F') return static_cast<int>(c - 'A' + 10);
    if (c >= 'a' && c <= 'f') return static_cast<int>(c - 'a' + 10);
    return -1;
}

// Parses only the outer DER tag + definite length to determine exact outer element length
// for stripping trailing zero-padding from the PDF `/Contents` hex placeholder.
ContentsExtractStatus parseOuterDerLength(const std::vector<uint8_t>& decoded, size_t& outTotalLen) {
    outTotalLen = 0;
    if (decoded.empty()) {
        return ContentsExtractStatus::EmptyContents;
    }

    size_t pos = 0;
    const uint8_t tag0 = decoded[pos++];
    if ((tag0 & 0x1FU) == 0x1FU) {
        size_t tagContCount = 0;
        bool terminated = false;
        while (pos < decoded.size()) {
            const uint8_t b = decoded[pos++];
            ++tagContCount;
            if (tagContCount > 4) {
                return ContentsExtractStatus::DerHeaderInvalid;
            }
            if ((b & 0x80U) == 0) {
                terminated = true;
                break;
            }
        }
        if (!terminated) {
            return ContentsExtractStatus::DerHeaderInvalid;
        }
    }

    if (pos >= decoded.size()) {
        return ContentsExtractStatus::DerHeaderInvalid;
    }

    const uint8_t lenByte = decoded[pos++];
    if (lenByte == 0x80U) {
        return ContentsExtractStatus::IndefiniteLengthUnsupported;
    }

    uint64_t contentLen = 0;
    if (lenByte < 0x80U) {
        contentLen = lenByte;
    } else {
        const size_t nBytes = static_cast<size_t>(lenByte & 0x7FU);
        if (nBytes == 0 || nBytes > 4 || nBytes > decoded.size() - pos) {
            return ContentsExtractStatus::DerHeaderInvalid;
        }
        for (size_t i = 0; i < nBytes; ++i) {
            contentLen = (contentLen << 8U) | static_cast<uint64_t>(decoded[pos++]);
        }
    }

    if (contentLen > static_cast<uint64_t>(decoded.size() - pos)) {
        return ContentsExtractStatus::DerDeclaredLengthExceedsBuffer;
    }

    outTotalLen = pos + static_cast<size_t>(contentLen);
    return ContentsExtractStatus::Ok;
}

}  // namespace

// Implements docs/SIGNATURE_VERIFICATION_RFC.md
// (Decision 3: Hard Input Limits; Decision 4: ByteRange & Signature-Wrapping Defenses).
ContentsExtractResult extractContentsFromGap(IPositionalReader& reader,
                                             const ByteRange& br,
                                             uint64_t fileSize) {
    ContentsExtractResult result{};

    const ByteRangeValidationResult vr = validateByteRange(br, fileSize);
    result.byteRangeStatus = vr.status;
    if (!vr.ok()) {
        result.status = ContentsExtractStatus::InvalidByteRange;
        return result;
    }

    if (vr.gapLength < 2) {
        result.status = ContentsExtractStatus::GapTooSmall;
        return result;
    }

    if (vr.gapLength > kMaxRawGapBytes) {
        result.status = ContentsExtractStatus::DecodedSizeExceedsLimit;
        return result;
    }

    std::vector<uint8_t> decoded;
    const size_t estimated = static_cast<size_t>(
        std::min<uint64_t>(vr.gapLength / 2ULL, static_cast<uint64_t>(kMaxCmsBlobBytes)));
    decoded.reserve(estimated);

    std::array<uint8_t, kDigestChunkBytes> chunk{};
    bool haveHighNibble = false;
    int highNibble = 0;

    uint64_t processed = 0;
    while (processed < vr.gapLength) {
        const size_t toRead = static_cast<size_t>(
            std::min<uint64_t>(vr.gapLength - processed, static_cast<uint64_t>(chunk.size())));
        const size_t got = reader.readAt(vr.gapOffset + processed, chunk.data(), toRead);
        if (got != toRead) {
            result.status = ContentsExtractStatus::ReadFailed;
            return result;
        }

        for (size_t i = 0; i < got; ++i) {
            const uint64_t gapIndex = processed + static_cast<uint64_t>(i);
            const uint8_t b = chunk[i];

            if (gapIndex == 0) {
                if (b != '<') {
                    result.status = ContentsExtractStatus::MissingOpenDelimiter;
                    return result;
                }
                continue;
            }
            if (gapIndex == vr.gapLength - 1) {
                if (b != '>') {
                    result.status = ContentsExtractStatus::MissingCloseDelimiter;
                    return result;
                }
                continue;
            }

            if (isPdfWhitespace(b)) {
                continue;
            }

            const int nib = hexNibble(b);
            if (nib < 0) {
                result.status = ContentsExtractStatus::InvalidHexCharacter;
                return result;
            }

            if (!haveHighNibble) {
                highNibble = nib;
                haveHighNibble = true;
            } else {
                if (decoded.size() >= kMaxCmsBlobBytes) {
                    result.status = ContentsExtractStatus::DecodedSizeExceedsLimit;
                    return result;
                }
                decoded.push_back(static_cast<uint8_t>((highNibble << 4) | nib));
                haveHighNibble = false;
            }
        }

        processed += static_cast<uint64_t>(got);
    }

    if (haveHighNibble) {
        result.status = ContentsExtractStatus::OddHexDigits;
        return result;
    }

    if (decoded.empty()) {
        result.status = ContentsExtractStatus::EmptyContents;
        return result;
    }

    size_t outerTotalLen = 0;
    const ContentsExtractStatus derStatus = parseOuterDerLength(decoded, outerTotalLen);
    if (derStatus != ContentsExtractStatus::Ok) {
        result.status = derStatus;
        return result;
    }

    for (size_t i = outerTotalLen; i < decoded.size(); ++i) {
        if (decoded[i] != 0x00U) {
            result.status = ContentsExtractStatus::NonZeroTrailingPadding;
            return result;
        }
    }

    result.rawDecodedBytes = decoded.size();
    result.strippedZeroPaddingBytes = decoded.size() - outerTotalLen;
    decoded.resize(outerTotalLen);
    result.derBytes = std::move(decoded);
    result.status = ContentsExtractStatus::Ok;
    return result;
}

IntegrityStatus mapExtractFailureToIntegrity(ContentsExtractStatus status) noexcept {
    switch (status) {
        case ContentsExtractStatus::Ok:
            return IntegrityStatus::Intact;
        case ContentsExtractStatus::IndefiniteLengthUnsupported:
            return IntegrityStatus::UnsupportedEncoding;
        case ContentsExtractStatus::EmptyContents:
        case ContentsExtractStatus::DecodedSizeExceedsLimit:
        case ContentsExtractStatus::DerHeaderInvalid:
        case ContentsExtractStatus::DerDeclaredLengthExceedsBuffer:
            return IntegrityStatus::MalformedCms;
        case ContentsExtractStatus::InvalidByteRange:
        case ContentsExtractStatus::ReadFailed:
        case ContentsExtractStatus::GapTooSmall:
        case ContentsExtractStatus::MissingOpenDelimiter:
        case ContentsExtractStatus::MissingCloseDelimiter:
        case ContentsExtractStatus::InvalidHexCharacter:
        case ContentsExtractStatus::OddHexDigits:
        case ContentsExtractStatus::NonZeroTrailingPadding:
            return IntegrityStatus::WrappingMismatch;
    }
    return IntegrityStatus::MalformedCms;
}

}  // namespace pdf::sig

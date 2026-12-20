#include "sig/DerBoundsScanner.h"

#include <algorithm>
#include <array>

namespace pdf::sig {

// Zero-allocation iterative DER bounds scanner implementing
// docs/SIGNATURE_VERIFICATION_RFC.md (Decision 3: Hard Input Limits).
DerBoundsResult scanDerBounds(const uint8_t* data, size_t size) {
    DerBoundsResult result{};

    if (data == nullptr || size == 0) {
        result.status = DerBoundsStatus::EmptyInput;
        return result;
    }
    if (size > kMaxCmsBlobBytes) {
        result.status = DerBoundsStatus::ExceedsMaxBytes;
        return result;
    }

    struct Frame {
        size_t pos = 0;
        size_t end = 0;
        size_t depth = 0;
    };

    // Depth 0 is the root buffer; constructed containers occupy depths 1..kMaxAsn1NestingDepth.
    std::array<Frame, kMaxAsn1NestingDepth + 1> stack{};
    size_t sp = 0;
    stack[sp++] = Frame{0, size, 0};

    size_t rootElementCount = 0;

    while (sp > 0) {
        Frame& cur = stack[sp - 1];
        if (cur.pos == cur.end) {
            --sp;
            continue;
        }

        if (cur.depth == 0 && rootElementCount >= 1) {
            result.status = DerBoundsStatus::TrailingBytesAfterRoot;
            return result;
        }

        const uint8_t tag0 = data[cur.pos++];
        if ((tag0 & 0xDFU) == 0x00U) {
            result.status = DerBoundsStatus::InvalidZeroTag;
            return result;
        }
        const bool constructed = (tag0 & 0x20U) != 0;

        if ((tag0 & 0x1FU) == 0x1FU) {
            size_t tagContCount = 0;
            uint32_t tagNumber = 0;
            bool terminated = false;
            bool leadingZeroCont = false;
            while (cur.pos < cur.end) {
                const uint8_t b = data[cur.pos++];
                ++tagContCount;
                if (tagContCount == 1 && (b & 0x7FU) == 0U) {
                    leadingZeroCont = true;
                }
                if (tagContCount > 4) {
                    result.status = DerBoundsStatus::TruncatedTagOrLength;
                    return result;
                }
                tagNumber = (tagNumber << 7U) | static_cast<uint32_t>(b & 0x7FU);
                if ((b & 0x80U) == 0) {
                    terminated = true;
                    break;
                }
            }
            if (!terminated) {
                result.status = DerBoundsStatus::TruncatedTagOrLength;
                return result;
            }
            if (leadingZeroCont || tagNumber < 31U) {
                result.status = DerBoundsStatus::NonMinimalTagEncoding;
                return result;
            }
        }

        if (cur.pos >= cur.end) {
            result.status = DerBoundsStatus::TruncatedTagOrLength;
            return result;
        }

        const uint8_t lenByte = data[cur.pos++];
        if (lenByte == 0x80U) {
            result.status = DerBoundsStatus::IndefiniteLengthUnsupported;
            return result;
        }

        uint64_t elemLen = 0;
        if (lenByte < 0x80U) {
            elemLen = lenByte;
        } else {
            const size_t nBytes = static_cast<size_t>(lenByte & 0x7FU);
            if (nBytes == 0 || nBytes > 4) {
                result.status = DerBoundsStatus::LengthBytesOverflow;
                return result;
            }
            if (nBytes > cur.end - cur.pos) {
                result.status = DerBoundsStatus::TruncatedTagOrLength;
                return result;
            }
            const uint8_t firstLenByte = data[cur.pos];
            for (size_t i = 0; i < nBytes; ++i) {
                elemLen = (elemLen << 8U) | static_cast<uint64_t>(data[cur.pos++]);
            }
            if (firstLenByte == 0x00U || elemLen < 0x80U) {
                result.status = DerBoundsStatus::NonMinimalLength;
                return result;
            }
        }

        if (elemLen > static_cast<uint64_t>(cur.end - cur.pos)) {
            result.status = DerBoundsStatus::DeclaredLengthExceedsParent;
            return result;
        }

        const size_t contentStart = cur.pos;
        const size_t contentEnd = contentStart + static_cast<size_t>(elemLen);
        const size_t parentDepth = cur.depth;
        cur.pos = contentEnd;

        ++result.elementCount;
        if (parentDepth == 0) {
            ++rootElementCount;
            result.rootTotalLength = contentEnd;
        }

        if (constructed) {
            const size_t nextDepth = parentDepth + 1;
            if (nextDepth > kMaxAsn1NestingDepth) {
                result.status = DerBoundsStatus::MaxDepthExceeded;
                return result;
            }
            result.maxDepth = std::max(result.maxDepth, nextDepth);
            stack[sp++] = Frame{contentStart, contentEnd, nextDepth};
        }
    }

    result.status = DerBoundsStatus::Valid;
    return result;
}

bool isUnsupportedDerEncoding(DerBoundsStatus status) noexcept {
    switch (status) {
        case DerBoundsStatus::IndefiniteLengthUnsupported:
        case DerBoundsStatus::NonMinimalLength:
        case DerBoundsStatus::NonMinimalTagEncoding:
            return true;
        default:
            return false;
    }
}

IntegrityStatus mapDerBoundsToIntegrity(DerBoundsStatus status) noexcept {
    if (status == DerBoundsStatus::Valid) {
        return IntegrityStatus::Intact;
    }
    return isUnsupportedDerEncoding(status) ? IntegrityStatus::UnsupportedEncoding
                                            : IntegrityStatus::MalformedCms;
}

}  // namespace pdf::sig

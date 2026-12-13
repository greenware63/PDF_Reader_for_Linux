#include "sig/ByteRangeValidator.h"

namespace pdf::sig {

// Implements docs/SIGNATURE_VERIFICATION_RFC.md
// (Decision 4: ByteRange & Signature-Wrapping Defenses).
ByteRangeValidationResult validateByteRange(const ByteRange& br, uint64_t fileSize) {
    ByteRangeValidationResult result{};

    if (fileSize == 0) {
        result.status = ByteRangeStatus::FileSizeInvalid;
        return result;
    }
    if (fileSize > kMaxSignedPdfBytes) {
        result.status = ByteRangeStatus::FileSizeExceedsLimit;
        return result;
    }
    if (br.off0 < 0 || br.off1 < 0) {
        result.status = ByteRangeStatus::NegativeOffset;
        return result;
    }
    if (br.off0 != 0) {
        result.status = ByteRangeStatus::FirstOffsetNonZero;
        return result;
    }
    if (br.len0 <= 0 || br.len1 <= 0) {
        result.status = ByteRangeStatus::NonPositiveLength;
        return result;
    }

    const uint64_t r0End = static_cast<uint64_t>(br.len0);
    const uint64_t r1Start = static_cast<uint64_t>(br.off1);
    const uint64_t r1Len = static_cast<uint64_t>(br.len1);

    // Ranges must be strictly ordered with a positive gap between them for `<hex>` /Contents.
    if (r0End >= r1Start) {
        result.status = ByteRangeStatus::RangesOverlapOrNotOrdered;
        return result;
    }

    // Overflow-safe bounds check against fileSize.
    if (r1Start > fileSize || r1Len > fileSize - r1Start) {
        result.status = ByteRangeStatus::OutOfFileBounds;
        return result;
    }

    result.status = ByteRangeStatus::Valid;
    result.gapOffset = r0End;
    result.gapLength = r1Start - r0End;
    result.signedEnd = r1Start + r1Len;
    return result;
}

ByteRangeValidationResult validateByteRangeVector(const std::vector<int64_t>& raw, uint64_t fileSize) {
    if (raw.size() != 4) {
        ByteRangeValidationResult result{};
        result.status = ByteRangeStatus::WrongElementCount;
        return result;
    }
    const ByteRange br{raw[0], raw[1], raw[2], raw[3]};
    return validateByteRange(br, fileSize);
}

}  // namespace pdf::sig

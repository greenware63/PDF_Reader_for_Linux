#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace pdf {

inline constexpr size_t kMaxSignatureMetadataEntries = 64;
inline constexpr size_t kMaxSignatureSubFilterBytes = 128;
inline constexpr size_t kMaxSignatureReasonBytes = 1024;
inline constexpr size_t kMaxSignatureTimeBytes = 128;
inline constexpr uint64_t kMaxSignatureByteRangeOffset = 512ULL * 1024ULL * 1024ULL;  // 512 MiB

// Validates a four-element PDF signature ByteRange tuple [off0, len0, off1, len1]:
// must be non-negative, start at 0, have positive non-overlapping lengths, and stay within maxEnd.
inline bool isValidSignatureByteRange(int64_t off0,
                                      int64_t len0,
                                      int64_t off1,
                                      int64_t len1,
                                      uint64_t maxEnd = kMaxSignatureByteRangeOffset) noexcept {
    if (maxEnd == 0 || maxEnd > kMaxSignatureByteRangeOffset) {
        return false;
    }
    if (off0 != 0 || len0 <= 0 || off1 <= 0 || len1 <= 0) {
        return false;
    }
    const uint64_t uOff0 = static_cast<uint64_t>(off0);
    const uint64_t uLen0 = static_cast<uint64_t>(len0);
    const uint64_t uOff1 = static_cast<uint64_t>(off1);
    const uint64_t uLen1 = static_cast<uint64_t>(len1);
    if (uOff0 > maxEnd || uLen0 > maxEnd - uOff0) {
        return false;
    }
    if (uOff0 + uLen0 >= uOff1) {
        return false;
    }
    if (uOff1 > maxEnd || uLen1 > maxEnd - uOff1) {
        return false;
    }
    return true;
}

// Signature metadata extracted by PDFium in the isolated worker (never carries `/Contents` bytes).
// All strings are UTF-8 and byte-length capped.
struct SignatureMetadata {
    int index{0};
    bool hasValidByteRange{false};
    std::array<int64_t, 4> byteRange{0, 0, 0, 0};
    std::string subFilter;
    std::string reason;
    std::string claimedTime;
    uint32_t docMdpPermission{0};  // 0 = absent/unknown, 1..3 = DocMDP /P value

    [[nodiscard]] bool isValidForWire() const noexcept {
        if (index < 0 || static_cast<size_t>(index) >= kMaxSignatureMetadataEntries) {
            return false;
        }
        if (subFilter.size() > kMaxSignatureSubFilterBytes ||
            reason.size() > kMaxSignatureReasonBytes ||
            claimedTime.size() > kMaxSignatureTimeBytes) {
            return false;
        }
        if (docMdpPermission > 3U) {
            return false;
        }
        if (hasValidByteRange) {
            return isValidSignatureByteRange(byteRange[0], byteRange[1], byteRange[2], byteRange[3]);
        }
        for (int64_t v : byteRange) {
            if (v != 0) {
                return false;
            }
        }
        return true;
    }

    bool operator==(const SignatureMetadata& o) const noexcept {
        return index == o.index &&
               hasValidByteRange == o.hasValidByteRange &&
               byteRange == o.byteRange &&
               subFilter == o.subFilter &&
               reason == o.reason &&
               claimedTime == o.claimedTime &&
               docMdpPermission == o.docMdpPermission;
    }

    bool operator!=(const SignatureMetadata& o) const noexcept {
        return !(*this == o);
    }
};

}  // namespace pdf

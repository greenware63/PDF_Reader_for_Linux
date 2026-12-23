#pragma once

#include "sig/SignatureTypes.h"

#include <cstddef>
#include <cstdint>

namespace pdf::sig {

// Abstract positional-read source (e.g., pread over a retained open-time descriptor in Slice 1b).
class IPositionalReader {
public:
    virtual ~IPositionalReader() = default;

    // Reads up to `length` bytes starting at `offset` into `dst`.
    // Returns the number of bytes actually read (< length indicates EOF or I/O error).
    virtual size_t readAt(uint64_t offset, uint8_t* dst, size_t length) = 0;
};

// Reads the ByteRange gap [off0 + len0, off1), enforces `<` ... `>` delimiters, hex digits + PDF whitespace,
// decoded size <= kMaxCmsBlobBytes, and strips trailing 0x00 padding after the outer DER element length
// (rejecting any non-zero trailing bytes). Follows docs/SIGNATURE_VERIFICATION_RFC.md
// (Decision 3: Hard Input Limits; Decision 4: ByteRange & Signature-Wrapping Defenses).
ContentsExtractResult extractContentsFromGap(IPositionalReader& reader,
                                             const ByteRange& br,
                                             uint64_t fileSize);

// Maps a ContentsExtractStatus failure to IntegrityStatus:
//   - IndefiniteLengthUnsupported -> UnsupportedEncoding (unverifiable BER, not red Invalid)
//   - EmptyContents / DecodedSizeExceedsLimit / DerHeaderInvalid / DerDeclaredLengthExceedsBuffer -> MalformedCms
//   - ByteRange / delimiter / hex / trailing-padding violations -> WrappingMismatch
IntegrityStatus mapExtractFailureToIntegrity(ContentsExtractStatus status) noexcept;

}  // namespace pdf::sig

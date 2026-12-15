#pragma once

#include "sig/SignatureTypes.h"

#include <cstddef>
#include <cstdint>

namespace pdf::sig {

// Zero-allocation DER pre-parse bounds scanner enforcing docs/SIGNATURE_VERIFICATION_RFC.md
// (Decision 3: Hard Input Limits): size <= kMaxCmsBlobBytes, nesting depth <= kMaxAsn1NestingDepth (32),
// minimal definite lengths only (BER indefinite lengths rejected as IndefiniteLengthUnsupported,
// non-minimal lengths rejected as NonMinimalLength), no Universal tag 0x00/0x20 (InvalidZeroTag),
// minimal high-tag-number encodings only (NonMinimalTagEncoding), and all declared child lengths
// strictly contained within their parent container.
DerBoundsResult scanDerBounds(const uint8_t* data, size_t size);

}  // namespace pdf::sig

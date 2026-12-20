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

// Returns true when `status` represents valid BER rejected only by our strict DER policy
// (indefinite lengths, non-minimal lengths, non-minimal high-tag encodings) rather than
// structurally malformed ASN.1/CMS data.
bool isUnsupportedDerEncoding(DerBoundsStatus status) noexcept;

// Maps a non-Valid DerBoundsStatus to IntegrityStatus::UnsupportedEncoding (unverifiable BER)
// or IntegrityStatus::MalformedCms (provably malformed CMS).
IntegrityStatus mapDerBoundsToIntegrity(DerBoundsStatus status) noexcept;

}  // namespace pdf::sig

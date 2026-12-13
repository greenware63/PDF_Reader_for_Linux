#pragma once

#include "sig/SignatureTypes.h"

#include <cstdint>
#include <vector>

namespace pdf::sig {

// Validates a PDF signature /ByteRange tuple against the file size following
// docs/SIGNATURE_VERIFICATION_RFC.md (Decision 4: ByteRange & Signature-Wrapping Defenses).
ByteRangeValidationResult validateByteRange(const ByteRange& br, uint64_t fileSize);

// Validates a raw integer array extracted from PDFium/PDF (must have exactly 4 entries).
ByteRangeValidationResult validateByteRangeVector(const std::vector<int64_t>& raw, uint64_t fileSize);

}  // namespace pdf::sig

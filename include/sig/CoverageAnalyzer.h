#pragma once

#include "sig/SignatureTypes.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pdf::sig {

struct SignatureCoverageInput {
    bool byteRangeValid = false;
    uint64_t signedEnd = 0;  // off1 + len1
    IntegrityStatus integrity = IntegrityStatus::InvalidDigest;
    SignerTrustStatus trust = SignerTrustStatus::ChainError;
    std::string signerDisplayName;
};

struct SignatureCoverageResult {
    CoverageStatus status = CoverageStatus::UnverifiedByteRange;
    uint64_t uncoveredTrailingBytes = 0;
    std::string laterSignerName;
};

struct DocumentCoverageSummary {
    std::vector<SignatureCoverageResult> perSignature;
    bool signatureCountExceedsCap = false;
};

inline constexpr uint64_t kMaxBenignWhitespaceTailBytes = 4;

// Caller-supplied description of the uncovered tail bytes `[signedEnd, fileSize)` after the
// last signed range. A tail of at most kMaxBenignWhitespaceTailBytes (4) containing only PDF
// whitespace is treated as covering the whole document rather than post-signing modification.
struct TrailingTailInfo {
    uint64_t length = 0;
    bool whitespaceOnly = false;
};

// Returns true iff every byte in [data, data + len) is PDF whitespace (SP, HT, LF, CR, FF, NUL).
bool isPdfWhitespaceTail(const uint8_t* data, size_t len);

// Pure ByteRange coverage and later-signer trust arithmetic following
// docs/SIGNATURE_VERIFICATION_RFC.md (Decision 5: Modification Detection, Multi-Signature Coverage
// & DocMDP Scope; Decision 1: Hidden-signature cap rule).
DocumentCoverageSummary analyzeDocumentCoverage(const std::vector<SignatureCoverageInput>& signatures,
                                                uint64_t fileSize,
                                                size_t totalSignatureCount,
                                                const TrailingTailInfo& trailingTail = {});

}  // namespace pdf::sig

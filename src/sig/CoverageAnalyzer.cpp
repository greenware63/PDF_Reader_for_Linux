#include "sig/CoverageAnalyzer.h"

#include <algorithm>

namespace pdf::sig {
namespace {

bool isIntactForCoverage(const SignatureCoverageInput& s) {
    return s.byteRangeValid &&
           (s.integrity == IntegrityStatus::Intact ||
            s.integrity == IntegrityStatus::WeakSha1 ||
            s.integrity == IntegrityStatus::WeakKey);
}

bool isTrustedForExtension(const SignatureCoverageInput& s) {
    return s.byteRangeValid &&
           s.integrity == IntegrityStatus::Intact &&
           s.trust == SignerTrustStatus::TrustedSystemRoot;
}

}  // namespace

bool isPdfWhitespaceTail(const uint8_t* data, size_t len) {
    if (len == 0) return true;
    if (data == nullptr) return false;
    for (size_t i = 0; i < len; ++i) {
        const uint8_t c = data[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != '\f' && c != '\0') {
            return false;
        }
    }
    return true;
}

// Implements docs/SIGNATURE_VERIFICATION_RFC.md
// (Decision 5: Modification Detection, Multi-Signature Coverage & DocMDP Scope;
// Decision 1: Hidden-signature cap rule).
DocumentCoverageSummary analyzeDocumentCoverage(const std::vector<SignatureCoverageInput>& signatures,
                                                uint64_t fileSize,
                                                size_t totalSignatureCount,
                                                const TrailingTailInfo& trailingTail) {
    DocumentCoverageSummary summary{};
    summary.signatureCountExceedsCap = (totalSignatureCount > kMaxSignaturesPerDocument);
    summary.perSignature.resize(signatures.size());

    auto reachesEffectiveEof = [&](uint64_t signedEnd) -> bool {
        if (fileSize == 0 || signedEnd > fileSize) {
            return false;
        }
        if (signedEnd == fileSize) {
            return true;
        }
        const uint64_t gap = fileSize - signedEnd;
        return trailingTail.whitespaceOnly &&
               trailingTail.length > 0 &&
               trailingTail.length <= kMaxBenignWhitespaceTailBytes &&
               gap == trailingTail.length;
    };

    // Find the largest signedEnd covered by any intact signature, and inspect all intact
    // signatures whose ByteRange reaches effective EOF (exact EOF or <=4 B PDF whitespace tail).
    uint64_t maxIntactEnd = 0;
    bool hasIntactEofCover = false;
    bool allIntactEofCoversTrusted = true;
    std::string lastTrustedEofSigner;
    std::string lastUntrustedEofSigner;

    for (const auto& sig : signatures) {
        if (!isIntactForCoverage(sig) || sig.signedEnd > fileSize) {
            continue;
        }
        maxIntactEnd = std::max(maxIntactEnd, sig.signedEnd);
        if (reachesEffectiveEof(sig.signedEnd)) {
            hasIntactEofCover = true;
            if (isTrustedForExtension(sig)) {
                lastTrustedEofSigner = sig.signerDisplayName;
            } else {
                allIntactEofCoversTrusted = false;
                lastUntrustedEofSigner = sig.signerDisplayName;
            }
        }
    }

    for (size_t i = 0; i < signatures.size(); ++i) {
        const auto& sig = signatures[i];
        auto& out = summary.perSignature[i];

        if (!sig.byteRangeValid || sig.signedEnd > fileSize || fileSize == 0) {
            out.status = CoverageStatus::UnverifiedByteRange;
            out.uncoveredTrailingBytes = 0;
            continue;
        }

        if (reachesEffectiveEof(sig.signedEnd)) {
            out.status = CoverageStatus::WholeDocument;
            out.uncoveredTrailingBytes = 0;
            continue;
        }

        if (hasIntactEofCover && maxIntactEnd > sig.signedEnd) {
            if (allIntactEofCoversTrusted) {
                out.status = CoverageStatus::ExtendedByLaterTrustedSignature;
                out.laterSignerName = lastTrustedEofSigner;
            } else {
                out.status = CoverageStatus::ExtendedByLaterUntrustedSignature;
                out.laterSignerName = lastUntrustedEofSigner;
            }
            out.uncoveredTrailingBytes = 0;
            continue;
        }

        const uint64_t coveredEnd = std::max(sig.signedEnd, maxIntactEnd);
        out.status = CoverageStatus::ModifiedAfterSigning;
        out.uncoveredTrailingBytes = (fileSize > coveredEnd) ? (fileSize - coveredEnd) : 0;
    }

    return summary;
}

}  // namespace pdf::sig

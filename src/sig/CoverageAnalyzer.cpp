#include "sig/CoverageAnalyzer.h"

#include <algorithm>

namespace pdf::sig {
namespace {

bool isIntactForCoverage(const SignatureCoverageInput& s) {
    return s.byteRangeValid &&
           (s.integrity == IntegrityStatus::Intact || s.integrity == IntegrityStatus::WeakSha1);
}

bool isTrustedForExtension(const SignatureCoverageInput& s) {
    return s.byteRangeValid &&
           s.integrity == IntegrityStatus::Intact &&
           s.trust == SignerTrustStatus::TrustedSystemRoot;
}

}  // namespace

// Implements docs/SIGNATURE_VERIFICATION_RFC.md
// (Decision 5: Modification Detection, Multi-Signature Coverage & DocMDP Scope;
// Decision 1: Hidden-signature cap rule).
DocumentCoverageSummary analyzeDocumentCoverage(const std::vector<SignatureCoverageInput>& signatures,
                                                uint64_t fileSize,
                                                size_t totalSignatureCount) {
    DocumentCoverageSummary summary{};
    summary.signatureCountExceedsCap = (totalSignatureCount > kMaxSignaturesPerDocument);
    summary.perSignature.resize(signatures.size());

    // Find the largest signedEnd covered by any intact signature, and inspect all intact
    // signatures whose ByteRange reaches EOF (`signedEnd == fileSize`).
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
        if (sig.signedEnd == fileSize && fileSize > 0) {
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

        if (sig.signedEnd == fileSize) {
            out.status = CoverageStatus::WholeDocument;
            out.uncoveredTrailingBytes = 0;
            continue;
        }

        if (hasIntactEofCover && maxIntactEnd == fileSize && maxIntactEnd > sig.signedEnd) {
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

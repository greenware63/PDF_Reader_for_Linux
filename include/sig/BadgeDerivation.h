#pragma once

#include "sig/SignatureTypes.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace pdf::sig {

struct BadgeInput {
    IntegrityStatus integrity = IntegrityStatus::InvalidDigest;
    SignerTrustStatus trust = SignerTrustStatus::ChainError;
    RevocationStatus revocation = RevocationStatus::NotCheckedOffline;
    SigningTimeKind signingTimeKind = SigningTimeKind::None;
    EvalTimeBasis evalTimeBasis = EvalTimeBasis::CurrentSystemTime;
    std::string signingTimeText;
    CoverageStatus coverage = CoverageStatus::UnverifiedByteRange;
    uint64_t uncoveredTrailingBytes = 0;
    std::string laterSignerName;
    size_t totalSignatureCount = 1;
};

struct BadgeResult {
    TopLevelBadge badge = TopLevelBadge::Invalid;
    std::string badgeLabel;
    std::string offlineNotice;
    std::string integrityText;
    std::string trustText;
    std::string revocationText;
    std::string timeBasisText;
    std::string coverageText;
    std::string truncationWarning;
};

// Pure table-driven badge and user-facing wording derivation following
// docs/SIGNATURE_VERIFICATION_RFC.md (Decision 1: Status Vocabulary & Exact User-Facing Wording).
BadgeResult deriveSignatureBadge(const BadgeInput& input);

}  // namespace pdf::sig

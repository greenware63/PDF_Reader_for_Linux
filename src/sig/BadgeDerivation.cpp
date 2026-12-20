#include "sig/BadgeDerivation.h"

#include <array>

namespace pdf::sig {
namespace {

struct IntegrityRow {
    IntegrityStatus status;
    TopLevelBadge severity;
    const char* wording;
};

struct TrustRow {
    SignerTrustStatus status;
    TopLevelBadge severity;
    const char* wording;
};

struct RevocationRow {
    RevocationStatus status;
    TopLevelBadge severity;
    const char* wording;
};

struct CoverageRow {
    CoverageStatus status;
    TopLevelBadge severity;
};

// Table-driven mappings from docs/SIGNATURE_VERIFICATION_RFC.md
// (Decision 1: Status Vocabulary & Exact User-Facing Wording, updated in T60 to separate
// provably broken red Invalid from neutral CannotVerify).
constexpr std::array<IntegrityRow, 13> kIntegrityTable = {{
    {IntegrityStatus::Intact, TopLevelBadge::VerifiedOffline, "Signed bytes intact"},
    {IntegrityStatus::InvalidDigest, TopLevelBadge::Invalid, "Document was altered or signature is corrupt"},
    {IntegrityStatus::WrappingMismatch, TopLevelBadge::Invalid, "Invalid signature structure (ByteRange mismatch)"},
    {IntegrityStatus::MalformedCms, TopLevelBadge::Invalid, "Signature data is malformed or corrupt"},
    {IntegrityStatus::UnsupportedAlgorithm, TopLevelBadge::CannotVerify,
     "Signature uses an unsupported cryptographic algorithm that this viewer cannot verify — this does not mean the signature is invalid"},
    {IntegrityStatus::WeakSha1, TopLevelBadge::ValidWithWarnings, "Signature uses deprecated SHA-1 digest"},
    {IntegrityStatus::DocumentChangedOnDisk, TopLevelBadge::ValidWithWarnings,
     "Document changed on disk — signatures not verified"},
    {IntegrityStatus::InvalidContentType, TopLevelBadge::Invalid,
     "Signature signed content-type attribute is missing or invalid"},
    {IntegrityStatus::UnsupportedEncoding, TopLevelBadge::CannotVerify,
     "Signature uses an unsupported encoding (non-DER / BER) that this viewer cannot verify — this does not mean the signature is invalid"},
    {IntegrityStatus::UnsupportedLegacyCms, TopLevelBadge::CannotVerify,
     "Signature uses a legacy CMS format without signed attributes that this viewer cannot verify — this does not mean the signature is invalid"},
    {IntegrityStatus::UnsupportedSubFilter, TopLevelBadge::CannotVerify,
     "Signature uses an unsupported signature format (SubFilter) that this viewer cannot verify — this does not mean the signature is invalid"},
    {IntegrityStatus::WeakAlgorithm, TopLevelBadge::CannotVerify,
     "Signature uses a weak algorithm (MD5) that this viewer does not verify — this does not mean the signature is invalid"},
    {IntegrityStatus::WeakKey, TopLevelBadge::ValidWithWarnings,
     "Signature is intact, but uses a weak signing key (below minimum key strength)"},
}};

constexpr std::array<TrustRow, 9> kTrustTable = {{
    {SignerTrustStatus::TrustedSystemRoot, TopLevelBadge::VerifiedOffline, "Signer certificate chains to system roots"},
    {SignerTrustStatus::UnknownIssuer, TopLevelBadge::ValidWithWarnings,
     "Signer identity could not be verified (issuer not in system trust store)"},
    {SignerTrustStatus::SelfSigned, TopLevelBadge::ValidWithWarnings, "Self-signed certificate (untrusted)"},
    {SignerTrustStatus::ExpiredAtEvalTime, TopLevelBadge::ValidWithWarnings,
     "Signer certificate expired at evaluation time"},
    {SignerTrustStatus::NotYetValidAtEvalTime, TopLevelBadge::ValidWithWarnings,
     "Signer certificate not yet valid at evaluation time — check your system clock"},
    {SignerTrustStatus::InvalidKeyUsage, TopLevelBadge::Invalid, "Certificate is not authorized for signing"},
    {SignerTrustStatus::ChainError, TopLevelBadge::Invalid, "Certificate chain validation failed"},
    {SignerTrustStatus::WeakChain, TopLevelBadge::ValidWithWarnings,
     "Certificate chain uses a weak key or digest algorithm"},
    {SignerTrustStatus::NotEvaluated, TopLevelBadge::CannotVerify, "Certificate trust was not evaluated"},
}};

constexpr std::array<RevocationRow, 3> kRevocationTable = {{
    {RevocationStatus::NotCheckedOffline, TopLevelBadge::VerifiedOffline,
     "Revocation status not checked (offline verification only)"},
    {RevocationStatus::CheckedEmbeddedGood, TopLevelBadge::VerifiedOffline,
     "Revocation checked from embedded document data (offline; no live network fetch)"},
    {RevocationStatus::CheckedEmbeddedRevoked, TopLevelBadge::Invalid,
     "Signer certificate is revoked (embedded revocation data)"},
}};

constexpr std::array<CoverageRow, 5> kCoverageTable = {{
    {CoverageStatus::WholeDocument, TopLevelBadge::VerifiedOffline},
    {CoverageStatus::ExtendedByLaterTrustedSignature, TopLevelBadge::VerifiedOffline},
    {CoverageStatus::ExtendedByLaterUntrustedSignature, TopLevelBadge::ValidWithWarnings},
    {CoverageStatus::ModifiedAfterSigning, TopLevelBadge::ValidWithWarnings},
    {CoverageStatus::UnverifiedByteRange, TopLevelBadge::Invalid},
}};

int badgeRank(TopLevelBadge b) {
    switch (b) {
        case TopLevelBadge::VerifiedOffline:
            return 0;
        case TopLevelBadge::ValidWithWarnings:
            return 1;
        case TopLevelBadge::CannotVerify:
            return 2;
        case TopLevelBadge::Invalid:
            return 3;
    }
    return 3;
}

TopLevelBadge worstBadge(TopLevelBadge a, TopLevelBadge b) {
    return (badgeRank(a) >= badgeRank(b)) ? a : b;
}

const IntegrityRow& lookupIntegrity(IntegrityStatus s) {
    for (const auto& row : kIntegrityTable) {
        if (row.status == s) return row;
    }
    return kIntegrityTable[1];
}

const TrustRow& lookupTrust(SignerTrustStatus s) {
    for (const auto& row : kTrustTable) {
        if (row.status == s) return row;
    }
    return kTrustTable[6];
}

const RevocationRow& lookupRevocation(RevocationStatus s) {
    for (const auto& row : kRevocationTable) {
        if (row.status == s) return row;
    }
    return kRevocationTable[0];
}

const CoverageRow& lookupCoverage(CoverageStatus s) {
    for (const auto& row : kCoverageTable) {
        if (row.status == s) return row;
    }
    return kCoverageTable[4];
}

std::string formatTimeBasis(const BadgeInput& input) {
    const std::string timeVal = input.signingTimeText.empty() ? "unknown" : input.signingTimeText;
    switch (input.signingTimeKind) {
        case SigningTimeKind::VerifiedTimestamp:
            if (input.evalTimeBasis == EvalTimeBasis::VerifiedTimestamp) {
                return "Verified timestamp: " + timeVal +
                       " (TSA trusted; certificate validity evaluated at this timestamp)";
            }
            return "Verified timestamp: " + timeVal +
                   " (certificate validity evaluated at current system time)";
        case SigningTimeKind::ClaimedTimeOnly:
            return "Claimed signing time: " + timeVal +
                   " (unverified; certificate validity evaluated at current system time)";
        case SigningTimeKind::UntrustedTimestamp:
            return "Untrusted timestamp: " + timeVal +
                   " (certificate validity evaluated at current system time)";
        case SigningTimeKind::None:
            return "No signing time (certificate validity evaluated at current system time)";
    }
    return "No signing time (certificate validity evaluated at current system time)";
}

std::string formatCoverage(const BadgeInput& input) {
    const std::string signerLabel = input.laterSignerName.empty() ? "unknown signer" : input.laterSignerName;
    switch (input.coverage) {
        case CoverageStatus::WholeDocument:
            return "Covers the entire document";
        case CoverageStatus::ExtendedByLaterTrustedSignature:
            return "Signed revision intact; extended by a later trusted signature from " + signerLabel;
        case CoverageStatus::ExtendedByLaterUntrustedSignature:
            return "Signed revision intact; extended by a later untrusted signature from " + signerLabel;
        case CoverageStatus::ModifiedAfterSigning:
            return "Signed revision intact, but " + std::to_string(input.uncoveredTrailingBytes) +
                   " uncovered bytes follow the last intact signature";
        case CoverageStatus::UnverifiedByteRange:
            return "Invalid signature structure (ByteRange mismatch)";
    }
    return "Invalid signature structure (ByteRange mismatch)";
}

const char* badgeLabelFor(TopLevelBadge b) {
    switch (b) {
        case TopLevelBadge::VerifiedOffline:
            return "Signature Intact (Offline)";
        case TopLevelBadge::ValidWithWarnings:
            return "Signature Unverified / Warning";
        case TopLevelBadge::CannotVerify:
            return "Signature Cannot Be Verified";
        case TopLevelBadge::Invalid:
            return "Invalid Signature";
    }
    return "Invalid Signature";
}

}  // namespace

BadgeResult deriveSignatureBadge(const BadgeInput& input) {
    BadgeResult out{};
    out.offlineNotice = "Offline check only — revocation is not checked.";

    const auto& integrityRow = lookupIntegrity(input.integrity);
    const auto& trustRow = lookupTrust(input.trust);
    const auto& revocationRow = lookupRevocation(input.revocation);
    const auto& coverageRow = lookupCoverage(input.coverage);

    out.integrityText = integrityRow.wording;
    out.trustText = trustRow.wording;
    out.revocationText = revocationRow.wording;
    out.timeBasisText = formatTimeBasis(input);
    out.coverageText = formatCoverage(input);

    if (input.totalSignatureCount > kMaxSignaturesPerDocument) {
        out.truncationWarning =
            "Only the first 64 signatures were verified; additional signatures were not checked";
    }

    if (input.integrity == IntegrityStatus::DocumentChangedOnDisk) {
        out.badge = TopLevelBadge::ValidWithWarnings;
        out.badgeLabel = badgeLabelFor(out.badge);
        return out;
    }

    TopLevelBadge combined = integrityRow.severity;
    combined = worstBadge(combined, trustRow.severity);
    combined = worstBadge(combined, revocationRow.severity);
    combined = worstBadge(combined, coverageRow.severity);
    if (input.totalSignatureCount > kMaxSignaturesPerDocument) {
        combined = worstBadge(combined, TopLevelBadge::ValidWithWarnings);
    }

    out.badge = combined;
    out.badgeLabel = badgeLabelFor(out.badge);
    return out;
}

}  // namespace pdf::sig

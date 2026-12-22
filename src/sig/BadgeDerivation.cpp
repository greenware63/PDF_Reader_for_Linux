#include "sig/BadgeDerivation.h"

#include <array>

namespace pdf::sig {
namespace {

struct IntegrityMapping {
    TopLevelBadge severity;
    const char* wording;
    bool known = true;
};

struct TrustMapping {
    TopLevelBadge severity;
    const char* wording;
    bool known = true;
};

struct RevocationMapping {
    TopLevelBadge severity;
    const char* wording;
    bool known = true;
};

struct CoverageMapping {
    TopLevelBadge severity;
    bool known = true;
};

// Explicit named unknown-value fallbacks: never index tables by position, and never
// escalate unknown/out-of-range enum values to red Invalid (always CannotVerify).
constexpr IntegrityMapping kUnknownIntegrityMapping{
    TopLevelBadge::CannotVerify,
    "Unknown signature integrity status — cannot be verified (this does not mean the signature is invalid)",
    false,
};

constexpr TrustMapping kUnknownTrustMapping{
    TopLevelBadge::CannotVerify,
    "Unknown certificate trust status — cannot be verified (this does not mean the signature is invalid)",
    false,
};

constexpr RevocationMapping kUnknownRevocationMapping{
    TopLevelBadge::CannotVerify,
    "Unknown revocation status — cannot be verified (this does not mean the signature is invalid)",
    false,
};

constexpr CoverageMapping kUnknownCoverageMapping{
    TopLevelBadge::CannotVerify,
    false,
};

// Explicit enumerator-keyed mappings from docs/SIGNATURE_VERIFICATION_RFC.md
// (Decision 1: Status Vocabulary & Exact User-Facing Wording, updated in T60).
// Every switch below omits `default:` so adding an enumerator triggers -Wswitch,
// and reordering any enum cannot silently change a mapping.
constexpr IntegrityMapping mapIntegrity(IntegrityStatus s) noexcept {
    switch (s) {
        case IntegrityStatus::Intact:
            return {TopLevelBadge::VerifiedOffline, "Signed bytes intact"};
        case IntegrityStatus::InvalidDigest:
            return {TopLevelBadge::Invalid, "Document was altered or signature is corrupt"};
        case IntegrityStatus::WrappingMismatch:
            return {TopLevelBadge::Invalid, "Invalid signature structure (ByteRange mismatch)"};
        case IntegrityStatus::MalformedCms:
            return {TopLevelBadge::Invalid, "Signature data is malformed or corrupt"};
        case IntegrityStatus::UnsupportedAlgorithm:
            return {TopLevelBadge::CannotVerify,
                    "Signature uses an unsupported cryptographic algorithm that this viewer cannot verify — this does not mean the signature is invalid"};
        case IntegrityStatus::WeakSha1:
            return {TopLevelBadge::ValidWithWarnings, "Signature uses deprecated SHA-1 digest"};
        case IntegrityStatus::DocumentChangedOnDisk:
            return {TopLevelBadge::CannotVerify,
                    "Document changed on disk — signatures cannot be verified; reopen the document to verify (this does not mean the signature is invalid)"};
        case IntegrityStatus::InvalidContentType:
            return {TopLevelBadge::Invalid, "Signature signed content-type attribute is missing or invalid"};
        case IntegrityStatus::UnsupportedEncoding:
            return {TopLevelBadge::CannotVerify,
                    "Signature uses an unsupported encoding (non-DER / BER) that this viewer cannot verify — this does not mean the signature is invalid"};
        case IntegrityStatus::UnsupportedLegacyCms:
            return {TopLevelBadge::CannotVerify,
                    "Signature uses a legacy CMS format without signed attributes that this viewer cannot verify — this does not mean the signature is invalid"};
        case IntegrityStatus::UnsupportedSubFilter:
            return {TopLevelBadge::CannotVerify,
                    "Signature uses an unsupported signature format (SubFilter) that this viewer cannot verify — this does not mean the signature is invalid"};
        case IntegrityStatus::WeakAlgorithm:
            return {TopLevelBadge::CannotVerify,
                    "Signature uses a weak algorithm (MD5) that this viewer does not verify — this does not mean the signature is invalid"};
        case IntegrityStatus::WeakKey:
            return {TopLevelBadge::ValidWithWarnings,
                    "Signature is intact, but uses a weak signing key (below minimum key strength)"};
    }
    return kUnknownIntegrityMapping;
}

constexpr TrustMapping mapTrust(SignerTrustStatus s) noexcept {
    switch (s) {
        case SignerTrustStatus::TrustedSystemRoot:
            return {TopLevelBadge::VerifiedOffline, "Signer certificate chains to system roots"};
        case SignerTrustStatus::UnknownIssuer:
            return {TopLevelBadge::ValidWithWarnings,
                    "Signer identity could not be verified (issuer not in system trust store)"};
        case SignerTrustStatus::SelfSigned:
            return {TopLevelBadge::ValidWithWarnings, "Self-signed certificate (untrusted)"};
        case SignerTrustStatus::ExpiredAtEvalTime:
            return {TopLevelBadge::ValidWithWarnings, "Signer certificate expired at evaluation time"};
        case SignerTrustStatus::NotYetValidAtEvalTime:
            return {TopLevelBadge::ValidWithWarnings,
                    "Signer certificate not yet valid at evaluation time — check your system clock"};
        case SignerTrustStatus::InvalidKeyUsage:
            return {TopLevelBadge::ValidWithWarnings, "Certificate is not authorized for signing"};
        case SignerTrustStatus::ChainError:
            return {TopLevelBadge::ValidWithWarnings, "Certificate chain could not be validated"};
        case SignerTrustStatus::WeakChain:
            return {TopLevelBadge::ValidWithWarnings,
                    "Certificate chain uses a weak key or digest algorithm"};
        case SignerTrustStatus::NotEvaluated:
            return {TopLevelBadge::CannotVerify, "Certificate trust was not evaluated"};
        case SignerTrustStatus::CertSignatureInvalid:
            return {TopLevelBadge::Invalid, "Certificate signature is cryptographically invalid"};
    }
    return kUnknownTrustMapping;
}

constexpr RevocationMapping mapRevocation(RevocationStatus s) noexcept {
    switch (s) {
        case RevocationStatus::NotCheckedOffline:
            return {TopLevelBadge::VerifiedOffline,
                    "Revocation status not checked (offline verification only)"};
        case RevocationStatus::CheckedEmbeddedGood:
            return {TopLevelBadge::VerifiedOffline,
                    "Revocation checked from embedded document data (offline; no live network fetch)"};
        case RevocationStatus::CheckedEmbeddedRevoked:
            return {TopLevelBadge::Invalid, "Signer certificate is revoked (embedded revocation data)"};
    }
    return kUnknownRevocationMapping;
}

constexpr CoverageMapping mapCoverage(CoverageStatus s) noexcept {
    switch (s) {
        case CoverageStatus::WholeDocument:
            return {TopLevelBadge::VerifiedOffline};
        case CoverageStatus::ExtendedByLaterTrustedSignature:
            return {TopLevelBadge::VerifiedOffline};
        case CoverageStatus::ExtendedByLaterUntrustedSignature:
            return {TopLevelBadge::ValidWithWarnings};
        case CoverageStatus::ModifiedAfterSigning:
            return {TopLevelBadge::ValidWithWarnings};
        case CoverageStatus::UnverifiedByteRange:
            return {TopLevelBadge::Invalid};
    }
    return kUnknownCoverageMapping;
}

constexpr int badgeRank(TopLevelBadge b) noexcept {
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
    // Unknown top-level badge falls back to CannotVerify rank, never red Invalid.
    return 2;
}

constexpr const char* badgeLabelFor(TopLevelBadge b) noexcept {
    switch (b) {
        case TopLevelBadge::VerifiedOffline:
            return "Signature intact (offline check)";
        case TopLevelBadge::ValidWithWarnings:
            return "Signature intact, with warnings";
        case TopLevelBadge::CannotVerify:
            return "Signature cannot be verified";
        case TopLevelBadge::Invalid:
            return "Signature invalid";
    }
    return "Signature cannot be verified";
}

// Compile-time completeness checks verifying that:
// 1. Each explicit enumerator list matches the enum count constant in SignatureTypes.h.
// 2. Every value in [0, Count) maps to a known entry (no gaps, no silent fallback).
// 3. Out-of-range values fall back to CannotVerify, never red Invalid.
template <typename Enum, size_t N, typename MapFn>
consteval bool verifyEnumMappingComplete(const std::array<Enum, N>& allValues, MapFn mapFn) {
    for (size_t i = 0; i < N; ++i) {
        for (size_t j = i + 1; j < N; ++j) {
            if (allValues[i] == allValues[j]) return false;
        }
        const auto m = mapFn(allValues[i]);
        if (!m.known) return false;
        const auto byOrd = mapFn(static_cast<Enum>(i));
        if (!byOrd.known) return false;
    }
    const auto outOfRange = mapFn(static_cast<Enum>(N));
    return !outOfRange.known && outOfRange.severity == TopLevelBadge::CannotVerify;
}

constexpr std::array<IntegrityStatus, kIntegrityStatusCount> kAllIntegrityStatuses = {{
    IntegrityStatus::Intact,
    IntegrityStatus::InvalidDigest,
    IntegrityStatus::WrappingMismatch,
    IntegrityStatus::MalformedCms,
    IntegrityStatus::UnsupportedAlgorithm,
    IntegrityStatus::WeakSha1,
    IntegrityStatus::DocumentChangedOnDisk,
    IntegrityStatus::InvalidContentType,
    IntegrityStatus::UnsupportedEncoding,
    IntegrityStatus::UnsupportedLegacyCms,
    IntegrityStatus::UnsupportedSubFilter,
    IntegrityStatus::WeakAlgorithm,
    IntegrityStatus::WeakKey,
}};
static_assert(kAllIntegrityStatuses.size() == kIntegrityStatusCount,
              "IntegrityStatus count mismatch in BadgeDerivation");
static_assert(verifyEnumMappingComplete(kAllIntegrityStatuses, mapIntegrity),
              "IntegrityStatus mapping incomplete or fallback not CannotVerify");

constexpr std::array<SignerTrustStatus, kSignerTrustStatusCount> kAllTrustStatuses = {{
    SignerTrustStatus::TrustedSystemRoot,
    SignerTrustStatus::UnknownIssuer,
    SignerTrustStatus::SelfSigned,
    SignerTrustStatus::ExpiredAtEvalTime,
    SignerTrustStatus::NotYetValidAtEvalTime,
    SignerTrustStatus::InvalidKeyUsage,
    SignerTrustStatus::ChainError,
    SignerTrustStatus::WeakChain,
    SignerTrustStatus::NotEvaluated,
    SignerTrustStatus::CertSignatureInvalid,
}};
static_assert(kAllTrustStatuses.size() == kSignerTrustStatusCount,
              "SignerTrustStatus count mismatch in BadgeDerivation");
static_assert(verifyEnumMappingComplete(kAllTrustStatuses, mapTrust),
              "SignerTrustStatus mapping incomplete or fallback not CannotVerify");

constexpr std::array<RevocationStatus, kRevocationStatusCount> kAllRevocationStatuses = {{
    RevocationStatus::NotCheckedOffline,
    RevocationStatus::CheckedEmbeddedGood,
    RevocationStatus::CheckedEmbeddedRevoked,
}};
static_assert(kAllRevocationStatuses.size() == kRevocationStatusCount,
              "RevocationStatus count mismatch in BadgeDerivation");
static_assert(verifyEnumMappingComplete(kAllRevocationStatuses, mapRevocation),
              "RevocationStatus mapping incomplete or fallback not CannotVerify");

constexpr std::array<CoverageStatus, kCoverageStatusCount> kAllCoverageStatuses = {{
    CoverageStatus::WholeDocument,
    CoverageStatus::ExtendedByLaterTrustedSignature,
    CoverageStatus::ExtendedByLaterUntrustedSignature,
    CoverageStatus::ModifiedAfterSigning,
    CoverageStatus::UnverifiedByteRange,
}};
static_assert(kAllCoverageStatuses.size() == kCoverageStatusCount,
              "CoverageStatus count mismatch in BadgeDerivation");
static_assert(verifyEnumMappingComplete(kAllCoverageStatuses, mapCoverage),
              "CoverageStatus mapping incomplete or fallback not CannotVerify");

static_assert(kTopLevelBadgeCount == 4 &&
                  badgeRank(TopLevelBadge::VerifiedOffline) < badgeRank(TopLevelBadge::ValidWithWarnings) &&
                  badgeRank(TopLevelBadge::ValidWithWarnings) < badgeRank(TopLevelBadge::CannotVerify) &&
                  badgeRank(TopLevelBadge::CannotVerify) < badgeRank(TopLevelBadge::Invalid) &&
                  badgeRank(static_cast<TopLevelBadge>(kTopLevelBadgeCount)) ==
                      badgeRank(TopLevelBadge::CannotVerify),
              "TopLevelBadge severity ranking or fallback invariant failed");

constexpr TopLevelBadge worstBadge(TopLevelBadge a, TopLevelBadge b) noexcept {
    return (badgeRank(a) >= badgeRank(b)) ? a : b;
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
    return "Unknown signature coverage status — cannot be verified (this does not mean the signature is invalid)";
}

}  // namespace

BadgeResult deriveSignatureBadge(const BadgeInput& input) {
    BadgeResult out{};
    out.offlineNotice = "Offline check only — revocation is not checked.";

    const auto integrityRow = mapIntegrity(input.integrity);
    const auto trustRow = mapTrust(input.trust);
    const auto revocationRow = mapRevocation(input.revocation);
    const auto coverageRow = mapCoverage(input.coverage);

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
        out.badge = TopLevelBadge::CannotVerify;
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

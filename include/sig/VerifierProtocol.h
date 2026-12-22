#pragma once

#include "sig/SignatureTypes.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pdf::sig {

inline constexpr uint32_t kVerifierWireMagic = 0x50535631U;  // "PSV1"
// v2 splits MalformedCms from UnsupportedEncoding, splits CertSignatureInvalid from ChainError,
// and adds unverifiable/weak-key IntegrityStatus values and SignerTrustStatus::NotEvaluated (T60).
inline constexpr uint16_t kVerifierProtocolVersion = 2;
inline constexpr uint16_t kVerifierFrameKindRequest = 1;
inline constexpr uint16_t kVerifierFrameKindResponse = 2;

inline constexpr size_t kVerifierFrameHeaderBytes = 12;
inline constexpr size_t kMaxCaBundleBytes = 4ULL * 1024ULL * 1024ULL;  // 4 MiB
inline constexpr size_t kMaxVerifierStringBytes = 1024;                // 1 KiB per string field
inline constexpr size_t kMaxCertChainDepth = 10;
// OpenSSL X.509 authentication level 2 (112-bit security): lowest level that uniformly rejects
// RSA/DSA/DH < 2048 bits, EC < 224 bits, and MD5/SHA-1 certificate signatures on OpenSSL 3.0 & 3.5.
inline constexpr int kVerifierCertAuthLevel = 2;
inline constexpr size_t kMaxVerifierRequestPayloadBytes = 264ULL * 1024ULL;  // 256 KiB CMS + header/digests
inline constexpr size_t kMaxVerifierResponsePayloadBytes = 32ULL * 1024ULL;  // 12 * 1 KiB strings + fixed fields

inline constexpr uint8_t kDigestMaskSha1 = 1U << 0U;
inline constexpr uint8_t kDigestMaskSha256 = 1U << 1U;
inline constexpr uint8_t kDigestMaskSha384 = 1U << 2U;
inline constexpr uint8_t kDigestMaskSha512 = 1U << 3U;

inline constexpr size_t kSha1DigestBytes = 20;
inline constexpr size_t kSha256DigestBytes = 32;
inline constexpr size_t kSha384DigestBytes = 48;
inline constexpr size_t kSha512DigestBytes = 64;

enum class VerifierErrorCode : uint16_t {
    Ok = 0,
    MalformedFrame = 1,
    WrongMagic = 2,
    UnsupportedVersion = 3,
    FrameTooLarge = 4,
    InvalidDigestLength = 5,
    CmsSizeOutOfRange = 6,
    MissingCaDescriptor = 7,
    UnexpectedDescriptor = 8,
    InvalidCaDescriptor = 9,
    DerBoundsRejected = 10,
    UnsupportedLegacyCms = 11,
    InternalError = 12,
    InvalidSignerInfoCount = 13,
    UnsupportedEncoding = 14,
};

enum class TrustFailureReason : uint16_t {
    None = 0,
    Trusted = 1,
    SelfSigned = 2,
    UnknownIssuer = 3,
    Expired = 4,
    NotYetValid = 5,
    WrongKeyUsage = 6,
    ChainTooDeep = 7,
    CertSignatureInvalid = 8,
    ChainError = 9,
    NoCaStore = 10,
    NotEvaluated = 11,
    WeakChain = 12,
};

enum class TimestampStatus : uint16_t {
    None = 0,
    VerifiedTrusted = 1,
    VerifiedUntrusted = 2,
    ImprintMismatch = 3,
    InvalidSignature = 4,
    Malformed = 5,
    UnsupportedAlgorithm = 6,
};

// Warning flag bitmask returned by pdf_sig_verifier.
inline constexpr uint32_t kVerifierWarnWeakSha1 = 1U << 0U;
inline constexpr uint32_t kVerifierWarnTimestampUntrusted = 1U << 1U;
inline constexpr uint32_t kVerifierWarnTimestampInvalid = 1U << 2U;
inline constexpr uint32_t kVerifierWarnClaimedTimeIgnored = 1U << 3U;
inline constexpr uint32_t kVerifierWarnOfflineNoRevocation = 1U << 4U;
inline constexpr uint32_t kVerifierWarnUnsupportedLegacyNoSignedAttrs = 1U << 5U;
inline constexpr uint32_t kVerifierWarnWeakKey = 1U << 6U;
inline constexpr uint32_t kVerifierWarnWeakAlgorithm = 1U << 7U;

struct VerifierRequest {
    bool hasEvalTime = false;
    int64_t evalTimeUnix = 0;
    bool expectCaFd = false;

    std::vector<uint8_t> sha1;
    std::vector<uint8_t> sha256;
    std::vector<uint8_t> sha384;
    std::vector<uint8_t> sha512;
    std::vector<uint8_t> cmsBytes;
};

struct VerifierResponse {
    VerifierErrorCode errorCode = VerifierErrorCode::InternalError;
    DerBoundsStatus derBoundsStatus = DerBoundsStatus::Valid;
    IntegrityStatus integrity = IntegrityStatus::MalformedCms;
    SignerTrustStatus trust = SignerTrustStatus::NotEvaluated;
    TrustFailureReason trustReason = TrustFailureReason::NotEvaluated;
    RevocationStatus revocation = RevocationStatus::NotCheckedOffline;
    EvalTimeBasis evalTimeBasis = EvalTimeBasis::CurrentSystemTime;
    SigningTimeKind signingTimeKind = SigningTimeKind::None;
    TimestampStatus timestampStatus = TimestampStatus::None;

    int64_t timestampUnix = 0;
    int64_t evaluatedAtUnix = 0;
    uint32_t warningFlags = 0;
    uint32_t signerKeyBits = 0;

    // All strings are raw and length-capped at kMaxVerifierStringBytes (1 KiB).
    // Sanitization for display is the UI's responsibility.
    std::string timestampTimeIso;
    std::string claimedSigningTimeIso;
    std::string signerSubject;
    std::string signerIssuer;
    std::string signerSerialHex;
    std::string signerNotBeforeIso;
    std::string signerNotAfterIso;
    std::string signerFingerprintSha256Hex;
    std::string signerKeyAlgorithm;
    std::string digestAlgorithm;
    std::string signatureAlgorithm;
    std::string diagnosticDetail;
};

// Frame encoding/decoding (little-endian, explicit caps, fail-closed on every error).
bool encodeVerifierRequestFrame(const VerifierRequest& req, std::vector<uint8_t>& outFrame);
VerifierErrorCode decodeVerifierRequestHeader(const uint8_t* header, size_t headerLen, uint32_t& outPayloadLen);
VerifierErrorCode decodeVerifierRequestPayload(const uint8_t* payload, size_t payloadLen, VerifierRequest& outReq);
VerifierErrorCode decodeVerifierRequestFrame(const uint8_t* frame, size_t frameLen, VerifierRequest& outReq);

std::vector<uint8_t> encodeVerifierResponseFrame(const VerifierResponse& resp);
VerifierErrorCode decodeVerifierResponseHeader(const uint8_t* header, size_t headerLen, uint32_t& outPayloadLen);
VerifierErrorCode decodeVerifierResponsePayload(const uint8_t* payload, size_t payloadLen, VerifierResponse& outResp);
VerifierErrorCode decodeVerifierResponseFrame(const uint8_t* frame, size_t frameLen, VerifierResponse& outResp);

// Helper to build a structured error response without crashing.
VerifierResponse makeVerifierErrorResponse(VerifierErrorCode code, const std::string& detail);

}  // namespace pdf::sig

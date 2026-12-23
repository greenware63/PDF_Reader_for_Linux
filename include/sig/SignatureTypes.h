#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pdf::sig {

// Hard limits from docs/SIGNATURE_VERIFICATION_RFC.md (Decision 3: Library Choice, Hard Input Limits,
// Algorithm Policy & Error Reporting; Decision 4: ByteRange & Signature-Wrapping Defenses).
inline constexpr uint64_t kMaxSignedPdfBytes = 512ULL * 1024ULL * 1024ULL;  // 512 MiB
inline constexpr size_t kMaxCmsBlobBytes = 256ULL * 1024ULL;                // 256 KiB
inline constexpr size_t kMaxAsn1NestingDepth = 32;
inline constexpr size_t kMaxSignaturesPerDocument = 64;
inline constexpr size_t kDigestChunkBytes = 64ULL * 1024ULL;                // 64 KiB

struct ByteRange {
    int64_t off0 = 0;
    int64_t len0 = 0;
    int64_t off1 = 0;
    int64_t len1 = 0;
};

enum class ByteRangeStatus {
    Valid,
    WrongElementCount,
    FileSizeInvalid,
    FileSizeExceedsLimit,
    NegativeOffset,
    FirstOffsetNonZero,
    NonPositiveLength,
    RangesOverlapOrNotOrdered,
    OutOfFileBounds,
};

struct ByteRangeValidationResult {
    ByteRangeStatus status = ByteRangeStatus::WrongElementCount;
    uint64_t gapOffset = 0;
    uint64_t gapLength = 0;
    uint64_t signedEnd = 0;

    [[nodiscard]] bool ok() const { return status == ByteRangeStatus::Valid; }
};

enum class ContentsExtractStatus {
    Ok,
    InvalidByteRange,
    ReadFailed,
    GapTooSmall,
    MissingOpenDelimiter,
    MissingCloseDelimiter,
    InvalidHexCharacter,
    OddHexDigits,
    DecodedSizeExceedsLimit,
    EmptyContents,
    IndefiniteLengthUnsupported,
    DerHeaderInvalid,
    DerDeclaredLengthExceedsBuffer,
    NonZeroTrailingPadding,
};

struct ContentsExtractResult {
    ContentsExtractStatus status = ContentsExtractStatus::InvalidByteRange;
    ByteRangeStatus byteRangeStatus = ByteRangeStatus::Valid;
    std::vector<uint8_t> derBytes;
    size_t rawDecodedBytes = 0;
    size_t strippedZeroPaddingBytes = 0;

    [[nodiscard]] bool ok() const { return status == ContentsExtractStatus::Ok; }
};

enum class DerBoundsStatus {
    Valid,
    EmptyInput,
    ExceedsMaxBytes,
    IndefiniteLengthUnsupported,
    MaxDepthExceeded,
    TruncatedTagOrLength,
    LengthBytesOverflow,
    DeclaredLengthExceedsParent,
    TrailingBytesAfterRoot,
    InvalidZeroTag,
    NonMinimalLength,
    NonMinimalTagEncoding,
};

struct DerBoundsResult {
    DerBoundsStatus status = DerBoundsStatus::EmptyInput;
    size_t maxDepth = 0;
    size_t elementCount = 0;
    size_t rootTotalLength = 0;

    [[nodiscard]] bool ok() const { return status == DerBoundsStatus::Valid; }
};

struct FileIdentity {
    uint64_t dev = 0;
    uint64_t ino = 0;
    uint64_t size = 0;
    int64_t mtimeSec = 0;
    int64_t mtimeNsec = 0;
};

enum class DigestAlgorithm {
    Sha1,
    Sha256,
    Sha384,
    Sha512,
};

enum class DigestStatus {
    Ok,
    InvalidByteRange,
    StatFailed,
    DocumentChangedBeforeHash,
    DocumentChangedAfterHash,
    Cancelled,
    ReadFailed,
    HashProviderFailed,
};

struct MultiDigestResult {
    DigestStatus status = DigestStatus::ReadFailed;
    ByteRangeStatus byteRangeStatus = ByteRangeStatus::Valid;
    std::vector<uint8_t> sha1;
    std::vector<uint8_t> sha256;
    std::vector<uint8_t> sha384;
    std::vector<uint8_t> sha512;
    uint64_t bytesHashed = 0;
    size_t chunksRead = 0;

    [[nodiscard]] bool ok() const { return status == DigestStatus::Ok; }
};

// Status axes from docs/SIGNATURE_VERIFICATION_RFC.md (Decision 1: Status Vocabulary & Exact User-Facing Wording).
enum class IntegrityStatus {
    Intact,
    InvalidDigest,
    WrappingMismatch,
    MalformedCms,
    UnsupportedAlgorithm,
    WeakSha1,
    DocumentChangedOnDisk,
    InvalidContentType,
    UnsupportedEncoding,
    UnsupportedLegacyCms,
    UnsupportedSubFilter,
    WeakAlgorithm,
    WeakKey,
};
inline constexpr size_t kIntegrityStatusCount = 13;

enum class SignerTrustStatus {
    TrustedSystemRoot,
    UnknownIssuer,
    SelfSigned,
    ExpiredAtEvalTime,
    NotYetValidAtEvalTime,
    InvalidKeyUsage,
    ChainError,
    WeakChain,
    NotEvaluated,
    CertSignatureInvalid,
};
inline constexpr size_t kSignerTrustStatusCount = 10;

enum class RevocationStatus {
    NotCheckedOffline,
    CheckedEmbeddedGood,
    CheckedEmbeddedRevoked,
};
inline constexpr size_t kRevocationStatusCount = 3;

enum class SigningTimeKind {
    VerifiedTimestamp,
    ClaimedTimeOnly,
    UntrustedTimestamp,
    None,
};

enum class EvalTimeBasis {
    VerifiedTimestamp,
    CurrentSystemTime,
};

enum class CoverageStatus {
    WholeDocument,
    ExtendedByLaterTrustedSignature,
    ExtendedByLaterUntrustedSignature,
    ModifiedAfterSigning,
    UnverifiedByteRange,
};
inline constexpr size_t kCoverageStatusCount = 5;

enum class TopLevelBadge {
    VerifiedOffline,
    ValidWithWarnings,
    CannotVerify,
    Invalid,
};
inline constexpr size_t kTopLevelBadgeCount = 4;

}  // namespace pdf::sig

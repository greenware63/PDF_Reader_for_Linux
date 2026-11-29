#pragma once

#include <cstddef>
#include <cstdint>

namespace pdf {

constexpr size_t kMaxOrganizedPages = 10000;
constexpr size_t kMaxSecondarySources = 8;
constexpr uint64_t kMaxSecondaryFileBytes = 128ULL * 1024ULL * 1024ULL;
constexpr uint64_t kMaxTotalSecondaryBytes = 256ULL * 1024ULL * 1024ULL;

struct PageSpec {
    int sourceIndex{0};
    int rotationDegrees{0}; // 0, 90, 180, or 270 (added to existing page rotation)
    int sourceId{0};        // 0 = primary open document, 1..K = secondaryBuffers[sourceId - 1]
};

struct OrganizeOptions {
    bool allowInvalidateSignatures{false};
    bool allowDecrypt{false};
};

enum class OrganizeStatus {
    Ok,
    InvalidSpec,
    PermissionDenied,
    SignedNotAcknowledged,
    EncryptedNotAcknowledged,
    StreamedSourceUnsupported,
    SaveFailed,
    TooManySources,
    SecondaryInvalid,
    SecondaryEncrypted,
    WidgetPagesUnsupported,
    SourceOutOfRange,
    SecondaryTooLarge,
    InternalError
};

enum class OrganizeOutputPath {
    None,
    PrimaryScratch,
    FreshCreate
};

struct OrganizeResult {
    OrganizeStatus status{OrganizeStatus::InternalError};
    uint64_t bytesWritten{0};
    int danglingOutlineCount{0};
    int danglingLinkCount{0};
    bool catalogEntriesDropped{false};
    bool secondaryCatalogDropped{false};
    OrganizeOutputPath outputPath{OrganizeOutputPath::None};
};

} // namespace pdf

#include "sig/DigestSession.h"
#include "sig/ByteRangeValidator.h"

#include <algorithm>
#include <array>

namespace pdf::sig {

bool fileIdentitiesEqual(const FileIdentity& a, const FileIdentity& b) {
    return a.dev == b.dev &&
           a.ino == b.ino &&
           a.size == b.size &&
           a.mtimeSec == b.mtimeSec &&
           a.mtimeNsec == b.mtimeNsec;
}

DigestSession::DigestSession(FileIdentity openIdentity)
    : m_openIdentity(openIdentity) {}

// Implements docs/SIGNATURE_VERIFICATION_RFC.md
// (Decision 2: Execution Boundary; Decision 4: Off-GUI-thread, cancellable, bounded-memory hashing).
MultiDigestResult DigestSession::computeSignedRangeDigests(
    IPositionalReader& reader,
    IFileStatProvider& statProvider,
    IHashProvider& hashProvider,
    const ByteRange& br,
    const std::atomic<bool>& cancelFlag) const {
    MultiDigestResult result{};

    if (cancelFlag.load(std::memory_order_acquire)) {
        result.status = DigestStatus::Cancelled;
        return result;
    }

    FileIdentity beforeIdentity{};
    if (!statProvider.statCurrent(beforeIdentity)) {
        result.status = DigestStatus::StatFailed;
        return result;
    }
    if (!fileIdentitiesEqual(beforeIdentity, m_openIdentity)) {
        result.status = DigestStatus::DocumentChangedBeforeHash;
        return result;
    }

    const ByteRangeValidationResult vr = validateByteRange(br, m_openIdentity.size);
    result.byteRangeStatus = vr.status;
    if (!vr.ok()) {
        result.status = DigestStatus::InvalidByteRange;
        return result;
    }

    if (!hashProvider.reset()) {
        result.status = DigestStatus::HashProviderFailed;
        return result;
    }

    std::array<uint8_t, kDigestChunkBytes> chunkBuf{};

    const std::array<std::pair<uint64_t, uint64_t>, 2> ranges = {{
        {static_cast<uint64_t>(br.off0), static_cast<uint64_t>(br.len0)},
        {static_cast<uint64_t>(br.off1), static_cast<uint64_t>(br.len1)},
    }};

    for (const auto& [rangeOffset, rangeLength] : ranges) {
        uint64_t offset = rangeOffset;
        uint64_t remaining = rangeLength;
        while (remaining > 0) {
            if (cancelFlag.load(std::memory_order_acquire)) {
                result.status = DigestStatus::Cancelled;
                return result;
            }

            const size_t toRead = static_cast<size_t>(
                std::min<uint64_t>(remaining, static_cast<uint64_t>(chunkBuf.size())));
            const size_t got = reader.readAt(offset, chunkBuf.data(), toRead);
            if (got != toRead) {
                result.status = DigestStatus::ReadFailed;
                return result;
            }

            if (!hashProvider.update(chunkBuf.data(), got)) {
                result.status = DigestStatus::HashProviderFailed;
                return result;
            }

            offset += static_cast<uint64_t>(got);
            remaining -= static_cast<uint64_t>(got);
            result.bytesHashed += static_cast<uint64_t>(got);
            ++result.chunksRead;
        }
    }

    if (cancelFlag.load(std::memory_order_acquire)) {
        result.status = DigestStatus::Cancelled;
        return result;
    }

    FileIdentity afterIdentity{};
    if (!statProvider.statCurrent(afterIdentity)) {
        result.status = DigestStatus::StatFailed;
        return result;
    }
    if (!fileIdentitiesEqual(afterIdentity, m_openIdentity)) {
        result.status = DigestStatus::DocumentChangedAfterHash;
        return result;
    }

    if (!hashProvider.finalize(DigestAlgorithm::Sha1, result.sha1) ||
        !hashProvider.finalize(DigestAlgorithm::Sha256, result.sha256) ||
        !hashProvider.finalize(DigestAlgorithm::Sha384, result.sha384) ||
        !hashProvider.finalize(DigestAlgorithm::Sha512, result.sha512)) {
        result.sha1.clear();
        result.sha256.clear();
        result.sha384.clear();
        result.sha512.clear();
        result.status = DigestStatus::HashProviderFailed;
        return result;
    }

    result.status = DigestStatus::Ok;
    return result;
}

}  // namespace pdf::sig

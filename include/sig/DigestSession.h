#pragma once

#include "sig/ContentsExtractor.h"
#include "sig/SignatureTypes.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace pdf::sig {

// Abstract descriptor metadata provider (e.g., fstat on a retained open-time FD in Slice 1b).
class IFileStatProvider {
public:
    virtual ~IFileStatProvider() = default;
    virtual bool statCurrent(FileIdentity& outIdentity) = 0;
};

// Abstract single-pass multi-algorithm hash sink (SHA-1, SHA-256, SHA-384, SHA-512).
class IHashProvider {
public:
    virtual ~IHashProvider() = default;
    virtual bool reset() = 0;
    virtual bool update(const uint8_t* data, size_t length) = 0;
    virtual bool finalize(DigestAlgorithm algo, std::vector<uint8_t>& outDigest) = 0;
};

// Compares two file-identity snapshots recorded from the same descriptor (dev, ino, size, mtime).
[[nodiscard]] bool fileIdentitiesEqual(const FileIdentity& a, const FileIdentity& b);

// Streams both signed ranges in <= kDigestChunkBytes (64 KiB) chunks through an IHashProvider,
// polling `cancelFlag` every chunk and checking the descriptor's FileIdentity before and after hashing
// against `openIdentity`. Follows docs/SIGNATURE_VERIFICATION_RFC.md
// (Decision 2: Execution Boundary; Decision 4: Off-GUI-thread, cancellable, bounded-memory hashing).
class DigestSession {
public:
    explicit DigestSession(FileIdentity openIdentity);

    [[nodiscard]] const FileIdentity& openIdentity() const { return m_openIdentity; }

    MultiDigestResult computeSignedRangeDigests(IPositionalReader& reader,
                                                IFileStatProvider& statProvider,
                                                IHashProvider& hashProvider,
                                                const ByteRange& br,
                                                const std::atomic<bool>& cancelFlag) const;

private:
    FileIdentity m_openIdentity;
};

}  // namespace pdf::sig

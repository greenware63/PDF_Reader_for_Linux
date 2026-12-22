#include "sig/BadgeDerivation.h"
#include "sig/ByteRangeValidator.h"
#include "sig/CaBundleDiscovery.h"
#include "sig/ContentsExtractor.h"
#include "sig/CoverageAnalyzer.h"
#include "sig/DerBoundsScanner.h"
#include "sig/DigestSession.h"
#include "sig/SignatureTypes.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace pdf::sig;

#define REQUIRE(cond)                                                                              \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__                     \
                      << " (" << __func__ << "): " #cond << "\n";                                  \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)

#define REQUIRE_EQ(actual, expected)                                                               \
    do {                                                                                           \
        const auto _a = (actual);                                                                  \
        const auto _e = (expected);                                                                \
        if (!(_a == _e)) {                                                                         \
            std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__                     \
                      << " (" << __func__ << "): " #actual " != " #expected "\n";                  \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)

// Minimal standalone SHA-256 (FIPS 180-4) used only inside tests to verify SHA256SUMS
// and DigestSession chunking with zero external crypto or Qt dependency.
class TestSha256 {
public:
    TestSha256() { reset(); }

    void reset() {
        m_state = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                   0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
        m_totalBits = 0;
        m_bufLen = 0;
    }

    void update(const uint8_t* data, size_t len) {
        size_t i = 0;
        while (i < len) {
            const size_t take = std::min(len - i, 64 - m_bufLen);
            std::memcpy(m_buf.data() + m_bufLen, data + i, take);
            m_bufLen += take;
            m_totalBits += static_cast<uint64_t>(take) * 8ULL;
            i += take;
            if (m_bufLen == 64) {
                compress(m_buf.data());
                m_bufLen = 0;
            }
        }
    }

    std::vector<uint8_t> finalize() {
        uint8_t pad[64]{};
        pad[0] = 0x80U;
        const size_t padLen = (m_bufLen < 56) ? (56 - m_bufLen) : (120 - m_bufLen);
        const uint64_t bitCount = m_totalBits;
        update(pad, padLen);
        uint8_t lenBytes[8]{};
        for (int i = 0; i < 8; ++i) {
            lenBytes[i] = static_cast<uint8_t>((bitCount >> (56 - i * 8)) & 0xFFU);
        }
        update(lenBytes, 8);
        std::vector<uint8_t> out(32);
        for (size_t i = 0; i < 8; ++i) {
            out[i * 4 + 0] = static_cast<uint8_t>((m_state[i] >> 24) & 0xFFU);
            out[i * 4 + 1] = static_cast<uint8_t>((m_state[i] >> 16) & 0xFFU);
            out[i * 4 + 2] = static_cast<uint8_t>((m_state[i] >> 8) & 0xFFU);
            out[i * 4 + 3] = static_cast<uint8_t>(m_state[i] & 0xFFU);
        }
        return out;
    }

private:
    static uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

    void compress(const uint8_t block[64]) {
        static constexpr std::array<uint32_t, 64> kK = {
            0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
            0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
            0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
            0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
            0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
            0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
            0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
            0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
        };
        std::array<uint32_t, 64> w{};
        for (size_t i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4 + 0]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (size_t i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = m_state[0], b = m_state[1], c = m_state[2], d = m_state[3];
        uint32_t e = m_state[4], f = m_state[5], g = m_state[6], h = m_state[7];
        for (size_t i = 0; i < 64; ++i) {
            const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t t1 = h + S1 + ch + kK[i] + w[i];
            const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = S0 + maj;
            h = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        m_state[0] += a; m_state[1] += b; m_state[2] += c; m_state[3] += d;
        m_state[4] += e; m_state[5] += f; m_state[6] += g; m_state[7] += h;
    }

    std::array<uint32_t, 8> m_state{};
    std::array<uint8_t, 64> m_buf{};
    size_t m_bufLen = 0;
    uint64_t m_totalBits = 0;
};

std::string toHexLower(const std::vector<uint8_t>& bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
        out.push_back(kHex[(b >> 4) & 0x0FU]);
        out.push_back(kHex[b & 0x0FU]);
    }
    return out;
}

class MemoryReader final : public IPositionalReader {
public:
    explicit MemoryReader(std::vector<uint8_t> data) : m_data(std::move(data)) {}

    size_t readAt(uint64_t offset, uint8_t* dst, size_t length) override {
        ++readCount;
        maxSingleRead = std::max(maxSingleRead, length);
        if (cancelAfterReads > 0 && readCount >= cancelAfterReads && cancelTarget != nullptr) {
            cancelTarget->store(true, std::memory_order_release);
        }
        if (mutateIdentityAfterReads > 0 && readCount == mutateIdentityAfterReads && statTarget != nullptr) {
            statTarget->mtimeSec += 1;
        }
        if (failOnRead > 0 && readCount == failOnRead) {
            return 0;
        }
        if (offset >= m_data.size()) {
            return 0;
        }
        const size_t avail = static_cast<size_t>(std::min<uint64_t>(length, m_data.size() - offset));
        std::memcpy(dst, m_data.data() + offset, avail);
        return avail;
    }

    size_t readCount = 0;
    size_t maxSingleRead = 0;
    size_t cancelAfterReads = 0;
    std::atomic<bool>* cancelTarget = nullptr;
    size_t mutateIdentityAfterReads = 0;
    FileIdentity* statTarget = nullptr;
    size_t failOnRead = 0;

private:
    std::vector<uint8_t> m_data;
};

class MockStatProvider final : public IFileStatProvider {
public:
    explicit MockStatProvider(FileIdentity id) : current(id) {}

    bool statCurrent(FileIdentity& outIdentity) override {
        ++statCalls;
        if (failCall > 0 && statCalls == failCall) {
            return false;
        }
        outIdentity = current;
        return true;
    }

    FileIdentity current;
    size_t statCalls = 0;
    size_t failCall = 0;
};

class TestMultiHashProvider final : public IHashProvider {
public:
    bool reset() override {
        m_sha256.reset();
        m_streamed.clear();
        m_totalBytes = 0;
        return true;
    }

    bool update(const uint8_t* data, size_t length) override {
        m_sha256.update(data, length);
        m_totalBytes += length;
        if (recordBytes) {
            m_streamed.insert(m_streamed.end(), data, data + length);
        }
        return true;
    }

    bool finalize(DigestAlgorithm algo, std::vector<uint8_t>& outDigest) override {
        if (algo == DigestAlgorithm::Sha256) {
            TestSha256 copy = m_sha256;
            outDigest = copy.finalize();
            return true;
        }
        // Deterministic tagged digest derived from SHA-256 + algorithm tag for single-pass testing.
        TestSha256 tagged = m_sha256;
        const uint8_t tag = static_cast<uint8_t>(algo);
        tagged.update(&tag, 1);
        outDigest = tagged.finalize();
        return true;
    }

    bool recordBytes = false;
    std::vector<uint8_t> m_streamed;
    size_t m_totalBytes = 0;

private:
    TestSha256 m_sha256;
};

std::vector<uint8_t> makeDerTlv(uint8_t tag, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> out;
    out.reserve(6 + payload.size());
    out.push_back(tag);
    const size_t n = payload.size();
    if (n < 0x80) {
        out.push_back(static_cast<uint8_t>(n));
    } else {
        std::array<uint8_t, 8> lenBytes{};
        size_t lenCount = 0;
        size_t tmp = n;
        while (tmp > 0 && lenCount < lenBytes.size()) {
            lenBytes[lenCount++] = static_cast<uint8_t>(tmp & 0xFFU);
            tmp >>= 8U;
        }
        out.push_back(static_cast<uint8_t>(0x80U | lenCount));
        for (size_t i = lenCount; i > 0; --i) {
            out.push_back(lenBytes[i - 1]);
        }
    }
    for (uint8_t b : payload) {
        out.push_back(b);
    }
    return out;
}

std::vector<uint8_t> makeNestedDer(size_t depth) {
    std::vector<uint8_t> cur = {0x05U, 0x00U};  // NULL
    for (size_t i = 0; i < depth; ++i) {
        cur = makeDerTlv(0x30U, cur);
    }
    return cur;
}

std::vector<uint8_t> wrapGapInPdf(const std::string& gapText, ByteRange& outBr) {
    const std::string prefix = "%PDF-1.7\n<< /Contents ";
    const std::string suffix = " >>\n%%EOF\n";
    std::vector<uint8_t> file;
    file.insert(file.end(), prefix.begin(), prefix.end());
    const int64_t len0 = static_cast<int64_t>(file.size());
    file.insert(file.end(), gapText.begin(), gapText.end());
    const int64_t off1 = static_cast<int64_t>(file.size());
    file.insert(file.end(), suffix.begin(), suffix.end());
    const int64_t len1 = static_cast<int64_t>(suffix.size());
    outBr = ByteRange{0, len0, off1, len1};
    return file;
}

void testByteRangeValidator() {
    std::cout << "[1] Testing ByteRangeValidator...\n";

    // Valid baseline and exact 512 MiB cap boundary.
    {
        const auto ok = validateByteRange({0, 100, 200, 300}, 500);
        REQUIRE_EQ(ok.status, ByteRangeStatus::Valid);
        REQUIRE_EQ(ok.gapOffset, 100ULL);
        REQUIRE_EQ(ok.gapLength, 100ULL);
        REQUIRE_EQ(ok.signedEnd, 500ULL);

        const auto maxOk = validateByteRange({0, 100, 200, static_cast<int64_t>(kMaxSignedPdfBytes - 200)},
                                             kMaxSignedPdfBytes);
        REQUIRE_EQ(maxOk.status, ByteRangeStatus::Valid);
        REQUIRE_EQ(maxOk.signedEnd, kMaxSignedPdfBytes);

        // Minimal 1-byte gap boundary (valid for ByteRange; ContentsExtractor rejects <2).
        const auto gap1 = validateByteRange({0, 10, 11, 5}, 16);
        REQUIRE_EQ(gap1.status, ByteRangeStatus::Valid);
        REQUIRE_EQ(gap1.gapLength, 1ULL);
    }

    // File size invalid and over-cap off-by-one.
    REQUIRE_EQ(validateByteRange({0, 1, 2, 1}, 0).status, ByteRangeStatus::FileSizeInvalid);
    REQUIRE_EQ(validateByteRange({0, 100, 200, 300}, kMaxSignedPdfBytes + 1).status,
               ByteRangeStatus::FileSizeExceedsLimit);

    // Wrong element counts via vector wrapper.
    REQUIRE_EQ(validateByteRangeVector({}, 100).status, ByteRangeStatus::WrongElementCount);
    REQUIRE_EQ(validateByteRangeVector({0, 10, 20}, 100).status, ByteRangeStatus::WrongElementCount);
    REQUIRE_EQ(validateByteRangeVector({0, 10, 20, 30, 40}, 100).status, ByteRangeStatus::WrongElementCount);
    REQUIRE_EQ(validateByteRangeVector({0, 10, 20, 30}, 50).status, ByteRangeStatus::Valid);

    // First offset non-zero and negative offsets.
    REQUIRE_EQ(validateByteRange({1, 10, 20, 30}, 100).status, ByteRangeStatus::FirstOffsetNonZero);
    REQUIRE_EQ(validateByteRange({-1, 10, 20, 30}, 100).status, ByteRangeStatus::NegativeOffset);
    REQUIRE_EQ(validateByteRange({0, 10, -20, 30}, 100).status, ByteRangeStatus::NegativeOffset);

    // Non-positive lengths.
    REQUIRE_EQ(validateByteRange({0, 0, 20, 30}, 100).status, ByteRangeStatus::NonPositiveLength);
    REQUIRE_EQ(validateByteRange({0, -5, 20, 30}, 100).status, ByteRangeStatus::NonPositiveLength);
    REQUIRE_EQ(validateByteRange({0, 10, 20, 0}, 100).status, ByteRangeStatus::NonPositiveLength);
    REQUIRE_EQ(validateByteRange({0, 10, 20, -1}, 100).status, ByteRangeStatus::NonPositiveLength);

    // Overlap and touching ranges (no positive gap).
    REQUIRE_EQ(validateByteRange({0, 20, 20, 30}, 100).status, ByteRangeStatus::RangesOverlapOrNotOrdered);
    REQUIRE_EQ(validateByteRange({0, 25, 20, 30}, 100).status, ByteRangeStatus::RangesOverlapOrNotOrdered);

    // Out-of-file-bounds including signed overflow edge.
    REQUIRE_EQ(validateByteRange({0, 10, 20, 81}, 100).status, ByteRangeStatus::OutOfFileBounds);
    REQUIRE_EQ(validateByteRange({0, 10, 100, 1}, 100).status, ByteRangeStatus::OutOfFileBounds);
    REQUIRE_EQ(validateByteRange({0, 10, std::numeric_limits<int64_t>::max(), 10}, 100).status,
               ByteRangeStatus::OutOfFileBounds);
    REQUIRE_EQ(validateByteRange({0, 10, 20, std::numeric_limits<int64_t>::max()}, 100).status,
               ByteRangeStatus::OutOfFileBounds);
}

void testContentsExtractor() {
    std::cout << "[2] Testing ContentsExtractor...\n";

    // Valid DER with mixed-case hex, PDF whitespace, and trailing zero padding.
    {
        const auto der = makeDerTlv(0x30U, {0x05U, 0x00U});  // 30 02 05 00
        ByteRange br{};
        const auto pdf = wrapGapInPdf("< 30\t02\r\n05\f00 00 00 00 >", br);
        MemoryReader reader(pdf);
        const auto res = extractContentsFromGap(reader, br, pdf.size());
        REQUIRE_EQ(res.status, ContentsExtractStatus::Ok);
        REQUIRE_EQ(res.derBytes, der);
        REQUIRE_EQ(res.rawDecodedBytes, 7ULL);
        REQUIRE_EQ(res.strippedZeroPaddingBytes, 3ULL);
    }

    // Exact 256 KiB decoded DER succeeds; 256 KiB + 1 fails.
    {
        // Header for 262140-byte OCTET STRING inside SEQUENCE? Simpler: primitive OCTET STRING
        // tag(1) + 0x83(1) + len(3) = 5 header bytes -> payload = 262144 - 5 = 262139 bytes.
        std::vector<uint8_t> exactPayload(kMaxCmsBlobBytes - 5, 0x42U);
        const auto exactDer = makeDerTlv(0x04U, exactPayload);
        REQUIRE_EQ(exactDer.size(), kMaxCmsBlobBytes);

        std::string gap = "<" + toHexLower(exactDer) + ">";
        ByteRange br{};
        const auto pdf = wrapGapInPdf(gap, br);
        MemoryReader reader(pdf);
        const auto res = extractContentsFromGap(reader, br, pdf.size());
        REQUIRE_EQ(res.status, ContentsExtractStatus::Ok);
        REQUIRE_EQ(res.derBytes.size(), kMaxCmsBlobBytes);
        REQUIRE_EQ(res.strippedZeroPaddingBytes, 0ULL);

        // One extra byte (even a zero padding byte!) pushes decoded size to 256 KiB + 1 -> rejected.
        std::string overGap = "<" + toHexLower(exactDer) + "00>";
        ByteRange overBr{};
        const auto overPdf = wrapGapInPdf(overGap, overBr);
        MemoryReader overReader(overPdf);
        const auto overRes = extractContentsFromGap(overReader, overBr, overPdf.size());
        REQUIRE_EQ(overRes.status, ContentsExtractStatus::DecodedSizeExceedsLimit);
    }

    // Delimiters missing / gap too small / empty.
    {
        ByteRange br{};
        const auto noOpen = wrapGapInPdf("[30020500>", br);
        MemoryReader r1(noOpen);
        REQUIRE_EQ(extractContentsFromGap(r1, br, noOpen.size()).status,
                   ContentsExtractStatus::MissingOpenDelimiter);

        const auto noClose = wrapGapInPdf("<30020500]", br);
        MemoryReader r2(noClose);
        REQUIRE_EQ(extractContentsFromGap(r2, br, noClose.size()).status,
                   ContentsExtractStatus::MissingCloseDelimiter);

        const auto tiny = wrapGapInPdf("<", br);
        MemoryReader r3(tiny);
        REQUIRE_EQ(extractContentsFromGap(r3, br, tiny.size()).status,
                   ContentsExtractStatus::GapTooSmall);

        const auto emptyGap = wrapGapInPdf("<   \n >", br);
        MemoryReader r4(emptyGap);
        REQUIRE_EQ(extractContentsFromGap(r4, br, emptyGap.size()).status,
                   ContentsExtractStatus::EmptyContents);
    }

    // Odd hex digits and invalid hex characters.
    {
        ByteRange br{};
        const auto odd = wrapGapInPdf("<300>", br);
        MemoryReader r1(odd);
        REQUIRE_EQ(extractContentsFromGap(r1, br, odd.size()).status, ContentsExtractStatus::OddHexDigits);

        const auto badChar = wrapGapInPdf("<30GG0500>", br);
        MemoryReader r2(badChar);
        REQUIRE_EQ(extractContentsFromGap(r2, br, badChar.size()).status,
                   ContentsExtractStatus::InvalidHexCharacter);

        // Non-hex punctuation inside hex string.
        const auto badSlash = wrapGapInPdf("<30/00500>", br);
        MemoryReader r3(badSlash);
        REQUIRE_EQ(extractContentsFromGap(r3, br, badSlash.size()).status,
                   ContentsExtractStatus::InvalidHexCharacter);
    }

    // BER indefinite length, declared length overflow, and non-zero trailing padding.
    {
        ByteRange br{};
        const auto indef = wrapGapInPdf("<308005000000>", br);
        MemoryReader r1(indef);
        REQUIRE_EQ(extractContentsFromGap(r1, br, indef.size()).status,
                   ContentsExtractStatus::IndefiniteLengthUnsupported);

        const auto trunc = wrapGapInPdf("<30100500>", br);
        MemoryReader r2(trunc);
        REQUIRE_EQ(extractContentsFromGap(r2, br, trunc.size()).status,
                   ContentsExtractStatus::DerDeclaredLengthExceedsBuffer);

        const auto nonZeroPad = wrapGapInPdf("<30020500000100>", br);
        MemoryReader r3(nonZeroPad);
        REQUIRE_EQ(extractContentsFromGap(r3, br, nonZeroPad.size()).status,
                   ContentsExtractStatus::NonZeroTrailingPadding);

        const auto nonZeroLast = wrapGapInPdf("<30020500FF>", br);
        MemoryReader r4(nonZeroLast);
        REQUIRE_EQ(extractContentsFromGap(r4, br, nonZeroLast.size()).status,
                   ContentsExtractStatus::NonZeroTrailingPadding);
    }
}

void testDerBoundsScanner() {
    std::cout << "[3] Testing DerBoundsScanner...\n";

    REQUIRE_EQ(scanDerBounds(nullptr, 0).status, DerBoundsStatus::EmptyInput);
    const uint8_t dummy = 0x30U;
    REQUIRE_EQ(scanDerBounds(&dummy, 0).status, DerBoundsStatus::EmptyInput);

    // Exact 256 KiB vs 256 KiB + 1.
    {
        std::vector<uint8_t> exactPayload(kMaxCmsBlobBytes - 5, 0x11U);
        const auto exactDer = makeDerTlv(0x04U, exactPayload);
        REQUIRE_EQ(exactDer.size(), kMaxCmsBlobBytes);
        const auto ok = scanDerBounds(exactDer.data(), exactDer.size());
        REQUIRE_EQ(ok.status, DerBoundsStatus::Valid);
        REQUIRE_EQ(ok.rootTotalLength, kMaxCmsBlobBytes);

        std::vector<uint8_t> overDer(kMaxCmsBlobBytes + 1, 0x00U);
        REQUIRE_EQ(scanDerBounds(overDer.data(), overDer.size()).status, DerBoundsStatus::ExceedsMaxBytes);
    }

    // Exact depth boundary: depth 32 passes, depth 33 fails.
    {
        const auto d32 = makeNestedDer(kMaxAsn1NestingDepth);
        const auto r32 = scanDerBounds(d32.data(), d32.size());
        REQUIRE_EQ(r32.status, DerBoundsStatus::Valid);
        REQUIRE_EQ(r32.maxDepth, kMaxAsn1NestingDepth);

        const auto d33 = makeNestedDer(kMaxAsn1NestingDepth + 1);
        const auto r33 = scanDerBounds(d33.data(), d33.size());
        REQUIRE_EQ(r33.status, DerBoundsStatus::MaxDepthExceeded);
    }

    // Indefinite BER length rejected at root and nested inside a container.
    {
        const std::vector<uint8_t> rootIndef = {0x30U, 0x80U, 0x05U, 0x00U, 0x00U, 0x00U};
        REQUIRE_EQ(scanDerBounds(rootIndef.data(), rootIndef.size()).status,
                   DerBoundsStatus::IndefiniteLengthUnsupported);

        const std::vector<uint8_t> nestedIndef = {0x30U, 0x06U, 0x30U, 0x80U, 0x05U, 0x00U, 0x00U, 0x00U};
        REQUIRE_EQ(scanDerBounds(nestedIndef.data(), nestedIndef.size()).status,
                   DerBoundsStatus::IndefiniteLengthUnsupported);
    }

    // Declared length exceeds parent container and exceeds root buffer.
    {
        // Root SEQUENCE has len 4, child OCTET STRING declares len 5.
        const std::vector<uint8_t> childOverflow = {0x30U, 0x04U, 0x04U, 0x05U, 0x41U, 0x41U};
        REQUIRE_EQ(scanDerBounds(childOverflow.data(), childOverflow.size()).status,
                   DerBoundsStatus::DeclaredLengthExceedsParent);

        // Root declares len 10, buffer only has 2 content bytes.
        const std::vector<uint8_t> rootOverflow = {0x30U, 0x0AU, 0x05U, 0x00U};
        REQUIRE_EQ(scanDerBounds(rootOverflow.data(), rootOverflow.size()).status,
                   DerBoundsStatus::DeclaredLengthExceedsParent);
    }

    // Trailing bytes after root, truncated length, >4 length bytes.
    {
        const std::vector<uint8_t> trailing = {0x30U, 0x02U, 0x05U, 0x00U, 0x05U, 0x00U};
        REQUIRE_EQ(scanDerBounds(trailing.data(), trailing.size()).status,
                   DerBoundsStatus::TrailingBytesAfterRoot);

        const std::vector<uint8_t> hugeLenBytes = {0x30U, 0x85U, 0x00U, 0x00U, 0x00U, 0x00U, 0x01U};
        REQUIRE_EQ(scanDerBounds(hugeLenBytes.data(), hugeLenBytes.size()).status,
                   DerBoundsStatus::LengthBytesOverflow);

        const std::vector<uint8_t> truncTag = {0x1FU, 0x81U};
        REQUIRE_EQ(scanDerBounds(truncTag.data(), truncTag.size()).status,
                   DerBoundsStatus::TruncatedTagOrLength);
    }

    // Strict DER: reject Universal tag 0x00 (BER EOC) and 0x20, while allowing context-specific tag 0.
    {
        const std::vector<uint8_t> rootZeroTag = {0x00U, 0x00U};
        REQUIRE_EQ(scanDerBounds(rootZeroTag.data(), rootZeroTag.size()).status,
                   DerBoundsStatus::InvalidZeroTag);

        const std::vector<uint8_t> nestedZeroTag = {0x30U, 0x04U, 0x05U, 0x00U, 0x00U, 0x00U};
        REQUIRE_EQ(scanDerBounds(nestedZeroTag.data(), nestedZeroTag.size()).status,
                   DerBoundsStatus::InvalidZeroTag);

        const std::vector<uint8_t> constructedZeroTag = {0x20U, 0x00U};
        REQUIRE_EQ(scanDerBounds(constructedZeroTag.data(), constructedZeroTag.size()).status,
                   DerBoundsStatus::InvalidZeroTag);

        // Positive controls: context-specific [0] primitive (0x80) and constructed (0xA0) are valid DER.
        const std::vector<uint8_t> ctx0Prim = {0x80U, 0x01U, 0x42U};
        REQUIRE_EQ(scanDerBounds(ctx0Prim.data(), ctx0Prim.size()).status, DerBoundsStatus::Valid);

        const std::vector<uint8_t> ctx0Cons = {0xA0U, 0x02U, 0x05U, 0x00U};
        REQUIRE_EQ(scanDerBounds(ctx0Cons.data(), ctx0Cons.size()).status, DerBoundsStatus::Valid);
    }

    // Strict DER: reject non-minimal lengths (long form for <128 or leading zero byte in long form).
    {
        const std::vector<uint8_t> longFor5 = {0x04U, 0x81U, 0x05U, 0x41U, 0x42U, 0x43U, 0x44U, 0x45U};
        REQUIRE_EQ(scanDerBounds(longFor5.data(), longFor5.size()).status,
                   DerBoundsStatus::NonMinimalLength);

        const std::vector<uint8_t> longFor0 = {0x04U, 0x81U, 0x00U};
        REQUIRE_EQ(scanDerBounds(longFor0.data(), longFor0.size()).status,
                   DerBoundsStatus::NonMinimalLength);

        std::vector<uint8_t> longFor127 = {0x04U, 0x81U, 0x7FU};
        longFor127.insert(longFor127.end(), 127, 0xAAU);
        REQUIRE_EQ(scanDerBounds(longFor127.data(), longFor127.size()).status,
                   DerBoundsStatus::NonMinimalLength);

        std::vector<uint8_t> leadingZeroLen = {0x04U, 0x82U, 0x00U, 0x80U};
        leadingZeroLen.insert(leadingZeroLen.end(), 128, 0xBBU);
        REQUIRE_EQ(scanDerBounds(leadingZeroLen.data(), leadingZeroLen.size()).status,
                   DerBoundsStatus::NonMinimalLength);

        const std::vector<uint8_t> nestedNonMinLen = {0x30U, 0x05U, 0x04U, 0x81U, 0x02U, 0x41U, 0x42U};
        REQUIRE_EQ(scanDerBounds(nestedNonMinLen.data(), nestedNonMinLen.size()).status,
                   DerBoundsStatus::NonMinimalLength);

        // Positive controls: exact minimal length boundaries (127, 128, 255, 256).
        for (size_t boundaryLen : {size_t{127}, size_t{128}, size_t{255}, size_t{256}}) {
            const auto minimal = makeDerTlv(0x04U, std::vector<uint8_t>(boundaryLen, 0xCCU));
            REQUIRE_EQ(scanDerBounds(minimal.data(), minimal.size()).status, DerBoundsStatus::Valid);
        }
    }

    // Strict DER: reject non-minimal high-tag-number encodings (tag < 31 in long form or leading 0x80 byte).
    {
        const std::vector<uint8_t> longTag30 = {0x1FU, 0x1EU, 0x00U};
        REQUIRE_EQ(scanDerBounds(longTag30.data(), longTag30.size()).status,
                   DerBoundsStatus::NonMinimalTagEncoding);

        const std::vector<uint8_t> longTag5 = {0x1FU, 0x05U, 0x00U};
        REQUIRE_EQ(scanDerBounds(longTag5.data(), longTag5.size()).status,
                   DerBoundsStatus::NonMinimalTagEncoding);

        const std::vector<uint8_t> longTag0 = {0x1FU, 0x00U, 0x00U};
        REQUIRE_EQ(scanDerBounds(longTag0.data(), longTag0.size()).status,
                   DerBoundsStatus::NonMinimalTagEncoding);

        const std::vector<uint8_t> leadingZeroTag = {0x1FU, 0x80U, 0x20U, 0x00U};
        REQUIRE_EQ(scanDerBounds(leadingZeroTag.data(), leadingZeroTag.size()).status,
                   DerBoundsStatus::NonMinimalTagEncoding);

        const std::vector<uint8_t> nestedLongTag30 = {0x30U, 0x03U, 0x9FU, 0x1EU, 0x00U};
        REQUIRE_EQ(scanDerBounds(nestedLongTag30.data(), nestedLongTag30.size()).status,
                   DerBoundsStatus::NonMinimalTagEncoding);

        // Positive controls: minimal high tags (31 and 128).
        const std::vector<uint8_t> minTag31 = {0x1FU, 0x1FU, 0x00U};
        REQUIRE_EQ(scanDerBounds(minTag31.data(), minTag31.size()).status, DerBoundsStatus::Valid);

        const std::vector<uint8_t> minCtxTag31 = {0x9FU, 0x1FU, 0x01U, 0x42U};
        REQUIRE_EQ(scanDerBounds(minCtxTag31.data(), minCtxTag31.size()).status, DerBoundsStatus::Valid);

        const std::vector<uint8_t> minCtxTag128 = {0x9FU, 0x81U, 0x00U, 0x01U, 0x42U};
        REQUIRE_EQ(scanDerBounds(minCtxTag128.data(), minCtxTag128.size()).status, DerBoundsStatus::Valid);
    }
}

void testDigestSessionMemoryCancelAndIdentity() {
    std::cout << "[4] Testing DigestSession (64 KiB memory bound, cancel polling, FileIdentity)...\n";

    // Build a 300 KiB synthetic PDF with two signed ranges > 64 KiB each.
    const size_t r0Len = 150 * 1024;
    const size_t gapLen = 10 * 1024;
    const size_t r1Len = 140 * 1024;
    const size_t totalSize = r0Len + gapLen + r1Len;

    std::vector<uint8_t> buf(totalSize);
    for (size_t i = 0; i < totalSize; ++i) {
        buf[i] = static_cast<uint8_t>((i * 31U + 7U) & 0xFFU);
    }
    const ByteRange br{0, static_cast<int64_t>(r0Len), static_cast<int64_t>(r0Len + gapLen),
                       static_cast<int64_t>(r1Len)};
    const FileIdentity openId{101, 202, totalSize, 1700000000, 123456789};

    // Reference one-shot SHA-256 over the two signed ranges.
    TestSha256 refSha;
    refSha.update(buf.data(), r0Len);
    refSha.update(buf.data() + r0Len + gapLen, r1Len);
    const auto expectedSha256 = refSha.finalize();

    // Normal chunked hashing: prove reader never reads more than 64 KiB at once.
    {
        MemoryReader reader(buf);
        MockStatProvider statProv(openId);
        TestMultiHashProvider hasher;
        std::atomic<bool> cancel{false};

        DigestSession session(openId);
        const auto res = session.computeSignedRangeDigests(reader, statProv, hasher, br, cancel);
        REQUIRE_EQ(res.status, DigestStatus::Ok);
        REQUIRE_EQ(res.bytesHashed, static_cast<uint64_t>(r0Len + r1Len));
        // ceil(150K/64K) = 3, ceil(140K/64K) = 3 -> 6 chunks total.
        REQUIRE_EQ(res.chunksRead, 6ULL);
        REQUIRE_EQ(reader.readCount, 6ULL);
        REQUIRE(reader.maxSingleRead <= kDigestChunkBytes);
        REQUIRE_EQ(statProv.statCalls, 2ULL);
        REQUIRE_EQ(res.sha256, expectedSha256);
        REQUIRE(!res.sha1.empty() && !res.sha384.empty() && !res.sha512.empty());
    }

    // Cancellation stops promptly mid-stream.
    {
        MemoryReader reader(buf);
        MockStatProvider statProv(openId);
        TestMultiHashProvider hasher;
        std::atomic<bool> cancel{false};
        reader.cancelAfterReads = 2;
        reader.cancelTarget = &cancel;

        DigestSession session(openId);
        const auto res = session.computeSignedRangeDigests(reader, statProv, hasher, br, cancel);
        REQUIRE_EQ(res.status, DigestStatus::Cancelled);
        REQUIRE_EQ(res.chunksRead, 2ULL);
        REQUIRE_EQ(reader.readCount, 2ULL);
        REQUIRE(res.sha256.empty());
    }

    // Before-hash FileIdentity checks: every field (dev, ino, size, mtimeSec, mtimeNsec) must trigger mismatch.
    {
        auto checkBeforeMismatch = [&](FileIdentity mutated) {
            MemoryReader reader(buf);
            MockStatProvider statProv(mutated);
            TestMultiHashProvider hasher;
            std::atomic<bool> cancel{false};
            DigestSession session(openId);
            const auto res = session.computeSignedRangeDigests(reader, statProv, hasher, br, cancel);
            REQUIRE_EQ(res.status, DigestStatus::DocumentChangedBeforeHash);
            REQUIRE_EQ(reader.readCount, 0ULL);
        };

        FileIdentity d = openId; d.dev += 1; checkBeforeMismatch(d);
        FileIdentity i = openId; i.ino += 1; checkBeforeMismatch(i);
        FileIdentity s = openId; s.size += 1; checkBeforeMismatch(s);
        FileIdentity ms = openId; ms.mtimeSec += 1; checkBeforeMismatch(ms);
        FileIdentity mns = openId; mns.mtimeNsec += 1; checkBeforeMismatch(mns);
    }

    // After-hash FileIdentity recheck: file modified mid-hash fails closed and returns no digests.
    {
        MemoryReader reader(buf);
        MockStatProvider statProv(openId);
        TestMultiHashProvider hasher;
        std::atomic<bool> cancel{false};
        reader.mutateIdentityAfterReads = 2;
        reader.statTarget = &statProv.current;

        DigestSession session(openId);
        const auto res = session.computeSignedRangeDigests(reader, statProv, hasher, br, cancel);
        REQUIRE_EQ(res.status, DigestStatus::DocumentChangedAfterHash);
        REQUIRE_EQ(statProv.statCalls, 2ULL);
        REQUIRE(res.sha256.empty());
    }
}

void testCoverageAndTrustArithmetic() {
    std::cout << "[5] Testing CoverageAnalyzer...\n";

    // Single intact signature covering whole file.
    {
        const auto sum = analyzeDocumentCoverage(
            {{true, 1000, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, "Alice"}},
            1000, 1);
        REQUIRE(!sum.signatureCountExceedsCap);
        REQUIRE_EQ(sum.perSignature.size(), 1ULL);
        REQUIRE_EQ(sum.perSignature[0].status, CoverageStatus::WholeDocument);
        REQUIRE_EQ(sum.perSignature[0].uncoveredTrailingBytes, 0ULL);
    }

    // Single intact signature with 181 trailing bytes.
    {
        const auto sum = analyzeDocumentCoverage(
            {{true, 1000, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, "Alice"}},
            1181, 1);
        REQUIRE_EQ(sum.perSignature[0].status, CoverageStatus::ModifiedAfterSigning);
        REQUIRE_EQ(sum.perSignature[0].uncoveredTrailingBytes, 181ULL);
    }

    // Two sequential signatures: later intact + TRUSTED extends earlier signature cleanly.
    {
        const auto sum = analyzeDocumentCoverage(
            {
                {true, 1000, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, "Alice"},
                {true, 2000, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, "Bob"},
            },
            2000, 2);
        REQUIRE_EQ(sum.perSignature[0].status, CoverageStatus::ExtendedByLaterTrustedSignature);
        REQUIRE_EQ(sum.perSignature[0].laterSignerName, std::string("Bob"));
        REQUIRE_EQ(sum.perSignature[1].status, CoverageStatus::WholeDocument);
    }

    // Two sequential signatures: later intact + UNTRUSTED (self-signed attacker) -> amber untrusted extension!
    {
        const auto sum = analyzeDocumentCoverage(
            {
                {true, 1000, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, "Alice"},
                {true, 2000, IntegrityStatus::Intact, SignerTrustStatus::SelfSigned, "Mallory"},
            },
            2000, 2);
        REQUIRE_EQ(sum.perSignature[0].status, CoverageStatus::ExtendedByLaterUntrustedSignature);
        REQUIRE_EQ(sum.perSignature[0].laterSignerName, std::string("Mallory"));
        REQUIRE_EQ(sum.perSignature[1].status, CoverageStatus::WholeDocument);
    }

    // Two sequential signatures: later signature is BROKEN (InvalidDigest) -> does NOT extend earlier signature!
    {
        const auto sum = analyzeDocumentCoverage(
            {
                {true, 1000, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, "Alice"},
                {true, 2000, IntegrityStatus::InvalidDigest, SignerTrustStatus::TrustedSystemRoot, "Broken"},
            },
            2000, 2);
        REQUIRE_EQ(sum.perSignature[0].status, CoverageStatus::ModifiedAfterSigning);
        REQUIRE_EQ(sum.perSignature[0].uncoveredTrailingBytes, 1000ULL);
    }

    // Two intact signatures followed by 250 uncovered trailing bytes -> both report 250 uncovered bytes.
    {
        const auto sum = analyzeDocumentCoverage(
            {
                {true, 1000, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, "Alice"},
                {true, 2000, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, "Bob"},
            },
            2250, 2);
        REQUIRE_EQ(sum.perSignature[0].status, CoverageStatus::ModifiedAfterSigning);
        REQUIRE_EQ(sum.perSignature[0].uncoveredTrailingBytes, 250ULL);
        REQUIRE_EQ(sum.perSignature[1].status, CoverageStatus::ModifiedAfterSigning);
        REQUIRE_EQ(sum.perSignature[1].uncoveredTrailingBytes, 250ULL);
    }

    // Signature count cap boundary: 64 -> false, 65 -> true.
    {
        const auto atCap = analyzeDocumentCoverage(
            {{true, 1000, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, "Alice"}},
            1000, kMaxSignaturesPerDocument);
        REQUIRE(!atCap.signatureCountExceedsCap);

        const auto overCap = analyzeDocumentCoverage(
            {{true, 1000, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, "Alice"}},
            1000, kMaxSignaturesPerDocument + 1);
        REQUIRE(overCap.signatureCountExceedsCap);
    }

    // Whitespace-tail tolerance (T59): <= 4 bytes of PDF whitespace counts as WholeDocument;
    // > 4 bytes or any non-whitespace byte remains ModifiedAfterSigning.
    {
        const uint8_t ws1[] = {'\n'};
        const uint8_t ws4[] = {'\r', '\n', ' ', '\t'};
        const uint8_t nonWs[] = {'\n', 'A'};
        REQUIRE(isPdfWhitespaceTail(ws1, sizeof(ws1)));
        REQUIRE(isPdfWhitespaceTail(ws4, sizeof(ws4)));
        REQUIRE(!isPdfWhitespaceTail(nonWs, sizeof(nonWs)));

        // 1-byte and exact 4-byte whitespace tails count as WholeDocument.
        for (uint64_t okLen : {uint64_t{1}, uint64_t{2}, kMaxBenignWhitespaceTailBytes}) {
            const auto sum = analyzeDocumentCoverage(
                {{true, 1000, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, "Alice"}},
                1000 + okLen, 1, TrailingTailInfo{okLen, true});
            REQUIRE_EQ(sum.perSignature[0].status, CoverageStatus::WholeDocument);
            REQUIRE_EQ(sum.perSignature[0].uncoveredTrailingBytes, 0ULL);
        }

        // 5-byte whitespace tail (over-long by 1 byte) MUST fail as ModifiedAfterSigning.
        {
            const uint64_t overLen = kMaxBenignWhitespaceTailBytes + 1;
            const auto sum = analyzeDocumentCoverage(
                {{true, 1000, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, "Alice"}},
                1000 + overLen, 1, TrailingTailInfo{overLen, true});
            REQUIRE_EQ(sum.perSignature[0].status, CoverageStatus::ModifiedAfterSigning);
            REQUIRE_EQ(sum.perSignature[0].uncoveredTrailingBytes, overLen);
        }

        // 1-byte non-whitespace tail MUST fail as ModifiedAfterSigning.
        {
            const auto sum = analyzeDocumentCoverage(
                {{true, 1000, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, "Alice"}},
                1001, 1, TrailingTailInfo{1, false});
            REQUIRE_EQ(sum.perSignature[0].status, CoverageStatus::ModifiedAfterSigning);
            REQUIRE_EQ(sum.perSignature[0].uncoveredTrailingBytes, 1ULL);
        }

        // Two sequential signatures where the second leaves a 2-byte CRLF tail -> both clean.
        {
            const auto sum = analyzeDocumentCoverage(
                {
                    {true, 1000, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, "Alice"},
                    {true, 2000, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, "Bob"},
                },
                2002, 2, TrailingTailInfo{2, true});
            REQUIRE_EQ(sum.perSignature[0].status, CoverageStatus::ExtendedByLaterTrustedSignature);
            REQUIRE_EQ(sum.perSignature[0].laterSignerName, std::string("Bob"));
            REQUIRE_EQ(sum.perSignature[1].status, CoverageStatus::WholeDocument);
            REQUIRE_EQ(sum.perSignature[1].uncoveredTrailingBytes, 0ULL);
        }

        // WeakKey (e.g. RSA-1024 intact): counts as intact for coverage (WholeDocument),
        // but NEVER counts as a trusted extension for an earlier signature.
        {
            const auto sum = analyzeDocumentCoverage(
                {
                    {true, 1000, IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, "Alice"},
                    {true, 2000, IntegrityStatus::WeakKey, SignerTrustStatus::WeakChain, "WeakBob"},
                },
                2000, 2);
            REQUIRE_EQ(sum.perSignature[0].status, CoverageStatus::ExtendedByLaterUntrustedSignature);
            REQUIRE_EQ(sum.perSignature[0].laterSignerName, std::string("WeakBob"));
            REQUIRE_EQ(sum.perSignature[1].status, CoverageStatus::WholeDocument);
        }
    }
}

void testBadgeDerivation() {
    std::cout << "[6] Testing BadgeDerivation table and MalformedCms/UnsupportedEncoding split...\n";

    // 6a. DER bounds & ContentsExtract split: valid BER -> UnsupportedEncoding, truly malformed -> MalformedCms.
    {
        for (DerBoundsStatus berStatus : {DerBoundsStatus::IndefiniteLengthUnsupported,
                                          DerBoundsStatus::NonMinimalLength,
                                          DerBoundsStatus::NonMinimalTagEncoding}) {
            REQUIRE(isUnsupportedDerEncoding(berStatus));
            REQUIRE_EQ(mapDerBoundsToIntegrity(berStatus), IntegrityStatus::UnsupportedEncoding);
        }
        for (DerBoundsStatus badStatus : {DerBoundsStatus::EmptyInput,
                                          DerBoundsStatus::ExceedsMaxBytes,
                                          DerBoundsStatus::MaxDepthExceeded,
                                          DerBoundsStatus::TruncatedTagOrLength,
                                          DerBoundsStatus::LengthBytesOverflow,
                                          DerBoundsStatus::DeclaredLengthExceedsParent,
                                          DerBoundsStatus::TrailingBytesAfterRoot,
                                          DerBoundsStatus::InvalidZeroTag}) {
            REQUIRE(!isUnsupportedDerEncoding(badStatus));
            REQUIRE_EQ(mapDerBoundsToIntegrity(badStatus), IntegrityStatus::MalformedCms);
        }
        REQUIRE_EQ(mapDerBoundsToIntegrity(DerBoundsStatus::Valid), IntegrityStatus::Intact);

        REQUIRE_EQ(mapExtractFailureToIntegrity(ContentsExtractStatus::IndefiniteLengthUnsupported),
                   IntegrityStatus::UnsupportedEncoding);
        for (ContentsExtractStatus mal : {ContentsExtractStatus::EmptyContents,
                                          ContentsExtractStatus::DecodedSizeExceedsLimit,
                                          ContentsExtractStatus::DerHeaderInvalid,
                                          ContentsExtractStatus::DerDeclaredLengthExceedsBuffer}) {
            REQUIRE_EQ(mapExtractFailureToIntegrity(mal), IntegrityStatus::MalformedCms);
        }
        for (ContentsExtractStatus wrap : {ContentsExtractStatus::InvalidByteRange,
                                           ContentsExtractStatus::MissingOpenDelimiter,
                                           ContentsExtractStatus::MissingCloseDelimiter,
                                           ContentsExtractStatus::InvalidHexCharacter,
                                           ContentsExtractStatus::OddHexDigits,
                                           ContentsExtractStatus::NonZeroTrailingPadding}) {
            REQUIRE_EQ(mapExtractFailureToIntegrity(wrap), IntegrityStatus::WrappingMismatch);
        }
    }

    BadgeInput base{};
    base.integrity = IntegrityStatus::Intact;
    base.trust = SignerTrustStatus::TrustedSystemRoot;
    base.revocation = RevocationStatus::NotCheckedOffline;
    base.signingTimeKind = SigningTimeKind::VerifiedTimestamp;
    base.evalTimeBasis = EvalTimeBasis::VerifiedTimestamp;
    base.signingTimeText = "2026-12-13T12:00:00Z";
    base.coverage = CoverageStatus::WholeDocument;
    base.totalSignatureCount = 1;

    // 6b. Green baseline.
    {
        const auto r = deriveSignatureBadge(base);
        REQUIRE_EQ(r.badge, TopLevelBadge::VerifiedOffline);
        REQUIRE_EQ(r.badgeLabel, std::string("Signature intact (offline check)"));
        REQUIRE_EQ(r.offlineNotice, std::string("Offline check only — revocation is not checked."));
        REQUIRE(r.timeBasisText.find("TSA trusted") != std::string::npos);
        REQUIRE(r.truncationWarning.empty());
    }

    // Extended by later trusted signature stays green and names signer.
    {
        BadgeInput in = base;
        in.coverage = CoverageStatus::ExtendedByLaterTrustedSignature;
        in.laterSignerName = "Bob Signer";
        const auto r = deriveSignatureBadge(in);
        REQUIRE_EQ(r.badge, TopLevelBadge::VerifiedOffline);
        REQUIRE(r.coverageText.find("Bob Signer") != std::string::npos);
    }

    // Extended by later UNTRUSTED signature -> amber and names signer.
    {
        BadgeInput in = base;
        in.coverage = CoverageStatus::ExtendedByLaterUntrustedSignature;
        in.laterSignerName = "Mallory";
        const auto r = deriveSignatureBadge(in);
        REQUIRE_EQ(r.badge, TopLevelBadge::ValidWithWarnings);
        REQUIRE_EQ(r.badgeLabel, std::string("Signature intact, with warnings"));
        REQUIRE(r.coverageText.find("Mallory") != std::string::npos);
        REQUIRE(r.coverageText.find("untrusted") != std::string::npos);
    }

    // 6c. Amber warning rows: RSA-1024/WeakKey, WeakChain, SHA-1, Expired, NotYetValid (clock hint!),
    // UnknownIssuer, SelfSigned, InvalidKeyUsage, ChainError (depth/CA constraint), ModifiedAfterSigning,
    // and > 64 signatures cap.
    {
        BadgeInput weakKey = base;
        weakKey.integrity = IntegrityStatus::WeakKey;
        const auto rWeakKey = deriveSignatureBadge(weakKey);
        REQUIRE_EQ(rWeakKey.badge, TopLevelBadge::ValidWithWarnings);
        REQUIRE_EQ(rWeakKey.badgeLabel, std::string("Signature intact, with warnings"));
        REQUIRE(rWeakKey.integrityText.find("weak signing key") != std::string::npos);

        // WeakKey + WeakChain (typical RSA-1024 fixture result) stays amber, NOT CannotVerify or red Invalid.
        BadgeInput weakKeyAndChain = weakKey;
        weakKeyAndChain.trust = SignerTrustStatus::WeakChain;
        REQUIRE_EQ(deriveSignatureBadge(weakKeyAndChain).badge, TopLevelBadge::ValidWithWarnings);

        BadgeInput expired = base;
        expired.trust = SignerTrustStatus::ExpiredAtEvalTime;
        REQUIRE_EQ(deriveSignatureBadge(expired).badge, TopLevelBadge::ValidWithWarnings);

        BadgeInput notYet = base;
        notYet.trust = SignerTrustStatus::NotYetValidAtEvalTime;
        const auto rNotYet = deriveSignatureBadge(notYet);
        REQUIRE_EQ(rNotYet.badge, TopLevelBadge::ValidWithWarnings);
        REQUIRE(rNotYet.trustText.find("check your system clock") != std::string::npos);

        BadgeInput unknown = base;
        unknown.trust = SignerTrustStatus::UnknownIssuer;
        const auto rUnknown = deriveSignatureBadge(unknown);
        REQUIRE_EQ(rUnknown.badge, TopLevelBadge::ValidWithWarnings);
        REQUIRE_EQ(rUnknown.badgeLabel, std::string("Signature intact, with warnings"));

        BadgeInput selfSigned = base;
        selfSigned.trust = SignerTrustStatus::SelfSigned;
        REQUIRE_EQ(deriveSignatureBadge(selfSigned).badge, TopLevelBadge::ValidWithWarnings);

        // Certificate policy/chain-depth issues are amber warnings, never red Invalid.
        BadgeInput invalidKu = base;
        invalidKu.trust = SignerTrustStatus::InvalidKeyUsage;
        const auto rInvalidKu = deriveSignatureBadge(invalidKu);
        REQUIRE_EQ(rInvalidKu.badge, TopLevelBadge::ValidWithWarnings);
        REQUIRE_EQ(rInvalidKu.badgeLabel, std::string("Signature intact, with warnings"));
        REQUIRE(rInvalidKu.trustText.find("not authorized for signing") != std::string::npos);

        BadgeInput chainErr = base;
        chainErr.trust = SignerTrustStatus::ChainError;
        const auto rChainErr = deriveSignatureBadge(chainErr);
        REQUIRE_EQ(rChainErr.badge, TopLevelBadge::ValidWithWarnings);
        REQUIRE_EQ(rChainErr.badgeLabel, std::string("Signature intact, with warnings"));

        BadgeInput sha1 = base;
        sha1.integrity = IntegrityStatus::WeakSha1;
        REQUIRE_EQ(deriveSignatureBadge(sha1).badge, TopLevelBadge::ValidWithWarnings);

        BadgeInput mod = base;
        mod.coverage = CoverageStatus::ModifiedAfterSigning;
        mod.uncoveredTrailingBytes = 181;
        const auto rMod = deriveSignatureBadge(mod);
        REQUIRE_EQ(rMod.badge, TopLevelBadge::ValidWithWarnings);
        REQUIRE(rMod.coverageText.find("181") != std::string::npos);

        BadgeInput over64 = base;
        over64.totalSignatureCount = kMaxSignaturesPerDocument + 1;
        const auto rOver64 = deriveSignatureBadge(over64);
        REQUIRE_EQ(rOver64.badge, TopLevelBadge::ValidWithWarnings);
        REQUIRE(!rOver64.truncationWarning.empty());

        BadgeInput weakChain = base;
        weakChain.trust = SignerTrustStatus::WeakChain;
        const auto rWeak = deriveSignatureBadge(weakChain);
        REQUIRE_EQ(rWeak.badge, TopLevelBadge::ValidWithWarnings);
        REQUIRE(rWeak.trustText.find("weak") != std::string::npos);
    }

    // 6d. Neutral CannotVerify rows: all 5 unverifiable crypto/format reasons plus DocumentChangedOnDisk
    // (nothing was verified; tells user to reopen the document) and unknown/out-of-range enum fallbacks.
    // Every reason must state explicitly that it does NOT mean the signature is invalid.
    {
        struct CannotVerifyCase {
            IntegrityStatus status;
            SignerTrustStatus trust;
            const char* expectedSubstring;
        };
        const std::array<CannotVerifyCase, 7> cases = {{
            {IntegrityStatus::UnsupportedEncoding, SignerTrustStatus::NotEvaluated, "non-DER / BER"},
            {IntegrityStatus::UnsupportedEncoding, SignerTrustStatus::TrustedSystemRoot, "non-DER / BER"},
            {IntegrityStatus::UnsupportedAlgorithm, SignerTrustStatus::TrustedSystemRoot, "unsupported cryptographic algorithm"},
            {IntegrityStatus::UnsupportedLegacyCms, SignerTrustStatus::NotEvaluated, "legacy CMS"},
            {IntegrityStatus::UnsupportedSubFilter, SignerTrustStatus::NotEvaluated, "SubFilter"},
            {IntegrityStatus::WeakAlgorithm, SignerTrustStatus::TrustedSystemRoot, "MD5"},
            {IntegrityStatus::DocumentChangedOnDisk, SignerTrustStatus::NotEvaluated, "reopen the document"},
        }};
        for (const auto& c : cases) {
            BadgeInput in = base;
            in.integrity = c.status;
            in.trust = c.trust;
            in.coverage = CoverageStatus::WholeDocument;
            const auto r = deriveSignatureBadge(in);
            REQUIRE_EQ(r.badge, TopLevelBadge::CannotVerify);
            REQUIRE_EQ(r.badgeLabel, std::string("Signature cannot be verified"));
            REQUIRE(r.integrityText.find(c.expectedSubstring) != std::string::npos);
            REQUIRE(r.integrityText.find("does not mean the signature is invalid") != std::string::npos);
        }

        // DocumentChangedOnDisk must stay CannotVerify even with stale trust/coverage fields.
        {
            BadgeInput changed = base;
            changed.integrity = IntegrityStatus::DocumentChangedOnDisk;
            changed.trust = SignerTrustStatus::TrustedSystemRoot;
            const auto rChanged = deriveSignatureBadge(changed);
            REQUIRE_EQ(rChanged.badge, TopLevelBadge::CannotVerify);
            REQUIRE_EQ(rChanged.badgeLabel, std::string("Signature cannot be verified"));
            REQUIRE(rChanged.integrityText.find("Document changed on disk") != std::string::npos);
            REQUIRE(rChanged.integrityText.find("reopen the document") != std::string::npos);
        }

        // NotEvaluated trust with Intact integrity must never yield green VerifiedOffline.
        BadgeInput intactNotEval = base;
        intactNotEval.trust = SignerTrustStatus::NotEvaluated;
        REQUIRE_EQ(deriveSignatureBadge(intactNotEval).badge, TopLevelBadge::CannotVerify);

        // Unknown / out-of-range enum values must fall back to CannotVerify, NEVER red Invalid.
        {
            BadgeInput unkIntegrity = base;
            unkIntegrity.integrity = static_cast<IntegrityStatus>(99);
            const auto r = deriveSignatureBadge(unkIntegrity);
            REQUIRE_EQ(r.badge, TopLevelBadge::CannotVerify);
            REQUIRE_EQ(r.badgeLabel, std::string("Signature cannot be verified"));
        }
        {
            BadgeInput unkTrust = base;
            unkTrust.trust = static_cast<SignerTrustStatus>(99);
            const auto r = deriveSignatureBadge(unkTrust);
            REQUIRE_EQ(r.badge, TopLevelBadge::CannotVerify);
            REQUIRE_EQ(r.badgeLabel, std::string("Signature cannot be verified"));
        }
        {
            BadgeInput unkRev = base;
            unkRev.revocation = static_cast<RevocationStatus>(99);
            const auto r = deriveSignatureBadge(unkRev);
            REQUIRE_EQ(r.badge, TopLevelBadge::CannotVerify);
            REQUIRE_EQ(r.badgeLabel, std::string("Signature cannot be verified"));
        }
        {
            BadgeInput unkCov = base;
            unkCov.coverage = static_cast<CoverageStatus>(99);
            const auto r = deriveSignatureBadge(unkCov);
            REQUIRE_EQ(r.badge, TopLevelBadge::CannotVerify);
            REQUIRE_EQ(r.badgeLabel, std::string("Signature cannot be verified"));
        }
    }

    // 6e. Red invalid rows: provably broken integrity MUST override TrustedSystemRoot + WholeDocument
    // and unknown trust values; among certificate trust errors, ONLY CertSignatureInvalid is red.
    for (IntegrityStatus badIntegrity : {IntegrityStatus::InvalidDigest,
                                         IntegrityStatus::WrappingMismatch,
                                         IntegrityStatus::MalformedCms,
                                         IntegrityStatus::InvalidContentType}) {
        BadgeInput in = base;
        in.trust = SignerTrustStatus::TrustedSystemRoot;
        in.coverage = CoverageStatus::WholeDocument;
        in.integrity = badIntegrity;
        const auto r = deriveSignatureBadge(in);
        REQUIRE_EQ(r.badge, TopLevelBadge::Invalid);
        REQUIRE_EQ(r.badgeLabel, std::string("Signature invalid"));
    }
    {
        BadgeInput brokenWithUnknownTrust = base;
        brokenWithUnknownTrust.integrity = IntegrityStatus::InvalidDigest;
        brokenWithUnknownTrust.trust = static_cast<SignerTrustStatus>(99);
        REQUIRE_EQ(deriveSignatureBadge(brokenWithUnknownTrust).badge, TopLevelBadge::Invalid);
    }
    {
        BadgeInput badCertSig = base;
        badCertSig.trust = SignerTrustStatus::CertSignatureInvalid;
        const auto r = deriveSignatureBadge(badCertSig);
        REQUIRE_EQ(r.badge, TopLevelBadge::Invalid);
        REQUIRE_EQ(r.badgeLabel, std::string("Signature invalid"));
        REQUIRE(r.trustText.find("cryptographically invalid") != std::string::npos);
    }
    {
        BadgeInput revoked = base;
        revoked.revocation = RevocationStatus::CheckedEmbeddedRevoked;
        REQUIRE_EQ(deriveSignatureBadge(revoked).badge, TopLevelBadge::Invalid);
    }
    {
        BadgeInput unverifiedBr = base;
        unverifiedBr.coverage = CoverageStatus::UnverifiedByteRange;
        REQUIRE_EQ(deriveSignatureBadge(unverifiedBr).badge, TopLevelBadge::Invalid);
    }
}

void testCaBundleDiscovery() {
    std::cout << "[6b] Testing pure CA bundle discovery precedence and validation...\n";

    struct FakeEntry {
        bool isRegular = true;
        uint64_t size = 1024;
    };

    auto makeProbe = [](const std::vector<std::pair<std::string, FakeEntry>>& files) -> CaBundleProbeFn {
        return [files](const std::string& p) -> CaBundleProbeResult {
            for (const auto& kv : files) {
                if (kv.first == p) {
                    return CaBundleProbeResult{true, kv.second.isRegular, kv.second.size};
                }
            }
            return CaBundleProbeResult{false, false, 0};
        };
    };

    // 1. SSL_CERT_FILE wins over helperDefaultPath and all system fallbacks.
    {
        auto probe = makeProbe({
            {"/custom/env.pem", {true, 2048}},
            {"/helper/default.pem", {true, 4096}},
            {"/etc/ssl/certs/ca-certificates.crt", {true, 8192}},
            {"/etc/pki/tls/certs/ca-bundle.crt", {true, 8192}},
            {"/etc/ssl/cert.pem", {true, 8192}},
            {"/etc/pki/tls/cert.pem", {true, 8192}},
        });
        const auto res = discoverCaBundle(CaBundleEnv{"/custom/env.pem"}, "/helper/default.pem", probe);
        REQUIRE(res.found);
        REQUIRE_EQ(res.source, CaBundleSource::EnvSslCertFile);
        REQUIRE_EQ(res.path, std::string("/custom/env.pem"));
        REQUIRE_EQ(res.sizeBytes, 2048ULL);
    }

    // 2. Empty/missing SSL_CERT_FILE -> helper default path wins over all system fallbacks.
    {
        auto probe = makeProbe({
            {"/helper/default.pem", {true, 4096}},
            {"/etc/ssl/certs/ca-certificates.crt", {true, 8192}},
            {"/etc/pki/tls/certs/ca-bundle.crt", {true, 8192}},
            {"/etc/ssl/cert.pem", {true, 8192}},
            {"/etc/pki/tls/cert.pem", {true, 8192}},
        });
        const auto res = discoverCaBundle(CaBundleEnv{""}, "/helper/default.pem", probe);
        REQUIRE(res.found);
        REQUIRE_EQ(res.source, CaBundleSource::HelperDefaultPath);
        REQUIRE_EQ(res.path, std::string("/helper/default.pem"));
        REQUIRE_EQ(res.sizeBytes, 4096ULL);
    }

    // 3. Non-regular file (directory/FIFO) and oversized (> 4 MiB) and 0-byte empty files MUST be rejected.
    {
        auto probe = makeProbe({
            {"/env/dir_or_fifo", {false, 4096}},
            {"/helper/oversized.pem", {true, kMaxCaBundleBytes + 1}},
            {"/etc/ssl/certs/ca-certificates.crt", {true, 0}},
            {"/etc/pki/tls/certs/ca-bundle.crt", {true, kMaxCaBundleBytes}},  // exact 4 MiB cap is accepted!
        });
        const auto res = discoverCaBundle(CaBundleEnv{"/env/dir_or_fifo"}, "/helper/oversized.pem", probe);
        REQUIRE(res.found);
        REQUIRE_EQ(res.source, CaBundleSource::FallbackRedHatFedora);
        REQUIRE_EQ(res.path, std::string("/etc/pki/tls/certs/ca-bundle.crt"));
        REQUIRE_EQ(res.sizeBytes, kMaxCaBundleBytes);

        // When ONLY a non-regular file or ONLY an oversized file exists, discovery MUST return found=false.
        auto onlyNonReg = makeProbe({{"/env/fifo", {false, 512}}});
        REQUIRE(!discoverCaBundle(CaBundleEnv{"/env/fifo"}, "", onlyNonReg).found);

        auto onlyOversized = makeProbe({{"/env/huge.pem", {true, kMaxCaBundleBytes + 1}}});
        REQUIRE(!discoverCaBundle(CaBundleEnv{"/env/huge.pem"}, "", onlyOversized).found);
    }

    // 4. Exact fallback precedence across all four standard Linux paths.
    {
        auto p1 = makeProbe({
            {"/etc/ssl/certs/ca-certificates.crt", {true, 100}},
            {"/etc/pki/tls/certs/ca-bundle.crt", {true, 100}},
            {"/etc/ssl/cert.pem", {true, 100}},
            {"/etc/pki/tls/cert.pem", {true, 100}},
        });
        const auto r1 = discoverCaBundle(CaBundleEnv{}, "", p1);
        REQUIRE(r1.found);
        REQUIRE_EQ(r1.source, CaBundleSource::FallbackDebianUbuntu);
        REQUIRE_EQ(r1.path, std::string("/etc/ssl/certs/ca-certificates.crt"));

        auto p2 = makeProbe({
            {"/etc/pki/tls/certs/ca-bundle.crt", {true, 100}},
            {"/etc/ssl/cert.pem", {true, 100}},
            {"/etc/pki/tls/cert.pem", {true, 100}},
        });
        const auto r2 = discoverCaBundle(CaBundleEnv{}, "", p2);
        REQUIRE(r2.found);
        REQUIRE_EQ(r2.source, CaBundleSource::FallbackRedHatFedora);
        REQUIRE_EQ(r2.path, std::string("/etc/pki/tls/certs/ca-bundle.crt"));

        auto p3 = makeProbe({
            {"/etc/ssl/cert.pem", {true, 100}},
            {"/etc/pki/tls/cert.pem", {true, 100}},
        });
        const auto r3 = discoverCaBundle(CaBundleEnv{}, "", p3);
        REQUIRE(r3.found);
        REQUIRE_EQ(r3.source, CaBundleSource::FallbackSslCertPem);
        REQUIRE_EQ(r3.path, std::string("/etc/ssl/cert.pem"));

        auto p4 = makeProbe({
            {"/etc/pki/tls/cert.pem", {true, 100}},
        });
        const auto r4 = discoverCaBundle(CaBundleEnv{}, "", p4);
        REQUIRE(r4.found);
        REQUIRE_EQ(r4.source, CaBundleSource::FallbackPkiCertPem);
        REQUIRE_EQ(r4.path, std::string("/etc/pki/tls/cert.pem"));
    }

    // 5. None found and null probe callback fail closed.
    {
        auto emptyProbe = makeProbe({});
        const auto none = discoverCaBundle(CaBundleEnv{"/missing/a"}, "/missing/b", emptyProbe);
        REQUIRE(!none.found);
        REQUIRE_EQ(none.source, CaBundleSource::None);
        REQUIRE(none.path.empty());

        const auto nullFn = discoverCaBundle(CaBundleEnv{"/a"}, "/b", CaBundleProbeFn{});
        REQUIRE(!nullFn.found);
    }

    // 6. Labels are non-empty for every enum value.
    for (CaBundleSource src : {CaBundleSource::None, CaBundleSource::EnvSslCertFile,
                               CaBundleSource::HelperDefaultPath, CaBundleSource::FallbackDebianUbuntu,
                               CaBundleSource::FallbackRedHatFedora, CaBundleSource::FallbackSslCertPem,
                               CaBundleSource::FallbackPkiCertPem}) {
        REQUIRE(caBundleSourceLabel(src) != nullptr);
        REQUIRE(std::strlen(caBundleSourceLabel(src)) > 0);
    }

    // 7. Real filesystem probe sanity check: directory is non-regular, nonexistent does not exist.
    {
        const auto dirProbe = probeCaBundleFileOnDisk(std::filesystem::temp_directory_path().string());
        REQUIRE(dirProbe.exists);
        REQUIRE(!dirProbe.isRegularFile);

        const auto missingProbe = probeCaBundleFileOnDisk("/nonexistent_t60_ca_bundle_path_987654.pem");
        REQUIRE(!missingProbe.exists);
    }
}

// Extracts all `/ByteRange [ a b c d ]` tuples from a PDF byte buffer for fixture testing.
std::vector<ByteRange> parseByteRangesFromPdfBytes(const std::vector<uint8_t>& pdf) {
    std::vector<ByteRange> out;
    const std::string text(reinterpret_cast<const char*>(pdf.data()), pdf.size());
    size_t pos = 0;
    const std::string needle = "/ByteRange";
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        pos += needle.size();
        const size_t open = text.find('[', pos);
        if (open == std::string::npos) break;
        const size_t close = text.find(']', open);
        if (close == std::string::npos) break;
        std::istringstream iss(text.substr(open + 1, close - open - 1));
        std::vector<int64_t> nums;
        int64_t v = 0;
        while (iss >> v) {
            nums.push_back(v);
        }
        if (nums.size() == 4) {
            out.push_back(ByteRange{nums[0], nums[1], nums[2], nums[3]});
        }
        pos = close + 1;
    }
    return out;
}

void testPromotedFixtures(const std::filesystem::path& fixtureDir) {
    std::cout << "[7] Testing promoted fixtures & SHA256SUMS in " << fixtureDir.string() << "...\n";

    // 7a. Verify SHA256SUMS for every promoted fixture + root.crt.
    const auto sumsPath = fixtureDir / "SHA256SUMS";
    std::ifstream sumsFile(sumsPath);
    REQUIRE(sumsFile.is_open());

    size_t verifiedFiles = 0;
    std::string line;
    while (std::getline(sumsFile, line)) {
        if (line.empty()) continue;
        // Format: "<64-hex>  <filename>"
        REQUIRE(line.size() > 66);
        const std::string expectedHex = line.substr(0, 64);
        size_t nameStart = 64;
        while (nameStart < line.size() && (line[nameStart] == ' ' || line[nameStart] == '*')) {
            ++nameStart;
        }
        std::string filename = line.substr(nameStart);
        while (!filename.empty() && (filename.back() == '\r' || filename.back() == '\n')) {
            filename.pop_back();
        }
        std::ifstream f(fixtureDir / filename, std::ios::binary);
        REQUIRE(f.is_open());
        std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        TestSha256 sha;
        sha.update(data.data(), data.size());
        const std::string actualHex = toHexLower(sha.finalize());
        REQUIRE_EQ(actualHex, expectedHex);
        ++verifiedFiles;
    }
    REQUIRE_EQ(verifiedFiles, 27ULL);  // 25 PDFs + root.crt + root_t59.crt

    // 7b. Run ByteRangeValidator, ContentsExtractor, DerBoundsScanner, and DigestSession on all 25 PDFs.
    struct ExpectedFixture {
        const char* name;
        size_t expectedSigCount;
        ContentsExtractStatus expectedExtract;
        DerBoundsStatus expectedDer;
        bool expectTrailingBytes;
    };
    const std::array<ExpectedFixture, 25> fixtures = {{
        {"01_valid.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"02_tampered_content.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"03_appended_incremental.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, true},
        {"04_wrapping_mismatch.pdf", 1, ContentsExtractStatus::MissingOpenDelimiter, DerBoundsStatus::EmptyInput, false},
        {"05_expired_cert.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"06_not_yet_valid_cert.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"07_self_signed.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"08_wrong_key_usage.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"09_sha1_sig.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"10_md5_sig.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"11_unsupported_rsa1024.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"12_rfc3161_timestamped.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"13_two_sequential_sigs.pdf", 2, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"14_docmdp_cert_p1.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"15_corrupted_cms.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"16_truncated_cms.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::InvalidZeroTag, false},
        {"17_corrupted_signerinfo_sig.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"18_corrupted_signed_attrs.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"19_corrupted_msg_digest_attr.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"20_weak_chain_rsa1024_ca.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"21_weak_chain_sha1_ca.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"22_weak_chain_md5_ca.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"23_two_signer_infos.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"24_missing_content_type.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
        {"25_wrong_content_type.pdf", 1, ContentsExtractStatus::Ok, DerBoundsStatus::Valid, false},
    }};

    for (const auto& fx : fixtures) {
        std::ifstream f(fixtureDir / fx.name, std::ios::binary);
        REQUIRE(f.is_open());
        std::vector<uint8_t> pdf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        const auto brs = parseByteRangesFromPdfBytes(pdf);
        REQUIRE_EQ(brs.size(), fx.expectedSigCount);

        std::vector<SignatureCoverageInput> covInputs;
        for (size_t i = 0; i < brs.size(); ++i) {
            const auto vr = validateByteRange(brs[i], pdf.size());
            REQUIRE_EQ(vr.status, ByteRangeStatus::Valid);

            MemoryReader reader(pdf);
            const auto ext = extractContentsFromGap(reader, brs[i], pdf.size());
            REQUIRE_EQ(ext.status, fx.expectedExtract);

            bool derOk = false;
            if (ext.ok()) {
                const auto der = scanDerBounds(ext.derBytes.data(), ext.derBytes.size());
                REQUIRE_EQ(der.status, fx.expectedDer);
                derOk = der.ok();
                if (derOk) {
                    REQUIRE_EQ(der.rootTotalLength, ext.derBytes.size());
                }

                // Run DigestSession over the real fixture bytes.
                const FileIdentity id{1, 1, pdf.size(), 1000, 0};
                MockStatProvider statProv(id);
                TestMultiHashProvider hasher;
                std::atomic<bool> cancel{false};
                DigestSession sess(id);
                const auto dig = sess.computeSignedRangeDigests(reader, statProv, hasher, brs[i], cancel);
                REQUIRE_EQ(dig.status, DigestStatus::Ok);
                REQUIRE_EQ(dig.sha256.size(), 32ULL);
            }

            SignatureCoverageInput ci{};
            ci.byteRangeValid = (ext.ok());
            ci.signedEnd = vr.signedEnd;
            if (!ext.ok()) {
                ci.integrity = IntegrityStatus::WrappingMismatch;
            } else if (!derOk) {
                ci.integrity = IntegrityStatus::MalformedCms;
            } else {
                ci.integrity = IntegrityStatus::Intact;
            }
            ci.trust = SignerTrustStatus::TrustedSystemRoot;
            ci.signerDisplayName = (i == 0) ? "Alice" : "Bob";
            covInputs.push_back(ci);
        }

        const auto cov = analyzeDocumentCoverage(covInputs, pdf.size(), covInputs.size());
        if (fx.expectTrailingBytes) {
            REQUIRE_EQ(cov.perSignature[0].status, CoverageStatus::ModifiedAfterSigning);
            REQUIRE(cov.perSignature[0].uncoveredTrailingBytes > 0);
        } else if (fx.expectedSigCount == 2) {
            REQUIRE_EQ(cov.perSignature[0].status, CoverageStatus::ExtendedByLaterTrustedSignature);
            REQUIRE_EQ(cov.perSignature[0].laterSignerName, std::string("Bob"));
            REQUIRE_EQ(cov.perSignature[1].status, CoverageStatus::WholeDocument);
        } else if (fx.expectedExtract == ContentsExtractStatus::Ok) {
            REQUIRE_EQ(cov.perSignature[0].status, CoverageStatus::WholeDocument);
        }
        std::cout << "  fixture=" << fx.name
                  << " sigs=" << brs.size()
                  << " extract=" << static_cast<int>(fx.expectedExtract)
                  << " der=" << static_cast<int>(fx.expectedDer) << " OK\n";
    }
}

void testPropertyRandomizedInvariants() {
    std::cout << "[8] Running randomized property tests (ByteRange, Gap round-trip, Coverage reference model)...\n";
    std::mt19937_64 rng(572026);

    // 8a. 2,000 randomized ByteRange trials against mathematical specification.
    for (int t = 0; t < 2000; ++t) {
        const uint64_t fileSize = (t % 20 == 0)
                                      ? (kMaxSignedPdfBytes + (rng() % 1000) + 1)
                                      : ((t % 25 == 0) ? 0ULL : (1ULL + (rng() % 100000ULL)));
        const int64_t off0 = (t % 7 == 0) ? static_cast<int64_t>((rng() % 5) - 1) : 0;
        const int64_t len0 = static_cast<int64_t>(rng() % 60000) - 5;
        const int64_t off1 = static_cast<int64_t>(rng() % 80000) - 5;
        const int64_t len1 = static_cast<int64_t>(rng() % 60000) - 5;
        const ByteRange br{off0, len0, off1, len1};

        const auto res = validateByteRange(br, fileSize);
        const bool refOk = (fileSize > 0 && fileSize <= kMaxSignedPdfBytes &&
                            off0 == 0 && len0 > 0 && off1 >= 0 && len1 > 0 &&
                            static_cast<uint64_t>(len0) < static_cast<uint64_t>(off1) &&
                            static_cast<uint64_t>(off1) <= fileSize &&
                            static_cast<uint64_t>(len1) <= fileSize - static_cast<uint64_t>(off1));
        REQUIRE_EQ(res.ok(), refOk);
        if (refOk) {
            REQUIRE_EQ(res.gapOffset, static_cast<uint64_t>(len0));
            REQUIRE_EQ(res.gapOffset + res.gapLength, static_cast<uint64_t>(off1));
            REQUIRE_EQ(res.signedEnd, static_cast<uint64_t>(off1) + static_cast<uint64_t>(len1));
        }
    }

    // 8b. 500 randomized DER gap round-trips with whitespace, zero-padding, and adversarial bit flips.
    static constexpr char kWs[] = {' ', '\t', '\r', '\n', '\f'};
    for (int t = 0; t < 500; ++t) {
        const size_t payloadLen = 1 + static_cast<size_t>(rng() % 512);
        std::vector<uint8_t> payload(payloadLen);
        for (auto& b : payload) b = static_cast<uint8_t>(rng() & 0xFFU);
        const auto der = makeDerTlv(0x30U, makeDerTlv(0x04U, payload));
        const size_t zeroPad = static_cast<size_t>(rng() % 64);

        std::vector<uint8_t> padded = der;
        padded.insert(padded.end(), zeroPad, 0x00U);
        const std::string hex = toHexLower(padded);

        std::string gap = "<";
        for (size_t i = 0; i < hex.size(); ++i) {
            char c = hex[i];
            if ((rng() & 1U) && c >= 'a' && c <= 'f') c = static_cast<char>(c - 'a' + 'A');
            gap.push_back(c);
            if ((rng() % 17U) == 0) gap.push_back(kWs[rng() % 5]);
        }
        gap.push_back('>');

        ByteRange br{};
        const auto pdf = wrapGapInPdf(gap, br);
        MemoryReader reader(pdf);
        const auto ext = extractContentsFromGap(reader, br, pdf.size());
        REQUIRE_EQ(ext.status, ContentsExtractStatus::Ok);
        REQUIRE_EQ(ext.derBytes, der);
        REQUIRE_EQ(ext.strippedZeroPaddingBytes, zeroPad);
        REQUIRE_EQ(scanDerBounds(ext.derBytes.data(), ext.derBytes.size()).status, DerBoundsStatus::Valid);

        // If zero padding > 0, flipping any padding byte to non-zero MUST fail with NonZeroTrailingPadding.
        if (zeroPad > 0) {
            padded[der.size() + (rng() % zeroPad)] = static_cast<uint8_t>(1U + (rng() % 255U));
            ByteRange badBr{};
            const auto badPdf = wrapGapInPdf("<" + toHexLower(padded) + ">", badBr);
            MemoryReader badReader(badPdf);
            REQUIRE_EQ(extractContentsFromGap(badReader, badBr, badPdf.size()).status,
                       ContentsExtractStatus::NonZeroTrailingPadding);
        }
    }

    // 8c. 2,000 randomized multi-signature coverage chains checked against an independent reference model.
    const std::array<IntegrityStatus, 4> intChoices = {
        IntegrityStatus::Intact, IntegrityStatus::WeakSha1,
        IntegrityStatus::InvalidDigest, IntegrityStatus::MalformedCms};
    const std::array<SignerTrustStatus, 4> trustChoices = {
        SignerTrustStatus::TrustedSystemRoot, SignerTrustStatus::SelfSigned,
        SignerTrustStatus::UnknownIssuer, SignerTrustStatus::ExpiredAtEvalTime};

    for (int t = 0; t < 2000; ++t) {
        const uint64_t fileSize = 500 + (rng() % 50000);
        const size_t n = 1 + static_cast<size_t>(rng() % 8);
        const size_t totalCount = (t % 15 == 0) ? (kMaxSignaturesPerDocument + 1 + (rng() % 20)) : n;

        std::vector<SignatureCoverageInput> sigs(n);
        for (size_t i = 0; i < n; ++i) {
            sigs[i].byteRangeValid = (rng() % 10 != 0);
            sigs[i].signedEnd = (rng() % 3 == 0) ? fileSize : (1 + (rng() % fileSize));
            sigs[i].integrity = intChoices[rng() % intChoices.size()];
            sigs[i].trust = trustChoices[rng() % trustChoices.size()];
            sigs[i].signerDisplayName = "Signer_" + std::to_string(i);
        }

        const auto actual = analyzeDocumentCoverage(sigs, fileSize, totalCount);
        REQUIRE_EQ(actual.signatureCountExceedsCap, totalCount > kMaxSignaturesPerDocument);
        REQUIRE_EQ(actual.perSignature.size(), n);

        // Simple independent reference model.
        uint64_t refMaxIntact = 0;
        bool refHasEofIntact = false;
        bool refAnyEofUntrusted = false;
        for (const auto& s : sigs) {
            const bool intact = s.byteRangeValid &&
                                (s.integrity == IntegrityStatus::Intact || s.integrity == IntegrityStatus::WeakSha1);
            if (!intact || s.signedEnd > fileSize) continue;
            if (s.signedEnd > refMaxIntact) refMaxIntact = s.signedEnd;
            if (s.signedEnd == fileSize) {
                refHasEofIntact = true;
                const bool trusted = (s.integrity == IntegrityStatus::Intact &&
                                      s.trust == SignerTrustStatus::TrustedSystemRoot);
                if (!trusted) refAnyEofUntrusted = true;
            }
        }

        for (size_t i = 0; i < n; ++i) {
            const auto& s = sigs[i];
            const auto& got = actual.perSignature[i];
            if (!s.byteRangeValid || s.signedEnd > fileSize) {
                REQUIRE_EQ(got.status, CoverageStatus::UnverifiedByteRange);
            } else if (s.signedEnd == fileSize) {
                REQUIRE_EQ(got.status, CoverageStatus::WholeDocument);
                REQUIRE_EQ(got.uncoveredTrailingBytes, 0ULL);
            } else if (refHasEofIntact) {
                if (refAnyEofUntrusted) {
                    REQUIRE_EQ(got.status, CoverageStatus::ExtendedByLaterUntrustedSignature);
                } else {
                    REQUIRE_EQ(got.status, CoverageStatus::ExtendedByLaterTrustedSignature);
                }
                REQUIRE(!got.laterSignerName.empty());
            } else {
                REQUIRE_EQ(got.status, CoverageStatus::ModifiedAfterSigning);
                REQUIRE_EQ(got.uncoveredTrailingBytes, fileSize - std::max(s.signedEnd, refMaxIntact));
            }
        }
    }
}

}  // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cerr << "Usage: test_signature_structure <fixtures_signatures_dir>\n";
        return 2;
    }

    testByteRangeValidator();
    testContentsExtractor();
    testDerBoundsScanner();
    testDigestSessionMemoryCancelAndIdentity();
    testCoverageAndTrustArithmetic();
    testBadgeDerivation();
    testCaBundleDiscovery();
    testPromotedFixtures(std::filesystem::path(argv[1]));
    testPropertyRandomizedInvariants();

    std::cout << "ALL SIGNATURE STRUCTURE TESTS PASSED!\n";
    return 0;
}

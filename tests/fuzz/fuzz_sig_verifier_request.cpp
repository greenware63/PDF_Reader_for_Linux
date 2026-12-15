#include "sig/VerifierProtocol.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <random>
#include <vector>

namespace {

using namespace pdf::sig;

void fuzzOneInput(const uint8_t* data, size_t size) {
    // 1. Fuzz full request frame decoder + round-trip invariant.
    {
        VerifierRequest req{};
        const VerifierErrorCode rc = decodeVerifierRequestFrame(data, size, req);
        if (rc == VerifierErrorCode::Ok) {
            if (req.cmsBytes.empty() || req.cmsBytes.size() > kMaxCmsBlobBytes) {
                std::cerr << "FUZZ INVARIANT VIOLATION: decoded request CMS size out of bounds\n";
                std::abort();
            }
            if ((!req.sha1.empty() && req.sha1.size() != kSha1DigestBytes) ||
                (!req.sha256.empty() && req.sha256.size() != kSha256DigestBytes) ||
                (!req.sha384.empty() && req.sha384.size() != kSha384DigestBytes) ||
                (!req.sha512.empty() && req.sha512.size() != kSha512DigestBytes)) {
                std::cerr << "FUZZ INVARIANT VIOLATION: decoded digest length invalid\n";
                std::abort();
            }
            std::vector<uint8_t> reencoded;
            if (!encodeVerifierRequestFrame(req, reencoded) ||
                reencoded.size() != size ||
                std::memcmp(reencoded.data(), data, size) != 0) {
                std::cerr << "FUZZ INVARIANT VIOLATION: request frame round-trip mismatch\n";
                std::abort();
            }
        }
    }

    // 2. Fuzz raw request payload decoder directly.
    {
        VerifierRequest req{};
        (void)decodeVerifierRequestPayload(data, size, req);
    }

    // 3. Fuzz full response frame decoder + string-cap invariant.
    {
        VerifierResponse resp{};
        const VerifierErrorCode rc = decodeVerifierResponseFrame(data, size, resp);
        if (rc == VerifierErrorCode::Ok) {
            for (const std::string* s : {
                     &resp.timestampTimeIso, &resp.claimedSigningTimeIso,
                     &resp.signerSubject, &resp.signerIssuer, &resp.signerSerialHex,
                     &resp.signerNotBeforeIso, &resp.signerNotAfterIso,
                     &resp.signerFingerprintSha256Hex, &resp.signerKeyAlgorithm,
                     &resp.digestAlgorithm, &resp.signatureAlgorithm, &resp.diagnosticDetail}) {
                if (s->size() > kMaxVerifierStringBytes) {
                    std::cerr << "FUZZ INVARIANT VIOLATION: response string exceeds 1 KiB cap\n";
                    std::abort();
                }
            }
        }
    }
}

}  // namespace

#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    fuzzOneInput(data, size);
    return 0;
}
#else
int main() {
    std::cout << "Running Sig Verifier Request Frame Fuzz Harness (T58)...\n";

    std::vector<std::vector<uint8_t>> corpus;
    corpus.push_back({});
    corpus.push_back({0x31U, 0x56U, 0x53U, 0x50U});  // truncated header

    // Valid request seed.
    {
        VerifierRequest req{};
        req.hasEvalTime = true;
        req.evalTimeUnix = 1800057600LL;
        req.expectCaFd = true;
        req.sha256.assign(kSha256DigestBytes, 0xABU);
        req.cmsBytes = {0x30U, 0x02U, 0x05U, 0x00U};
        std::vector<uint8_t> frame;
        if (encodeVerifierRequestFrame(req, frame)) {
            corpus.push_back(frame);
            // Wrong version variant
            auto badVer = frame;
            badVer[4] = 99;
            corpus.push_back(std::move(badVer));
            // Wrong magic variant
            auto badMagic = frame;
            badMagic[0] ^= 0xFFU;
            corpus.push_back(std::move(badMagic));
            // Oversized payloadLen header
            auto overLen = frame;
            overLen[11] = 0x7FU;
            corpus.push_back(std::move(overLen));
        }
    }

    // Valid response seed.
    {
        VerifierResponse resp = makeVerifierErrorResponse(VerifierErrorCode::Ok, "seed");
        resp.signerSubject = "CN=Fuzz Seed";
        corpus.push_back(encodeVerifierResponseFrame(resp));
    }

    for (const auto& seed : corpus) {
        fuzzOneInput(seed.data(), seed.size());
    }

    std::mt19937 rng(58001);
    constexpr int kIterations = 5000;
    for (int i = 0; i < kIterations; ++i) {
        std::vector<uint8_t> buf = corpus[rng() % corpus.size()];
        const int ops = 1 + static_cast<int>(rng() % 8);
        for (int m = 0; m < ops; ++m) {
            switch (rng() % 5) {
                case 0:  // Bit flip
                    if (!buf.empty()) {
                        buf[rng() % buf.size()] ^= static_cast<uint8_t>(1U << (rng() % 8));
                    }
                    break;
                case 1:  // Boundary byte overwrite
                    if (!buf.empty()) {
                        static constexpr uint8_t kVals[] = {0x00U, 0x01U, 0x02U, 0x0FU, 0x1FU, 0x20U, 0x7FU, 0x80U, 0xFFU};
                        buf[rng() % buf.size()] = kVals[rng() % sizeof(kVals)];
                    }
                    break;
                case 2:  // Truncate
                    if (!buf.empty()) {
                        buf.resize(rng() % buf.size());
                    }
                    break;
                case 3: {  // Insert random bytes
                    const size_t n = 1 + (rng() % 32);
                    const size_t pos = buf.empty() ? 0 : (rng() % buf.size());
                    std::vector<uint8_t> extra(n);
                    for (auto& b : extra) b = static_cast<uint8_t>(rng() & 0xFFU);
                    buf.insert(buf.begin() + static_cast<ptrdiff_t>(pos), extra.begin(), extra.end());
                    if (buf.size() > 4096) buf.resize(4096);
                    break;
                }
                case 4:  // Overwrite header field
                    if (buf.size() >= kVerifierFrameHeaderBytes) {
                        const size_t off = rng() % kVerifierFrameHeaderBytes;
                        buf[off] = static_cast<uint8_t>(rng() & 0xFFU);
                    }
                    break;
            }
        }
        fuzzOneInput(buf.data(), buf.size());
    }

    std::cout << "  -> Passed: " << corpus.size() << " seeds + " << kIterations
              << " mutated inputs survived without crash, leak, or invariant violation.\n";
    return 0;
}
#endif

#include "CmsVerifier.h"
#include "sig/ByteRangeValidator.h"
#include "sig/ContentsExtractor.h"
#include "sig/DerBoundsScanner.h"
#include "sig/VerifierProtocol.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace pdf::sig;

std::vector<uint8_t> g_caPemBytes;

class SliceReader final : public IPositionalReader {
public:
    SliceReader(const uint8_t* data, size_t size) : m_data(data), m_size(size) {}

    size_t readAt(uint64_t offset, uint8_t* dst, size_t length) override {
        if (offset >= m_size) return 0;
        const size_t avail = static_cast<size_t>(std::min<uint64_t>(length, m_size - offset));
        std::memcpy(dst, m_data + offset, avail);
        return avail;
    }

private:
    const uint8_t* m_data;
    size_t m_size;
};

std::vector<uint8_t> makeDerTlv(uint8_t tag, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> out;
    out.push_back(tag);
    const size_t n = payload.size();
    if (n < 0x80) {
        out.push_back(static_cast<uint8_t>(n));
    } else {
        std::array<uint8_t, 8> lb{};
        size_t lc = 0;
        size_t tmp = n;
        while (tmp > 0) {
            lb[lc++] = static_cast<uint8_t>(tmp & 0xFFU);
            tmp >>= 8U;
        }
        out.push_back(static_cast<uint8_t>(0x80U | lc));
        for (size_t i = lc; i > 0; --i) out.push_back(lb[i - 1]);
    }
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

std::vector<uint8_t> makeNestedSeq(size_t depth) {
    std::vector<uint8_t> cur = {0x05U, 0x00U};
    for (size_t i = 0; i < depth; ++i) {
        cur = makeDerTlv(0x30U, cur);
    }
    return cur;
}

void fuzzOneInput(const uint8_t* data, size_t size) {
    VerifierRequest req{};
    req.hasEvalTime = true;
    req.evalTimeUnix = 1800057600LL;  // 2027-01-15T00:00:00Z
    req.expectCaFd = !g_caPemBytes.empty();
    req.sha1.assign(kSha1DigestBytes, 0x11U);
    req.sha256.assign(kSha256DigestBytes, 0x22U);
    req.sha384.assign(kSha384DigestBytes, 0x33U);
    req.sha512.assign(kSha512DigestBytes, 0x44U);
    req.cmsBytes.assign(data, data + size);

    const VerifierResponse resp = verifyCmsRequest(req, g_caPemBytes);

    // Core security invariants:
    if (size == 0 || size > kMaxCmsBlobBytes) {
        if (resp.errorCode != VerifierErrorCode::CmsSizeOutOfRange) {
            std::cerr << "FUZZ INVARIANT VIOLATION: oversized/empty CMS not rejected with CmsSizeOutOfRange\n";
            std::abort();
        }
    } else {
        const DerBoundsResult bounds = scanDerBounds(data, size);
        if (!bounds.ok()) {
            const VerifierErrorCode expectedCode =
                isUnsupportedDerEncoding(bounds.status)
                    ? VerifierErrorCode::UnsupportedEncoding
                    : VerifierErrorCode::DerBoundsRejected;
            if (resp.errorCode != expectedCode ||
                resp.integrity != mapDerBoundsToIntegrity(bounds.status)) {
                std::cerr << "FUZZ INVARIANT VIOLATION: DER bounds failure bypassed or misclassified before OpenSSL\n";
                std::abort();
            }
        }
    }

    for (const std::string* s : {
             &resp.timestampTimeIso, &resp.claimedSigningTimeIso,
             &resp.signerSubject, &resp.signerIssuer, &resp.signerSerialHex,
             &resp.signerNotBeforeIso, &resp.signerNotAfterIso,
             &resp.signerFingerprintSha256Hex, &resp.signerKeyAlgorithm,
             &resp.digestAlgorithm, &resp.signatureAlgorithm, &resp.diagnosticDetail}) {
        if (s->size() > kMaxVerifierStringBytes) {
            std::cerr << "FUZZ INVARIANT VIOLATION: response string exceeded 1 KiB cap\n";
            std::abort();
        }
    }

    // Response must always serialize & deserialize cleanly.
    const std::vector<uint8_t> wire = encodeVerifierResponseFrame(resp);
    VerifierResponse decoded{};
    if (decodeVerifierResponseFrame(wire.data(), wire.size(), decoded) != VerifierErrorCode::Ok) {
        std::cerr << "FUZZ INVARIANT VIOLATION: response failed wire round-trip\n";
        std::abort();
    }
}

void seedFromFixtureDir(const std::filesystem::path& dir, std::vector<std::vector<uint8_t>>& corpus) {
    if (!std::filesystem::exists(dir)) return;

    const auto rootPath = dir / "root.crt";
    if (std::filesystem::exists(rootPath)) {
        std::ifstream rf(rootPath, std::ios::binary);
        g_caPemBytes.assign((std::istreambuf_iterator<char>(rf)), std::istreambuf_iterator<char>());
    }

    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".pdf") {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());

    for (const auto& p : files) {
        std::ifstream ifs(p, std::ios::binary);
        if (!ifs.is_open()) continue;
        std::vector<uint8_t> pdf((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        const std::string text(reinterpret_cast<const char*>(pdf.data()), pdf.size());
        size_t pos = text.find("/ByteRange");
        while (pos != std::string::npos) {
            const size_t open = text.find('[', pos);
            const size_t close = (open != std::string::npos) ? text.find(']', open) : std::string::npos;
            if (close == std::string::npos) break;
            std::istringstream iss(text.substr(open + 1, close - open - 1));
            int64_t a = 0, b = 0, c = 0, d = 0;
            if (iss >> a >> b >> c >> d) {
                const ByteRange br{a, b, c, d};
                SliceReader reader(pdf.data(), pdf.size());
                const auto ext = extractContentsFromGap(reader, br, pdf.size());
                if (ext.ok()) {
                    corpus.push_back(ext.derBytes);
                }
            }
            pos = text.find("/ByteRange", close + 1);
        }
    }
}

}  // namespace

#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static const bool warmed = warmupOpenSslForSandbox();
    (void)warmed;
    fuzzOneInput(data, size);
    return 0;
}
#else
int main(int argc, char* argv[]) {
    std::cout << "Running CMS Verify Fuzz Harness (T58)...\n";
    if (!warmupOpenSslForSandbox()) {
        std::cerr << "OpenSSL warmup failed\n";
        return 1;
    }

    std::vector<std::vector<uint8_t>> corpus;

    // 1. Hostile blobs matching the T56 spike hostile archetypes.
    corpus.push_back({});
    corpus.push_back({0x30U, 0x00U});
    corpus.push_back({0x00U, 0x00U});
    corpus.push_back({0x20U, 0x00U});
    corpus.push_back({0x30U, 0x80U, 0x05U, 0x00U, 0x00U, 0x00U});  // BER indefinite
    corpus.push_back({0x04U, 0x81U, 0x05U, 0x41U, 0x42U, 0x43U, 0x44U, 0x45U});  // non-minimal len
    corpus.push_back({0x1FU, 0x1EU, 0x00U});                       // non-minimal tag
    corpus.push_back({0x30U, 0x84U, 0xFFU, 0xFFU, 0xFFU, 0xFFU});  // 4 GiB length
    corpus.push_back(makeNestedSeq(32));
    corpus.push_back(makeNestedSeq(33));
    corpus.push_back(makeNestedSeq(150));
    corpus.push_back(makeNestedSeq(1000));
    // Oversized 4 MiB blob (verified once directly as a seed; excluded from mutation loop to keep ASan fast).
    {
        const auto over4mb = makeDerTlv(0x30U, makeDerTlv(0x04U, std::vector<uint8_t>(4 * 1024 * 1024, 0x41U)));
        fuzzOneInput(over4mb.data(), over4mb.size());
    }

    // 2. Promoted fixture CMS seeds.
    if (argc >= 2) {
        seedFromFixtureDir(std::filesystem::path(argv[1]), corpus);
    }

    for (const auto& seed : corpus) {
        fuzzOneInput(seed.data(), seed.size());
    }

    // 3. Deterministic mutation loop (3,000 iterations through full verifyCmsRequest).
    std::mt19937 rng(58002);
    constexpr int kIterations = 3000;
    for (int i = 0; i < kIterations; ++i) {
        std::vector<uint8_t> mut = corpus[rng() % corpus.size()];
        if (mut.size() > 8192) mut.resize(rng() % 4096);

        const int ops = 1 + static_cast<int>(rng() % 6);
        for (int m = 0; m < ops; ++m) {
            switch (rng() % 4) {
                case 0:
                    if (!mut.empty()) {
                        mut[rng() % mut.size()] ^= static_cast<uint8_t>(1U << (rng() % 8));
                    }
                    break;
                case 1:
                    if (!mut.empty()) {
                        static constexpr uint8_t kInteresting[] = {
                            0x00U, 0x04U, 0x05U, 0x06U, 0x1FU, 0x20U, 0x30U, 0x31U, 0x80U, 0x81U, 0x82U, 0xA0U, 0xFFU};
                        mut[rng() % mut.size()] = kInteresting[rng() % sizeof(kInteresting)];
                    }
                    break;
                case 2:
                    if (!mut.empty()) {
                        mut.resize(rng() % mut.size());
                    }
                    break;
                case 3: {
                    const size_t n = 1 + (rng() % 16);
                    const size_t pos = mut.empty() ? 0 : (rng() % mut.size());
                    std::vector<uint8_t> extra(n);
                    for (auto& b : extra) b = static_cast<uint8_t>(rng() & 0xFFU);
                    mut.insert(mut.begin() + static_cast<ptrdiff_t>(pos), extra.begin(), extra.end());
                    break;
                }
            }
        }
        fuzzOneInput(mut.data(), mut.size());
    }

    std::cout << "  -> Passed: " << corpus.size() << " seeds + 4MiB seed + " << kIterations
              << " mutated CMS inputs survived without crash, leak, or invariant violation.\n";
    return 0;
}
#endif

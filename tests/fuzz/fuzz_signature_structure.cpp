#include "sig/BadgeDerivation.h"
#include "sig/ByteRangeValidator.h"
#include "sig/ContentsExtractor.h"
#include "sig/CoverageAnalyzer.h"
#include "sig/DerBoundsScanner.h"
#include "sig/SignatureTypes.h"

#include <algorithm>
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

void fuzzOneInput(const uint8_t* data, size_t size) {
    // 1. Direct DER bounds scan must never crash or allocate unbounded memory.
    const auto derRes = scanDerBounds(data, size);
    if (derRes.ok()) {
        if (derRes.maxDepth > kMaxAsn1NestingDepth || size > kMaxCmsBlobBytes ||
            derRes.rootTotalLength != size) {
            std::cerr << "FUZZ INVARIANT VIOLATION in scanDerBounds\n";
            std::abort();
        }
    }

    // 2. Treat input as a synthetic PDF with ByteRange derived from first 16 bytes (when present)
    //    and also as a raw `<...>` gap wrapped in minimal prefix/suffix.
    if (size >= 16) {
        int64_t v0 = 0, v1 = 0, v2 = 0, v3 = 0;
        int32_t raw[4]{};
        std::memcpy(raw, data, 16);
        v0 = raw[0];
        v1 = raw[1];
        v2 = raw[2];
        v3 = raw[3];
        const ByteRange br{v0, v1, v2, v3};
        const auto vr = validateByteRange(br, size);
        SliceReader reader(data, size);
        const auto ext = extractContentsFromGap(reader, br, size);
        if (ext.ok()) {
            if (!vr.ok() || ext.derBytes.size() > kMaxCmsBlobBytes || ext.derBytes.empty()) {
                std::cerr << "FUZZ INVARIANT VIOLATION in extractContentsFromGap (raw)\n";
                std::abort();
            }
            const auto innerDer = scanDerBounds(ext.derBytes.data(), ext.derBytes.size());
            if (innerDer.ok() && innerDer.maxDepth > kMaxAsn1NestingDepth) {
                std::cerr << "FUZZ INVARIANT VIOLATION in inner scanDerBounds\n";
                std::abort();
            }
        }
    }

    // Wrap input directly as a ByteRange gap `[0, 4, 4 + size, 4]`.
    if (size <= kMaxCmsBlobBytes * 4 + 16) {
        std::vector<uint8_t> pdf;
        pdf.reserve(size + 8);
        pdf.insert(pdf.end(), {'%', 'P', 'D', 'F'});
        pdf.insert(pdf.end(), data, data + size);
        pdf.insert(pdf.end(), {'%', 'E', 'O', 'F'});
        const ByteRange br{0, 4, static_cast<int64_t>(4 + size), 4};
        SliceReader reader(pdf.data(), pdf.size());
        const auto ext = extractContentsFromGap(reader, br, pdf.size());
        if (ext.ok()) {
            if (ext.derBytes.size() > kMaxCmsBlobBytes || ext.derBytes.empty()) {
                std::cerr << "FUZZ INVARIANT VIOLATION in extractContentsFromGap (wrapped)\n";
                std::abort();
            }
            (void)scanDerBounds(ext.derBytes.data(), ext.derBytes.size());
        }
    }

    // 3. Drive CoverageAnalyzer + BadgeDerivation from fuzz bytes and assert core security invariants.
    if (size >= 8) {
        const size_t n = 1 + (data[0] % 8);
        const uint64_t fileSize = 100 + (static_cast<uint64_t>(data[1]) * 100ULL);
        const size_t totalCount = (data[2] % 5 == 0) ? (kMaxSignaturesPerDocument + 1 + (data[2] % 10)) : n;

        std::vector<SignatureCoverageInput> sigs(n);
        for (size_t i = 0; i < n; ++i) {
            const uint8_t b = data[(3 + i) % size];
            sigs[i].byteRangeValid = (b & 0x01U) != 0;
            sigs[i].signedEnd = (b & 0x02U) ? fileSize : (1ULL + ((static_cast<uint64_t>(b) * 13ULL) % fileSize));
            sigs[i].integrity = static_cast<IntegrityStatus>((b >> 2) % kIntegrityStatusCount);
            sigs[i].trust = static_cast<SignerTrustStatus>((b >> 4) % kSignerTrustStatusCount);
            sigs[i].signerDisplayName = "FuzzSigner";
        }
        const auto cov = analyzeDocumentCoverage(sigs, fileSize, totalCount);
        for (size_t i = 0; i < n; ++i) {
            BadgeInput bi{};
            bi.integrity = sigs[i].integrity;
            bi.trust = sigs[i].trust;
            bi.coverage = cov.perSignature[i].status;
            bi.uncoveredTrailingBytes = cov.perSignature[i].uncoveredTrailingBytes;
            bi.laterSignerName = cov.perSignature[i].laterSignerName;
            bi.totalSignatureCount = totalCount;
            const auto br = deriveSignatureBadge(bi);
            if (br.badgeLabel.empty() || br.offlineNotice.empty()) {
                std::cerr << "FUZZ INVARIANT VIOLATION: empty badge text\n";
                std::abort();
            }
            if (totalCount > kMaxSignaturesPerDocument && br.badge == TopLevelBadge::VerifiedOffline) {
                std::cerr << "FUZZ INVARIANT VIOLATION: >64 signatures produced green badge\n";
                std::abort();
            }
            if (bi.integrity == IntegrityStatus::DocumentChangedOnDisk &&
                br.badge != TopLevelBadge::CannotVerify) {
                std::cerr << "FUZZ INVARIANT VIOLATION: DocumentChangedOnDisk must map to CannotVerify\n";
                std::abort();
            }
        }

        // Also fuzz out-of-range enum fallback: must always fall back to CannotVerify, never red Invalid.
        BadgeInput unk{};
        unk.integrity = IntegrityStatus::Intact;
        unk.trust = static_cast<SignerTrustStatus>(kSignerTrustStatusCount + (data[0] % 50));
        unk.coverage = CoverageStatus::WholeDocument;
        if (deriveSignatureBadge(unk).badge != TopLevelBadge::CannotVerify) {
            std::cerr << "FUZZ INVARIANT VIOLATION: unknown trust enum did not fall back to CannotVerify\n";
            std::abort();
        }
    }
}

std::vector<uint8_t> makeNestedSeq(size_t depth) {
    std::vector<uint8_t> cur = {0x05U, 0x00U};
    for (size_t i = 0; i < depth; ++i) {
        std::vector<uint8_t> next;
        next.push_back(0x30U);
        if (cur.size() < 0x80) {
            next.push_back(static_cast<uint8_t>(cur.size()));
        } else if (cur.size() <= 0xFF) {
            next.push_back(0x81U);
            next.push_back(static_cast<uint8_t>(cur.size()));
        } else {
            next.push_back(0x82U);
            next.push_back(static_cast<uint8_t>((cur.size() >> 8) & 0xFFU));
            next.push_back(static_cast<uint8_t>(cur.size() & 0xFFU));
        }
        next.insert(next.end(), cur.begin(), cur.end());
        cur = std::move(next);
    }
    return cur;
}

void seedFromFixtureDir(const std::filesystem::path& dir, std::vector<std::vector<uint8_t>>& corpus) {
    if (!std::filesystem::exists(dir)) return;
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
                const auto vr = validateByteRange(br, pdf.size());
                if (vr.ok()) {
                    // Add raw gap bytes and extracted DER bytes to the fuzz corpus.
                    corpus.emplace_back(pdf.begin() + static_cast<ptrdiff_t>(vr.gapOffset),
                                        pdf.begin() + static_cast<ptrdiff_t>(vr.gapOffset + vr.gapLength));
                    SliceReader reader(pdf.data(), pdf.size());
                    const auto ext = extractContentsFromGap(reader, br, pdf.size());
                    if (ext.ok()) {
                        corpus.push_back(ext.derBytes);
                    }
                }
            }
            pos = text.find("/ByteRange", close + 1);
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
int main(int argc, char* argv[]) {
    std::cout << "Running Signature Structure Fuzz Harness (T57)...\n";

    std::vector<std::vector<uint8_t>> corpus;

    // 1. Hostile & boundary seeds.
    corpus.push_back({});
    corpus.push_back({0x30U});
    corpus.push_back({0x30U, 0x00U});
    corpus.push_back({0x30U, 0x02U, 0x05U, 0x00U});
    corpus.push_back({0x30U, 0x80U, 0x05U, 0x00U, 0x00U, 0x00U});  // BER indefinite
    corpus.push_back({0x30U, 0x84U, 0xFFU, 0xFFU, 0xFFU, 0xFFU});  // 4 GiB length attack
    corpus.push_back({0x30U, 0x85U, 0x01U, 0x02U, 0x03U, 0x04U, 0x05U});
    corpus.push_back({0x1FU, 0x81U, 0x81U, 0x81U, 0x81U, 0x81U});  // runaway high tag
    corpus.push_back({0x00U, 0x00U});                              // BER EOC zero tag
    corpus.push_back({0x20U, 0x00U});                              // reserved Universal constructed tag 0
    corpus.push_back({0x04U, 0x81U, 0x05U, 0x41U, 0x42U, 0x43U, 0x44U, 0x45U});  // non-minimal length
    corpus.push_back({0x04U, 0x82U, 0x00U, 0x80U});                // leading-zero length
    corpus.push_back({0x1FU, 0x1EU, 0x00U});                       // non-minimal tag < 31
    corpus.push_back({0x1FU, 0x80U, 0x20U, 0x00U});                // leading-zero base-128 tag
    corpus.push_back(makeNestedSeq(32));
    corpus.push_back(makeNestedSeq(33));
    corpus.push_back(makeNestedSeq(64));

    auto addAscii = [&](const std::string& s) {
        corpus.emplace_back(s.begin(), s.end());
    };
    addAscii("<>");
    addAscii("<30020500>");
    addAscii("<30020500000000>");
    addAscii("<30020500000100>");
    addAscii("<300>");
    addAscii("<30GG>");
    addAscii("30020500>");
    addAscii("<30020500");
    addAscii("<308005000000>");

    // 2. Real fixture seeds when directory passed.
    if (argc >= 2) {
        seedFromFixtureDir(std::filesystem::path(argv[1]), corpus);
    }

    // Run baseline seeds.
    for (const auto& seed : corpus) {
        fuzzOneInput(seed.data(), seed.size());
    }

    // 3. Deterministic corpus-mutation loop (4,000 iterations).
    std::mt19937 rng(57001);
    constexpr int kIterations = 4000;
    for (int i = 0; i < kIterations; ++i) {
        const auto& base = corpus[rng() % corpus.size()];
        std::vector<uint8_t> mutated = base;

        // Keep mutation working set bounded so ASan runs quickly while hitting boundary sizes.
        if (mutated.size() > 8192 && (i % 20 != 0)) {
            mutated.resize(rng() % 2048);
        }

        const int ops = 1 + static_cast<int>(rng() % 8);
        for (int m = 0; m < ops; ++m) {
            switch (rng() % 5) {
                case 0:  // Bit flip
                    if (!mutated.empty()) {
                        const size_t pos = rng() % mutated.size();
                        mutated[pos] ^= static_cast<uint8_t>(1U << (rng() % 8));
                    }
                    break;
                case 1:  // Boundary byte overwrite (ASN.1 tags/lengths & hex delimiters)
                    if (!mutated.empty()) {
                        static constexpr uint8_t kInteresting[] = {
                            0x00U, 0x30U, 0x31U, 0x04U, 0x80U, 0x81U, 0x84U, 0xFFU, '<', '>', '0', 'F', 'G', ' '};
                        const size_t pos = rng() % mutated.size();
                        mutated[pos] = kInteresting[rng() % sizeof(kInteresting)];
                    }
                    break;
                case 2:  // Truncate
                    if (!mutated.empty()) {
                        mutated.resize(rng() % mutated.size());
                    }
                    break;
                case 3: {  // Insert random bytes
                    const size_t n = 1 + (rng() % 16);
                    const size_t pos = mutated.empty() ? 0 : (rng() % mutated.size());
                    std::vector<uint8_t> extra(n);
                    for (auto& b : extra) b = static_cast<uint8_t>(rng() & 0xFFU);
                    mutated.insert(mutated.begin() + static_cast<ptrdiff_t>(pos), extra.begin(), extra.end());
                    break;
                }
                case 4: {  // Splice another corpus entry prefix
                    const auto& other = corpus[rng() % corpus.size()];
                    if (!other.empty()) {
                        const size_t take = std::min<size_t>(other.size(), 1 + (rng() % 64));
                        const size_t pos = mutated.empty() ? 0 : (rng() % mutated.size());
                        mutated.insert(mutated.begin() + static_cast<ptrdiff_t>(pos),
                                       other.begin(), other.begin() + static_cast<ptrdiff_t>(take));
                    }
                    break;
                }
            }
        }

        fuzzOneInput(mutated.data(), mutated.size());
    }

    std::cout << "  -> Passed: " << corpus.size() << " seeds + " << kIterations
              << " mutated inputs survived without crash, leak, or invariant violation.\n";
    return 0;
}
#endif

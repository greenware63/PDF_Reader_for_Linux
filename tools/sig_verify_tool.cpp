// Developer CLI tool (not installed in product builds; T59) that drives the real
// signature structure library, chunked DigestSession, and sandboxed pdf_sig_verifier
// helper on a PDF and emits a JSON verdict per signature for oracle comparison.

#include "sig/BadgeDerivation.h"
#include "sig/ByteRangeValidator.h"
#include "sig/ContentsExtractor.h"
#include "sig/CoverageAnalyzer.h"
#include "sig/DigestSession.h"
#include "sig/SignatureTypes.h"
#include "sig/VerifierProtocol.h"
#include "sig/VerifierRunner.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

using namespace pdf::sig;

class FdPositionalReader final : public IPositionalReader {
public:
    explicit FdPositionalReader(int fd) : m_fd(fd) {}

    size_t readAt(uint64_t offset, uint8_t* dst, size_t length) override {
        size_t total = 0;
        while (total < length) {
            const ssize_t n = pread(m_fd, dst + total, length - total, static_cast<off_t>(offset + total));
            if (n <= 0) break;
            total += static_cast<size_t>(n);
        }
        return total;
    }

private:
    int m_fd = -1;
};

class FdStatProvider final : public IFileStatProvider {
public:
    explicit FdStatProvider(int fd) : m_fd(fd) {}

    bool statCurrent(FileIdentity& outId) override {
        struct stat st{};
        if (fstat(m_fd, &st) != 0) return false;
        outId.dev = static_cast<uint64_t>(st.st_dev);
        outId.ino = static_cast<uint64_t>(st.st_ino);
        outId.size = (st.st_size >= 0) ? static_cast<uint64_t>(st.st_size) : 0ULL;
        outId.mtimeSec = static_cast<int64_t>(st.st_mtim.tv_sec);
        outId.mtimeNsec = static_cast<int64_t>(st.st_mtim.tv_nsec);
        return true;
    }

private:
    int m_fd = -1;
};

class OpenSslMultiHashProvider final : public IHashProvider {
public:
    OpenSslMultiHashProvider() {
        m_sha1 = EVP_MD_CTX_new();
        m_sha256 = EVP_MD_CTX_new();
        m_sha384 = EVP_MD_CTX_new();
        m_sha512 = EVP_MD_CTX_new();
    }

    ~OpenSslMultiHashProvider() override {
        EVP_MD_CTX_free(m_sha1);
        EVP_MD_CTX_free(m_sha256);
        EVP_MD_CTX_free(m_sha384);
        EVP_MD_CTX_free(m_sha512);
    }

    bool reset() override {
        return m_sha1 && m_sha256 && m_sha384 && m_sha512 &&
               EVP_DigestInit_ex(m_sha1, EVP_sha1(), nullptr) == 1 &&
               EVP_DigestInit_ex(m_sha256, EVP_sha256(), nullptr) == 1 &&
               EVP_DigestInit_ex(m_sha384, EVP_sha384(), nullptr) == 1 &&
               EVP_DigestInit_ex(m_sha512, EVP_sha512(), nullptr) == 1;
    }

    bool update(const uint8_t* data, size_t length) override {
        return EVP_DigestUpdate(m_sha1, data, length) == 1 &&
               EVP_DigestUpdate(m_sha256, data, length) == 1 &&
               EVP_DigestUpdate(m_sha384, data, length) == 1 &&
               EVP_DigestUpdate(m_sha512, data, length) == 1;
    }

    bool finalize(DigestAlgorithm algo, std::vector<uint8_t>& outDigest) override {
        EVP_MD_CTX* src = nullptr;
        switch (algo) {
            case DigestAlgorithm::Sha1: src = m_sha1; break;
            case DigestAlgorithm::Sha256: src = m_sha256; break;
            case DigestAlgorithm::Sha384: src = m_sha384; break;
            case DigestAlgorithm::Sha512: src = m_sha512; break;
        }
        if (src == nullptr) return false;
        EVP_MD_CTX* copy = EVP_MD_CTX_new();
        if (copy == nullptr) return false;
        bool ok = (EVP_MD_CTX_copy_ex(copy, src) == 1);
        outDigest.resize(EVP_MAX_MD_SIZE);
        unsigned int outLen = 0;
        if (ok) {
            ok = (EVP_DigestFinal_ex(copy, outDigest.data(), &outLen) == 1);
        }
        EVP_MD_CTX_free(copy);
        if (!ok) {
            outDigest.clear();
            return false;
        }
        outDigest.resize(outLen);
        return true;
    }

private:
    EVP_MD_CTX* m_sha1 = nullptr;
    EVP_MD_CTX* m_sha256 = nullptr;
    EVP_MD_CTX* m_sha384 = nullptr;
    EVP_MD_CTX* m_sha512 = nullptr;
};

std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20U || c >= 0x7FU) {
                    char buf[8]{};
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

const char* extractStatusName(ContentsExtractStatus s) {
    switch (s) {
        case ContentsExtractStatus::Ok: return "Ok";
        case ContentsExtractStatus::InvalidByteRange: return "InvalidByteRange";
        case ContentsExtractStatus::ReadFailed: return "ReadFailed";
        case ContentsExtractStatus::GapTooSmall: return "GapTooSmall";
        case ContentsExtractStatus::MissingOpenDelimiter: return "MissingOpenDelimiter";
        case ContentsExtractStatus::MissingCloseDelimiter: return "MissingCloseDelimiter";
        case ContentsExtractStatus::InvalidHexCharacter: return "InvalidHexCharacter";
        case ContentsExtractStatus::OddHexDigits: return "OddHexDigits";
        case ContentsExtractStatus::DecodedSizeExceedsLimit: return "DecodedSizeExceedsLimit";
        case ContentsExtractStatus::EmptyContents: return "EmptyContents";
        case ContentsExtractStatus::IndefiniteLengthUnsupported: return "IndefiniteLengthUnsupported";
        case ContentsExtractStatus::DerHeaderInvalid: return "DerHeaderInvalid";
        case ContentsExtractStatus::DerDeclaredLengthExceedsBuffer: return "DerDeclaredLengthExceedsBuffer";
        case ContentsExtractStatus::NonZeroTrailingPadding: return "NonZeroTrailingPadding";
    }
    return "Unknown";
}

const char* errorCodeName(VerifierErrorCode c) {
    switch (c) {
        case VerifierErrorCode::Ok: return "Ok";
        case VerifierErrorCode::MalformedFrame: return "MalformedFrame";
        case VerifierErrorCode::WrongMagic: return "WrongMagic";
        case VerifierErrorCode::UnsupportedVersion: return "UnsupportedVersion";
        case VerifierErrorCode::FrameTooLarge: return "FrameTooLarge";
        case VerifierErrorCode::InvalidDigestLength: return "InvalidDigestLength";
        case VerifierErrorCode::CmsSizeOutOfRange: return "CmsSizeOutOfRange";
        case VerifierErrorCode::MissingCaDescriptor: return "MissingCaDescriptor";
        case VerifierErrorCode::UnexpectedDescriptor: return "UnexpectedDescriptor";
        case VerifierErrorCode::InvalidCaDescriptor: return "InvalidCaDescriptor";
        case VerifierErrorCode::DerBoundsRejected: return "DerBoundsRejected";
        case VerifierErrorCode::UnsupportedLegacyCms: return "UnsupportedLegacyCms";
        case VerifierErrorCode::InternalError: return "InternalError";
        case VerifierErrorCode::InvalidSignerInfoCount: return "InvalidSignerInfoCount";
        case VerifierErrorCode::UnsupportedEncoding: return "UnsupportedEncoding";
    }
    return "Unknown";
}

const char* derBoundsName(DerBoundsStatus s) {
    switch (s) {
        case DerBoundsStatus::Valid: return "Valid";
        case DerBoundsStatus::EmptyInput: return "EmptyInput";
        case DerBoundsStatus::ExceedsMaxBytes: return "ExceedsMaxBytes";
        case DerBoundsStatus::IndefiniteLengthUnsupported: return "IndefiniteLengthUnsupported";
        case DerBoundsStatus::MaxDepthExceeded: return "MaxDepthExceeded";
        case DerBoundsStatus::TruncatedTagOrLength: return "TruncatedTagOrLength";
        case DerBoundsStatus::LengthBytesOverflow: return "LengthBytesOverflow";
        case DerBoundsStatus::DeclaredLengthExceedsParent: return "DeclaredLengthExceedsParent";
        case DerBoundsStatus::TrailingBytesAfterRoot: return "TrailingBytesAfterRoot";
        case DerBoundsStatus::InvalidZeroTag: return "InvalidZeroTag";
        case DerBoundsStatus::NonMinimalLength: return "NonMinimalLength";
        case DerBoundsStatus::NonMinimalTagEncoding: return "NonMinimalTagEncoding";
    }
    return "Unknown";
}

const char* integrityName(IntegrityStatus s) {
    switch (s) {
        case IntegrityStatus::Intact: return "Intact";
        case IntegrityStatus::InvalidDigest: return "InvalidDigest";
        case IntegrityStatus::WrappingMismatch: return "WrappingMismatch";
        case IntegrityStatus::MalformedCms: return "MalformedCms";
        case IntegrityStatus::UnsupportedAlgorithm: return "UnsupportedAlgorithm";
        case IntegrityStatus::WeakSha1: return "WeakSha1";
        case IntegrityStatus::DocumentChangedOnDisk: return "DocumentChangedOnDisk";
        case IntegrityStatus::InvalidContentType: return "InvalidContentType";
        case IntegrityStatus::UnsupportedEncoding: return "UnsupportedEncoding";
        case IntegrityStatus::UnsupportedLegacyCms: return "UnsupportedLegacyCms";
        case IntegrityStatus::UnsupportedSubFilter: return "UnsupportedSubFilter";
        case IntegrityStatus::WeakAlgorithm: return "WeakAlgorithm";
        case IntegrityStatus::WeakKey: return "WeakKey";
    }
    return "Unknown";
}

const char* trustName(SignerTrustStatus s) {
    switch (s) {
        case SignerTrustStatus::TrustedSystemRoot: return "TrustedSystemRoot";
        case SignerTrustStatus::UnknownIssuer: return "UnknownIssuer";
        case SignerTrustStatus::SelfSigned: return "SelfSigned";
        case SignerTrustStatus::ExpiredAtEvalTime: return "ExpiredAtEvalTime";
        case SignerTrustStatus::NotYetValidAtEvalTime: return "NotYetValidAtEvalTime";
        case SignerTrustStatus::InvalidKeyUsage: return "InvalidKeyUsage";
        case SignerTrustStatus::ChainError: return "ChainError";
        case SignerTrustStatus::WeakChain: return "WeakChain";
        case SignerTrustStatus::NotEvaluated: return "NotEvaluated";
        case SignerTrustStatus::CertSignatureInvalid: return "CertSignatureInvalid";
    }
    return "Unknown";
}

const char* trustReasonName(TrustFailureReason r) {
    switch (r) {
        case TrustFailureReason::None: return "None";
        case TrustFailureReason::Trusted: return "Trusted";
        case TrustFailureReason::SelfSigned: return "SelfSigned";
        case TrustFailureReason::UnknownIssuer: return "UnknownIssuer";
        case TrustFailureReason::Expired: return "Expired";
        case TrustFailureReason::NotYetValid: return "NotYetValid";
        case TrustFailureReason::WrongKeyUsage: return "WrongKeyUsage";
        case TrustFailureReason::ChainTooDeep: return "ChainTooDeep";
        case TrustFailureReason::CertSignatureInvalid: return "CertSignatureInvalid";
        case TrustFailureReason::ChainError: return "ChainError";
        case TrustFailureReason::NoCaStore: return "NoCaStore";
        case TrustFailureReason::NotEvaluated: return "NotEvaluated";
        case TrustFailureReason::WeakChain: return "WeakChain";
    }
    return "Unknown";
}

const char* coverageName(CoverageStatus s) {
    switch (s) {
        case CoverageStatus::WholeDocument: return "WholeDocument";
        case CoverageStatus::ExtendedByLaterTrustedSignature: return "ExtendedByLaterTrustedSignature";
        case CoverageStatus::ExtendedByLaterUntrustedSignature: return "ExtendedByLaterUntrustedSignature";
        case CoverageStatus::ModifiedAfterSigning: return "ModifiedAfterSigning";
        case CoverageStatus::UnverifiedByteRange: return "UnverifiedByteRange";
    }
    return "Unknown";
}

const char* badgeName(TopLevelBadge b) {
    switch (b) {
        case TopLevelBadge::VerifiedOffline: return "VerifiedOffline";
        case TopLevelBadge::ValidWithWarnings: return "ValidWithWarnings";
        case TopLevelBadge::CannotVerify: return "CannotVerify";
        case TopLevelBadge::Invalid: return "Invalid";
    }
    return "Unknown";
}

const char* tsStatusName(TimestampStatus s) {
    switch (s) {
        case TimestampStatus::None: return "None";
        case TimestampStatus::VerifiedTrusted: return "VerifiedTrusted";
        case TimestampStatus::VerifiedUntrusted: return "VerifiedUntrusted";
        case TimestampStatus::ImprintMismatch: return "ImprintMismatch";
        case TimestampStatus::InvalidSignature: return "InvalidSignature";
        case TimestampStatus::Malformed: return "Malformed";
        case TimestampStatus::UnsupportedAlgorithm: return "UnsupportedAlgorithm";
    }
    return "Unknown";
}

struct ParsedSigRef {
    ByteRange br;
    std::string subFilter;
};

std::vector<ParsedSigRef> parseSignaturesFromPdfBytes(const std::vector<uint8_t>& pdf) {
    std::vector<ParsedSigRef> out;
    const std::string text(reinterpret_cast<const char*>(pdf.data()), pdf.size());
    size_t pos = 0;
    const std::string needle = "/ByteRange";
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        const size_t dictStart = text.rfind("<<", pos);
        pos += needle.size();
        const size_t open = text.find('[', pos);
        if (open == std::string::npos) break;
        const size_t close = text.find(']', open);
        if (close == std::string::npos) break;
        std::istringstream iss(text.substr(open + 1, close - open - 1));
        std::vector<int64_t> nums;
        int64_t v = 0;
        while (iss >> v) nums.push_back(v);
        if (nums.size() == 4) {
            ParsedSigRef ref{};
            ref.br = ByteRange{nums[0], nums[1], nums[2], nums[3]};
            // Best-effort /SubFilter lookup within the enclosing signature dictionary (`<< ... >>`),
            // handling producers like Apache PDFBox that place /Contents before /SubFilter.
            const size_t winStart = (dictStart != std::string::npos) ? dictStart : (pos > 512 ? pos - 512 : 0);
            const size_t dictEnd = text.find(">>", close);
            const size_t winEnd = (dictEnd != std::string::npos && dictEnd - winStart < 65536)
                                      ? dictEnd
                                      : std::min(text.size(), close + 2048);
            const std::string win = text.substr(winStart, winEnd - winStart);
            const size_t sfPos = win.find("/SubFilter");
            if (sfPos != std::string::npos) {
                const size_t slash = win.find('/', sfPos + 10);
                if (slash != std::string::npos) {
                    size_t end = slash + 1;
                    while (end < win.size()) {
                        const char c = win[end];
                        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
                            c == '/' || c == '<' || c == '>' || c == '[' || c == ']') {
                            break;
                        }
                        ++end;
                    }
                    ref.subFilter = win.substr(slash + 1, end - (slash + 1));
                }
            }
            out.push_back(std::move(ref));
        }
        pos = close + 1;
    }
    return out;
}

}  // namespace

int main(int argc, char* argv[]) {
    std::string helperPath;
    std::string pdfPath;
    std::string caPath;
    bool hasEvalTime = false;
    int64_t evalTimeUnix = 0;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--helper") == 0 && i + 1 < argc) {
            helperPath = argv[++i];
        } else if (std::strcmp(argv[i], "--pdf") == 0 && i + 1 < argc) {
            pdfPath = argv[++i];
        } else if (std::strcmp(argv[i], "--ca") == 0 && i + 1 < argc) {
            caPath = argv[++i];
        } else if (std::strcmp(argv[i], "--eval-time") == 0 && i + 1 < argc) {
            hasEvalTime = true;
            evalTimeUnix = std::strtoll(argv[++i], nullptr, 10);
        }
    }

    if (helperPath.empty() || pdfPath.empty()) {
        std::cerr << "Usage: sig_verify_tool --helper <pdf_sig_verifier> --pdf <file.pdf> [--ca <ca.pem>] [--eval-time <unix>]\n";
        return 2;
    }

    const int pdfFd = open(pdfPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (pdfFd < 0) {
        std::cerr << "Failed to open PDF: " << pdfPath << "\n";
        return 1;
    }

    int caFd = -1;
    if (!caPath.empty()) {
        caFd = open(caPath.c_str(), O_RDONLY | O_CLOEXEC);
        if (caFd < 0) {
            close(pdfFd);
            std::cerr << "Failed to open CA bundle: " << caPath << "\n";
            return 1;
        }
    }

    FdStatProvider statProv(pdfFd);
    FileIdentity openId{};
    if (!statProv.statCurrent(openId)) {
        if (caFd >= 0) close(caFd);
        close(pdfFd);
        std::cerr << "fstat failed on PDF\n";
        return 1;
    }

    FdPositionalReader reader(pdfFd);
    std::vector<uint8_t> pdfBytes(static_cast<size_t>(openId.size));
    if (!pdfBytes.empty() && reader.readAt(0, pdfBytes.data(), pdfBytes.size()) != pdfBytes.size()) {
        if (caFd >= 0) close(caFd);
        close(pdfFd);
        std::cerr << "Failed reading PDF bytes\n";
        return 1;
    }

    const auto sigRefs = parseSignaturesFromPdfBytes(pdfBytes);

    struct SigRecord {
        ParsedSigRef ref;
        ContentsExtractResult ext;
        bool ranHelper = false;
        VerifierRunResult run;
        uint64_t signedEnd = 0;
        bool byteRangeValid = false;
    };

    std::vector<SigRecord> records;
    records.reserve(sigRefs.size());
    std::vector<SignatureCoverageInput> covInputs;
    covInputs.reserve(sigRefs.size());
    uint64_t maxSignedEnd = 0;

    VerifierRunOptions opts{};
    opts.helperPath = helperPath;
    opts.timeoutMs = kDefaultVerifierTimeoutMs;

    for (const auto& ref : sigRefs) {
        SigRecord rec{};
        rec.ref = ref;
        const auto vr = validateByteRange(ref.br, openId.size);
        rec.byteRangeValid = vr.ok();
        rec.signedEnd = vr.signedEnd;
        if (vr.ok() && vr.signedEnd <= openId.size) {
            maxSignedEnd = std::max(maxSignedEnd, vr.signedEnd);
        }

        rec.ext = extractContentsFromGap(reader, ref.br, openId.size);
        SignatureCoverageInput ci{};
        const bool isUnsupportedBerExtract =
            (rec.ext.status == ContentsExtractStatus::IndefiniteLengthUnsupported);
        ci.byteRangeValid = vr.ok() && (rec.ext.ok() || isUnsupportedBerExtract);
        ci.signedEnd = vr.signedEnd;

        if (rec.ext.ok()) {
            DigestSession sess(openId);
            OpenSslMultiHashProvider hasher;
            std::atomic<bool> cancel{false};
            const auto dig = sess.computeSignedRangeDigests(reader, statProv, hasher, ref.br, cancel);
            if (dig.ok()) {
                VerifierRequest req{};
                req.hasEvalTime = hasEvalTime;
                req.evalTimeUnix = evalTimeUnix;
                req.expectCaFd = (caFd >= 0);
                req.sha1 = dig.sha1;
                req.sha256 = dig.sha256;
                req.sha384 = dig.sha384;
                req.sha512 = dig.sha512;
                req.cmsBytes = rec.ext.derBytes;

                rec.run = runSigVerifierOnce(opts, req, caFd);
                rec.ranHelper = true;
                if (rec.run.status == RunnerStatus::Ok) {
                    ci.integrity = rec.run.response.integrity;
                    ci.trust = rec.run.response.trust;
                    ci.signerDisplayName = rec.run.response.signerSubject;
                } else {
                    ci.integrity = IntegrityStatus::MalformedCms;
                    ci.trust = SignerTrustStatus::NotEvaluated;
                }
            } else {
                ci.integrity = IntegrityStatus::DocumentChangedOnDisk;
                ci.trust = SignerTrustStatus::NotEvaluated;
            }
        } else {
            ci.integrity = mapExtractFailureToIntegrity(rec.ext.status);
            ci.trust = SignerTrustStatus::NotEvaluated;
        }

        covInputs.push_back(ci);
        records.push_back(std::move(rec));
    }

    TrailingTailInfo tail{};
    if (maxSignedEnd > 0 && maxSignedEnd < openId.size) {
        tail.length = openId.size - maxSignedEnd;
        const size_t inspectLen = static_cast<size_t>(std::min<uint64_t>(tail.length, 64));
        tail.whitespaceOnly = (tail.length <= 64) &&
                              isPdfWhitespaceTail(pdfBytes.data() + maxSignedEnd, inspectLen);
    }

    const auto covSummary = analyzeDocumentCoverage(covInputs, openId.size, covInputs.size(), tail);

    std::cout << "{\n"
              << "  \"pdf\": \"" << jsonEscape(std::filesystem::path(pdfPath).filename().string()) << "\",\n"
              << "  \"file_size\": " << openId.size << ",\n"
              << "  \"openssl_version\": \"" << jsonEscape(OpenSSL_version(OPENSSL_VERSION)) << "\",\n"
              << "  \"tail_length\": " << tail.length << ",\n"
              << "  \"tail_whitespace_only\": " << (tail.whitespaceOnly ? "true" : "false") << ",\n"
              << "  \"signatures\": [\n";

    for (size_t i = 0; i < records.size(); ++i) {
        const auto& rec = records[i];
        const auto& cov = covSummary.perSignature[i];

        BadgeInput bi{};
        bi.coverage = cov.status;
        bi.uncoveredTrailingBytes = cov.uncoveredTrailingBytes;
        bi.laterSignerName = cov.laterSignerName;
        bi.totalSignatureCount = records.size();

        if (rec.ranHelper && rec.run.status == RunnerStatus::Ok) {
            const auto& r = rec.run.response;
            bi.integrity = r.integrity;
            bi.trust = r.trust;
            bi.revocation = r.revocation;
            bi.signingTimeKind = r.signingTimeKind;
            bi.evalTimeBasis = r.evalTimeBasis;
            bi.signingTimeText = !r.timestampTimeIso.empty() ? r.timestampTimeIso : r.claimedSigningTimeIso;
        } else {
            bi.integrity = rec.ext.ok() ? IntegrityStatus::MalformedCms
                                        : mapExtractFailureToIntegrity(rec.ext.status);
            bi.trust = SignerTrustStatus::NotEvaluated;
        }
        const auto badge = deriveSignatureBadge(bi);

        const auto& r = rec.run.response;
        std::cout << "    {\n"
                  << "      \"index\": " << i << ",\n"
                  << "      \"byte_range\": [" << rec.ref.br.off0 << ", " << rec.ref.br.len0 << ", "
                  << rec.ref.br.off1 << ", " << rec.ref.br.len1 << "],\n"
                  << "      \"sub_filter\": \"" << jsonEscape(rec.ref.subFilter) << "\",\n"
                  << "      \"extract_status\": \"" << extractStatusName(rec.ext.status) << "\",\n"
                  << "      \"runner_ok\": " << ((rec.ranHelper && rec.run.status == RunnerStatus::Ok) ? "true" : "false") << ",\n"
                  << "      \"error_code\": \"" << (rec.ranHelper ? errorCodeName(r.errorCode) : "NotInvoked") << "\",\n"
                  << "      \"der_bounds_status\": \"" << (rec.ranHelper ? derBoundsName(r.derBoundsStatus) : "NotInvoked") << "\",\n"
                  << "      \"integrity\": \"" << integrityName(bi.integrity) << "\",\n"
                  << "      \"trust\": \"" << trustName(bi.trust) << "\",\n"
                  << "      \"trust_reason\": \"" << (rec.ranHelper ? trustReasonName(r.trustReason) : "NotEvaluated") << "\",\n"
                  << "      \"coverage\": \"" << coverageName(cov.status) << "\",\n"
                  << "      \"uncovered_trailing_bytes\": " << cov.uncoveredTrailingBytes << ",\n"
                  << "      \"badge\": \"" << badgeName(badge.badge) << "\",\n"
                  << "      \"time_basis\": \"" << (bi.evalTimeBasis == EvalTimeBasis::VerifiedTimestamp ? "VerifiedTimestamp" : "CurrentSystemTime") << "\",\n"
                  << "      \"timestamp_status\": \"" << (rec.ranHelper ? tsStatusName(r.timestampStatus) : "None") << "\",\n"
                  << "      \"signer_key_algorithm\": \"" << jsonEscape(r.signerKeyAlgorithm) << "\",\n"
                  << "      \"digest_algorithm\": \"" << jsonEscape(r.digestAlgorithm) << "\",\n"
                  << "      \"signature_algorithm\": \"" << jsonEscape(r.signatureAlgorithm) << "\",\n"
                  << "      \"signer_subject\": \"" << jsonEscape(r.signerSubject) << "\",\n"
                  << "      \"warning_flags\": " << r.warningFlags << ",\n"
                  << "      \"diagnostic_detail\": \"" << jsonEscape(r.diagnosticDetail) << "\"\n"
                  << "    }" << (i + 1 < records.size() ? "," : "") << "\n";
    }

    std::cout << "  ]\n}\n";

    if (caFd >= 0) close(caFd);
    close(pdfFd);
    return 0;
}

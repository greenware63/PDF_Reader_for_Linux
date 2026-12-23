#include "sig/BadgeDerivation.h"
#include "sig/ByteRangeValidator.h"
#include "sig/CaBundleDiscovery.h"
#include "sig/ContentsExtractor.h"
#include "sig/DerBoundsScanner.h"
#include "sig/SignatureTypes.h"
#include "sig/VerifierProtocol.h"
#include "sig/VerifierRunner.h"

#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/cms.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <signal.h>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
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

#define REQUIRE_FX(cond, fxLabel)                                                                  \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::cerr << "ASSERTION FAILED [" << (fxLabel) << "] at " << __FILE__ << ":" << __LINE__ \
                      << " (" << __func__ << "): " #cond << "\n";                                  \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)

#define REQUIRE_EQ_FX(actual, expected, fxLabel)                                                   \
    do {                                                                                           \
        const auto _a = (actual);                                                                  \
        const auto _e = (expected);                                                                \
        if (!(_a == _e)) {                                                                         \
            std::cerr << "ASSERTION FAILED [" << (fxLabel) << "] at " << __FILE__ << ":" << __LINE__ \
                      << " (" << __func__ << "): " #actual " != " #expected "\n";                  \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)

// Fixed evaluation timestamp: 2027-01-15T00:00:00Z (within 2026-12-13..2056-12-05 valid cert window,
// after expired cert 2020..2021, before future cert 2090..2091).
constexpr int64_t kFixedEvalTimeUnix = 1800057600LL;
// Post-expiry timestamp: 2058-01-01T00:00:00Z (after valid 30-year leaf expires in Dec 2056).
constexpr int64_t kPostExpiryEvalTimeUnix = 2777068800LL;

class MemoryReader final : public IPositionalReader {
public:
    explicit MemoryReader(const std::vector<uint8_t>& data) : m_data(data) {}

    size_t readAt(uint64_t offset, uint8_t* dst, size_t length) override {
        if (offset >= m_data.size()) return 0;
        const size_t avail = static_cast<size_t>(std::min<uint64_t>(length, m_data.size() - offset));
        std::memcpy(dst, m_data.data() + offset, avail);
        return avail;
    }

private:
    const std::vector<uint8_t>& m_data;
};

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
        while (iss >> v) nums.push_back(v);
        if (nums.size() == 4) {
            out.push_back(ByteRange{nums[0], nums[1], nums[2], nums[3]});
        }
        pos = close + 1;
    }
    return out;
}

std::vector<uint8_t> computeDigestOpenSsl(const EVP_MD* md,
                                          const uint8_t* p0, size_t l0,
                                          const uint8_t* p1, size_t l1) {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    REQUIRE(ctx != nullptr);
    REQUIRE(EVP_DigestInit_ex(ctx, md, nullptr) == 1);
    if (l0 > 0) REQUIRE(EVP_DigestUpdate(ctx, p0, l0) == 1);
    if (l1 > 0) REQUIRE(EVP_DigestUpdate(ctx, p1, l1) == 1);
    std::vector<uint8_t> out(EVP_MAX_MD_SIZE);
    unsigned int outLen = 0;
    REQUIRE(EVP_DigestFinal_ex(ctx, out.data(), &outLen) == 1);
    EVP_MD_CTX_free(ctx);
    out.resize(outLen);
    return out;
}

VerifierRequest buildRequestForSignedBytes(const std::vector<uint8_t>& cmsBytes,
                                           const uint8_t* p0, size_t l0,
                                           const uint8_t* p1, size_t l1,
                                           int64_t evalTimeUnix,
                                           bool expectCaFd) {
    VerifierRequest req{};
    req.hasEvalTime = true;
    req.evalTimeUnix = evalTimeUnix;
    req.expectCaFd = expectCaFd;
    req.sha1 = computeDigestOpenSsl(EVP_sha1(), p0, l0, p1, l1);
    req.sha256 = computeDigestOpenSsl(EVP_sha256(), p0, l0, p1, l1);
    req.sha384 = computeDigestOpenSsl(EVP_sha384(), p0, l0, p1, l1);
    req.sha512 = computeDigestOpenSsl(EVP_sha512(), p0, l0, p1, l1);
    req.cmsBytes = cmsBytes;
    return req;
}

size_t countOpenFds() {
    size_t count = 0;
    DIR* dir = opendir("/proc/self/fd");
    REQUIRE(dir != nullptr);
    while (struct dirent* ent = readdir(dir)) {
        if (ent->d_name[0] != '.') ++count;
    }
    closedir(dir);
    return count;
}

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

std::vector<uint8_t> makeNestedDer(size_t depth) {
    std::vector<uint8_t> cur = {0x05U, 0x00U};
    for (size_t i = 0; i < depth; ++i) {
        cur = makeDerTlv(0x30U, cur);
    }
    return cur;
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
    return "?";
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
    return "?";
}

// Helper to create synthetic X.509 cert chains and CMS signatures in memory (test-only OpenSSL).
struct CertKeyPair {
    EVP_PKEY* key = nullptr;
    X509* cert = nullptr;
    ~CertKeyPair() {
        if (cert) X509_free(cert);
        if (key) EVP_PKEY_free(key);
    }
    CertKeyPair() = default;
    CertKeyPair(const CertKeyPair&) = delete;
    CertKeyPair& operator=(const CertKeyPair&) = delete;
    CertKeyPair(CertKeyPair&& o) noexcept : key(o.key), cert(o.cert) { o.key = nullptr; o.cert = nullptr; }
};

EVP_PKEY* genRsa2048() {
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    REQUIRE(ctx != nullptr);
    REQUIRE(EVP_PKEY_keygen_init(ctx) == 1);
    REQUIRE(EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) == 1);
    EVP_PKEY* pkey = nullptr;
    REQUIRE(EVP_PKEY_keygen(ctx, &pkey) == 1);
    EVP_PKEY_CTX_free(ctx);
    return pkey;
}

EVP_PKEY* genEcKey(const char* curveName) {
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    REQUIRE(ctx != nullptr);
    REQUIRE(EVP_PKEY_keygen_init(ctx) == 1);
    REQUIRE(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, OBJ_txt2nid(curveName)) == 1);
    EVP_PKEY* pkey = nullptr;
    REQUIRE(EVP_PKEY_keygen(ctx, &pkey) == 1);
    EVP_PKEY_CTX_free(ctx);
    return pkey;
}

void addExt(X509* cert, X509* issuer, int nid, const char* val) {
    X509V3_CTX v3ctx{};
    X509V3_set_ctx_nodb(&v3ctx);
    X509V3_set_ctx(&v3ctx, issuer, cert, nullptr, nullptr, 0);
    X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &v3ctx, nid, val);
    REQUIRE(ext != nullptr);
    REQUIRE(X509_add_ext(cert, ext, -1) == 1);
    X509_EXTENSION_free(ext);
}

X509* makeCert(EVP_PKEY* subjectKey,
               const char* cn,
               X509* issuerCert,
               EVP_PKEY* issuerKey,
               long serial,
               bool isCa) {
    X509* cert = X509_new();
    REQUIRE(cert != nullptr);
    REQUIRE(X509_set_version(cert, 2) == 1);
    REQUIRE(ASN1_INTEGER_set(X509_get_serialNumber(cert), serial) == 1);
    // Valid 2025-01-01 .. 2050-01-01
    ASN1_TIME* nb = ASN1_TIME_new();
    ASN1_TIME* na = ASN1_TIME_new();
    REQUIRE(ASN1_TIME_set_string(nb, "20250101000000Z") == 1);
    REQUIRE(ASN1_TIME_set_string(na, "20500101000000Z") == 1);
    REQUIRE(X509_set1_notBefore(cert, nb) == 1);
    REQUIRE(X509_set1_notAfter(cert, na) == 1);
    ASN1_TIME_free(nb);
    ASN1_TIME_free(na);

    X509_NAME* name = X509_get_subject_name(cert);
    REQUIRE(X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                       reinterpret_cast<const unsigned char*>(cn), -1, -1, 0) == 1);
    REQUIRE(X509_set_issuer_name(cert, issuerCert ? X509_get_subject_name(issuerCert) : name) == 1);
    REQUIRE(X509_set_pubkey(cert, subjectKey) == 1);

    X509* effIssuer = issuerCert ? issuerCert : cert;
    if (isCa) {
        addExt(cert, effIssuer, NID_basic_constraints, "critical,CA:TRUE");
        addExt(cert, effIssuer, NID_key_usage, "critical,keyCertSign,cRLSign");
    } else {
        addExt(cert, effIssuer, NID_basic_constraints, "CA:FALSE");
        addExt(cert, effIssuer, NID_key_usage, "critical,digitalSignature");
    }
    REQUIRE(X509_sign(cert, issuerKey, EVP_sha256()) > 0);
    return cert;
}

std::vector<uint8_t> signDetachedCms(X509* signerCert,
                                     EVP_PKEY* signerKey,
                                     STACK_OF(X509)* extraCerts,
                                     const std::vector<uint8_t>& docBytes,
                                     unsigned int cmsFlags) {
    BIO* inBio = BIO_new_mem_buf(docBytes.data(), static_cast<int>(docBytes.size()));
    REQUIRE(inBio != nullptr);
    CMS_ContentInfo* cms = CMS_sign(signerCert, signerKey, extraCerts, inBio,
                                    CMS_DETACHED | CMS_BINARY | cmsFlags);
    BIO_free(inBio);
    REQUIRE(cms != nullptr);
    unsigned char* der = nullptr;
    const int derLen = i2d_CMS_ContentInfo(cms, &der);
    CMS_ContentInfo_free(cms);
    REQUIRE(derLen > 0 && der != nullptr);
    std::vector<uint8_t> out(der, der + derLen);
    OPENSSL_free(der);
    return out;
}

std::string certToPem(X509* cert) {
    BIO* bio = BIO_new(BIO_s_mem());
    REQUIRE(bio != nullptr);
    REQUIRE(PEM_write_bio_X509(bio, cert) == 1);
    char* ptr = nullptr;
    const long len = BIO_get_mem_data(bio, &ptr);
    std::string out(ptr, static_cast<size_t>(len));
    BIO_free(bio);
    return out;
}

int makeTempRegularFileFd(const uint8_t* data, size_t len) {
    char tmpl[] = "/tmp/test_sig_verifier_XXXXXX";
    int fd = mkstemp(tmpl);
    REQUIRE(fd >= 0);
    unlink(tmpl);
    size_t written = 0;
    while (written < len) {
        const ssize_t n = write(fd, data + written, len - written);
        REQUIRE(n > 0);
        written += static_cast<size_t>(n);
    }
    REQUIRE(lseek(fd, 0, SEEK_SET) == 0);
    return fd;
}

// ============================================================================
// [1] All 25 Promoted Fixtures + 8 Real-World Corpus PDFs through sandboxed helper
// ============================================================================
int makeCombinedCaBundleFd(const std::filesystem::path& fixtureDir) {
    std::string combined;
    for (const char* name : {"root.crt", "root_t59.crt"}) {
        std::ifstream f(fixtureDir / name, std::ios::binary);
        REQUIRE(f.is_open());
        combined.append((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        combined.push_back('\n');
    }
    return makeTempRegularFileFd(reinterpret_cast<const uint8_t*>(combined.data()), combined.size());
}

void printHelperOpenSslVersion(const std::string& helperPath) {
    int pfd[2] = {-1, -1};
    REQUIRE(pipe(pfd) == 0);
    const pid_t child = fork();
    REQUIRE(child >= 0);
    if (child == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        char* const args[] = {const_cast<char*>(helperPath.c_str()), const_cast<char*>("--version"), nullptr};
        execv(helperPath.c_str(), args);
        _exit(127);
    }
    close(pfd[1]);
    std::string ver;
    char buf[256]{};
    ssize_t n = 0;
    while ((n = read(pfd[0], buf, sizeof(buf))) > 0) ver.append(buf, static_cast<size_t>(n));
    close(pfd[0]);
    int st = 0;
    REQUIRE(waitpid(child, &st, 0) == child && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    std::cout << "Helper version: " << ver;
}

void testPromotedFixtureTable(const std::string& helperPath,
                              const std::filesystem::path& fixtureDir,
                              double& outMaxElapsedMs,
                              long& outMaxPeakRssKb,
                              std::vector<uint8_t>& outValidCms) {
    std::cout << "[1] Testing all 25 promoted fixtures through sandboxed pdf_sig_verifier...\n";

    const int caFd = makeCombinedCaBundleFd(fixtureDir);

    VerifierRunOptions opts{};
    opts.helperPath = helperPath;
    opts.timeoutMs = kDefaultVerifierTimeoutMs;

    struct FixtureExpectation {
        const char* name;
        size_t sigCount;
        bool expectExtractFail;
        VerifierErrorCode errorCode;
        DerBoundsStatus derStatus;
        IntegrityStatus integrity;
        SignerTrustStatus trust;
        TrustFailureReason trustReason;
        EvalTimeBasis timeBasis;
        TimestampStatus tsStatus;
        uint32_t requiredWarnings;
        const char* expectedKeyAlgoPrefix;
        TopLevelBadge expectedBadge;
    };

    const std::array<FixtureExpectation, 25> table = {{
        {"01_valid.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, TrustFailureReason::Trusted,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation | kVerifierWarnClaimedTimeIgnored, "RSA-2048",
         TopLevelBadge::VerifiedOffline},
        {"02_tampered_content.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::InvalidDigest, SignerTrustStatus::TrustedSystemRoot, TrustFailureReason::Trusted,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::Invalid},
        {"03_appended_incremental.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, TrustFailureReason::Trusted,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::VerifiedOffline},
        {"04_wrapping_mismatch.pdf", 1, true, VerifierErrorCode::Ok, DerBoundsStatus::EmptyInput,
         IntegrityStatus::WrappingMismatch, SignerTrustStatus::NotEvaluated, TrustFailureReason::NotEvaluated,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None, 0, "",
         TopLevelBadge::Invalid},
        {"05_expired_cert.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::Intact, SignerTrustStatus::ExpiredAtEvalTime, TrustFailureReason::Expired,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation | kVerifierWarnClaimedTimeIgnored, "RSA-2048",
         TopLevelBadge::ValidWithWarnings},
        {"06_not_yet_valid_cert.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::Intact, SignerTrustStatus::NotYetValidAtEvalTime, TrustFailureReason::NotYetValid,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::ValidWithWarnings},
        {"07_self_signed.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::Intact, SignerTrustStatus::SelfSigned, TrustFailureReason::SelfSigned,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::ValidWithWarnings},
        {"08_wrong_key_usage.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::Intact, SignerTrustStatus::InvalidKeyUsage, TrustFailureReason::WrongKeyUsage,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::ValidWithWarnings},
        {"09_sha1_sig.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::WeakSha1, SignerTrustStatus::TrustedSystemRoot, TrustFailureReason::Trusted,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnWeakSha1 | kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::ValidWithWarnings},
        {"10_md5_sig.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::WeakAlgorithm, SignerTrustStatus::TrustedSystemRoot, TrustFailureReason::Trusted,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnWeakAlgorithm | kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::CannotVerify},
        {"11_unsupported_rsa1024.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::WeakKey, SignerTrustStatus::WeakChain, TrustFailureReason::WeakChain,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnWeakKey | kVerifierWarnOfflineNoRevocation, "RSA-1024",
         TopLevelBadge::ValidWithWarnings},
        {"12_rfc3161_timestamped.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, TrustFailureReason::Trusted,
         EvalTimeBasis::VerifiedTimestamp, TimestampStatus::VerifiedTrusted,
         kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::VerifiedOffline},
        {"13_two_sequential_sigs.pdf", 2, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, TrustFailureReason::Trusted,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::VerifiedOffline},
        {"14_docmdp_cert_p1.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::Intact, SignerTrustStatus::TrustedSystemRoot, TrustFailureReason::Trusted,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::VerifiedOffline},
        {"15_corrupted_cms.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::Intact, SignerTrustStatus::CertSignatureInvalid, TrustFailureReason::CertSignatureInvalid,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::Invalid},
        {"16_truncated_cms.pdf", 1, false, VerifierErrorCode::DerBoundsRejected, DerBoundsStatus::InvalidZeroTag,
         IntegrityStatus::MalformedCms, SignerTrustStatus::NotEvaluated, TrustFailureReason::NotEvaluated,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "",
         TopLevelBadge::Invalid},
        {"17_corrupted_signerinfo_sig.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::InvalidDigest, SignerTrustStatus::TrustedSystemRoot, TrustFailureReason::Trusted,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::Invalid},
        {"18_corrupted_signed_attrs.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::InvalidDigest, SignerTrustStatus::TrustedSystemRoot, TrustFailureReason::Trusted,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::Invalid},
        {"19_corrupted_msg_digest_attr.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::InvalidDigest, SignerTrustStatus::TrustedSystemRoot, TrustFailureReason::Trusted,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::Invalid},
        {"20_weak_chain_rsa1024_ca.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::Intact, SignerTrustStatus::WeakChain, TrustFailureReason::WeakChain,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::ValidWithWarnings},
        {"21_weak_chain_sha1_ca.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::Intact, SignerTrustStatus::WeakChain, TrustFailureReason::WeakChain,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::ValidWithWarnings},
        {"22_weak_chain_md5_ca.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::Intact, SignerTrustStatus::WeakChain, TrustFailureReason::WeakChain,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::ValidWithWarnings},
        {"23_two_signer_infos.pdf", 1, false, VerifierErrorCode::InvalidSignerInfoCount, DerBoundsStatus::Valid,
         IntegrityStatus::MalformedCms, SignerTrustStatus::NotEvaluated, TrustFailureReason::NotEvaluated,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "",
         TopLevelBadge::Invalid},
        {"24_missing_content_type.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::InvalidContentType, SignerTrustStatus::TrustedSystemRoot, TrustFailureReason::Trusted,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::Invalid},
        {"25_wrong_content_type.pdf", 1, false, VerifierErrorCode::Ok, DerBoundsStatus::Valid,
         IntegrityStatus::InvalidContentType, SignerTrustStatus::TrustedSystemRoot, TrustFailureReason::Trusted,
         EvalTimeBasis::CurrentSystemTime, TimestampStatus::None,
         kVerifierWarnOfflineNoRevocation, "RSA-2048",
         TopLevelBadge::Invalid},
    }};

    for (const auto& fx : table) {
        std::ifstream f(fixtureDir / fx.name, std::ios::binary);
        REQUIRE_FX(f.is_open(), fx.name);
        std::vector<uint8_t> pdf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        const auto brs = parseByteRangesFromPdfBytes(pdf);
        REQUIRE_EQ_FX(brs.size(), fx.sigCount, fx.name);

        for (size_t i = 0; i < brs.size(); ++i) {
            const std::string fxLabel = std::string(fx.name) + "#" + std::to_string(i);
            MemoryReader reader(pdf);
            const auto ext = extractContentsFromGap(reader, brs[i], pdf.size());
            if (fx.expectExtractFail) {
                REQUIRE_EQ_FX(ext.status, ContentsExtractStatus::MissingOpenDelimiter, fxLabel);
                std::cout << "  " << fx.name << "[" << i << "]: extract=MissingOpenDelimiter (caught pre-helper)\n";
                continue;
            }
            REQUIRE_EQ_FX(ext.status, ContentsExtractStatus::Ok, fxLabel);
            if (std::strcmp(fx.name, "01_valid.pdf") == 0) {
                outValidCms = ext.derBytes;
            }

            const auto req = buildRequestForSignedBytes(
                ext.derBytes,
                pdf.data() + brs[i].off0, static_cast<size_t>(brs[i].len0),
                pdf.data() + brs[i].off1, static_cast<size_t>(brs[i].len1),
                kFixedEvalTimeUnix, true);

            const auto run = runSigVerifierOnce(opts, req, caFd);
            REQUIRE_EQ_FX(run.status, RunnerStatus::Ok, fxLabel);
            outMaxElapsedMs = std::max(outMaxElapsedMs, run.elapsedMs);
            outMaxPeakRssKb = std::max(outMaxPeakRssKb, run.helperPeakRssKb);

            const auto& r = run.response;
            REQUIRE_EQ_FX(r.errorCode, fx.errorCode, fxLabel);
            REQUIRE_EQ_FX(r.derBoundsStatus, fx.derStatus, fxLabel);
            REQUIRE_EQ_FX(r.integrity, fx.integrity, fxLabel);
            REQUIRE_EQ_FX(r.trust, fx.trust, fxLabel);
            REQUIRE_EQ_FX(r.trustReason, fx.trustReason, fxLabel);
            REQUIRE_EQ_FX(r.revocation, RevocationStatus::NotCheckedOffline, fxLabel);
            REQUIRE_EQ_FX(r.evalTimeBasis, fx.timeBasis, fxLabel);
            REQUIRE_EQ_FX(r.timestampStatus, fx.tsStatus, fxLabel);
            REQUIRE_FX((r.warningFlags & fx.requiredWarnings) == fx.requiredWarnings, fxLabel);

            {
                BadgeInput bi{};
                bi.integrity = r.integrity;
                bi.trust = r.trust;
                bi.revocation = r.revocation;
                bi.signingTimeKind = r.signingTimeKind;
                bi.evalTimeBasis = r.evalTimeBasis;
                bi.coverage = CoverageStatus::WholeDocument;
                bi.totalSignatureCount = fx.sigCount;
                const auto derived = deriveSignatureBadge(bi);
                REQUIRE_EQ_FX(derived.badge, fx.expectedBadge, fxLabel);
            }

            // Negative control on 11_unsupported_rsa1024.pdf: if the digest is tampered, RSA-1024
            // MUST report InvalidDigest (red Invalid), NOT WeakKey (amber)!
            if (std::strcmp(fx.name, "11_unsupported_rsa1024.pdf") == 0) {
                auto tamperedReq = req;
                tamperedReq.sha256[0] ^= 0xFFU;
                const auto tamperedRun = runSigVerifierOnce(opts, tamperedReq, caFd);
                REQUIRE_EQ_FX(tamperedRun.status, RunnerStatus::Ok, fxLabel + "@tampered");
                REQUIRE_EQ_FX(tamperedRun.response.integrity, IntegrityStatus::InvalidDigest, fxLabel + "@tampered");
                BadgeInput tbi{};
                tbi.integrity = tamperedRun.response.integrity;
                tbi.trust = tamperedRun.response.trust;
                tbi.coverage = CoverageStatus::WholeDocument;
                REQUIRE_EQ_FX(deriveSignatureBadge(tbi).badge, TopLevelBadge::Invalid, fxLabel + "@tampered");
            }

            if (fx.errorCode == VerifierErrorCode::Ok) {
                REQUIRE_FX(!r.signerSubject.empty(), fxLabel);
                REQUIRE_FX(!r.signerIssuer.empty(), fxLabel);
                REQUIRE_FX(!r.signerSerialHex.empty(), fxLabel);
                REQUIRE_FX(!r.signerNotBeforeIso.empty(), fxLabel);
                REQUIRE_FX(!r.signerNotAfterIso.empty(), fxLabel);
                REQUIRE_EQ_FX(r.signerFingerprintSha256Hex.size(), 64ULL, fxLabel);
                if (std::strcmp(fx.name, "13_two_sequential_sigs.pdf") == 0 && i == 1) {
                    REQUIRE_EQ_FX(r.signerKeyAlgorithm, std::string("ECDSA-P256"), fxLabel);
                    REQUIRE_EQ_FX(r.signerKeyBits, 256U, fxLabel);
                } else if (fx.expectedKeyAlgoPrefix[0] != '\0') {
                    REQUIRE_EQ_FX(r.signerKeyAlgorithm, std::string(fx.expectedKeyAlgoPrefix), fxLabel);
                }
            }

            // Extra checks for fixture 12 (RFC 3161 timestamp):
            // Evaluate at kPostExpiryEvalTimeUnix (2058, AFTER leaf expires in 2056!).
            // Verifier MUST evaluate signer cert at the trusted timestamp time (2026), NOT 2058!
            if (std::strcmp(fx.name, "12_rfc3161_timestamped.pdf") == 0) {
                REQUIRE_FX(r.timestampUnix > 0, fxLabel);
                REQUIRE_FX(!r.timestampTimeIso.empty(), fxLabel);
                REQUIRE_EQ_FX(r.evaluatedAtUnix, r.timestampUnix, fxLabel);
                REQUIRE_EQ_FX(r.signingTimeKind, SigningTimeKind::VerifiedTimestamp, fxLabel);

                auto postExpReq = req;
                postExpReq.evalTimeUnix = kPostExpiryEvalTimeUnix;
                const auto postExpRun = runSigVerifierOnce(opts, postExpReq, caFd);
                REQUIRE_EQ_FX(postExpRun.status, RunnerStatus::Ok, fxLabel + "@2058");
                REQUIRE_EQ_FX(postExpRun.response.timestampStatus, TimestampStatus::VerifiedTrusted, fxLabel + "@2058");
                REQUIRE_EQ_FX(postExpRun.response.evalTimeBasis, EvalTimeBasis::VerifiedTimestamp, fxLabel + "@2058");
                REQUIRE_EQ_FX(postExpRun.response.evaluatedAtUnix, r.timestampUnix, fxLabel + "@2058");
                REQUIRE_EQ_FX(postExpRun.response.trust, SignerTrustStatus::TrustedSystemRoot, fxLabel + "@2058");
                REQUIRE_EQ_FX(postExpRun.response.trustReason, TrustFailureReason::Trusted, fxLabel + "@2058");

                // Without CA store, TSA is untrusted -> falls back to supplied eval time (2058 -> Expired!).
                auto noCaReq = postExpReq;
                noCaReq.expectCaFd = false;
                const auto noCaRun = runSigVerifierOnce(opts, noCaReq, -1);
                REQUIRE_EQ_FX(noCaRun.status, RunnerStatus::Ok, fxLabel + "@noCA");
                REQUIRE_EQ_FX(noCaRun.response.timestampStatus, TimestampStatus::VerifiedUntrusted, fxLabel + "@noCA");
                REQUIRE_EQ_FX(noCaRun.response.evalTimeBasis, EvalTimeBasis::CurrentSystemTime, fxLabel + "@noCA");
                REQUIRE_EQ_FX(noCaRun.response.evaluatedAtUnix, kPostExpiryEvalTimeUnix, fxLabel + "@noCA");
                REQUIRE_FX((noCaRun.response.warningFlags & kVerifierWarnTimestampUntrusted) != 0U, fxLabel + "@noCA");
            }

            std::cout << "  " << fx.name << "[" << i << "]:"
                      << " err=" << static_cast<int>(r.errorCode)
                      << " integrity=" << integrityName(r.integrity)
                      << " trust=" << trustReasonName(r.trustReason)
                      << " basis=" << (r.evalTimeBasis == EvalTimeBasis::VerifiedTimestamp ? "TSA" : "SysTime")
                      << " algo=" << r.signerKeyAlgorithm << "/" << r.digestAlgorithm
                      << " warn=0x" << std::hex << r.warningFlags << std::dec
                      << " time=" << std::fixed << std::setprecision(1) << run.elapsedMs << "ms"
                      << " rss=" << run.helperPeakRssKb << "KiB\n";
        }
    }

    // 1b. Also run the 8 real-world producer corpus PDFs through the sandboxed helper so both
    //     Ubuntu OpenSSL 3.0 and Flatpak OpenSSL 3.5 verify identical results on real producers.
    const auto rwDir = fixtureDir / "real_world";
    if (std::filesystem::exists(rwDir)) {
        std::cout << "[1b] Testing 8 real-world producer corpus PDFs through sandboxed pdf_sig_verifier...\n";
        struct RealWorldExpectation {
            const char* name;
            ContentsExtractStatus expectedExtract;
            IntegrityStatus expectedIntegrity;
            TrustFailureReason expectedTrust;
            const char* expectedKeyAlgo;
        };
        const std::array<RealWorldExpectation, 8> rwTable = {{
            {"rw_01_pyhanko_pkcs7_rsa2048.pdf", ContentsExtractStatus::Ok, IntegrityStatus::Intact, TrustFailureReason::Trusted, "RSA-2048"},
            {"rw_02_pyhanko_cades_ecdsa_p256.pdf", ContentsExtractStatus::Ok, IntegrityStatus::Intact, TrustFailureReason::Trusted, "ECDSA-P256"},
            {"rw_03_pyhanko_sha384_lf_tail.pdf", ContentsExtractStatus::Ok, IntegrityStatus::Intact, TrustFailureReason::Trusted, "RSA-2048"},
            {"rw_04_endesive_pkcs7_rsa2048.pdf", ContentsExtractStatus::Ok, IntegrityStatus::Intact, TrustFailureReason::Trusted, "RSA-2048"},
            {"rw_05_endesive_pkcs7_sha512.pdf", ContentsExtractStatus::Ok, IntegrityStatus::Intact, TrustFailureReason::Trusted, "RSA-2048"},
            {"rw_06_pdfbox_bc_der_rsa2048.pdf", ContentsExtractStatus::Ok, IntegrityStatus::Intact, TrustFailureReason::Trusted, "RSA-2048"},
            {"rw_07_pdfbox_bc_der_ecdsa_p256.pdf", ContentsExtractStatus::Ok, IntegrityStatus::Intact, TrustFailureReason::Trusted, "ECDSA-P256"},
            {"rw_08_pdfbox_bc_default_ber.pdf", ContentsExtractStatus::IndefiniteLengthUnsupported, IntegrityStatus::UnsupportedEncoding, TrustFailureReason::NotEvaluated, ""},
        }};
        for (const auto& rw : rwTable) {
            std::ifstream f(rwDir / rw.name, std::ios::binary);
            REQUIRE_FX(f.is_open(), rw.name);
            std::vector<uint8_t> pdf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            const auto brs = parseByteRangesFromPdfBytes(pdf);
            REQUIRE_EQ_FX(brs.size(), 1ULL, rw.name);
            MemoryReader reader(pdf);
            const auto ext = extractContentsFromGap(reader, brs[0], pdf.size());
            REQUIRE_EQ_FX(ext.status, rw.expectedExtract, rw.name);
            if (!ext.ok()) {
                const IntegrityStatus mapped = mapExtractFailureToIntegrity(ext.status);
                REQUIRE_EQ_FX(mapped, rw.expectedIntegrity, rw.name);
                BadgeInput rwBi{};
                rwBi.integrity = mapped;
                rwBi.trust = SignerTrustStatus::NotEvaluated;
                rwBi.coverage = CoverageStatus::WholeDocument;
                REQUIRE_EQ_FX(deriveSignatureBadge(rwBi).badge, TopLevelBadge::CannotVerify, rw.name);
                std::cout << "  " << rw.name << ": extract=IndefiniteLengthUnsupported -> UnsupportedEncoding/CannotVerify\n";
                continue;
            }
            const auto req = buildRequestForSignedBytes(
                ext.derBytes,
                pdf.data() + brs[0].off0, static_cast<size_t>(brs[0].len0),
                pdf.data() + brs[0].off1, static_cast<size_t>(brs[0].len1),
                kFixedEvalTimeUnix, true);
            const auto run = runSigVerifierOnce(opts, req, caFd);
            REQUIRE_EQ_FX(run.status, RunnerStatus::Ok, rw.name);
            REQUIRE_EQ_FX(run.response.errorCode, VerifierErrorCode::Ok, rw.name);
            REQUIRE_EQ_FX(run.response.integrity, rw.expectedIntegrity, rw.name);
            REQUIRE_EQ_FX(run.response.trustReason, rw.expectedTrust, rw.name);
            REQUIRE_EQ_FX(run.response.signerKeyAlgorithm, std::string(rw.expectedKeyAlgo), rw.name);
            std::cout << "  " << rw.name << ": integrity=" << integrityName(run.response.integrity)
                      << " trust=" << trustReasonName(run.response.trustReason)
                      << " algo=" << run.response.signerKeyAlgorithm << "/" << run.response.digestAlgorithm << " OK\n";
        }
    }

    close(caFd);
}

// ============================================================================
// [2] Synthetic policy & chain-depth tests (chain > 10, legacy no-signedAttrs,
//     unknown issuer, ECDSA P-384 allowed vs P-521 rejected)
// ============================================================================
void testSyntheticPolicyAndChainDepth(const std::string& helperPath) {
    std::cout << "[2] Testing synthetic policy (chain depth > 10, no signedAttrs, unknown issuer, EC curves)...\n";

    VerifierRunOptions opts{};
    opts.helperPath = helperPath;
    opts.timeoutMs = kDefaultVerifierTimeoutMs;

    const std::vector<uint8_t> doc = {'T', '5', '8', '-', 'P', 'O', 'L', 'I', 'C', 'Y', '-', 'D', 'O', 'C'};

    // 2a. Deep chain: Root -> IC1 -> ... -> IC11 -> Leaf (11 intermediates > depth limit 10).
    {
        std::vector<CertKeyPair> chain;
        chain.reserve(13);

        // Root
        {
            CertKeyPair root;
            root.key = genRsa2048();
            root.cert = makeCert(root.key, "Deep Test Root", nullptr, root.key, 1, true);
            chain.push_back(std::move(root));
        }
        // 11 intermediates
        for (int i = 1; i <= 11; ++i) {
            CertKeyPair ic;
            ic.key = genRsa2048();
            const std::string cn = "Intermediate CA " + std::to_string(i);
            ic.cert = makeCert(ic.key, cn.c_str(), chain.back().cert, chain.back().key, 10 + i, true);
            chain.push_back(std::move(ic));
        }
        // Leaf
        {
            CertKeyPair leaf;
            leaf.key = genRsa2048();
            leaf.cert = makeCert(leaf.key, "Deep Chain Leaf", chain.back().cert, chain.back().key, 99, false);
            chain.push_back(std::move(leaf));
        }

        STACK_OF(X509)* intermediates = sk_X509_new_null();
        for (size_t i = 1; i <= 11; ++i) {
            sk_X509_push(intermediates, chain[i].cert);
        }
        const auto cms = signDetachedCms(chain.back().cert, chain.back().key, intermediates, doc, CMS_NOSMIMECAP);
        sk_X509_free(intermediates);

        const std::string rootPem = certToPem(chain[0].cert);
        const int caFd = makeTempRegularFileFd(reinterpret_cast<const uint8_t*>(rootPem.data()), rootPem.size());

        const auto req = buildRequestForSignedBytes(cms, doc.data(), doc.size(), nullptr, 0, kFixedEvalTimeUnix, true);
        const auto run = runSigVerifierOnce(opts, req, caFd);
        close(caFd);

        REQUIRE_EQ(run.status, RunnerStatus::Ok);
        REQUIRE_EQ(run.response.errorCode, VerifierErrorCode::Ok);
        REQUIRE_EQ(run.response.integrity, IntegrityStatus::Intact);
        REQUIRE_EQ(run.response.trust, SignerTrustStatus::ChainError);
        REQUIRE_EQ(run.response.trustReason, TrustFailureReason::ChainTooDeep);
        BadgeInput bi{};
        bi.integrity = run.response.integrity;
        bi.trust = run.response.trust;
        bi.coverage = CoverageStatus::WholeDocument;
        REQUIRE_EQ(deriveSignatureBadge(bi).badge, TopLevelBadge::ValidWithWarnings);
    }

    // 2b. Legacy detached CMS without signedAttrs (CMS_NOATTR) -> UnsupportedLegacyCms.
    {
        CertKeyPair root;
        root.key = genRsa2048();
        root.cert = makeCert(root.key, "Legacy Test Root", nullptr, root.key, 1, true);
        CertKeyPair leaf;
        leaf.key = genRsa2048();
        leaf.cert = makeCert(leaf.key, "Legacy Leaf", root.cert, root.key, 2, false);

        const auto cms = signDetachedCms(leaf.cert, leaf.key, nullptr, doc, CMS_NOATTR);
        const std::string rootPem = certToPem(root.cert);
        const int caFd = makeTempRegularFileFd(reinterpret_cast<const uint8_t*>(rootPem.data()), rootPem.size());

        const auto req = buildRequestForSignedBytes(cms, doc.data(), doc.size(), nullptr, 0, kFixedEvalTimeUnix, true);
        const auto run = runSigVerifierOnce(opts, req, caFd);
        close(caFd);

        REQUIRE_EQ(run.status, RunnerStatus::Ok);
        REQUIRE_EQ(run.response.errorCode, VerifierErrorCode::UnsupportedLegacyCms);
        REQUIRE_EQ(run.response.integrity, IntegrityStatus::UnsupportedLegacyCms);
        REQUIRE_EQ(run.response.trust, SignerTrustStatus::NotEvaluated);
        REQUIRE((run.response.warningFlags & kVerifierWarnUnsupportedLegacyNoSignedAttrs) != 0U);
        BadgeInput bi{};
        bi.integrity = run.response.integrity;
        bi.trust = run.response.trust;
        bi.coverage = CoverageStatus::WholeDocument;
        REQUIRE_EQ(deriveSignatureBadge(bi).badge, TopLevelBadge::CannotVerify);
    }

    // 2c. Unknown issuer (signed by leaf whose CA is NOT in the passed CA store).
    {
        CertKeyPair caA, caB, leafB;
        caA.key = genRsa2048();
        caA.cert = makeCert(caA.key, "Trusted Store CA", nullptr, caA.key, 1, true);
        caB.key = genRsa2048();
        caB.cert = makeCert(caB.key, "Unknown Issuer CA", nullptr, caB.key, 2, true);
        leafB.key = genRsa2048();
        leafB.cert = makeCert(leafB.key, "Leaf From Unknown CA", caB.cert, caB.key, 3, false);

        const auto cms = signDetachedCms(leafB.cert, leafB.key, nullptr, doc, CMS_NOSMIMECAP);
        const std::string caAPem = certToPem(caA.cert);
        const int caFd = makeTempRegularFileFd(reinterpret_cast<const uint8_t*>(caAPem.data()), caAPem.size());

        const auto req = buildRequestForSignedBytes(cms, doc.data(), doc.size(), nullptr, 0, kFixedEvalTimeUnix, true);
        const auto run = runSigVerifierOnce(opts, req, caFd);
        close(caFd);

        REQUIRE_EQ(run.status, RunnerStatus::Ok);
        REQUIRE_EQ(run.response.integrity, IntegrityStatus::Intact);
        REQUIRE_EQ(run.response.trust, SignerTrustStatus::UnknownIssuer);
        REQUIRE_EQ(run.response.trustReason, TrustFailureReason::UnknownIssuer);
    }

    // 2d. ECDSA P-384 allowed vs ECDSA P-521 rejected as UnsupportedAlgorithm.
    {
        CertKeyPair root;
        root.key = genRsa2048();
        root.cert = makeCert(root.key, "EC Policy Root", nullptr, root.key, 1, true);
        const std::string rootPem = certToPem(root.cert);
        const int caFd = makeTempRegularFileFd(reinterpret_cast<const uint8_t*>(rootPem.data()), rootPem.size());

        // P-384 -> allowed
        {
            CertKeyPair p384;
            p384.key = genEcKey("secp384r1");
            p384.cert = makeCert(p384.key, "ECDSA P-384 Signer", root.cert, root.key, 20, false);
            const auto cms = signDetachedCms(p384.cert, p384.key, nullptr, doc, CMS_NOSMIMECAP);
            const auto req = buildRequestForSignedBytes(cms, doc.data(), doc.size(), nullptr, 0, kFixedEvalTimeUnix, true);
            const auto run = runSigVerifierOnce(opts, req, caFd);
            REQUIRE_EQ(run.status, RunnerStatus::Ok);
            REQUIRE_EQ(run.response.integrity, IntegrityStatus::Intact);
            REQUIRE_EQ(run.response.trust, SignerTrustStatus::TrustedSystemRoot);
            REQUIRE_EQ(run.response.signerKeyAlgorithm, std::string("ECDSA-P384"));
        }

        // P-521 -> rejected as UnsupportedAlgorithm
        {
            CertKeyPair p521;
            p521.key = genEcKey("secp521r1");
            p521.cert = makeCert(p521.key, "ECDSA P-521 Signer", root.cert, root.key, 21, false);
            const auto cms = signDetachedCms(p521.cert, p521.key, nullptr, doc, CMS_NOSMIMECAP);
            const auto req = buildRequestForSignedBytes(cms, doc.data(), doc.size(), nullptr, 0, kFixedEvalTimeUnix, true);
            const auto run = runSigVerifierOnce(opts, req, caFd);
            REQUIRE_EQ(run.status, RunnerStatus::Ok);
            REQUIRE_EQ(run.response.integrity, IntegrityStatus::UnsupportedAlgorithm);
            BadgeInput bi{};
            bi.integrity = run.response.integrity;
            bi.trust = run.response.trust;
            bi.coverage = CoverageStatus::WholeDocument;
            REQUIRE_EQ(deriveSignatureBadge(bi).badge, TopLevelBadge::CannotVerify);
        }

        close(caFd);
    }

    // 2e. Zero-SignerInfo CMS SignedData (certs-only) -> InvalidSignerInfoCount / MalformedCms (red Invalid).
    {
        CMS_ContentInfo* certsOnly = CMS_sign(nullptr, nullptr, nullptr, nullptr, CMS_DETACHED | CMS_BINARY | CMS_PARTIAL);
        REQUIRE(certsOnly != nullptr);
        unsigned char* der = nullptr;
        const int derLen = i2d_CMS_ContentInfo(certsOnly, &der);
        CMS_ContentInfo_free(certsOnly);
        REQUIRE(derLen > 0 && der != nullptr);
        std::vector<uint8_t> cms(der, der + derLen);
        OPENSSL_free(der);

        const auto req = buildRequestForSignedBytes(cms, doc.data(), doc.size(), nullptr, 0, kFixedEvalTimeUnix, false);
        const auto run = runSigVerifierOnce(opts, req, -1);
        REQUIRE_EQ(run.status, RunnerStatus::Ok);
        REQUIRE_EQ(run.response.errorCode, VerifierErrorCode::InvalidSignerInfoCount);
        REQUIRE_EQ(run.response.integrity, IntegrityStatus::MalformedCms);
        REQUIRE_EQ(run.response.trust, SignerTrustStatus::NotEvaluated);
        BadgeInput bi{};
        bi.integrity = run.response.integrity;
        bi.trust = run.response.trust;
        bi.coverage = CoverageStatus::WholeDocument;
        REQUIRE_EQ(deriveSignatureBadge(bi).badge, TopLevelBadge::Invalid);
    }

    // 2f. BER UnsupportedEncoding vs MalformedCms split over live helper wire protocol v2.
    {
        const std::array<std::pair<std::vector<uint8_t>, DerBoundsStatus>, 3> berBlobs = {{
            {{0x30U, 0x80U, 0x05U, 0x00U, 0x00U, 0x00U}, DerBoundsStatus::IndefiniteLengthUnsupported},
            {{0x30U, 0x81U, 0x02U, 0x05U, 0x00U}, DerBoundsStatus::NonMinimalLength},
            {{0x1FU, 0x1EU, 0x00U}, DerBoundsStatus::NonMinimalTagEncoding},
        }};
        for (const auto& [blob, expectedDer] : berBlobs) {
            const auto req = buildRequestForSignedBytes(blob, doc.data(), doc.size(), nullptr, 0, kFixedEvalTimeUnix, false);
            const auto run = runSigVerifierOnce(opts, req, -1);
            REQUIRE_EQ(run.status, RunnerStatus::Ok);
            REQUIRE_EQ(run.response.errorCode, VerifierErrorCode::UnsupportedEncoding);
            REQUIRE_EQ(run.response.derBoundsStatus, expectedDer);
            REQUIRE_EQ(run.response.integrity, IntegrityStatus::UnsupportedEncoding);
            REQUIRE_EQ(run.response.trust, SignerTrustStatus::NotEvaluated);
            BadgeInput bi{};
            bi.integrity = run.response.integrity;
            bi.trust = run.response.trust;
            bi.coverage = CoverageStatus::WholeDocument;
            REQUIRE_EQ(deriveSignatureBadge(bi).badge, TopLevelBadge::CannotVerify);
        }

        const std::array<std::pair<std::vector<uint8_t>, DerBoundsStatus>, 2> malformedBlobs = {{
            {{0x00U, 0x00U}, DerBoundsStatus::InvalidZeroTag},
            {{0x30U, 0x05U, 0x02U, 0x01U}, DerBoundsStatus::DeclaredLengthExceedsParent},
        }};
        for (const auto& [blob, expectedDer] : malformedBlobs) {
            const auto req = buildRequestForSignedBytes(blob, doc.data(), doc.size(), nullptr, 0, kFixedEvalTimeUnix, false);
            const auto run = runSigVerifierOnce(opts, req, -1);
            REQUIRE_EQ(run.status, RunnerStatus::Ok);
            REQUIRE_EQ(run.response.errorCode, VerifierErrorCode::DerBoundsRejected);
            REQUIRE_EQ(run.response.derBoundsStatus, expectedDer);
            REQUIRE_EQ(run.response.integrity, IntegrityStatus::MalformedCms);
            REQUIRE_EQ(run.response.trust, SignerTrustStatus::NotEvaluated);
            BadgeInput bi{};
            bi.integrity = run.response.integrity;
            bi.trust = run.response.trust;
            bi.coverage = CoverageStatus::WholeDocument;
            REQUIRE_EQ(deriveSignatureBadge(bi).badge, TopLevelBadge::Invalid);
        }
    }
}

void testDefaultCaPathMode(const std::string& helperPath) {
    std::cout << "[2b] Testing pdf_sig_verifier --default-ca-path and CA discovery integration...\n";
    const std::string helperDefaultPath = queryVerifierDefaultCaPath(helperPath, 2000);
    REQUIRE(!helperDefaultPath.empty());
    REQUIRE(helperDefaultPath[0] == '/');
    const auto discovered = discoverCaBundle(CaBundleEnv{}, helperDefaultPath, probeCaBundleFileOnDisk);
    std::cout << "  --default-ca-path=" << helperDefaultPath
              << " discovered=" << (discovered.found ? discovered.path : "<none>")
              << " source=" << caBundleSourceLabel(discovered.source) << "\n";
}

// ============================================================================
// [3] Frame Hardening (through real sandboxed helper)
// ============================================================================
void testFrameHardening(const std::string& helperPath,
                        const std::filesystem::path& fixtureDir,
                        const std::vector<uint8_t>& validCms) {
    std::cout << "[3] Testing binary wire frame hardening against live pdf_sig_verifier...\n";

    VerifierRunOptions opts{};
    opts.helperPath = helperPath;
    opts.timeoutMs = kDefaultVerifierTimeoutMs;

    const auto rootPath = fixtureDir / "root.crt";
    const int caFd = open(rootPath.c_str(), O_RDONLY | O_CLOEXEC);
    REQUIRE(caFd >= 0);

    VerifierRequest baseReq{};
    baseReq.hasEvalTime = true;
    baseReq.evalTimeUnix = kFixedEvalTimeUnix;
    baseReq.expectCaFd = true;
    baseReq.sha256.assign(kSha256DigestBytes, 0x11U);
    baseReq.cmsBytes = validCms;

    std::vector<uint8_t> goodFrame;
    REQUIRE(encodeVerifierRequestFrame(baseReq, goodFrame));

    // 3a. Truncated header (5 bytes).
    {
        std::vector<uint8_t> trunc(goodFrame.begin(), goodFrame.begin() + 5);
        const auto run = runSigVerifierRawFrame(opts, trunc);
        REQUIRE_EQ(run.status, RunnerStatus::Ok);
        REQUIRE_EQ(run.response.errorCode, VerifierErrorCode::MalformedFrame);
    }

    // 3b. Truncated payload (cut 16 bytes off end).
    {
        std::vector<uint8_t> trunc(goodFrame.begin(), goodFrame.end() - 16);
        const auto run = runSigVerifierRawFrame(opts, trunc, {caFd});
        REQUIRE_EQ(run.status, RunnerStatus::Ok);
        REQUIRE_EQ(run.response.errorCode, VerifierErrorCode::MalformedFrame);
    }

    // 3c. Oversized frame header (payloadLen = kMaxVerifierRequestPayloadBytes + 1).
    {
        std::vector<uint8_t> over = goodFrame;
        over.resize(kVerifierFrameHeaderBytes);
        const uint32_t badLen = static_cast<uint32_t>(kMaxVerifierRequestPayloadBytes + 1);
        over[8] = static_cast<uint8_t>(badLen & 0xFFU);
        over[9] = static_cast<uint8_t>((badLen >> 8U) & 0xFFU);
        over[10] = static_cast<uint8_t>((badLen >> 16U) & 0xFFU);
        over[11] = static_cast<uint8_t>((badLen >> 24U) & 0xFFU);
        const auto run = runSigVerifierRawFrame(opts, over);
        REQUIRE_EQ(run.status, RunnerStatus::Ok);
        REQUIRE_EQ(run.response.errorCode, VerifierErrorCode::FrameTooLarge);
    }

    // 3d. Wrong magic.
    {
        std::vector<uint8_t> badMagic = goodFrame;
        badMagic[0] ^= 0xFFU;
        const auto run = runSigVerifierRawFrame(opts, badMagic);
        REQUIRE_EQ(run.status, RunnerStatus::Ok);
        REQUIRE_EQ(run.response.errorCode, VerifierErrorCode::WrongMagic);
    }

    // 3e. Wrong version (version = 0, 1, and kVerifierProtocolVersion + 1) — kills skip-version-check mutation!
    for (uint16_t badVer : {uint16_t{0}, uint16_t{1}, static_cast<uint16_t>(kVerifierProtocolVersion + 1)}) {
        std::vector<uint8_t> badVerFrame = goodFrame;
        badVerFrame[4] = static_cast<uint8_t>(badVer & 0xFFU);
        badVerFrame[5] = static_cast<uint8_t>((badVer >> 8U) & 0xFFU);
        const auto run = runSigVerifierRawFrame(opts, badVerFrame, {caFd});
        REQUIRE_EQ(run.status, RunnerStatus::Ok);
        REQUIRE_EQ(run.response.errorCode, VerifierErrorCode::UnsupportedVersion);
    }

    // 3f. Wrong digest length (SHA-256 bit set in mask, but len encoded as 31 instead of 32).
    {
        std::vector<uint8_t> badDig;
        // Payload: hasEval(1) + evalTime(8) + expectCa(1) + mask(1) + sha1Len(2) + sha256Len(2) + 31 bytes + sha384(2) + sha512(2) + cmsLen(4) + cms(4)
        std::vector<uint8_t> pay;
        pay.push_back(1);                               // hasEval
        pay.insert(pay.end(), 8, 0);                    // evalTime
        pay.push_back(0);                               // expectCa = false
        pay.push_back(kDigestMaskSha256);               // mask = SHA-256
        pay.push_back(0); pay.push_back(0);             // sha1 len = 0
        pay.push_back(31); pay.push_back(0);            // sha256 len = 31 (WRONG!)
        pay.insert(pay.end(), 31, 0x22U);
        pay.push_back(0); pay.push_back(0);             // sha384 len = 0
        pay.push_back(0); pay.push_back(0);             // sha512 len = 0
        pay.push_back(4); pay.push_back(0); pay.push_back(0); pay.push_back(0);
        pay.insert(pay.end(), {0x30U, 0x02U, 0x05U, 0x00U});

        // Wrap header
        badDig.push_back(static_cast<uint8_t>(kVerifierWireMagic & 0xFFU));
        badDig.push_back(static_cast<uint8_t>((kVerifierWireMagic >> 8U) & 0xFFU));
        badDig.push_back(static_cast<uint8_t>((kVerifierWireMagic >> 16U) & 0xFFU));
        badDig.push_back(static_cast<uint8_t>((kVerifierWireMagic >> 24U) & 0xFFU));
        badDig.push_back(static_cast<uint8_t>(kVerifierProtocolVersion & 0xFFU));
        badDig.push_back(static_cast<uint8_t>((kVerifierProtocolVersion >> 8U) & 0xFFU));
        badDig.push_back(1); badDig.push_back(0);       // kind = Request
        const uint32_t pl = static_cast<uint32_t>(pay.size());
        badDig.push_back(static_cast<uint8_t>(pl & 0xFFU));
        badDig.push_back(static_cast<uint8_t>((pl >> 8U) & 0xFFU));
        badDig.push_back(static_cast<uint8_t>((pl >> 16U) & 0xFFU));
        badDig.push_back(static_cast<uint8_t>((pl >> 24U) & 0xFFU));
        badDig.insert(badDig.end(), pay.begin(), pay.end());

        const auto run = runSigVerifierRawFrame(opts, badDig);
        REQUIRE_EQ(run.status, RunnerStatus::Ok);
        REQUIRE_EQ(run.response.errorCode, VerifierErrorCode::InvalidDigestLength);
    }

    // 3g. CMS size cap exceeded inside valid-sized payload (cmsLen = kMaxCmsBlobBytes + 1) — kills skip-CMS-cap!
    {
        std::vector<uint8_t> pay;
        pay.push_back(1);
        pay.insert(pay.end(), 8, 0);
        pay.push_back(0);
        pay.push_back(0);
        pay.insert(pay.end(), 8, 0);  // 4 zero digest lengths
        const uint32_t overCms = static_cast<uint32_t>(kMaxCmsBlobBytes + 1);
        pay.push_back(static_cast<uint8_t>(overCms & 0xFFU));
        pay.push_back(static_cast<uint8_t>((overCms >> 8U) & 0xFFU));
        pay.push_back(static_cast<uint8_t>((overCms >> 16U) & 0xFFU));
        pay.push_back(static_cast<uint8_t>((overCms >> 24U) & 0xFFU));
        pay.insert(pay.end(), overCms, 0x30U);

        // First verify decoder itself returns CmsSizeOutOfRange!
        VerifierRequest decoded{};
        REQUIRE_EQ(decodeVerifierRequestPayload(pay.data(), pay.size(), decoded),
                   VerifierErrorCode::CmsSizeOutOfRange);

        // Also send over wire to live helper (header payloadLen is within 264 KiB cap!).
        std::vector<uint8_t> frame;
        frame.push_back(static_cast<uint8_t>(kVerifierWireMagic & 0xFFU));
        frame.push_back(static_cast<uint8_t>((kVerifierWireMagic >> 8U) & 0xFFU));
        frame.push_back(static_cast<uint8_t>((kVerifierWireMagic >> 16U) & 0xFFU));
        frame.push_back(static_cast<uint8_t>((kVerifierWireMagic >> 24U) & 0xFFU));
        frame.push_back(static_cast<uint8_t>(kVerifierProtocolVersion & 0xFFU));
        frame.push_back(static_cast<uint8_t>((kVerifierProtocolVersion >> 8U) & 0xFFU));
        frame.push_back(1); frame.push_back(0);
        const uint32_t pl = static_cast<uint32_t>(pay.size());
        REQUIRE(pl <= kMaxVerifierRequestPayloadBytes);
        frame.push_back(static_cast<uint8_t>(pl & 0xFFU));
        frame.push_back(static_cast<uint8_t>((pl >> 8U) & 0xFFU));
        frame.push_back(static_cast<uint8_t>((pl >> 16U) & 0xFFU));
        frame.push_back(static_cast<uint8_t>((pl >> 24U) & 0xFFU));
        frame.insert(frame.end(), pay.begin(), pay.end());

        const auto run = runSigVerifierRawFrame(opts, frame);
        REQUIRE_EQ(run.status, RunnerStatus::Ok);
        REQUIRE_EQ(run.response.errorCode, VerifierErrorCode::CmsSizeOutOfRange);
    }

    // 3h. Missing CA descriptor (expectCaFd=true, 0 FDs sent).
    {
        const auto run = runSigVerifierRawFrame(opts, goodFrame, {});
        REQUIRE_EQ(run.status, RunnerStatus::Ok);
        REQUIRE_EQ(run.response.errorCode, VerifierErrorCode::MissingCaDescriptor);
    }

    // 3i. Extra descriptor (expectCaFd=true, 2 FDs sent; and expectCaFd=false, 1 FD sent).
    {
        const auto run2 = runSigVerifierRawFrame(opts, goodFrame, {caFd, caFd});
        REQUIRE_EQ(run2.status, RunnerStatus::Ok);
        REQUIRE_EQ(run2.response.errorCode, VerifierErrorCode::UnexpectedDescriptor);

        VerifierRequest noCaReq = baseReq;
        noCaReq.expectCaFd = false;
        std::vector<uint8_t> noCaFrame;
        REQUIRE(encodeVerifierRequestFrame(noCaReq, noCaFrame));
        const auto runExtra = runSigVerifierRawFrame(opts, noCaFrame, {caFd});
        REQUIRE_EQ(runExtra.status, RunnerStatus::Ok);
        REQUIRE_EQ(runExtra.response.errorCode, VerifierErrorCode::UnexpectedDescriptor);
    }

    // 3j. Non-regular CA descriptor (pipe FD!).
    {
        int pfd[2] = {-1, -1};
        REQUIRE(pipe(pfd) == 0);
        const auto run = runSigVerifierRawFrame(opts, goodFrame, {pfd[0]});
        close(pfd[0]);
        close(pfd[1]);
        REQUIRE_EQ(run.status, RunnerStatus::Ok);
        REQUIRE_EQ(run.response.errorCode, VerifierErrorCode::InvalidCaDescriptor);
    }

    // 3k. Oversized CA bundle (> 4 MiB regular file!).
    {
        std::vector<uint8_t> bigCa(kMaxCaBundleBytes + 1, 'A');
        const int bigFd = makeTempRegularFileFd(bigCa.data(), bigCa.size());
        const auto run = runSigVerifierRawFrame(opts, goodFrame, {bigFd});
        close(bigFd);
        REQUIRE_EQ(run.status, RunnerStatus::Ok);
        REQUIRE_EQ(run.response.errorCode, VerifierErrorCode::InvalidCaDescriptor);
    }

    close(caFd);
}

// ============================================================================
// [4] Sandbox Enforcement (--isolation-selftest)
// ============================================================================
void testSandboxIsolation(const std::string& helperPath) {
    std::cout << "[4] Running pdf_sig_verifier --isolation-selftest...\n";

    int pipeFds[2] = {-1, -1};
    REQUIRE(pipe(pipeFds) == 0);

    const pid_t child = fork();
    REQUIRE(child >= 0);
    if (child == 0) {
        close(pipeFds[0]);
        dup2(pipeFds[1], STDOUT_FILENO);
        dup2(pipeFds[1], STDERR_FILENO);
        close(pipeFds[1]);
        char* const args[] = {
            const_cast<char*>(helperPath.c_str()),
            const_cast<char*>("--isolation-selftest"),
            nullptr,
        };
        execv(helperPath.c_str(), args);
        _exit(127);
    }
    close(pipeFds[1]);

    std::string output;
    char buf[512]{};
    for (;;) {
        const ssize_t n = read(pipeFds[0], buf, sizeof(buf));
        if (n <= 0) break;
        output.append(buf, static_cast<size_t>(n));
    }
    close(pipeFds[0]);

    int status = 0;
    REQUIRE(waitpid(child, &status, 0) == child);
    std::cout << output;
    REQUIRE(WIFEXITED(status));
    REQUIRE_EQ(WEXITSTATUS(status), 0);

    for (const char* expected : {
             "[ISOLATION_SELFTEST] no_new_privs: ENFORCED",
             "[ISOLATION_SELFTEST] rlimits: ENFORCED",
             "[ISOLATION_SELFTEST] landlock_read_etc_passwd: BLOCKED",
             "[ISOLATION_SELFTEST] landlock_write_tmp: BLOCKED",
             "[ISOLATION_SELFTEST] seccomp_open: BLOCKED",
             "[ISOLATION_SELFTEST] seccomp_socket: BLOCKED",
             "[ISOLATION_SELFTEST] seccomp_connect: BLOCKED",
             "[ISOLATION_SELFTEST] seccomp_execve: BLOCKED",
             "[ISOLATION_SELFTEST] seccomp_ptrace: BLOCKED",
             "[ISOLATION_SELFTEST] sandbox_crypto_io: OK",
         }) {
        REQUIRE(output.find(expected) != std::string::npos);
    }
}

// ============================================================================
// [5] Resource Limits, Timeout Kill, and FD Leak Audit
// ============================================================================
void testResourceLimitsTimeoutAndFdHygiene(const std::string& helperPath,
                                           const std::string& selfExePath,
                                           const std::vector<uint8_t>& validCms) {
    std::cout << "[5] Testing resource limits (depth 150, 4 MiB blob), timeout kill, and FD hygiene...\n";

    const size_t fdsBefore = countOpenFds();

    VerifierRunOptions opts{};
    opts.helperPath = helperPath;
    opts.timeoutMs = kDefaultVerifierTimeoutMs;

    // 5a. Deeply nested ASN.1 blob (depth 150) -> refused before OpenSSL with MaxDepthExceeded.
    {
        VerifierRequest req{};
        req.hasEvalTime = true;
        req.evalTimeUnix = kFixedEvalTimeUnix;
        req.expectCaFd = false;
        req.sha256.assign(kSha256DigestBytes, 0x00U);
        req.cmsBytes = makeNestedDer(150);

        const auto run = runSigVerifierOnce(opts, req, -1);
        REQUIRE_EQ(run.status, RunnerStatus::Ok);
        REQUIRE_EQ(run.response.errorCode, VerifierErrorCode::DerBoundsRejected);
        REQUIRE_EQ(run.response.derBoundsStatus, DerBoundsStatus::MaxDepthExceeded);
    }

    // 5b. 4 MiB CMS blob -> refused before OpenSSL (both locally and via raw header).
    {
        VerifierRequest req{};
        req.hasEvalTime = true;
        req.evalTimeUnix = kFixedEvalTimeUnix;
        req.expectCaFd = false;
        req.cmsBytes = makeDerTlv(0x30U, makeDerTlv(0x04U, std::vector<uint8_t>(4 * 1024 * 1024, 0x41U)));

        const auto run = runSigVerifierOnce(opts, req, -1);
        REQUIRE_EQ(run.status, RunnerStatus::InvalidRequest);
    }

    // 5c. Forced hang -> killed by runner within timeout and child process confirmed dead!
    {
        VerifierRunOptions hangOpts{};
        hangOpts.helperPath = selfExePath;
        hangOpts.timeoutMs = 300;
        hangOpts.extraArgs = {"--hang-helper"};

        VerifierRequest req{};
        req.hasEvalTime = true;
        req.evalTimeUnix = kFixedEvalTimeUnix;
        req.expectCaFd = false;
        req.sha256.assign(kSha256DigestBytes, 0x33U);
        req.cmsBytes = validCms;

        const auto run = runSigVerifierOnce(hangOpts, req, -1);
        REQUIRE_EQ(run.status, RunnerStatus::TimedOut);
        REQUIRE(run.elapsedMs < 2500.0);
        REQUIRE(run.helperPid > 0);
        // Verify child was killed and reaped (ESRCH).
        REQUIRE(kill(run.helperPid, 0) == -1 && errno == ESRCH);
        std::cout << "  forced hang killed in " << std::fixed << std::setprecision(1) << run.elapsedMs << "ms\n";
    }

    // 5d. Spawn failure path (non-existent helper binary) must not leak FDs.
    {
        VerifierRunOptions badOpts{};
        badOpts.helperPath = "/nonexistent/pdf_sig_verifier_missing";
        badOpts.timeoutMs = 1000;
        VerifierRequest req{};
        req.cmsBytes = {0x30U, 0x02U, 0x05U, 0x00U};
        const auto run = runSigVerifierOnce(badOpts, req, -1);
        REQUIRE_EQ(run.status, RunnerStatus::SpawnFailed);
    }

    // 5e. FD leak audit across all failure and success paths.
    const size_t fdsAfter = countOpenFds();
    REQUIRE_EQ(fdsAfter, fdsBefore);
    std::cout << "  FD hygiene verified: open FDs before=" << fdsBefore << " after=" << fdsAfter << "\n";
}

}  // namespace

int main(int argc, char* argv[]) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--hang-helper") == 0) {
            // Deliberately stall past the 300 ms runner timeout (3 s) so both timeout kill
            // and the skip-kill mutation produce fast, deterministic assertions without orphans.
            sleep(3);
            _exit(0);
        }
    }

    if (argc < 3) {
        std::cerr << "Usage: test_sig_verifier <pdf_sig_verifier_path> <fixtures_signatures_dir>\n";
        return 2;
    }

    const std::string selfExePath = argv[0];
    const std::string helperPath = argv[1];
    const std::filesystem::path fixtureDir(argv[2]);

    double maxElapsedMs = 0.0;
    long maxPeakRssKb = 0;
    std::vector<uint8_t> validCms;

    printHelperOpenSslVersion(helperPath);
    testPromotedFixtureTable(helperPath, fixtureDir, maxElapsedMs, maxPeakRssKb, validCms);
    testSyntheticPolicyAndChainDepth(helperPath);
    testDefaultCaPathMode(helperPath);
    testFrameHardening(helperPath, fixtureDir, validCms);
    testSandboxIsolation(helperPath);
    testResourceLimitsTimeoutAndFdHygiene(helperPath, selfExePath, validCms);

    std::cout << "SUMMARY: max_helper_elapsed_ms=" << std::fixed << std::setprecision(1) << maxElapsedMs
              << " max_helper_peak_rss_kb=" << maxPeakRssKb << "\n";
    std::cout << "ALL SIG VERIFIER TESTS PASSED!\n";
    return 0;
}

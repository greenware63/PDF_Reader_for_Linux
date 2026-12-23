#include "CmsVerifier.h"

#include "sig/DerBoundsScanner.h"

#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/cms.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/objects.h>
#include <openssl/pem.h>
#include <openssl/provider.h>
#include <openssl/rand.h>
#include <openssl/ts.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

namespace pdf::sig {
namespace {

constexpr int kMaxEmbeddedCerts = 32;
constexpr int kMinRsaKeyBits = 2048;

std::string capString(std::string s) {
    if (s.size() > kMaxVerifierStringBytes) {
        s.resize(kMaxVerifierStringBytes);
    }
    return s;
}

// Pure-math UTC struct tm -> Unix epoch seconds (Howard Hinnant's civil-to-days algorithm).
// Avoids mktime()/localtime() so zero timezone files are ever touched inside the sandbox.
int64_t utcTmToUnixSeconds(const struct tm& tmVal) {
    int64_t y = static_cast<int64_t>(tmVal.tm_year) + 1900;
    const unsigned m = static_cast<unsigned>(tmVal.tm_mon) + 1U;
    const unsigned d = static_cast<unsigned>(tmVal.tm_mday);
    y -= (m <= 2U) ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153U * (m + (m > 2U ? static_cast<unsigned>(-3) : 9U)) + 2U) / 5U + d - 1U;
    const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    const int64_t days = era * 146097 + static_cast<int64_t>(doe) - 719468;
    return days * 86400 + static_cast<int64_t>(tmVal.tm_hour) * 3600 +
           static_cast<int64_t>(tmVal.tm_min) * 60 + static_cast<int64_t>(tmVal.tm_sec);
}

bool asn1TimeToUnixAndIso(const ASN1_TIME* t, int64_t& outUnix, std::string& outIso) {
    outUnix = 0;
    outIso.clear();
    if (t == nullptr) return false;
    struct tm tmVal{};
    if (ASN1_TIME_to_tm(t, &tmVal) != 1) {
        return false;
    }
    outUnix = utcTmToUnixSeconds(tmVal);
    char buf[80]{};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                  tmVal.tm_year + 1900, tmVal.tm_mon + 1, tmVal.tm_mday,
                  tmVal.tm_hour, tmVal.tm_min, tmVal.tm_sec);
    outIso = buf;
    return true;
}

std::string bytesToHexUpper(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4U) & 0x0FU]);
        out.push_back(kHex[data[i] & 0x0FU]);
    }
    return out;
}

std::string x509NameToOneline(X509_NAME* name) {
    if (name == nullptr) return {};
    BIO* bio = BIO_new(BIO_s_mem());
    if (bio == nullptr) return {};
    X509_NAME_print_ex(bio, name, 0, XN_FLAG_ONELINE);
    char* ptr = nullptr;
    const long len = BIO_get_mem_data(bio, &ptr);
    std::string out;
    if (ptr != nullptr && len > 0) {
        out.assign(ptr, static_cast<size_t>(std::min<long>(len, static_cast<long>(kMaxVerifierStringBytes))));
    }
    BIO_free(bio);
    return out;
}

std::string asn1IntegerToHex(const ASN1_INTEGER* ai) {
    if (ai == nullptr) return {};
    BIGNUM* bn = ASN1_INTEGER_to_BN(ai, nullptr);
    if (bn == nullptr) return {};
    char* hex = BN_bn2hex(bn);
    std::string out = (hex != nullptr) ? std::string(hex) : std::string{};
    OPENSSL_free(hex);
    BN_free(bn);
    return capString(std::move(out));
}

std::string certFingerprintSha256(X509* cert) {
    if (cert == nullptr) return {};
    unsigned char md[EVP_MAX_MD_SIZE]{};
    unsigned int mdLen = 0;
    if (X509_digest(cert, EVP_sha256(), md, &mdLen) != 1 || mdLen == 0) {
        return {};
    }
    return bytesToHexUpper(md, mdLen);
}

const char* derBoundsStatusName(DerBoundsStatus st) {
    switch (st) {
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

std::string digestNidLabel(int nid) {
    switch (nid) {
        case NID_sha256: return "SHA-256";
        case NID_sha384: return "SHA-384";
        case NID_sha512: return "SHA-512";
        case NID_sha1: return "SHA-1";
        case NID_md5: return "MD5";
        default: {
            const char* sn = OBJ_nid2sn(nid);
            return (sn != nullptr) ? std::string(sn) : std::string("unknown");
        }
    }
}

enum class KeyPolicyKind {
    Allowed,
    WeakKey,
    Unsupported,
};

struct KeyPolicyResult {
    KeyPolicyKind kind = KeyPolicyKind::Unsupported;
    uint32_t bits = 0;
    std::string algorithmLabel;
    std::string rejectReason;
};

KeyPolicyResult checkPublicKeyPolicy(X509* cert) {
    KeyPolicyResult res{};
    if (cert == nullptr) {
        res.rejectReason = "Missing signer certificate";
        return res;
    }
    EVP_PKEY* pkey = X509_get0_pubkey(cert);
    if (pkey == nullptr) {
        res.rejectReason = "Missing signer public key";
        return res;
    }

    const int baseId = EVP_PKEY_get_base_id(pkey);
    const int bits = EVP_PKEY_get_bits(pkey);
    res.bits = (bits > 0) ? static_cast<uint32_t>(bits) : 0U;

    if (baseId == EVP_PKEY_RSA || baseId == EVP_PKEY_RSA_PSS) {
        const std::string prefix = (baseId == EVP_PKEY_RSA_PSS) ? "RSA-PSS-" : "RSA-";
        res.algorithmLabel = prefix + std::to_string(res.bits);
        if (bits <= 0) {
            res.kind = KeyPolicyKind::Unsupported;
            res.rejectReason = "Invalid RSA key length";
            return res;
        }
        if (bits < kMinRsaKeyBits) {
            res.kind = KeyPolicyKind::WeakKey;
            res.rejectReason = "RSA key smaller than 2048 bits (" + std::to_string(bits) + " bits)";
            return res;
        }
        res.kind = KeyPolicyKind::Allowed;
        return res;
    }

    if (baseId == EVP_PKEY_EC) {
        char groupName[64]{};
        size_t groupLen = 0;
        const bool gotGroup =
            (EVP_PKEY_get_utf8_string_param(pkey, OSSL_PKEY_PARAM_GROUP_NAME,
                                            groupName, sizeof(groupName), &groupLen) == 1);
        const std::string curve = gotGroup ? std::string(groupName) : std::string{};
        if ((curve == "prime256v1" || curve == "P-256") && bits == 256) {
            res.algorithmLabel = "ECDSA-P256";
            res.kind = KeyPolicyKind::Allowed;
            return res;
        }
        if ((curve == "secp384r1" || curve == "P-384") && bits == 384) {
            res.algorithmLabel = "ECDSA-P384";
            res.kind = KeyPolicyKind::Allowed;
            return res;
        }
        res.algorithmLabel = "ECDSA-" + (curve.empty() ? std::to_string(bits) : curve);
        if (bits > 0 && bits < 256) {
            res.kind = KeyPolicyKind::WeakKey;
            res.rejectReason = "Weak EC curve: " + res.algorithmLabel;
            return res;
        }
        res.kind = KeyPolicyKind::Unsupported;
        res.rejectReason = "Unsupported EC curve: " + res.algorithmLabel;
        return res;
    }

    const char* sn = OBJ_nid2sn(baseId);
    res.algorithmLabel = (sn != nullptr) ? std::string(sn) : std::string("unknown");
    res.kind = KeyPolicyKind::Unsupported;
    res.rejectReason = "Unsupported public key algorithm: " + res.algorithmLabel;
    return res;
}

enum class DigestPolicyKind {
    Allowed,
    WeakSha1,
    WeakMd5,
    Unsupported,
};

DigestPolicyKind checkDigestPolicy(int digNid, std::string& outRejectReason) {
    if (digNid == NID_md5) {
        outRejectReason = "Weak digest algorithm (MD5) is not verified";
        return DigestPolicyKind::WeakMd5;
    }
    if (digNid == NID_sha1) {
        return DigestPolicyKind::WeakSha1;
    }
    if (digNid == NID_sha256 || digNid == NID_sha384 || digNid == NID_sha512) {
        return DigestPolicyKind::Allowed;
    }
    outRejectReason = "Unsupported digest algorithm: " + digestNidLabel(digNid);
    return DigestPolicyKind::Unsupported;
}

DigestPolicyKind checkSigAlgPolicy(int sigNid, std::string& outRejectReason) {
    switch (sigNid) {
        case NID_rsaEncryption:
        case NID_rsassaPss:
        case NID_sha256WithRSAEncryption:
        case NID_sha384WithRSAEncryption:
        case NID_sha512WithRSAEncryption:
        case NID_ecdsa_with_SHA256:
        case NID_ecdsa_with_SHA384:
        case NID_ecdsa_with_SHA512:
            return DigestPolicyKind::Allowed;
        case NID_sha1WithRSAEncryption:
        case NID_ecdsa_with_SHA1:
            return DigestPolicyKind::WeakSha1;
        case NID_md5WithRSAEncryption:
        case NID_md5WithRSA:
            outRejectReason = "Weak signature algorithm (MD5) is not verified";
            return DigestPolicyKind::WeakMd5;
        default: {
            const char* sn = OBJ_nid2sn(sigNid);
            outRejectReason = std::string("Unsupported signature algorithm: ") + (sn ? sn : "unknown");
            return DigestPolicyKind::Unsupported;
        }
    }
}

bool checkSignerKeyUsageAndPurpose(X509* cert) {
    if (cert == nullptr) return false;
    const uint32_t exFlags = X509_get_extension_flags(cert);
    const uint32_t ku = X509_get_key_usage(cert);

    // 1. KeyUsage extension: if present, must permit digitalSignature or nonRepudiation.
    if ((exFlags & EXFLAG_KUSAGE) != 0U) {
        if ((ku & (KU_DIGITAL_SIGNATURE | KU_NON_REPUDIATION)) == 0U) {
            return false;
        }
    }

    // 2. ExtendedKeyUsage extension: if present, must include at least one signing purpose
    //    (emailProtection, codeSigning, Document Signing, Adobe Authentic Documents, MS Document Signing,
    //    or anyExtendedKeyUsage). Rejects serverAuth-only / clientAuth-only / OCSP-only certs.
    if ((exFlags & EXFLAG_XKUSAGE) != 0U) {
        EXTENDED_KEY_USAGE* eku =
            static_cast<EXTENDED_KEY_USAGE*>(X509_get_ext_d2i(cert, NID_ext_key_usage, nullptr, nullptr));
        if (eku == nullptr) {
            return false;
        }
        bool hasSigningPurpose = false;
        const int num = sk_ASN1_OBJECT_num(eku);
        for (int i = 0; i < num; ++i) {
            const ASN1_OBJECT* obj = sk_ASN1_OBJECT_value(eku, i);
            const int nid = OBJ_obj2nid(obj);
            if (nid == NID_email_protect || nid == NID_code_sign || nid == NID_anyExtendedKeyUsage) {
                hasSigningPurpose = true;
                break;
            }
            char oidBuf[80]{};
            if (OBJ_obj2txt(oidBuf, sizeof(oidBuf), obj, 1) > 0) {
                if (std::strcmp(oidBuf, "1.3.6.1.5.5.7.3.36") == 0 ||      // id-kp-documentSigning
                    std::strcmp(oidBuf, "1.2.840.113583.1.1.5") == 0 ||    // Adobe Authentic Documents Trust
                    std::strcmp(oidBuf, "1.3.6.1.4.1.311.10.3.12") == 0) { // MS Document Signing
                    hasSigningPurpose = true;
                    break;
                }
            }
        }
        EXTENDED_KEY_USAGE_free(eku);
        if (!hasSigningPurpose) {
            return false;
        }
    }

    return true;
}

X509_STORE* buildStoreFromPemBytes(const std::vector<uint8_t>& pemBytes, int& outLoadedCount) {
    outLoadedCount = 0;
    if (pemBytes.empty() || pemBytes.size() > kMaxCaBundleBytes) {
        return nullptr;
    }
    X509_STORE* store = X509_STORE_new();
    if (store == nullptr) return nullptr;

    BIO* bio = BIO_new_mem_buf(pemBytes.data(), static_cast<int>(pemBytes.size()));
    if (bio == nullptr) {
        X509_STORE_free(store);
        return nullptr;
    }

    for (;;) {
        X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
        if (cert == nullptr) break;
        if (X509_STORE_add_cert(store, cert) == 1) {
            ++outLoadedCount;
        }
        X509_free(cert);
    }
    ERR_clear_error();
    BIO_free(bio);

    if (outLoadedCount == 0) {
        X509_STORE_free(store);
        return nullptr;
    }
    return store;
}

void mapCertVerifyError(int err, SignerTrustStatus& outTrust, TrustFailureReason& outReason) {
    switch (err) {
        case X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT:
        case X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN:
            outTrust = SignerTrustStatus::SelfSigned;
            outReason = TrustFailureReason::SelfSigned;
            break;
        case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT:
        case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY:
        case X509_V_ERR_UNABLE_TO_VERIFY_LEAF_SIGNATURE:
            outTrust = SignerTrustStatus::UnknownIssuer;
            outReason = TrustFailureReason::UnknownIssuer;
            break;
        case X509_V_ERR_CERT_HAS_EXPIRED:
            outTrust = SignerTrustStatus::ExpiredAtEvalTime;
            outReason = TrustFailureReason::Expired;
            break;
        case X509_V_ERR_CERT_NOT_YET_VALID:
            outTrust = SignerTrustStatus::NotYetValidAtEvalTime;
            outReason = TrustFailureReason::NotYetValid;
            break;
        case X509_V_ERR_CERT_CHAIN_TOO_LONG:
            outTrust = SignerTrustStatus::ChainError;
            outReason = TrustFailureReason::ChainTooDeep;
            break;
        case X509_V_ERR_INVALID_PURPOSE:
        case X509_V_ERR_KEYUSAGE_NO_CERTSIGN:
            outTrust = SignerTrustStatus::InvalidKeyUsage;
            outReason = TrustFailureReason::WrongKeyUsage;
            break;
        case X509_V_ERR_CERT_SIGNATURE_FAILURE:
            outTrust = SignerTrustStatus::CertSignatureInvalid;
            outReason = TrustFailureReason::CertSignatureInvalid;
            break;
        case X509_V_ERR_CA_KEY_TOO_SMALL:
        case X509_V_ERR_EE_KEY_TOO_SMALL:
        case X509_V_ERR_CA_MD_TOO_WEAK:
            outTrust = SignerTrustStatus::WeakChain;
            outReason = TrustFailureReason::WeakChain;
            break;
        default:
            outTrust = SignerTrustStatus::ChainError;
            outReason = TrustFailureReason::ChainError;
            break;
    }
}

struct TimestampVerifyOutcome {
    TimestampStatus status = TimestampStatus::None;
    int64_t tsUnix = 0;
    std::string tsIso;
    std::string detail;
};

TimestampVerifyOutcome verifyRfc3161Timestamp(CMS_SignerInfo* si, X509_STORE* store) {
    TimestampVerifyOutcome out{};
    ASN1_OBJECT* tsOid = OBJ_txt2obj("1.2.840.113549.1.9.16.2.14", 1);
    if (tsOid == nullptr) return out;

    const int idx = CMS_unsigned_get_attr_by_OBJ(si, tsOid, -1);
    ASN1_OBJECT_free(tsOid);
    if (idx < 0) {
        return out;  // TimestampStatus::None
    }

    X509_ATTRIBUTE* attr = CMS_unsigned_get_attr(si, idx);
    ASN1_TYPE* val = (attr != nullptr) ? X509_ATTRIBUTE_get0_type(attr, 0) : nullptr;
    if (val == nullptr || val->type != V_ASN1_SEQUENCE || val->value.sequence == nullptr ||
        val->value.sequence->data == nullptr || val->value.sequence->length <= 0) {
        out.status = TimestampStatus::Malformed;
        out.detail = "Malformed id-aa-timeStampToken attribute";
        return out;
    }

    const uint8_t* tsDer = val->value.sequence->data;
    const size_t tsDerLen = static_cast<size_t>(val->value.sequence->length);
    const DerBoundsResult tsBounds = scanDerBounds(tsDer, tsDerLen);
    if (!tsBounds.ok()) {
        out.status = TimestampStatus::Malformed;
        out.detail = std::string("Timestamp DER bounds failed: ") + derBoundsStatusName(tsBounds.status);
        return out;
    }

    const unsigned char* p = tsDer;
    CMS_ContentInfo* tsCms = d2i_CMS_ContentInfo(nullptr, &p, static_cast<long>(tsDerLen));
    if (tsCms == nullptr || p != tsDer + tsDerLen) {
        if (tsCms != nullptr) CMS_ContentInfo_free(tsCms);
        ERR_clear_error();
        out.status = TimestampStatus::Malformed;
        out.detail = "Failed to parse timestamp CMS ContentInfo";
        return out;
    }

    STACK_OF(X509)* tsCerts = CMS_get1_certs(tsCms);
    const int tsCertCount = (tsCerts != nullptr) ? sk_X509_num(tsCerts) : 0;
    STACK_OF(CMS_SignerInfo)* tsSis = CMS_get0_SignerInfos(tsCms);
    const int tsSiCount = (tsSis != nullptr) ? sk_CMS_SignerInfo_num(tsSis) : 0;

    if (tsCertCount > kMaxEmbeddedCerts || tsSiCount != 1) {
        sk_X509_pop_free(tsCerts, X509_free);
        CMS_ContentInfo_free(tsCms);
        out.status = TimestampStatus::Malformed;
        out.detail = "Invalid timestamp certificate or SignerInfo count";
        return out;
    }

    // Enforce algorithm policy on the TSA SignerInfo & TSA certificate before trusting it.
    CMS_SignerInfo* tsaSi = sk_CMS_SignerInfo_value(tsSis, 0);
    CMS_set1_signers_certs(tsCms, tsCerts, 0);
    X509* tsaCert = nullptr;
    X509_ALGOR* tsaDigAlg = nullptr;
    X509_ALGOR* tsaSigAlg = nullptr;
    CMS_SignerInfo_get0_algs(tsaSi, nullptr, &tsaCert, &tsaDigAlg, &tsaSigAlg);

    std::string algReject;
    const int tsaDigNid = (tsaDigAlg && tsaDigAlg->algorithm) ? OBJ_obj2nid(tsaDigAlg->algorithm) : NID_undef;
    const int tsaSigNid = (tsaSigAlg && tsaSigAlg->algorithm) ? OBJ_obj2nid(tsaSigAlg->algorithm) : NID_undef;
    const KeyPolicyResult tsaKeyPol = checkPublicKeyPolicy(tsaCert);
    const DigestPolicyKind tsaDigPol = checkDigestPolicy(tsaDigNid, algReject);
    const DigestPolicyKind tsaSigPol =
        (tsaDigPol == DigestPolicyKind::Allowed || tsaDigPol == DigestPolicyKind::WeakSha1)
            ? checkSigAlgPolicy(tsaSigNid, algReject)
            : DigestPolicyKind::Unsupported;
    if (tsaKeyPol.kind != KeyPolicyKind::Allowed ||
        (tsaDigPol != DigestPolicyKind::Allowed && tsaDigPol != DigestPolicyKind::WeakSha1) ||
        (tsaSigPol != DigestPolicyKind::Allowed && tsaSigPol != DigestPolicyKind::WeakSha1)) {
        sk_X509_pop_free(tsCerts, X509_free);
        CMS_ContentInfo_free(tsCms);
        out.status = TimestampStatus::UnsupportedAlgorithm;
        out.detail = (tsaKeyPol.kind != KeyPolicyKind::Allowed) ? tsaKeyPol.rejectReason : algReject;
        return out;
    }

    BIO* tstBio = BIO_new(BIO_s_mem());
    if (tstBio == nullptr) {
        sk_X509_pop_free(tsCerts, X509_free);
        CMS_ContentInfo_free(tsCms);
        out.status = TimestampStatus::Malformed;
        return out;
    }

    const int tsVerifyOk = CMS_verify(tsCms, nullptr, nullptr, nullptr, tstBio,
                                      CMS_BINARY | CMS_NO_SIGNER_CERT_VERIFY);
    ERR_clear_error();
    if (tsVerifyOk != 1) {
        BIO_free(tstBio);
        sk_X509_pop_free(tsCerts, X509_free);
        CMS_ContentInfo_free(tsCms);
        out.status = TimestampStatus::InvalidSignature;
        out.detail = "TSA CMS signature verification failed";
        return out;
    }

    char* tstPtr = nullptr;
    const long tstLen = BIO_get_mem_data(tstBio, &tstPtr);
    if (tstPtr == nullptr || tstLen <= 0 || static_cast<size_t>(tstLen) > kMaxCmsBlobBytes) {
        BIO_free(tstBio);
        sk_X509_pop_free(tsCerts, X509_free);
        CMS_ContentInfo_free(tsCms);
        out.status = TimestampStatus::Malformed;
        out.detail = "Empty or oversized TSTInfo";
        return out;
    }

    const auto* tstBytes = reinterpret_cast<const uint8_t*>(tstPtr);
    if (!scanDerBounds(tstBytes, static_cast<size_t>(tstLen)).ok()) {
        BIO_free(tstBio);
        sk_X509_pop_free(tsCerts, X509_free);
        CMS_ContentInfo_free(tsCms);
        out.status = TimestampStatus::Malformed;
        out.detail = "TSTInfo DER bounds failed";
        return out;
    }

    const unsigned char* tp = tstBytes;
    TS_TST_INFO* tstInfo = d2i_TS_TST_INFO(nullptr, &tp, tstLen);
    if (tstInfo == nullptr || tp != tstBytes + tstLen) {
        if (tstInfo != nullptr) TS_TST_INFO_free(tstInfo);
        ERR_clear_error();
        BIO_free(tstBio);
        sk_X509_pop_free(tsCerts, X509_free);
        CMS_ContentInfo_free(tsCms);
        out.status = TimestampStatus::Malformed;
        out.detail = "Failed to parse TS_TST_INFO";
        return out;
    }

    // Verify message imprint == hash(SignerInfo.signature).
    TS_MSG_IMPRINT* imprint = TS_TST_INFO_get_msg_imprint(tstInfo);
    const ASN1_OCTET_STRING* sigOctet = CMS_SignerInfo_get0_signature(si);
    const X509_ALGOR* impAlg = (imprint != nullptr) ? TS_MSG_IMPRINT_get_algo(imprint) : nullptr;
    const ASN1_OCTET_STRING* impDigest = (imprint != nullptr) ? TS_MSG_IMPRINT_get_msg(imprint) : nullptr;
    const int impNid = (impAlg != nullptr && impAlg->algorithm != nullptr) ? OBJ_obj2nid(impAlg->algorithm) : NID_undef;

    std::string impReject;
    const DigestPolicyKind impDigPol = checkDigestPolicy(impNid, impReject);
    if (impDigPol != DigestPolicyKind::Allowed && impDigPol != DigestPolicyKind::WeakSha1) {
        TS_TST_INFO_free(tstInfo);
        BIO_free(tstBio);
        sk_X509_pop_free(tsCerts, X509_free);
        CMS_ContentInfo_free(tsCms);
        out.status = TimestampStatus::UnsupportedAlgorithm;
        out.detail = "Timestamp imprint " + impReject;
        return out;
    }

    const EVP_MD* impMd = EVP_get_digestbynid(impNid);
    if (impMd == nullptr || sigOctet == nullptr || sigOctet->data == nullptr || sigOctet->length <= 0 ||
        impDigest == nullptr || impDigest->data == nullptr || impDigest->length <= 0) {
        TS_TST_INFO_free(tstInfo);
        BIO_free(tstBio);
        sk_X509_pop_free(tsCerts, X509_free);
        CMS_ContentInfo_free(tsCms);
        out.status = TimestampStatus::Malformed;
        out.detail = "Missing timestamp imprint or signature value";
        return out;
    }

    unsigned char computed[EVP_MAX_MD_SIZE]{};
    unsigned int computedLen = 0;
    const int digOk = EVP_Digest(sigOctet->data, static_cast<size_t>(sigOctet->length),
                                 computed, &computedLen, impMd, nullptr);
    if (digOk != 1 || static_cast<int>(computedLen) != impDigest->length ||
        CRYPTO_memcmp(computed, impDigest->data, computedLen) != 0) {
        TS_TST_INFO_free(tstInfo);
        BIO_free(tstBio);
        sk_X509_pop_free(tsCerts, X509_free);
        CMS_ContentInfo_free(tsCms);
        out.status = TimestampStatus::ImprintMismatch;
        out.detail = "Timestamp imprint does not match signature value";
        return out;
    }

    const ASN1_GENERALIZEDTIME* genTime = TS_TST_INFO_get_time(tstInfo);
    if (!asn1TimeToUnixAndIso(genTime, out.tsUnix, out.tsIso)) {
        TS_TST_INFO_free(tstInfo);
        BIO_free(tstBio);
        sk_X509_pop_free(tsCerts, X509_free);
        CMS_ContentInfo_free(tsCms);
        out.status = TimestampStatus::Malformed;
        out.detail = "Invalid timestamp genTime";
        return out;
    }

    // Verify TSA certificate chain with X509_PURPOSE_TIMESTAMP_SIGN and depth <= kMaxCertChainDepth.
    bool tsaTrusted = false;
    if (tsaCert != nullptr && store != nullptr) {
        X509_STORE_CTX* ctx = X509_STORE_CTX_new();
        if (ctx != nullptr && X509_STORE_CTX_init(ctx, store, tsaCert, tsCerts) == 1) {
            X509_VERIFY_PARAM* param = X509_STORE_CTX_get0_param(ctx);
            X509_VERIFY_PARAM_set_purpose(param, X509_PURPOSE_TIMESTAMP_SIGN);
            X509_VERIFY_PARAM_set_depth(param, static_cast<int>(kMaxCertChainDepth));
            X509_VERIFY_PARAM_set_auth_level(param, kVerifierCertAuthLevel);
            X509_VERIFY_PARAM_set_time(param, static_cast<time_t>(out.tsUnix));
            if (X509_verify_cert(ctx) == 1) {
                tsaTrusted = true;
            } else {
                const int err = X509_STORE_CTX_get_error(ctx);
                out.detail = std::string("TSA cert untrusted: ") + X509_verify_cert_error_string(err);
            }
        }
        X509_STORE_CTX_free(ctx);
    } else {
        out.detail = "No CA store available to verify TSA certificate";
    }

    TS_TST_INFO_free(tstInfo);
    BIO_free(tstBio);
    sk_X509_pop_free(tsCerts, X509_free);
    CMS_ContentInfo_free(tsCms);

    out.status = tsaTrusted ? TimestampStatus::VerifiedTrusted : TimestampStatus::VerifiedUntrusted;
    return out;
}

}  // namespace

std::string verifierOpenSslVersionString() {
    const char* v = OpenSSL_version(OPENSSL_VERSION);
    return (v != nullptr) ? std::string(v) : std::string("unknown");
}

std::string verifierDefaultCaFilePath() {
    const char* p = X509_get_default_cert_file();
    return (p != nullptr) ? std::string(p) : std::string{};
}

bool warmupOpenSslForSandbox() {
    // Pin UTC timezone and initialize glibc timezone state BEFORE Landlock/seccomp so
    // OpenSSL's internal OPENSSL_gmtime() / gmtime_r() never calls openat("/etc/localtime").
    setenv("TZ", "UTC", 1);
    tzset();
    {
        const time_t epoch = 0;
        struct tm tmBuf{};
        gmtime_r(&epoch, &tmBuf);
    }

    if (OPENSSL_init_crypto(OPENSSL_INIT_NO_LOAD_CONFIG |
                            OPENSSL_INIT_ADD_ALL_CIPHERS |
                            OPENSSL_INIT_ADD_ALL_DIGESTS |
                            OPENSSL_INIT_LOAD_CRYPTO_STRINGS,
                            nullptr) != 1) {
        return false;
    }

    // Explicitly load and keep the default provider initialized before the sandbox locks out dlopen/openat.
    // Unload cleanly on process exit via RAII so LeakSanitizer reports zero leaks in single-process suites.
    struct DefaultProviderGuard {
        OSSL_PROVIDER* prov = nullptr;
        ~DefaultProviderGuard() {
            if (prov != nullptr) {
                OSSL_PROVIDER_unload(prov);
            }
        }
    };
    static DefaultProviderGuard defaultProvider;
    if (defaultProvider.prov == nullptr) {
        defaultProvider.prov = OSSL_PROVIDER_load(nullptr, "default");
        if (defaultProvider.prov == nullptr) {
            return false;
        }
    }

    for (const char* mdName : {"SHA1", "SHA256", "SHA384", "SHA512"}) {
        EVP_MD* md = EVP_MD_fetch(nullptr, mdName, nullptr);
        if (md == nullptr) return false;
        EVP_MD_free(md);
    }
    for (const char* kmName : {"RSA", "RSA-PSS", "EC"}) {
        EVP_KEYMGMT* km = EVP_KEYMGMT_fetch(nullptr, kmName, nullptr);
        if (km == nullptr) return false;
        EVP_KEYMGMT_free(km);
    }
    for (const char* sigName : {"RSA", "ECDSA"}) {
        EVP_SIGNATURE* sig = EVP_SIGNATURE_fetch(nullptr, sigName, nullptr);
        if (sig == nullptr) return false;
        EVP_SIGNATURE_free(sig);
    }

    unsigned char seed[32]{};
    if (RAND_bytes(seed, sizeof(seed)) != 1) {
        return false;
    }

    // Touch X.509, CMS, and TS object tables so any lazy initialization occurs before Landlock/seccomp.
    X509_STORE* st = X509_STORE_new();
    if (st == nullptr) return false;
    X509_STORE_free(st);

    CMS_ContentInfo* cms = CMS_ContentInfo_new();
    if (cms == nullptr) return false;
    CMS_ContentInfo_free(cms);

    TS_TST_INFO* tst = TS_TST_INFO_new();
    if (tst == nullptr) return false;
    TS_TST_INFO_free(tst);

    ASN1_OBJECT* tsOid = OBJ_txt2obj("1.2.840.113549.1.9.16.2.14", 1);
    if (tsOid == nullptr) return false;
    ASN1_OBJECT_free(tsOid);

    ERR_clear_error();
    return true;
}

VerifierResponse verifyCmsRequest(const VerifierRequest& request,
                                  const std::vector<uint8_t>& caBundlePemBytes) {
    VerifierResponse resp{};
    resp.errorCode = VerifierErrorCode::Ok;
    resp.derBoundsStatus = DerBoundsStatus::Valid;
    resp.integrity = IntegrityStatus::MalformedCms;
    resp.trust = SignerTrustStatus::NotEvaluated;
    resp.trustReason = TrustFailureReason::NotEvaluated;
    resp.revocation = RevocationStatus::NotCheckedOffline;
    resp.evalTimeBasis = EvalTimeBasis::CurrentSystemTime;
    resp.signingTimeKind = SigningTimeKind::None;
    resp.timestampStatus = TimestampStatus::None;
    resp.warningFlags = kVerifierWarnOfflineNoRevocation;

    // 1. Pre-parse DER bounds check BEFORE OpenSSL ever touches untrusted bytes.
    if (request.cmsBytes.empty() || request.cmsBytes.size() > kMaxCmsBlobBytes) {
        resp.errorCode = VerifierErrorCode::CmsSizeOutOfRange;
        resp.derBoundsStatus = request.cmsBytes.empty() ? DerBoundsStatus::EmptyInput : DerBoundsStatus::ExceedsMaxBytes;
        resp.diagnosticDetail = "CMS payload size outside [1, 256 KiB]";
        return resp;
    }

    const DerBoundsResult derRes = scanDerBounds(request.cmsBytes.data(), request.cmsBytes.size());
    resp.derBoundsStatus = derRes.status;
    if (!derRes.ok()) {
        resp.integrity = mapDerBoundsToIntegrity(derRes.status);
        if (resp.integrity == IntegrityStatus::UnsupportedEncoding) {
            resp.errorCode = VerifierErrorCode::UnsupportedEncoding;
            resp.diagnosticDetail =
                std::string("Unsupported non-DER (BER) encoding: ") + derBoundsStatusName(derRes.status);
        } else {
            resp.errorCode = VerifierErrorCode::DerBoundsRejected;
            resp.diagnosticDetail = std::string("DER pre-parse rejected: ") + derBoundsStatusName(derRes.status);
        }
        return resp;
    }

    // 2. Parse CMS ContentInfo and enforce strict structure caps.
    const unsigned char* p = request.cmsBytes.data();
    CMS_ContentInfo* cms = d2i_CMS_ContentInfo(nullptr, &p, static_cast<long>(request.cmsBytes.size()));
    if (cms == nullptr || p != request.cmsBytes.data() + request.cmsBytes.size()) {
        if (cms != nullptr) CMS_ContentInfo_free(cms);
        ERR_clear_error();
        resp.integrity = IntegrityStatus::MalformedCms;
        resp.diagnosticDetail = "OpenSSL failed to parse CMS ContentInfo";
        return resp;
    }

    if (OBJ_obj2nid(CMS_get0_type(cms)) != NID_pkcs7_signed) {
        CMS_ContentInfo_free(cms);
        resp.integrity = IntegrityStatus::MalformedCms;
        resp.diagnosticDetail = "CMS ContentInfo is not SignedData";
        return resp;
    }

    STACK_OF(X509)* certs = CMS_get1_certs(cms);
    const int certCount = (certs != nullptr) ? sk_X509_num(certs) : 0;
    STACK_OF(CMS_SignerInfo)* sis = CMS_get0_SignerInfos(cms);
    const int siCount = (sis != nullptr) ? sk_CMS_SignerInfo_num(sis) : 0;

    if (certCount > kMaxEmbeddedCerts) {
        sk_X509_pop_free(certs, X509_free);
        CMS_ContentInfo_free(cms);
        resp.integrity = IntegrityStatus::MalformedCms;
        resp.diagnosticDetail = "CMS certificate count exceeds cap";
        return resp;
    }
    if (siCount != 1) {
        sk_X509_pop_free(certs, X509_free);
        CMS_ContentInfo_free(cms);
        resp.errorCode = VerifierErrorCode::InvalidSignerInfoCount;
        resp.integrity = IntegrityStatus::MalformedCms;
        resp.diagnosticDetail = "CMS SignedData must contain exactly 1 SignerInfo (found " +
                                std::to_string(siCount) + ")";
        return resp;
    }

    // Bind embedded certificates to SignerInfos (never touches document bytes).
    CMS_set1_signers_certs(cms, certs, 0);
    CMS_SignerInfo* si = sk_CMS_SignerInfo_value(sis, 0);
    X509* signerCert = nullptr;
    X509_ALGOR* digAlg = nullptr;
    X509_ALGOR* sigAlg = nullptr;
    CMS_SignerInfo_get0_algs(si, nullptr, &signerCert, &digAlg, &sigAlg);

    if (signerCert == nullptr || digAlg == nullptr || digAlg->algorithm == nullptr) {
        sk_X509_pop_free(certs, X509_free);
        CMS_ContentInfo_free(cms);
        resp.integrity = IntegrityStatus::MalformedCms;
        resp.diagnosticDetail = "Signer certificate or digest algorithm missing from CMS";
        return resp;
    }

    // 3. Populate signer certificate metadata (raw, capped at 1 KiB).
    resp.signerSubject = x509NameToOneline(X509_get_subject_name(signerCert));
    resp.signerIssuer = x509NameToOneline(X509_get_issuer_name(signerCert));
    resp.signerSerialHex = asn1IntegerToHex(X509_get0_serialNumber(signerCert));
    {
        int64_t dummy = 0;
        asn1TimeToUnixAndIso(X509_get0_notBefore(signerCert), dummy, resp.signerNotBeforeIso);
        asn1TimeToUnixAndIso(X509_get0_notAfter(signerCert), dummy, resp.signerNotAfterIso);
    }
    resp.signerFingerprintSha256Hex = certFingerprintSha256(signerCert);

    const int digNid = OBJ_obj2nid(digAlg->algorithm);
    const int sigNid = (sigAlg != nullptr && sigAlg->algorithm != nullptr) ? OBJ_obj2nid(sigAlg->algorithm) : NID_undef;
    resp.digestAlgorithm = capString(digestNidLabel(digNid));
    {
        const char* sigSn = OBJ_nid2sn(sigNid);
        resp.signatureAlgorithm = capString(sigSn ? std::string(sigSn) : std::string("unknown"));
    }

    const KeyPolicyResult keyPolicy = checkPublicKeyPolicy(signerCert);
    resp.signerKeyBits = keyPolicy.bits;
    resp.signerKeyAlgorithm = capString(keyPolicy.algorithmLabel);

    // 4. Refuse legacy detached CMS without signedAttrs (never receives document bytes).
    if (CMS_signed_get_attr_count(si) <= 0) {
        sk_X509_pop_free(certs, X509_free);
        CMS_ContentInfo_free(cms);
        resp.errorCode = VerifierErrorCode::UnsupportedLegacyCms;
        resp.integrity = IntegrityStatus::UnsupportedLegacyCms;
        resp.warningFlags |= kVerifierWarnUnsupportedLegacyNoSignedAttrs;
        resp.diagnosticDetail = "Unsupported legacy detached CMS without signedAttrs";
        return resp;
    }

    // Record claimed signingTime signed attribute if present (NEVER used to excuse expiry).
    {
        const void* stData = CMS_signed_get0_data_by_OBJ(
            si, OBJ_nid2obj(NID_pkcs9_signingTime), -3, V_ASN1_UTCTIME);
        if (stData == nullptr) {
            stData = CMS_signed_get0_data_by_OBJ(
                si, OBJ_nid2obj(NID_pkcs9_signingTime), -3, V_ASN1_GENERALIZEDTIME);
        }
        if (stData != nullptr) {
            int64_t claimedUnix = 0;
            asn1TimeToUnixAndIso(static_cast<const ASN1_TIME*>(stData), claimedUnix, resp.claimedSigningTimeIso);
        }
    }

    // 5. Algorithm policy enforcement:
    //    - MD5: unverifiable (UI does not compute MD5 digests -> WeakAlgorithm / CannotVerify).
    //    - Unsupported digest/sig/key (e.g. ECDSA P-521, DSA): UnsupportedAlgorithm / CannotVerify.
    //    - Weak key (e.g. RSA-1024): verify digest and signature first; if intact -> WeakKey (amber),
    //      otherwise -> InvalidDigest / InvalidContentType (red Invalid).
    //    - SHA-1: verify digest and signature; if intact -> WeakSha1 (amber).
    std::string digRejectReason;
    std::string sigRejectReason;
    const DigestPolicyKind digPol = checkDigestPolicy(digNid, digRejectReason);
    const DigestPolicyKind sigPol = checkSigAlgPolicy(sigNid, sigRejectReason);
    const bool weakSha1 = (digPol == DigestPolicyKind::WeakSha1 || sigPol == DigestPolicyKind::WeakSha1);

    if (weakSha1) {
        resp.warningFlags |= kVerifierWarnWeakSha1;
    }

    // 6. Verify signed content-type attribute (must equal id-data), messageDigest against
    //    caller-computed digest, and cryptographic signature over signedAttrs.
    if (digPol == DigestPolicyKind::WeakMd5 || sigPol == DigestPolicyKind::WeakMd5) {
        resp.integrity = IntegrityStatus::WeakAlgorithm;
        resp.warningFlags |= kVerifierWarnWeakAlgorithm;
        resp.diagnosticDetail = capString(!digRejectReason.empty() ? digRejectReason : sigRejectReason);
    } else if (digPol == DigestPolicyKind::Unsupported) {
        resp.integrity = IntegrityStatus::UnsupportedAlgorithm;
        resp.diagnosticDetail = capString(digRejectReason);
    } else if (sigPol == DigestPolicyKind::Unsupported) {
        resp.integrity = IntegrityStatus::UnsupportedAlgorithm;
        resp.diagnosticDetail = capString(sigRejectReason);
    } else if (keyPolicy.kind == KeyPolicyKind::Unsupported) {
        resp.integrity = IntegrityStatus::UnsupportedAlgorithm;
        resp.diagnosticDetail = capString(keyPolicy.rejectReason);
    } else {
        const auto* ctAttr = static_cast<const ASN1_OBJECT*>(
            CMS_signed_get0_data_by_OBJ(si, OBJ_nid2obj(NID_pkcs9_contentType), -3, V_ASN1_OBJECT));
        const ASN1_OBJECT* eContentType = CMS_get0_eContentType(cms);
        const bool contentTypePresent = (ctAttr != nullptr);
        const bool contentTypeIsIdData =
            contentTypePresent &&
            (OBJ_obj2nid(ctAttr) == NID_pkcs7_data) &&
            (eContentType == nullptr || OBJ_cmp(ctAttr, eContentType) == 0);

        if (!contentTypePresent) {
            resp.integrity = IntegrityStatus::InvalidContentType;
            resp.diagnosticDetail = "Missing signed content-type attribute";
        } else if (!contentTypeIsIdData) {
            resp.integrity = IntegrityStatus::InvalidContentType;
            resp.diagnosticDetail = "Signed content-type attribute is not id-data";
        } else {
            const auto* mdAttr = static_cast<const ASN1_OCTET_STRING*>(
                CMS_signed_get0_data_by_OBJ(si, OBJ_nid2obj(NID_pkcs9_messageDigest), -3, V_ASN1_OCTET_STRING));
            if (mdAttr == nullptr || mdAttr->data == nullptr || mdAttr->length <= 0) {
                resp.integrity = IntegrityStatus::MalformedCms;
                resp.diagnosticDetail = "Missing or malformed messageDigest signed attribute";
            } else {
                const std::vector<uint8_t>* expectedDigest = nullptr;
                switch (digNid) {
                    case NID_sha1: expectedDigest = &request.sha1; break;
                    case NID_sha256: expectedDigest = &request.sha256; break;
                    case NID_sha384: expectedDigest = &request.sha384; break;
                    case NID_sha512: expectedDigest = &request.sha512; break;
                    default: break;
                }

                const bool digestMatches =
                    (expectedDigest != nullptr &&
                     !expectedDigest->empty() &&
                     static_cast<size_t>(mdAttr->length) == expectedDigest->size() &&
                     CRYPTO_memcmp(mdAttr->data, expectedDigest->data(), expectedDigest->size()) == 0);

                const int sigVerifyOk = CMS_SignerInfo_verify(si);
                ERR_clear_error();

                if (!digestMatches) {
                    resp.integrity = IntegrityStatus::InvalidDigest;
                    resp.diagnosticDetail = "messageDigest signed attribute does not match document digest";
                } else if (sigVerifyOk != 1) {
                    resp.integrity = IntegrityStatus::InvalidDigest;
                    resp.diagnosticDetail = "CMS SignerInfo cryptographic signature verification failed";
                } else if (keyPolicy.kind == KeyPolicyKind::WeakKey) {
                    resp.integrity = IntegrityStatus::WeakKey;
                    resp.warningFlags |= kVerifierWarnWeakKey;
                    resp.diagnosticDetail = capString(keyPolicy.rejectReason);
                } else {
                    resp.integrity = weakSha1 ? IntegrityStatus::WeakSha1 : IntegrityStatus::Intact;
                }
            }
        }
    }

    // 7. Build CA store purely from the in-memory PEM bytes passed via SCM_RIGHTS descriptor.
    int caCount = 0;
    X509_STORE* store = buildStoreFromPemBytes(caBundlePemBytes, caCount);

    // 8. Verify RFC 3161 timestamp token (if present) BEFORE evaluating signer certificate validity.
    const TimestampVerifyOutcome tsOut = verifyRfc3161Timestamp(si, store);
    resp.timestampStatus = tsOut.status;
    resp.timestampUnix = tsOut.tsUnix;
    resp.timestampTimeIso = capString(tsOut.tsIso);

    int64_t evalTimeToUse = request.hasEvalTime ? request.evalTimeUnix : static_cast<int64_t>(std::time(nullptr));
    if (tsOut.status == TimestampStatus::VerifiedTrusted) {
        resp.evalTimeBasis = EvalTimeBasis::VerifiedTimestamp;
        resp.signingTimeKind = SigningTimeKind::VerifiedTimestamp;
        evalTimeToUse = tsOut.tsUnix;
    } else {
        resp.evalTimeBasis = EvalTimeBasis::CurrentSystemTime;
        if (tsOut.status == TimestampStatus::VerifiedUntrusted) {
            resp.signingTimeKind = SigningTimeKind::UntrustedTimestamp;
            resp.warningFlags |= kVerifierWarnTimestampUntrusted;
        } else if (tsOut.status != TimestampStatus::None) {
            resp.signingTimeKind = !resp.claimedSigningTimeIso.empty()
                                       ? SigningTimeKind::ClaimedTimeOnly
                                       : SigningTimeKind::None;
            resp.warningFlags |= kVerifierWarnTimestampInvalid;
        } else if (!resp.claimedSigningTimeIso.empty()) {
            resp.signingTimeKind = SigningTimeKind::ClaimedTimeOnly;
            resp.warningFlags |= kVerifierWarnClaimedTimeIgnored;
        } else {
            resp.signingTimeKind = SigningTimeKind::None;
        }
    }
    resp.evaluatedAtUnix = evalTimeToUse;

    // 9. Verify signer certificate chain (depth <= 10, no revocation checking) + signing KeyUsage/EKU.
    const bool kuAndPurposeOk = checkSignerKeyUsageAndPurpose(signerCert);
    if (store == nullptr) {
        if (X509_check_issued(signerCert, signerCert) == X509_V_OK) {
            resp.trust = SignerTrustStatus::SelfSigned;
            resp.trustReason = TrustFailureReason::SelfSigned;
        } else {
            resp.trust = SignerTrustStatus::UnknownIssuer;
            resp.trustReason = TrustFailureReason::NoCaStore;
        }
    } else {
        X509_STORE_CTX* ctx = X509_STORE_CTX_new();
        if (ctx != nullptr && X509_STORE_CTX_init(ctx, store, signerCert, certs) == 1) {
            X509_VERIFY_PARAM* param = X509_STORE_CTX_get0_param(ctx);
            X509_VERIFY_PARAM_set_depth(param, static_cast<int>(kMaxCertChainDepth));
            X509_VERIFY_PARAM_set_auth_level(param, kVerifierCertAuthLevel);
            X509_VERIFY_PARAM_set_time(param, static_cast<time_t>(evalTimeToUse));

            const int verifyRc = X509_verify_cert(ctx);
            if (verifyRc == 1) {
                if (!kuAndPurposeOk) {
                    resp.trust = SignerTrustStatus::InvalidKeyUsage;
                    resp.trustReason = TrustFailureReason::WrongKeyUsage;
                    if (resp.diagnosticDetail.empty()) {
                        resp.diagnosticDetail = "Signer certificate lacks signing KeyUsage or ExtendedKeyUsage";
                    }
                } else {
                    resp.trust = SignerTrustStatus::TrustedSystemRoot;
                    resp.trustReason = TrustFailureReason::Trusted;
                }
            } else {
                const int err = X509_STORE_CTX_get_error(ctx);
                mapCertVerifyError(err, resp.trust, resp.trustReason);
                if (resp.diagnosticDetail.empty()) {
                    resp.diagnosticDetail = capString(X509_verify_cert_error_string(err));
                }
            }
        } else {
            resp.trust = SignerTrustStatus::ChainError;
            resp.trustReason = TrustFailureReason::ChainError;
        }
        X509_STORE_CTX_free(ctx);
    }

    if (store != nullptr) {
        X509_STORE_free(store);
    }
    sk_X509_pop_free(certs, X509_free);
    CMS_ContentInfo_free(cms);
    ERR_clear_error();
    return resp;
}

}  // namespace pdf::sig

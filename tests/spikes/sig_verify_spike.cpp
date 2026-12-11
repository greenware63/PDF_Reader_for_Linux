// T56 Signature Verification Spike (not part of product build or CTest).
// Evaluates PDFium signature APIs (chromium/8100), OpenSSL 3 CMS verification,
// pre-parse DER bounds, hostile ASN.1/CMS inputs, and Linux Landlock/seccomp feasibility.

#include "fpdf_signature.h"
#include "fpdfview.h"

#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/cms.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/objects.h>
#include <openssl/pem.h>
#include <openssl/ts.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#ifdef __linux__
#include <cerrno>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#if __has_include(<linux/landlock.h>)
#include <linux/landlock.h>
#define SPIKE_HAS_LANDLOCK 1
#endif
#endif

namespace {

constexpr size_t kMaxCmsBytes = 256 * 1024;
constexpr int kMaxAsn1Depth = 32;
constexpr int kMaxCerts = 32;
constexpr int kMaxSignerInfos = 4;
constexpr int kMinRsaBits = 2048;

struct DerBoundsResult {
    bool ok{false};
    int maxDepth{0};
    std::string error;
};

// Pre-parse DER scanner run BEFORE OpenSSL ever touches untrusted bytes.
bool scanDerNode(const uint8_t* data, size_t len, size_t& pos, int depth, int& maxDepth, std::string& err) {
    if (depth > kMaxAsn1Depth) {
        err = "ASN.1 nesting depth exceeded limit (" + std::to_string(kMaxAsn1Depth) + ")";
        return false;
    }
    if (depth > maxDepth) {
        maxDepth = depth;
    }
    if (pos >= len) {
        err = "Truncated ASN.1 tag";
        return false;
    }
    const uint8_t tag = data[pos++];
    if ((tag & 0x1F) == 0x1F) {
        // High-tag-number form
        int count = 0;
        while (pos < len) {
            uint8_t b = data[pos++];
            if (++count > 4) {
                err = "Overlong ASN.1 tag";
                return false;
            }
            if ((b & 0x80) == 0) break;
        }
    }
    if (pos >= len) {
        err = "Truncated ASN.1 length";
        return false;
    }
    const uint8_t firstLen = data[pos++];
    size_t elemLen = 0;
    bool indefinite = false;
    if (firstLen == 0x80) {
        // BER indefinite length (allowed in some CMS wrappers, must be constructed)
        if ((tag & 0x20) == 0) {
            err = "Indefinite length on primitive ASN.1 tag";
            return false;
        }
        indefinite = true;
    } else if (firstLen < 0x80) {
        elemLen = firstLen;
    } else {
        const size_t nbytes = firstLen & 0x7F;
        if (nbytes > 4 || pos + nbytes > len) {
            err = "Invalid or truncated ASN.1 length bytes";
            return false;
        }
        for (size_t i = 0; i < nbytes; ++i) {
            elemLen = (elemLen << 8) | data[pos++];
        }
    }

    if (indefinite) {
        while (pos + 2 <= len) {
            if (data[pos] == 0x00 && data[pos + 1] == 0x00) {
                pos += 2;
                return true;
            }
            if (!scanDerNode(data, len, pos, depth + 1, maxDepth, err)) {
                return false;
            }
        }
        err = "Unterminated indefinite-length ASN.1 element";
        return false;
    }

    if (elemLen > len - pos) {
        err = "ASN.1 element length exceeds buffer";
        return false;
    }
    const size_t endPos = pos + elemLen;
    if ((tag & 0x20) != 0) {
        // Constructed
        while (pos < endPos) {
            if (!scanDerNode(data, endPos, pos, depth + 1, maxDepth, err)) {
                return false;
            }
        }
    } else {
        pos = endPos;
    }
    return true;
}

DerBoundsResult checkDerBounds(const uint8_t* data, size_t len) {
    DerBoundsResult res;
    if (len == 0) {
        res.error = "Empty CMS blob";
        return res;
    }
    if (len > kMaxCmsBytes) {
        res.error = "CMS blob exceeds size cap (" + std::to_string(len) + " > " + std::to_string(kMaxCmsBytes) + ")";
        return res;
    }
    size_t pos = 0;
    if (!scanDerNode(data, len, pos, 1, res.maxDepth, res.error)) {
        return res;
    }
    res.ok = true;
    return res;
}

std::string utf16leToAsciiLossy(const std::vector<uint8_t>& buf) {
    std::string out;
    for (size_t i = 0; i + 1 < buf.size(); i += 2) {
        uint16_t ch = static_cast<uint16_t>(
            static_cast<unsigned>(buf[i]) | (static_cast<unsigned>(buf[i + 1]) << 8));
        if (ch == 0) break;
        out.push_back((ch >= 0x20 && ch < 0x7F) ? static_cast<char>(ch) : '?');
    }
    return out;
}

bool decodeHexString(const uint8_t* data, size_t len, std::vector<uint8_t>& out) {
    if (len < 2 || data[0] != '<' || data[len - 1] != '>') {
        return false;
    }
    std::vector<uint8_t> nibbles;
    nibbles.reserve(len - 2);
    for (size_t i = 1; i + 1 < len; ++i) {
        uint8_t c = data[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c >= '0' && c <= '9') nibbles.push_back(static_cast<uint8_t>(c - '0'));
        else if (c >= 'a' && c <= 'f') nibbles.push_back(static_cast<uint8_t>(10 + c - 'a'));
        else if (c >= 'A' && c <= 'F') nibbles.push_back(static_cast<uint8_t>(10 + c - 'A'));
        else return false;
    }
    if (nibbles.size() % 2 != 0) nibbles.push_back(0);
    out.resize(nibbles.size() / 2);
    for (size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<uint8_t>((nibbles[2 * i] << 4) | nibbles[2 * i + 1]);
    }
    return true;
}

std::string x509NameToString(X509_NAME* name) {
    if (!name) return "";
    BIO* bio = BIO_new(BIO_s_mem());
    X509_NAME_print_ex(bio, name, 0, XN_FLAG_ONELINE);
    char* ptr = nullptr;
    long len = BIO_get_mem_data(bio, &ptr);
    std::string s(ptr ? ptr : "", len > 0 ? static_cast<size_t>(len) : 0);
    BIO_free(bio);
    return s;
}

std::string checkAlgorithmPolicy(CMS_SignerInfo* si, X509* signerCert, bool& weakSha1) {
    weakSha1 = false;
    X509_ALGOR* digAlg = nullptr;
    X509_ALGOR* sigAlg = nullptr;
    CMS_SignerInfo_get0_algs(si, nullptr, nullptr, &digAlg, &sigAlg);
    if (!digAlg || !digAlg->algorithm) {
        return "MISSING_DIGEST_ALG";
    }
    const int digNid = OBJ_obj2nid(digAlg->algorithm);
    if (digNid == NID_md5) {
        return "REJECTED_MD5";
    }
    if (digNid == NID_sha1) {
        weakSha1 = true;
    } else if (digNid != NID_sha256 && digNid != NID_sha384 && digNid != NID_sha512) {
        return std::string("UNSUPPORTED_DIGEST_") + OBJ_nid2sn(digNid);
    }

    if (signerCert) {
        EVP_PKEY* pkey = X509_get0_pubkey(signerCert);
        if (!pkey) return "MISSING_PUBKEY";
        const int baseId = EVP_PKEY_get_base_id(pkey);
        const int bits = EVP_PKEY_get_bits(pkey);
        if (baseId == EVP_PKEY_RSA || baseId == EVP_PKEY_RSA_PSS) {
            if (bits < kMinRsaBits) {
                return "REJECTED_RSA_BITS_" + std::to_string(bits);
            }
        } else if (baseId == EVP_PKEY_EC) {
            if (bits != 256 && bits != 384) {
                return "REJECTED_EC_BITS_" + std::to_string(bits);
            }
        } else {
            return std::string("UNSUPPORTED_KEY_") + OBJ_nid2sn(baseId);
        }
    }
    return "OK";
}

std::string checkRfc3161Timestamp(CMS_SignerInfo* si, X509_STORE* store) {
    ASN1_OBJECT* tsOid = OBJ_txt2obj("1.2.840.113549.1.9.16.2.14", 1);
    int idx = CMS_unsigned_get_attr_by_OBJ(si, tsOid, -1);
    ASN1_OBJECT_free(tsOid);
    if (idx < 0) return "NONE";

    X509_ATTRIBUTE* attr = CMS_unsigned_get_attr(si, idx);
    ASN1_TYPE* val = attr ? X509_ATTRIBUTE_get0_type(attr, 0) : nullptr;
    if (!val || val->type != V_ASN1_SEQUENCE || !val->value.sequence) return "MALFORMED_ATTR";

    const unsigned char* p = val->value.sequence->data;
    const long len = val->value.sequence->length;
    if (!checkDerBounds(p, static_cast<size_t>(len)).ok) return "TS_BOUNDS_FAIL";

    CMS_ContentInfo* tsCms = d2i_CMS_ContentInfo(nullptr, &p, len);
    if (!tsCms) return "TS_PARSE_FAIL";

    // Verify timestamp CMS signature against trust store (using signing time/purpose timeStamping)
    BIO* tstBio = BIO_new(BIO_s_mem());
    int tsVerifyOk = CMS_verify(tsCms, nullptr, store, nullptr, tstBio, CMS_BINARY | CMS_NO_SIGNER_CERT_VERIFY);
    std::string status = "TS_INVALID";
    if (tsVerifyOk == 1) {
        char* tstPtr = nullptr;
        long tstLen = BIO_get_mem_data(tstBio, &tstPtr);
        const unsigned char* tp = reinterpret_cast<const unsigned char*>(tstPtr);
        TS_TST_INFO* tstInfo = d2i_TS_TST_INFO(nullptr, &tp, tstLen);
        if (tstInfo) {
            TS_MSG_IMPRINT* imprint = TS_TST_INFO_get_msg_imprint(tstInfo);
            const ASN1_OCTET_STRING* sigOctet = CMS_SignerInfo_get0_signature(si);
            const X509_ALGOR* alg = imprint ? TS_MSG_IMPRINT_get_algo(imprint) : nullptr;
            const ASN1_OCTET_STRING* msgDigest = imprint ? TS_MSG_IMPRINT_get_msg(imprint) : nullptr;
            const EVP_MD* md = (alg && alg->algorithm) ? EVP_get_digestbyobj(alg->algorithm) : nullptr;
            if (md && sigOctet && msgDigest) {
                unsigned char computed[EVP_MAX_MD_SIZE];
                unsigned int computedLen = 0;
                EVP_Digest(sigOctet->data, static_cast<size_t>(sigOctet->length), computed, &computedLen, md, nullptr);
                if (static_cast<int>(computedLen) == msgDigest->length &&
                    std::memcmp(computed, msgDigest->data, computedLen) == 0) {
                    const ASN1_GENERALIZEDTIME* genTime = TS_TST_INFO_get_time(tstInfo);
                    std::string tstr(reinterpret_cast<const char*>(genTime->data), static_cast<size_t>(genTime->length));
                    // Verify TSA certificate chain against trust store (with timeStamping purpose)
                    STACK_OF(X509)* tsSigners = CMS_get0_signers(tsCms);
                    STACK_OF(X509)* tsCerts = CMS_get1_certs(tsCms);
                    X509* tsaCert = (tsSigners && sk_X509_num(tsSigners) > 0) ? sk_X509_value(tsSigners, 0) : nullptr;
                    bool tsaTrusted = false;
                    if (tsaCert && store) {
                        X509_STORE_CTX* ctx = X509_STORE_CTX_new();
                        if (ctx && X509_STORE_CTX_init(ctx, store, tsaCert, tsCerts) == 1) {
                            X509_VERIFY_PARAM* param = X509_STORE_CTX_get0_param(ctx);
                            X509_VERIFY_PARAM_set_purpose(param, X509_PURPOSE_TIMESTAMP_SIGN);
                            tsaTrusted = (X509_verify_cert(ctx) == 1);
                        }
                        X509_STORE_CTX_free(ctx);
                    }
                    sk_X509_free(tsSigners);
                    sk_X509_pop_free(tsCerts, X509_free);
                    status = (tsaTrusted ? "VERIFIED_TRUSTED(" : "VERIFIED_UNTRUSTED(") + tstr + ")";
                } else {
                    status = "TS_IMPRINT_MISMATCH";
                }
            }
            TS_TST_INFO_free(tstInfo);
        }
    }
    BIO_free(tstBio);
    CMS_ContentInfo_free(tsCms);
    return status;
}

X509_STORE* loadStoreFromPem(const std::string& caPath, int preopenedFd = -1) {
    X509_STORE* store = X509_STORE_new();
    if (!store) return nullptr;
    if (preopenedFd >= 0) {
        // Load directly from pre-opened FD (zero filesystem open() syscalls inside sandbox!)
        std::string pem;
        char chunk[16384];
        off_t off = 0;
        for (;;) {
            ssize_t n = pread(preopenedFd, chunk, sizeof(chunk), off);
            if (n <= 0) break;
            pem.append(chunk, static_cast<size_t>(n));
            off += n;
        }
        BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
        if (bio) {
            for (;;) {
                X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
                if (!cert) break;
                X509_STORE_add_cert(store, cert);
                X509_free(cert);
            }
            ERR_clear_error();
            BIO_free(bio);
        }
    } else if (!caPath.empty()) {
        if (X509_STORE_load_file(store, caPath.c_str()) != 1) {
            X509_STORE_free(store);
            return nullptr;
        }
    }
    return store;
}

struct VerifyOutcome {
    std::string integrity;
    std::string trust;
    std::string algo;
    std::string coverage;
    std::string timestamp;
    std::string signer;
};

VerifyOutcome verifyCmsBuffer(const uint8_t* cmsData, size_t cmsLen,
                              const uint8_t* signedBytes, size_t signedLen,
                              X509_STORE* store) {
    VerifyOutcome out;
    out.integrity = "INVALID";
    out.trust = "UNVERIFIED";
    out.algo = "N/A";
    out.timestamp = "NONE";

    auto bounds = checkDerBounds(cmsData, cmsLen);
    if (!bounds.ok) {
        out.integrity = "REJECTED_BOUNDS(" + bounds.error + ")";
        return out;
    }

    const unsigned char* p = cmsData;
    CMS_ContentInfo* cms = d2i_CMS_ContentInfo(nullptr, &p, static_cast<long>(cmsLen));
    if (!cms) {
        out.integrity = "CMS_PARSE_ERROR";
        ERR_clear_error();
        return out;
    }

    STACK_OF(X509)* certs = CMS_get1_certs(cms);
    const int certCount = certs ? sk_X509_num(certs) : 0;
    STACK_OF(CMS_SignerInfo)* sis = CMS_get0_SignerInfos(cms);
    const int siCount = sis ? sk_CMS_SignerInfo_num(sis) : 0;

    if (certCount > kMaxCerts || siCount <= 0 || siCount > kMaxSignerInfos) {
        out.integrity = "REJECTED_COUNTS(certs=" + std::to_string(certCount) + ",si=" + std::to_string(siCount) + ")";
        sk_X509_pop_free(certs, X509_free);
        CMS_ContentInfo_free(cms);
        return out;
    }

    // Stream signed bytes in bounded 64 KiB chunks into memory BIO (demonstrating bounded feed)
    BIO* dataBio = BIO_new(BIO_s_mem());
    constexpr size_t kChunk = 65536;
    for (size_t off = 0; off < signedLen; off += kChunk) {
        const size_t n = std::min(kChunk, signedLen - off);
        BIO_write(dataBio, signedBytes + off, static_cast<int>(n));
    }

    // 1. Cryptographic integrity check (ignoring cert chain first)
    const int integrityOk = CMS_verify(cms, nullptr, nullptr, dataBio, nullptr,
                                       CMS_BINARY | CMS_NO_SIGNER_CERT_VERIFY);
    ERR_clear_error();

    CMS_SignerInfo* si = sk_CMS_SignerInfo_value(sis, 0);
    STACK_OF(X509)* signers = CMS_get0_signers(cms);
    X509* signerCert = (signers && sk_X509_num(signers) > 0) ? sk_X509_value(signers, 0) : nullptr;
    if (signerCert) {
        out.signer = x509NameToString(X509_get_subject_name(signerCert));
    }

    bool weakSha1 = false;
    out.algo = checkAlgorithmPolicy(si, signerCert, weakSha1);
    if (out.algo != "OK") {
        out.integrity = (integrityOk == 1) ? ("CRYPTO_OK_BUT_" + out.algo) : ("INVALID_" + out.algo);
    } else if (integrityOk == 1) {
        out.integrity = weakSha1 ? "VALID_WEAK_SHA1" : "VALID";
    } else {
        out.integrity = "DIGEST_OR_SIG_INVALID";
    }

    // 2. Certificate trust & KeyUsage check (offline only; no CRL/OCSP)
    if (signerCert && store) {
        // Explicit KeyUsage check (must allow digitalSignature or nonRepudiation if KU extension present)
        const uint32_t ku = X509_get_key_usage(signerCert);
        const uint32_t exFlags = X509_get_extension_flags(signerCert);
        const bool kuPresent = (exFlags & EXFLAG_KUSAGE) != 0;
        const bool kuAllowed = !kuPresent || ((ku & (KU_DIGITAL_SIGNATURE | KU_NON_REPUDIATION)) != 0);

        X509_STORE_CTX* ctx = X509_STORE_CTX_new();
        if (ctx && X509_STORE_CTX_init(ctx, store, signerCert, certs) == 1) {
            if (X509_verify_cert(ctx) == 1) {
                out.trust = kuAllowed ? "TRUSTED_OFFLINE" : "INVALID_KEY_USAGE";
            } else {
                const int err = X509_STORE_CTX_get_error(ctx);
                out.trust = std::string("UNTRUSTED(") + X509_verify_cert_error_string(err) + ")";
            }
        }
        X509_STORE_CTX_free(ctx);
    }

    // 3. RFC 3161 Timestamp verification
    out.timestamp = checkRfc3161Timestamp(si, store);

    sk_X509_free(signers);
    sk_X509_pop_free(certs, X509_free);
    BIO_free(dataBio);
    CMS_ContentInfo_free(cms);
    return out;
}

int verifyPdfFile(const std::string& pdfPath, X509_STORE* store) {
    std::ifstream ifs(pdfPath, std::ios::binary);
    if (!ifs) {
        std::cerr << "ERROR: cannot open " << pdfPath << "\n";
        return 1;
    }
    std::vector<uint8_t> fileBytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());

    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(fileBytes.data(), static_cast<int>(fileBytes.size()), nullptr);
    if (!doc) {
        std::cerr << "ERROR: FPDF_LoadMemDocument failed for " << pdfPath << "\n";
        return 1;
    }

    const int count = FPDF_GetSignatureCount(doc);
    std::cout << "FILE=" << std::filesystem::path(pdfPath).filename().string()
              << " sig_count=" << count << " file_bytes=" << fileBytes.size() << "\n";

    struct SigRecord {
        int index = 0;
        std::string subFilter;
        unsigned int docMdp = 0;
        std::string claimedTime;
        std::string reason;
        std::vector<int> br;
        bool brValid = false;
        size_t r1End = 0;
        VerifyOutcome outcome;
        std::string coverage = "FULL_FILE";
    };
    std::vector<SigRecord> records;
    records.reserve(static_cast<size_t>(std::max(0, count)));

    for (int i = 0; i < count; ++i) {
        SigRecord rec;
        rec.index = i;
        FPDF_SIGNATURE sig = FPDF_GetSignatureObject(doc, i);
        unsigned long sfLen = FPDFSignatureObj_GetSubFilter(sig, nullptr, 0);
        rec.subFilter.assign(sfLen > 0 ? sfLen - 1 : 0, '\0');
        if (sfLen > 1) FPDFSignatureObj_GetSubFilter(sig, rec.subFilter.data(), sfLen);

        unsigned long timeLen = FPDFSignatureObj_GetTime(sig, nullptr, 0);
        rec.claimedTime.assign(timeLen > 0 ? timeLen - 1 : 0, '\0');
        if (timeLen > 1) FPDFSignatureObj_GetTime(sig, rec.claimedTime.data(), timeLen);

        unsigned long reasonLen = FPDFSignatureObj_GetReason(sig, nullptr, 0);
        std::vector<uint8_t> reasonBuf(reasonLen);
        if (reasonLen > 0) FPDFSignatureObj_GetReason(sig, reasonBuf.data(), reasonLen);
        rec.reason = utf16leToAsciiLossy(reasonBuf);

        rec.docMdp = FPDFSignatureObj_GetDocMDPPermission(sig);

        unsigned long brCount = FPDFSignatureObj_GetByteRange(sig, nullptr, 0);
        rec.br.resize(brCount);
        if (brCount > 0) FPDFSignatureObj_GetByteRange(sig, rec.br.data(), brCount);

        unsigned long cLen = FPDFSignatureObj_GetContents(sig, nullptr, 0);
        std::vector<uint8_t> contents(cLen);
        if (cLen > 0) FPDFSignatureObj_GetContents(sig, contents.data(), cLen);

        // Strict ByteRange & wrapping validation
        std::string brStatus = "OK";
        std::vector<uint8_t> signedBytes;
        if (rec.br.size() != 4 || rec.br[0] != 0 || rec.br[1] < 0 || rec.br[2] < 0 || rec.br[3] < 0) {
            brStatus = "INVALID_BYTERANGE_SHAPE";
        } else {
            const size_t r0End = static_cast<size_t>(rec.br[0]) + static_cast<size_t>(rec.br[1]);
            const size_t r1Start = static_cast<size_t>(rec.br[2]);
            const size_t r1End = r1Start + static_cast<size_t>(rec.br[3]);
            rec.r1End = r1End;
            if (r0End >= r1Start || r1End > fileBytes.size()) {
                brStatus = "INVALID_BYTERANGE_BOUNDS";
            } else {
                rec.brValid = true;
                // Verify exact gap [r0End, r1Start) is `<hex>` decoding to `contents`
                std::vector<uint8_t> gapDecoded;
                if (!decodeHexString(fileBytes.data() + r0End, r1Start - r0End, gapDecoded) ||
                    gapDecoded != contents) {
                    brStatus = "WRAPPING_GAP_MISMATCH";
                    rec.brValid = false;
                }
                signedBytes.reserve(static_cast<size_t>(rec.br[1]) + static_cast<size_t>(rec.br[3]));
                signedBytes.insert(signedBytes.end(), fileBytes.begin(), fileBytes.begin() + rec.br[1]);
                signedBytes.insert(signedBytes.end(), fileBytes.begin() + rec.br[2], fileBytes.begin() + static_cast<ptrdiff_t>(r1End));
            }
        }

        if (brStatus != "OK") {
            rec.outcome.integrity = brStatus;
            rec.outcome.trust = "REJECTED";
            rec.outcome.algo = "N/A";
            rec.outcome.timestamp = "NONE";
        } else {
            rec.outcome = verifyCmsBuffer(contents.data(), contents.size(),
                                          signedBytes.data(), signedBytes.size(), store);
        }
        records.push_back(std::move(rec));
    }

    // Derive multi-signature coverage via ByteRange arithmetic:
    // find the maximum byte offset reached by any intact signature (whose ByteRange starts at 0).
    size_t maxIntactEnd = 0;
    for (const auto& r : records) {
        const bool isIntact = r.brValid && (r.outcome.integrity == "VALID" || r.outcome.integrity == "VALID_WEAK_SHA1");
        if (isIntact && r.r1End > maxIntactEnd) {
            maxIntactEnd = r.r1End;
        }
    }

    for (auto& rec : records) {
        if (!rec.brValid) {
            rec.coverage = "UNVERIFIED_BYTERANGE";
        } else if (rec.r1End == fileBytes.size()) {
            rec.coverage = "FULL_FILE";
        } else if (maxIntactEnd == fileBytes.size() && maxIntactEnd > rec.r1End) {
            // A later intact signature covers [0, fileSize) including all bytes after this signature's ByteRange.
            rec.coverage = "EXTENDED_BY_LATER_SIG";
        } else {
            const size_t uncovered = fileBytes.size() - std::max(rec.r1End, maxIntactEnd);
            rec.coverage = "MODIFIED_AFTER_SIGNING(+" + std::to_string(uncovered) + "B)";
        }

        std::cout << "  SIG[" << rec.index << "] subFilter=" << rec.subFilter
                  << " docMDP=" << rec.docMdp
                  << " time=" << rec.claimedTime
                  << " reason=\"" << rec.reason << "\""
                  << " br=[" << (rec.br.size() == 4 ? (std::to_string(rec.br[0]) + "," + std::to_string(rec.br[1]) + "," + std::to_string(rec.br[2]) + "," + std::to_string(rec.br[3])) : "ERR") << "]"
                  << " integrity=" << rec.outcome.integrity
                  << " trust=" << rec.outcome.trust
                  << " coverage=" << rec.coverage
                  << " ts=" << rec.outcome.timestamp
                  << " signer=\"" << rec.outcome.signer << "\"\n";
    }

    FPDF_CloseDocument(doc);
    return 0;
}

int runHostileDir(const std::string& dirPath, X509_STORE* store) {
    const auto t0 = std::chrono::steady_clock::now();
    int total = 0;
    int rejectedBounds = 0;
    int parseErrors = 0;
    int otherRejected = 0;
    const std::vector<uint8_t> dummyData = {'t', 'e', 's', 't'};

    std::vector<std::filesystem::path> entries;
    for (const auto& entry : std::filesystem::directory_iterator(dirPath)) {
        if (entry.is_regular_file()) entries.push_back(entry.path());
    }
    std::sort(entries.begin(), entries.end());

    for (const auto& p : entries) {
        std::ifstream ifs(p, std::ios::binary);
        std::vector<uint8_t> blob((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        ++total;
        auto res = verifyCmsBuffer(blob.data(), blob.size(), dummyData.data(), dummyData.size(), store);
        if (res.integrity.rfind("REJECTED_BOUNDS", 0) == 0) ++rejectedBounds;
        else if (res.integrity == "CMS_PARSE_ERROR") ++parseErrors;
        else ++otherRejected;
    }

    const auto t1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    long peakRssKb = 0;
#ifdef __linux__
    struct rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        peakRssKb = ru.ru_maxrss;
    }
#endif
    std::cout << "HOSTILE_SUMMARY total=" << total
              << " rejected_preparse_bounds=" << rejectedBounds
              << " cms_parse_error=" << parseErrors
              << " other_rejected=" << otherRejected
              << " elapsed_ms=" << std::fixed << std::setprecision(2) << ms
              << " peak_rss_kb=" << peakRssKb << "\n";
    return 0;
}

#ifdef __linux__
bool applyWorkerLikeSandbox(bool allowCaPaths, std::string& err) {
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        err = "PR_SET_NO_NEW_PRIVS failed";
        return false;
    }
#ifdef SPIKE_HAS_LANDLOCK
    const long abi = syscall(SYS_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 1) {
        err = std::string("Landlock unavailable: ") + std::strerror(errno);
        return false;
    }
    landlock_ruleset_attr attr{};
    attr.handled_access_fs =
        LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR |
        LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_REMOVE_DIR |
        LANDLOCK_ACCESS_FS_REMOVE_FILE | LANDLOCK_ACCESS_FS_MAKE_CHAR |
        LANDLOCK_ACCESS_FS_MAKE_DIR | LANDLOCK_ACCESS_FS_MAKE_REG |
        LANDLOCK_ACCESS_FS_MAKE_SOCK | LANDLOCK_ACCESS_FS_MAKE_FIFO |
        LANDLOCK_ACCESS_FS_MAKE_BLOCK | LANDLOCK_ACCESS_FS_MAKE_SYM;
    int rulesetFd = static_cast<int>(syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0));
    if (rulesetFd < 0) {
        err = "landlock_create_ruleset failed";
        return false;
    }
    auto addRo = [&](const char* path) {
        int fd = open(path, O_PATH | O_CLOEXEC);
        if (fd < 0) return;
        landlock_path_beneath_attr r{};
        r.allowed_access = LANDLOCK_ACCESS_FS_READ_FILE;
        struct stat st{};
        if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) r.allowed_access |= LANDLOCK_ACCESS_FS_READ_DIR;
        r.parent_fd = fd;
        syscall(SYS_landlock_add_rule, rulesetFd, LANDLOCK_RULE_PATH_BENEATH, &r, 0);
        close(fd);
    };
    if (allowCaPaths) {
        addRo("/etc/ssl");
        addRo("/etc/pki/tls");
        addRo("/etc/pki/ca-trust");
        addRo("/usr/share/ca-certificates");
    }
    if (syscall(SYS_landlock_restrict_self, rulesetFd, 0) != 0) {
        close(rulesetFd);
        err = "landlock_restrict_self failed";
        return false;
    }
    close(rulesetFd);
    return true;
#else
    (void)allowCaPaths;
    err = "No Landlock headers";
    return false;
#endif
}
#endif

} // namespace

int main(int argc, char* argv[]) {
    if (argc >= 2 && std::string(argv[1]) == "--default-ca-path") {
        const char* f = X509_get_default_cert_file();
        const char* d = X509_get_default_cert_dir();
        std::cout << "OPENSSL_VERSION=" << OpenSSL_version(OPENSSL_VERSION) << "\n"
                  << "X509_DEFAULT_CERT_FILE=" << (f ? f : "(null)") << "\n"
                  << "X509_DEFAULT_CERT_DIR=" << (d ? d : "(null)") << "\n";
        return 0;
    }
    if (argc < 3) {
        std::cerr << "Usage:\n"
                  << "  sig_verify_spike --default-ca-path\n"
                  << "  sig_verify_spike --verify <pdf> [ca.pem]\n"
                  << "  sig_verify_spike --hostile-dir <dir> [ca.pem]\n"
                  << "  sig_verify_spike --sandbox-fd <pdf> <ca.pem>\n"
                  << "  sig_verify_spike --sandbox-sysstore <pdf> <ca.pem>\n";
        return 2;
    }

    FPDF_InitLibrary();
    const std::string mode = argv[1];
    int rc = 0;

    if (mode == "--verify") {
        X509_STORE* store = loadStoreFromPem(argc >= 4 ? argv[3] : "");
        rc = verifyPdfFile(argv[2], store);
        X509_STORE_free(store);
    } else if (mode == "--hostile-dir") {
        X509_STORE* store = loadStoreFromPem(argc >= 4 ? argv[3] : "");
        rc = runHostileDir(argv[2], store);
        X509_STORE_free(store);
    } else if (mode == "--sandbox-fd" || mode == "--sandbox-sysstore") {
#ifdef __linux__
        if (argc < 4) {
            FPDF_DestroyLibrary();
            return 2;
        }
        // Pre-read PDF bytes before sandbox (simulating SCM_RIGHTS FD passed from UI)
        std::ifstream ifs(argv[2], std::ios::binary);
        std::vector<uint8_t> pdfBytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        int caFd = -1;
        if (mode == "--sandbox-fd") {
            caFd = open(argv[3], O_RDONLY | O_CLOEXEC);
            if (caFd < 0) {
                std::cerr << "ERROR: cannot open CA file before sandbox: " << argv[3] << "\n";
                FPDF_DestroyLibrary();
                return 1;
            }
        }
        std::string err;
        if (!applyWorkerLikeSandbox(mode == "--sandbox-sysstore", err)) {
            std::cerr << "SANDBOX_FAIL: " << err << "\n";
            if (caFd >= 0) close(caFd);
            FPDF_DestroyLibrary();
            return 1;
        }
        // Confirm /etc/passwd is blocked under Landlock
        int probe = open("/etc/passwd", O_RDONLY);
        std::cout << "SANDBOX_MODE=" << mode
                  << " probe_etc_passwd=" << (probe < 0 && (errno == EACCES || errno == EPERM) ? "BLOCKED" : "PERMITTED")
                  << "\n";
        if (probe >= 0) close(probe);

        X509_STORE* store = (mode == "--sandbox-fd") ? loadStoreFromPem("", caFd) : loadStoreFromPem(argv[3]);
        if (caFd >= 0) close(caFd);
        if (!store) {
            std::cerr << "ERROR: failed to load X509_STORE inside sandbox\n";
            FPDF_DestroyLibrary();
            return 1;
        }

        FPDF_DOCUMENT doc = FPDF_LoadMemDocument(pdfBytes.data(), static_cast<int>(pdfBytes.size()), nullptr);
        const int n = doc ? FPDF_GetSignatureCount(doc) : -1;
        std::cout << "SANDBOX_PDFIUM sig_count=" << n << "\n";
        if (doc && n > 0) {
            FPDF_SIGNATURE sig = FPDF_GetSignatureObject(doc, 0);
            unsigned long cLen = FPDFSignatureObj_GetContents(sig, nullptr, 0);
            std::vector<uint8_t> contents(cLen);
            FPDFSignatureObj_GetContents(sig, contents.data(), cLen);
            int br[4] = {};
            FPDFSignatureObj_GetByteRange(sig, br, 4);
            std::vector<uint8_t> signedBytes;
            signedBytes.insert(signedBytes.end(), pdfBytes.begin(), pdfBytes.begin() + br[1]);
            signedBytes.insert(signedBytes.end(), pdfBytes.begin() + br[2], pdfBytes.begin() + br[2] + br[3]);
            auto res = verifyCmsBuffer(contents.data(), contents.size(), signedBytes.data(), signedBytes.size(), store);
            std::cout << "SANDBOX_VERIFY integrity=" << res.integrity
                      << " trust=" << res.trust
                      << " ts=" << res.timestamp << "\n";
        }
        if (doc) FPDF_CloseDocument(doc);
        X509_STORE_free(store);
#else
        std::cout << "SANDBOX_SKIPPED (non-Linux)\n";
#endif
    }

    FPDF_DestroyLibrary();
    return rc;
}

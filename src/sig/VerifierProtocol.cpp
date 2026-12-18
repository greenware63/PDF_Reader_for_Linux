#include "sig/VerifierProtocol.h"

#include <algorithm>
#include <cstring>

namespace pdf::sig {
namespace {

void appendU8(std::vector<uint8_t>& buf, uint8_t v) {
    buf.push_back(v);
}

void appendU16(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFU));
    buf.push_back(static_cast<uint8_t>((v >> 8U) & 0xFFU));
}

void appendU32(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFU));
    buf.push_back(static_cast<uint8_t>((v >> 8U) & 0xFFU));
    buf.push_back(static_cast<uint8_t>((v >> 16U) & 0xFFU));
    buf.push_back(static_cast<uint8_t>((v >> 24U) & 0xFFU));
}

void appendI64(std::vector<uint8_t>& buf, int64_t v) {
    const uint64_t u = static_cast<uint64_t>(v);
    for (unsigned shift = 0; shift < 64; shift += 8) {
        buf.push_back(static_cast<uint8_t>((u >> shift) & 0xFFU));
    }
}

void appendCappedString(std::vector<uint8_t>& buf, const std::string& s) {
    const size_t n = std::min(s.size(), kMaxVerifierStringBytes);
    appendU16(buf, static_cast<uint16_t>(n));
    if (n > 0) {
        buf.insert(buf.end(), s.begin(), s.begin() + static_cast<ptrdiff_t>(n));
    }
}

bool readU8(const uint8_t* data, size_t len, size_t& pos, uint8_t& out) {
    if (pos + 1 > len) return false;
    out = data[pos++];
    return true;
}

bool readU16(const uint8_t* data, size_t len, size_t& pos, uint16_t& out) {
    if (pos + 2 > len) return false;
    out = static_cast<uint16_t>(static_cast<uint16_t>(data[pos]) |
                                (static_cast<uint16_t>(data[pos + 1]) << 8U));
    pos += 2;
    return true;
}

bool readU32(const uint8_t* data, size_t len, size_t& pos, uint32_t& out) {
    if (pos + 4 > len) return false;
    out = static_cast<uint32_t>(data[pos]) |
          (static_cast<uint32_t>(data[pos + 1]) << 8U) |
          (static_cast<uint32_t>(data[pos + 2]) << 16U) |
          (static_cast<uint32_t>(data[pos + 3]) << 24U);
    pos += 4;
    return true;
}

bool readI64(const uint8_t* data, size_t len, size_t& pos, int64_t& out) {
    if (pos + 8 > len) return false;
    uint64_t u = 0;
    for (unsigned i = 0; i < 8; ++i) {
        u |= static_cast<uint64_t>(data[pos + i]) << (i * 8U);
    }
    pos += 8;
    out = static_cast<int64_t>(u);
    return true;
}

VerifierErrorCode readCappedString(const uint8_t* data, size_t len, size_t& pos, std::string& out) {
    uint16_t strLen = 0;
    if (!readU16(data, len, pos, strLen)) {
        return VerifierErrorCode::MalformedFrame;
    }
    if (strLen > kMaxVerifierStringBytes) {
        return VerifierErrorCode::FrameTooLarge;
    }
    if (strLen > len - pos) {
        return VerifierErrorCode::MalformedFrame;
    }
    out.assign(reinterpret_cast<const char*>(data + pos), strLen);
    pos += strLen;
    return VerifierErrorCode::Ok;
}

VerifierErrorCode decodeHeaderCommon(const uint8_t* header,
                                     size_t headerLen,
                                     uint16_t expectedKind,
                                     size_t maxPayloadLen,
                                     uint32_t& outPayloadLen) {
    outPayloadLen = 0;
    if (header == nullptr || headerLen < kVerifierFrameHeaderBytes) {
        return VerifierErrorCode::MalformedFrame;
    }

    size_t pos = 0;
    uint32_t magic = 0;
    uint16_t version = 0;
    uint16_t kind = 0;
    uint32_t payloadLen = 0;

    if (!readU32(header, headerLen, pos, magic) ||
        !readU16(header, headerLen, pos, version) ||
        !readU16(header, headerLen, pos, kind) ||
        !readU32(header, headerLen, pos, payloadLen)) {
        return VerifierErrorCode::MalformedFrame;
    }

    if (magic != kVerifierWireMagic) {
        return VerifierErrorCode::WrongMagic;
    }
    if (version != kVerifierProtocolVersion) {
        return VerifierErrorCode::UnsupportedVersion;
    }
    if (kind != expectedKind) {
        return VerifierErrorCode::MalformedFrame;
    }
    if (payloadLen == 0 || payloadLen > maxPayloadLen) {
        return VerifierErrorCode::FrameTooLarge;
    }

    outPayloadLen = payloadLen;
    return VerifierErrorCode::Ok;
}

}  // namespace

VerifierResponse makeVerifierErrorResponse(VerifierErrorCode code, const std::string& detail) {
    VerifierResponse resp{};
    resp.errorCode = code;
    resp.derBoundsStatus = DerBoundsStatus::Valid;
    resp.integrity = IntegrityStatus::MalformedCms;
    resp.trust = SignerTrustStatus::ChainError;
    resp.trustReason = TrustFailureReason::NotEvaluated;
    resp.revocation = RevocationStatus::NotCheckedOffline;
    resp.evalTimeBasis = EvalTimeBasis::CurrentSystemTime;
    resp.signingTimeKind = SigningTimeKind::None;
    resp.timestampStatus = TimestampStatus::None;
    resp.warningFlags = kVerifierWarnOfflineNoRevocation;
    resp.diagnosticDetail = detail.substr(0, kMaxVerifierStringBytes);
    return resp;
}

bool encodeVerifierRequestFrame(const VerifierRequest& req, std::vector<uint8_t>& outFrame) {
    outFrame.clear();

    if (req.cmsBytes.empty() || req.cmsBytes.size() > kMaxCmsBlobBytes) {
        return false;
    }
    if (!req.sha1.empty() && req.sha1.size() != kSha1DigestBytes) return false;
    if (!req.sha256.empty() && req.sha256.size() != kSha256DigestBytes) return false;
    if (!req.sha384.empty() && req.sha384.size() != kSha384DigestBytes) return false;
    if (!req.sha512.empty() && req.sha512.size() != kSha512DigestBytes) return false;

    uint8_t mask = 0;
    if (!req.sha1.empty()) mask |= kDigestMaskSha1;
    if (!req.sha256.empty()) mask |= kDigestMaskSha256;
    if (!req.sha384.empty()) mask |= kDigestMaskSha384;
    if (!req.sha512.empty()) mask |= kDigestMaskSha512;

    std::vector<uint8_t> payload;
    payload.reserve(32 + req.sha1.size() + req.sha256.size() + req.sha384.size() +
                    req.sha512.size() + req.cmsBytes.size());

    appendU8(payload, req.hasEvalTime ? 1U : 0U);
    appendI64(payload, req.evalTimeUnix);
    appendU8(payload, req.expectCaFd ? 1U : 0U);
    appendU8(payload, mask);

    auto appendDigest = [&](const std::vector<uint8_t>& d) {
        appendU16(payload, static_cast<uint16_t>(d.size()));
        if (!d.empty()) {
            payload.insert(payload.end(), d.begin(), d.end());
        }
    };
    appendDigest(req.sha1);
    appendDigest(req.sha256);
    appendDigest(req.sha384);
    appendDigest(req.sha512);

    appendU32(payload, static_cast<uint32_t>(req.cmsBytes.size()));
    payload.insert(payload.end(), req.cmsBytes.begin(), req.cmsBytes.end());

    if (payload.size() > kMaxVerifierRequestPayloadBytes) {
        return false;
    }

    outFrame.reserve(kVerifierFrameHeaderBytes + payload.size());
    appendU32(outFrame, kVerifierWireMagic);
    appendU16(outFrame, kVerifierProtocolVersion);
    appendU16(outFrame, kVerifierFrameKindRequest);
    appendU32(outFrame, static_cast<uint32_t>(payload.size()));
    outFrame.insert(outFrame.end(), payload.begin(), payload.end());
    return true;
}

VerifierErrorCode decodeVerifierRequestHeader(const uint8_t* header, size_t headerLen, uint32_t& outPayloadLen) {
    return decodeHeaderCommon(header, headerLen, kVerifierFrameKindRequest,
                              kMaxVerifierRequestPayloadBytes, outPayloadLen);
}

VerifierErrorCode decodeVerifierRequestPayload(const uint8_t* payload, size_t payloadLen, VerifierRequest& outReq) {
    outReq = VerifierRequest{};
    if (payload == nullptr || payloadLen == 0) {
        return VerifierErrorCode::MalformedFrame;
    }
    if (payloadLen > kMaxVerifierRequestPayloadBytes) {
        return VerifierErrorCode::FrameTooLarge;
    }

    size_t pos = 0;
    uint8_t hasEval = 0;
    int64_t evalTime = 0;
    uint8_t expectCa = 0;
    uint8_t mask = 0;

    if (!readU8(payload, payloadLen, pos, hasEval) ||
        !readI64(payload, payloadLen, pos, evalTime) ||
        !readU8(payload, payloadLen, pos, expectCa) ||
        !readU8(payload, payloadLen, pos, mask)) {
        return VerifierErrorCode::MalformedFrame;
    }

    if (hasEval > 1U || expectCa > 1U) {
        return VerifierErrorCode::MalformedFrame;
    }
    if ((mask & ~static_cast<uint8_t>(kDigestMaskSha1 | kDigestMaskSha256 |
                                      kDigestMaskSha384 | kDigestMaskSha512)) != 0U) {
        return VerifierErrorCode::MalformedFrame;
    }

    outReq.hasEvalTime = (hasEval == 1U);
    outReq.evalTimeUnix = evalTime;
    outReq.expectCaFd = (expectCa == 1U);

    auto readDigest = [&](uint8_t bit, size_t expectedLen, std::vector<uint8_t>& dst) -> VerifierErrorCode {
        uint16_t dLen = 0;
        if (!readU16(payload, payloadLen, pos, dLen)) {
            return VerifierErrorCode::MalformedFrame;
        }
        const bool present = (mask & bit) != 0U;
        if (present) {
            if (dLen != expectedLen) {
                return VerifierErrorCode::InvalidDigestLength;
            }
        } else {
            if (dLen != 0U) {
                return VerifierErrorCode::InvalidDigestLength;
            }
        }
        if (dLen > payloadLen - pos) {
            return VerifierErrorCode::MalformedFrame;
        }
        if (dLen > 0) {
            dst.assign(payload + pos, payload + pos + dLen);
            pos += dLen;
        }
        return VerifierErrorCode::Ok;
    };

    if (auto rc = readDigest(kDigestMaskSha1, kSha1DigestBytes, outReq.sha1); rc != VerifierErrorCode::Ok) return rc;
    if (auto rc = readDigest(kDigestMaskSha256, kSha256DigestBytes, outReq.sha256); rc != VerifierErrorCode::Ok) return rc;
    if (auto rc = readDigest(kDigestMaskSha384, kSha384DigestBytes, outReq.sha384); rc != VerifierErrorCode::Ok) return rc;
    if (auto rc = readDigest(kDigestMaskSha512, kSha512DigestBytes, outReq.sha512); rc != VerifierErrorCode::Ok) return rc;

    uint32_t cmsLen = 0;
    if (!readU32(payload, payloadLen, pos, cmsLen)) {
        return VerifierErrorCode::MalformedFrame;
    }
    if (cmsLen == 0 || cmsLen > kMaxCmsBlobBytes) {
        return VerifierErrorCode::CmsSizeOutOfRange;
    }
    if (cmsLen > payloadLen - pos) {
        return VerifierErrorCode::MalformedFrame;
    }

    outReq.cmsBytes.assign(payload + pos, payload + pos + cmsLen);
    pos += cmsLen;

    if (pos != payloadLen) {
        return VerifierErrorCode::MalformedFrame;
    }
    return VerifierErrorCode::Ok;
}

VerifierErrorCode decodeVerifierRequestFrame(const uint8_t* frame, size_t frameLen, VerifierRequest& outReq) {
    uint32_t payloadLen = 0;
    const VerifierErrorCode hdrRc = decodeVerifierRequestHeader(frame, frameLen, payloadLen);
    if (hdrRc != VerifierErrorCode::Ok) {
        return hdrRc;
    }
    if (frameLen != kVerifierFrameHeaderBytes + payloadLen) {
        return VerifierErrorCode::MalformedFrame;
    }
    return decodeVerifierRequestPayload(frame + kVerifierFrameHeaderBytes, payloadLen, outReq);
}

std::vector<uint8_t> encodeVerifierResponseFrame(const VerifierResponse& resp) {
    std::vector<uint8_t> payload;
    payload.reserve(256);

    appendU16(payload, static_cast<uint16_t>(resp.errorCode));
    appendU16(payload, static_cast<uint16_t>(resp.derBoundsStatus));
    appendU16(payload, static_cast<uint16_t>(resp.integrity));
    appendU16(payload, static_cast<uint16_t>(resp.trust));
    appendU16(payload, static_cast<uint16_t>(resp.trustReason));
    appendU16(payload, static_cast<uint16_t>(resp.revocation));
    appendU16(payload, static_cast<uint16_t>(resp.evalTimeBasis));
    appendU16(payload, static_cast<uint16_t>(resp.signingTimeKind));
    appendU16(payload, static_cast<uint16_t>(resp.timestampStatus));

    appendI64(payload, resp.timestampUnix);
    appendI64(payload, resp.evaluatedAtUnix);
    appendU32(payload, resp.warningFlags);
    appendU32(payload, resp.signerKeyBits);

    appendCappedString(payload, resp.timestampTimeIso);
    appendCappedString(payload, resp.claimedSigningTimeIso);
    appendCappedString(payload, resp.signerSubject);
    appendCappedString(payload, resp.signerIssuer);
    appendCappedString(payload, resp.signerSerialHex);
    appendCappedString(payload, resp.signerNotBeforeIso);
    appendCappedString(payload, resp.signerNotAfterIso);
    appendCappedString(payload, resp.signerFingerprintSha256Hex);
    appendCappedString(payload, resp.signerKeyAlgorithm);
    appendCappedString(payload, resp.digestAlgorithm);
    appendCappedString(payload, resp.signatureAlgorithm);
    appendCappedString(payload, resp.diagnosticDetail);

    std::vector<uint8_t> frame;
    frame.reserve(kVerifierFrameHeaderBytes + payload.size());
    appendU32(frame, kVerifierWireMagic);
    appendU16(frame, kVerifierProtocolVersion);
    appendU16(frame, kVerifierFrameKindResponse);
    appendU32(frame, static_cast<uint32_t>(payload.size()));
    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
}

VerifierErrorCode decodeVerifierResponseHeader(const uint8_t* header, size_t headerLen, uint32_t& outPayloadLen) {
    return decodeHeaderCommon(header, headerLen, kVerifierFrameKindResponse,
                              kMaxVerifierResponsePayloadBytes, outPayloadLen);
}

VerifierErrorCode decodeVerifierResponsePayload(const uint8_t* payload, size_t payloadLen, VerifierResponse& outResp) {
    outResp = VerifierResponse{};
    if (payload == nullptr || payloadLen == 0) {
        return VerifierErrorCode::MalformedFrame;
    }
    if (payloadLen > kMaxVerifierResponsePayloadBytes) {
        return VerifierErrorCode::FrameTooLarge;
    }

    size_t pos = 0;
    uint16_t errRaw = 0, derRaw = 0, intRaw = 0, trustRaw = 0, reasonRaw = 0;
    uint16_t revRaw = 0, basisRaw = 0, kindRaw = 0, tsRaw = 0;

    if (!readU16(payload, payloadLen, pos, errRaw) ||
        !readU16(payload, payloadLen, pos, derRaw) ||
        !readU16(payload, payloadLen, pos, intRaw) ||
        !readU16(payload, payloadLen, pos, trustRaw) ||
        !readU16(payload, payloadLen, pos, reasonRaw) ||
        !readU16(payload, payloadLen, pos, revRaw) ||
        !readU16(payload, payloadLen, pos, basisRaw) ||
        !readU16(payload, payloadLen, pos, kindRaw) ||
        !readU16(payload, payloadLen, pos, tsRaw) ||
        !readI64(payload, payloadLen, pos, outResp.timestampUnix) ||
        !readI64(payload, payloadLen, pos, outResp.evaluatedAtUnix) ||
        !readU32(payload, payloadLen, pos, outResp.warningFlags) ||
        !readU32(payload, payloadLen, pos, outResp.signerKeyBits)) {
        return VerifierErrorCode::MalformedFrame;
    }

    if (errRaw > static_cast<uint16_t>(VerifierErrorCode::InvalidSignerInfoCount) ||
        derRaw > static_cast<uint16_t>(DerBoundsStatus::NonMinimalTagEncoding) ||
        intRaw > static_cast<uint16_t>(IntegrityStatus::InvalidContentType) ||
        trustRaw > static_cast<uint16_t>(SignerTrustStatus::WeakChain) ||
        reasonRaw > static_cast<uint16_t>(TrustFailureReason::WeakChain) ||
        revRaw > static_cast<uint16_t>(RevocationStatus::CheckedEmbeddedRevoked) ||
        basisRaw > static_cast<uint16_t>(EvalTimeBasis::CurrentSystemTime) ||
        kindRaw > static_cast<uint16_t>(SigningTimeKind::None) ||
        tsRaw > static_cast<uint16_t>(TimestampStatus::UnsupportedAlgorithm)) {
        return VerifierErrorCode::MalformedFrame;
    }

    outResp.errorCode = static_cast<VerifierErrorCode>(errRaw);
    outResp.derBoundsStatus = static_cast<DerBoundsStatus>(derRaw);
    outResp.integrity = static_cast<IntegrityStatus>(intRaw);
    outResp.trust = static_cast<SignerTrustStatus>(trustRaw);
    outResp.trustReason = static_cast<TrustFailureReason>(reasonRaw);
    outResp.revocation = static_cast<RevocationStatus>(revRaw);
    outResp.evalTimeBasis = static_cast<EvalTimeBasis>(basisRaw);
    outResp.signingTimeKind = static_cast<SigningTimeKind>(kindRaw);
    outResp.timestampStatus = static_cast<TimestampStatus>(tsRaw);

    if (auto rc = readCappedString(payload, payloadLen, pos, outResp.timestampTimeIso); rc != VerifierErrorCode::Ok) return rc;
    if (auto rc = readCappedString(payload, payloadLen, pos, outResp.claimedSigningTimeIso); rc != VerifierErrorCode::Ok) return rc;
    if (auto rc = readCappedString(payload, payloadLen, pos, outResp.signerSubject); rc != VerifierErrorCode::Ok) return rc;
    if (auto rc = readCappedString(payload, payloadLen, pos, outResp.signerIssuer); rc != VerifierErrorCode::Ok) return rc;
    if (auto rc = readCappedString(payload, payloadLen, pos, outResp.signerSerialHex); rc != VerifierErrorCode::Ok) return rc;
    if (auto rc = readCappedString(payload, payloadLen, pos, outResp.signerNotBeforeIso); rc != VerifierErrorCode::Ok) return rc;
    if (auto rc = readCappedString(payload, payloadLen, pos, outResp.signerNotAfterIso); rc != VerifierErrorCode::Ok) return rc;
    if (auto rc = readCappedString(payload, payloadLen, pos, outResp.signerFingerprintSha256Hex); rc != VerifierErrorCode::Ok) return rc;
    if (auto rc = readCappedString(payload, payloadLen, pos, outResp.signerKeyAlgorithm); rc != VerifierErrorCode::Ok) return rc;
    if (auto rc = readCappedString(payload, payloadLen, pos, outResp.digestAlgorithm); rc != VerifierErrorCode::Ok) return rc;
    if (auto rc = readCappedString(payload, payloadLen, pos, outResp.signatureAlgorithm); rc != VerifierErrorCode::Ok) return rc;
    if (auto rc = readCappedString(payload, payloadLen, pos, outResp.diagnosticDetail); rc != VerifierErrorCode::Ok) return rc;

    if (pos != payloadLen) {
        return VerifierErrorCode::MalformedFrame;
    }
    return VerifierErrorCode::Ok;
}

VerifierErrorCode decodeVerifierResponseFrame(const uint8_t* frame, size_t frameLen, VerifierResponse& outResp) {
    uint32_t payloadLen = 0;
    const VerifierErrorCode hdrRc = decodeVerifierResponseHeader(frame, frameLen, payloadLen);
    if (hdrRc != VerifierErrorCode::Ok) {
        return hdrRc;
    }
    if (frameLen != kVerifierFrameHeaderBytes + payloadLen) {
        return VerifierErrorCode::MalformedFrame;
    }
    return decodeVerifierResponsePayload(frame + kVerifierFrameHeaderBytes, payloadLen, outResp);
}

}  // namespace pdf::sig

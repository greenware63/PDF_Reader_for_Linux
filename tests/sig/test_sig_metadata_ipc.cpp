// Worker signature metadata engine & IPC test suite (Brief T60).
// Verifies IDocument::signatureInfo, IPC v22 SignatureInfoRequest/SignatureInfoResponse wire validation,
// real sandboxed pdf_worker extraction across all 25 synthetic + 8 real-world fixtures, >64 signature
// capping, hostile PDFs (negative/absurd/non-array ByteRange, missing fields, huge UTF-16 /Reason),
// wrong document ID rejection, and hung-worker timeout handling.

#include "engine/IDocument.h"
#include "engine/SignatureMetadata.h"
#include "ipc/IpcMessages.h"
#include "ipc/IpcProtocol.h"
#include "ipc/WorkerClient.h"
#include "sig/SignatureTypes.h"

#include <QCoreApplication>
#include <QDataStream>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QTemporaryDir>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifdef Q_OS_LINUX
#include <signal.h>
#endif

namespace {

static_assert(pdf::kMaxSignatureMetadataEntries == pdf::sig::kMaxSignaturesPerDocument,
              "Engine/IPC signature entry cap must match sig library cap (64)");
static_assert(pdf::kMaxSignatureByteRangeOffset == pdf::sig::kMaxSignedPdfBytes,
              "Engine/IPC ByteRange cap must match sig library 512 MiB cap");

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

#define REQUIRE_FX(cond, label)                                                                    \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::cerr << "ASSERTION FAILED [" << (label) << "] at " << __FILE__ << ":" << __LINE__ \
                      << " (" << __func__ << "): " #cond << "\n";                                  \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)

#define REQUIRE_EQ_FX(actual, expected, label)                                                     \
    do {                                                                                           \
        const auto _a = (actual);                                                                  \
        const auto _e = (expected);                                                                \
        if (!(_a == _e)) {                                                                         \
            std::cerr << "ASSERTION FAILED [" << (label) << "] at " << __FILE__ << ":" << __LINE__ \
                      << " (" << __func__ << "): " #actual " != " #expected "\n";                  \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)

// Independent ByteRange extractor matching tests/sig/test_signature_structure.cpp.
std::vector<std::array<int64_t, 4>> parseByteRangesFromPdfBytes(const std::vector<uint8_t>& pdf) {
    std::vector<std::array<int64_t, 4>> out;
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
            out.push_back({nums[0], nums[1], nums[2], nums[3]});
        }
        pos = close + 1;
    }
    return out;
}

bool isValidUtf8(const std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t cont = 0;
        if (c < 0x80U) {
            ++i;
            continue;
        } else if ((c & 0xE0U) == 0xC0U) {
            if (c < 0xC2U) return false;
            cont = 1;
        } else if ((c & 0xF0U) == 0xE0U) {
            cont = 2;
        } else if ((c & 0xF8U) == 0xF0U) {
            if (c > 0xF4U) return false;
            cont = 3;
        } else {
            return false;
        }
        if (i + cont >= s.size()) return false;
        for (size_t k = 1; k <= cont; ++k) {
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0U) != 0x80U) return false;
        }
        i += cont + 1;
    }
    return true;
}

// Encodes raw UTF-8 text as a PDF UTF-16BE hex string `<FEFF...>`.
std::string toPdfUtf16BeHex(const QString& text) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out = "<FEFF";
    out.reserve(6 + static_cast<size_t>(text.size()) * 4);
    for (const QChar ch : text) {
        const uint16_t u = ch.unicode();
        out.push_back(kHex[(u >> 12U) & 0xFU]);
        out.push_back(kHex[(u >> 8U) & 0xFU]);
        out.push_back(kHex[(u >> 4U) & 0xFU]);
        out.push_back(kHex[u & 0xFU]);
    }
    out.push_back('>');
    return out;
}

// Builds a minimal valid PDF with one page and arbitrary AcroForm `/FT /Sig` signature dictionaries.
// Each entry in `sigDictBodies` is the raw interior of a `<< ... >>` signature value dictionary.
bool writePdfWithSignatureDicts(const QString& outPath, const std::vector<std::string>& sigDictBodies) {
    std::string pdf = "%PDF-1.4\n";
    std::vector<size_t> offsets;
    offsets.push_back(0);  // object 0

    auto addObj = [&](const std::string& body) -> int {
        const int objNum = static_cast<int>(offsets.size());
        offsets.push_back(pdf.size());
        pdf += std::to_string(objNum) + " 0 obj\n" + body + "\nendobj\n";
        return objNum;
    };

    // Object numbering plan:
    // 1: Catalog, 2: Pages, 3: Page, 4: AcroForm
    // For each sig i: field obj = 5 + 2*i, sig value obj = 6 + 2*i
    const int n = static_cast<int>(sigDictBodies.size());
    std::string fieldsRef;
    for (int i = 0; i < n; ++i) {
        fieldsRef += std::to_string(5 + 2 * i) + " 0 R ";
    }

    addObj("<< /Type /Catalog /Pages 2 0 R /AcroForm 4 0 R >>");
    addObj("<< /Type /Pages /Count 1 /Kids [3 0 R] >>");
    addObj("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] >>");
    addObj("<< /SigFlags 3 /Fields [" + fieldsRef + "] >>");

    for (int i = 0; i < n; ++i) {
        const int sigValObj = 6 + 2 * i;
        addObj("<< /Type /Annot /Subtype /Widget /FT /Sig /T (Sig" + std::to_string(i) +
               ") /Rect [0 0 0 0] /P 3 0 R /V " + std::to_string(sigValObj) + " 0 R >>");
        addObj("<< " + sigDictBodies[static_cast<size_t>(i)] + " >>");
    }

    const size_t xrefPos = pdf.size();
    pdf += "xref\n0 " + std::to_string(offsets.size()) + "\n";
    pdf += "0000000000 65535 f \n";
    for (size_t i = 1; i < offsets.size(); ++i) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", offsets[i]);
        pdf += buf;
    }
    pdf += "trailer\n<< /Size " + std::to_string(offsets.size()) + " /Root 1 0 R >>\n";
    pdf += "startxref\n" + std::to_string(xrefPos) + "\n%%EOF\n";

    QFile f(outPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    return f.write(pdf.data(), static_cast<qint64>(pdf.size())) == static_cast<qint64>(pdf.size());
}

// Helper to craft a raw SignatureInfoResponse wire buffer bypassing serialize() validation,
// so we can test deserialize() directly against hostile/crafted payloads.
QByteArray makeRawSignatureInfoResponseBytes(int64_t docId,
                                             bool success,
                                             int32_t totalCount,
                                             const QString& errMsg,
                                             const std::vector<pdf::SignatureMetadata>& entries) {
    QByteArray buf;
    QDataStream out(&buf, QIODevice::WriteOnly);
    out.setVersion(QDataStream::Qt_6_4);
    out << static_cast<qint64>(docId)
        << success
        << static_cast<qint32>(totalCount)
        << errMsg
        << static_cast<quint32>(entries.size());
    for (const auto& m : entries) {
        out << static_cast<qint32>(m.index)
            << m.hasValidByteRange
            << static_cast<qint64>(m.byteRange[0])
            << static_cast<qint64>(m.byteRange[1])
            << static_cast<qint64>(m.byteRange[2])
            << static_cast<qint64>(m.byteRange[3])
            << static_cast<quint32>(m.docMdpPermission);
        auto writeRawStr = [&](const std::string& s) {
            out << static_cast<quint32>(s.size());
            if (!s.empty()) out.writeRawData(s.data(), static_cast<int>(s.size()));
        };
        writeRawStr(m.subFilter);
        writeRawStr(m.reason);
        writeRawStr(m.claimedTime);
    }
    return buf;
}

// ============================================================================
// [1] Wire-level validation on BOTH serialize() and deserialize()
// ============================================================================
void testWireValidation() {
    std::cout << "[1] Testing SignatureInfo IPC v22 wire validation on both ends...\n";
    using namespace pdf::ipc;

    // Valid round-trip (single signature).
    {
        SignatureInfoResponse good;
        good.documentId = 101;
        good.success = true;
        good.totalCount = 1;
        pdf::SignatureMetadata m{};
        m.index = 0;
        m.hasValidByteRange = true;
        m.byteRange = {0, 692, 17078, 347};
        m.subFilter = "adbe.pkcs7.detached";
        m.reason = "Reviewed & signed";
        m.claimedTime = "D:20261209120000Z";
        m.docMdpPermission = 1;
        good.signatures.push_back(m);

        const QByteArray wire = serialize(good);
        REQUIRE(!wire.isEmpty());
        SignatureInfoResponse decoded;
        REQUIRE(deserialize(wire, decoded));
        REQUIRE_EQ(decoded.documentId, 101LL);
        REQUIRE(decoded.success);
        REQUIRE_EQ(decoded.totalCount, 1);
        REQUIRE_EQ(decoded.signatures.size(), 1ULL);
        REQUIRE(decoded.signatures[0] == m);
    }

    // Valid 64-entry capped response with totalCount = 70.
    {
        SignatureInfoResponse capped;
        capped.documentId = 102;
        capped.success = true;
        capped.totalCount = 70;
        for (int i = 0; i < 64; ++i) {
            pdf::SignatureMetadata m{};
            m.index = i;
            m.hasValidByteRange = true;
            m.byteRange = {0, 100, 200, 50};
            capped.signatures.push_back(m);
        }
        const QByteArray wire = serialize(capped);
        REQUIRE(!wire.isEmpty());
        SignatureInfoResponse decoded;
        REQUIRE(deserialize(wire, decoded));
        REQUIRE_EQ(decoded.totalCount, 70);
        REQUIRE_EQ(decoded.signatures.size(), 64ULL);
    }

    // Invalid requests (documentId <= 0).
    for (int64_t badDocId : {int64_t{0}, int64_t{-1}, int64_t{-99999}}) {
        REQUIRE(serialize(SignatureInfoRequest{badDocId}).isEmpty());
        QByteArray raw;
        QDataStream out(&raw, QIODevice::WriteOnly);
        out.setVersion(QDataStream::Qt_6_4);
        out << static_cast<qint64>(badDocId);
        SignatureInfoRequest decoded;
        REQUIRE(!deserialize(raw, decoded));
    }

    // Helper asserting BOTH serialize() AND deserialize(raw) reject a hostile response.
    auto expectRejectedBothEnds = [](const SignatureInfoResponse& bad) {
        REQUIRE(serialize(bad).isEmpty());
        const QByteArray raw =
            makeRawSignatureInfoResponseBytes(bad.documentId, bad.success, bad.totalCount, bad.errorMessage, bad.signatures);
        SignatureInfoResponse decoded;
        REQUIRE(!deserialize(raw, decoded));
    };

    pdf::SignatureMetadata baseMeta{};
    baseMeta.index = 0;
    baseMeta.hasValidByteRange = true;
    baseMeta.byteRange = {0, 100, 200, 50};
    baseMeta.subFilter = "adbe.pkcs7.detached";

    SignatureInfoResponse baseResp;
    baseResp.documentId = 55;
    baseResp.success = true;
    baseResp.totalCount = 1;
    baseResp.signatures = {baseMeta};

    // 1a. > 64 entries (65 entries with totalCount = 65) — kills drop-64-cap mutation!
    {
        SignatureInfoResponse over64;
        over64.documentId = 55;
        over64.success = true;
        over64.totalCount = 65;
        for (int i = 0; i < 65; ++i) {
            pdf::SignatureMetadata m = baseMeta;
            m.index = i;
            over64.signatures.push_back(m);
        }
        expectRejectedBothEnds(over64);
    }

    // 1b. ByteRange validation failures (negative, non-zero off0, zero length, overlap, >512 MiB, junk when invalid).
    for (const std::array<int64_t, 4>& badBr : std::vector<std::array<int64_t, 4>>{
             {0, -10, 200, 50},
             {-1, 100, 200, 50},
             {0, 100, -200, 50},
             {0, 100, 200, -5},
             {5, 100, 200, 50},
             {0, 0, 200, 50},
             {0, 100, 200, 0},
             {0, 200, 200, 50},
             {0, 250, 200, 50},
             {0, 100, 200, static_cast<int64_t>(pdf::kMaxSignatureByteRangeOffset)},
         }) {
        auto r = baseResp;
        r.signatures[0].byteRange = badBr;
        expectRejectedBothEnds(r);
    }
    {
        auto r = baseResp;
        r.signatures[0].hasValidByteRange = false;
        r.signatures[0].byteRange = {0, 100, 200, 50};  // non-zero when hasValidByteRange == false
        expectRejectedBothEnds(r);
    }

    // 1c. Count consistency failures.
    {
        auto r = baseResp;
        r.totalCount = -1;
        expectRejectedBothEnds(r);
    }
    {
        auto r = baseResp;
        r.totalCount = 0;  // totalCount < signatures.size()
        expectRejectedBothEnds(r);
    }
    {
        auto r = baseResp;
        r.totalCount = 3;  // success=true with only 1 entry when totalCount=3 (<64)
        expectRejectedBothEnds(r);
    }
    {
        auto r = baseResp;
        r.success = false;  // failed response carrying entries
        expectRejectedBothEnds(r);
    }
    {
        auto r = baseResp;
        r.signatures[0].index = 2;  // index != position
        expectRejectedBothEnds(r);
    }

    // 1d. String caps & DocMDP range.
    {
        auto r = baseResp;
        r.signatures[0].subFilter.assign(pdf::kMaxSignatureSubFilterBytes + 1, 'a');
        expectRejectedBothEnds(r);
    }
    {
        auto r = baseResp;
        r.signatures[0].reason.assign(pdf::kMaxSignatureReasonBytes + 1, 'r');
        expectRejectedBothEnds(r);
    }
    {
        auto r = baseResp;
        r.signatures[0].claimedTime.assign(pdf::kMaxSignatureTimeBytes + 1, 't');
        expectRejectedBothEnds(r);
    }
    {
        auto r = baseResp;
        r.signatures[0].docMdpPermission = 4;
        expectRejectedBothEnds(r);
    }
}

// ============================================================================
// [2] Real sandboxed worker on all 25 synthetic + 8 real-world fixtures + unsigned sample.pdf
// ============================================================================
void testRealWorkerFixtures(pdf::ipc::WorkerClient& client,
                            const std::filesystem::path& fixtureDir,
                            const std::string& samplePdfPath) {
    std::cout << "[2] Testing real pdf_worker signatureInfoSync on 25 fixtures + 8 real-world PDFs + sample.pdf...\n";

    int64_t nextDocId = 6001;

    // 2a. Unsigned sample.pdf -> totalCount == 0, empty entries.
    {
        const int64_t docId = nextDocId++;
        const auto opened = client.openDocumentSync(docId, samplePdfPath);
        REQUIRE_EQ(opened.error, pdf::DocumentError::None);
        const auto info = client.signatureInfoSync(docId);
        REQUIRE(info.success);
        REQUIRE_EQ(info.documentId, docId);
        REQUIRE_EQ(info.totalCount, 0);
        REQUIRE(info.signatures.empty());
    }

    // Helper verifying all PDFs in a directory against independent ByteRange scan.
    auto checkDir = [&](const std::filesystem::path& dir, size_t expectedFileCount) {
        std::vector<std::filesystem::path> pdfs;
        for (const auto& entry : std::filesystem::directory_iterator(dir)) {
            if (entry.is_regular_file() && entry.path().extension() == ".pdf") {
                pdfs.push_back(entry.path());
            }
        }
        std::sort(pdfs.begin(), pdfs.end());
        REQUIRE_EQ(pdfs.size(), expectedFileCount);

        for (const auto& p : pdfs) {
            const std::string name = p.filename().string();
            std::ifstream ifs(p, std::ios::binary);
            REQUIRE_FX(ifs.is_open(), name);
            std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            const auto expectedBrs = parseByteRangesFromPdfBytes(bytes);
            REQUIRE_FX(!expectedBrs.empty(), name);

            const int64_t docId = nextDocId++;
            const auto opened = client.openDocumentSync(docId, p.string());
            REQUIRE_EQ_FX(opened.error, pdf::DocumentError::None, name);

            const auto info = client.signatureInfoSync(docId);
            REQUIRE_FX(info.success, name);
            REQUIRE_EQ_FX(info.documentId, docId, name);
            REQUIRE_EQ_FX(static_cast<size_t>(info.totalCount), expectedBrs.size(), name);
            REQUIRE_EQ_FX(info.signatures.size(), expectedBrs.size(), name);

            for (size_t i = 0; i < expectedBrs.size(); ++i) {
                const auto& sig = info.signatures[i];
                REQUIRE_EQ_FX(sig.index, static_cast<int>(i), name);
                REQUIRE_FX(sig.hasValidByteRange, name);
                REQUIRE_EQ_FX(sig.byteRange, expectedBrs[i], name);
            }

            if (name == "01_valid.pdf") {
                REQUIRE_EQ_FX(info.signatures[0].subFilter, std::string("adbe.pkcs7.detached"), name);
                REQUIRE_FX(!info.signatures[0].reason.empty(), name);
                REQUIRE_FX(!info.signatures[0].claimedTime.empty(), name);
                REQUIRE_EQ_FX(info.signatures[0].docMdpPermission, 0U, name);
            } else if (name == "13_two_sequential_sigs.pdf") {
                REQUIRE_EQ_FX(info.signatures[0].reason, std::string("First Signer"), name);
                REQUIRE_EQ_FX(info.signatures[1].reason, std::string("Second Signer"), name);
            } else if (name == "14_docmdp_cert_p1.pdf") {
                REQUIRE_EQ_FX(info.signatures[0].docMdpPermission, 1U, name);
            } else if (name == "rw_02_pyhanko_cades_ecdsa_p256.pdf" ||
                       name == "rw_07_pdfbox_bc_der_ecdsa_p256.pdf") {
                REQUIRE_EQ_FX(info.signatures[0].subFilter, std::string("ETSI.CAdES.detached"), name);
            } else if (name == "rw_06_pdfbox_bc_der_rsa2048.pdf" ||
                       name == "rw_08_pdfbox_bc_default_ber.pdf") {
                // PDFBox puts /Contents before /SubFilter; PDFium's accessor must still return SubFilter cleanly.
                REQUIRE_EQ_FX(info.signatures[0].subFilter, std::string("adbe.pkcs7.detached"), name);
            }
        }
    };

    checkDir(fixtureDir, 25);
    checkDir(fixtureDir / "real_world", 8);
    std::cout << "  -> Verified 25 synthetic + 8 real-world corpus PDFs + unsigned sample.pdf via real worker.\n";
}

// ============================================================================
// [3] > 64 signatures cap (70 signatures: totalCount == 70, returned entries == 64)
// ============================================================================
void testOver64SignaturesCap(pdf::ipc::WorkerClient& client, const QTemporaryDir& tmpDir) {
    std::cout << "[3] Testing >64 signatures cap (70 signatures -> totalCount=70, returned=64)...\n";
    std::vector<std::string> dicts;
    dicts.reserve(70);
    for (int i = 0; i < 70; ++i) {
        dicts.push_back(
            "/Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached "
            "/ByteRange [0 100 200 50] /Contents <30020500> "
            "/Reason (Signature number " + std::to_string(i) + ") /M (D:20261218000000Z)");
    }
    const QString pdfPath = tmpDir.filePath(QStringLiteral("many_70_sigs.pdf"));
    REQUIRE(writePdfWithSignatureDicts(pdfPath, dicts));

    const int64_t docId = 7001;
    const auto opened = client.openDocumentSync(docId, pdfPath.toStdString());
    REQUIRE_EQ(opened.error, pdf::DocumentError::None);

    const auto info = client.signatureInfoSync(docId);
    REQUIRE(info.success);
    REQUIRE_EQ(info.totalCount, 70);
    REQUIRE_EQ(info.signatures.size(), pdf::kMaxSignatureMetadataEntries);
    REQUIRE_EQ(info.signatures[0].index, 0);
    REQUIRE_EQ(info.signatures[0].reason, std::string("Signature number 0"));
    REQUIRE_EQ(info.signatures[63].index, 63);
    REQUIRE_EQ(info.signatures[63].reason, std::string("Signature number 63"));
    for (size_t i = 0; i < info.signatures.size(); ++i) {
        REQUIRE(info.signatures[i].hasValidByteRange);
    }
}

// ============================================================================
// [4] Hostile PDFs (negative/absurd/non-array ByteRange, missing fields, huge UTF-16 /Reason)
// ============================================================================
void testHostilePdfs(pdf::ipc::WorkerClient& client,
                     const QTemporaryDir& tmpDir,
                     const std::filesystem::path& fixtureDir) {
    std::cout << "[4] Testing hostile signature PDFs (direct engine + real worker + worker survival)...\n";

    // 4a. Negative, absurd, overlapping, non-zero-start, and non-array ByteRanges with valid sibling fields.
    {
        const std::vector<std::string> dicts = {
            // 0: negative length
            "/Type /Sig /SubFilter /adbe.pkcs7.detached /ByteRange [0 -10 100 50] /Reason (NegLen) /M (D:20261218000000Z)",
            // 1: absurd > 512 MiB length
            "/Type /Sig /SubFilter /adbe.pkcs7.detached /ByteRange [0 100 200 2000000000] /Reason (Absurd2G)",
            // 2: absurd > actual file size (but < 512 MiB)
            "/Type /Sig /SubFilter /adbe.pkcs7.detached /ByteRange [0 100 200 999999] /Reason (PastEof)",
            // 3: overlapping ranges
            "/Type /Sig /SubFilter /adbe.pkcs7.detached /ByteRange [0 300 200 100] /Reason (Overlap)",
            // 4: non-zero start offset
            "/Type /Sig /SubFilter /adbe.pkcs7.detached /ByteRange [5 100 200 50] /Reason (NonZeroStart)",
            // 5: non-array ByteRange
            "/Type /Sig /SubFilter /ETSI.CAdES.detached /ByteRange (not-an-array) /Reason (NonArray)",
            // 6: missing optional fields, valid ByteRange
            "/Type /Sig /ByteRange [0 50 100 50]",
        };
        const QString hostilePath = tmpDir.filePath(QStringLiteral("hostile_byteranges.pdf"));
        REQUIRE(writePdfWithSignatureDicts(hostilePath, dicts));

        // Direct IDocument check first.
        auto doc = pdf::createDocument();
        REQUIRE_EQ(doc->loadFromFile(hostilePath.toStdString()), pdf::DocumentError::None);
        REQUIRE_EQ(doc->signatureCount(), 7);
        for (int i = 0; i < 6; ++i) {
            pdf::SignatureMetadata meta{};
            REQUIRE(doc->signatureInfo(i, meta));
            REQUIRE(!meta.hasValidByteRange);
            REQUIRE_EQ(meta.byteRange, (std::array<int64_t, 4>{0, 0, 0, 0}));
            REQUIRE(!meta.subFilter.empty());
            REQUIRE(!meta.reason.empty());
        }
        {
            pdf::SignatureMetadata missing{};
            REQUIRE(doc->signatureInfo(6, missing));
            REQUIRE(missing.hasValidByteRange);
            REQUIRE_EQ(missing.byteRange, (std::array<int64_t, 4>{0, 50, 100, 50}));
            REQUIRE(missing.subFilter.empty());
            REQUIRE(missing.reason.empty());
            REQUIRE(missing.claimedTime.empty());
            REQUIRE_EQ(missing.docMdpPermission, 0U);
        }
        // Out-of-range index fails cleanly.
        {
            pdf::SignatureMetadata oob{};
            REQUIRE(!doc->signatureInfo(-1, oob));
            REQUIRE(!doc->signatureInfo(7, oob));
        }

        // Same hostile PDF over IPC via real sandboxed worker.
        const int64_t docId = 7101;
        REQUIRE_EQ(client.openDocumentSync(docId, hostilePath.toStdString()).error, pdf::DocumentError::None);
        const auto info = client.signatureInfoSync(docId);
        REQUIRE(info.success);
        REQUIRE_EQ(info.totalCount, 7);
        REQUIRE_EQ(info.signatures.size(), 7ULL);
        for (size_t i = 0; i < 6; ++i) {
            REQUIRE(!info.signatures[i].hasValidByteRange);
            REQUIRE_EQ(info.signatures[i].byteRange, (std::array<int64_t, 4>{0, 0, 0, 0}));
        }
        REQUIRE_EQ(info.signatures[0].subFilter, std::string("adbe.pkcs7.detached"));
        REQUIRE_EQ(info.signatures[0].reason, std::string("NegLen"));
        REQUIRE_EQ(info.signatures[0].claimedTime, std::string("D:20261218000000Z"));
        REQUIRE_EQ(info.signatures[5].subFilter, std::string("ETSI.CAdES.detached"));
        REQUIRE_EQ(info.signatures[5].reason, std::string("NonArray"));
        REQUIRE(info.signatures[6].hasValidByteRange);
        REQUIRE(info.signatures[6].subFilter.empty());
    }

    // 4b. Huge `/Reason` (multi-byte UTF-16BE Persian text capped cleanly at UTF-8 boundary <= 1024 B,
    //     plus a 600 KiB OOM-bomb `/Reason` isolated to empty string without failing sibling fields).
    {
        QString persianChunk = QString::fromUtf8("امضا شده توسط کاربر — ");
        QString longUtf16;
        longUtf16.reserve(6000);
        while (longUtf16.size() < 4000) {
            longUtf16.append(persianChunk);
        }
        const std::string longReasonHex = toPdfUtf16BeHex(longUtf16);
        const std::string bombReason(600 * 1024, 'X');  // 600 KiB literal ASCII -> > 1 MiB UTF-16LE

        const std::vector<std::string> dicts = {
            "/Type /Sig /SubFilter /adbe.pkcs7.detached /ByteRange [0 50 100 50] /Reason " + longReasonHex,
            "/Type /Sig /SubFilter /adbe.pkcs7.detached /ByteRange [0 50 100 50] /Reason (" + bombReason + ")",
        };
        const QString reasonPath = tmpDir.filePath(QStringLiteral("hostile_huge_reason.pdf"));
        REQUIRE(writePdfWithSignatureDicts(reasonPath, dicts));

        const int64_t docId = 7102;
        REQUIRE_EQ(client.openDocumentSync(docId, reasonPath.toStdString()).error, pdf::DocumentError::None);
        const auto info = client.signatureInfoSync(docId);
        REQUIRE(info.success);
        REQUIRE_EQ(info.totalCount, 2);
        REQUIRE_EQ(info.signatures.size(), 2ULL);

        // Sig 0: UTF-16 -> UTF-8 truncated safely <= 1024 bytes without splitting a UTF-8 codepoint.
        REQUIRE(info.signatures[0].hasValidByteRange);
        REQUIRE(!info.signatures[0].reason.empty());
        REQUIRE(info.signatures[0].reason.size() <= pdf::kMaxSignatureReasonBytes);
        REQUIRE(isValidUtf8(info.signatures[0].reason));

        // Sig 1: > 512 KiB raw UTF-16LE read cap drops only the Reason field; sibling fields intact.
        REQUIRE(info.signatures[1].hasValidByteRange);
        REQUIRE_EQ(info.signatures[1].subFilter, std::string("adbe.pkcs7.detached"));
        REQUIRE(info.signatures[1].reason.empty());
    }

    // 4c. Confirm worker survived all hostile PDFs cleanly by querying 01_valid.pdf afterward.
    {
        const int64_t docId = 7103;
        const std::string validPdf = (fixtureDir / "01_valid.pdf").string();
        REQUIRE_EQ(client.openDocumentSync(docId, validPdf).error, pdf::DocumentError::None);
        const auto info = client.signatureInfoSync(docId);
        REQUIRE(info.success);
        REQUIRE_EQ(info.totalCount, 1);
        REQUIRE_EQ(info.signatures.size(), 1ULL);
        REQUIRE(info.signatures[0].hasValidByteRange);
    }
}

// ============================================================================
// [5] Wrong document ID & closed document rejection
// ============================================================================
void testDocumentIdChecks(pdf::ipc::WorkerClient& client, const std::filesystem::path& fixtureDir) {
    std::cout << "[5] Testing wrong document ID and closed-document rejection...\n";

    const int64_t openDocId = 8001;
    const std::string validPdf = (fixtureDir / "01_valid.pdf").string();
    REQUIRE_EQ(client.openDocumentSync(openDocId, validPdf).error, pdf::DocumentError::None);

    // Positive control: matching documentId succeeds.
    {
        const auto ok = client.signatureInfoSync(openDocId);
        REQUIRE(ok.success);
        REQUIRE_EQ(ok.totalCount, 1);
    }

    // Wrong positive documentId MUST fail closed — kills skip-document-id-check mutation!
    {
        const auto wrong = client.signatureInfoSync(openDocId + 1);
        REQUIRE(!wrong.success);
        REQUIRE_EQ(wrong.totalCount, 0);
        REQUIRE(wrong.signatures.empty());
    }

    // Non-positive documentIds MUST fail closed.
    REQUIRE(!client.signatureInfoSync(0).success);
    REQUIRE(!client.signatureInfoSync(-42).success);

    // After closing document, querying previous documentId MUST fail closed.
    client.closeDocumentSync();
    {
        const auto afterClose = client.signatureInfoSync(openDocId);
        REQUIRE(!afterClose.success);
        REQUIRE_EQ(afterClose.totalCount, 0);
        REQUIRE(afterClose.signatures.empty());
    }
}

// ============================================================================
// [6] Hung worker returns cleanly within timeout
// ============================================================================
void testHungWorkerTimeout(const std::filesystem::path& fixtureDir) {
    std::cout << "[6] Testing hung worker returns cleanly within signatureInfoSync timeout...\n";

    pdf::ipc::WorkerClient hungClient;
    hungClient.setWatchdogEnabled(false);

    const int64_t docId = 9001;
    const std::string validPdf = (fixtureDir / "01_valid.pdf").string();
    REQUIRE_EQ(hungClient.openDocumentSync(docId, validPdf).error, pdf::DocumentError::None);

    bool stalled = false;
#ifdef PDF_WORKER_TEST_HOOKS
    hungClient.hangEngineForTesting();
    stalled = true;
#elif defined(Q_OS_LINUX)
    const qint64 pid = hungClient.workerPid();
    if (pid > 0 && ::kill(static_cast<pid_t>(pid), SIGSTOP) == 0) {
        stalled = true;
    }
#endif

    if (stalled) {
        QElapsedTimer timer;
        timer.start();
        const auto resp = hungClient.signatureInfoSync(docId, 500);
        const qint64 elapsedMs = timer.elapsed();

        REQUIRE(!resp.success);
        REQUIRE(!resp.errorMessage.isEmpty());
        REQUIRE(elapsedMs >= 350);
        REQUIRE(elapsedMs < 3000);
        std::cout << "  -> Hung worker returned cleanly in " << elapsedMs << " ms.\n";
    } else {
        std::cout << "  -> Skipped live hang injection on non-Linux build without test hooks.\n";
    }

    hungClient.killWorkerForTesting();
    hungClient.stop();
}

}  // namespace

int main(int argc, char* argv[]) {
    QCoreApplication app(argc, argv);

    if (argc < 4) {
        std::cerr << "Usage: test_sig_metadata_ipc <pdf_worker> <fixtures_signatures_dir> <sample_pdf>\n";
        return 2;
    }

    // WorkerClient locates pdf_worker next to QCoreApplication::applicationDirPath();
    // verify the passed path exists for auditability.
    REQUIRE(QFileInfo::exists(QString::fromLocal8Bit(argv[1])));
    const std::filesystem::path fixtureDir(argv[2]);
    const std::string samplePdfPath(argv[3]);

    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    testWireValidation();

    {
        pdf::ipc::WorkerClient client;
        client.setWatchdogEnabled(false);

        testRealWorkerFixtures(client, fixtureDir, samplePdfPath);
        testOver64SignaturesCap(client, tmpDir);
        testHostilePdfs(client, tmpDir, fixtureDir);
        testDocumentIdChecks(client, fixtureDir);

        client.closeDocumentSync();
        client.stop();
    }

    testHungWorkerTimeout(fixtureDir);

    std::cout << "ALL SIGNATURE METADATA IPC TESTS PASSED!\n";
    return 0;
}

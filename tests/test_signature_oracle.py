#!/usr/bin/env python3
"""Signature verification oracle comparison suite (T59).

Compares our sandboxed `pdf_sig_verifier` pipeline (`sig_verify_tool`) against:
  1. Poppler `pdfsig -nocert` (cryptographic integrity oracle)
  2. `openssl cms -verify -binary` (both `-noverify` and `-CAfile <roots> -attime <eval_time>`)

Every promoted synthetic fixture (01..25) and every real-world producer corpus PDF
has an explicit expectation row. Any unexpected agreement OR unexpected disagreement
fails the test.
"""

import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

FIXED_EVAL_TIME = 1800057600  # 2027-01-15T00:00:00Z


def verify_sha256sums(directory: str, expected_count: int) -> None:
    sums_path = os.path.join(directory, "SHA256SUMS")
    if not os.path.isfile(sums_path):
        raise AssertionError(f"Missing SHA256SUMS in {directory}")
    count = 0
    with open(sums_path, "r", encoding="utf-8") as f:
        for raw_line in f:
            line = raw_line.strip()
            if not line:
                continue
            parts = line.split(None, 1)
            if len(parts) != 2:
                raise AssertionError(f"Malformed SHA256SUMS line in {sums_path}: {line!r}")
            expected_hex, filename = parts[0], parts[1].lstrip("*")
            full_path = os.path.join(directory, filename)
            actual_hex = hashlib.sha256(open(full_path, "rb").read()).hexdigest()
            if actual_hex != expected_hex:
                raise AssertionError(
                    f"SHA256 mismatch for {full_path}: expected {expected_hex}, got {actual_hex}"
                )
            count += 1
    if count != expected_count:
        raise AssertionError(f"Expected {expected_count} entries in {sums_path}, found {count}")


def run_our_tool(tool_path: str, helper_path: str, pdf_path: str, ca_bundle: str) -> dict:
    res = subprocess.run(
        [
            tool_path,
            "--helper",
            helper_path,
            "--pdf",
            pdf_path,
            "--ca",
            ca_bundle,
            "--eval-time",
            str(FIXED_EVAL_TIME),
        ],
        capture_output=True,
        text=True,
        timeout=30,
    )
    if res.returncode != 0:
        raise AssertionError(
            f"sig_verify_tool failed on {pdf_path} (rc={res.returncode}):\n{res.stderr}\n{res.stdout}"
        )
    return json.loads(res.stdout)


def run_pdfsig_nocert(pdf_path: str) -> list[str]:
    res = subprocess.run(["pdfsig", "-nocert", pdf_path], capture_output=True, text=True, timeout=30)
    combined = res.stdout + "\n" + res.stderr
    verdicts = []
    for line in combined.splitlines():
        s = line.strip()
        if s.startswith("- Signature Validation:"):
            val = s.split(":", 1)[1].strip()
            if val == "Signature is Valid.":
                verdicts.append("VALID")
            elif val == "Digest Mismatch.":
                verdicts.append("DIGEST_MISMATCH")
            elif val == "Signature is Invalid.":
                verdicts.append("INVALID")
            else:
                verdicts.append("FAIL")
    return verdicts


def run_openssl_cms_oracle(pdf_path: str, ca_bundle: str) -> list[tuple[str, str]]:
    data = open(pdf_path, "rb").read()
    matches = list(re.finditer(rb"/ByteRange\s*\[\s*(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s*\]", data))
    results = []
    for m in matches:
        br = [int(x) for x in m.groups()]
        gap = data[br[1] : br[2]]
        if not (gap.startswith(b"<") and gap.endswith(b">")):
            results.append(("BAD_GAP", "BAD_GAP"))
            continue
        hex_clean = re.sub(rb"\s+", b"", gap[1:-1])
        raw = bytes.fromhex(hex_clean.decode("ascii"))
        if len(raw) >= 2 and raw[1] != 0x80:
            if raw[1] < 0x80:
                olen = 2 + raw[1]
            else:
                nb = raw[1] & 0x7F
                olen = 2 + nb + int.from_bytes(raw[2 : 2 + nb], "big")
            cms = raw[:olen] if olen <= len(raw) else raw
        else:
            cms = raw
        signed_bytes = data[br[0] : br[0] + br[1]] + data[br[2] : br[2] + br[3]]

        with tempfile.NamedTemporaryFile(delete=False) as fc, tempfile.NamedTemporaryFile(delete=False) as fd:
            fc.write(cms)
            cms_path = fc.name
            fd.write(signed_bytes)
            doc_path = fd.name
        try:
            r_noverify = subprocess.run(
                [
                    "openssl",
                    "cms",
                    "-verify",
                    "-binary",
                    "-inform",
                    "DER",
                    "-in",
                    cms_path,
                    "-content",
                    doc_path,
                    "-noverify",
                    "-out",
                    os.devnull,
                ],
                capture_output=True,
                text=True,
                timeout=30,
            )
            r_ca = subprocess.run(
                [
                    "openssl",
                    "cms",
                    "-verify",
                    "-binary",
                    "-inform",
                    "DER",
                    "-in",
                    cms_path,
                    "-content",
                    doc_path,
                    "-CAfile",
                    ca_bundle,
                    "-attime",
                    str(FIXED_EVAL_TIME),
                    "-out",
                    os.devnull,
                ],
                capture_output=True,
                text=True,
                timeout=30,
            )
            results.append(
                (
                    "PASS" if r_noverify.returncode == 0 else "FAIL",
                    "PASS" if r_ca.returncode == 0 else "FAIL",
                )
            )
        finally:
            os.unlink(cms_path)
            os.unlink(doc_path)
    return results


# Explicit oracle expectation table for all 25 synthetic fixtures.
# Every intentional disagreement between our verifier, Poppler `pdfsig`, and `openssl cms`
# is documented and asserted strictly so neither unexpected agreements nor unexpected
# disagreements can pass silently.
SYNTHETIC_EXPECTATIONS = [
    {
        "file": "01_valid.pdf",
        "ours": [("Ok", "Ok", "Intact", "Trusted", "WholeDocument", "VerifiedOffline")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "AGREE",
        "reason": "Valid RSA-2048/SHA-256 signature chained to trusted test root.",
    },
    {
        "file": "02_tampered_content.pdf",
        "ours": [("Ok", "Ok", "InvalidDigest", "Trusted", "WholeDocument", "Invalid")],
        "pdfsig": ["DIGEST_MISMATCH"],
        "ossl": [("FAIL", "FAIL")],
        "relation": "AGREE",
        "reason": "Tampered page stream fails ByteRange digest in all three verifiers.",
    },
    {
        "file": "03_appended_incremental.pdf",
        "ours": [("Ok", "Ok", "Intact", "Trusted", "ModifiedAfterSigning", "ValidWithWarnings")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "AGREE",
        "reason": "Signed revision crypto is intact in all three; our coverage analyzer flags post-signing bytes.",
    },
    {
        "file": "04_wrapping_mismatch.pdf",
        "ours": [("MissingOpenDelimiter", "NotInvoked", "WrappingMismatch", "NotEvaluated", "UnverifiedByteRange", "Invalid")],
        "pdfsig": ["VALID"],
        "ossl": [("BAD_GAP", "BAD_GAP")],
        "relation": "INTENTIONAL_DISAGREEMENT",
        "reason": "Poppler pdfsig accepts a ByteRange gap shifted 4 bytes before '<'; our strict gap extractor rejects the wrapping attack with MissingOpenDelimiter.",
    },
    {
        "file": "05_expired_cert.pdf",
        "ours": [("Ok", "Ok", "Intact", "Expired", "WholeDocument", "ValidWithWarnings")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "FAIL")],
        "relation": "AGREE",
        "reason": "Crypto is intact (`-nocert`/`-noverify`); both our verifier and `openssl -CAfile` reject expired cert at 2027-01-15.",
    },
    {
        "file": "06_not_yet_valid_cert.pdf",
        "ours": [("Ok", "Ok", "Intact", "NotYetValid", "WholeDocument", "ValidWithWarnings")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "FAIL")],
        "relation": "AGREE",
        "reason": "Crypto is intact; both our verifier and `openssl -CAfile` reject 2090 future cert at 2027-01-15.",
    },
    {
        "file": "07_self_signed.pdf",
        "ours": [("Ok", "Ok", "Intact", "SelfSigned", "WholeDocument", "ValidWithWarnings")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "FAIL")],
        "relation": "AGREE",
        "reason": "Crypto is intact; both our verifier and `openssl -CAfile` reject untrusted self-signed cert.",
    },
    {
        "file": "08_wrong_key_usage.pdf",
        "ours": [("Ok", "Ok", "Intact", "WrongKeyUsage", "WholeDocument", "ValidWithWarnings")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "FAIL")],
        "relation": "INTENTIONAL_DISAGREEMENT",
        "reason": "pdfsig -nocert ignores key usage; both our explicit KU/EKU check and `openssl -CAfile` reject serverAuth/keyEncipherment-only cert (surfaced as amber warning, not red invalid).",
    },
    {
        "file": "09_sha1_sig.pdf",
        "ours": [("Ok", "Ok", "WeakSha1", "Trusted", "WholeDocument", "ValidWithWarnings")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "INTENTIONAL_DISAGREEMENT",
        "reason": "pdfsig and openssl accept SHA-1 without warning; our policy verifies integrity but downgrades to WeakSha1 (amber warning).",
    },
    {
        "file": "10_md5_sig.pdf",
        "ours": [("Ok", "Ok", "WeakAlgorithm", "Trusted", "WholeDocument", "CannotVerify")],
        "pdfsig": ["DIGEST_MISMATCH"],
        "ossl": [("PASS", "PASS")],
        "relation": "INTENTIONAL_DISAGREEMENT",
        "reason": "openssl cms -verify accepts MD5; UI does not compute MD5 digests, so our policy reports WeakAlgorithm with neutral CannotVerify badge.",
    },
    {
        "file": "11_unsupported_rsa1024.pdf",
        "ours": [("Ok", "Ok", "WeakKey", "WeakChain", "WholeDocument", "ValidWithWarnings")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "INTENTIONAL_DISAGREEMENT",
        "reason": "pdfsig and default openssl cms accept RSA-1024 without warning; our verifier confirms intact digest/signature and flags WeakKey + WeakChain (amber ValidWithWarnings).",
    },
    {
        "file": "12_rfc3161_timestamped.pdf",
        "ours": [("Ok", "Ok", "Intact", "Trusted", "WholeDocument", "VerifiedOffline")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "AGREE",
        "reason": "Valid RSA-2048 signature with trusted RFC 3161 timestamp; our verifier also validates TSA imprint/chain and uses VerifiedTimestamp time basis.",
    },
    {
        "file": "13_two_sequential_sigs.pdf",
        "ours": [
            ("Ok", "Ok", "Intact", "Trusted", "ExtendedByLaterTrustedSignature", "VerifiedOffline"),
            ("Ok", "Ok", "Intact", "Trusted", "WholeDocument", "VerifiedOffline"),
        ],
        "pdfsig": ["VALID", "VALID"],
        "ossl": [("PASS", "PASS"), ("PASS", "PASS")],
        "relation": "AGREE",
        "reason": "Both sequential signatures (RSA-2048 + ECDSA P-256) verify intact and trusted in all three verifiers.",
    },
    {
        "file": "14_docmdp_cert_p1.pdf",
        "ours": [("Ok", "Ok", "Intact", "Trusted", "WholeDocument", "VerifiedOffline")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "AGREE",
        "reason": "Valid DocMDP P=1 certification signature verified identically by all three.",
    },
    {
        "file": "15_corrupted_cms.pdf",
        "ours": [("Ok", "Ok", "Intact", "CertSignatureInvalid", "WholeDocument", "Invalid")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "FAIL")],
        "relation": "AGREE",
        "reason": "Midpoint flip corrupted embedded cert signature; crypto `-noverify`/`-nocert` succeeds while both our verifier and `openssl -CAfile` fail cert signature.",
    },
    {
        "file": "16_truncated_cms.pdf",
        "ours": [("Ok", "DerBoundsRejected", "MalformedCms", "NotEvaluated", "WholeDocument", "Invalid")],
        "pdfsig": ["FAIL"],
        "ossl": [("FAIL", "FAIL")],
        "relation": "AGREE",
        "reason": "All three reject truncated CMS; our pre-parse DER scanner catches zero padding as InvalidZeroTag before OpenSSL touches the bytes.",
    },
    {
        "file": "17_corrupted_signerinfo_sig.pdf",
        "ours": [("Ok", "Ok", "InvalidDigest", "Trusted", "WholeDocument", "Invalid")],
        "pdfsig": ["INVALID"],
        "ossl": [("FAIL", "FAIL")],
        "relation": "AGREE",
        "reason": "Flipped bit in SignerInfo.signature fails signature verification in all three.",
    },
    {
        "file": "18_corrupted_signed_attrs.pdf",
        "ours": [("Ok", "Ok", "InvalidDigest", "Trusted", "WholeDocument", "Invalid")],
        "pdfsig": ["INVALID"],
        "ossl": [("FAIL", "FAIL")],
        "relation": "AGREE",
        "reason": "Flipped digit in signedAttrs fails signature verification in all three.",
    },
    {
        "file": "19_corrupted_msg_digest_attr.pdf",
        "ours": [("Ok", "Ok", "InvalidDigest", "Trusted", "WholeDocument", "Invalid")],
        "pdfsig": ["DIGEST_MISMATCH"],
        "ossl": [("FAIL", "FAIL")],
        "relation": "AGREE",
        "reason": "Flipped bit in messageDigest attribute fails verification in all three.",
    },
    {
        "file": "20_weak_chain_rsa1024_ca.pdf",
        "ours": [("Ok", "Ok", "Intact", "WeakChain", "WholeDocument", "ValidWithWarnings")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "INTENTIONAL_DISAGREEMENT",
        "reason": "Default openssl cms (auth_level=1) and pdfsig -nocert accept an RSA-1024 intermediate CA; our auth_level=2 enforces WeakChain.",
    },
    {
        "file": "21_weak_chain_sha1_ca.pdf",
        "ours": [("Ok", "Ok", "Intact", "WeakChain", "WholeDocument", "ValidWithWarnings")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "INTENTIONAL_DISAGREEMENT",
        "reason": "Default openssl cms and pdfsig -nocert accept a SHA-1-signed intermediate CA; our auth_level=2 enforces WeakChain.",
    },
    {
        "file": "22_weak_chain_md5_ca.pdf",
        "ours": [("Ok", "Ok", "Intact", "WeakChain", "WholeDocument", "ValidWithWarnings")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "INTENTIONAL_DISAGREEMENT",
        "reason": "Default openssl cms and pdfsig -nocert accept an MD5-signed intermediate CA; our auth_level=2 enforces WeakChain.",
    },
    {
        "file": "23_two_signer_infos.pdf",
        "ours": [("Ok", "InvalidSignerInfoCount", "MalformedCms", "NotEvaluated", "WholeDocument", "Invalid")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "INTENTIONAL_DISAGREEMENT",
        "reason": "pdfsig and openssl cms accept multi-SignerInfo CMS; PDF signatures require exactly one SignerInfo, so our verifier refuses with InvalidSignerInfoCount.",
    },
    {
        "file": "24_missing_content_type.pdf",
        "ours": [("Ok", "Ok", "InvalidContentType", "Trusted", "WholeDocument", "Invalid")],
        "pdfsig": ["VALID"],
        "ossl": [("FAIL", "FAIL")],
        "relation": "INTENTIONAL_DISAGREEMENT",
        "reason": "Poppler pdfsig accepts signedAttrs missing content-type; our verifier and openssl reject it (ours with distinct InvalidContentType).",
    },
    {
        "file": "25_wrong_content_type.pdf",
        "ours": [("Ok", "Ok", "InvalidContentType", "Trusted", "WholeDocument", "Invalid")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "INTENTIONAL_DISAGREEMENT",
        "reason": "Both pdfsig and openssl cms accept non-id-data signed content-type OID 1.2.3.4.5; our verifier strictly binds content-type == id-data (InvalidContentType).",
    },
]

REAL_WORLD_EXPECTATIONS = [
    {
        "file": "rw_01_pyhanko_pkcs7_rsa2048.pdf",
        "ours": [("Ok", "Ok", "Intact", "Trusted", "WholeDocument", "VerifiedOffline")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "AGREE",
        "reason": "pyHanko 0.38.2 strict DER RSA-2048/SHA-256 adbe.pkcs7.detached agrees across all three.",
    },
    {
        "file": "rw_02_pyhanko_cades_ecdsa_p256.pdf",
        "ours": [("Ok", "Ok", "Intact", "Trusted", "WholeDocument", "VerifiedOffline")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "AGREE",
        "reason": "pyHanko 0.38.2 strict DER ECDSA P-256 ETSI.CAdES.detached agrees across all three.",
    },
    {
        "file": "rw_03_pyhanko_sha384_lf_tail.pdf",
        "ours": [("Ok", "Ok", "Intact", "Trusted", "WholeDocument", "VerifiedOffline")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "AGREE",
        "reason": "pyHanko 0.38.2 SHA-384 with 1-byte trailing LF is accepted as WholeDocument via <=4 B whitespace-tail tolerance.",
    },
    {
        "file": "rw_04_endesive_pkcs7_rsa2048.pdf",
        "ours": [("Ok", "Ok", "Intact", "Trusted", "WholeDocument", "VerifiedOffline")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "AGREE",
        "reason": "endesive 3.0.4 strict DER RSA-2048/SHA-256 agrees across all three.",
    },
    {
        "file": "rw_05_endesive_pkcs7_sha512.pdf",
        "ours": [("Ok", "Ok", "Intact", "Trusted", "WholeDocument", "VerifiedOffline")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "AGREE",
        "reason": "endesive 3.0.4 strict DER RSA-2048/SHA-512 agrees across all three.",
    },
    {
        "file": "rw_06_pdfbox_bc_der_rsa2048.pdf",
        "ours": [("Ok", "Ok", "Intact", "Trusted", "WholeDocument", "VerifiedOffline")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "AGREE",
        "reason": "Apache PDFBox 3.0.4 + BouncyCastle 1.80 explicit DER RSA-2048 agrees across all three.",
    },
    {
        "file": "rw_07_pdfbox_bc_der_ecdsa_p256.pdf",
        "ours": [("Ok", "Ok", "Intact", "Trusted", "WholeDocument", "VerifiedOffline")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "AGREE",
        "reason": "Apache PDFBox 3.0.4 + BouncyCastle 1.80 explicit DER ECDSA P-256 agrees across all three.",
    },
    {
        "file": "rw_08_pdfbox_bc_default_ber.pdf",
        "ours": [("IndefiniteLengthUnsupported", "NotInvoked", "UnsupportedEncoding", "NotEvaluated", "WholeDocument", "CannotVerify")],
        "pdfsig": ["VALID"],
        "ossl": [("PASS", "PASS")],
        "relation": "INTENTIONAL_DISAGREEMENT",
        "reason": "BouncyCastle default getEncoded() emits BER indefinite-length (0x30 0x80); pdfsig and openssl accept BER, whereas our strict DER gate reports UnsupportedEncoding with neutral CannotVerify badge (not red Invalid).",
    },
]


def check_suite(label: str, directory: str, expectations: list[dict], tool_path: str, helper_path: str, ca_bundle: str) -> None:
    print(f"\n=== Oracle Comparison: {label} ({len(expectations)} PDFs) ===")
    actual_pdfs = sorted(f for f in os.listdir(directory) if f.endswith(".pdf"))
    expected_pdfs = sorted(row["file"] for row in expectations)
    if actual_pdfs != expected_pdfs:
        raise AssertionError(
            f"Fixture inventory drift in {directory}: actual={actual_pdfs} vs expected={expected_pdfs}"
        )

    for row in expectations:
        pdf_path = os.path.join(directory, row["file"])
        our_json = run_our_tool(tool_path, helper_path, pdf_path, ca_bundle)
        our_tuples = [
            (
                s["extract_status"],
                s["error_code"],
                s["integrity"],
                s["trust_reason"],
                s["coverage"],
                s["badge"],
            )
            for s in our_json["signatures"]
        ]
        pdfsig_res = run_pdfsig_nocert(pdf_path)
        ossl_res = run_openssl_cms_oracle(pdf_path, ca_bundle)

        if our_tuples != row["ours"]:
            raise AssertionError(
                f"[{row['file']}] OUR verifier mismatch:\n  actual={our_tuples}\n  expected={row['ours']}"
            )
        if pdfsig_res != row["pdfsig"]:
            raise AssertionError(
                f"[{row['file']}] pdfsig oracle mismatch:\n  actual={pdfsig_res}\n  expected={row['pdfsig']}"
            )
        if ossl_res != row["ossl"]:
            raise AssertionError(
                f"[{row['file']}] openssl cms oracle mismatch:\n  actual={ossl_res}\n  expected={row['ossl']}"
            )

        print(
            f"  {row['file']:36s} | {row['relation']:24s} | ours={our_tuples[0][2]}/{our_tuples[0][3]}/{our_tuples[0][5]} | "
            f"pdfsig={pdfsig_res[0]} | ossl={ossl_res[0][0]}/{ossl_res[0][1]}"
        )


def main() -> int:
    if len(sys.argv) < 4:
        print("Usage: test_signature_oracle.py <sig_verify_tool> <pdf_sig_verifier> <fixtures_signatures_dir>", file=sys.stderr)
        return 2

    tool_path, helper_path, fix_dir = sys.argv[1], sys.argv[2], sys.argv[3]
    require_witnesses = os.environ.get("REDACT_REQUIRE_WITNESSES", "0") == "1"

    for witness in ("pdfsig", "openssl"):
        if shutil.which(witness) is None:
            msg = f"Required oracle witness '{witness}' not found on PATH"
            if require_witnesses:
                print(f"ERROR: {msg}", file=sys.stderr)
                return 1
            print(f"SKIPPED: {msg}")
            return 0

    # Print runtime OpenSSL versions for auditability.
    ver_res = subprocess.run([helper_path, "--version"], capture_output=True, text=True, check=True)
    ossl_cli_ver = subprocess.run(["openssl", "version"], capture_output=True, text=True, check=True)
    print(f"Helper: {ver_res.stdout.strip()} | Oracle CLI: {ossl_cli_ver.stdout.strip()}")

    # Verify SHA256SUMS for both synthetic fixtures (25 PDFs + 2 root certs) and real-world corpus (8 PDFs).
    verify_sha256sums(fix_dir, expected_count=27)
    rw_dir = os.path.join(fix_dir, "real_world")
    verify_sha256sums(rw_dir, expected_count=8)

    # Concatenate both test root CAs into a temporary PEM bundle.
    with tempfile.NamedTemporaryFile(mode="wb", suffix=".pem", delete=False) as tf:
        for root_name in ("root.crt", "root_t59.crt"):
            tf.write(open(os.path.join(fix_dir, root_name), "rb").read())
            tf.write(b"\n")
        ca_bundle = tf.name

    try:
        check_suite("Promoted Synthetic Fixtures (01..25)", fix_dir, SYNTHETIC_EXPECTATIONS, tool_path, helper_path, ca_bundle)
        check_suite("Real-World Producer Corpus (rw_01..rw_08)", rw_dir, REAL_WORLD_EXPECTATIONS, tool_path, helper_path, ca_bundle)
    finally:
        os.unlink(ca_bundle)

    print("\nALL SIGNATURE ORACLE COMPARISONS PASSED!")
    return 0


if __name__ == "__main__":
    sys.exit(main())

# RFC: Digital Signature Verification (T56)

Status: **DESIGN ACCEPTED — SLICE 1 COMPLETE (T57–T63); SLICE 2 DEFERRED.** Slice 1a is complete across T57 (pure structure library under `include/sig/` and `src/sig/`), T58 (sandboxed `pdf_sig_verifier` helper, runner library, OpenSSL verification, and fuzz harnesses), and T59 (chain `auth_level=2`/`WeakChain`, single-`SignerInfo`, `content-type == id-data`, whitespace-tail tolerance, `pdfsig`/`openssl cms` oracle comparison, 3-producer real-world corpus, and dual OpenSSL 3.0/3.5 Flatpak CI verification). Slice 1b is complete across T60 (`CannotVerify` vs red `Invalid` vocabulary split, helper protocol v2, `--default-ca-path` + `discoverCaBundle`, and engine/IPC v22 signature metadata call), T61 (open-descriptor `FileIdentity` binding, `WorkerClient::openDocumentFromFd*`, off-thread cancellable `SignatureVerificationService` with `QCryptographicHash` and race-free `open`+`fstat` CA descriptor passing, `PdfViewerWidget` backend integration, Windows stub, and Flatpak OpenSSL 3.5 orchestrator verification), T62 (pure Qt-free `SignatureDisplaySanitizer`, accessible `SignaturesPanelWidget` dock tab and status-bar badge, default-on `View > Verify Signatures`, and `docs/screenshots/signatures.png`), and T63 (pure Qt-free `SignatureImpactAdvisor`, metadata-only signature count/DocMDP availability without verification, status-aware plain-text warnings across Save, Save As, save-before-close, Organize, Split, Export Flattened, Redaction, and non-blocking first-edit info bar, plus parity matrix and changelog updates). Slice 2 items (bounded BER indefinite-length support, embedded offline revocation, CAdES `signingCertificateV2`, user-managed CA import, optional DocMDP diff inspection, and `ETSI.RFC3161` `DocTimeStamp`) are listed below.
Scope: Read-only cryptographic verification of embedded PDF digital signatures (integrity, algorithm policy, offline system-root chain validation, RFC 3161 timestamp inspection, ByteRange wrapping defenses, and post-signing modification detection) built on process isolation and fail-closed validation.

---

## 1. Empirical Spike Findings (`tests/spikes/sig_verify_spike.cpp`, `tests/spikes/make_sig_fixtures.py`)

All spike experiments were executed in WSL2 (Ubuntu 24.04, OpenSSL `3.0.13`, Poppler `pdfsig` `24.02.0`) and inside the pinned Flatpak KDE `6.10` runtime/SDK (`org.kde.Platform//6.10`, `org.kde.Sdk//6.10`, OpenSSL `3.5.7`) against pinned PDFium (`chromium/8100`).

### 1.1 PDFium Signature API Availability (`chromium/8100`)

Inspection of `fpdf_signature.h` and `nm -D libpdfium.so` confirms all eight public signature APIs are compiled and exported (`T` symbols) in the pinned Linux binary:

| PDFium Symbol (`fpdf_signature.h`) | Exported in `chromium/8100` | Observed Signature & Fixture Behavior |
| :--- | :--- | :--- |
| `FPDF_GetSignatureCount` | **Yes** (`T`) | Returns `1` on single-signed fixtures, `2` on `13_two_sequential_sigs.pdf`, `0` on unsigned PDFs, `-1` on error. |
| `FPDF_GetSignatureObject` | **Yes** (`T`) | Returns borrowed `FPDF_SIGNATURE` handle valid until `FPDF_CloseDocument`. |
| `FPDFSignatureObj_GetContents` | **Yes** (`T`) | Returns decoded DER bytes of `/Contents` (including zero-padding from the hex placeholder if present; `8192` bytes on our fixtures). |
| `FPDFSignatureObj_GetByteRange` | **Yes** (`T`) | Returns 4 signed 32-bit `int` values (`[off0, len0, off1, len1]`), e.g. `[0, 692, 17078, 347]`. **Caveat:** 32-bit `int` overflows above `2 GiB`; our existing `512 MiB` streaming cap keeps all valid offsets safely in range. |
| `FPDFSignatureObj_GetSubFilter` | **Yes** (`T`) | Returns 7-bit ASCII NUL-terminated string (e.g. `adbe.pkcs7.detached`). |
| `FPDFSignatureObj_GetReason` | **Yes** (`T`) | Returns UTF-16LE NUL-terminated string (e.g. `"T56 Spike Verification"`, `"First Signer"`, `"Second Signer"`). |
| `FPDFSignatureObj_GetTime` | **Yes** (`T`) | Returns 7-bit ASCII NUL-terminated PDF date string (e.g. `D:20261209120000Z`). |
| `FPDFSignatureObj_GetDocMDPPermission` | **Yes** (`T`) | Returns `1` on `14_docmdp_cert_p1.pdf` (`/TransformMethod /DocMDP /P 1`), `0` when absent. |

Raw symbol dump (`nm -D libpdfium.so | grep -i signature`):

```text
00000000003b9af0 T FPDFSignatureObj_GetByteRange
00000000003b9a20 T FPDFSignatureObj_GetContents
00000000003b9ed0 T FPDFSignatureObj_GetDocMDPPermission
00000000003b9cb0 T FPDFSignatureObj_GetReason
00000000003b9be0 T FPDFSignatureObj_GetSubFilter
00000000003b9dc0 T FPDFSignatureObj_GetTime
00000000003b9750 T FPDF_GetSignatureCount
00000000003b9970 T FPDF_GetSignatureObject
```

### 1.2 Candidate CMS Libraries (Audited Inside `org.kde.Platform//6.10` & `org.kde.Sdk//6.10`)

Verified empirically via `flatpak run --command=sh org.kde.Platform//6.10` and `org.kde.Sdk//6.10`:

| Library | License | In KDE `6.10` Flatpak Runtime / SDK? | CMS / RFC 3161 Capability | Notable ASN.1 / CMS CVE History | Hard Pre-Parse Input Limits? |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **OpenSSL 3** (`libcrypto.so.3`) | Apache-2.0 | **Yes** (`3.5.7`, `pkg-config libcrypto` / `openssl`, also `3.0.13` on Ubuntu 24.04 CI) | Full detached `CMS_verify`, `PKCS7_verify`, `X509_STORE`, `TS_TST_INFO` (RFC 3161), RSA-PSS & ECDSA | Extensive historical record (e.g. CVE-2022-3602/3786 X.509 buffer overrun, CVE-2023-0286 X.400 type confusion, CVE-2023-5678, CVE-2025-9230 CMS PWRI) — mandates sandbox + pre-parse bounds + fuzzing | **Yes via wrapper**: caller size cap + custom DER depth/length scanner before `d2i_CMS_ContentInfo` (plus built-in `ASN1_PARSE_MAXDEPTH`) |
| **NSS** (`libnss3.so`, `libsmime3.so`) | MPL-2.0 | **Yes** (`3.101.4`), not preinstalled in Ubuntu 24.04 CI (`libnss3-dev` absent) | Full CMS/PKCS#7 (`NSS_CMSMessage_CreateFromDER`, used by Poppler `pdfsig`) | Notable DER/ASN.1 memory bugs (e.g. CVE-2021-43527 Big-DER heap overflow in `VFY_VerifyDataDirect`, CVE-2023-4421) | Wrapper pre-parse possible, but `NSS_NoDB_Init` dynamically `dlopen`s softoken/freebl modules, complicating strict Landlock/seccomp confinement |
| **GnuTLS** (`libgnutls.so.30`) | LGPL-2.1+ | **Yes** (`3.8.13`), not preinstalled in Ubuntu 24.04 CI | Basic PKCS#7 (`gnutls_pkcs7_verify`); weak RFC 3161 & CAdES attribute ergonomics | `libtasn1` DoS / bounds bugs (e.g. CVE-2024-12133, CVE-2025-13151) | Wrapper pre-parse possible, but weaker CMS/timestamp API forces custom ASN.1 parsing |
| **mbedTLS** | Apache-2.0 / GPL-2.0+ | **No** (`libmbed*` absent; `pkg-config mbedtls` not found) | Minimal PKCS#7; lacks full detached CMS / CAdES / RFC 3161 verification | Lower CMS exposure mainly due to narrow CMS feature set | Would require vendoring/building in Flatpak and writing CMS/RFC 3161 layers from scratch |

### 1.3 Prototype Verification Matrix vs. External Oracles (`pdfsig` and `openssl cms -verify -binary`)

Generated via `python3 tests/spikes/make_sig_fixtures.py --out-dir /var/tmp/t56_fixtures` (19 PDF fixtures, test PKI Root CA `T56 Spike Test Root CA`, RSA-2048/1024, ECDSA P-256, and RFC 3161 TSA).

> **Important oracle finding:** Running `openssl cms -verify` *without* `-binary` canonicalizes `\n` to `\r\n` on the detached ByteRange content and produces false `content verify error` failures on valid PDF signatures. Both our C++ spike (`CMS_BINARY`) and the OpenSSL CLI oracle (`-binary`) must verify exact raw bytes.

| Fixture | Spike (`sig_verify_spike` + Test Root CA) | `pdfsig -nocert` (Poppler `24.02.0`) | `openssl cms -verify -binary` (`-noverify` / `-CAfile root.crt`) |
| :--- | :--- | :--- | :--- |
| `01_valid.pdf` | `integrity=VALID`, `trust=TRUSTED_OFFLINE`, `coverage=FULL_FILE` | `Signature is Valid.` (`Total document signed`) | `OK` / `OK` |
| `02_tampered_content.pdf` | `integrity=DIGEST_OR_SIG_INVALID`, `trust=TRUSTED_OFFLINE` | `Digest Mismatch.` | `content verify error` / `content verify error` |
| `03_appended_incremental.pdf` | `integrity=VALID`, `trust=TRUSTED_OFFLINE`, `coverage=MODIFIED_AFTER_SIGNING(+181B)` | `Signature is Valid.` (no `Total document signed`) | `OK` / `OK` |
| `04_wrapping_mismatch.pdf` | **`integrity=WRAPPING_GAP_MISMATCH`**, `trust=REJECTED`, `coverage=UNVERIFIED_BYTERANGE` | **`Signature is Valid.`** (did not reject 4-byte gap mismatch!) | `GAP_NOT_HEX (len=16390)` |
| `05_expired_cert.pdf` | `integrity=VALID`, `trust=UNTRUSTED(certificate has expired)` | `Signature is Valid.` (`-nocert`) | `OK` / `Verify error: certificate has expired` |
| `06_not_yet_valid_cert.pdf` | `integrity=VALID`, `trust=UNTRUSTED(certificate is not yet valid)` | `Signature is Valid.` (`-nocert`) | `OK` / `Verify error: certificate is not yet valid` |
| `07_self_signed.pdf` | `integrity=VALID`, `trust=UNTRUSTED(self-signed certificate)` | `Signature is Valid.` (`-nocert`) | `OK` / `Verify error: self-signed certificate` |
| `08_wrong_key_usage.pdf` | `integrity=VALID`, **`trust=INVALID_KEY_USAGE`** | `Signature is Valid.` (`-nocert`) | `OK` / `OK` (`-purpose any`) |
| `09_sha1_sig.pdf` | **`integrity=VALID_WEAK_SHA1`**, `trust=TRUSTED_OFFLINE` | `Signature is Valid.` (`SHA1`) | `OK` / `OK` |
| `10_md5_sig.pdf` | **`integrity=CRYPTO_OK_BUT_REJECTED_MD5`** | `Digest Mismatch.` (`MD5`) | `OK` / `OK` |
| `11_unsupported_rsa1024.pdf` | **`integrity=CRYPTO_OK_BUT_REJECTED_RSA_BITS_1024`** | `Signature is Valid.` (`SHA-256`) | `OK` / `OK` |
| `12_rfc3161_timestamped.pdf` | `integrity=VALID`, `trust=TRUSTED_OFFLINE`, **`ts=VERIFIED_TRUSTED(...)`** | `Signature is Valid.` | `OK` / `OK` |
| `13_two_sequential_sigs.pdf` | `SIG[0]` (RSA-2048): `VALID`, **`coverage=EXTENDED_BY_LATER_SIG`**; `SIG[1]` (ECDSA P-256): `VALID`, `coverage=FULL_FILE` | Sig #1 `Valid`; Sig #2 `Valid` (`Total document signed`) | `[0] OK/OK`; `[1] OK/OK` |
| `14_docmdp_cert_p1.pdf` | `docMDP=1`, `integrity=VALID`, `trust=TRUSTED_OFFLINE`, `coverage=FULL_FILE` | `Signature is Valid.` (`Total document signed`) | `OK` / `OK` |
| `15_corrupted_cms.pdf` | `integrity=VALID`, `trust=UNTRUSTED(certificate signature failure)` *(midpoint bit flip hit embedded cert signature)* | `Signature is Valid.` (`-nocert`) | `OK` / `Verify error: certificate signature failure` |
| `16_truncated_cms.pdf` | `integrity=CMS_PARSE_ERROR`, `trust=UNVERIFIED` | `Internal Error (0): Input couldn't be parsed as a CMS signature` / `Unknown Validation Failure.` | `asn1_d2i_read_bio:not enough data` |
| `17_corrupted_signerinfo_sig.pdf` | **`integrity=DIGEST_OR_SIG_INVALID`**, `trust=TRUSTED_OFFLINE` *(1-bit flip in `SignerInfo.signature`)* | **`Signature is Invalid.`** | `CMS_SignerInfo_verify:verification failure` / same |
| `18_corrupted_signed_attrs.pdf` | **`integrity=DIGEST_OR_SIG_INVALID`**, `trust=TRUSTED_OFFLINE` *(1-digit flip in `signingTime` inside `signedAttrs`; DER remains valid)* | **`Signature is Invalid.`** | `CMS_SignerInfo_verify:verification failure` / same |
| `19_corrupted_msg_digest_attr.pdf` | **`integrity=DIGEST_OR_SIG_INVALID`**, `trust=TRUSTED_OFFLINE` *(1-bit flip in `messageDigest` attribute OCTET STRING)* | **`Digest Mismatch.`** | `CMS_SignerInfo_verify:verification failure` / same |

### 1.4 Hostile ASN.1 / CMS Input Behavior Under ASan + UBSan

Compiled with `-DENABLE_SANITIZERS=asan` (`ASAN_OPTIONS=detect_leaks=1:abort_on_error=1`, `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`) and fed 403 hostile blobs (`nested_depth_150.der`, `nested_depth_1000.der`, `oversized_4mb.der`, 200 random blobs, 200 bit-flipped/truncated CMS mutations):

```text
HOSTILE_SUMMARY total=403 rejected_preparse_bounds=274 cms_parse_error=71 other_rejected=58 elapsed_ms=172.67 peak_rss_kb=54080
```

- **Crashes:** `0`
- **Hangs:** `0` (`172.67 ms` total, `~0.43 ms` per blob)
- **ASan / LSan / UBSan errors:** `0`
- **Peak RSS:** `54,080 KiB` (`~52.8 MiB`, including ASan shadow overhead)
- **Pre-parse rejection:** `274/403` hostile blobs (including `oversized_4mb.der`, `nested_depth_150.der`, and `nested_depth_1000.der`) were rejected by `checkDerBounds()` before OpenSSL ever saw a single byte.

### 1.5 Sandbox Feasibility & Default CA Paths (Host Landlock & Flatpak `org.kde.Platform//6.10`)

Compiled inside `org.kde.Sdk//6.10` against runtime `OpenSSL 3.5.7` and executed inside both host Linux Landlock and `flatpak run org.kde.Platform//6.10`:

```text
# Host Linux Landlock:
SANDBOX_MODE=--sandbox-fd probe_etc_passwd=BLOCKED
SANDBOX_PDFIUM sig_count=1
SANDBOX_VERIFY integrity=VALID trust=TRUSTED_OFFLINE ts=NONE
SANDBOX_MODE=--sandbox-sysstore probe_etc_passwd=BLOCKED
SANDBOX_PDFIUM sig_count=1
SANDBOX_VERIFY integrity=VALID trust=UNTRUSTED(unable to get local issuer certificate) ts=NONE

# Inside Flatpak org.kde.Platform//6.10:
SANDBOX_MODE=--sandbox-fd probe_etc_passwd=BLOCKED
SANDBOX_PDFIUM sig_count=1
SANDBOX_VERIFY integrity=VALID trust=TRUSTED_OFFLINE ts=NONE
SANDBOX_MODE=--sandbox-sysstore probe_etc_passwd=BLOCKED
SANDBOX_PDFIUM sig_count=1
SANDBOX_VERIFY integrity=VALID trust=UNTRUSTED(unable to get local issuer certificate) ts=NONE

# OpenSSL compiled-in default CA paths (X509_get_default_cert_file):
# Ubuntu 24.04 (OpenSSL 3.0.13): /usr/lib/ssl/cert.pem -> /etc/ssl/certs/ca-certificates.crt (exists=True)
# Flatpak org.kde.Platform//6.10 (OpenSSL 3.5.7): /etc/pki/tls/cert.pem -> /etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem (exists=True, 146 roots, 223,752 bytes)
```

Passing a **pre-opened read-only CA bundle FD** (`--sandbox-fd`) required **zero** additional Landlock filesystem rules and **zero** extra syscalls beyond the worker's existing seccomp allowlist (`pread`, memory allocation, `getrandom`/entropy if needed; verification is deterministic and needs no sockets or `execve`).

---

## 2. Architectural Decisions & Recommendations

### Decision 1: Status Vocabulary & Exact User-Facing Wording

**Recommendation:** Never collapse verification into a single misleading "Green Check = Legally Valid" badge. Separate six orthogonal axes in the IPC data model and UI:

| Dimension | Enum Values | Exact User-Facing Wording |
| :--- | :--- | :--- |
| **1. Integrity** | `Intact`, `InvalidDigest`, `WrappingMismatch`, `MalformedCms`, `InvalidContentType`, `WeakSha1`, `WeakKey`, `UnsupportedEncoding`, `UnsupportedLegacyCms`, `UnsupportedSubFilter`, `UnsupportedAlgorithm`, `WeakAlgorithm`, `DocumentChangedOnDisk` | `"Signed bytes intact"` / `"Document was altered or signature is corrupt"` / `"Invalid signature structure (ByteRange mismatch)"` / `"Signature data is malformed or corrupt"` / `"Signature signed content-type attribute is missing or invalid"` / `"Signature uses deprecated SHA-1 digest"` / `"Signature is intact, but uses a weak signing key (below minimum key strength)"` / `"Signature uses an unsupported encoding (non-DER / BER) that this viewer cannot verify — this does not mean the signature is invalid"` / `"Signature uses a legacy CMS format without signed attributes that this viewer cannot verify — this does not mean the signature is invalid"` / `"Signature uses an unsupported signature format (SubFilter) that this viewer cannot verify — this does not mean the signature is invalid"` / `"Signature uses an unsupported cryptographic algorithm that this viewer cannot verify — this does not mean the signature is invalid"` / `"Signature uses a weak algorithm (MD5) that this viewer does not verify — this does not mean the signature is invalid"` / `"Document changed on disk — signatures cannot be verified; reopen the document to verify (this does not mean the signature is invalid)"` |
| **2. Signer Trust** | `TrustedSystemRoot`, `UnknownIssuer`, `SelfSigned`, `ExpiredAtEvalTime`, `NotYetValidAtEvalTime`, `InvalidKeyUsage`, `ChainError`, `WeakChain`, `NotEvaluated`, `CertSignatureInvalid` | `"Signer certificate chains to system roots"` / `"Signer identity could not be verified (issuer not in system trust store)"` / `"Self-signed certificate (untrusted)"` / `"Signer certificate expired at evaluation time"` / `"Signer certificate not yet valid at evaluation time — check your system clock"` / `"Certificate is not authorized for signing"` / `"Certificate chain could not be validated"` / `"Certificate chain uses a weak key or digest algorithm"` / `"Certificate trust was not evaluated"` / `"Certificate signature is cryptographically invalid"` |
| **3. Revocation** | `NotCheckedOffline` (Slice 1); future Slice 2: `CheckedEmbeddedGood`, `CheckedEmbeddedRevoked` | `"Revocation status not checked (offline verification only)"` |
| **4. Signing Time & Evaluation Basis** | `VerifiedTimestamp(utc)`, `ClaimedTimeOnly(str)`, `UntrustedTimestamp`, `None` + explicit `evalTimeBasis` (`VerifiedTimestamp` vs `CurrentSystemTime`) | `"Verified timestamp: <UTC> (TSA trusted; certificate validity evaluated at this timestamp)"` / `"Claimed signing time: <time> (unverified; certificate validity evaluated at current system time)"` |
| **5. Coverage** | `WholeDocument`, `ExtendedByLaterTrustedSignature(laterSignerCn)`, `ExtendedByLaterUntrustedSignature(laterSignerCn)`, `ModifiedAfterSigning(uncoveredBytes)` | `"Covers the entire document"` / `"Signed revision intact; extended by a later trusted signature from <sanitized CN>"` / `"Signed revision intact; extended by a later untrusted signature from <sanitized CN>"` / `"Signed revision intact, but <N> uncovered bytes follow the last intact signature"` |
| **6. Top-Level Badge** | **`VerifiedOffline`** (green/info: `Intact` + `TrustedSystemRoot` + (`WholeDocument` or `ExtendedByLaterTrustedSignature`) + `signatureCount <= 64` + file identity unchanged), **`ValidWithWarnings`** (amber: `Intact`, `WeakSha1`, or `WeakKey` with any of `UnknownIssuer`, `SelfSigned`, `ExpiredAtEvalTime`, `NotYetValidAtEvalTime`, `InvalidKeyUsage`, `ChainError` (depth/CA constraint), `WeakChain`, `WeakSha1`, `WeakKey`, `ExtendedByLaterUntrustedSignature`, `ModifiedAfterSigning`, or `signatureCount > 64`), **`CannotVerify`** (neutral: `UnsupportedEncoding`, `UnsupportedLegacyCms`, `UnsupportedSubFilter`, `UnsupportedAlgorithm`, `WeakAlgorithm` (MD5), `DocumentChangedOnDisk`, `NotEvaluated`, or any unknown out-of-range enum fallback when no provably broken failure is present), **`Invalid`** (red: `InvalidDigest`, `WrappingMismatch`, `MalformedCms`, `InvalidContentType`, zero or multiple `SignerInfo`, `CertSignatureInvalid`, `CheckedEmbeddedRevoked`, `UnverifiedByteRange`) | Badge labels: `"Signature intact (offline check)"`, `"Signature intact, with warnings"`, `"Signature cannot be verified"`, `"Signature invalid"`. Every `CannotVerify` reason states explicitly that *"this does not mean the signature is invalid"*, and an invalid integrity status always overrides certificate trust. Every badge tooltip/panel header repeats: *"Offline check only — revocation is not checked."* |

- **Certificate validity & clock rules:** Many legitimate archived PDFs carry certificates that expired after signing, and a misconfigured system clock can make valid certificates appear not yet valid. Both `ExpiredAtEvalTime` and `NotYetValidAtEvalTime` therefore map to **amber (`ValidWithWarnings`)**, never red `Invalid` (`NotYetValidAtEvalTime` includes the hint `"check your system clock"`), and the panel always prints the exact evaluation time basis (`"Evaluated at current system time (<UTC>)"` vs. `"Evaluated at verified RFC 3161 timestamp (<UTC>)"`). When a verified, trusted RFC 3161 timestamp token is present, `pdf_sig_verifier` evaluates certificate validity at the timestamp's `genTime` (`X509_VERIFY_PARAM_set_time`). A **claimed signing time** (PDF `/M` or CMS `signingTime`) is attacker-controlled and **must never** be used to excuse an expired or not-yet-valid certificate.
- **Hidden-signature cap rule:** If a document contains more than `64` signatures (`kMaxSignaturesPerDocument`), only the first 64 are verified and the top-level badge is forced to **amber (`ValidWithWarnings`)**, never green, because an attacker could hide a broken or hostile signature beyond the cap.

### Decision 2: Execution Boundary (`pdf_worker`, UI Process, and Dedicated Minimal Helper)

**Recommendation:** Keep `libcrypto` completely out of both `pdf_worker` and the UI process, compute all ByteRange digests and `/Contents` extraction in the **UI process**, and run CMS/ASN.1 cryptographic parsing and X.509 chain verification in a **dedicated minimal helper process (`pdf_sig_verifier`)**.

- **Architecture:**
  1. `pdf_worker` (which runs PDFium) contributes **only** the signature count, each signature's `ByteRange` integers (`[off0, len0, off1, len1]`), and PDF dictionary metadata (`SubFilter`, `Reason`, claimed `Time`, `DocMDP`). It links **zero** `libcrypto` and computes **zero** digests.
  2. **Bound to the opened file descriptor (no path re-open TOCTOU):** When opening a document, the UI retains an `O_RDONLY` file descriptor for the opened PDF (alongside the descriptor passed to `pdf_worker`) and records its `fstat()` identity `(st_dev, st_ino, st_size, st_mtim)`. During verification, a **cancellable background worker thread** (off the Qt GUI thread) checks `fstat()` before and after hashing against the open-time values, enforces all structural ByteRange invariants (`fileSize <= 512 MiB`, `off0 == 0`, `len0 > 0`, single `<hex>` gap `[off0 + len0, off1)`, `off1 + len1 <= fileSize`), reads and hex-decodes the raw `/Contents` DER blob directly from that descriptor, and computes bounded-memory `SHA-1`, `SHA-256`, `SHA-384`, and `SHA-512` digests over `64 KiB` `pread()` reads using **`QCryptographicHash`** (already built into Qt Core). If `(st_dev, st_ino, st_size, st_mtim)` changed before or after hashing, verification fails closed with `"Document changed on disk — signatures not verified"`. After an incremental save, the UI refreshes its retained descriptor/stat snapshot and re-verifies the newly saved file.
  3. The UI resolves and opens the system CA bundle read-only (`O_RDONLY`) and invokes `pdf_sig_verifier`, passing ONLY:
     - the UI-extracted raw CMS DER blob (pre-capped `<= 256 KiB`),
     - the UI-computed ByteRange digest map (`SHA-256`, `SHA-384`, `SHA-512`, `SHA-1`), and
     - the pre-opened `O_RDONLY` CA bundle FD via `SCM_RIGHTS`.
  4. `pdf_sig_verifier` links **only** `libcrypto.so.3` (zero PDFium, zero Qt GUI, zero `/dev/shm` shared memory, zero font/fontconfig access, empty Landlock ruleset denying **all** filesystem opens, strict seccomp BPF, strict `RLIMIT_AS` and `RLIMIT_CPU`). It **never sees document content**.
- **Trade-off analysis:** A separate helper adds one small binary target and bounded IPC glue (~300 lines), in exchange for:
  - A zero-day in OpenSSL's ASN.1/CMS parser cannot read the open PDF's confidential pages, form data, passwords, or `/dev/shm` tiles held in `pdf_worker`.
  - A compromised `pdf_worker` **cannot forge `"Intact"`** because the UI independently reads the real file bytes, extracts the `/Contents` gap, hashes the ByteRange slices with `QCryptographicHash`, and validates the structural invariants.
  - `pdf_worker`'s Landlock allowlist stays completely unchanged, and crashes or hangs in CMS parsing do not kill the live rendering worker or discard unsaved `EditLog` state.

#### Trust & Threat-Model Analysis (`pdf_worker` Trust Boundary)

For threat-model entry **T24**, signature verification explicitly separates what does and does not depend on trusting `pdf_worker`:

- **Does NOT depend on trusting `pdf_worker` (enforced by UI + `pdf_sig_verifier`):**
  - Open-time file binding (`fstat()` `(st_dev, st_ino, st_size, st_mtim)` verified on the retained open descriptor before and after hashing, preventing path-swap TOCTOU attacks).
  - ByteRange ordering, non-overlap, `off0 == 0`, file-bounds, and exact `<hex>` `/Contents` gap invariants (enforced by the UI directly against the retained open descriptor).
  - ByteRange digests (`QCryptographicHash` in the UI over raw file bytes), CMS ASN.1 bounds, cryptographic signature validity, algorithm policy, certificate chain / KeyUsage / expiry evaluation, RFC 3161 timestamp validation, and multi-signature / trailing-byte coverage arithmetic.
  - Consequently, a compromised `pdf_worker` **cannot** forge `"Intact"`, forge a trusted signer chain, tamper with signed bytes unnoticed, or conceal trailing bytes beyond a reported ByteRange.
- **DOES depend on trusting `pdf_worker` (residual trust assumptions to document in T24):**
  1. **Signature enumeration / omission:** `pdf_worker` reports `FPDF_GetSignatureCount` and each signature's `ByteRange` tuple. A compromised worker could return `0` signatures (suppressing the signature banner entirely) or omit an earlier broken signature from a multi-signature document.
  2. **Non-CMS PDF dictionary metadata:** `/Reason`, claimed `/M` time, `/SubFilter` label, and `/DocMDP` permission integer are parsed by PDFium outside the signed CMS blob. Mitigations: sanitize all worker strings against Unicode/BiDi spoofing, never trust claimed `/M` time for certificate validity, and validate CMS content type and algorithms directly inside `pdf_sig_verifier`.
  3. **Visual-vs-signed parity ("what you see vs. what was signed"):** `pdf_worker` renders page pixels while the UI hashes on-disk PDF bytes; a compromised renderer could theoretically display pixels that differ from the intact signed bytes (the baseline renderer trust boundary already documented in T1–T5, restated explicitly for signatures in T24).

### Decision 3: Library Choice, Hard Input Limits, Algorithm Policy & Error Reporting

**Recommendation:** Use **OpenSSL 3 (`libcrypto.so.3`)**, dynamically linked against the platform/Flatpak runtime (`OpenSSL 3.5.7` in `org.kde.Platform//6.10`, `3.0.13` in Ubuntu 24.04 CI).

- **Hard input limits (enforced BEFORE OpenSSL parsing in `pdf_sig_verifier` and before IPC send in the UI):**
  - `kMaxSignaturesPerDocument = 64` (documents with >64 signatures verify the first 64 and force the badge to **amber (`ValidWithWarnings`)**, never green, reporting that additional signatures were not checked).
  - `kMaxCmsBlobBytes = 256 * 1024` (`256 KiB`; larger `/Contents` rejected as `CmsTooLarge`).
  - `kMaxAsn1NestingDepth = 32` (enforced by a zero-allocation depth-counted DER pre-scanner before `d2i_CMS_ContentInfo`).
  - `kMaxCertsPerSignature = 32`, exactly `1` `SignerInfo` per CMS (`InvalidSignerInfoCount` for zero or `> 1`), `kMaxChainDepth = 10` (`X509_VERIFY_PARAM_set_depth`), `auth_level = 2` (`kVerifierCertAuthLevel`).
  - Per-verification wall-clock budget: `5,000 ms` per signature (`15,000 ms` per document) monitored by a UI watchdog; timeout terminates `pdf_sig_verifier` cleanly without hanging the UI.
- **Algorithm policy (fail-closed, distinguishing broken vs unverifiable vs weak):**
  - **Digests:** Allow `SHA-256`, `SHA-384`, `SHA-512`. Flag `SHA-1` as `WeakSha1` (amber `ValidWithWarnings`, never green). Report `MD5` as `WeakAlgorithm` (`CannotVerify` — the UI does not compute MD5 digests, so integrity cannot be judged, and the text states this does not mean the signature is invalid). Report unknown/other digests (e.g. `RIPEMD-160`) as `UnsupportedAlgorithm` (`CannotVerify`).
  - **Public keys:** Allow `RSA` and `RSA-PSS` with modulus `>= 2048` bits (cap `<= 8192` bits to prevent DoS), and `ECDSA` on `P-256` (`prime256v1`) and `P-384` (`secp384r1`). Weak signer keys (`RSA < 2048` such as `RSA-1024`, or EC `< 256` bits) still undergo full content-type, `messageDigest`, and `CMS_SignerInfo_verify` checks: if tampered, integrity fails red (`InvalidDigest`/`InvalidContentType`); if cryptographically intact, integrity reports `WeakKey` (amber `ValidWithWarnings`, never green and never `CannotVerify`). Unsupported key algorithms/curves (e.g. ECDSA P-521, DSA) report `UnsupportedAlgorithm` (`CannotVerify`).
  - **Key usage:** If `KeyUsage` extension is present on the signer leaf, require `digitalSignature` or `nonRepudiation` (`contentCommitment`). For RFC 3161 TSA certificates, require `X509_PURPOSE_TIMESTAMP_SIGN`.
- **Failure reporting:** Every rejection maps to a typed enum (`SignatureVerifyError`), never silently ignored and never surfacing raw OpenSSL internal file/line strings to users.

### Decision 4: ByteRange & Signature-Wrapping Defenses + Bounded-Memory Hashing

**Recommendation:** Enforce strict structural invariants directly in the **UI process** over the **retained open-time `O_RDONLY` file descriptor** before hashing or sending anything to `pdf_sig_verifier`:

1. **Open-time file identity check:** Verify `fstat()` `(st_dev, st_ino, st_size, st_mtim)` on the retained descriptor before starting and again after hashing completes against the snapshot recorded when the document was opened (or after an incremental save, which refreshes the descriptor and triggers re-verification). On any mismatch, abort verification and report `"Document changed on disk — signatures not verified"`.
2. Worker-supplied `ByteRange` must contain exactly `4` non-negative integers `[off0, len0, off1, len1]`.
3. Require `fileSize <= 512 MiB` (matching `RenderWorker` streaming bounds and preventing 32-bit `int` overflow in `FPDFSignatureObj_GetByteRange`), `off0 == 0`, `len0 > 0`, `off0 + len0 < off1`, and `off1 + len1 <= fileSize`.
4. **Exact `/Contents` gap check (wrapping defense):** The UI reads bytes `[off0 + len0, off1)` directly from the retained descriptor via `pread()`. Assert the slice begins with `<`, ends with `>`, contains only ASCII hex digits and PDF whitespace, and hex-decodes cleanly (and optionally matches `FPDFSignatureObj_GetContents` when cross-checked). As proven by `04_wrapping_mismatch.pdf`, Poppler `pdfsig -nocert` missed a 4-byte gap mismatch while this check rejected it deterministically (`WRAPPING_GAP_MISMATCH`).
5. **Off-GUI-thread, cancellable, bounded-memory hashing (`QCryptographicHash`):** Hashing up to `512 MiB` across four algorithms (`Sha256`, `Sha384`, `Sha512`, `Sha1`) must run on a **background worker thread** (never on the Qt GUI thread) using `64 KiB` `pread()` chunks and checking an atomic cancellation token between chunks so closing or switching documents cancels immediately. Memory stays strictly `O(1)` and `libcrypto` stays out of both the UI and `pdf_worker`.

### Decision 5: Modification Detection, Multi-Signature Coverage & DocMDP Scope

**Recommendation:**
- **Multi-signature coverage & later-signer trust (no false alarms and no untrusted-extension bypass):** Let `end_i = off1_i + len1_i` for each signature `i` with valid ByteRange (`off0_i == 0`), and let `maxIntactEnd` be the largest `end_j` among all **intact** signatures (`Intact` or `WeakSha1` with valid ByteRange).
  - If `end_i == fileSize`: coverage is **`WholeDocument`**.
  - Else if `maxIntactEnd == fileSize` and `maxIntactEnd > end_i`: a later intact signature `j` covers `[0, fileSize)` including all bytes appended after signature `i`. Check whether **all covering later signature(s)** reaching end-of-file are also **trusted** (`Intact` + `TrustedSystemRoot` + valid KeyUsage + valid at evaluation time, not `WeakSha1`):
    - If trusted: coverage is **`ExtendedByLaterTrustedSignature(laterSignerCn)`** (eligible for green `VerifiedOffline`, as in `13_two_sequential_sigs.pdf`, while naming the later signer in the panel).
    - If untrusted (for example, an attacker appended a revision and signed it with a self-signed or untrusted certificate): coverage is **`ExtendedByLaterUntrustedSignature(laterSignerCn)`**, which forces an **amber (`ValidWithWarnings`)** badge on the earlier signature and explicitly names the later revision's sanitized signer CN and untrusted status.
  - Else: there exist `uncovered = fileSize - max(end_i, maxIntactEnd)` trailing bytes covered by **no intact signature**; coverage is **`ModifiedAfterSigning(uncovered)`**.
- **DocMDP scope (Slice 1 boundary):** Read and display `FPDFSignatureObj_GetDocMDPPermission` (`1` = no changes allowed, `2` = form fill/signing allowed, `3` = form fill/signing/annotations allowed) as **declared policy metadata only**. Slice 1 will **not** parse incremental cross-reference tables to judge whether post-signing object changes stayed within the declared DocMDP permission level, and the UI will explicitly state when modifications exist: *"Changes were appended after signing; whether those changes are permitted by the document's certification policy is not evaluated."*

### Decision 6: Trust Store Discovery & Flatpak Integration

**Recommendation:**
- **CA bundle discovery & FD delivery:** Implemented via pure Qt-free `discoverCaBundle()` (`include/sig/CaBundleDiscovery.h`, `src/sig/CaBundleDiscovery.cpp`) and `pdf_sig_verifier --default-ca-path` (pre-sandbox mode querying `X509_get_default_cert_file()`). Before spawning `pdf_sig_verifier` for verification, the UI locates the first usable regular file (`0 < size <= 4 MiB`) in strict precedence order and records which source won for display:
  1. `SSL_CERT_FILE` environment variable,
  2. OpenSSL's compiled-in default cert file (`X509_get_default_cert_file()`, queried once via `pdf_sig_verifier --default-ca-path` / `queryVerifierDefaultCaPath()` with zero untrusted input — empirically verified as `/usr/lib/ssl/cert.pem` on Ubuntu 24.04 `OpenSSL 3.0.13` and `/etc/pki/tls/cert.pem` on Flatpak `org.kde.Platform//6.10` `OpenSSL 3.5.7`),
  3. Explicit fallback paths: `/etc/ssl/certs/ca-certificates.crt`, `/etc/pki/tls/certs/ca-bundle.crt`, `/etc/ssl/cert.pem`, and `/etc/pki/tls/cert.pem`.
  The UI opens the resolved file `O_RDONLY` and passes that single FD via `SCM_RIGHTS`.
  - **Landlock impact:** Passing a pre-opened CA FD requires **zero** new Landlock filesystem read paths in `pdf_sig_verifier` (and zero changes to `pdf_worker`). If a fallback direct-path mode is ever used, the verified minimal Landlock read-only allowlist is `/etc/ssl`, `/etc/pki/tls`, `/etc/pki/ca-trust`, and `/usr/share/ca-certificates`.
- **Expectation setting for real-world PDFs & Flatpak trust-store boundary:**
  - System TLS root stores (Mozilla NSS / ca-certificates) do **not** contain the Adobe Approved Trust List (AATL) or EU Trusted List (EUTL) PDF-signing roots. Consequently, most commercially signed PDFs will report intact cryptographic integrity with **Unknown Issuer** in Slice 1.
  - Inside Flatpak, verification uses the **Flatpak runtime's** CA bundle (`org.kde.Platform//6.10`), **not** the host OS certificate store; enterprise or corporate root CAs installed on the host will therefore not be trusted in Slice 1. Both limitations must be stated plainly in the UI and [`docs/KNOWN_LIMITATIONS.md`](KNOWN_LIMITATIONS.md).
- **Future slice (Slice 2):** Add an opt-in user-managed trust store where users import PEM/DER CA certificates through the FileChooser portal into `~/.var/app/org.greenware.PDFReader/config/trusted-certs/` (opened read-only by the UI and passed via FD to `pdf_sig_verifier`), plus offline validation against **embedded revocation data** (`/DSS` `/CRLs`/`/OCSPs` and CMS `adbe-revocationInfoArchival` / CAdES revocation attributes).

### Decision 7: UI Integration, Display Sanitization & Warning Upgrades

**Recommendation:**
- **Signature panel & banner:** Add a read-only **Signatures** tab in the left sidebar dock (alongside Pages, Bookmarks, and Search) plus a compact non-blocking top info bar when a signed document is opened (`"Document contains N signature(s) — View Signatures"`). Clicking an entry shows all status axes (Integrity, Signer Trust, Revocation = Offline/Not Checked, Signing Time + explicit Evaluation Time Basis, Coverage — naming the sanitized signer CN and trust state of any later covering signature — and DocMDP declared level) and certificate details (Subject CN/O, Issuer CN/O, Serial, Validity dates, SHA-256 fingerprint). If the open-time descriptor identity changes on disk, the banner and panel show `"Document changed on disk — signatures not verified"`.
- **Unicode & BiDi sanitization (spoofing defense):** Untrusted X.509 Subject/Issuer DN strings, `/Reason`, and `/Location` can contain Unicode BiDi override characters (`U+202A`–`U+202E`, `U+2066`–`U+2069`, `U+200E`, `U+200F`, `U+061C`), zero-width/control characters (`U+0000`–`U+001F`, `U+007F`–`U+009F`), or HTML markup. Before rendering anywhere in Qt widgets or tooltips, pass every string through a shared sanitizer that strips control/BiDi characters, caps display length (e.g. `256` code points), and uses plain-text rendering (`Qt::PlainText` or HTML-escaped labels).
- **Upgrading existing invalidation warnings (implemented in T63 via `SignatureImpactAdvisor`):** Keep the worker's `SignedNotAcknowledged` refusal authoritative and make signature counts and `/DocMDP` levels available even when verification is off or unavailable, but drive every warning dialog and first-edit info bar from pure counts and fixed localized plain-text templates (**never embedding PDF-derived strings such as signer CNs or `/Reason`**):
  - If at least one signature is cryptographically intact: rewrite dialogs use `Destructive` severity (e.g., *"2 valid signatures will be lost."* + *"Signatures are not carried into the new file; the original file is unchanged."*), while incremental save dialogs use `Warning` severity (explaining that changes are appended after the signed content, signatures stay intact, viewers report the document as modified after signing, offering `Save a Copy…` for in-place saves, and adding the certification-forbids-changes note when `/DocMDP /P 1` is declared).
  - If all signatures are already invalid: dialogs use `Info` severity and state *"1 signature is already invalid; this does not change that."* (never calling an invalid signature "valid").
  - If verification is running, turned off, unavailable, or the file changed on disk: dialogs use `Info` severity, state why verification results are unavailable, and report only the signature count.

### Decision 8: Quality Gates & Phased Slice Plan

Every implementation slice must satisfy all five mandatory quality gates in [`docs/ROADMAP.md`](ROADMAP.md):

1. **README & Parity Matrix rows:** Update [`README.md`](../README.md) (`Digital signatures`) and [`docs/PARITY_MATRIX.md`](PARITY_MATRIX.md) (`Digital signature verification` from `Not supported` to `Partial` — read-only offline verification; signing remains `Not supported`), backed by exact CTest names.
2. **Hostile fixtures:** Check in deterministic generators + fixtures covering all 19 spike scenarios (including targeted bit flips in `SignerInfo.signature`, `signedAttrs`, and the `messageDigest` attribute, plus deep ASN.1 nesting, oversized `/Contents`, BiDi-spoofed CN strings, and ByteRange wrapping attacks).
3. **External engine & dual-OpenSSL CI coverage:** Cross-check signature integrity and count results against Poppler `pdfsig` (and `openssl cms -verify -binary`) in `tests/test_output_compat.py` (`REDACT_REQUIRE_WITNESSES=1`), and run the signature verification test suite under **both OpenSSL versions** — Ubuntu 24.04 CI (`OpenSSL 3.0.x`) **and** inside the Flatpak CI job (`org.kde.Platform//6.10`, `OpenSSL 3.5.x`).
4. **Mutation-tested assertions:** Inject and kill mutations skipping pre-parse DER depth/size bounds, skipping ByteRange/Contents gap check, skipping open-FD `fstat()` before/after file-identity checks, leaving an earlier signature green when a later covering signature is untrusted/self-signed, leaving a badge green when `signatureCount > 64`, accepting MD5 or RSA-1024, ignoring `KeyUsage`, excusing an expired or not-yet-valid cert with claimed signing time, classifying an earlier multi-signature revision covered by a trusted later signature as modified, dropping offline-revocation text, or leaking unsanitized BiDi characters.
5. **Fuzzing, property tests & Threat Model:** Because both the CMS parser and the UI-side structural checks are roots of trust, add **two** fuzz/property suites run in CTest and ASan:
   - `fuzz_cms_verify` (CMS/DER verifier seeded from valid + mutated fixtures), and
   - `fuzz_signature_structure` plus property-based unit tests covering the ByteRange validator, `<hex>` `/Contents` decoder, and multi-signature coverage/trust arithmetic.
   Add a new threat-model entry (**T24: Untrusted CMS/ASN.1 signature verification, wrapping/spoofing attacks, file-swap TOCTOU, and `pdf_worker` trust boundary**) in [`docs/threat_model.md`](threat_model.md).

#### Phased Slice Plan
- **Slice 1a-i / T57 (Pure Structure Library — Implemented):** Qt-free, OpenSSL-free static library `pdf_sig_structure` (`include/sig/`, `src/sig/`) implementing the ByteRange validator, streaming `/Contents` gap extractor with zero-padding verification, zero-allocation DER bounds scanner (depth `<= 32`, definite lengths only), chunked `64 KiB` cancellable `DigestSession` with open-descriptor `FileIdentity` binding, multi-signature coverage/later-signer-trust arithmetic, and table-driven badge derivation, backed by `SignatureStructureTestSuite` (unit, 19 promoted fixtures + `SHA256SUMS`, randomized property tests) and `SignatureStructureFuzzTestSuite` (`fuzz_signature_structure`).
- **Slice 1a-ii / T58 (Sandboxed Verifier Helper & Runner — Implemented):** Qt-free `pdf_sig_verifier` helper linking `OpenSSL::Crypto` under `PR_SET_NO_NEW_PRIVS`, `RLIMIT_AS=256 MiB`, `RLIMIT_CPU=10 s`, empty Landlock ruleset, and strict seccomp allowlist (`--isolation-selftest`, PIE/RELRO/`BIND_NOW`, installed in Flatpak), Qt-free `pdf_sig_runner` (`posix_spawn`, 5 s timeout kill, `SCM_RIGHTS` CA descriptor passing), strict binary wire protocol, pre-parse `scanDerBounds`, OpenSSL CMS/timestamp/chain/policy verification without document bytes, backed by `SigVerifierTestSuite`, `SigVerifierRequestFuzzTestSuite`, and `CmsVerifyFuzzTestSuite`.
- **Slice 1a-iii / T59 (Hardening, Oracles, Real-World Corpus & Dual OpenSSL — Implemented):** OpenSSL `auth_level=2` chain policy with amber `WeakChain` status (plus RSA-1024/SHA-1/MD5 intermediate CA fixtures), strict single-`SignerInfo` (`InvalidSignerInfoCount`), signed `content-type == id-data` binding (`InvalidContentType`), `<= 4 B` PDF whitespace-tail coverage tolerance, un-installed `tools/sig_verify_tool.cpp` + `tests/test_signature_oracle.py` (`SignatureOracleTestSuite`) cross-checking against Poppler `pdfsig` and `openssl cms -verify -binary`, 8-PDF real-world producer corpus (`tests/fixtures/signatures/real_world/`, pyHanko, endesive, Apache PDFBox + BouncyCastle), and full `test_sig_verifier` execution under Flatpak OpenSSL 3.5.
- **Slice 1b-i / T60 (Vocabulary Split, CA Discovery & Worker Metadata IPC — Implemented):** Separated provably broken red `Invalid` (`"Signature invalid"`) from neutral `CannotVerify` (`"Signature cannot be verified"`, with exact per-reason wording stating this does not mean the signature is invalid, including `DocumentChangedOnDisk` prompting the user to reopen the document and unknown out-of-range enum fallbacks) and amber `ValidWithWarnings` (`"Signature intact, with warnings"`), split `SignerTrustStatus::CertSignatureInvalid` (red) from `ChainError` and `InvalidKeyUsage` (amber), split helper wire protocol v2 `UnsupportedEncoding` (valid BER rejected by strict DER scanner: indefinite length, non-minimal length/tag) from truly malformed `MalformedCms`, classified MD5 as `WeakAlgorithm` (`CannotVerify`) and intact RSA-1024 as `WeakKey` (amber `ValidWithWarnings`, red `InvalidDigest` if tampered), added compile-time-checked exhaustive enumerator mappings in `BadgeDerivation.cpp`, added `pdf_sig_verifier --default-ca-path` + pure Qt-free `discoverCaBundle()` (`CaBundleDiscovery.h/.cpp`), and implemented `IDocument::signatureInfo()` / `PdfiumDocument::signatureInfo()` + IPC v22 `SignatureInfoRequest`/`SignatureInfoResponse` (64-entry cap, no `/Contents` bytes, per-field error isolation, two-sided validation, control-task document-id checks) + `WorkerClient::signatureInfoSync()`, verified by `SignatureMetadataIpcTestSuite`, updated `SignatureStructureTestSuite`/`SigVerifierTestSuite`/`SignatureOracleTestSuite`, and `IpcFuzzTestSuite`.
- **Slice 1b-ii / T61 (UI Orchestrator & Viewer Integration, Backend Only — Implemented):** Descriptor-taking `WorkerClient::openDocumentFromFdSync` / `openDocumentFromFdAsync` (no IPC protocol change), viewer-owned `RetainedDocumentFd` (`O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK`, regular-file `fstat` identity `(dev, ino, size, mtime_ns)`, passing `F_DUPFD_CLOEXEC` to `pdf_worker` across sync/async opens, password retries, save-then-reopen, and crash recovery), single-flight `QThreadPool` `SignatureVerificationService` with generation counter, per-64-KiB-chunk + runner poll cancellation (`RunnerStatus::Cancelled`), single-pass `QCryptographicHash` adapter (zero `libcrypto` in UI), race-free `open`+`fstat` CA bundle descriptor passing with process-cached `--default-ca-path`, sorted-by-range-end coverage analysis, `PdfViewerWidget::signatureReport()` / `signatureReportChanged()` / `setSignatureVerificationEnabled()`, Windows unavailable stub, and `SignatureOrchestratorTestSuite` running on both Ubuntu OpenSSL 3.0 and Flatpak OpenSSL 3.5.
- **Slice 1b-iii / T62 (Signatures Panel, Display Sanitizer & Status Badge — Implemented):** Pure Qt-free `SignatureDisplaySanitizer` (`sanitizeDisplayString`, RFC 2253 `extractCommonNameFromSubject` stripping controls/BiDi/invisibles, flagging mixed Latin+Cyrillic/Greek scripts, never interpreting markup), read-only `SignaturesPanelWidget` dock tab (shown only for signed documents next to Pages and Bookmarks) with distinct-shape accessible `SignatureBadgeWidget` chips, status-bar badge button, counts, trust-store source line, PDF-order signature cards with expandable plain-text details, copyable SHA-256 fingerprint, unusual-character notice, and fixed offline disclaimer footer, default-on verification with persisted `View > Verify Signatures` toggle, `docs/screenshots/signatures.png`, and `SignatureDisplaySanitizerTestSuite` + `SignaturePanelTestSuite`.
- **Slice 1b-iv / T63 (Signature-Impact Wording Across Mutating Flows & Docs/Changelog — Implemented):** Pure Qt-free, table-driven `SignatureImpactAdvisor` (`src/ui/SignatureImpactAdvisor.h/.cpp`) outputting plain-text, zero-PDF-text localized guidance across `SaveInPlace`, `SaveAs`, `Organize`, `Split`, `ExportFlattened`, `Redaction`, and `FirstEdit`; worker metadata signature count and `/DocMDP` level populated in `PdfViewerWidget` even when `View > Verify Signatures` is off or verification is unavailable; status-aware prompts with once-per-document-per-session save acknowledgment and `Save a Copy…`, inline signed notices in `OrganizePagesDialog` and `SplitPagesDialog` (retaining authoritative worker `SignedNotAcknowledged` refusal and single consent per split run), non-blocking dismissible first-edit info bar for crop/rotate/annotations, `SignatureImpactAdvisorTestSuite` + `SignatureImpactFlowsTestSuite`, plus `PARITY_MATRIX.md`, `README.md`, `CHANGELOG.md`, and AppStream release notes updates.
- **Slice 2 (Deferred — BER Bounds Support, Opt-in Trust, Embedded Revocation & Deeper Policy):**
  1. **Bounded BER indefinite-length support in `DerBoundsScanner` / `ContentsExtractor`** (prioritized by the T59 real-world corpus finding that Apache PDFBox + BouncyCastle's default `CMSSignedData.getEncoded()` emits BER indefinite-length encodings).
  2. **Embedded offline revocation validation:** PDF `/DSS` (`/CRLs`, `/OCSPs`, `/Certs`) and CMS `adbe-revocationInfoArchival` / CAdES revocation attributes, upgrading revocation status from `"not checked"` to `"checked from embedded document data"` with zero network access.
  3. **CAdES `signingCertificateV2` (RFC 5035 / `ESSCertIDv2`) certificate-binding verification** in `pdf_sig_verifier`.
  4. **User-managed CA trust store import** via the FileChooser portal (stored under app config and passed read-only via FD to `pdf_sig_verifier`).
  5. **Optional DocMDP incremental-update inspection** (evaluating whether post-signing incremental object updates complied with declared `/DocMDP /P 2` or `/P 3` policies).
  6. **Standalone `ETSI.RFC3161` `DocTimeStamp` support** and additional permissive real-world commercial signer samples in the verification corpus.

### Decision 9: Legal Framing

**Recommendation:** Signature verification in PDF Reader Workstation is **informational and best-effort offline cryptographic inspection only**. It is **not** a qualified electronic signature (eIDAS QES), Adobe Approved Trust List (AATL) validation, or legally certified verification service. Both [`docs/KNOWN_LIMITATIONS.md`](KNOWN_LIMITATIONS.md) and the Signatures panel footer must state explicitly:

> *"Offline technical check only. Revocation (CRL/OCSP) is not checked, and this viewer does not perform legally certified or qualified signature validation."*

---

## 3. Open Questions

1. **Detached CMS without `signedAttrs` (RFC 5652 Section 5.4):** Most modern PDF signatures (`adbe.pkcs7.detached` / `ETSI.CAdES.detached`) include `signedAttrs` with a `messageDigest` attribute, allowing `pdf_sig_verifier` to verify using only the UI-computed ByteRange digest (never touching document bytes). Rare legacy detached CMS signatures omit `signedAttrs` and sign raw ByteRange bytes directly (which requires streaming raw bytes into `EVP_DigestVerifyUpdate`). Recommendation for Slice 1: **refuse detached CMS lacking `signedAttrs` as `UnsupportedLegacyCms`** so `pdf_sig_verifier` strictly never receives document bytes; confirm before Slice 1a whether any target corpus requires supporting `signedAttrs`-less signatures.
2. **Legacy `adbe.pkcs7.sha1` and `adbe.x509.rsa_sha1` subfilters:** `adbe.pkcs7.sha1` embeds the SHA-1 digest as encapsulated `eContent` rather than detached `SignedData`; `adbe.x509.rsa_sha1` stores raw PKCS#1 signature bytes outside CMS. Recommendation for Slice 1: support `adbe.pkcs7.detached` and `ETSI.CAdES.detached` (flagging SHA-1 digest as `WeakSha1`), and report `adbe.x509.rsa_sha1` / `ETSI.RFC3161` standalone `DocTimeStamp` as `UnsupportedSubFilter` until Slice 2.
3. **Windows development builds:** OpenSSL 3 is already present on Ubuntu 24.04 CI and Flatpak KDE `6.10`, whereas Windows MinGW development setups may lack `OpenSSL::Crypto`. Gate signature verification cleanly behind `find_package(OpenSSL)` (required on Linux shipping/CI builds, optional stub returning `UnsupportedOnPlatform` on Windows dev builds without OpenSSL).

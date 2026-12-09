# RFC: Digital Signature Verification (T56)

Status: **PROPOSED ARCHITECTURE. No product code in `src/` is included in T56.**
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

Generated via `python3 tests/spikes/make_sig_fixtures.py --out-dir /var/tmp/t56_fixtures` (16 PDF fixtures, test PKI Root CA `T56 Spike Test Root CA`, RSA-2048/1024, ECDSA P-256, and RFC 3161 TSA).

> **Important oracle finding:** Running `openssl cms -verify` *without* `-binary` canonicalizes `\n` to `\r\n` on the detached ByteRange content and produces false `content verify error` failures on valid PDF signatures. Both our C++ spike (`CMS_BINARY`) and the OpenSSL CLI oracle (`-binary`) must verify exact raw bytes.

| Fixture | Spike (`sig_verify_spike` + Test Root CA) | `pdfsig -nocert` (Poppler `24.02.0`) | `openssl cms -verify -binary` (`-noverify` / `-CAfile root.crt`) |
| :--- | :--- | :--- | :--- |
| `01_valid.pdf` | `integrity=VALID`, `trust=TRUSTED_OFFLINE`, `coverage=FULL_FILE` | `Signature is Valid.` (`Total document signed`) | `OK` / `OK` |
| `02_tampered_content.pdf` | `integrity=DIGEST_OR_SIG_INVALID`, `trust=TRUSTED_OFFLINE` | `Digest Mismatch.` | `content verify error` / `content verify error` |
| `03_appended_incremental.pdf` | `integrity=VALID`, `trust=TRUSTED_OFFLINE`, `coverage=MODIFIED_AFTER_SIGNING(+181B)` | `Signature is Valid.` (no `Total document signed`) | `OK` / `OK` |
| `04_wrapping_mismatch.pdf` | **`integrity=WRAPPING_GAP_MISMATCH`**, `trust=REJECTED` | **`Signature is Valid.`** (did not reject 4-byte gap mismatch!) | `GAP_NOT_HEX (len=16390)` |
| `05_expired_cert.pdf` | `integrity=VALID`, `trust=UNTRUSTED(certificate has expired)` | `Signature is Valid.` (`-nocert`) | `OK` / `Verify error: certificate has expired` |
| `06_not_yet_valid_cert.pdf` | `integrity=VALID`, `trust=UNTRUSTED(certificate is not yet valid)` | `Signature is Valid.` (`-nocert`) | `OK` / `Verify error: certificate is not yet valid` |
| `07_self_signed.pdf` | `integrity=VALID`, `trust=UNTRUSTED(self-signed certificate)` | `Signature is Valid.` (`-nocert`) | `OK` / `Verify error: self-signed certificate` |
| `08_wrong_key_usage.pdf` | `integrity=VALID`, **`trust=INVALID_KEY_USAGE`** | `Signature is Valid.` (`-nocert`) | `OK` / `OK` (`-purpose any`) |
| `09_sha1_sig.pdf` | **`integrity=VALID_WEAK_SHA1`**, `trust=TRUSTED_OFFLINE` | `Signature is Valid.` (`SHA1`) | `OK` / `OK` |
| `10_md5_sig.pdf` | **`integrity=CRYPTO_OK_BUT_REJECTED_MD5`** | `Digest Mismatch.` (`MD5`) | `OK` / `OK` |
| `11_unsupported_rsa1024.pdf` | **`integrity=CRYPTO_OK_BUT_REJECTED_RSA_BITS_1024`** | `Signature is Valid.` (`SHA-256`) | `OK` / `OK` |
| `12_rfc3161_timestamped.pdf` | `integrity=VALID`, `trust=TRUSTED_OFFLINE`, **`ts=VERIFIED_TRUSTED(20261209131301Z)`** | `Signature is Valid.` | `OK` / `OK` |
| `13_two_sequential_sigs.pdf` | `SIG[0]` (RSA-2048): `VALID`, `MODIFIED_AFTER_SIGNING(+17112B)`; `SIG[1]` (ECDSA P-256): `VALID`, `FULL_FILE` | Sig #1 `Valid`; Sig #2 `Valid` (`Total document signed`) | `[0] OK/OK`; `[1] OK/OK` |
| `14_docmdp_cert_p1.pdf` | `docMDP=1`, `integrity=VALID`, `trust=TRUSTED_OFFLINE`, `coverage=FULL_FILE` | `Signature is Valid.` (`Total document signed`) | `OK` / `OK` |
| `15_corrupted_cms.pdf` | `integrity=VALID`, `trust=UNTRUSTED(certificate signature failure)` (bit flip hit embedded cert signature) | `Signature is Valid.` (`-nocert`) | `OK` / `Verify error: certificate signature failure` |
| `16_truncated_cms.pdf` | `integrity=CMS_PARSE_ERROR`, `trust=UNVERIFIED` | `Internal Error (0): Input couldn't be parsed as a CMS signature` / `Unknown Validation Failure.` | `asn1_d2i_read_bio:not enough data` |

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

### 1.5 Sandbox Feasibility (Host Landlock & Flatpak `org.kde.Platform//6.10`)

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
```

Inside `org.kde.Platform//6.10`, `/etc/ssl/certs/ca-certificates.crt` resolves through `/etc/ssl/certs -> /etc/pki/ca-trust/extracted/pem/directory-hash` and contains `146` PEM root certificates (`223,752` bytes). Passing a **pre-opened read-only CA bundle FD** (`--sandbox-fd`) required **zero** additional Landlock filesystem rules and **zero** extra syscalls beyond the worker's existing seccomp allowlist (`pread`, memory allocation, `getrandom`/entropy if needed; verification is deterministic and needs no sockets or `execve`).

---

## 2. Architectural Decisions & Recommendations

### Decision 1: Status Vocabulary & Exact User-Facing Wording

**Recommendation:** Never collapse verification into a single misleading "Green Check = Legally Valid" badge. Separate six orthogonal axes in the IPC data model and UI:

| Dimension | Enum Values | Exact User-Facing Wording |
| :--- | :--- | :--- |
| **1. Integrity** | `Intact`, `InvalidDigest`, `WrappingMismatch`, `MalformedCms`, `UnsupportedAlgorithm`, `WeakSha1` | `"Signed bytes intact"` / `"Document was altered or signature is corrupt"` / `"Invalid signature structure (ByteRange mismatch)"` / `"Signature uses deprecated SHA-1 digest"` / `"Unsupported or disallowed signature algorithm"` |
| **2. Signer Trust** | `TrustedSystemRoot`, `UnknownIssuer`, `SelfSigned`, `Expired`, `NotYetValid`, `InvalidKeyUsage`, `ChainError` | `"Signer certificate chains to system roots"` / `"Signer identity could not be verified (issuer not in system trust store)"` / `"Self-signed certificate (untrusted)"` / `"Signer certificate expired"` / `"Signer certificate not yet valid"` / `"Certificate is not authorized for signing"` |
| **3. Revocation** | `NotCheckedOffline` (always in Slice 1) | `"Revocation status not checked (offline verification only)"` |
| **4. Signing Time** | `VerifiedTimestamp`, `ClaimedTimeOnly`, `UntrustedTimestamp`, `None` | `"Verified timestamp: <UTC> (TSA trusted)"` / `"Claimed signing time: <time> (unverified; from signer's clock)"` |
| **5. Coverage** | `WholeDocument`, `ModifiedAfterSigning(trailingBytes)` | `"Covers the entire document"` / `"Signed revision intact, but <N> bytes were appended after signing"` |
| **6. Top-Level Badge** | `VerifiedOffline` (green/info, requires `Intact` + `TrustedSystemRoot` + `WholeDocument`), `ValidWithWarnings` (amber: `UnknownIssuer`, `SelfSigned`, `WeakSha1`, or `ModifiedAfterSigning`), `Invalid` (red: `InvalidDigest`, `WrappingMismatch`, `MalformedCms`, `UnsupportedAlgorithm`, `InvalidKeyUsage`, `Expired`/`NotYetValid`) | Badge labels: `"Signature Intact (Offline)"`, `"Signature Unverified / Modified"`, `"Invalid Signature"`. Every badge tooltip/panel header repeats: *"Offline check only — revocation is not checked."* |

### Decision 2: Execution Boundary (`pdf_worker` vs. Separate Minimal Helper Process)

**Recommendation:** Run CMS/ASN.1 cryptographic parsing and X.509 chain verification in a **dedicated minimal helper process (`pdf_sig_verifier`)** rather than linking OpenSSL into `pdf_worker` or `pdf-reader`.

- **Architecture:**
  1. `pdf_worker` (which already holds the read-only PDF stream and PDFium) extracts each signature's metadata (`SubFilter`, `Reason`, `Time`, `DocMDP`, `ByteRange`, raw `/Contents`), performs strict ByteRange/wrapping validation against the underlying file bytes, and computes bounded-memory `SHA-256`, `SHA-384`, `SHA-512`, and `SHA-1` digests over the signed ByteRange slices (64 KiB `pread` chunks).
  2. The UI opens the system CA bundle read-only (`O_RDONLY`) and spawns a short-lived `pdf_sig_verifier` (or reuses an idle one per verification batch), passing ONLY:
     - the raw CMS DER blob (pre-capped `<= 256 KiB`),
     - the precomputed ByteRange digest map (or, ONLY for legacy detached CMS blobs lacking `signedAttrs`, a strict opt-out refusal in Slice 1 — see Open Questions), and
     - the pre-opened `O_RDONLY` CA bundle FD via `SCM_RIGHTS`.
  3. `pdf_sig_verifier` links **only** `libcrypto.so.3` (zero PDFium, zero Qt GUI, zero `/dev/shm` shared memory, zero font/fontconfig access, empty Landlock ruleset denying **all** filesystem opens, stricter seccomp BPF, strict `RLIMIT_AS` and `RLIMIT_CPU`). It **never sees document content**.
- **Trade-off analysis:** A separate helper adds one small binary target and one bounded IPC message schema (~300 lines of IPC glue), compared to linking `libcrypto` directly into `pdf_worker`. In exchange:
  - A zero-day in OpenSSL's ASN.1/CMS parser cannot read the open PDF's confidential pages, form data, passwords, or `/dev/shm` tiles held in `pdf_worker`.
  - `pdf_worker`'s Landlock allowlist stays completely unchanged (no `/etc/ssl` or `/etc/pki` reads added to `pdf_worker`), and `pdf_sig_verifier` achieves a strictly tighter empty-filesystem sandbox.
  - Crashes or hangs in CMS parsing do not kill the user's live rendering worker or discard unsaved `EditLog` state.

### Decision 3: Library Choice, Hard Input Limits, Algorithm Policy & Error Reporting

**Recommendation:** Use **OpenSSL 3 (`libcrypto.so.3`)**, dynamically linked against the platform/Flatpak runtime (`OpenSSL 3.5.7` in `org.kde.Platform//6.10`, `3.0.13` in Ubuntu 24.04 CI).

- **Hard input limits (enforced BEFORE OpenSSL parsing in `pdf_sig_verifier` and before IPC send in `pdf_worker`):**
  - `kMaxSignaturesPerDocument = 64` (documents with >64 signatures report truncation warning and verify first 64).
  - `kMaxCmsBlobBytes = 256 * 1024` (`256 KiB`; larger `/Contents` rejected as `CmsTooLarge`).
  - `kMaxAsn1NestingDepth = 32` (enforced by a zero-allocation iterative/depth-counted DER pre-scanner before `d2i_CMS_ContentInfo`).
  - `kMaxCertsPerSignature = 32`, `kMaxSignerInfosPerSignature = 4`, `kMaxChainDepth = 10` (`X509_VERIFY_PARAM_set_depth`).
  - Per-verification wall-clock budget: `5,000 ms` per signature (`15,000 ms` per document) monitored by the UI watchdog with `WorkerOp::VerifySignatures` heartbeats; timeout terminates `pdf_sig_verifier` cleanly without hanging the UI.
- **Algorithm policy (fail-closed):**
  - **Digests:** Allow `SHA-256`, `SHA-384`, `SHA-512`. Flag `SHA-1` as `WeakSha1` (warning badge, never green). **Reject** `MD5`, `RIPEMD-160`, and any unknown digest OID.
  - **Public keys:** Allow `RSA` and `RSA-PSS` with modulus `>= 2048` bits (cap `<= 8192` bits to prevent DoS), and `ECDSA` on `P-256` (`prime256v1`) and `P-384` (`secp384r1`). **Reject** `RSA < 2048` (e.g. `1024`), `DSA`, `Ed448`/unsupported curves unless explicitly enabled later.
  - **Key usage:** If `KeyUsage` extension is present on signer leaf, require `digitalSignature` or `nonRepudiation` (`contentCommitment`). For RFC 3161 TSA certificates, require `X509_PURPOSE_TIMESTAMP_SIGN`.
- **Failure reporting:** Every rejection maps to a typed enum (`SignatureVerifyError`), never silently ignored and never surfacing raw OpenSSL internal file/line strings to users.

### Decision 4: ByteRange & Signature-Wrapping Defenses + Bounded-Memory Hashing

**Recommendation:** Enforce strict structural invariants in `pdf_worker` before hashing or sending anything to `pdf_sig_verifier`:

1. `FPDFSignatureObj_GetByteRange` must return exactly `4` non-negative integers `[off0, len0, off1, len1]`.
2. Require `fileSize <= 512 MiB` (matching `RenderWorker` streaming bounds and preventing 32-bit `int` overflow in `FPDFSignatureObj_GetByteRange`), `off0 == 0`, `len0 > 0`, `off0 + len0 < off1`, and `off1 + len1 <= fileSize`.
3. **Exact `/Contents` gap check (wrapping defense):** Read bytes `[off0 + len0, off1)` from the PDF file descriptor. Assert the slice begins with `<`, ends with `>`, contains only ASCII hex digits and PDF whitespace, and hex-decodes byte-for-byte identically to `FPDFSignatureObj_GetContents`. As proven by `04_wrapping_mismatch.pdf`, Poppler `pdfsig -nocert` missed a 4-byte gap mismatch while this check rejected it deterministically (`WRAPPING_GAP_MISMATCH`).
4. **Bounded-memory hashing:** Stream ranges `[off0, off0 + len0)` and `[off1, off1 + len1)` via `64 KiB` `pread()` chunks into incremental `EVP_MD_CTX` (or standalone SHA-256/384/512/1 streaming in `pdf_worker`), keeping hashing memory strictly `O(1)` regardless of PDF size.

### Decision 5: Modification Detection & DocMDP Scope

**Recommendation:**
- **Modified after signing:** Define unambiguously as `off1 + len1 < fileSize` (there exist bytes in the file beyond the end of the signature's second ByteRange). Report the exact trailing byte count (`fileSize - (off1 + len1)`) and note if a later valid signature covers the full document (as in `13_two_sequential_sigs.pdf`).
- **DocMDP scope (Slice 1 boundary):** Read and display `FPDFSignatureObj_GetDocMDPPermission` (`1` = no changes allowed, `2` = form fill/signing allowed, `3` = form fill/signing/annotations allowed) as **declared policy metadata only**. Slice 1 will **not** parse incremental cross-reference tables to judge whether post-signing object changes stayed within the declared DocMDP permission level, and the UI will explicitly state: *"Changes were appended after signing; whether those changes are permitted by the document's certification policy is not evaluated."*

### Decision 6: Trust Store & Flatpak Integration

**Recommendation:**
- **Trust store path & delivery:** In Slice 1, the UI opens the system CA bundle read-only before spawning `pdf_sig_verifier`, checking in order: `/etc/ssl/certs/ca-certificates.crt` (verified present in both Ubuntu 24.04 and Flatpak `org.kde.Platform//6.10` with 146 system roots), `/etc/pki/tls/certs/ca-bundle.crt`, and `/etc/ssl/cert.pem`, and passes that single `O_RDONLY` FD via `SCM_RIGHTS`.
  - **Landlock impact:** Passing a pre-opened CA FD requires **zero** new Landlock filesystem read paths in `pdf_sig_verifier` (and zero changes to `pdf_worker`). If a fallback direct-path mode is ever used, the verified minimal Landlock read-only allowlist is `/etc/ssl`, `/etc/pki/tls`, `/etc/pki/ca-trust`, and `/usr/share/ca-certificates` (all four needed to traverse KDE runtime symlinks).
- **Expectation setting for real-world PDFs:** System TLS root stores (Mozilla NSS / ca-certificates) do **not** contain the Adobe Approved Trust List (AATL) or EU Trusted List (EUTL) PDF-signing roots. Consequently, most commercially signed PDFs will report intact cryptographic integrity with **Unknown Issuer** in Slice 1. The UI and `docs/KNOWN_LIMITATIONS.md` must explain this clearly.
- **Future slice (Slice 2):** Add an opt-in user-managed trust store where users import PEM/DER CA certificates through the FileChooser portal into `~/.var/app/org.greenware.PDFReader/config/trusted-certs/` (opened read-only by the UI and concatenated/passed via FD to `pdf_sig_verifier`).

### Decision 7: UI Integration, Display Sanitization & Warning Upgrades

**Recommendation:**
- **Signature panel & banner:** Add a read-only **Signatures** tab in the left sidebar dock (alongside Pages, Bookmarks, and Search) plus a compact non-blocking top info bar when a signed document is opened (`"Document contains N signature(s) — View Signatures"`). Clicking an entry shows all six status axes (Integrity, Signer Trust, Revocation = Offline/Not Checked, Signing Time / TSA Timestamp, Coverage, DocMDP declared level) and certificate details (Subject CN/O, Issuer CN/O, Serial, Validity dates, SHA-256 fingerprint).
- **Unicode & BiDi sanitization (spoofing defense):** Untrusted X.509 Subject/Issuer DN strings, `/Reason`, and `/Location` can contain Unicode BiDi override characters (`U+202A`–`U+202E`, `U+2066`–`U+2069`, `U+200E`, `U+200F`, `U+061C`), zero-width/control characters (`U+0000`–`U+001F`, `U+007F`–`U+009F`), or HTML markup. Before rendering anywhere in Qt widgets or tooltips, pass every string through a shared sanitizer that strips control/BiDi characters, caps display length (e.g. `256` code points), and uses plain-text rendering (`Qt::PlainText` or HTML-escaped labels).
- **Upgrading existing invalidation warnings:** Currently `MainWindow` warns generically whenever `signatureCount() > 0` before saving/redacting/organizing. Once verification runs, keep the consent requirement for all signed documents, but tailor the message:
  - If at least one signature is `Intact`: *"This document has an intact digital signature (signed by `<sanitized CN>`). Saving/rewriting will invalidate it."*
  - If all signatures are already `InvalidDigest` / `MalformedCms`: *"This document contains digital signature(s) that already fail integrity verification. Saving/rewriting will preserve or overwrite the broken signature state."*

### Decision 8: Quality Gates & Phased Slice Plan

Every implementation slice must satisfy all five mandatory quality gates in [`docs/ROADMAP.md`](ROADMAP.md):

1. **README & Parity Matrix rows:** Update [`README.md`](../README.md) (`Digital signatures`) and [`docs/PARITY_MATRIX.md`](PARITY_MATRIX.md) (`Digital signature verification` from `Not supported` to `Partial` — read-only offline verification; signing remains `Not supported`), backed by exact CTest names.
2. **Hostile fixtures:** Check in deterministic generators + fixtures covering all 16 spike scenarios plus deep ASN.1 nesting, oversized `/Contents`, BiDi-spoofed CN strings, and ByteRange wrapping attacks.
3. **External engine compatibility (`tests/test_output_compat.py`):** Cross-check signature integrity and count results against Poppler `pdfsig` (and `openssl cms -verify -binary`) in CI (`REDACT_REQUIRE_WITNESSES=1`).
4. **Mutation-tested assertions:** Inject and kill mutations skipping pre-parse DER depth/size bounds, skipping ByteRange/Contents gap check, accepting MD5 or RSA-1024, ignoring `KeyUsage`, dropping offline-revocation text, or leaking unsanitized BiDi characters.
5. **Fuzzing & Threat Model:** Add a dedicated CMS/DER fuzz target (`fuzz_cms_verify` seeded from valid + mutated fixtures, run in CTest and ASan) and a new threat-model entry (**T24: Untrusted CMS/ASN.1 signature verification & wrapping/spoofing attacks**) in [`docs/threat_model.md`](threat_model.md).

#### Phased Slice Plan
- **Slice 1a (Core Verifier & Helper Process):** Pure pre-parse DER bounds scanner, ByteRange/gap validator, `pdf_sig_verifier` helper binary linking `OpenSSL::Crypto` under empty-Landlock + seccomp confinement, IPC framing + `SCM_RIGHTS` CA-bundle FD passing, hostile fixture suite, `fuzz_cms_verify`, mutation tests, and `pdfsig` oracle test.
- **Slice 1b (Worker Digest Extraction & Signatures UI):** `pdf_worker` streaming ByteRange digest extraction and signature metadata IPC (`VerifySignaturesRequest`/`Response`), Unicode/BiDi string sanitizer, read-only Signatures sidebar tab and document banner, status-aware edit/organize/redaction consent prompts, `README.md`/`PARITY_MATRIX.md`/`KNOWN_LIMITATIONS.md`/`threat_model.md` (T24) updates.
- **Slice 2 (Deferred — Opt-in Trust & Deeper Policy):** User-managed CA trust import via FileChooser portal, optional DocMDP incremental-update inspection, and `ETSI.RFC3161` standalone `DocTimeStamp` support.

### Decision 9: Legal Framing

**Recommendation:** Signature verification in PDF Reader Workstation is **informational and best-effort offline cryptographic inspection only**. It is **not** a qualified electronic signature (eIDAS QES), Adobe Approved Trust List (AATL) validation, or legally certified verification service. Both [`docs/KNOWN_LIMITATIONS.md`](KNOWN_LIMITATIONS.md) and the Signatures panel footer must state explicitly:

> *"Offline technical check only. Revocation (CRL/OCSP) is not checked, and this viewer does not perform legally certified or qualified signature validation."*

---

## 3. Open Questions

1. **Detached CMS without `signedAttrs` (RFC 5652 Section 5.4):** Most modern PDF signatures (`adbe.pkcs7.detached` / `ETSI.CAdES.detached`) include `signedAttrs` with a `messageDigest` attribute, allowing `pdf_sig_verifier` to verify using only the precomputed ByteRange digest (never touching document bytes). Rare legacy detached CMS signatures omit `signedAttrs` and sign raw ByteRange bytes directly (which requires streaming raw bytes into `EVP_DigestVerifyUpdate`). Recommendation for Slice 1: **refuse detached CMS lacking `signedAttrs` as `UnsupportedLegacyCms`** so `pdf_sig_verifier` strictly never receives document bytes; confirm before Slice 1a whether any target corpus requires supporting `signedAttrs`-less signatures.
2. **Legacy `adbe.pkcs7.sha1` and `adbe.x509.rsa_sha1` subfilters:** `adbe.pkcs7.sha1` embeds the SHA-1 digest as encapsulated `eContent` rather than detached `SignedData`; `adbe.x509.rsa_sha1` stores raw PKCS#1 signature bytes outside CMS. Recommendation for Slice 1: support `adbe.pkcs7.detached` and `ETSI.CAdES.detached` (flagging SHA-1 digest as `WeakSha1`), and report `adbe.x509.rsa_sha1` / `ETSI.RFC3161` standalone `DocTimeStamp` as `UnsupportedSubFilter` until Slice 2.
3. **Windows development builds:** OpenSSL 3 is already present on Ubuntu 24.04 CI and Flatpak KDE `6.10`, whereas Windows MinGW development setups may lack `OpenSSL::Crypto`. Gate signature verification cleanly behind `find_package(OpenSSL)` (required on Linux shipping/CI builds, optional stub returning `UnsupportedOnPlatform` on Windows dev builds without OpenSSL).

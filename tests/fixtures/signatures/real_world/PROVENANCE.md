# Real-World Signed PDF Producer Corpus (T59)

This directory contains 8 non-personal, synthetically worded PDF documents signed by **three independent real-world open-source PDF signing producers** using the committed T59 test Root CA (`../root_t59.crt`; no private keys are committed). Checksums are pinned in [`SHA256SUMS`](SHA256SUMS).

## Producers & Licenses

| Producer | Version | Upstream License | Notes |
| :--- | :--- | :--- | :--- |
| **pyHanko** (`pyhanko` + `reportlab`) | `pyHanko 0.38.2` | MIT License | Python PAdES/CMS PDF signer (`IncrementalPdfFileWriter` + `signers.sign_pdf`). |
| **endesive** (`endesive` + `pypdf 5.1.0`) | `endesive 3.0.4` | MIT License | Independent Python PDF CMS signer (`endesive.pdf.cms.sign`). |
| **Apache PDFBox** + **BouncyCastle** | `Apache PDFBox 3.0.4`, `BouncyCastle 1.80` (JDK 25.0.1) | Apache License 2.0 (PDFBox) / MIT License (BouncyCastle) | Java PDF signer (`PDDocument.addSignature` + `CMSSignedDataGenerator`). |

## Corpus Inventory & Observed Behavior

Generated on `2026-12-16` with `T59 Test Root CA` (`../root_t59.crt`, valid `2026-12-13`..`2061-12-04`) and leaf certificates (`emailProtection, codeSigning` EKU; `digitalSignature, nonRepudiation` KU). Evaluated at fixed time `2027-01-15T00:00:00Z`.

| File | Producer & Version | Encoding | `/SubFilter` | Key / Digest / SigAlg | EKU | Verifier Verdict | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `rw_01_pyhanko_pkcs7_rsa2048.pdf` | pyHanko `0.38.2` | Strict DER | `adbe.pkcs7.detached` | `RSA-2048` / `SHA-256` / `RSA-SHA256` | `emailProtection`, `codeSigning` | `Intact` / `Trusted` / `WholeDocument` (`VerifiedOffline`) | Emits `sha256WithRSAEncryption` in `SignerInfo.signatureAlgorithm` and CMS `signingTime`. |
| `rw_02_pyhanko_cades_ecdsa_p256.pdf` | pyHanko `0.38.2` | Strict DER | `ETSI.CAdES.detached` | `ECDSA-P256` / `SHA-256` / `ecdsa-with-SHA256` | `emailProtection`, `codeSigning` | `Intact` / `Trusted` / `WholeDocument` (`VerifiedOffline`) | PAdES-B-B (`signingCertificateV2` present; CMS `signingTime` intentionally omitted per ETSI EN 319 142-1). |
| `rw_03_pyhanko_sha384_lf_tail.pdf` | pyHanko `0.38.2` | Strict DER | `adbe.pkcs7.detached` | `RSA-2048` / `SHA-384` / `RSA-SHA384` | `emailProtection`, `codeSigning` | `Intact` / `Trusted` / `WholeDocument` (`VerifiedOffline`) | 1-byte trailing LF (`0x0A`) outside ByteRange; accepted as `WholeDocument` by whitespace-tail tolerance (`<= 4 B`). |
| `rw_04_endesive_pkcs7_rsa2048.pdf` | endesive `3.0.4` | Strict DER | `adbe.pkcs7.detached` | `RSA-2048` / `SHA-256` / `rsaEncryption` | `emailProtection`, `codeSigning` | `Intact` / `Trusted` / `WholeDocument` (`VerifiedOffline`) | Uses `rsaEncryption` OID in `SignerInfo`; omits CMS `signingTime` (uses PDF `/M` only). |
| `rw_05_endesive_pkcs7_sha512.pdf` | endesive `3.0.4` | Strict DER | `adbe.pkcs7.detached` | `RSA-2048` / `SHA-512` / `rsaEncryption` | `emailProtection`, `codeSigning` | `Intact` / `Trusted` / `WholeDocument` (`VerifiedOffline`) | Verifies SHA-512 digest path on an independent producer. |
| `rw_06_pdfbox_bc_der_rsa2048.pdf` | Apache PDFBox `3.0.4` + BouncyCastle `1.80` | Strict DER (`getEncoded("DER")`) | `adbe.pkcs7.detached` | `RSA-2048` / `SHA-256` / `RSA-SHA256` | `emailProtection`, `codeSigning` | `Intact` / `Trusted` / `WholeDocument` (`VerifiedOffline`) | Places `/Contents` ahead of `/SubFilter`; strict DER encoding passes. |
| `rw_07_pdfbox_bc_der_ecdsa_p256.pdf` | Apache PDFBox `3.0.4` + BouncyCastle `1.80` | Strict DER (`getEncoded("DER")`) | `ETSI.CAdES.detached` | `ECDSA-P256` / `SHA-256` / `ecdsa-with-SHA256` | `emailProtection`, `codeSigning` | `Intact` / `Trusted` / `WholeDocument` (`VerifiedOffline`) | ECDSA P-256 under PDFBox + BouncyCastle with explicit DER encoding. |
| `rw_08_pdfbox_bc_default_ber.pdf` | Apache PDFBox `3.0.4` + BouncyCastle `1.80` | **BER indefinite length** (`getEncoded()`, `0x30 0x80`) | `adbe.pkcs7.detached` | `RSA-2048` / `SHA-256` (not parsed) | `emailProtection`, `codeSigning` | **Unverifiable (neutral):** `extract_status=IndefiniteLengthUnsupported` (`UnsupportedEncoding` / `NotEvaluated` / `WholeDocument` / `CannotVerify`) | Real-world finding: BouncyCastle's default `CMSSignedData.getEncoded()` emits BER indefinite-length encoding unless `"DER"` is requested; classified as neutral `CannotVerify` (not red `Invalid`) per T60 vocabulary split, with bounded BER support planned for Slice 2. |

## License & Privacy Statement

All documents in this directory are newly generated synthetic PDFs containing only generic test strings (`"Synthetic non-personal document for T59 real-world producer corpus."`). No personal, private, or third-party copyrighted documents are included. All corpus files are released under the repository's MIT license.

# Signature Verification Fixtures

This directory contains the 25 promoted synthetic signed PDF fixtures (`01`–`25`) and two test Root CA certificates (`root.crt`, `root_t59.crt`) used by `SignatureStructureTestSuite`, `SignatureStructureFuzzTestSuite`, `SigVerifierTestSuite`, `CmsVerifyFuzzTestSuite`, and `SignatureOracleTestSuite` (see [`docs/SIGNATURE_VERIFICATION_RFC.md`](../../../docs/SIGNATURE_VERIFICATION_RFC.md)).

Real-world multi-producer signed PDF samples (`pyHanko`, `endesive`, `Apache PDFBox + BouncyCastle`) and their provenance/checksums live under [`real_world/`](real_world/PROVENANCE.md).

## Generation & Checksums

- **Base generator (`01`–`19`, `root.crt`):** [`tests/spikes/make_sig_fixtures.py`](../../spikes/make_sig_fixtures.py)
- **T59 hardening fixtures (`20`–`25`, `root_t59.crt`):** generated via OpenSSL 3 with weak intermediate CAs (`RSA-1024`, `SHA-1`, `MD5`), multi-`SignerInfo`, missing `content-type`, and non-`id-data` `content-type`.
- **Checksums:**
  ```bash
  (cd tests/fixtures/signatures && LC_ALL=C sha256sum *.pdf *.crt > SHA256SUMS)
  ```
- **Why committed:** ECDSA signing (`13_two_sequential_sigs.pdf`, `23_two_signer_infos.pdf`) and OpenSSL key generation are not byte-reproducible across runs. The fixtures are committed with 30-year leaf/TSA validity (35-year Root CAs, valid through 2056/2061) and pinned via `SHA256SUMS`, which both `SignatureStructureTestSuite` and `SignatureOracleTestSuite` verify on every run. No private keys are committed.

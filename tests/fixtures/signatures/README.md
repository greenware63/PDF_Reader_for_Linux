# Signature Verification Fixtures

This directory contains the 19 promoted signed PDF fixtures and test Root CA certificate (`root.crt`) used by `SignatureStructureTestSuite`, `SignatureStructureFuzzTestSuite`, and subsequent signature verification slices (see [`docs/SIGNATURE_VERIFICATION_RFC.md`](../../../docs/SIGNATURE_VERIFICATION_RFC.md)).

## Generation & Checksums

- **Generator:** [`tests/spikes/make_sig_fixtures.py`](../../spikes/make_sig_fixtures.py)
- **Command used to generate:**
  ```bash
  python3 tests/spikes/make_sig_fixtures.py --out-dir /var/tmp/sig_gen
  cp /var/tmp/sig_gen/pdfs/*.pdf tests/fixtures/signatures/
  cp /var/tmp/sig_gen/pki/root.crt tests/fixtures/signatures/
  (cd tests/fixtures/signatures && LC_ALL=C sha256sum *.pdf root.crt > SHA256SUMS)
  ```
- **Why committed:** ECDSA signing (`13_two_sequential_sigs.pdf`) and OpenSSL key generation are not byte-reproducible across runs. The fixtures are committed with 30-year leaf/TSA validity (35-year Root CA, valid through 2056/2061) and pinned via `SHA256SUMS`, which `SignatureStructureTestSuite` verifies on every run. No private keys are committed.

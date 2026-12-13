#!/usr/bin/env python3
"""Generate deterministic signed PDF and hostile CMS/ASN.1 fixtures for the T56 spike.

Requires `openssl` on PATH. Outputs all generated artifacts into `--out-dir`
(outside the repository by default) so no generated keys/PDFs pollute git.
"""

import argparse
import hashlib
import os
import random
import shutil
import subprocess
import sys


def run_openssl(args, input_bytes=None, cwd=None):
    res = subprocess.run(
        ['openssl'] + args,
        input=input_bytes,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        cwd=cwd,
    )
    if res.returncode != 0:
        raise RuntimeError(
            f"openssl {' '.join(args)} failed (rc={res.returncode}):\n"
            f"{res.stderr.decode('utf-8', errors='replace')}"
        )
    return res.stdout


def der_len(n):
    if n < 0x80:
        return bytes([n])
    b = n.to_bytes((n.bit_length() + 7) // 8, 'big')
    return bytes([0x80 | len(b)]) + b


def der_tlv(tag, payload):
    return bytes([tag]) + der_len(len(payload)) + payload


def der_oid(oid_str):
    parts = [int(x) for x in oid_str.split('.')]
    out = bytearray([40 * parts[0] + parts[1]])
    for p in parts[2:]:
        if p == 0:
            out.append(0)
        else:
            chunks = []
            while p > 0:
                chunks.append(p & 0x7F)
                p >>= 7
            chunks.reverse()
            for i, c in enumerate(chunks):
                out.append(c | (0x80 if i < len(chunks) - 1 else 0))
    return der_tlv(0x06, bytes(out))


def parse_der_tlv(data, offset):
    if offset >= len(data):
        raise ValueError("Truncated DER tag")
    tag = data[offset]
    idx = offset + 1
    if idx >= len(data):
        raise ValueError("Truncated DER length")
    first = data[idx]
    idx += 1
    if first < 0x80:
        length = first
    else:
        nbytes = first & 0x7F
        if nbytes == 0 or idx + nbytes > len(data):
            raise ValueError("Unsupported indefinite or truncated DER length")
        length = int.from_bytes(data[idx:idx + nbytes], 'big')
        idx += nbytes
    end = idx + length
    if end > len(data):
        raise ValueError("DER element exceeds buffer")
    return tag, idx, end


def list_der_children(data, start, end):
    children = []
    pos = start
    while pos < end:
        tag, vstart, vend = parse_der_tlv(data, pos)
        children.append((tag, pos, vstart, vend))
        pos = vend
    return children


def inject_rfc3161_timestamp(cms_der, pki_dir):
    """Attach an RFC 3161 id-aa-timeStampToken unsigned attribute to the first SignerInfo."""
    # ContentInfo SEQUENCE { contentType OID, [0] EXPLICIT SignedData }
    _, ci_vstart, ci_vend = parse_der_tlv(cms_der, 0)
    ci_kids = list_der_children(cms_der, ci_vstart, ci_vend)
    # ci_kids[1] is [0] EXPLICIT containing SignedData SEQUENCE
    _, _, ctx_vstart, ctx_vend = ci_kids[1]
    _, sd_vstart, sd_vend = parse_der_tlv(cms_der, ctx_vstart)
    sd_kids = list_der_children(cms_der, sd_vstart, sd_vend)
    # Last child of SignedData is signerInfos SET (tag 0x31)
    si_set_tag, si_set_pos, si_set_vstart, si_set_vend = sd_kids[-1]
    assert si_set_tag == 0x31
    si_kids = list_der_children(cms_der, si_set_vstart, si_set_vend)
    si_tag, si_pos, si_vstart, si_vend = si_kids[0]
    assert si_tag == 0x30
    si_fields = list_der_children(cms_der, si_vstart, si_vend)
    # Locate signature OCTET STRING (tag 0x04) inside SignerInfo
    sig_bytes = None
    for ftag, _, fvstart, fvend in si_fields:
        if ftag == 0x04:
            sig_bytes = cms_der[fvstart:fvend]
    if sig_bytes is None:
        raise RuntimeError("Could not locate SignerInfo signature OCTET STRING")

    # Request RFC 3161 timestamp token over sig_bytes
    sig_file = os.path.join(pki_dir, 'sig_value.bin')
    tsq_file = os.path.join(pki_dir, 'req.tsq')
    tsr_file = os.path.join(pki_dir, 'resp.tsr')
    with open(sig_file, 'wb') as f:
        f.write(sig_bytes)
    run_openssl(['ts', '-query', '-data', sig_file, '-sha256', '-cert', '-out', tsq_file])
    run_openssl([
        'ts', '-reply', '-queryfile', tsq_file,
        '-signer', os.path.join(pki_dir, 'tsa.crt'),
        '-inkey', os.path.join(pki_dir, 'tsa.key'),
        '-chain', os.path.join(pki_dir, 'root.crt'),
        '-config', os.path.join(pki_dir, 'tsa.cnf'),
        '-out', tsr_file,
    ])
    tsr_der = open(tsr_file, 'rb').read()
    # TimeStampResp ::= SEQUENCE { status PKIStatusInfo, timeStampToken ContentInfo OPTIONAL }
    _, tsr_vstart, tsr_vend = parse_der_tlv(tsr_der, 0)
    tsr_kids = list_der_children(tsr_der, tsr_vstart, tsr_vend)
    if len(tsr_kids) < 2:
        raise RuntimeError("TimeStampResp missing timeStampToken")
    _, tst_pos, _, tst_vend = tsr_kids[1]
    tst_der = tsr_der[tst_pos:tst_vend]

    # Attribute ::= SEQUENCE { attrType OID(1.2.840.113549.1.9.16.2.14), attrValues SET { tst_der } }
    ts_attr = der_tlv(0x30, der_oid('1.2.840.113549.1.9.16.2.14') + der_tlv(0x31, tst_der))
    unsigned_attrs = der_tlv(0xA1, ts_attr)

    new_si = der_tlv(0x30, cms_der[si_vstart:si_vend] + unsigned_attrs)
    new_si_set = der_tlv(0x31, new_si + cms_der[si_vend:si_set_vend])
    new_sd = der_tlv(0x30, cms_der[sd_vstart:si_set_pos] + new_si_set)
    new_ctx = der_tlv(0xA0, new_sd)
    return der_tlv(0x30, cms_der[ci_vstart:ci_kids[1][1]] + new_ctx)


def setup_pki(pki_dir):
    os.makedirs(pki_dir, exist_ok=True)
    # 1. Test Root CA (RSA 2048)
    root_cnf = os.path.join(pki_dir, 'root.cnf')
    with open(root_cnf, 'w', encoding='utf-8') as f:
        f.write("""[req]
distinguished_name = dn
x509_extensions = v3_ca
prompt = no
[dn]
CN = T56 Spike Test Root CA
O = PDF Reader T56 Spike
[v3_ca]
basicConstraints = critical, CA:TRUE
keyUsage = critical, keyCertSign, cRLSign
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid:always
""")
    run_openssl([
        'req', '-x509', '-newkey', 'rsa:2048', '-nodes',
        '-keyout', os.path.join(pki_dir, 'root.key'),
        '-out', os.path.join(pki_dir, 'root.crt'),
        '-days', '12775', '-sha256', '-config', root_cnf,
    ])

    # Minimal CA database for dated certs (expired / not-yet-valid)
    os.makedirs(os.path.join(pki_dir, 'newcerts'), exist_ok=True)
    open(os.path.join(pki_dir, 'index.txt'), 'w').close()
    with open(os.path.join(pki_dir, 'serial'), 'w') as f:
        f.write('1000\n')
    with open(os.path.join(pki_dir, 'tsaserial'), 'w') as f:
        f.write('2000\n')

    ca_cnf = os.path.join(pki_dir, 'ca.cnf')
    with open(ca_cnf, 'w', encoding='utf-8') as f:
        f.write(f"""[ca]
default_ca = CA_default
[CA_default]
dir = {pki_dir}
database = $dir/index.txt
new_certs_dir = $dir/newcerts
certificate = $dir/root.crt
serial = $dir/serial
private_key = $dir/root.key
default_md = sha256
policy = policy_any
unique_subject = no
[policy_any]
commonName = supplied
organizationName = optional
[ext_signer]
basicConstraints = CA:FALSE
keyUsage = critical, digitalSignature, nonRepudiation
extendedKeyUsage = emailProtection, codeSigning
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid,issuer
[ext_wrong_ku]
basicConstraints = CA:FALSE
keyUsage = critical, keyEncipherment
extendedKeyUsage = serverAuth
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid,issuer
[ext_tsa]
basicConstraints = CA:FALSE
keyUsage = critical, digitalSignature
extendedKeyUsage = critical, timeStamping
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid,issuer
""")

    tsa_cnf = os.path.join(pki_dir, 'tsa.cnf')
    with open(tsa_cnf, 'w', encoding='utf-8') as f:
        f.write(f"""[tsa]
default_tsa = tsa_config1
[tsa_config1]
dir = {pki_dir}
serial = $dir/tsaserial
signer_cert = $dir/tsa.crt
signer_key = $dir/tsa.key
signer_digest = sha256
default_policy = 1.2.3.4.1
digests = sha256
accuracy = secs:1
ordering = no
tsa_name = yes
ess_cert_id_chain = no
""")

    def issue_leaf(name, cn, key_spec='rsa:2048', ext='ext_signer', startdate=None, enddate=None, days='10950'):
        key_path = os.path.join(pki_dir, f'{name}.key')
        csr_path = os.path.join(pki_dir, f'{name}.csr')
        crt_path = os.path.join(pki_dir, f'{name}.crt')
        if key_spec.startswith('rsa:'):
            run_openssl(['genrsa', '-out', key_path, key_spec.split(':')[1]])
        elif key_spec == 'ec:P-256':
            run_openssl(['ecparam', '-name', 'prime256v1', '-genkey', '-noout', '-out', key_path])
        run_openssl(['req', '-new', '-key', key_path, '-subj', f'/CN={cn}/O=T56 Spike', '-out', csr_path])
        cmd = ['ca', '-batch', '-config', ca_cnf, '-extensions', ext, '-in', csr_path, '-out', crt_path]
        if startdate and enddate:
            cmd += ['-startdate', startdate, '-enddate', enddate]
        else:
            cmd += ['-days', days]
        run_openssl(cmd)
        return key_path, crt_path

    issue_leaf('valid', 'Alice Signer (Valid RSA-2048)')
    issue_leaf('valid_ec', 'Bob Signer (Valid ECDSA P-256)', key_spec='ec:P-256')
    issue_leaf('expired', 'Expired Signer', startdate='20200101000000Z', enddate='20210101000000Z')
    issue_leaf('future', 'Future Signer', startdate='20900101000000Z', enddate='20910101000000Z')
    issue_leaf('wrong_ku', 'Wrong KeyUsage Signer', ext='ext_wrong_ku')
    issue_leaf('rsa1024', 'Weak RSA-1024 Signer', key_spec='rsa:1024')
    issue_leaf('tsa', 'T56 Test TSA', ext='ext_tsa')

    # Self-signed untrusted leaf
    ss_cnf = os.path.join(pki_dir, 'selfsigned.cnf')
    with open(ss_cnf, 'w', encoding='utf-8') as f:
        f.write("""[req]
distinguished_name = dn
x509_extensions = v3_ss
prompt = no
[dn]
CN = Untrusted Self-Signed Signer
O = Self-Signed Test
[v3_ss]
basicConstraints = CA:FALSE
keyUsage = critical, digitalSignature
""")
    run_openssl([
        'req', '-x509', '-newkey', 'rsa:2048', '-nodes',
        '-keyout', os.path.join(pki_dir, 'selfsigned.key'),
        '-out', os.path.join(pki_dir, 'selfsigned.crt'),
        '-days', '10950', '-sha256', '-config', ss_cnf,
    ])


def corrupt_cms_target(cms_der, mode):
    """Flip 1 bit in a specific SignerInfo field while keeping DER structurally valid."""
    _, ci_vstart, ci_vend = parse_der_tlv(cms_der, 0)
    ci_kids = list_der_children(cms_der, ci_vstart, ci_vend)
    _, _, ctx_vstart, _ = ci_kids[1]
    _, sd_vstart, sd_vend = parse_der_tlv(cms_der, ctx_vstart)
    sd_kids = list_der_children(cms_der, sd_vstart, sd_vend)
    si_set_tag, _, si_set_vstart, si_set_vend = sd_kids[-1]
    assert si_set_tag == 0x31
    si_kids = list_der_children(cms_der, si_set_vstart, si_set_vend)
    si_tag, _, si_vstart, si_vend = si_kids[0]
    assert si_tag == 0x30
    si_fields = list_der_children(cms_der, si_vstart, si_vend)

    arr = bytearray(cms_der)
    if mode == 'signerinfo_sig':
        for ftag, _, fvstart, fvend in si_fields:
            if ftag == 0x04:
                mid = fvstart + (fvend - fvstart) // 2
                arr[mid] ^= 0x01
                return bytes(arr)
        raise RuntimeError("SignerInfo.signature OCTET STRING not found")

    # Locate signedAttrs [0] IMPLICIT (tag 0xA0)
    sa_vstart = sa_vend = None
    for ftag, _, fvstart, fvend in si_fields:
        if ftag == 0xA0:
            sa_vstart, sa_vend = fvstart, fvend
            break
    if sa_vstart is None:
        raise RuntimeError("SignerInfo.signedAttrs [0] not found")

    oid_msg_digest = der_oid('1.2.840.113549.1.9.4')
    oid_signing_time = der_oid('1.2.840.113549.1.9.5')

    for atag, _, avstart, avend in list_der_children(cms_der, sa_vstart, sa_vend):
        if atag != 0x30:
            continue
        akids = list_der_children(cms_der, avstart, avend)
        if len(akids) < 2:
            continue
        oid_bytes = cms_der[akids[0][1]:akids[0][3]]
        val_set_kids = list_der_children(cms_der, akids[1][2], akids[1][3])
        if not val_set_kids:
            continue
        vtag, _, vvstart, vvend = val_set_kids[0]
        if mode == 'msg_digest_attr' and oid_bytes == oid_msg_digest:
            assert vtag == 0x04 and (vvend - vvstart) >= 16
            arr[vvstart] ^= 0x01
            return bytes(arr)
        if mode == 'signed_attrs' and oid_bytes == oid_signing_time:
            # Flip one ASCII digit in UTCTime/GeneralizedTime so ASN.1 remains valid
            assert vvend - vvstart >= 2
            pos = vvend - 2
            arr[pos] = ord('1') if arr[pos] != ord('1') else ord('2')
            return bytes(arr)

    raise RuntimeError(f"Could not locate target attribute for mode={mode}")


def build_signed_pdf(
    out_path,
    key_path,
    crt_path,
    *,
    md='sha256',
    reason='T56 Spike Verification',
    signing_time='D:20261209120000Z',
    docmdp_p=None,
    pki_dir=None,
    add_timestamp=False,
    tamper_content=False,
    append_incremental=False,
    wrapping_bad_byterange=False,
    corrupt_cms=False,
    corrupt_cms_mode=None,
    truncate_cms=False,
):
    placeholder_hex_len = 16384  # 8192 bytes max CMS
    content_stream = b"BT /F1 18 Tf 72 720 Td (T56 Signature Verification Fixture) Tj ET\n"

    ref_entry = b""
    perms_entry = b""
    if docmdp_p is not None:
        ref_entry = (
            f" /Reference [<< /Type /SigRef /TransformMethod /DocMDP "
            f"/TransformParams << /Type /TransformParams /P {docmdp_p} /V /1.2 >> >>]"
        ).encode('ascii')
        perms_entry = b" /Perms << /DocMDP 6 0 R >>"

    objs = []
    objs.append(b"1 0 obj\n<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [7 0 R] /SigFlags 3 >>" + perms_entry + b" >>\nendobj\n")
    objs.append(b"2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n")
    objs.append(b"3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R /Annots [7 0 R] >>\nendobj\n")
    objs.append(b"4 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>\nendobj\n")
    objs.append(
        f"5 0 obj\n<< /Length {len(content_stream)} >>\nstream\n".encode('ascii')
        + content_stream
        + b"endstream\nendobj\n"
    )

    br_placeholder = b"[0000000000 0000000000 0000000000 0000000000]"
    contents_placeholder = b"<" + (b"0" * placeholder_hex_len) + b">"
    sig_obj = (
        b"6 0 obj\n<< /Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached"
        + f" /Reason ({reason}) /M ({signing_time})".encode('ascii')
        + ref_entry
        + b" /ByteRange " + br_placeholder
        + b" /Contents " + contents_placeholder
        + b" >>\nendobj\n"
    )
    objs.append(sig_obj)
    objs.append(b"7 0 obj\n<< /Type /Annot /Subtype /Widget /FT /Sig /T (Sig1) /V 6 0 R /Rect [72 650 250 690] /P 3 0 R >>\nendobj\n")

    buf = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
    offsets = [0]
    for obj in objs:
        offsets.append(len(buf))
        buf.extend(obj)

    xref_pos = len(buf)
    buf.extend(f"xref\n0 {len(offsets)}\n".encode('ascii'))
    buf.extend(b"0000000000 65535 f \n")
    for off in offsets[1:]:
        buf.extend(f"{off:010d} 00000 n \n".encode('ascii'))
    buf.extend(
        f"trailer\n<< /Size {len(offsets)} /Root 1 0 R >>\nstartxref\n{xref_pos}\n%%EOF\n".encode('ascii')
    )

    br_pos = buf.index(br_placeholder)
    contents_start = buf.index(contents_placeholder)
    contents_end = contents_start + len(contents_placeholder)

    if wrapping_bad_byterange:
        # Leave 4 extra bytes before `<` uncovered by ByteRange (classic ByteRange/Contents gap mismatch)
        r0_start, r0_len = 0, contents_start - 4
        r1_start, r1_len = contents_end, len(buf) - contents_end
    else:
        r0_start, r0_len = 0, contents_start
        r1_start, r1_len = contents_end, len(buf) - contents_end

    br_str = f"[{r0_start} {r0_len} {r1_start} {r1_len}]".encode('ascii')
    assert len(br_str) <= len(br_placeholder)
    br_padded = br_str + b" " * (len(br_placeholder) - len(br_str))
    buf[br_pos:br_pos + len(br_placeholder)] = br_padded

    signed_bytes = bytes(buf[r0_start:r0_start + r0_len]) + bytes(buf[r1_start:r1_start + r1_len])

    cms_der = run_openssl([
        'cms', '-sign', '-binary', '-outform', 'DER',
        '-signer', crt_path, '-inkey', key_path,
        '-md', md, '-nosmimecap',
    ], input_bytes=signed_bytes)

    if add_timestamp:
        cms_der = inject_rfc3161_timestamp(cms_der, pki_dir)

    if corrupt_cms:
        arr = bytearray(cms_der)
        arr[len(arr) // 2] ^= 0xFF
        arr[len(arr) // 2 + 1] ^= 0xAA
        cms_der = bytes(arr)

    if corrupt_cms_mode is not None:
        cms_der = corrupt_cms_target(cms_der, corrupt_cms_mode)

    if truncate_cms:
        cms_der = cms_der[:max(16, len(cms_der) // 3)]

    hex_cms = cms_der.hex().upper().encode('ascii')
    assert len(hex_cms) <= placeholder_hex_len
    padded_hex = hex_cms + b"0" * (placeholder_hex_len - len(hex_cms))
    buf[contents_start + 1:contents_end - 1] = padded_hex

    if tamper_content:
        idx = buf.index(b"T56 Signature Verification Fixture")
        buf[idx:idx + 3] = b"XXX"

    if append_incremental:
        # Append a benign PDF incremental update (comment + updated xref) after the signed revision
        prev_xref = xref_pos
        new_obj_off = len(buf)
        buf.extend(b"\n% Post-signing incremental update\n8 0 obj\n<< /Note (Added after signing) >>\nendobj\n")
        new_xref_pos = len(buf)
        buf.extend(f"xref\n8 1\n{new_obj_off:010d} 00000 n \n".encode('ascii'))
        buf.extend(
            f"trailer\n<< /Size 9 /Root 1 0 R /Prev {prev_xref} >>\nstartxref\n{new_xref_pos}\n%%EOF\n".encode('ascii')
        )

    with open(out_path, 'wb') as f:
        f.write(buf)
    return bytes(buf), xref_pos


def build_two_sequential_sigs(out_path, key1, crt1, key2, crt2):
    rev1_bytes, rev1_xref = build_signed_pdf(
        out_path, key1, crt1, reason='First Signer', signing_time='D:20261209120000Z'
    )
    buf = bytearray(rev1_bytes)
    placeholder_hex_len = 16384
    br_placeholder = b"[0000000000 0000000000 0000000000 0000000000]"
    contents_placeholder = b"<" + (b"0" * placeholder_hex_len) + b">"

    off1 = len(buf)
    buf.extend(b"1 0 obj\n<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [7 0 R 9 0 R] /SigFlags 3 >> >>\nendobj\n")
    off3 = len(buf)
    buf.extend(b"3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R /Annots [7 0 R 9 0 R] >>\nendobj\n")
    off8 = len(buf)
    buf.extend(
        b"8 0 obj\n<< /Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached"
        b" /Reason (Second Signer) /M (D:20261209120500Z)"
        b" /ByteRange " + br_placeholder
        + b" /Contents " + contents_placeholder
        + b" >>\nendobj\n"
    )
    off9 = len(buf)
    buf.extend(b"9 0 obj\n<< /Type /Annot /Subtype /Widget /FT /Sig /T (Sig2) /V 8 0 R /Rect [72 580 250 620] /P 3 0 R >>\nendobj\n")

    xref2 = len(buf)
    buf.extend(
        f"xref\n1 1\n{off1:010d} 00000 n \n3 1\n{off3:010d} 00000 n \n8 2\n{off8:010d} 00000 n \n{off9:010d} 00000 n \n".encode('ascii')
    )
    buf.extend(
        f"trailer\n<< /Size 10 /Root 1 0 R /Prev {rev1_xref} >>\nstartxref\n{xref2}\n%%EOF\n".encode('ascii')
    )

    br_pos = buf.index(br_placeholder)
    contents_start = buf.index(contents_placeholder)
    contents_end = contents_start + len(contents_placeholder)
    br_str = f"[0 {contents_start} {contents_end} {len(buf) - contents_end}]".encode('ascii')
    buf[br_pos:br_pos + len(br_placeholder)] = br_str + b" " * (len(br_placeholder) - len(br_str))

    signed_bytes = bytes(buf[:contents_start]) + bytes(buf[contents_end:])
    cms_der = run_openssl([
        'cms', '-sign', '-binary', '-outform', 'DER',
        '-signer', crt2, '-inkey', key2,
        '-md', 'sha256', '-nosmimecap',
    ], input_bytes=signed_bytes)
    hex_cms = cms_der.hex().upper().encode('ascii')
    buf[contents_start + 1:contents_end - 1] = hex_cms + b"0" * (placeholder_hex_len - len(hex_cms))
    with open(out_path, 'wb') as f:
        f.write(buf)


def generate_hostile_blobs(hostile_dir, valid_cms_der):
    os.makedirs(hostile_dir, exist_ok=True)
    rng = random.Random(56001)

    # 1. Deeply nested ASN.1 SEQUENCEs (depth 150 and depth 1000)
    for depth in (150, 1000):
        blob = b'\x05\x00'  # NULL
        for _ in range(depth):
            blob = der_tlv(0x30, blob)
        with open(os.path.join(hostile_dir, f'nested_depth_{depth}.der'), 'wb') as f:
            f.write(blob)

    # 2. Oversized 4 MiB DER OCTET STRING / SEQUENCE
    oversized = der_tlv(0x30, der_tlv(0x04, b'A' * (4 * 1024 * 1024)))
    with open(os.path.join(hostile_dir, 'oversized_4mb.der'), 'wb') as f:
        f.write(oversized)

    # 3. 200 random garbage blobs + 200 bit-flipped mutations of valid CMS DER
    for i in range(200):
        size = rng.choice([0, 1, 2, 8, 64, 512, 4096])
        with open(os.path.join(hostile_dir, f'rand_{i:03d}.der'), 'wb') as f:
            f.write(rng.randbytes(size))

    for i in range(200):
        mut = bytearray(valid_cms_der)
        for _ in range(rng.randint(1, 8)):
            pos = rng.randrange(len(mut))
            mut[pos] ^= rng.randint(1, 255)
        if i % 5 == 0:
            mut = mut[:rng.randrange(1, len(mut))]
        with open(os.path.join(hostile_dir, f'mut_{i:03d}.der'), 'wb') as f:
            f.write(mut)


def main():
    parser = argparse.ArgumentParser(description='Generate T56 signature verification fixtures.')
    parser.add_argument('--out-dir', required=True, help='Output directory for PKI, PDFs, and hostile blobs.')
    args = parser.parse_args()

    out_dir = os.path.abspath(args.out_dir)
    if os.path.exists(out_dir):
        shutil.rmtree(out_dir)
    pki_dir = os.path.join(out_dir, 'pki')
    pdf_dir = os.path.join(out_dir, 'pdfs')
    hostile_dir = os.path.join(out_dir, 'hostile')
    os.makedirs(pdf_dir, exist_ok=True)

    setup_pki(pki_dir)
    k = lambda n: os.path.join(pki_dir, f'{n}.key')
    c = lambda n: os.path.join(pki_dir, f'{n}.crt')

    build_signed_pdf(os.path.join(pdf_dir, '01_valid.pdf'), k('valid'), c('valid'))
    build_signed_pdf(os.path.join(pdf_dir, '02_tampered_content.pdf'), k('valid'), c('valid'), tamper_content=True)
    build_signed_pdf(os.path.join(pdf_dir, '03_appended_incremental.pdf'), k('valid'), c('valid'), append_incremental=True)
    build_signed_pdf(os.path.join(pdf_dir, '04_wrapping_mismatch.pdf'), k('valid'), c('valid'), wrapping_bad_byterange=True)
    build_signed_pdf(os.path.join(pdf_dir, '05_expired_cert.pdf'), k('expired'), c('expired'))
    build_signed_pdf(os.path.join(pdf_dir, '06_not_yet_valid_cert.pdf'), k('future'), c('future'))
    build_signed_pdf(os.path.join(pdf_dir, '07_self_signed.pdf'), k('selfsigned'), c('selfsigned'))
    build_signed_pdf(os.path.join(pdf_dir, '08_wrong_key_usage.pdf'), k('wrong_ku'), c('wrong_ku'))
    build_signed_pdf(os.path.join(pdf_dir, '09_sha1_sig.pdf'), k('valid'), c('valid'), md='sha1')
    build_signed_pdf(os.path.join(pdf_dir, '10_md5_sig.pdf'), k('valid'), c('valid'), md='md5')
    build_signed_pdf(os.path.join(pdf_dir, '11_unsupported_rsa1024.pdf'), k('rsa1024'), c('rsa1024'))
    build_signed_pdf(os.path.join(pdf_dir, '12_rfc3161_timestamped.pdf'), k('valid'), c('valid'), pki_dir=pki_dir, add_timestamp=True)
    build_two_sequential_sigs(os.path.join(pdf_dir, '13_two_sequential_sigs.pdf'), k('valid'), c('valid'), k('valid_ec'), c('valid_ec'))
    build_signed_pdf(os.path.join(pdf_dir, '14_docmdp_cert_p1.pdf'), k('valid'), c('valid'), docmdp_p=1)
    build_signed_pdf(os.path.join(pdf_dir, '15_corrupted_cms.pdf'), k('valid'), c('valid'), corrupt_cms=True)
    build_signed_pdf(os.path.join(pdf_dir, '16_truncated_cms.pdf'), k('valid'), c('valid'), truncate_cms=True)
    build_signed_pdf(os.path.join(pdf_dir, '17_corrupted_signerinfo_sig.pdf'), k('valid'), c('valid'), corrupt_cms_mode='signerinfo_sig')
    build_signed_pdf(os.path.join(pdf_dir, '18_corrupted_signed_attrs.pdf'), k('valid'), c('valid'), corrupt_cms_mode='signed_attrs')
    build_signed_pdf(os.path.join(pdf_dir, '19_corrupted_msg_digest_attr.pdf'), k('valid'), c('valid'), corrupt_cms_mode='msg_digest_attr')

    # Extract valid CMS DER for hostile mutation base
    valid_cms = run_openssl([
        'cms', '-sign', '-binary', '-outform', 'DER',
        '-signer', c('valid'), '-inkey', k('valid'), '-md', 'sha256', '-nosmimecap',
    ], input_bytes=b'hostile seed payload')
    generate_hostile_blobs(hostile_dir, valid_cms)

    print(f"Generated {len(os.listdir(pdf_dir))} PDF fixtures and {len(os.listdir(hostile_dir))} hostile DER blobs in {out_dir}")


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Signed APKs for the host tests of src/apk_verify.c: a zip signed with APK Signature Scheme v2
(or v3) by a throw-away key made here, plus broken ones (changed contents, another signer's
certificate, no signature). Prints the good certificate's SHA-256."""
import datetime, hashlib, io, os, struct, sys, zipfile

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, padding, rsa
from cryptography.x509.oid import NameOID


def lp(b):
    return struct.pack("<I", len(b)) + b


def cert_for(key, name):
    subject = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, name)])
    now = datetime.datetime(2026, 1, 1)
    return (x509.CertificateBuilder().subject_name(subject).issuer_name(subject).public_key(key.public_key())
            .serial_number(1).not_valid_before(now).not_valid_after(now + datetime.timedelta(days=3650))
            .sign(key, hashes.SHA256()))


def chunked(sections, h):
    digests = []
    for sec in sections:
        for i in range(0, len(sec), 1 << 20):
            c = sec[i:i + (1 << 20)]
            digests.append(h(b"\xa5" + struct.pack("<I", len(c)) + c).digest())
    return h(b"\x5a" + struct.pack("<I", len(digests)) + b"".join(digests)).digest()


def zip_parts(entries):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as z:
        for name, data in entries:
            z.writestr(name, data)
    raw = buf.getvalue()
    eocd = raw.rfind(b"PK\x05\x06")
    cd_off = struct.unpack("<I", raw[eocd + 16:eocd + 20])[0]
    return raw[:cd_off], raw[cd_off:eocd], raw[eocd:]


def sign(entries, key, cert, algo, scheme="v2", cert_in_block=None):
    s1, cd, eocd = zip_parts(entries)
    eocd_for_digest = eocd[:16] + struct.pack("<I", len(s1)) + eocd[20:]
    h = hashlib.sha512 if algo in (0x0102, 0x0104, 0x0202) else hashlib.sha256
    hh = hashes.SHA512() if h is hashlib.sha512 else hashes.SHA256()
    digest = chunked([s1, cd, eocd_for_digest], h)
    der = (cert_in_block or cert).public_bytes(serialization.Encoding.DER)
    digests = lp(lp(struct.pack("<I", algo) + lp(digest)))
    v3 = scheme in ("v3", "v3.1")
    signed = digests + lp(lp(der)) + (struct.pack("<II", 24, 0x7FFFFFFF) if v3 else b"") + lp(b"")
    if algo in (0x0103, 0x0104):
        sig = key.sign(signed, padding.PKCS1v15(), hh)
    elif algo in (0x0101, 0x0102):
        sig = key.sign(signed, padding.PSS(padding.MGF1(hh), hh.digest_size), hh)
    else:
        sig = key.sign(signed, ec.ECDSA(hh))
    pub = key.public_key().public_bytes(serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo)
    signer = lp(signed) + (struct.pack("<II", 24, 0x7FFFFFFF) if v3 else b"") + \
        lp(lp(struct.pack("<I", algo) + lp(sig))) + lp(pub)
    value = lp(lp(signer))
    sid = {"v2": 0x7109871A, "v3": 0xF05368C0, "v3.1": 0x1B93AD61}[scheme]
    pairs = struct.pack("<QI", len(value) + 4, sid) + value
    size = len(pairs) + 8 + 16
    block = struct.pack("<Q", size) + pairs + struct.pack("<Q", size) + b"APK Sig Block 42"
    eocd_final = eocd[:16] + struct.pack("<I", len(s1) + len(block)) + eocd[20:]
    return s1 + block + cd + eocd_final


def main(out):
    os.makedirs(out, exist_ok=True)
    rsa_key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    ec_key = ec.generate_private_key(ec.SECP256R1())
    other = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    cert, ec_cert, other_cert = cert_for(rsa_key, "Test"), cert_for(ec_key, "Test EC"), cert_for(other, "Other")
    # a library bigger than a chunk, so the 1 MB chunks are crossed
    entries = [("AndroidManifest.xml", b"m" * 100), ("lib/arm64-v8a/libgame.so", os.urandom(1_500_000))]

    def put(name, data):
        open(os.path.join(out, name), "wb").write(data)

    put("v2-rsa.apk", sign(entries, rsa_key, cert, 0x0103))
    put("v2-rsa-sha512.apk", sign(entries, rsa_key, cert, 0x0104))
    put("v2-pss.apk", sign(entries, rsa_key, cert, 0x0101))
    put("v3-rsa.apk", sign(entries, rsa_key, cert, 0x0103, "v3"))
    put("v31-rsa.apk", sign(entries, rsa_key, cert, 0x0103, "v3.1"))
    put("v2-ecdsa.apk", sign(entries, ec_key, ec_cert, 0x0201))
    good = bytearray(sign(entries, rsa_key, cert, 0x0103))
    good[200] ^= 1  # a byte of the contents changed after signing
    put("changed.apk", bytes(good))
    put("other-cert.apk", sign(entries, rsa_key, cert, 0x0103, cert_in_block=other_cert))
    s1, cd, eocd = zip_parts(entries)
    put("unsigned.apk", s1 + cd + eocd)
    print(hashlib.sha256(cert.public_bytes(serialization.Encoding.DER)).hexdigest())
    print(hashlib.sha256(ec_cert.public_bytes(serialization.Encoding.DER)).hexdigest())


if __name__ == "__main__":
    main(sys.argv[1])

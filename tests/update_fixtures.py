#!/usr/bin/env python3
"""A fake release for the host test of src/game_update.c: <out>/serve/ holds what the fake HTTPS
answers (the release JSON, the APKs), <out>/games/ the version already there. The APKs are signed
(sign_fixtures.py) with real-looking manifests (make_fixtures.py). Prints the trusted cert's SHA-256."""
import hashlib, json, os, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import rsa
from make_fixtures import axml
from sign_fixtures import cert_for, sign

PKG = "com.example.game"


def manifest(vc, split=None):
    a = [("package", PKG), ("versionCode", vc)]
    if split:
        a.append(("split", split))
    return axml(a)


def main(out):
    serve, games = os.path.join(out, "serve"), os.path.join(out, "games")
    os.makedirs(serve, exist_ok=True)
    os.makedirs(games, exist_ok=True)
    key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    bad = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    cert, bad_cert = cert_for(key, "Game"), cert_for(bad, "Not the game")

    def put(path, data):
        open(path, "wb").write(data)

    put(f"{serve}/{PKG}-200.apk", sign([("AndroidManifest.xml", manifest(200)), ("assets/a", b"a")], key, cert, 0x0103))
    put(f"{serve}/{PKG}-config.arm64_v8a-200.apk",
        sign([("AndroidManifest.xml", manifest(200, "config.arm64_v8a")), ("lib/arm64-v8a/libg.so", b"x" * 5000)], key, cert, 0x0103))
    put(f"{serve}/{PKG}-config.x86_64-200.apk",
        sign([("AndroidManifest.xml", manifest(200, "config.x86_64"))], key, cert, 0x0103))
    # the same release, its base signed by someone else (served under /evil/)
    os.makedirs(f"{serve}/evil", exist_ok=True)
    put(f"{serve}/evil/{PKG}-200.apk", sign([("AndroidManifest.xml", manifest(200))], bad, bad_cert, 0x0103))
    # the version on the console now
    put(f"{games}/{PKG}-100.apk", sign([("AndroidManifest.xml", manifest(100))], key, cert, 0x0103))

    def release(prefix):
        names = [f"{PKG}-200.apk", f"{PKG}-config.arm64_v8a-200.apk", f"{PKG}-config.x86_64-200.apk", "manifest.json"]
        return {"tag_name": "200", "name": "2.0 (200)", "assets": [
            {"name": n, "browser_download_url": f"https://example.test/{prefix}{n}"} for n in names]}

    json.dump(release(""), open(f"{serve}/latest.json", "w"))
    json.dump(release("evil/"), open(f"{serve}/latest-evil.json", "w"))
    print(hashlib.sha256(cert.public_bytes(serialization.Encoding.DER)).hexdigest())


if __name__ == "__main__":
    main(sys.argv[1])

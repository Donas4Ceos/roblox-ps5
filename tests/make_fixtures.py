#!/usr/bin/env python3
"""Synthetic APKs for the host tests: a binary AndroidManifest.xml (package, versionCode and,
for a split, split=...) in a zip, plus a lib/arm64-v8a/ or assets/ entry. No real game's files."""
import os, struct, sys, zipfile


def axml(attrs):
    """attrs: [(name, str value | int)] on one <manifest> tag."""
    strings = ["manifest"] + [n for n, _ in attrs] + [v for _, v in attrs if isinstance(v, str)]
    idx = {s: i for i, s in reversed(list(enumerate(strings)))}
    data = b""
    offsets = []
    for s in strings:
        offsets.append(len(data))
        data += struct.pack("<H", len(s)) + s.encode("utf-16-le") + b"\0\0"
    while len(data) % 4:
        data += b"\0"
    hdr = 28
    strings_start = hdr + 4 * len(strings)
    pool = struct.pack("<HHIIIIII", 0x0001, hdr, strings_start + len(data), len(strings), 0, 0, strings_start, 0)
    pool += b"".join(struct.pack("<I", o) for o in offsets) + data
    body = b""
    for name, v in attrs:
        if isinstance(v, str):
            body += struct.pack("<IIIHBBI", 0xFFFFFFFF, idx[name], idx[v], 8, 0, 0x03, idx[v])
        else:
            body += struct.pack("<IIIHBBI", 0xFFFFFFFF, idx[name], 0xFFFFFFFF, 8, 0, 0x10, v)
    tag = struct.pack("<HHIII", 0x0102, 16, 36 + len(body), 1, 0xFFFFFFFF)
    tag += struct.pack("<IIHHHHHH", 0xFFFFFFFF, idx["manifest"], 0x14, 0x14, len(attrs), 0, 0, 0) + body
    x = pool + tag
    return struct.pack("<HHI", 0x0003, 8, 8 + len(x)) + x


def apk(path, pkg, vc, split=None, extra=()):
    attrs = [("package", pkg), ("versionCode", vc)]
    if split:
        attrs.append(("split", split))
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("AndroidManifest.xml", axml(attrs))
        for name in extra:
            z.writestr(name, b"x")


def main(out):
    os.makedirs(out, exist_ok=True)
    # Roblox-like split install copied file by file (what the console had on 2026-12-11)
    apk(f"{out}/com.example.game-24086.apk", "com.example.game", 24086, extra=["assets/content/a.txt"])
    apk(f"{out}/com.example.game-config.arm64_v8a-24086.apk", "com.example.game", 24086, "config.arm64_v8a",
        extra=["lib/arm64-v8a/libgame.so"])
    apk(f"{out}/com.example.game-config.armeabi_v7a-24086.apk", "com.example.game", 24086, "config.armeabi_v7a",
        extra=["lib/armeabi-v7a/libgame.so"])
    apk(f"{out}/com.example.game-config.arm64_v8a-22294.apk", "com.example.game", 22294, "config.arm64_v8a")
    apk(f"{out}/com.other.app-config.arm64_v8a.apk", "com.other.app", 24086, "config.arm64_v8a")
    os.makedirs(f"{out}/old", exist_ok=True)
    apk(f"{out}/old/com.example.game-old.apk", "com.example.game", 1)


if __name__ == "__main__":
    main(sys.argv[1])

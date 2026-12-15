#!/usr/bin/env python3
"""tools/make_apks.py <base.apk> <split.apk>... -o <out.apks> [--package com.roblox.client]

A bundle Hydroid reads in full: base.apk and split_<name>.apk entries STORED (not deflated: the
library reads base.apk's manifest in place, src/game_file.c), and a manifest.json naming the
package. A bundle made with a zip tool's defaults (deflate) loses its package: the app then runs
under the file's name and the per-game settings (Roblox's shared JIT, warm start) stay off."""
import argparse, json, os, re, sys, zipfile


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("base")
    ap.add_argument("splits", nargs="*")
    ap.add_argument("-o", "--out", required=True)
    ap.add_argument("--package", help="the package (default: from the base's file name, e.g. com.roblox.client-24086.apk)")
    a = ap.parse_args()
    pkg = a.package
    if not pkg:
        m = re.match(r"([a-zA-Z0-9_]+(?:\.[a-zA-Z0-9_]+)+?)(?:-\d+)?\.apk$", os.path.basename(a.base))
        if not m:
            sys.exit("no package in the base's name: give --package")
        pkg = m.group(1)
    with zipfile.ZipFile(a.out, "w", zipfile.ZIP_STORED) as z:
        z.writestr("manifest.json", json.dumps({"package_name": pkg, "split_apks": []}))
        z.write(a.base, "base.apk")
        for s in a.splits:
            m = re.search(r"config\.([A-Za-z0-9_]+)", os.path.basename(s))
            name = f"split_config.{m.group(1)}.apk" if m else "split_" + os.path.basename(s)
            z.write(s, name)
    with zipfile.ZipFile(a.out) as z:
        for i in z.infolist():
            assert i.compress_type == zipfile.ZIP_STORED, i.filename
            print(f"{i.filename}  {i.file_size} bytes, stored")
    print(f"{a.out}: {pkg}")


if __name__ == "__main__":
    main()

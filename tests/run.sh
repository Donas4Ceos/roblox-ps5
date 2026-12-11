#!/bin/sh
# Host tests (Linux, gcc or clang, zlib): bash tests/run.sh
# Built with AddressSanitizer + UndefinedBehaviorSanitizer; the fixtures are synthetic APKs.
set -eu
repo=$(cd -- "$(dirname -- "$0")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cc=${CC:-cc}
mkdir -p "$work/app0"
python3 -I "$repo/tests/make_fixtures.py" "$work/games"
"$cc" -std=gnu11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -w \
    -DAPP0="\"$work/app0\"" -I"$repo/src" -I"$repo/src/compat" -I"$repo/third_party" -I"$repo/third_party/stb" \
    "$repo/tests/test_game_file.c" "$repo/src/game_file.c" -lz -lm -o "$work/test_game_file"
"$work/test_game_file" "$work/games"

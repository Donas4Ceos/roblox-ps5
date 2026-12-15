#!/bin/sh
# Host tests (Linux, gcc or clang, zlib, python3 with "cryptography"): sh tests/run.sh
# Built with AddressSanitizer + UndefinedBehaviorSanitizer. The fixtures are synthetic APKs, signed
# here with throw-away keys; no game's files. mbedTLS is built once for the PC
# (third_party/build-mbedtls.sh pc, into $MBEDTLS_OUT, default ~/.cache/hydroid-mbedtls).
set -eu
repo=$(cd -- "$(dirname -- "$0")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cc=${CC:-cc}
export MBEDTLS_SRC=${MBEDTLS_SRC:-$HOME/.cache/hydroid-mbedtls/src} MBEDTLS_OUT=${MBEDTLS_OUT:-$HOME/.cache/hydroid-mbedtls/out}
# (a path: build-mbedtls.sh names its own compile function cc, which a bare "cc" would call again)
CC=$(command -v "$cc") bash "$repo/third_party/build-mbedtls.sh" pc >/dev/null
mbed="-I$MBEDTLS_SRC/include -DMBEDTLS_USER_CONFIG_FILE=\"mbedtls_hydroid.h\""
mbed_lib=$MBEDTLS_OUT/pc/libmbedtls_all.a
build() { # build <out> <sources...>
    out=$1
    shift
    # shellcheck disable=SC2086
    "$cc" -std=gnu11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -w \
        -DAPP0="\"$work/app0\"" -I"$repo/src" -I"$repo/src/compat" -I"$repo/third_party" -I"$repo/third_party/stb" \
        $mbed "$@" "$mbed_lib" -lz -lm -o "$work/$out"
}
mkdir -p "$work/app0"

python3 -I "$repo/tests/make_fixtures.py" "$work/games"
build test_game_file "$repo/tests/test_game_file.c" "$repo/src/game_file.c"
"$work/test_game_file" "$work/games"

certs=$(python3 -I "$repo/tests/sign_fixtures.py" "$work/signed")
build test_apk_verify "$repo/tests/test_apk_verify.c" "$repo/src/apk_verify.c"
# shellcheck disable=SC2086
"$work/test_apk_verify" "$work/signed" $certs

cert=$(python3 -I "$repo/tests/update_fixtures.py" "$work/update")
build test_game_update "$repo/tests/test_game_update.c" "$repo/src/game_update.c" "$repo/src/game_file.c" "$repo/src/apk_verify.c"
"$work/test_game_update" "$work/update" "$cert"

build test_droid_locale -DDROID_PC "$repo/tests/test_droid_locale.c" "$repo/src/droid_locale.c"
"$work/test_droid_locale"

build test_guest_sort "$repo/tests/test_guest_sort.c"
"$work/test_guest_sort"

build test_ramdb_atomic "$repo/tests/test_ramdb_atomic.c" "$repo/src/ramdb_atomic.c"
"$work/test_ramdb_atomic"

build test_rbx_webview "$repo/tests/test_rbx_webview.c" "$repo/src/rbx_webview.c"
"$work/test_rbx_webview"

if [ "$(uname -m)" = x86_64 ]; then
    build test_x86_imports -pthread "$repo/tests/test_x86_imports.c"
    "$work/test_x86_imports"
fi

#!/usr/bin/env bash
# mbedTLS 3.6.8 for the console -> $PS5_DEPS/lib/libmbedtls_all.a (+ include/mbedtls, include/psa).
# The mod browser (ps5/src/https_ps5.c) uses it for HTTPS to mods.sm64coopdx.com. Entropy: ps5/deps/mbedtls_ps5_config.h.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
sdk=${PS5_SDK:-$HOME/khdays-build/ps5-sdk}
d=${SM64_DEPS_DIR:-$HOME/sm64-ps5/deps}
p=${PS5_DEPS:-$d/prefix}
v=3.6.8
sum=bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b
mkdir -p "$d/src" "$p/lib" "$p/include"
cd "$d/src"
[ -f mbedtls-$v.tar.bz2 ] || curl -sSfLO https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$v/mbedtls-$v.tar.bz2
echo "$sum  mbedtls-$v.tar.bz2" | sha256sum -c --quiet
[ -d mbedtls-$v ] || tar xf mbedtls-$v.tar.bz2
rm -rf "$d/build-mbedtls" && mkdir -p "$d/build-mbedtls" && cd "$d/build-mbedtls"
fail=0
for f in "$d/src/mbedtls-$v/library/"*.c; do
  b=$(basename "$f" .c)
  "$sdk/bin/prospero-clang" -O2 -fPIC -I"$d/src/mbedtls-$v/include" -I"$d/src/mbedtls-$v/library" -I"$here/../deps" \
      '-DMBEDTLS_USER_CONFIG_FILE="mbedtls_ps5_config.h"' -c "$f" -o "$b.o" 2> "$b.err" || { echo "FAIL $f"; head -5 "$b.err"; fail=1; }
done
[ $fail = 0 ]
rm -f "$p/lib/libmbedtls_all.a"; "$sdk/bin/prospero-ar" rcs "$p/lib/libmbedtls_all.a" *.o
rm -rf "$p/include/mbedtls" "$p/include/psa"
cp -r "$d/src/mbedtls-$v/include/mbedtls" "$d/src/mbedtls-$v/include/psa" "$p/include/"
cp "$here/../deps/mbedtls_ps5_config.h" "$p/include/mbedtls/"
echo "mbedtls ok"; ls -la "$p/lib/libmbedtls_all.a"

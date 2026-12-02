#!/usr/bin/env bash
# CoopNet (coop-deluxe/coopnet common/) + libjuice 1.6.2 for the console -> ~/sm64-ps5/deps/prefix/lib
set -uo pipefail
sdk=$HOME/khdays-build/ps5-sdk
CC=$sdk/bin/prospero-clang
CXX=$sdk/bin/prospero-clang++
AR=$sdk/bin/prospero-ar
d=$HOME/sm64-ps5/deps
p=$d/prefix
patch=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)/patches/coopnet-freebsd-socket.patch
mkdir -p $d/src $p/lib && cd $d/src
[ -d coopnet ] || { git clone -q https://github.com/coop-deluxe/coopnet.git && git -C coopnet checkout -q 9d9b3dd; }
# the console is FreeBSD: its interface hardware addresses come as AF_LINK, as on macOS (skipped once applied)
git -C coopnet apply --check "$patch" 2>/dev/null && git -C coopnet apply "$patch"
[ -d libjuice ] || git clone -q --depth 1 --branch v1.6.2 https://github.com/paullouisageneau/libjuice.git
# libjuice: non-blocking sockets the console accepts (SO_NBIO), a pipe drain that cannot block (skipped once applied)
git -C libjuice apply --check "${patch%/*}/libjuice-ps5-nonblocking.patch" 2>/dev/null && git -C libjuice apply "${patch%/*}/libjuice-ps5-nonblocking.patch"
fail=0
rm -rf $d/build-juice && mkdir -p $d/build-juice && cd $d/build-juice
# juice_ps5_netdb: address lookups that work on the console (its getaddrinfo fails for passive binds), force-included
for f in $d/src/libjuice/src/*.c "${patch%/*}/juice_ps5_netdb.c"; do
  $CC -O2 -fPIC -DJUICE_STATIC -DJUICE_EXPORTS -DUSE_NETTLE=0 -DNO_SERVER -include "${patch%/*}/juice_ps5_netdb.h" -I$d/src/libjuice/include -I$d/src/libjuice/include/juice -I$d/src/libjuice/src -c $f -o $(basename $f .c).o 2> $(basename $f .c).err || { echo "FAIL $f"; head -5 $(basename $f .c).err; fail=1; }
done
rm -f $p/lib/libjuice.a; $AR rcs $p/lib/libjuice.a *.o
rm -rf $d/build-coopnet && mkdir -p $d/build-coopnet && cd $d/build-coopnet
for f in $d/src/coopnet/common/*.cpp; do
  $CXX -O2 -fPIC -std=c++17 -DJUICE_STATIC ${COOPNET_LOGGING:+-DLOGGING} -I$d/src/coopnet/common -I$d/src/libjuice/include -c $f -o $(basename $f .cpp).o 2> $(basename $f .cpp).err || { echo "FAIL $f"; head -8 $(basename $f .cpp).err; fail=1; }
done
rm -f $p/lib/libcoopnet.a; $AR rcs $p/lib/libcoopnet.a *.o
echo "fail=$fail"; ls -la $p/lib/libjuice.a $p/lib/libcoopnet.a

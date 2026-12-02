#!/usr/bin/env bash
# Console builds of sm64coopdx's dependencies into $PS5_DEPS (default ~/sm64-ps5/deps/prefix):
#   Lua 5.3.5 and zlib 1.3.1 (static), the SDL2 2.30.10 headers (the console SDL is ps5/src/sdl2_ps5.c),
#   glslang (copied from a console build, $GLSLANG_PREFIX, default the GoW: Ascension port's ~/gow-ps5/deps/ps5-prefix),
#   then CoopNet + libjuice (ps5/tools/build-coopnet.sh).
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
sdk=${PS5_SDK:-$HOME/khdays-build/ps5-sdk}
CC=$sdk/bin/prospero-clang
AR=$sdk/bin/prospero-ar
d=${SM64_DEPS_DIR:-$HOME/sm64-ps5/deps}
p=${PS5_DEPS:-$d/prefix}
glslang=${GLSLANG_PREFIX:-$HOME/gow-ps5/deps/ps5-prefix}
mkdir -p $d/src $p/include $p/lib
cd $d/src
[ -f lua-5.3.5.tar.gz ] || curl -sSLO https://www.lua.org/ftp/lua-5.3.5.tar.gz
[ -f zlib-1.3.1.tar.gz ] || curl -sSLO https://zlib.net/fossils/zlib-1.3.1.tar.gz
[ -f SDL2-2.30.10.tar.gz ] || curl -sSLO https://github.com/libsdl-org/SDL/releases/download/release-2.30.10/SDL2-2.30.10.tar.gz
for t in lua-5.3.5 zlib-1.3.1 SDL2-2.30.10; do [ -d $t ] || tar xf $t.tar.gz; done

CFL="-O2 -fPIC -fno-emulated-tls -ftls-model=local-exec"
# Lua 5.3.5 (static, no dlopen)
rm -rf $d/build-lua && mkdir -p $d/build-lua && cd $d/build-lua
for f in $d/src/lua-5.3.5/src/*.c; do
  b=$(basename $f .c); [[ $b == lua || $b == luac ]] && continue
  $CC $CFL -DLUA_COMPAT_5_2 -c $f -o $b.o
done
rm -f $p/lib/liblua53.a; $AR rcs $p/lib/liblua53.a *.o
# zlib
rm -rf $d/build-z && mkdir -p $d/build-z && cd $d/build-z
for b in adler32 crc32 deflate infback inffast inflate inftrees trees zutil compress uncompr gzclose gzlib gzread gzwrite; do
  $CC $CFL -DHAVE_UNISTD_H -c $d/src/zlib-1.3.1/$b.c -o $b.o
done
rm -f $p/lib/libz.a; $AR rcs $p/lib/libz.a *.o
cp $d/src/zlib-1.3.1/zlib.h $d/src/zlib-1.3.1/zconf.h $p/include/
# SDL2 headers only
rm -rf $p/include/SDL2 && mkdir -p $p/include/SDL2 && cp $d/src/SDL2-2.30.10/include/*.h $p/include/SDL2/
# glslang (runtime GLSL -> SPIR-V for the renderer)
for l in SPIRV glslang MachineIndependent GenericCodeGen OSDependent glslang-default-resource-limits; do
  cp "$glslang/lib/lib$l.a" $p/lib/
done
rm -rf $p/include/glslang && cp -r "$glslang/include/glslang" $p/include/
# mbedTLS (HTTPS for the mod browser)
bash "$here/build-mbedtls.sh"
# CoopNet + libjuice
bash "$here/build-coopnet.sh"
echo deps ok; ls -la $p/lib

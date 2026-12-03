#!/usr/bin/env bash
# sm64coopdx on the PS5 (title PPSA99640): build, convert, sign, and optionally upload.
#
#   ps5/build.sh                 build into build/us_pc, the title folder in $SM64_DIST (default ~/sm64-ps5/dist/PPSA99640)
#   ps5/build.sh --deploy [ip]   ... and upload it to /data/homebrew/PPSA99640 (FTP on 2121)
#
# Needs the PS5 payload SDK (~/khdays-build/ps5-sdk), the console builds of Lua, zlib, glslang and the SDL2 headers
# ($PS5_DEPS, default ~/sm64-ps5/deps/prefix), PS5_Vulkan (ps5-native-tool, libc.prx, RADV) and the AGC link stubs.
# The game data comes from the player's own ROM at run time: put baserom.us.z64 in /data/homebrew/PPSA99640/user.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
src=$(dirname "$here")
tid=PPSA99640
sdk=${PS5_SDK:-$HOME/khdays-build/ps5-sdk}
vulkan=${PS5_VULKAN_DIR:-/mnt/c/kb/PS5_Vulkan}
tool=${PS5_NATIVE_TOOL:-$vulkan/build/host/ps5-native-tool}
agc=${PS5_AGC_STUBS:-$HOME/pkp-ps5-build/agc-stubs}
dist=${SM64_DIST:-$HOME/sm64-ps5/dist/$tid}
host=${PS5_HOST:-192.168.1.192}
b=$src/build/us_pc

echo "==> [1/4] build"
make -C "$src" TARGET_PS5=1 -j"${JOBS:-12}"

echo "==> [2/4] convert and sign"
stubs=$b/ps5-title/stubs
mkdir -p "$stubs" "$b/ps5-title/link"
"$sdk/bin/prospero-clang" -O2 -fPIC -c "$here/stubs/common_dialog_stub.c" -o "$stubs/libSceCommonDialog.o"
"$sdk/bin/prospero-lld" --shared -soname libSceCommonDialog.prx -o "$stubs/libSceCommonDialog.so" "$stubs/libSceCommonDialog.o"
"$sdk/bin/llvm-strip" --strip-debug -o "$b/ps5-title/sm64coopdx.stripped" "$b/sm64coopdx"
rm -rf "$dist"
mkdir -p "$dist/sce_sys" "$dist/sce_module"
"$tool" link --in "$b/ps5-title/sm64coopdx.stripped" --out "$b/ps5-title/link/eboot.elf" --stub-dir "$sdk/target/lib" \
    --stub "$agc/libSceAgc.so" --stub "$agc/libSceAgcDriver.so" --stub "$stubs/libSceCommonDialog.so" \
    --module-sdk 0x02000009 --companion-sdk 0x08050001 --file-name eboot.elf
"$tool" self --sign --in "$b/ps5-title/link/eboot.elf" --out "$dist/eboot.bin" --magic 0x1D3D154F
"$tool" self --inspect --file "$dist/eboot.bin" | grep -E 'container|integrity' || true

echo "==> [3/4] title folder ($dist)"
cp "$here/param.json" "$dist/sce_sys/param.json"
if [[ -f $here/art/icon0.png ]]; then cp "$here/art/icon0.png" "$dist/sce_sys/icon0.png"
elif [[ -f $sdk/samples/install_app/FAKE02932/icon0.png ]]; then cp "$sdk/samples/install_app/FAKE02932/icon0.png" "$dist/sce_sys/"; fi
# the home-screen backdrop: 3840x2160 BC7 DDS (ps5/art/pic0.dds, made by ps5/tools/make-backdrop.py), shown when the
# title is selected (pic0) and while it starts (pic1)
if [[ -f $here/art/pic0.dds ]]; then
    cp "$here/art/pic0.dds" "$dist/sce_sys/pic0.dds"
    cp "$here/art/pic0.dds" "$dist/sce_sys/pic1.dds"
fi
cp "$vulkan/runtime/libc.prx" "$dist/sce_module/libc.prx"
for d in lang mods palettes dynos; do [[ -d $b/$d ]] && cp -r "$b/$d" "$dist/"; done
# the launcher art, and the CA bundle the mod browser checks HTTPS certificates against
mkdir -p "$dist/ps5"
cp "$here/art/launcher_bg.png" "$dist/ps5/launcher_bg.png"
cp "${CA_BUNDLE:-/etc/ssl/certs/ca-certificates.crt}" "$dist/ps5/cacert.pem"
printf '    eboot.bin %s bytes\n' "$(stat -c%s "$dist/eboot.bin")"

if [[ ${1:-} == --deploy ]]; then
    host=${2:-$host}
    echo "==> [4/4] upload to $host:/data/homebrew/$tid"
    python3 "$here/upload.py" "$dist" "$host" "$tid"
else
    echo "==> [4/4] not uploaded (pass --deploy)"
fi

#!/usr/bin/env bash
# The title link for sm64coopdx on the PS5 (called by the Makefile with TARGET_PS5=1): ps5/link.sh OUT OBJECTS...
# Follows the God of War: Ascension PS5 port's link (ascension/ps5/ps5.cmake), which follows the Pokopia PS5 port:
# the title CRT and libc wraps (ps5/title), RADV linked whole, the AGC stubs, the platform layer's libc additions.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
out=$1; shift
sdk=${PS5_SDK:-$HOME/khdays-build/ps5-sdk}
deps=${PS5_DEPS:-$HOME/sm64-ps5/deps/prefix}
vulkan=${PS5_VULKAN_DIR:-/mnt/c/kb/PS5_Vulkan}
agc=${PS5_AGC_STUBS:-$HOME/pkp-ps5-build/agc-stubs}
radv=${PS5_RADV_ARCHIVE:-$HOME/sm64-ps5/deps/libvulkan_radeon.ps5.a}
sysroot=$sdk/target
CXX=$sdk/bin/prospero-clang++
CC=$sdk/bin/prospero-clang
obj=$(dirname "$out")/ps5-title
mkdir -p "$obj"

[[ -f $radv ]] || cp "$vulkan/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a" "$radv"

# libSceCommonDialog has no SDK stub (ps5/stubs builds one); the keyboard (ps5/src/ime_ps5.c) imports it and libSceImeDialog
mkdir -p "$obj/stubs"
"$CC" -O2 -fPIC -c "$here/stubs/common_dialog_stub.c" -o "$obj/stubs/libSceCommonDialog.o"
"$sdk/bin/prospero-lld" --shared -soname libSceCommonDialog.prx -o "$obj/stubs/libSceCommonDialog.so" "$obj/stubs/libSceCommonDialog.o"

# the title runtime
tobjs=()
for f in "$here"/title/*.cpp; do
    o=$obj/$(basename "$f" .cpp).o
    if [[ ! -f $o || $f -nt $o ]]; then "$CXX" -O2 -fPIC -std=c++20 -c "$f" -o "$o"; fi
    tobjs+=("$o")
done

# the platform layer's libc additions, bound by name (as ps5.cmake does)
platform=$sysroot/lib/libps5platform.a
builtins="$("$CXX" --print-resource-dir)/lib/linux/libclang_rt.builtins-x86_64.a"
[[ -f $builtins ]] || builtins=$sysroot/lib/libclang_rt.builtins-x86_64.a
exports=$("$sdk/bin/llvm-nm" --defined-only "$platform" 2>/dev/null | sed -n 's/.* T ps5_\([A-Za-z0-9_]*\)$/\1/p' | sort -u)
skip=" opendir fdopendir readdir rewinddir dirfd closedir openat unlinkat fchmodat fstatat mkdirat renameat statvfs fstatvfs access utimensat futimens clock_nanosleep mkstemp readlink link symlink __cxa_thread_atexit_impl "
names="qsort_r mkstemps openlog popen pclose __xuname __assert __memset_chk regcomp regexec regfree regerror localtime_r newlocale freelocale strtod_l strtof_l dladdr localeconv_l strtoll_l strtoull_l strtold_l snprintf_l sscanf_l asprintf_l strcoll_l strxfrm_l strftime_l wcscoll_l wcsxfrm_l btowc_l wctob_l iswctype_l mbrlen_l mbrtowc_l mbsrtowcs_l mbsnrtowcs_l wcrtomb_l wcsnrtombs_l mbtowc_l ___mb_cur_max_l ___runetype_l ___tolower_l ___toupper_l __runes_for_locale catopen catgets catclose backtrace backtrace_symbols_fd arc4random arc4random_buf arc4random_uniform gmtime_r getaddrinfo freeaddrinfo if_nameindex if_freenameindex nl_langinfo nl_langinfo_l getpwuid_r posix_fallocate memfd_create localeconv strcasestr open_memstream"
map=$obj/radv-platform-local.map
defs=()
{
    echo "{"; echo "    local:"
    # the game defines these libc names itself; they must not become exports of the title
    for n in atan2f; do echo "        $n;"; done
    for n in $names; do
        if grep -qx "$n" <<<"$exports" && [[ $skip != *" $n "* ]]; then
            defs+=("-Wl,--defsym=$n=ps5_$n"); echo "        $n;"
        fi
    done
    echo "};"
} > "$map"

wraps=()
for w in realpath printf vprintf puts putchar pthread_create pthread_exit malloc calloc realloc free posix_memalign \
         aligned_alloc memalign malloc_usable_size reallocf reallocarray getline getdelim opendir fdopendir readdir \
         rewinddir dirfd closedir openat unlinkat fchmodat fstatat mkdirat renameat statvfs fstatvfs statfs fstatfs \
         access getcwd utimensat futimens sysconf pthread_getaffinity_np pthread_setaffinity_np mkstemp tmpfile readlink \
         link symlink umask lstat clock_nanosleep clock_gettime pathconf fork vfork setsid getresuid getresgid read pread \
         write pwrite fread fwrite fclose fflush mtx_init mtx_lock mtx_timedlock mtx_trylock mtx_unlock cnd_init cnd_wait \
         cnd_timedwait cnd_signal cnd_broadcast thrd_create thrd_join thrd_detach; do
    wraps+=("-Wl,--wrap=$w")
done

rsp=$obj/objects.rsp
printf '%s\n' "$@" > "$rsp"

"$CXX" --sysroot="$sysroot" -O2 \
    -lkernel -Wl,--as-needed -nostartfiles "${wraps[@]}" \
    -Wl,--exclude-libs=ALL -Wl,--eh-frame-hdr -Wl,--build-id=none -Wl,--no-dependent-libraries \
    "-Wl,-T,$here/title/ps5-pie.ld" \
    -Wl,--whole-archive "$radv" -Wl,--no-whole-archive "${defs[@]}" \
    -Wl,--error-limit=0 -Wl,--allow-multiple-definition "-Wl,--version-script=$map" \
    "${tobjs[@]}" @"$rsp" -o "$out" \
    "$deps/lib/libcoopnet.a" "$deps/lib/libjuice.a" "$deps/lib/libmbedtls_all.a" "$deps/lib/liblua53.a" "$deps/lib/libz.a" \
    -Wl,--start-group "$deps/lib/libSPIRV.a" "$deps/lib/libglslang.a" "$deps/lib/libMachineIndependent.a" \
        "$deps/lib/libGenericCodeGen.a" "$deps/lib/libOSDependent.a" "$deps/lib/libglslang-default-resource-limits.a" -Wl,--end-group \
    -lSceImeDialog "$obj/stubs/libSceCommonDialog.so" -lScePad -lSceAudioOut -lSceUserService -lSceSystemService -lSceNet -lSceNetCtl -lSceVideoOut \
    "$agc/libSceAgc.so" "$agc/libSceAgcDriver.so" \
    -Wl,--start-group "$builtins" "$platform" -Wl,--end-group
echo "linked $out"

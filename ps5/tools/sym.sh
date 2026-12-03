#!/usr/bin/env bash
# Symbolize "[dump]" lines from /app0/sm64-log.txt (ps5/src/ps5_dump.c) against the unstripped build.
#   ps5/tools/sym.sh [log]      default: fetch the log from the console ($PS5_HOST, FTP 2121)
# Offsets beyond the image (0x7ffc..., 0x800...) are system modules (libkernel and friends) and print as ??.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
elf=$here/../../build/us_pc/sm64coopdx
host=${PS5_HOST:-192.168.1.192}
if [[ $# -gt 0 ]]; then log=$(cat "$1"); else log=$(curl -s -u anonymous: "ftp://$host:2121/data/homebrew/PPSA99643/sm64-log.txt"); fi
grep '^\[dump\] thread' <<<"$log" | while IFS= read -r line; do
    echo "== ${line%%:*}"
    for off in $(grep -o '+[0-9a-f]*' <<<"${line#*:}"); do
        a=${off#+}
        if (( 16#$a > 16#10000000 )); then echo "    $a  (system module)"; continue; fi
        printf '    %s  %s\n' "$a" "$(llvm-symbolizer --obj="$elf" "0x$a" | head -2 | paste -sd' ')"
    done
done

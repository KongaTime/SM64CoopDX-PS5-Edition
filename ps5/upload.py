#!/usr/bin/env python3
"""Mirror the title folder to the console over FTP (ftpsrv on 2121): ps5/upload.py DIST HOST TITLE_ID.

Files whose size already matches are skipped (not sce_sys/); eboot.bin goes last (a title cannot start before it is complete, and a
running title's eboot.bin cannot be replaced). The console's user/ folder (saves, ROM, shader cache) is never touched."""
import ftplib
import os
import sys

dist, host, tid = sys.argv[1], sys.argv[2], sys.argv[3]
root = f"/data/homebrew/{tid}"
ftp = ftplib.FTP()
ftp.connect(host, 2121, timeout=60)
ftp.login()
ftp.voidcmd("TYPE I")


def mkd(path):
    try:
        ftp.mkd(path)
    except ftplib.error_perm:
        pass


def remote_size(path):
    try:
        return ftp.size(path)
    except ftplib.all_errors:
        return None


mkd(root)
files = []
for d, dirs, names in os.walk(dist):
    dirs.sort()
    rel = os.path.relpath(d, dist).replace(os.sep, "/")
    if rel != ".":
        mkd(f"{root}/{rel}")
    for n in sorted(names):
        r = n if rel == "." else f"{rel}/{n}"
        files.append(r)
files.sort(key=lambda r: r == "eboot.bin")
sent = skipped = 0
for r in files:
    local = os.path.join(dist, r)
    size = os.path.getsize(local)
    # eboot.bin and the title metadata always go: an edited param.json often keeps its size (a changed title ID)
    if r != "eboot.bin" and not r.startswith("sce_sys/") and remote_size(f"{root}/{r}") == size:
        skipped += 1
        continue
    with open(local, "rb") as f:
        ftp.storbinary(f"STOR {root}/{r}", f, blocksize=1 << 20)
    sent += 1
ftp.quit()
print(f"    uploaded {sent} files, {skipped} already there")

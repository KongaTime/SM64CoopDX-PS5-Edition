# usage: python3 ps5/tools/make-backdrop.py ps5/art/backdrop_source.webp /tmp/backdrop.png ps5/art/pic0.dds
"""The PS5 home-screen backdrop (sce_sys/pic0.dds and pic1.dds): 3840x2160 BC7_UNORM in a DX10 DDS, the format the
user's other titles ship and PS5_Vulkan's tools/prepare-assets.sh produces. The source banner (1920x620) is cut to
16:9 keeping Mario and the group (the empty sky on the left goes), with a ~5% vertical stretch."""
import struct, subprocess, sys
from PIL import Image

src, out_png, out_dds = sys.argv[1], sys.argv[2], sys.argv[3]
im = Image.open(src).convert("RGB")
w, h = im.size
x0 = int(w * 760 / 1920)                     # Mario's back foot starts a little right of here
im = im.crop((x0, 0, w, h)).resize((3840, 2160), Image.LANCZOS)
im.save(out_png)
im.resize((960, 540), Image.LANCZOS).save(out_png.replace(".png", "-preview.png"))

subprocess.run(["/mnt/c/kb/PS5_Vulkan/.deps/native/bc7enc_rdo/build/bc7enc", "-q", "-g", out_png, out_dds], check=True,
               stdout=subprocess.DEVNULL)

# header as prepare-assets.sh normalize_dds: one mip level, straight alpha
data = bytearray(open(out_dds, "rb").read())
assert data[:4] == b"DDS " and data[84:88] == b"DX10"
hh, ww = struct.unpack_from("<II", data, 12)
fmt, dim, _m, arr, _m2 = struct.unpack_from("<IIIII", data, 128)
assert (ww, hh) == (3840, 2160) and (fmt, dim, arr) == (98, 3, 1), (ww, hh, fmt, dim, arr)
assert len(data) == 148 + (3840 // 4) * (2160 // 4) * 16, len(data)
flags = struct.unpack_from("<I", data, 8)[0]
struct.pack_into("<I", data, 8, flags | 0x20000)
struct.pack_into("<I", data, 24, 1)
struct.pack_into("<I", data, 28, 1)
struct.pack_into("<I", data, 144, 1)
open(out_dds, "wb").write(data)
print("ok", len(data))

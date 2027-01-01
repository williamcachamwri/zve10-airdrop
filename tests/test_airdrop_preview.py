"""Round-trip a real EXIF thumbnail through the camera client's /Ask encoder.

Run after build_airdrop.py with Pillow, a host C compiler and OpenJPEG sources.
"""
from io import BytesIO
import os
from pathlib import Path
import plistlib
import struct
import subprocess
import tempfile

from PIL import Image

research = Path(__file__).resolve().parents[1] / "research"
ad = research / "zve10-airdrop"
zr = research / "zr-airdrop-src"
opj = ad / "third_party/openjpeg/src/lib/openjp2"
stub = ad / "client/stub_inc"
source = (ad / "client/zve10_airdrop.c").read_text(encoding="utf8")
preview = source[source.index("static uint16_t ad_rd16"):source.index("static int send_stream_to_peer_inner")]

driver = r'''
#include <stdio.h>
#include <stdlib.h>
#include "tjpgd.h"
#include "openjpeg.h"
#include "ad_proto.h"
''' + preview + r'''
int main(int argc, char **argv) {
    unsigned char head[131072], ask[100352], *icon = NULL;
    const unsigned char *jpg;
    size_t jlen, ilen;
    int orient;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 1;
    size_t n = fread(head, 1, sizeof(head), f);
    fclose(f);
    if (!extract_exif_jpeg_thumb(head, n, &jpg, &jlen, &orient)) return 2;
    if (!encode_jpeg_thumb_to_jp2(jpg, jlen, orient, &icon, &ilen)) return 3;
    n = ad_bplist_build_ask_full(ask, sizeof(ask), "Sony ZV-E10", "MacBookPro18,1",
        "001122334455", "11111111-2222-4333-8444-555555555555",
        "TEST0001.JPG", 13043180, icon, ilen);
    free(icon);
    f = fopen(argv[2], "wb");
    if (!f || !n || fwrite(ask, 1, n, f) != n) return 4;
    return fclose(f);
}
'''


def make_jpeg(width, height, orientation):
    img = Image.new("RGB", (width, height), (220, 35, 12))
    img.paste((10, 30, 215), (width // 2, 0, width, height))
    out = BytesIO()
    img.save(out, "JPEG", quality=90)
    thumb = out.getvalue()
    # IFD0 orientation, IFD1 JPEG offset and byte count.
    tiff = (b"II" + struct.pack("<HI", 42, 8)
            + struct.pack("<HHHIII", 1, 274, 3, 1, orientation, 26)
            + struct.pack("<HHHIIHHIII", 2, 513, 4, 1, 56, 514, 4, 1, len(thumb), 0))
    app = b"Exif\0\0" + tiff + thumb
    return b"\xff\xd8\xff\xe1" + struct.pack(">H", len(app) + 2) + app + thumb[2:]


def main():
    with tempfile.TemporaryDirectory(prefix="ad-preview-") as tmp:
        root = Path(tmp)
        (root / "preview.c").write_text(driver, encoding="utf8")
        # The ARM configuration declares posix_memalign even on Windows hosts.
        (root / "opj_config_private.h").write_text('#define OPJ_PACKAGE_VERSION "2.5.2"\n')
        units = ("thread bio cio dwt event function_list ht_dec image invert j2k jp2 mct "
                 "mqc openjpeg opj_clock opj_malloc pi sparse_array t1 t2 tcd tgt").split()
        exe = root / ("preview.exe" if os.name == "nt" else "preview")
        subprocess.run([os.getenv("CC", "cc"), "-DOPJ_STATIC", "-DMUTEX_stub",
                        f"-I{root}", f"-I{stub}", f"-I{opj}", f"-I{zr}",
                        root / "preview.c", stub / "tjpgd.c", zr / "ad_proto.c",
                        *(opj / f"{name}.c" for name in units), "-lm", "-o", exe], check=True)
        for w, h, ori in [(160, 120, 1), (160, 120, 6), (640, 480, 1), (1536, 1024, 1)]:
            src, dst = root / "input.jpg", root / "ask.plist"
            src.write_bytes(make_jpeg(w, h, ori))
            subprocess.run([exe, src, dst], check=True, timeout=10)
            ask = plistlib.loads(dst.read_bytes())
            assert ask["Files"] == [dict(FileName="TEST0001.JPG", FileType="public.jpeg",
                                         FileSize=13043180, FileBomPath="./TEST0001.JPG",
                                         FileIsDirectory=False, ShouldConvertMediaFormats=False)]
            assert ask["Items"] == [] and ask["ConvertMediaFormats"] is False
            icon = ask["FileIcon"]
            assert 16 <= len(icon) <= 98304
            with Image.open(BytesIO(icon)) as im:
                assert im.format == "JPEG2000" and im.mode == "RGB"
                assert (im.width < im.height) == (ori == 6)
                if ori == 6:
                    im = im.transpose(Image.Transpose.ROTATE_90)
                red = im.getpixel((im.width // 4, im.height // 2))
                blue = im.getpixel((3 * im.width // 4, im.height // 2))
                assert red[0] > 180 and blue[2] > 180, (w, h, red, blue)
                print(f"PASS EXIF {w}x{h} orientation {ori}, JP2 {len(icon)} bytes")


if __name__ == "__main__":
    main()

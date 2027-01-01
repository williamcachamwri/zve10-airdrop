#!/usr/bin/env python3
"""
Push the 4 AirDrop runtime assets to the camera over USB and trigger
libzve10plugin.so's built-in libInfraFsys.so sync so they are written
permanently onto the camera's SD card at /ZVP/AIRDROP/ (zero card reader needed!).
"""
import argparse
import hashlib
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
DEFAULT_SD_DIR = os.path.join(REPO_ROOT, "sd-card-ready", "ZVP", "AIRDROP")

sys.path.insert(0, os.path.join(REPO_ROOT, "third_party", "camtool"))
sys.path.insert(0, os.path.join(REPO_ROOT, "third_party", "pmca"))
import cam

FILES = [
    "bcm4339_nexmon.bin",
    "zve10_ad_probe.elf",
    "owl.elf",
    "zve10_airdrop.elf",
]


def main():
    ap = argparse.ArgumentParser(description="Stage AirDrop runtime assets to ZV-E10 SD card over USB")
    ap.add_argument("--dir", default=DEFAULT_SD_DIR, help="Directory containing the 4 AirDrop runtime assets")
    args = ap.parse_args()

    if not cam.ensure_mount():
        sys.exit("Camera staging mount unavailable")
    rc, out = cam.sh("mkdir -p /tmp/zve10_ad_tosd && rm -f /tmp/zve10_ad_tosd/.ready /tmp/zve10_ad_tosd/.done && echo CLEAN", timeout=10.0)
    if rc or "CLEAN" not in out.splitlines():
        sys.exit(f"Cannot reset SD staging markers: {out}")
    expected = {}
    for name in FILES:
        lp = os.path.join(args.dir, name)
        with open(lp, "rb") as f:
            blob = f.read()
        if not 0 < len(blob) < 1048576:
            sys.exit(f"Invalid asset size: {name}")
        expected[name] = hashlib.sha256(blob).hexdigest()
        r, _ = cam.write(f"/tmp/jiritsu/sd_{name}", blob)
        print(f"UPLOAD {name:22s} ({len(blob):6d} B) -> resp={r}")
        if r != 1:
            sys.exit(f"Upload failed: {name}")
    # These directories can be on different filesystems. A failed mv can
    # leave a partial file that the v8 plugin still counts as a successful sync.
    mv_cmds = " && ".join(f"mv /tmp/jiritsu/sd_{n} {n}" for n in FILES)
    rc, out = cam.sh(f"cd /tmp/zve10_ad_tosd && {mv_cmds} && busybox sha256sum {' '.join(FILES)}", timeout=15.0)
    if rc or any(f"{digest}  {name}" not in out.splitlines() for name, digest in expected.items()):
        sys.exit(f"SD sync withheld, staging failed or SHA256 mismatch: {out}")
    print("STAGE_SHA256_OK count=4")
    rc, out = cam.sh("echo 1 > /tmp/zve10_ad_tosd/.ready && echo TRIGGERED", timeout=10.0)
    if rc or "TRIGGERED" not in out.splitlines():
        sys.exit(f"Cannot trigger SD sync: {out}")
    print(f"Staged & triggered SD sync rc={rc} {out.strip()}")

    for i in range(15):
        time.sleep(1.5)
        _, o = cam.sh("cat /tmp/zve10_ad_tosd/.done 2>/dev/null || echo WAITING", timeout=10.0)
        o = o.strip()
        if o == "SYNC_OK drv=A count=4":
            print(f"[t={(i+1)*1.5:.1f}s] {o}")
            # Remove stale /tmp/zve10_ad binaries so camera ALWAYS loads fresh SD copies!
            cam.sh(
                "rm -f /tmp/zve10_ad/bcm4339_nexmon.bin /tmp/zve10_ad/zve10_ad_probe.elf "
                "/tmp/zve10_ad/owl.elf /tmp/zve10_ad/zve10_airdrop.elf",
                timeout=10.0,
            )
            return
        print(f"[t={(i+1)*1.5:.1f}s] {o}")
    sys.exit("Timed out waiting for SD sync (.done)")


if __name__ == "__main__":
    main()

"""Check the v8 scanner pipe without networking, camera access or TLS."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "research/zve10-airdrop/client/zve10_airdrop.c").read_text(encoding="utf8")
emit = src[src.index("static void emit_ad_peer_line"):src.index("/* In live mode v8")]
driver = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define INET6_ADDRSTRLEN 46
#define inet_ntop(af, addr, dst, size) snprintf(dst, size, "fe80::abcd")
#define ad_slog(...) ((void)0)
#define strcasestr strstr
struct discovered_peer {
    struct { uint8_t ipv6[16]; uint16_t port; char instance[64]; } mdns;
    char name[64], model[64];
    int probed;
};
''' + emit + r'''
int main(void) {
    struct discovered_peer p = {0};
    p.mdns.port = 8771;
    p.mdns.ipv6[14] = 0xab;
    p.mdns.ipv6[15] = 0xcd;
    strcpy(p.mdns.instance, "0123456789ab._airdrop._tcp.local");
    emit_ad_peer_line(&p);
    p.probed = 1;
    emit_ad_peer_line(&p);
    strcpy(p.name, p.mdns.instance);
    emit_ad_peer_line(&p);
    strcpy(p.name, "  Laptop\t\n  Lab  ");
    emit_ad_peer_line(&p);
    p.mdns.port = 8770;
    strcpy(p.name, "iPhone");
    emit_ad_peer_line(&p);
}
'''
with tempfile.TemporaryDirectory() as folder:
    path = Path(folder)
    (path / "receiver.c").write_text(driver, encoding="utf8")
    exe = path / ("receiver.exe" if os.name == "nt" else "receiver")
    subprocess.run([os.getenv("CC", "cc"), str(path / "receiver.c"), "-o", str(exe)], check=True)
    output = subprocess.check_output([str(exe)], text=True).splitlines()
    assert output == ["AD_PEER\tfe80::abcd\t8771\tLaptop Lab [ABCD]",
                      "AD_PEER\tfe80::abcd\t8770\tiPhone [ABCD]"], output
print("PASS receiver names only, no temporary DNS-SD row")

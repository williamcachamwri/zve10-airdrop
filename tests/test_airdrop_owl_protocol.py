"""Host unit tests for OWL RX (+HTC, RFC 1042, ADDBA decline), iOS 26 Slave frames,
peer aging (10s Data vs 2s Action election), and ad_proto Ask bplist framing.

Compiles the real OWL & ad_proto C sources on the host using zig cc / cc.
Run: python tests/test_airdrop_owl_protocol.py
"""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
ZR_SRC = ROOT / "research" / "zr-airdrop-src"
OWL_SRC = ZR_SRC / "owl" / "src"
OWL_RT = ZR_SRC / "owl" / "radiotap"
COMPAT_H = ROOT / "research" / "zve10-airdrop" / "owl" / "compat.h"

# Exercise the Linux send path with deterministic time and no radio on the host.
io_src = (ZR_SRC / "owl_io_linux.c").read_text(encoding="utf8")
PACE_C = r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint64_t tick;
static uint64_t owl_monotonic_us(void) { return tick; }
struct fake_radio { int fd; };
struct io_state { struct fake_radio *wlan_handle; };
#define sched_yield() (++tick)
#define write(fd, buf, n) ((int)(n))
#define log_error(...) ((void)0)
#define ssize_t int
''' + io_src[io_src.index("static uint64_t owl_frame_spacing_us"):io_src.index("int host_send(")] + r'''
int main(void) {
    struct fake_radio radio = {3};
    struct io_state io = {&radio};
    uint8_t frame[1500] = {0, 0, 9, 0, 4, 0, 0, 0, 12};
    uint64_t expected = 0;
    for (int i = 0; i < 96; ++i) {
        frame[8] = (i % 3 == 0) ? 24 : 12;
        assert(wlan_send(&io, frame, sizeof(frame)) == 0);
        assert(tick == (expected > 900 ? expected - 900 : 0));
        expected += frame[8] == 24 ? 1110 : 2110;
    }
    tick += 1000000;
    uint64_t idle = tick;
    assert(wlan_send(&io, frame, sizeof(frame)) == 0 && tick == idle);
    puts("  [PASS] BCM4339 TX pacing at 6/12 Mbps, burst and idle reset");
    return 0;
}
'''

TEST_C = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "state.h"
#include "rx.h"
#include "tx.h"
#include "wire.h"
#include "frame.h"
#include "peers.h"
#include "election.h"
#include "ad_proto.h"
#include "tx_recovery.h"

static int g_addba_hits = 0;
static struct awdl_addba_req g_last_addba;

static void test_addba_cb(const struct awdl_addba_req *req, void *arg) {
    (void)arg;
    g_addba_hits++;
    g_last_addba = *req;
}

static uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void add_valid_peer(struct awdl_state *st, const struct ether_addr *mac, uint64_t now) {
    struct awdl_peer *p = NULL;
    awdl_peer_add(st->peers.peers, mac, now, NULL, NULL);
    enum peers_status prc = awdl_peer_get(st->peers.peers, mac, &p);
    assert(prc == PEERS_OK && p != NULL);
    p->sent_mif = 1;
    p->devclass = 1;
    p->version = 0x34;
    p->is_valid = 1;
}

/* Build minimal 8-byte radiotap header (no fields, no FCS) + 802.11 header */
static size_t put_rt_and_hdr(uint8_t *buf, uint16_t fc,
                             const struct ether_addr *da,
                             const struct ether_addr *sa,
                             const struct ether_addr *bssid) {
    memset(buf, 0, 8 + 24);
    buf[2] = 8; /* it_len = 8 */
    buf[8] = (uint8_t)(fc & 0xffu);
    buf[9] = (uint8_t)(fc >> 8);
    memcpy(buf + 8 + 4, da->ether_addr_octet, 6);
    memcpy(buf + 8 + 10, sa->ether_addr_octet, 6);
    memcpy(buf + 8 + 16, bssid->ether_addr_octet, 6);
    return 8 + 24;
}

static void test_rx_htc_and_rfc1042(void) {
    struct awdl_state st;
    struct ether_addr self = {{0x02, 0x11, 0x22, 0x33, 0x44, 0x55}};
    struct ether_addr peer = {{0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}};
    struct ether_addr bssid = AWDL_BSSID;
    awdl_init_state(&st, "zve10", &self, CHAN_OPCLASS_149, 1000000ULL);
    add_valid_peer(&st, &peer, 1000000ULL);

    /* 1. QoS Data with Order/+HTC bit (fc = 0x8088) + 4-byte +HTC + AWDL LLC + AWDL Data + IPv6 */
    uint8_t pkt[256];
    size_t pos = put_rt_and_hdr(pkt, 0x8088u, &self, &peer, &bssid);
    pkt[pos++] = 0x00; pkt[pos++] = 0x00; /* QoS Control (no A-MSDU) */
    pkt[pos++] = 0xde; pkt[pos++] = 0xad; pkt[pos++] = 0xbe; pkt[pos++] = 0xef; /* +HTC */
    static const uint8_t awdl_llc[8] = {0xaa, 0xaa, 0x03, 0x00, 0x17, 0xf2, 0x08, 0x00};
    static const uint8_t awdl_hdr[8] = {0x03, 0x04, 0x01, 0x00, 0x00, 0x00, 0x86, 0xdd};
    static const uint8_t ipv6_pay[8] = {0x60, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3a, 0xff};
    memcpy(pkt + pos, awdl_llc, 8); pos += 8;
    memcpy(pkt + pos, awdl_hdr, 8); pos += 8;
    memcpy(pkt + pos, ipv6_pay, 8); pos += 8;

    const struct buf *f = buf_new_const(pkt, (int)pos);
    struct buf *out_arr[4];
    struct buf **out_p = out_arr;
    int rc = awdl_rx(f, &out_p, &out_arr[4], &st);
    buf_free(f);
    assert(rc == RX_OK);
    assert(out_p == out_arr + 1);
    assert(st.stats.rx_htc == 1);
    assert(buf_len(out_arr[0]) == 14 + 8);
    assert(memcmp(buf_data(out_arr[0]) + 14, ipv6_pay, 8) == 0);
    buf_free(out_arr[0]);

    /* A different receiver on the same BSSID is not a reply to our scan. */
    pkt[8 + 4 + 5] ^= 1;
    f = buf_new_const(pkt, (int)pos);
    out_p = out_arr;
    assert(awdl_rx(f, &out_p, &out_arr[4], &st) == RX_IGNORE_NOPROMISC);
    assert(out_p == out_arr && st.stats.rx_data == 1 && st.stats.rx_other_unicast == 1);
    buf_free(f);
    pkt[8 + 4 + 5] ^= 1;
    pkt[8 + 1] |= 8; /* same sender, TID and seq_ctrl, retry bit */
    f = buf_new_const(pkt, (int)pos);
    assert(awdl_rx(f, &out_p, &out_arr[4], &st) == RX_IGNORE);
    assert(out_p == out_arr && st.stats.rx_duplicate == 1);
    buf_free(f);
    pkt[8 + 24] = 1; /* same sequence on another TID must pass */
    f = buf_new_const(pkt, (int)pos);
    assert(awdl_rx(f, &out_p, &out_arr[4], &st) == RX_OK);
    assert(out_p == out_arr + 1);
    buf_free(out_arr[0]);
    buf_free(f);

    /* 2. RFC 1042 wrapped bare AWDL LLC (+8 skip) */
    pos = put_rt_and_hdr(pkt, 0x0088u, &self, &peer, &bssid);
    pkt[pos++] = 0x00; pkt[pos++] = 0x00; /* QoS Control */
    uint16_t inner_len = 8 + 8 + 8;
    uint8_t rfc[8] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00, (uint8_t)(inner_len >> 8), (uint8_t)(inner_len & 0xffu)};
    memcpy(pkt + pos, rfc, 8); pos += 8;
    memcpy(pkt + pos, awdl_llc, 8); pos += 8;
    memcpy(pkt + pos, awdl_hdr, 8); pos += 8;
    memcpy(pkt + pos, ipv6_pay, 8); pos += 8;
    pkt[pos++] = 0x00; pkt[pos++] = 0x00; /* trailing padding */

    f = buf_new_const(pkt, (int)pos);
    out_p = out_arr;
    rc = awdl_rx(f, &out_p, &out_arr[4], &st);
    buf_free(f);
    assert(rc == RX_OK);
    assert(out_p == out_arr + 1);
    assert(st.stats.rx_rfc1042 == 1);
    assert(buf_len(out_arr[0]) == 14 + 8);
    assert(memcmp(buf_data(out_arr[0]) + 14, ipv6_pay, 8) == 0);
    buf_free(out_arr[0]);

    /* 3. RFC 1042 wrapped full 802.3 header (DA/SA/len + LLC, +22 skip) */
    pos = put_rt_and_hdr(pkt, 0x8088u, &self, &peer, &bssid);
    pkt[pos++] = 0x00; pkt[pos++] = 0x00; /* QoS Control */
    pkt[pos++] = 0x01; pkt[pos++] = 0x02; pkt[pos++] = 0x03; pkt[pos++] = 0x04; /* +HTC */
    uint16_t full_len = 14 + 8 + 8 + 8;
    uint8_t rfc2[8] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00, (uint8_t)(full_len >> 8), (uint8_t)(full_len & 0xffu)};
    memcpy(pkt + pos, rfc2, 8); pos += 8;
    memcpy(pkt + pos, self.ether_addr_octet, 6); pos += 6;
    memcpy(pkt + pos, peer.ether_addr_octet, 6); pos += 6;
    pkt[pos++] = 0x00; pkt[pos++] = 24;
    memcpy(pkt + pos, awdl_llc, 8); pos += 8;
    memcpy(pkt + pos, awdl_hdr, 8); pos += 8;
    memcpy(pkt + pos, ipv6_pay, 8); pos += 8;

    f = buf_new_const(pkt, (int)pos);
    out_p = out_arr;
    rc = awdl_rx(f, &out_p, &out_arr[4], &st);
    buf_free(f);
    assert(rc == RX_OK);
    assert(out_p == out_arr + 1);
    assert(st.stats.rx_htc == 4); /* includes the two QoS retry tests */
    assert(st.stats.rx_rfc1042 == 2);
    assert(buf_len(out_arr[0]) == 14 + 8);
    buf_free(out_arr[0]);

    awdl_peers_free(st.peers.peers);
    puts("  [PASS] RX +HTC and RFC 1042 (bare & full 802.3)");
}

static void test_addba_decline(void) {
    struct awdl_peer a = {0}, b = {0};
    assert(!awdl_peer_retry_addba(&a, 1000000));
    assert(!awdl_peer_retry_addba(&b, 1250000));
    assert(awdl_peer_retry_addba(&a, 2000000));
    assert(!awdl_peer_retry_addba(&a, 3000000));
    b.last_data = 1800000;
    assert(!awdl_peer_retry_addba(&b, 2000000));
    assert(!awdl_peer_retry_addba(&a, 9000000));
    assert(awdl_peer_retry_addba(&a, 10000000));
    struct awdl_state st;
    struct ieee80211_state i802;
    struct ether_addr self = {{0x02, 0x11, 0x22, 0x33, 0x44, 0x55}};
    struct ether_addr peer = {{0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}};
    struct ether_addr bssid = AWDL_BSSID;
    awdl_init_state(&st, "zve10", &self, CHAN_OPCLASS_149, 1000000ULL);
    ieee80211_init_state(&i802);

    uint8_t pkt[128];
    size_t pos = put_rt_and_hdr(pkt, 0x00d0u, &self, &peer, &bssid);
    pkt[pos++] = 3;    /* Category: Block Ack */
    pkt[pos++] = 0;    /* Action: ADDBA Request */
    pkt[pos++] = 0x2a; /* Dialog token */
    uint16_t params = (uint16_t)(1u | 2u | (0u << 2) | (64u << 6)); /* amsdu=1, imm=1, tid=0, win=64 */
    pkt[pos++] = (uint8_t)(params & 0xffu);
    pkt[pos++] = (uint8_t)(params >> 8);
    pkt[pos++] = 0; pkt[pos++] = 0; /* timeout */
    pkt[pos++] = 0x10; pkt[pos++] = 0x00; /* start seq */

    const struct buf *f = buf_new_const(pkt, (int)pos);
    struct buf *out_arr[4];
    struct buf **out_p = out_arr;
    int rc = awdl_rx(f, &out_p, &out_arr[4], &st);
    buf_free(f);
    assert(rc == RX_IGNORE);
    assert(st.stats.rx_addba == 1);
    assert(st.stats.tx_addba_decl == 0 && g_addba_hits == 0);
    assert(out_p == out_arr);

    /* Enable the alternate arm on the same request. */
    st.addba_cb = test_addba_cb;
    f = buf_new_const(pkt, (int)pos);
    rc = awdl_rx(f, &out_p, &out_arr[4], &st);
    buf_free(f);
    assert(rc == RX_IGNORE && st.stats.rx_addba == 2);
    assert(g_addba_hits == 1);
    assert(g_last_addba.dialog_token == 0x2au);
    assert(g_last_addba.tid == 0u);
    assert(g_last_addba.window == 64u);
    assert(g_last_addba.amsdu == 1u);

    uint8_t resp[128];
    int rlen = awdl_init_addba_decline_frame(resp, &g_last_addba, &self, &i802);
    assert(rlen == 9 + 24 + 9);
    const uint8_t *hdr = resp + 9;
    assert(hdr[0] == 0xd0u);
    assert(memcmp(hdr + 4, peer.ether_addr_octet, 6) == 0);
    assert(memcmp(hdr + 10, self.ether_addr_octet, 6) == 0);
    const uint8_t *body = hdr + 24;
    assert(body[0] == 3 && body[1] == 1 && body[2] == 0x2a);
    assert(rd_le16(body + 3) == 37u); /* REQUEST_DECLINED */
    uint16_t rparams = rd_le16(body + 5);
    assert((rparams & 1u) == 0u);  /* amsdu=0 */
    assert((rparams & 2u) == 2u);  /* immediate=1 */
    assert(((rparams >> 2) & 0xfu) == 0u);
    assert((rparams >> 6) == 64u);

    awdl_peers_free(st.peers.peers);
    puts("  [PASS] ADDBA passive counting & optional status 37 decline frame");
}

static void test_slave_5g_frames_and_aging(void) {
    struct awdl_state st;
    struct ieee80211_state i802;
    struct ether_addr self = {{0x02, 0x11, 0x22, 0x33, 0x44, 0x55}};
    struct ether_addr peer = {{0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}};
    awdl_init_state(&st, "zve10", &self, CHAN_OPCLASS_149, 1000000ULL);
    ieee80211_init_state(&i802);
    st.election.height = 1;
    st.election.master_addr = peer;
    st.election.sync_addr = peer;
    st.country_code[0] = 'V';
    st.country_code[1] = 'N';
    st.country_code[2] = '\0';
    awdl_chanseq_init_static(st.channel.sequence, &CHAN_OPCLASS_149);
    st.channel.current = CHAN_OPCLASS_149;

    for (int ftype_i = 0; ftype_i < 4; ftype_i++) {
        st.radio_bw80 = ftype_i / 2;
        enum awdl_action_type at = (ftype_i & 1) ? AWDL_ACTION_MIF : AWDL_ACTION_PSF;
        uint8_t frame[1024];
        int flen = awdl_init_full_action_frame(frame, &st, &i802, at);
        assert(flen > 60);
        const uint8_t *af = frame + 9 + 24;
        assert(af[0] == 127 && af[6] == at);
        assert(rd_le32(af + 8) == rd_le32(af + 12)); /* phy_tx == target_tx */

        int seen_sync = 0, seen_ht = 0, seen_dp = 0, seen_cs = 0, seen_vht = 0;
        const uint8_t *p = af + 16;
        const uint8_t *end = frame + flen;
        while (p + 3 <= end) {
            uint8_t t = p[0];
            uint16_t l = rd_le16(p + 1);
            assert(p + 3 + l <= end);
            const uint8_t *v = p + 3;
            if (t == AWDL_SYNCHRONIZATON_PARAMETERS_TLV) {
                seen_sync = 1;
                assert(v[3] == 149u); /* master_channel matches active 5 GHz channel */
                assert(rd_le16(v + 9) == 0x1800u);
                uint16_t rem = rd_le16(v + 15);
                assert(rem >= 1u && rem <= 16u); /* NEVER 0 */
                assert(rd_le16(v + 31) == rd_le16(v + 29)); /* ap_alignment == next_aw_seq */
                assert(v[34] == AWDL_CHAN_ENC_OPCLASS); /* 20 MHz opclass, never 40 MHz 0x1d */
                assert(v[39 + 0] == 149u);
            } else if (t == AWDL_ENHANCED_DATA_RATE_CAPABILITIES_TLV) {
                seen_ht = 1;
                assert(rd_le16(v + 2) == (st.radio_bw80 ? 0x016fu : 0x012du));
            } else if (t == 17) {
                assert(l == 14 && v[0] == 191 && v[1] == 12);
                seen_vht++;
            } else if (t == AWDL_DATA_PATH_STATE_TLV) {
                seen_dp = 1;
                assert(v[2] == 'V' && v[3] == 'N'); /* inherited country, never X0 */
                assert(rd_le16(v + 5) == 0x0007u);
            } else if (t == AWDL_CHAN_SEQ_TLV) {
                seen_cs = 1;
                assert(v[1] == AWDL_CHAN_ENC_OPCLASS);
                assert(v[6 + 0] == 149u);
            }
            p += 3 + l;
        }
        assert(seen_sync && seen_ht && seen_dp && seen_cs);
        assert(seen_vht == st.radio_bw80);
    }

    /* Peer aging: Data keeps peer alive for 10s, but election ignores stale Action (>2s) */
    struct awdl_peer *pr = NULL;
    add_valid_peer(&st, &peer, 1000000ULL);
    enum peers_status prc = awdl_peer_get(st.peers.peers, &peer, &pr);
    assert(prc == PEERS_OK && pr != NULL);
    uint8_t data_frame[256], payload[40] = {0x60};
    const signed char levels[] = {-42, -60, -57, -55};
    const uint8_t rates[] = {24, 12, 12, 24}; /* half-Mbit/s radiotap units */
    for (int i = 0; i < 4; ++i) {
        awdl_peer_signal(pr, levels[i]);
        assert(awdl_init_full_data_frame(data_frame, &self, &peer, payload, sizeof(payload),
                                         &st, &i802) > 9);
        assert(data_frame[8] == rates[i]);
    }
    pr->last_update = 1000000ULL;
    pr->last_data   = 8000000ULL;
    pr->election.master_metric = 99999;
    pr->election.self_metric   = 99999;
    /* Eviction at now=10s (before=0s): kept! */
    awdl_peers_remove(st.peers.peers, 5000000ULL, NULL, NULL);
    prc = awdl_peer_get(st.peers.peers, &peer, &pr);
    assert(prc == PEERS_OK);
    /* Election with sync_after=8s skips peer whose Action last_update=1s */
    st.peers.sync_after = 8000000ULL;
    awdl_election_run(&st.election, &st.peers);
    assert(awdl_election_is_sync_master(&st.election, &self));

    awdl_peers_free(st.peers.peers);
    puts("  [PASS] iOS 26 Slave 5 GHz PSF/MIF TLVs & 10s Data / 2s Election aging");
}

static void test_ad_proto_ask_full(void) {
    uint8_t buf[2048];
    uint8_t fake_jp2[20] = {0x00, 0x00, 0x00, 0x0c, 'j', 'P', ' ', ' ', 0x0d, 0x0a, 0x87, 0x0a, 1,2,3,4,5,6,7,8};
    size_t n = ad_bplist_build_ask_full(buf, sizeof(buf), "Sony ZV-E10", "MacBookPro18,1",
                                        "aabbccddeeff", "11111111-2222-4333-8444-555555555555",
                                        "DSC00001.JPG", 5242880ULL, fake_jp2, sizeof(fake_jp2));
    assert(n > 100 && memcmp(buf, "bplist00", 8) == 0);
    char out[64] = {0};
    assert(ad_bplist_find_string(buf, n, "SenderComputerName", out, sizeof(out)) == 1);
    assert(strcmp(out, "Sony ZV-E10") == 0);
    assert(ad_bplist_find_string(buf, n, "BundleID", out, sizeof(out)) == 1);
    assert(strcmp(out, "com.apple.finder") == 0);
    puts("  [PASS] ad_bplist_build_ask_full bplist00 with FileSize/Items/FileIcon");
}

static void test_bulk_rate(void) {
    struct owl_recovery r = {0};
    uint8_t tx[1464] = {0};
    r.active = 1;
    tx[12] = 0x86; tx[13] = 0xdd; tx[14] = 0x60;
    tx[18] = 5; tx[19] = 130; tx[20] = 6; tx[66] = 0x50; tx[67] = 16;
    assert(!owl_bulk_fast(&r, tx, 100, 1, -45, 0));
    tx[55] = 1;
    assert(!owl_bulk_fast(&r, tx, sizeof(tx), 1, -45, 0));
    tx[55] = 0;
    assert(owl_bulk_fast(&r, tx, sizeof(tx), 1, -45, 100000));
    for (int i = 0; i < 4; ++i)
        assert(!owl_bulk_fast(&r, tx, sizeof(tx), 1, -45, 110000+i));
    tx[60] = 6;
    assert(!owl_bulk_fast(&r, tx, sizeof(tx), 1, -45, 200000));
    tx[60] = 12;
    assert(owl_bulk_fast(&r, tx, sizeof(tx), 1, -45, 250000));
    tx[60] = 18;
    assert(!owl_bulk_fast(&r, tx, sizeof(tx), 0, -45, 650000));
    tx[60] = 24;
    assert(!owl_bulk_fast(&r, tx, sizeof(tx), 1, -65, 660000));
    tx[60] = 30;
    assert(owl_bulk_fast(&r, tx, sizeof(tx), 1, -45, 670000));
    puts("  [PASS] bulk 24 Mbps flow, size, radio, loss fallback and recovery");
}

static void test_link_recovery(void) {
    struct owl_recovery r = {0};
    uint8_t tx[86] = {0}, rx[74] = {0};
    tx[12] = 0x86; tx[13] = 0xdd; tx[14] = 0x60;
    tx[19] = 20; tx[20] = 6; tx[37] = 1; tx[53] = 2;
    tx[55] = 5; tx[57] = 9; tx[66] = 0x50; tx[67] = 2;
    memset(tx + 58, 255, 4); tx[61] = 247; /* wrap after first payload */
    owl_observe_tcp(&r, tx, 74, 0, 0);
    assert(r.active && !owl_retry_due(&r, 99999));
    assert(owl_retry_due(&r, 100000)->len == 74);
    assert(!owl_retry_due(&r, 200000));
    assert(owl_retry_due(&r, 260000));
    assert(owl_retry_due(&r, 580000));
    assert(!owl_retry_due(&r, 1300000));
    memcpy(rx, tx, 74);
    rx[37] = 2; rx[53] = 1; rx[55] = 9; rx[57] = 5;
    owl_observe_tcp(&r, tx, 74, 0, 0);
    assert(!owl_retry_due(&r, 950000));
    rx[67] = 18; rx[69] = 1;
    memset(rx + 62, 255, 4); rx[65] = 248;
    rx[55] = 8;
    owl_observe_tcp(&r, rx, 74, 1, 1000);
    assert(r.syn_until);
    rx[55] = 9;
    owl_observe_tcp(&r, rx, 74, 1, 2000);
    assert(!r.syn_until && !owl_retry_due(&r, 200000));
    memset(rx + 62, 0, 4);
    rx[67] = 16; rx[69] = 1;
    tx[67] = 16; tx[61]++; tx[19] = 32;
    owl_observe_tcp(&r, tx, 85, 0, 1); /* truncated */
    assert(!owl_retry_due(&r, 100001));
    owl_observe_tcp(&r, tx, 86, 0, 2);
    assert(!owl_retry_due(&r, 100001));
    const struct owl_pending *p = owl_retry_due(&r, 100002);
    assert(p && p->len == 86 && !memcmp(tx, p->frame, 86));
    assert(!owl_retry_due(&r, 200000));
    memset(tx + 58, 0, 4); tx[61] = 4;
    owl_observe_tcp(&r, tx, 86, 0, 200001);
    rx[65] = 4; rx[55] = 8; /* wrong flow must not advance ACK */
    owl_observe_tcp(&r, rx, 74, 1, 210000);
    assert(r.ack == 0xfffffff8u);
    rx[55] = 9; rx[69] = 0;
    owl_observe_tcp(&r, rx, 74, 1, 220000);
    assert(r.ack == 4 && !owl_retry_due(&r, 400000));
    rx[69] = 1;
    owl_observe_tcp(&r, rx, 74, 1, 410000);
    for (int i = 0; i < 5; ++i) {
        p = owl_retry_due(&r, 420000 + i * 3000000);
        assert(p && p->seq == 4);
    }
    assert(!owl_retry_due(&r, 20000000));
    rx[65] = 16;
    owl_observe_tcp(&r, rx, 74, 1, 20000001);
    assert(!owl_retry_due(&r, 21000000));
    rx[67] = 4;
    owl_observe_tcp(&r, rx, 74, 1, 21000001);
    assert(!r.active);
    puts("  [PASS] bounded TCP link recovery, wrap, ACK, backoff and receiver window");
}

int main(void) {
    test_link_recovery();
    test_bulk_rate();
    test_rx_htc_and_rfc1042();
    test_addba_decline();
    test_slave_5g_frames_and_aging();
    test_ad_proto_ask_full();
    puts("ALL OWL + AD_PROTO PROTOCOL TESTS PASSED!");
    return 0;
}
'''

def find_cc():
    py = sys.executable
    try:
        subprocess.check_call([py, "-m", "ziglang", "version"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return [py, "-m", "ziglang", "cc"]
    except Exception:
        pass
    cc = os.environ.get("CC") or shutil.which("gcc") or shutil.which("cc")
    if not cc:
        sys.exit("No C compiler found")
    return [cc]

def main():
    cc = find_cc()
    owl_c = [str(p) for p in sorted(OWL_SRC.glob("*.c"))]
    rt_c = [str(OWL_RT / "radiotap.c")]
    ad_c = [str(ZR_SRC / "ad_proto.c")]

    with tempfile.TemporaryDirectory(prefix="owl-proto-test-") as tmp:
        tmp_p = Path(tmp)
        pace_src = tmp_p / "pace.c"
        pace_src.write_text(PACE_C, encoding="utf-8")
        pace_exe = tmp_p / ("pace.exe" if os.name == "nt" else "pace")
        subprocess.run([*cc, "-O2", "-UNDEBUG", str(pace_src), "-o", str(pace_exe)], check=True)
        subprocess.run([str(pace_exe)], check=True, timeout=10,
                       env={**os.environ, "OWL_BURST_US": "900", "OWL_OVERHEAD_US": "110"})
        test_src = tmp_p / "test_proto.c"
        test_src.write_text(TEST_C, encoding="utf-8")
        # Minimal host compat headers for Windows/MSVC-free zig cc (or native Linux)
        inc_p = tmp_p / "inc"
        inc_p.mkdir()
        (inc_p / "zlib.h").write_text(
            "typedef unsigned long uLong; typedef unsigned long uLongf;\n"
            "#define Z_OK 0\n#define Z_DEFAULT_COMPRESSION -1\n"
            "static inline uLong compressBound(uLong n){return n+64;}\n"
            "static inline int compress2(unsigned char*d,uLongf*dl,const unsigned char*s,uLong sl,int l){(void)d;(void)dl;(void)s;(void)sl;(void)l;return -1;}\n",
            encoding="utf-8",
        )
        exe = tmp_p / ("test_proto.exe" if os.name == "nt" else "test_proto")
        extra = []
        if os.name == "nt":
            # Build as native Windows binary? OWL uses POSIX <net/ethernet.h>, <arpa/inet.h>, <endian.h>;
            # provide tiny POSIX net stubs when compiling on Windows host!
            (inc_p / "net").mkdir()
            (inc_p / "netinet").mkdir()
            (inc_p / "arpa").mkdir()
            (inc_p / "endian.h").write_text(
                "#pragma once\n#include <stdint.h>\n"
                "static inline uint16_t htole16(uint16_t x){return x;}\n"
                "static inline uint16_t le16toh(uint16_t x){return x;}\n"
                "static inline uint32_t htole32(uint32_t x){return x;}\n"
                "static inline uint32_t le32toh(uint32_t x){return x;}\n"
                "static inline uint64_t le64toh(uint64_t x){return x;}\n"
                "static inline uint16_t htobe16(uint16_t x){return (uint16_t)((x<<8)|(x>>8));}\n"
                "static inline uint16_t be16toh(uint16_t x){return (uint16_t)((x<<8)|(x>>8));}\n"
                "static inline uint32_t be32toh(uint32_t x){return ((x&0xffu)<<24)|((x&0xff00u)<<8)|((x>>8)&0xff00u)|((x>>24)&0xffu);}\n"
                "static inline uint32_t htobe32(uint32_t x){return be32toh(x);}\n",
                encoding="utf-8",
            )
            (inc_p / "net" / "ethernet.h").write_text(
                "#pragma once\n#include <stdint.h>\n#include <stdio.h>\n"
                "#define ETHER_ADDR_LEN 6\n#define ETHER_MAX_LEN 1518\n"
                "struct ether_addr { uint8_t ether_addr_octet[6]; };\n"
                "static inline char *ether_ntoa(const struct ether_addr *a){\n"
                "  static char b[32]; snprintf(b,sizeof(b),\"%02x:%02x:%02x:%02x:%02x:%02x\","
                "  a->ether_addr_octet[0],a->ether_addr_octet[1],a->ether_addr_octet[2],"
                "  a->ether_addr_octet[3],a->ether_addr_octet[4],a->ether_addr_octet[5]); return b;\n}\n",
                encoding="utf-8",
            )
            (inc_p / "netinet" / "in.h").write_text("#pragma once\n#include <stdint.h>\n", encoding="utf-8")
            (inc_p / "netinet" / "ip6.h").write_text("#pragma once\n#include <stdint.h>\n", encoding="utf-8")
            (inc_p / "netinet" / "ether.h").write_text("#pragma once\n#include <net/ethernet.h>\n", encoding="utf-8")
            (inc_p / "arpa" / "inet.h").write_text("#pragma once\n#include <stdint.h>\n", encoding="utf-8")
            (inc_p / "unistd.h").write_text("#pragma once\n", encoding="utf-8")
            win_compat = inc_p / "win_compat.h"
            win_compat.write_text(
                "#pragma once\n#include <time.h>\n"
                "#ifndef localtime_r\n"
                "static inline struct tm *zvp_localtime_r(const time_t *t, struct tm *r) {\n"
                "  return localtime_s(r, t) == 0 ? r : NULL;\n"
                "}\n"
                "#define localtime_r(t, r) zvp_localtime_r((t), (r))\n"
                "#endif\n",
                encoding="utf-8",
            )
            extra = ["-D_CRT_SECURE_NO_WARNINGS", "-include", str(win_compat)]
        else:
            extra = ["-include", str(COMPAT_H), "-D_GNU_SOURCE"]

        cmd = [
            *cc, "-O2", "-UNDEBUG", "-Wall", "-Wextra", "-Wno-unused-parameter",
            f"-I{inc_p}", f"-I{OWL_SRC}", f"-I{OWL_RT}", f"-I{ZR_SRC}",
            *extra,
            str(test_src), *owl_c, *rt_c, *ad_c,
            "-o", str(exe),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(exe)], check=True, timeout=10, env={**os.environ, "OWL_DATA_RATE": "auto"})

if __name__ == "__main__":
    main()

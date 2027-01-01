#ifndef OWL_TX_RECOVERY_H
#define OWL_TX_RECOVERY_H

#include <stdint.h>
#include <string.h>

/* Bounded link retries for the pinned AirDrop connection. Linux 3.0 has
 * no tail loss probe. Keep the first outstanding frames, not a second
 * send queue. Never synthesize ACKs or modify the original TCP segment. */
#define OWL_RETRY_SLOTS 32
struct owl_pending {
	uint32_t seq, end;
	uint16_t len;
	uint8_t frame[1518];
};

struct owl_recovery {
	uint8_t local[16], remote[16], ports[4], peer_mac[6];
	uint32_t ack;
	uint64_t due, syn_until;
	unsigned active, paused, attempts;
	uint32_t bulk_end;
	unsigned bulk_started, bulk_losses;
	uint64_t loss_window, slow_until;
	struct owl_pending slots[OWL_RETRY_SLOTS];
};

static inline uint32_t owl_be32(const uint8_t *p) {
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* Only the pinned, established TCP flow may use the 24 Mbps rate
 * override. Repeated sequence numbers and OWL retries use the normal rate.
 * A cluster of losses backs off even when received signal strength is good. */
static inline int owl_bulk_fast(struct owl_recovery *r, const uint8_t *eth,
                               int len, int wide, int rssi, uint64_t now) {
	if (!r->active || r->syn_until || r->paused || len < 1214 || len > 1518 ||
	    eth[12] != 0x86 || eth[13] != 0xdd || eth[14] >> 4 != 6 || eth[20] != 6 ||
	    (eth[67] & 0x17) != 0x10 || ((eth[18] << 8) | eth[19]) != len - 54 ||
	    memcmp(eth, r->peer_mac, 6) || memcmp(eth + 22, r->local, 16) ||
	    memcmp(eth + 38, r->remote, 16) || memcmp(eth + 54, r->ports, 4))
		return 0;
	int hlen = (eth[66] >> 4) * 4;
	if (hlen < 20) return 0;
	uint32_t seq = owl_be32(eth + 58);
	if (r->bulk_started && (int32_t)(seq - r->bulk_end) < 0) {
		if (now - r->loss_window >= 100000) {
			r->loss_window = now;
			r->bulk_losses = 0;
		}
		/* Two 64 TU windows before probing again. Preserve any longer
		 * holdoff armed by a link retry during an actual ACK stall. */
		if (++r->bulk_losses >= 4 && r->slow_until < now + 131072)
			r->slow_until = now + 131072;
		return 0;
	}
	r->bulk_started = 1;
	r->bulk_end = seq + (uint32_t)(len - 54 - hlen);
	return wide && rssi < 0 && rssi >= -60 && now >= r->slow_until;
}

static inline void owl_observe_tcp(struct owl_recovery *r, const uint8_t *eth, int len,
                                   int inbound, uint64_t now) {
	if (len < 74 || len > 1518 || eth[12] != 0x86 || eth[13] != 0xdd ||
	    (eth[14] >> 4) != 6 || eth[20] != 6) return;
	const uint8_t *tcp = eth + 54;
	int plen = (eth[18] << 8) | eth[19], hlen = (tcp[12] >> 4) * 4;
	if (hlen < 20 || plen < hlen || plen + 54 != len) return;
	const uint8_t *local = eth + (inbound ? 38 : 22);
	const uint8_t *remote = eth + (inbound ? 22 : 38);
	uint32_t seq = owl_be32(tcp + 4);
	if (!inbound && (tcp[13] & 0x17) == 2) {
		memset(r, 0, sizeof(*r));
		memcpy(r->peer_mac, eth, 6);
		memcpy(r->local, local, 16);
		memcpy(r->remote, remote, 16);
		memcpy(r->ports, tcp, 4);
		r->active = 1;
		r->ack = seq + 1;
		/* Linux 3.0's first SYN retry is at 3 s. Discovery gives up at
		 * 2 s. Repeat only a pure SYN in later AWDL windows, at most
		 * three times, and never after the connection attempt expires. */
		if (plen == hlen) {
			r->syn_until = now + 950000;
			r->due = now + 100000;
			r->slots[0].len = (uint16_t)len;
			r->slots[0].seq = seq;
			r->slots[0].end = seq + 1;
			memcpy(r->slots[0].frame, eth, len);
		}
		return;
	}
	if (!r->active || memcmp(local, r->local, 16) || memcmp(remote, r->remote, 16) ||
	    memcmp(tcp, r->ports + (inbound ? 2 : 0), 2) ||
	    memcmp(tcp + 2, r->ports + (inbound ? 0 : 2), 2)) return;
	if (tcp[13] & 5) {
		r->active = 0;
		return;
	}
	if (!(tcp[13] & 16)) return;
	if (r->syn_until) {
		if (inbound && owl_be32(tcp + 8) != r->ack) return;
		r->slots[0].len = 0;
		r->syn_until = 0;
		r->attempts = 0;
	}
	if (inbound) {
		uint32_t ack = owl_be32(tcp + 8);
		if ((int32_t)(ack - r->ack) < 0) return;
		r->paused = !(tcp[14] | tcp[15]);
		if (ack == r->ack) return;
		r->ack = ack;
		r->attempts = 0;
		r->due = now + 100000;
		for (int i = 0; i < OWL_RETRY_SLOTS; ++i)
			if ((int32_t)(r->slots[i].end - ack) <= 0) r->slots[i].len = 0;
		return;
	}
	if (plen == hlen || (int32_t)(seq - r->ack) < 0) return;
	struct owl_pending *slot = NULL;
	for (int i = 0; i < OWL_RETRY_SLOTS; ++i) {
		struct owl_pending *p = &r->slots[i];
		if (!p->len && !slot) slot = p;
		if (p->len && p->seq == seq) { slot = p; break; }
	}
	if (!slot) return;
	if (seq == r->ack) {
		r->due = now + 100000;
		r->attempts = 0;
	}
	slot->seq = seq;
	slot->end = seq + (uint32_t)(plen - hlen);
	slot->len = (uint16_t)len;
	memcpy(slot->frame, eth, len);
}

static inline const struct owl_pending *owl_retry_due(struct owl_recovery *r, uint64_t now) {
	if (!r->active || r->paused || now < r->due || r->attempts >= 5) return NULL;
	if (r->syn_until) {
		if (now >= r->syn_until || r->attempts >= 3) return NULL;
		r->due = now + (160000ULL << r->attempts);
		++r->attempts;
		return &r->slots[0];
	}
	for (int i = 0; i < OWL_RETRY_SLOTS; ++i) {
		const struct owl_pending *p = &r->slots[i];
		if (!p->len || p->seq != r->ack) continue;
		r->due = now + (150000ULL << r->attempts);
		++r->attempts;
		return p;
	}
	return NULL;
}
#endif

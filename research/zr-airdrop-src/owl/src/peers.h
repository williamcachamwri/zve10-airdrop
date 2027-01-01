/*
 * OWL: an open Apple Wireless Direct Link (AWDL) implementation
 * Copyright (C) 2018  The Open Wireless Link Project (https://owlink.org)
 * Copyright (C) 2018  Milan Stute
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#ifndef AWDL_PEERS_H
#define AWDL_PEERS_H

#include <stdint.h>
#include <net/ethernet.h>

#include "election.h"
#include "channel.h"
#include "sync.h"

#define HOST_NAME_LENGTH_MAX 64

enum peers_status {
	PEERS_UPDATE = 1, /* Peer updated */
	PEERS_OK = 0, /* New peer added */
	PEERS_MISSING = -1, /* Peer does not exist */
	PEERS_INTERNAL = -2, /* Internal error */
};

/* Keep a peer in the table for 10 s after its last Action or Data frame so
 * mid-transfer iOS/iPadOS peers (which may send no heard Action frame for
 * 2-9 s while streaming Data) are never evicted, while election only follows
 * peers whose Action frames were heard within 2 s. */
#define AWDL_PEER_SYNC_TIMEOUT_US 2000000ULL

struct awdl_peer {
	const struct ether_addr addr;
	uint64_t last_update; /* last Action frame */
	uint64_t last_data;   /* last Data frame */
	uint64_t last_addba, last_decline;
	/* Last successfully decoded MPDU per QoS TID, plus non-QoS. */
	struct { uint64_t at; uint16_t seq_ctrl; } received[17];
	struct awdl_election_state election;
	struct awdl_chan sequence[AWDL_CHANSEQ_LENGTH];
	/* Encoding 'sequence' was received in. The raw TLV bytes are stored
	 * verbatim, so they are only decodable with this encoding -- decoding
	 * them with the local channel.enc silently yields wrong channels. */
	enum awdl_chan_encoding sequence_enc;
	/* Signed microsecond correction from our availability-window phase to this
	 * peer's, so that awdl_sync_current_eaw(now + sync_offset, &state->sync)
	 * yields the slot the *peer* believes it is in. Positive = peer is ahead.
	 *
	 * Upstream declared this field, read it in awdl_same_channel_as_peer(), and
	 * never assigned it -- it sat at 0 for every peer forever, so every phase
	 * correction in the codebase silently did nothing. It is filled in by
	 * awdl_handle_sync_params_tlv() now. Signed, because a peer behind us needs
	 * a negative correction and unsigned wraparound here is far too easy to get
	 * subtly wrong. */
	int64_t sync_offset;
	uint8_t has_sync_offset : 1;
	struct awdl_sync_state sync;
	uint8_t has_sync : 1;
	uint8_t seq_dirty : 1;
	char name[HOST_NAME_LENGTH_MAX + 1]; /* space for trailing zero */
	char country_code[2 + 1];
	struct ether_addr infra_addr;
	uint8_t version;
	uint8_t devclass;
	signed char last_rssi;
	uint8_t low_rate;
	signed char last_slots;
	uint8_t supports_v2 : 1;
	uint8_t sent_mif : 1;
	uint8_t is_valid : 1;
	uint8_t has_sequence : 1; /* set once a chanseq TLV has been parsed */
};

/* A short gap between thresholds avoids changing rate on every MIF. */
static inline void awdl_peer_signal(struct awdl_peer *peer, signed char rssi) {
	peer->last_rssi = rssi;
	if (rssi <= -60) peer->low_rate = 1;
	else if (rssi < 0 && rssi >= -55) peer->low_rate = 0;
}

/* During discovery, respond only to a repeated negotiation with no
 * intervening data. A busy second peer must not mask a silent one. */
static inline int awdl_peer_retry_addba(struct awdl_peer *peer, uint64_t now) {
	uint64_t prev = peer->last_addba;
	peer->last_addba = now;
	if (!prev || now <= prev || now - prev > 4000000ULL ||
	    (peer->last_data && (peer->last_data >= prev || now - peer->last_data < 3000000ULL)) ||
	    (peer->last_decline && now - peer->last_decline < 5000000ULL))
		return 0;
	peer->last_decline = now;
	return 1;
}

typedef void (*awdl_peer_cb)(struct awdl_peer *, void *arg);

typedef void *awdl_peers_t;

struct awdl_peer_state {
	awdl_peers_t peers;
	uint64_t timeout;
	uint64_t clean_interval;
	uint64_t sync_after; /* election skips peers without Action frames since this time */
};

void awdl_peer_state_init(struct awdl_peer_state *state);

awdl_peers_t awdl_peers_init();

void awdl_peers_free(awdl_peers_t peers);

int awdl_peers_length(awdl_peers_t peers);

enum peers_status
awdl_peer_add(awdl_peers_t peers, const struct ether_addr *addr, uint64_t now, awdl_peer_cb cb, void *arg);

enum peers_status awdl_peer_remove(awdl_peers_t peers, const struct ether_addr *addr, awdl_peer_cb cb, void *arg);

enum peers_status awdl_peer_get(awdl_peers_t peers, const struct ether_addr *addr, struct awdl_peer **peer);

int awdl_peer_print(const struct awdl_peer *peer, char *str, int len);

/**
 * Apply callback to and then remove all peers matching a filter
 * @param peers the awdl_peers_t instance
 * @param before remove all entries with an last_update timestamp {@code before}
 * @param cb the callback function, can be NULL
 * @param arg will be passed to callback function
 */
void awdl_peers_remove(awdl_peers_t peers, uint64_t before, awdl_peer_cb cb, void *arg);

int awdl_peers_print(awdl_peers_t peers, char *str, int len);

/* Iterator functions */
typedef void *awdl_peers_it_t;

awdl_peers_it_t awdl_peers_it_new(awdl_peers_t in);

enum peers_status awdl_peers_it_next(awdl_peers_it_t it, struct awdl_peer **peer);

enum peers_status awdl_peers_it_remove(awdl_peers_it_t it);

void awdl_peers_it_free(awdl_peers_it_t it);

#endif /* ADWL_PEERS_H */

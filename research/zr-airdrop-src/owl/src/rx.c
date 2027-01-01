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

#include <string.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/ip6.h>
#include <radiotap.h>
#include <radiotap_iter.h>

#include "rx.h"
#include "sync.h"
#include "wire.h"
#include "log.h"

#define AWDL_SYNC_THRESHOLD 3

int awdl_handle_sync_params_tlv(struct awdl_peer *src, const struct buf *val, struct awdl_state *state, uint64_t now) {
	uint16_t aw_counter_master;
	uint16_t time_to_next_aw_master;
	int64_t sync_err_tu;

	/* Read the announced phase for EVERY peer, not just the master. Our own
	 * clock only ever tracks the master (below), but knowing how far each other
	 * peer's availability windows sit from ours is what makes it possible to
	 * reason about a non-master's channel sequence at all -- see
	 * awdl_same_channel_as_peer() and the chanseq rotation in core.c, both of
	 * which read sync_offset and, until now, always got 0. */
	READ_LE16(val, 1, &time_to_next_aw_master);
	READ_LE16(val, 29, &aw_counter_master);

	/* Record EVERY peer's own sync clock directly (immune to unsigned underflow,
	 * camera uptime, 16-bit aw_counter wraparound, and 3rd-party sync masters!). */
	src->sync.aw_period = state->sync.aw_period;
	src->sync.presence_mode = state->sync.presence_mode;
	awdl_sync_update_last(now, time_to_next_aw_master, aw_counter_master, &src->sync);
	src->has_sync = 1;
	src->sync_offset = 0;
	src->has_sync_offset = 0;

	if (!awdl_election_is_sync_master(&state->election, &src->addr))
		return RX_IGNORE; /* ignore sync params from nodes that are not our master */

	/* TODO synchronization could be more accurate */

	state->sync.meas_total++;
	sync_err_tu = awdl_sync_error_tu(now, time_to_next_aw_master, aw_counter_master, &state->sync);
	if (sync_err_tu > AWDL_SYNC_THRESHOLD || sync_err_tu < -AWDL_SYNC_THRESHOLD) {
		state->sync.meas_err++;
		log_trace("Sync error %d TU (%.02f %%)", sync_err_tu, state->sync.meas_err * 100.0 / state->sync.meas_total);
	}
	awdl_sync_update_last(now, time_to_next_aw_master, aw_counter_master, &state->sync);

	return RX_OK;
wire_error:
	return RX_TOO_SHORT;
}

int awdl_handle_chanseq_tlv(struct awdl_peer *src, const struct buf *val,
                            struct awdl_state *state __attribute__((unused))) {
	uint8_t count;
	uint8_t encoding;
	uint8_t duplicate_count;
	uint8_t step_count;
	uint16_t fill_channel;
	struct awdl_chan list[AWDL_CHANSEQ_LENGTH];
	int size;

	/* read and sanity check, we do not support any other configuration */
	READ_U8(val, 0, &count);
	if (count + 1 != AWDL_CHANSEQ_LENGTH)
		return RX_UNEXPECTED_VALUE;
	READ_U8(val, 2, &duplicate_count);
	if (duplicate_count > 0)
		return RX_UNEXPECTED_VALUE;
	READ_U8(val, 3, &step_count);
	if (step_count + 1 != state->sync.presence_mode)
		return RX_UNEXPECTED_VALUE;
	READ_LE16(val, 4, &fill_channel);
	if (fill_channel != 0xffff)
		return RX_UNEXPECTED_VALUE;

	READ_U8(val, 1, &encoding);
	size = awdl_chan_encoding_size(encoding);
	if (size < 1)
		return RX_UNEXPECTED_VALUE;

	for (int i = 0, offset = 6; i < AWDL_CHANSEQ_LENGTH; i++, offset += size)
		READ_BYTES_COPY(val, offset, list[i].val, size);

	if (!src->has_sequence || memcmp(src->sequence, list, sizeof(list))) {
		log_debug("peer %s (%s) changed channel sequence to %d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d",
		          ether_ntoa(&src->addr), src->name,
		          awdl_chan_num(list[0], encoding), awdl_chan_num(list[1], encoding),
		          awdl_chan_num(list[2], encoding), awdl_chan_num(list[3], encoding),
		          awdl_chan_num(list[4], encoding), awdl_chan_num(list[5], encoding),
		          awdl_chan_num(list[6], encoding), awdl_chan_num(list[7], encoding),
		          awdl_chan_num(list[8], encoding), awdl_chan_num(list[9], encoding),
		          awdl_chan_num(list[10], encoding), awdl_chan_num(list[11], encoding),
		          awdl_chan_num(list[12], encoding), awdl_chan_num(list[13], encoding),
		          awdl_chan_num(list[14], encoding), awdl_chan_num(list[15], encoding));
		memcpy(src->sequence, list, sizeof(list));
		src->seq_dirty = 1;
	}
	src->sequence_enc = encoding;
	src->has_sequence = 1;
	return RX_OK;

wire_error:
	return RX_TOO_SHORT;
}

int awdl_handle_election_params_tlv(struct awdl_peer *src, const struct buf *val,
                                    struct awdl_state *state __attribute__((unused))) {
	uint8_t distance_to_master;

	if (src->supports_v2)
		return 0; /* if node supports election v2, we ignore v1 advertisements */

	// READ_U8(val, 0, 0); /* ignore flags */
	// READ_LE16(val, 1, 0); /* TODO ignore ID */
	READ_U8(val, 3, &distance_to_master);
	src->election.height = distance_to_master; // READ_U8(val, 3, &src->election.height);
	// READ_U8(val, 4, 0); /* ignore unknown */
	READ_ETHER_ADDR(val, 5, &src->election.master_addr);
	READ_LE32(val, 11, &src->election.master_metric);
	READ_LE32(val, 15, &src->election.self_metric);
	// READ_LE16(val, 19, 0); /* padding */

	return RX_OK;
wire_error:
	return RX_TOO_SHORT;
}

int awdl_handle_election_params_v2_tlv(struct awdl_peer *src, const struct buf *val,
                                       struct awdl_state *state __attribute__((unused))) {
	READ_LE32(val, 16, &src->election.height);
	READ_ETHER_ADDR(val, 0, &src->election.master_addr);
	READ_ETHER_ADDR(val, 6, &src->election.sync_addr);
	READ_LE32(val, 12, &src->election.master_counter);
	READ_LE32(val, 20, &src->election.master_metric);
	READ_LE32(val, 24, &src->election.self_metric);
	// READ_LE32(val, 28, &tlv->unknown); /* ignore unknown */
	// READ_LE32(val, 32, &tlv->reserved); /* ignore reserved */
	READ_LE32(val, 36, &src->election.self_counter);

	src->supports_v2 = 1;
	return RX_OK;
wire_error:
	return RX_TOO_SHORT;
}

int awdl_handle_arpa_tlv(struct awdl_peer *src, const struct buf *val,
                         struct awdl_state *state __attribute__((unused))) {
	// READ_U8(val, 0, &flags); /* semantics unclear, ignore */
	READ_INT_STRING(val, 1, src->name, HOST_NAME_LENGTH_MAX);
	return RX_OK;
wire_error:
	return RX_TOO_SHORT;
}

int awdl_handle_data_path_state_tlv(struct awdl_peer *src, const struct buf *val,
                                    struct awdl_state *state) {
	uint16_t flags;
	int offset = 0;
	READ_LE16(val, offset, &flags);
	offset += 2;

	if (flags & AWDL_DATA_PATH_FLAG_COUNTRY_CODE) {
		READ_BYTES_COPY(val, offset, (uint8_t *) src->country_code, 3);
		offset += 3;
		if (state && src->country_code[0] >= 'A' && src->country_code[0] <= 'Z' &&
		    src->country_code[1] >= 'A' && src->country_code[1] <= 'Z' &&
		    !(src->country_code[0] == 'X' && src->country_code[1] == '0')) {
			state->country_code[0] = src->country_code[0];
			state->country_code[1] = src->country_code[1];
			state->country_code[2] = '\0';
		}
	}
	if (flags & AWDL_DATA_PATH_FLAG_SOCIAL_CHANNEL_MAP) {
		READ_LE16(val, offset, NULL /* supported social channels */);
		offset += 2;
	}
	if (flags & AWDL_DATA_PATH_FLAG_INFRA_INFO) {
		READ_ETHER_ADDR(val, offset, NULL /* BSSID */);
		offset += 6;
		READ_LE16(val, offset, NULL /* channel */);
		offset += 2;
	}
	if (flags & AWDL_DATA_PATH_FLAG_INFRA_ADDRESS) {
		READ_ETHER_ADDR(val, offset, &src->infra_addr);
		offset += 6;
	}
	if (flags & AWDL_DATA_PATH_FLAG_AWDL_ADDRESS) {
		READ_ETHER_ADDR(val, offset, NULL /* AWDL address */);
		offset += 6;
	}

	/* TODO complete parsing */
	return RX_OK;
wire_error:
	return RX_TOO_SHORT;
}

int awdl_handle_version_tlv(struct awdl_peer *src, const struct buf *val,
                            struct awdl_state *state __attribute__((unused))) {
	uint8_t version, devclass;
	READ_U8(val, 0, &version);
	READ_U8(val, 1, &devclass);
	src->version = version;
	src->devclass = devclass;
	return RX_OK;
wire_error:
	return RX_TOO_SHORT;
}

int awdl_handle_tlv(struct awdl_peer *src, uint8_t type, const struct buf *val,
                    struct awdl_state *state, uint64_t tsft) {
	switch (type) {
		case AWDL_SYNCHRONIZATON_PARAMETERS_TLV:
			return awdl_handle_sync_params_tlv(src, val, state, tsft);
		case AWDL_CHAN_SEQ_TLV:
			return awdl_handle_chanseq_tlv(src, val, state);
		case AWDL_ELECTION_PARAMETERS_TLV:
			return awdl_handle_election_params_tlv(src, val, state);
		case AWDL_ELECTION_PARAMETERS_V2_TLV:
			return awdl_handle_election_params_v2_tlv(src, val, state);
		case AWDL_ARPA_TLV:
			return awdl_handle_arpa_tlv(src, val, state);
		case AWDL_DATA_PATH_STATE_TLV:
			return awdl_handle_data_path_state_tlv(src, val, state);
		case AWDL_VERSION_TLV:
			return awdl_handle_version_tlv(src, val, state);
		case AWDL_SYNCTREE_TLV: /* seems to be buggy, not used in our election process */
			/* fall through */
		default:
			log_trace("awdl: not handling %s (%u)", awdl_tlv_as_str(type), type);
			return RX_IGNORE;
	}
}

int awdl_parse_action_hdr(const struct buf *frame) {
	const struct awdl_action *af;
	int valid;

	READ_BYTES(frame, 0, NULL, sizeof(struct awdl_action));

	af = (const struct awdl_action *) buf_data(frame);

	valid = af->category == IEEE80211_VENDOR_SPECIFIC &&
	        !memcmp(&af->oui, &AWDL_OUI, sizeof(AWDL_OUI)) &&
	        af->type == AWDL_TYPE &&
	        af->version == AWDL_VERSION_COMPAT;

	if (valid && (af->subtype == AWDL_ACTION_PSF || af->subtype == AWDL_ACTION_MIF))
		return af->subtype;

wire_error:
	return -1;
}

int awdl_rx_action(const struct buf *frame, signed char rssi, uint64_t tsft,
                   const struct ether_addr *src, const struct ether_addr *dst,
                   struct awdl_state *state) {
	int len;
	enum peers_status status;
	uint8_t tlv_type;
	uint16_t tlv_len;
	const uint8_t *tlv_value;
	struct awdl_peer *peer;
	int subtype;

	(void) dst; /* TODO ignore destination address for now, could be used to mitigate desynchronization attack */

	subtype = awdl_parse_action_hdr(frame);
	if (subtype < 0) {
		log_trace("awdl_action: not an action frame"); /* could be block ACK */
		return RX_IGNORE;
	}
	buf_strip(frame, sizeof(struct awdl_action));

	if (state->filter_rssi) {
		status = awdl_peer_get(state->peers.peers, src, NULL);
		if (((status == PEERS_OK) && rssi < state->rssi_threshold + state->rssi_grace) ||
		    ((status == PEERS_MISSING) && rssi < state->rssi_threshold))
			return RX_IGNORE_RSSI;
	}
	state->stats.rx_action++;

	/* Update peer table */
	status = awdl_peer_add(state->peers.peers, src, tsft, state->peer_cb, state->peer_cb_data);
	if (status < 0) {
		log_warn("awdl_action: could not add peer: %s (%d)", ether_ntoa(src), status);
		return RX_IGNORE;
	}
	status = awdl_peer_get(state->peers.peers, src, &peer);
	if (status < 0) {
		log_warn("awdl_action: could not find peer: %s (%d)", ether_ntoa(src), status);
		return RX_IGNORE; /* FIXME happens sometimes, not sure why */
	}

	awdl_peer_signal(peer, rssi);
	log_trace("awdl_action: receive %s from %s (rssi %d)", awdl_frame_as_str(subtype), ether_ntoa(&peer->addr), rssi);

	int has_sync = 0;
	uint16_t sync_next_aw = 0, sync_aw_counter = 0;
	while ((len = read_tlv(frame, 0, &tlv_type, &tlv_len, &tlv_value)) > 0) {
		if (tlv_type == AWDL_SYNCHRONIZATON_PARAMETERS_TLV && tlv_len >= 31) {
			sync_next_aw = (uint16_t) (tlv_value[1] | (tlv_value[2] << 8));
			sync_aw_counter = (uint16_t) (tlv_value[29] | (tlv_value[30] << 8));
			has_sync = 1;
		}
		const struct buf *tlv_buf = buf_new_const(tlv_value, tlv_len);
		if (!tlv_buf)
			return RX_UNEXPECTED_VALUE;
		int result = awdl_handle_tlv(peer, tlv_type, tlv_buf, state, tsft);
		if (result >= 0 && state->tlv_cb)
			state->tlv_cb(peer, tlv_type, tlv_buf, state, state->tlv_cb_data);
		buf_free(tlv_buf);
		if (result < 0) {
			log_warn("awdl_action: parsing error %s", awdl_tlv_as_str(tlv_type));
			return RX_UNEXPECTED_FORMAT;
		}
		buf_strip(frame, len);
	}

	/* Fewer bytes than a TLV header (type + 16-bit length) cannot be a TLV,
	 * so they are padding, not a malformed frame. Some current Apple devices
	 * end every action frame with 2 such bytes; rejecting the frame for it
	 * meant sent_mif below was never set, so the peer was never validated,
	 * never synced to, and never saw us at all. Anything longer is still a
	 * TLV we failed to read, and still rejected. */
	if (buf_len(frame) >= 3) {
		log_debug("awdl_action: unexpected bytes (%d) at end of frame", buf_len(frame));
		return RX_UNEXPECTED_FORMAT;
	}
	if (buf_len(frame) > 0)
		log_trace("awdl_action: ignoring %d byte(s) of trailing padding", buf_len(frame));

	if (subtype == AWDL_ACTION_MIF)
		peer->sent_mif = 1;

	/* update peer info after parsing all TLVs */
	int was_valid = peer->is_valid;
	awdl_peer_add(state->peers.peers, src, tsft, state->peer_cb, state->peer_cb_data);

	/* Immediate election & sync on first valid peer transition so AW clock locks
	 * before the first TCP SYN instead of waiting up to 1 s for awdl_clean_peers. */
	if (!was_valid && peer->is_valid &&
	    awdl_election_is_sync_master(&state->election, &state->self_address)) {
		awdl_election_run(&state->election, &state->peers);
		uint64_t eaw_tu = (uint64_t) state->sync.presence_mode * state->sync.aw_period;
		if (has_sync && sync_next_aw <= eaw_tu &&
		    awdl_election_is_sync_master(&state->election, &peer->addr))
			awdl_sync_update_last(tsft, sync_next_aw, sync_aw_counter, &state->sync);
	}

	return RX_OK;
}

int llc_parse(const struct buf *frame, struct llc_hdr *llc) {
	uint16_t pid; /* to not take pointer of packed llc->pid */
	READ_U8(frame, 0, &llc->dsap);
	READ_U8(frame, 1, &llc->ssap);
	READ_U8(frame, 2, &llc->control);
	READ_BYTES_COPY(frame, 3, (uint8_t *) &llc->oui, 3);
	READ_BE16(frame, 6, &pid);
	llc->pid = pid;
	return RX_OK;
wire_error:
	return RX_TOO_SHORT;
}

int awdl_valid_llc_header(const struct buf *frame) {
	struct llc_hdr llc;

	if (llc_parse(frame, &llc) < 0) {
		log_warn("llc: frame to short");
		return 0;
	}

	if (llc.dsap != 0xaa || llc.ssap != 0xaa || llc.control != 0x03 ||
	    llc.pid != AWDL_LLC_PROTOCOL_ID) {
		log_trace("llc: non-AWDL header (DSAP %#04x, SSAP %#04x, control %#04x, OUI %02x:%02x:%02x, PID %#06x)",
		          llc.dsap, llc.ssap, llc.control,
		          llc.oui.byte[0], llc.oui.byte[1], llc.oui.byte[2], llc.pid);
		return 0;
	}
	return 1;
}

int awdl_rx_data(const struct buf *frame, struct buf ***out, struct buf **out_end, const struct ether_addr *src,
                 const struct ether_addr *dst, struct awdl_state *state) {
	uint16_t ether_type;
	int offset = 0;

	/* Monitor mode also receives transfers between OTHER nearby devices.
	 * Check each MSDU, including inner A-MSDU destinations, before updating
	 * peer freshness or handing a packet to the camera's network stack. */
	if (!(dst->ether_addr_octet[0] & 1) && memcmp(dst, &state->self_address, sizeof(*dst))) {
		state->stats.rx_other_unicast++;
		return RX_IGNORE_NOPROMISC;
	}
	log_trace("awdl_data: receive from %s", ether_ntoa(src));
	state->stats.rx_data++;

	struct awdl_peer *peer = NULL;
	if (awdl_peer_get(state->peers.peers, src, &peer) != PEERS_OK)
		return RX_IGNORE_PEER;
	/* Keep peer alive via last_data without distorting Action-frame election freshness! */
	if (peer)
		peer->last_data = clock_time_us();

	/* Unwrap Apple RFC 1042-encapsulated 802.3 AWDL frames (NekoDrop #30/#66 v2):
	 * iOS/iPadOS/macOS TX bridge wraps inner 802.3 AWDL length (< 0x0600) in an extra
	 * 8-byte RFC 1042 LLC/SNAP header (aa aa 03 00 00 00 <be16 len>) ahead of AWDL's
	 * aa aa 03 00 17 f2 08 00 (either bare LLC at +8 or full 802.3 DA/SA/len/LLC at +22). */
	if (buf_len(frame) >= 16 &&
	    buf_data(frame)[0] == 0xaa && buf_data(frame)[1] == 0xaa &&
	    buf_data(frame)[2] == 0x03 && buf_data(frame)[3] == 0x00 &&
	    buf_data(frame)[4] == 0x00 && buf_data(frame)[5] == 0x00) {
		uint16_t inner_len = ((uint16_t) buf_data(frame)[6] << 8) | buf_data(frame)[7];
		if (inner_len >= 16 && inner_len < 0x0600 && 8 + (int) inner_len <= buf_len(frame)) {
			int skip = !memcmp(buf_data(frame) + 8, "\xaa\xaa\x03", 3) ? 8
			         : (inner_len >= 30 && !memcmp(buf_data(frame) + 22, "\xaa\xaa\x03", 3)) ? 22 : 0;
			if (skip) {
				int keep = (int) inner_len - (skip - 8);
				buf_strip(frame, skip);
				if (buf_len(frame) > keep)
					buf_take(frame, buf_len(frame) - keep);
				state->stats.rx_rfc1042++;
			}
		}
	}

	if (!awdl_valid_llc_header(frame)) {
		static int dumped = 0;
		if (dumped < 12) {
			char hex[3 * 32 + 1] = "";
			int n = buf_len(frame) < 32 ? buf_len(frame) : 32;
			for (int i = 0; i < n; i++) {
				hex[3 * i]     = "0123456789abcdef"[buf_data(frame)[i] >> 4];
				hex[3 * i + 1] = "0123456789abcdef"[buf_data(frame)[i] & 15];
				hex[3 * i + 2] = ' ';
				hex[3 * i + 3] = '\0';
			}
			log_warn("llc: unreadable data frame %d/12 from %s (%d B): %s",
			         ++dumped, ether_ntoa(src), buf_len(frame), hex);
		}
		return RX_UNEXPECTED_FORMAT;
	}
	buf_strip(frame, sizeof(struct llc_hdr));

	if ((unsigned int) buf_len(frame) < sizeof(struct awdl_data)) {
		log_warn("awdl_data: frame too short");
		return RX_TOO_SHORT;
	}

	/* create ethernet frame */
	read_be16(frame, 6, &ether_type);
	buf_strip(frame, sizeof(struct awdl_data));

	if (*out >= out_end)
		return RX_TOO_MANY_FRAMES; /* caller's output array is full */

	struct buf *ethernet = buf_new_owned(2 * ETHER_ADDR_LEN + 2 + buf_len(frame));
	if (!ethernet)
		return RX_UNEXPECTED_VALUE;

	offset += write_ether_addr(ethernet, offset, dst);
	offset += write_ether_addr(ethernet, offset, src);
	offset += write_be16(ethernet, offset, ether_type);
	if (write_bytes(ethernet, offset, buf_data(frame), buf_len(frame)) < 0) {
		buf_free(ethernet);
		return RX_UNEXPECTED_FORMAT;
	}

	**out = ethernet;
	(*out)++;

	return RX_OK;
}

int awdl_rx_data_amsdu(const struct buf *frame, struct buf ***out, struct buf **out_end, const struct ether_addr *src __attribute__((unused)),
                       const struct ether_addr *dst __attribute__((unused)), struct awdl_state *state) {
	/* Iterate over all subframes */
	while (buf_len(frame) > 0) {
		struct ether_addr src_a, dst_a;
		uint16_t len_a;
		int err;
		const struct buf *subframe;
		READ_ETHER_ADDR(frame, 0, &dst_a);
		READ_ETHER_ADDR(frame, 6, &src_a);
		READ_BE16(frame, 12, &len_a);
		BUF_STRIP(frame, 14); /* strip subframe header */
		if (len_a > buf_len(frame))
			return RX_TOO_SHORT;
		/* create subview of buf */
		subframe = buf_new_const(buf_data(frame), len_a);
		if (!subframe)
			return RX_UNEXPECTED_VALUE;
		err = awdl_rx_data(subframe, out, out_end, &src_a, &dst_a, state);
		buf_free(subframe);
		if (err < 0)
			return err;
		BUF_STRIP(frame, len_a); /* strip frame */
		if (buf_len(frame) > 0)
			BUF_STRIP(frame, (4 - ((14 + len_a) % 4)) % 4); /* strip padding */
	}
	return RX_OK;
wire_error:
	return RX_TOO_SHORT;
}

static int radiotap_parse(const struct buf *frame, signed char *rssi, uint8_t *flags, uint64_t *tsft) {
	struct ieee80211_radiotap_iterator iter;
	int err;

	err = ieee80211_radiotap_iterator_init(&iter, (struct ieee80211_radiotap_header *) buf_data(frame),
	                                       buf_len(frame), NULL);
	if (err < 0)
		return RX_UNEXPECTED_FORMAT;

	while (!(err = ieee80211_radiotap_iterator_next(&iter))) {
		if (iter.is_radiotap_ns) {
			switch (iter.this_arg_index) {
				case IEEE80211_RADIOTAP_TSFT: /* https://www.radiotap.org/fields/TSFT.html */
					if (tsft)
						*tsft = le64toh(*(uint64_t *) iter.this_arg);
					break;
				case IEEE80211_RADIOTAP_FLAGS:
					if (flags)
						*flags = *(unsigned char *) iter.this_arg;
					break;
				case IEEE80211_RADIOTAP_DBM_ANTSIGNAL: /* https://www.radiotap.org/fields/Antenna%20signal.html */
					if (rssi)
						*rssi = *(signed char *) iter.this_arg;
				default:
					/* ignore */
					break;
			}
		}
	}

	if (err != -ENOENT)
		return RX_UNEXPECTED_FORMAT;

	return RX_OK;
}

static int check_fcs(const struct buf *frame, uint8_t radiotap_flags) {
	if (radiotap_flags & IEEE80211_RADIOTAP_F_BADFCS)
		return -1;
	if (radiotap_flags & IEEE80211_RADIOTAP_F_FCS)
		BUF_TAKE(frame, 4); /* strip FCS */
	return 0;
wire_error:
	return -1;
}

int awdl_rx(const struct buf *frame, struct buf ***data_frame, struct buf **data_frame_end, struct awdl_state *state) {
	const struct ieee80211_hdr *ieee80211;
	const struct ether_addr *from, *to;
	uint16_t fc, qosc; /* frame and QoS control */
	signed char rssi = 0;
	uint64_t tsft;
	uint8_t flags = 0;

	tsft = clock_time_us(); /* TODO Radiotap TSFT is more accurate but then need to access TSF in clock_time_us() */
	if (radiotap_parse(frame, &rssi, &flags, NULL /* &tsft */) < 0)
		return RX_UNEXPECTED_FORMAT;
	BUF_STRIP(frame, le16toh(((const struct ieee80211_radiotap_header *) buf_data(frame))->it_len));

	if (check_fcs(frame, flags)) /* note that if no flags are present (flags==0), frames will pass */
		return RX_IGNORE_FAILED_CRC;

	READ_BYTES(frame, 0, NULL, sizeof(struct ieee80211_hdr));

	ieee80211 = (const struct ieee80211_hdr *) (buf_data(frame));
	from = &ieee80211->addr2;
	to = &ieee80211->addr1;
	const struct ether_addr *bssid = &ieee80211->addr3;
	fc = le16toh(ieee80211->frame_control);
	uint16_t seq_ctrl = le16toh(ieee80211->seq_ctrl);

	if (!memcmp(from, &state->self_address, sizeof(struct ether_addr)))
		return RX_IGNORE_FROM_SELF; /* TODO ignore frames from self, should be filtered at pcap level */

	if ((fc & IEEE80211_FCTL_FTYPE) == IEEE80211_FTYPE_DATA &&
	    !(to->ether_addr_octet[0] & 1) && memcmp(to, &state->self_address, sizeof(*to))) {
		state->stats.rx_other_unicast++;
		return RX_IGNORE_NOPROMISC;
	}

	BUF_STRIP(frame, sizeof(struct ieee80211_hdr));

	/* Processing based on frame type and subtype */
	switch (fc & (IEEE80211_FCTL_FTYPE | IEEE80211_FCTL_STYPE)) {
		case IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ACTION:
			/* Count addressed Block Ack requests even when no responder is installed. */
			if (buf_len(frame) >= 9 &&
			    buf_data(frame)[0] == 3 && buf_data(frame)[1] == 0 &&
			    memcmp(to, &state->self_address, sizeof(struct ether_addr)) == 0) {
				state->stats.rx_addba++;
				if (state->addba_cb) {
					const uint8_t *d = buf_data(frame);
					uint16_t params = (uint16_t)d[3] | ((uint16_t)d[4] << 8);
					struct awdl_addba_req req;
					req.peer = *from;
					req.bssid = *bssid;
					req.dialog_token = d[2];
					req.amsdu = (uint8_t)(params & 1u);
					req.tid = (uint8_t)((params >> 2) & 0x0fu);
					req.window = (uint16_t)(params >> 6);
					req.seq_ctrl = seq_ctrl;
					req.retry = (uint8_t)((fc & 0x0800u) ? 1u : 0u);
					state->addba_cb(&req, state->addba_cb_data);
				}
				return RX_IGNORE;
			}
			return awdl_rx_action(frame, rssi, tsft, from, to, state);
		case IEEE80211_FTYPE_DATA | IEEE80211_STYPE_DATA:
		case IEEE80211_FTYPE_DATA | IEEE80211_STYPE_DATA | IEEE80211_STYPE_QOS_DATA: {
			int tid = 16;
			qosc = 0;
			if (fc & IEEE80211_STYPE_QOS_DATA) {
				READ_LE16(frame, 0, &qosc);
				tid = qosc & 15;
				BUF_STRIP(frame, IEEE80211_QOS_CTL_LEN);
				/* Strip +HTC Control when the Order bit is set. */
				if (fc & 0x8000u) {
					BUF_STRIP(frame, 4);
					state->stats.rx_htc++;
				}
			}
			/* Monitor RX precedes the normal 802.11 duplicate filter. A
			 * repeated ACK delivered to TCP can trigger fast retransmit.
			 * Never suppress a first-seen retry or a TCP retransmission
			 * carried in a new MPDU. */
			struct awdl_peer *peer = NULL;
			if (!(to->ether_addr_octet[0] & 1))
				awdl_peer_get(state->peers.peers, from, &peer);
			if (peer && (fc & 0x0800) && peer->received[tid].at &&
			    peer->received[tid].seq_ctrl == seq_ctrl &&
			    tsft - peer->received[tid].at < 250000) {
				state->stats.rx_duplicate++;
				return RX_IGNORE;
			}
			int rc = (qosc & IEEE80211_QOS_CTL_A_MSDU_PRESENT)
			         ? awdl_rx_data_amsdu(frame, data_frame, data_frame_end, from, to, state)
			         : awdl_rx_data(frame, data_frame, data_frame_end, from, to, state);
			if (rc == RX_OK && peer) {
				peer->received[tid].seq_ctrl = seq_ctrl;
				peer->received[tid].at = tsft;
			}
			return rc;
		}
		default:
			log_warn("ieee80211: cannot handle type %x and subtype %x of received frame from %s",
			         fc & IEEE80211_FCTL_FTYPE, fc & IEEE80211_FCTL_STYPE, ether_ntoa(from));
			return RX_UNEXPECTED_TYPE;
	}
wire_error:
	return RX_TOO_SHORT;
}

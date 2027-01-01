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

#include "core.h"
#include "netutils.h"

extern int owl_chan_supported_hw(int ifindex, int channel, int restore_chan);
extern int owl_chan_uses_80(int channel);

#include "log.h"
#include "wire.h"
#include "rx.h"
#include "tx.h"
#include "schedule.h"
#include "tx_recovery.h"

#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

#ifdef __APPLE__
# define SIGSTATS SIGINFO
#else
# define SIGSTATS SIGUSR1
#endif

#define ETHER_LENGTH 14
#define ETHER_DST_OFFSET 0
#define ETHER_SRC_OFFSET 6
#define ETHER_ETHERTYPE_OFFSET 12

#define POLL_NEW_UNICAST 0x1
#define POLL_NEW_MULTICAST 0x2

/* Slave PSF wake bursts (NekoDrop #15/#18): suppress steady-state Slave PSFs
 * when synced (height > 0) to avoid Apple N1 / iOS 26 black-holing, while still
 * firing brief 3.5 s discovery bursts on new peer arrival, idle->active slot wake,
 * target pin, or outbound unicast after RX silence. */
#define AWDL_PSF_BURST_US            3500000ULL
#define AWDL_PSF_WAKE_COOLDOWN_US    4000000ULL
#define AWDL_PSF_TX_SILENCE_US       8000000ULL

static uint64_t g_psf_burst_until_us = 0;
static uint64_t g_psf_wake_last_us = 0;
static uint64_t g_last_unicast_rx_us = 0;
static int g_continuous_psf = 0;
static int adaptive_addba;
static struct owl_recovery recovery;
static unsigned link_retries;
static int recovery_enabled;
static int bulk_allowed;

static void awdl_arm_psf_burst(struct daemon_state *state, uint64_t now, const char *reason, int force) {
	if (state->awdl_state.election.height == 0)
		return;
	if (!force && g_psf_wake_last_us && now >= g_psf_wake_last_us &&
	    (now - g_psf_wake_last_us) < AWDL_PSF_WAKE_COOLDOWN_US)
		return;
	g_psf_wake_last_us = now;
	if (now + AWDL_PSF_BURST_US > g_psf_burst_until_us)
		g_psf_burst_until_us = now + AWDL_PSF_BURST_US;
	if (awdl_chan_num(state->awdl_state.channel.current, state->awdl_state.channel.enc) > 0) {
		awdl_send_action(state, AWDL_ACTION_PSF);
		awdl_send_action(state, AWDL_ACTION_MIF);
	}
	log_debug("armed 3.5 s Slave PSF wake burst (%s)", reason);
}

static void awdl_on_addba_request(const struct awdl_addba_req *req, void *arg) {
	struct daemon_state *state = (struct daemon_state *) arg;
	if (!state || !req)
		return;
	/* Dedupe identical retried ADDBA Requests within 500 ms */
	static struct ether_addr last_peer;
	static uint16_t last_seq = 0xffffu;
	static uint8_t last_tok = 0xffu;
	static uint64_t last_us = 0;
	uint64_t now = clock_time_us();
	if (req->retry && last_us && now >= last_us && (now - last_us) < 500000ULL &&
	    last_seq == req->seq_ctrl && last_tok == req->dialog_token &&
	    memcmp(&last_peer, &req->peer, sizeof(last_peer)) == 0) {
		return;
	}
	last_peer = req->peer;
	last_seq = req->seq_ctrl;
	last_tok = req->dialog_token;
	last_us = now;

	if (adaptive_addba) {
		struct awdl_peer *peer = NULL;
		if (state->pinned_target_valid ||
		    awdl_peer_get(state->awdl_state.peers.peers, &req->peer, &peer) != PEERS_OK ||
		    !peer->is_valid || !awdl_peer_retry_addba(peer, now))
			return;
	}
	uint8_t out[128];
	int len = awdl_init_addba_decline_frame(out, req, &state->awdl_state.self_address,
	                                        &state->ieee80211_state);
	if (len > 0 && wlan_send(&state->io, out, len) == 0) {
		state->awdl_state.stats.tx_addba_decl++;
		if (adaptive_addba)
			log_info("DISCOVER repeated ADDBA from %s without data, declined", ether_ntoa(&req->peer));
		log_debug("declined ADDBA Request from %s (tid=%u tok=%u win=%u -> status 37)",
		          ether_ntoa(&req->peer), (unsigned)req->tid,
		          (unsigned)req->dialog_token, (unsigned)req->window);
	}
}

static int awdl_peer_matching_slots(const struct awdl_state *awdl_state,
                                    const struct awdl_peer *peer) {
	const struct awdl_channel_state *own = &awdl_state->channel;
	int slots = 0;
	for (int i = 0; i < AWDL_CHANSEQ_LENGTH; i++) {
		uint8_t own_ch = awdl_chan_num(own->sequence[i], own->enc);
		if (own_ch != 0 && own_ch == awdl_chan_num(peer->sequence[i], peer->sequence_enc))
			slots++;
	}
	return slots;
}

static void awdl_on_peer_tlv(struct awdl_peer *peer, uint8_t type,
                             const struct buf *val, struct awdl_state *awdl_state, void *arg) {
	(void) val;
	struct daemon_state *state = (struct daemon_state *) arg;
	if (type != AWDL_CHAN_SEQ_TLV || !peer || !awdl_state || !state)
		return;
	int cur_slots = awdl_peer_matching_slots(awdl_state, peer);
	int prev_slots = (int) peer->last_slots;
	if (!(cur_slots == 3 && prev_slots >= 0 && prev_slots <= 2))
		peer->last_slots = (signed char) cur_slots;
	if (prev_slots >= 0 && prev_slots <= 2 && cur_slots >= 4)
		awdl_arm_psf_burst(state, clock_time_us(), "slot_wake", 0);
}

static void dump_frame(const char *dump_file, const struct pcap_pkthdr *hdr, const uint8_t *buf) {
	if (dump_file) {
		/* Make sure file exists because 'pcap_dump_open_append' does NOT create file for you */
		fclose(fopen(dump_file, "a+"));
		pcap_t *p = pcap_open_dead(DLT_IEEE802_11_RADIO, 65535);
		pcap_dumper_t *dumper = pcap_dump_open_append(p, dump_file);
		pcap_dump((u_char *) dumper, hdr, buf);
		pcap_close(p);
		pcap_dump_close(dumper);
	}
}

static void ev_timer_rearm(struct ev_loop *loop, ev_timer *timer, double in) {
	ev_timer_stop(loop, timer);
	ev_timer_set(timer, in, 0.);
	ev_timer_start(loop, timer);
}

void wlan_device_ready(struct ev_loop *loop, ev_io *handle, int revents) {
	struct daemon_state *state = handle->data;
	int cnt = pcap_dispatch(state->io.wlan_handle, 16, &awdl_receive_frame, handle->data);
	if (cnt >= 16)
		ev_feed_event(loop, handle, revents);
}

static int poll_host_device(struct daemon_state *state) {
	struct buf *buf = NULL;
	int result = 0;
	while (!state->next && !circular_buf_full(state->tx_queue_multicast)) {
		buf = buf_new_owned(ETHER_MAX_LEN);
		int len = buf_len(buf);
		if (host_recv(&state->io, (uint8_t *) buf_data(buf), &len) < 0) {
			goto wire_error;
		} else {
			bool is_multicast;
			struct ether_addr dst;
			buf_take(buf, buf_len(buf) - len);
			READ_ETHER_ADDR(buf, ETHER_DST_OFFSET, &dst);
			is_multicast = dst.ether_addr_octet[0] & 0x01;
			if (is_multicast) {
				circular_buf_put(state->tx_queue_multicast, buf);
				result |= POLL_NEW_MULTICAST;
			} else { /* unicast */
				state->next = buf;
				result |= POLL_NEW_UNICAST;
			}
		}
	}
	return result;
wire_error:
	if (buf)
		buf_free(buf);
	return result;
}

void host_device_ready(struct ev_loop *loop, ev_io *handle, int revents) {
	(void) loop;
	(void) revents; /* should always be EV_READ */
	struct daemon_state *state = handle->data;

	int poll_result = poll_host_device(state); /* fill TX queues */
	if (poll_result & POLL_NEW_MULTICAST)
		awdl_send_multicast(loop, &state->ev_state.tx_mcast_timer, 0);
	if (poll_result & POLL_NEW_UNICAST)
		awdl_send_unicast(loop, &state->ev_state.tx_timer, 0);
}

static void awdl_adopt_chanseq(struct daemon_state *state);
static struct awdl_peer *awdl_chanseq_source(struct daemon_state *state);

static bool owl_has_active_target(const struct daemon_state *state, uint64_t now) {
	if (state->pinned_target_valid)
		return true;
	return (state->active_tx_ts != 0 && now >= state->active_tx_ts &&
	        (now - state->active_tx_ts) < 30000000ULL);
}

static void owl_sync_to_target_peer(struct daemon_state *state, const struct awdl_peer *peer) {
	struct awdl_state *awdl = &state->awdl_state;
	if (!peer)
		return;
	int addr_changed = (memcmp(&awdl->election.sync_addr, &peer->addr, sizeof(peer->addr)) != 0);
	awdl->election.sync_addr = peer->addr;
	awdl->election.master_addr = peer->election.master_addr;
	awdl->election.master_metric = peer->election.master_metric;
	awdl->election.master_counter = peer->election.master_counter;
	awdl->election.height = peer->election.height + 1;
	if (peer->has_sync) {
		awdl->sync.last_update = peer->sync.last_update;
		awdl->sync.aw_counter = peer->sync.aw_counter;
		/* Only force-realign chan_timer when switching sync_addr to a DIFFERENT peer */
		if (addr_changed) {
			awdl_switch_channel(EV_DEFAULT, &state->ev_state.chan_timer, 0);
		}
	}
}

/* Cumulative for this target only. A successful injection is not an RF ACK. */
static void owl_log_target(struct daemon_state *state) {
	if (!state->pinned_target_valid)
		return;
	struct awdl_peer *peer = NULL;
	struct awdl_state *awdl = &state->awdl_state;
	awdl_peer_get(awdl->peers.peers, &state->pinned_target, &peer);
	log_info("TARGET %s ch=%u rssi=%d matching_slots=%d/16 tx=%u rx=%u "
	         "tx_fail=%u tap_fail=%u no_peer=%u deferred=%u link_retries=%u bulk_24=%u bulk_base=%u",
	         ether_ntoa(&state->pinned_target),
	         (unsigned)awdl_chan_num(awdl->channel.current, awdl->channel.enc),
	         peer ? peer->last_rssi : 0,
	         peer ? awdl_peer_matching_slots(awdl, peer) : 0,
	         state->target_stats.tx, state->target_stats.rx,
	         state->target_stats.tx_fail, state->target_stats.tap_fail,
	         state->target_stats.no_peer, state->target_stats.deferred, link_retries,
	         state->target_stats.bulk_fast, state->target_stats.bulk_base);
}

static void owl_refresh_pinned_target(struct daemon_state *state, uint64_t now, int force) {
	if (!force && state->last_target_poll_us && now >= state->last_target_poll_us &&
	    (now - state->last_target_poll_us) < 10000ULL)
		return;
	state->last_target_poll_us = now;

	uint8_t mac[7];
	int fd = open("/tmp/zve10_ad/owl_target", O_RDONLY | O_CLOEXEC);
	ssize_t r = (fd >= 0) ? read(fd, mac, sizeof(mac)) : -1;
	if (fd >= 0)
		close(fd);

	state->bulk_enabled = bulk_allowed && r == 7 && mac[6] == 1;
	if (r >= 6 && (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0) {
		int changed = (!state->pinned_target_valid ||
		               memcmp(state->pinned_target.ether_addr_octet, mac, 6) != 0);
		memcpy(state->pinned_target.ether_addr_octet, mac, 6);
		state->pinned_target_valid = 1;
		state->active_tx_peer = state->pinned_target;
		state->active_tx_ts = now;
		if (changed) {
			struct awdl_peer *tp = NULL;
			memset(&state->target_stats, 0, sizeof(state->target_stats));
			recovery.active = 0;
			link_retries = 0;
			log_info("pinning sync & chanseq to target peer %s", ether_ntoa(&state->pinned_target));
			if (awdl_peer_get(state->awdl_state.peers.peers, &state->pinned_target, &tp) == PEERS_OK && tp) {
				owl_sync_to_target_peer(state, tp);
				awdl_adopt_chanseq(state);
				awdl_arm_psf_burst(state, now, "target_pin", 1);
			}
		}
	} else if (state->pinned_target_valid) {
		owl_log_target(state);
		log_info("target peer unpinned, resuming normal sync election");
		state->pinned_target_valid = 0;
		recovery.active = 0;
		state->active_tx_ts = 0;
		awdl_election_run(&state->awdl_state.election, &state->awdl_state.peers);
		awdl_adopt_chanseq(state);
	}
}

void awdl_receive_frame(uint8_t *user, const struct pcap_pkthdr *hdr, const uint8_t *buf) {
#define MAX_NUM_AMPDU 64
	struct daemon_state *state = (void *) user;
	int result;
	uint64_t now = clock_time_us();
	owl_refresh_pinned_target(state, now, 0);
	const struct buf *frame = buf_new_const(buf, hdr->caplen);
	if (!frame)
		return;
	struct buf *data_arr[MAX_NUM_AMPDU];
	struct buf **data = &data_arr[0];
	result = awdl_rx(frame, &data, &data_arr[MAX_NUM_AMPDU], &state->awdl_state);
	/* free every frame produced, also those from an A-MSDU that failed part way */
	for (struct buf **data_start = &data_arr[0]; data_start < data; data_start++) {
		if (result == RX_OK) {
			if (buf_len(*data_start) >= ETHER_LENGTH &&
			    memcmp(buf_data(*data_start), state->awdl_state.self_address.ether_addr_octet, 6) == 0) {
				g_last_unicast_rx_us = now;
				g_psf_burst_until_us = 0;
			}
			int tap_rc = host_send(&state->io, buf_data(*data_start), buf_len(*data_start));
			if (recovery_enabled && recovery.active && tap_rc == 0 &&
			    (state->pinned_target_valid || recovery.syn_until))
				owl_observe_tcp(&recovery, buf_data(*data_start), buf_len(*data_start), 1, now);
			if (state->pinned_target_valid && buf_len(*data_start) >= ETHER_LENGTH &&
			    !memcmp(buf_data(*data_start), &state->awdl_state.self_address, 6) &&
			    !memcmp(buf_data(*data_start) + ETHER_SRC_OFFSET, &state->pinned_target, 6)) {
				state->target_stats.rx++;
				if (tap_rc < 0) state->target_stats.tap_fail++;
			}
		}
		buf_free(*data_start);
	}
	if (result == RX_OK && data == &data_arr[0]) {
		/* Action frame processed: if we have a target peer, keep clock locked to it
		 * and adopt immediately ONLY when its channel sequence actually changed! */
		struct awdl_peer *src = awdl_chanseq_source(state);
		if (src) {
			if (owl_has_active_target(state, now))
				owl_sync_to_target_peer(state, src);
			if (src->seq_dirty ||
			    !state->awdl_state.channel.sequence_from_peer ||
			    memcmp(&state->awdl_state.channel.seq_src, &src->addr, sizeof(src->addr)) != 0) {
				awdl_adopt_chanseq(state);
			}
		}
	}
	if (result < RX_OK) {
		log_trace("unhandled frame (%d)", result);
		dump_frame(state->dump, hdr, buf);
		state->awdl_state.stats.rx_unknown++;
	}
	buf_free(frame);
}

int awdl_send_data(const struct buf *buf, const struct io_state *io_state,
                   struct awdl_state *awdl_state, struct ieee80211_state *ieee80211_state,
                   int fast) {
	uint8_t awdl_data[2048];
	int awdl_data_len;
	uint16_t ethertype;
	struct ether_addr src, dst;
	uint64_t now;
	uint16_t period, slot, tu;

	READ_BE16(buf, ETHER_ETHERTYPE_OFFSET, &ethertype);
	READ_ETHER_ADDR(buf, ETHER_DST_OFFSET, &dst);
	READ_ETHER_ADDR(buf, ETHER_SRC_OFFSET, &src);

	buf_strip(buf, ETHER_LENGTH);
	awdl_data_len = awdl_init_full_data_frame(awdl_data, &src, &dst,
	                                          buf_data(buf), buf_len(buf),
	                                          awdl_state, ieee80211_state);
	/* Same radiotap layout as awdl_init_full_data_frame. The override
	 * stays outside the 802.11 frame and its FCS. */
	if (fast) ieee80211_init_radiotap_header_rate(awdl_data, 24);
	now = clock_time_us();
	period = awdl_sync_current_eaw(now, &awdl_state->sync) / AWDL_CHANSEQ_LENGTH;
	slot = awdl_sync_current_eaw(now, &awdl_state->sync) % AWDL_CHANSEQ_LENGTH;
	tu = awdl_sync_next_aw_tu(now, &awdl_state->sync);
	log_trace("Send data (len %d) to %s (%u.%u.%u)", awdl_data_len,
	          ether_ntoa(&dst), period, slot, tu);
	awdl_state->stats.tx_data++;
	if (wlan_send(io_state, awdl_data, awdl_data_len) < 0)
		return TX_FAIL;
	return TX_OK;

wire_error:
	return TX_FAIL;
}

void awdl_send_action(struct daemon_state *state, enum awdl_action_type type) {
	uint8_t buf[2048];
	int len;

	len = awdl_init_full_action_frame(buf, &state->awdl_state, &state->ieee80211_state, type);
	if (len < 0)
		return;
	log_trace("send %s", awdl_frame_as_str(type));
	wlan_send(&state->io, buf, len);

	state->awdl_state.stats.tx_action++;
}

void awdl_send_psf(struct ev_loop *loop, ev_timer *handle, int revents) {
	(void) loop;
	(void) revents;
	struct daemon_state *state = handle->data;
	/* Only Sync Master (height == 0) emits steady-state PSFs; Slave stays silent
	 * except during short 3.5 s discovery/wake bursts (NekoDrop #15/#18). */
	if (!g_continuous_psf && state->awdl_state.election.height > 0 && clock_time_us() >= g_psf_burst_until_us)
		return;
	awdl_send_action(state, AWDL_ACTION_PSF);
}

/* Try one segment per MIF at most, only in a matching availability window. */
static void owl_retry_stalled_tx(struct daemon_state *state, uint64_t now) {
	if (!recovery.active || state->next || now < recovery.due)
		return;
	owl_refresh_pinned_target(state, now, 0);
	if (!recovery.active || (!state->pinned_target_valid &&
	    (!recovery.syn_until || now >= recovery.syn_until))) return;
	struct awdl_state *a = &state->awdl_state;
	struct awdl_peer *peer = NULL;
	int slot = awdl_sync_current_eaw(now, &a->sync) % AWDL_CHANSEQ_LENGTH;
	if (memcmp(recovery.peer_mac, &state->active_tx_peer, 6) ||
	    awdl_peer_get(a->peers.peers, &state->active_tx_peer, &peer) != PEERS_OK ||
	    awdl_chan_num(a->channel.current, a->channel.enc) !=
	    awdl_chan_num(a->channel.sequence[slot], a->channel.enc) ||
	    awdl_can_send_unicast_in(a, peer, now, AWDL_UNICAST_GUARD_TU) != 0)
		return;
	const struct owl_pending *p = owl_retry_due(&recovery, now);
	if (!p) return;
	const struct buf *b = buf_new_const(p->frame, p->len);
	if (!b) return;
	if (!recovery.syn_until) recovery.slow_until = now + 500000;
	if (awdl_send_data(b, &state->io, a, &state->ieee80211_state, 0) == TX_OK)
		++link_retries;
	else
		++state->target_stats.tx_fail;
	buf_free(b);
}

void awdl_send_mif(struct ev_loop *loop, ev_timer *timer, int revents) {
	(void) revents;
	struct daemon_state *state = timer->data;
	struct awdl_state *awdl_state = &state->awdl_state;
	uint64_t now, next_aw, eaw_len;

	now = clock_time_us();
	next_aw = awdl_sync_next_aw_us(now, &awdl_state->sync);
	eaw_len = awdl_state->sync.presence_mode * awdl_state->sync.aw_period;

	if (awdl_chan_num(awdl_state->channel.current, awdl_state->channel.enc) > 0)
		awdl_send_action(state, AWDL_ACTION_MIF);
	owl_retry_stalled_tx(state, now);

	/* Schedule MIF at +8 TU (half AW) into AW#0 (dc=56, rem=8), 24 ms clear of
	 * Apple's MIF at dc=31..33 to avoid collisions and rem_aw=0 rejections. */
	uint64_t mif_offset = awdl_state->sync.aw_period / 2;
	if (mif_offset == 0)
		mif_offset = eaw_len / 2;
	ev_timer_rearm(loop, timer, usec_to_sec(next_aw + ieee80211_tu_to_usec(mif_offset)));
}

void awdl_send_unicast(struct ev_loop *loop, ev_timer *timer, int revents) {
	(void) revents;
	struct daemon_state *state = timer->data;
	struct awdl_state *awdl_state = &state->awdl_state;
	double in = 0;

	static int max_burst = 0;
	if (!max_burst) {
		const char *eb = getenv("OWL_TX_BURST");
		/* Keep default burst <= 8 (6) so BCM4339's ~32-buffer sk_buff pool never silently drops! */
		int v = eb ? atoi(eb) : 6;
		max_burst = (v >= 1 && v <= 8) ? v : 6;
	}
	owl_refresh_pinned_target(state, clock_time_us(), 0);

	/* Burst unicast frames while inside the AWDL availability window (drain RX every 2)
	 * so incoming TCP ACKs are never delayed behind TX! */
	for (int burst = 0; burst < max_burst; burst++) {
		if (burst > 0 && (burst & 1) == 0) {
			(void)pcap_dispatch(state->io.wlan_handle, 16, &awdl_receive_frame, (unsigned char *) state);
		}
		if (!state->next) {
			int pr = poll_host_device(state);
			if (pr & POLL_NEW_MULTICAST)
				awdl_send_multicast(loop, &state->ev_state.tx_mcast_timer, 0);
			if (!state->next)
				break;
		}
		uint64_t now = clock_time_us();
		struct awdl_peer *peer;
		struct ether_addr dst;
		read_ether_addr(state->next, ETHER_DST_OFFSET, &dst);
		int is_target = state->pinned_target_valid && !compare_ether_addr(&dst, &state->pinned_target);
		if (compare_ether_addr(&dst, &awdl_state->self_address) == 0) {
			/* send back to self */
			host_send(&state->io, buf_data(state->next), buf_len(state->next));
			buf_free(state->next);
			state->next = NULL;
		} else if (awdl_peer_get(awdl_state->peers.peers, &dst, &peer) < 0) {
			if (is_target) state->target_stats.no_peer++;
			log_debug("Drop frame to non-peer %s", ether_ntoa(&dst));
			buf_free(state->next);
			state->next = NULL;
		} else {
			/* A /Discover SYN is smaller than 200 bytes. Follow the destination's
			 * clock before scheduling it, even if another device won election. */
			if (!state->pinned_target_valid && buf_len(state->next) >= 74) {
				const uint8_t *raw = buf_data(state->next);
				int syn = (raw[67] & 0x17) == 2;
				if (raw[12] == 0x86 && raw[13] == 0xdd && raw[20] == 6 &&
				    (syn || buf_len(state->next) >= 200)) {
					if (syn && (!owl_has_active_target(state, now) ||
					            compare_ether_addr(&dst, &state->active_tx_peer)))
						log_info("DISCOVER sync %s rssi=%d", ether_ntoa(&dst), peer->last_rssi);
					state->active_tx_peer = dst;
					state->active_tx_ts = now;
					owl_sync_to_target_peer(state, peer);
					if (peer->has_sequence &&
					    memcmp(&awdl_state->channel.seq_src, &dst, sizeof(dst)) != 0) {
						awdl_adopt_chanseq(state);
					}
				}
			}
			in = awdl_can_send_unicast_in(awdl_state, peer, now, AWDL_UNICAST_GUARD_TU);
			if (in == 0) { /* send now */
				/* Ensure physical radio has already hopped to this slot's channel before TX! */
				int cur_slot = awdl_sync_current_eaw(now, &awdl_state->sync) % AWDL_CHANSEQ_LENGTH;
				int want_ch = awdl_chan_num(awdl_state->channel.sequence[cur_slot], awdl_state->channel.enc);
				int have_ch = awdl_chan_num(awdl_state->channel.current, awdl_state->channel.enc);
				if (want_ch && want_ch != have_ch) {
					awdl_switch_channel(loop, &state->ev_state.chan_timer, 0);
				}
				/* If sending unicast after >= 8 s without any unicast RX, fire a Slave PSF wake burst */
				if (awdl_state->election.height > 0 &&
				    (!g_last_unicast_rx_us || (now >= g_last_unicast_rx_us &&
				     (now - g_last_unicast_rx_us) >= AWDL_PSF_TX_SILENCE_US))) {
					awdl_arm_psf_burst(state, now, "tx_silence", 0);
				}
				if (recovery_enabled && (is_target || (!state->pinned_target_valid &&
				    !compare_ether_addr(&dst, &state->active_tx_peer) &&
				    buf_len(state->next) >= 74 && (buf_data(state->next)[67] & 0x17) == 2)))
					owl_observe_tcp(&recovery, buf_data(state->next), buf_len(state->next), 0, now);
				int fast = 0;
				if (is_target && state->bulk_enabled && buf_len(state->next) >= 1214) {
					fast = owl_bulk_fast(&recovery, buf_data(state->next), buf_len(state->next),
					                     awdl_state->radio_bw80 && have_ch == want_ch && have_ch > 14,
					                     peer->last_rssi, now);
					if (fast) state->target_stats.bulk_fast++;
					else state->target_stats.bulk_base++;
				}
				int rc = awdl_send_data(state->next, &state->io, &state->awdl_state, &state->ieee80211_state, fast);
				if (is_target) {
					if (rc == TX_OK) state->target_stats.tx++;
					else state->target_stats.tx_fail++;
				}
				buf_free(state->next);
				state->next = NULL;
				state->awdl_state.stats.tx_data_unicast++;
			} else { /* try later */
				if (is_target) state->target_stats.deferred++;
				if (in < 0) /* we are at the end of slot but within guard */
					in = -in + usec_to_sec(ieee80211_tu_to_usec(AWDL_UNICAST_GUARD_TU));
				break;
			}
		}
	}

	/* rearm if more unicast frames available */
	if (state->next) {
		log_trace("awdl_send_unicast: retry in %lu TU", ieee80211_usec_to_tu(sec_to_usec(in)));
		ev_timer_rearm(loop, timer, in);
	} else {
		/* poll for more frames to keep queue full */
		ev_feed_event(loop, &state->ev_state.read_host, 0);
	}
}

void awdl_send_multicast(struct ev_loop *loop, ev_timer *timer, int revents) {
	(void) revents;
	struct daemon_state *state = timer->data;
	struct awdl_state *awdl_state = &state->awdl_state;
	uint64_t now = clock_time_us();
	double in = 0;

	if (!circular_buf_empty(state->tx_queue_multicast)) { /* we have something to send */
		in = awdl_can_send_in(awdl_state, now, AWDL_MULTICAST_GUARD_TU);
		if (awdl_is_multicast_eaw(awdl_state, now) && (in == 0)) { /* we can send now */
			void *next;
			circular_buf_get(state->tx_queue_multicast, &next, 0);
			awdl_send_data((struct buf *) next, &state->io, &state->awdl_state, &state->ieee80211_state, 0);
			buf_free(next);
			state->awdl_state.stats.tx_data_multicast++;
		} else { /* try later */
			if (in == 0) /* try again next EAW */
				in = usec_to_sec(ieee80211_tu_to_usec(64));
			else if (in < 0) /* we are at the end of slot but within guard */
				in = -in + usec_to_sec(ieee80211_tu_to_usec(AWDL_MULTICAST_GUARD_TU));
		}
	}

	/* rearm if more multicast frames available */
	if (!circular_buf_empty(state->tx_queue_multicast)) {
		log_trace("awdl_send_multicast: retry in %lu TU", ieee80211_usec_to_tu(sec_to_usec(in)));
		ev_timer_rearm(loop, timer, in);
	} else {
		/* poll for more frames to keep queue full */
		ev_feed_event(loop, &state->ev_state.read_host, 0);
	}
}

void chan_nl_ready(struct ev_loop *loop, ev_io *handle, int revents) {
	(void) loop;
	(void) handle;
	(void) revents;
	set_channel_drain();
}

void awdl_switch_channel(struct ev_loop *loop, ev_timer *timer, int revents) {
	(void) revents;
	uint64_t now, next_aw;
	int slot;
	struct awdl_chan chan_new;
	int chan_num_new, chan_num_old;
	struct daemon_state *state = timer->data;
	struct awdl_state *awdl_state = &state->awdl_state;

	chan_num_old = awdl_chan_num(awdl_state->channel.current, awdl_state->channel.enc);

	now = clock_time_us();
	slot = awdl_sync_current_eaw(now, &awdl_state->sync) % AWDL_CHANSEQ_LENGTH;
	chan_new = awdl_state->channel.sequence[slot];
	chan_num_new = awdl_chan_num(awdl_state->channel.sequence[slot], awdl_state->channel.enc);

	if (chan_num_new && (chan_num_new != chan_num_old)) {
		int err = 0;
		log_debug("switch channel to %d (slot %d)", chan_num_new, slot);
		if (!state->io.wlan_is_file) {
			/* NOTE: upstream called is_channel_available() here and then
			 * discarded the result. That call issues a full split wiphy dump
			 * over netlink and blocks the event loop -- harmless with a static
			 * 16-slot sequence (this branch never re-enters), but once we
			 * actually follow a peer's sequence it runs on every transition,
			 * against a 16 TU (16384 us) availability window. It is dropped.
			 *
			 * set_channel() no longer reads the kernel's ACK either; its reply
			 * is collected by chan_nl_ready(). That removed the wait for the
			 * answer, not for the work: generic netlink runs the request
			 * (nl80211, mac80211, driver, firmware command) synchronously
			 * inside sendmsg(), so this call still blocks ~10 ms (median
			 * 10.6 ms over 1038 switches on an MT7922, #2), about 6% of the
			 * loop at 5.7 switches/s. The upside: once it returns, the
			 * switch has been applied. */
			uint64_t t0 = clock_time_us();
			err = set_channel(state->io.wlan_ifindex, chan_num_new);
			log_debug("set_channel(%d) queued in %llu us", chan_num_new,
			          (unsigned long long) (clock_time_us() - t0));
		}
		if (err < 0) {
			/* The request could not even be sent. Do NOT advance
			 * channel.current: the radio did not move, and lying about it
			 * desyncs our idea of the channel from the card. A channel the
			 * kernel accepts here but rejects later is no longer visible to us
			 * -- on this hardware that was only ever detectable from radiotap
			 * anyway, since iw reports the requested channel regardless. */
			log_warn("could not request switch to channel %d (slot %d), radio still on %d",
			         chan_num_new, slot, chan_num_old);
		} else {
			awdl_state->channel.current = chan_new;
			awdl_state->radio_bw80 = owl_chan_uses_80(chan_num_new);
		}
	}

	next_aw = awdl_sync_next_aw_us(now, &awdl_state->sync);

	ev_timer_rearm(loop, timer, usec_to_sec(next_aw));
}

static void awdl_neighbor_add(struct awdl_peer *p, void *_state) {
	struct daemon_state *state = _state;
	neighbor_add_rfc4291(state->io.host_ifindex, &p->addr);
	awdl_arm_psf_burst(state, clock_time_us(), "new_peer", 0);
}

static void awdl_neighbor_remove(struct awdl_peer *p, void *_state) {
	struct daemon_state *state = _state;
	neighbor_remove_rfc4291(state->io.host_ifindex, &p->addr);
}

/*
 * Pick the peer whose advertised channel sequence should drive ours: the
 * elected sync master if it is in the peer table and has sent us a sequence.
 *
 * Kept deliberately simple. An earlier version preferred "the peer that most
 * recently sent us data" instead, which flapped between the phone and a
 * bystander at the 1 Hz tick and made throughput 6x worse (FINDINGS 17). Under
 * PIN the question mostly stops mattering anyway, because every Apple device in
 * the room names the same social channel and so maps to the same pin.
 */
static struct awdl_peer *awdl_chanseq_source(struct daemon_state *state) {
	struct awdl_state *awdl = &state->awdl_state;
	struct awdl_peer *peer = NULL;
	uint64_t now = clock_time_us();

	/* Priority 1: Explicit pinned target (/tmp/zve10_ad/owl_target) or active TCP upload peer */
	if (state->pinned_target_valid) {
		if (awdl_peer_get(awdl->peers.peers, &state->pinned_target, &peer) == PEERS_OK &&
		    peer && peer->has_sequence) {
			return peer;
		}
	}
	if (owl_has_active_target(state, now)) {
		if (awdl_peer_get(awdl->peers.peers, &state->active_tx_peer, &peer) == PEERS_OK &&
		    peer && peer->has_sequence) {
			return peer;
		}
	}

	if (awdl_election_is_sync_master(&awdl->election, &awdl->self_address))
		return NULL;
	if (awdl_peer_get(awdl->peers.peers, &awdl->election.sync_addr, &peer) < 0)
		return NULL; /* elected master is not in the peer table */
	if (!peer->has_sequence)
		return NULL; /* no chanseq TLV seen from it yet; keep what we have */
	return peer;
}

/*
 * Derive our own channel sequence from a peer's, according to the configured
 * strategy, so that we are on-channel during that peer's availability windows.
 * Reverts to our own static sequence when we are our own sync master again
 * (e.g. the master aged out of the peer table).
 *
 * The peer's sequence is stored as raw TLV bytes, so its encoding must be
 * adopted along with it -- decoding those bytes with a different encoding
 * yields plausible-looking but wrong channel numbers.
 */
static void awdl_adopt_chanseq(struct daemon_state *state) {
	struct awdl_state *awdl = &state->awdl_state;
	struct awdl_peer *src;
	struct awdl_chan seq[AWDL_CHANSEQ_LENGTH];
	enum awdl_chan_encoding enc;
	uint64_t now = clock_time_us();

	src = awdl_chanseq_source(state);

	if (!src) {
		if (awdl->channel.sequence_from_peer) {
			log_info("no sync master, reverting to dual-social channel sequence");
			for (int i = 0; i < AWDL_CHANSEQ_LENGTH; i++) {
				if (i == 6 || i == 7 || i == 14)
					awdl->channel.sequence[i] = CHAN_OPCLASS_6;
				else if (i == 15)
					awdl->channel.sequence[i] = CHAN_OPCLASS_44;
				else
					awdl->channel.sequence[i] = awdl->channel.master;
			}
			awdl->channel.enc = AWDL_CHAN_ENC_OPCLASS;
			awdl->channel.sequence_from_peer = 0;
			awdl->channel.pinned_chan = 0;
			memset(&awdl->channel.seq_src, 0, sizeof(awdl->channel.seq_src));
		}
		return;
	}

	switch (awdl->channel.strategy) {
		case AWDL_CHANSEQ_PIN: {
			/* Sit on the peer's dominant social channel in every slot. We have no
			 * infra association to service on the monitor vif, so there is nothing
			 * to gain by ever leaving it -- and everything to lose, because an
			 * iPhone widens its own sequence from 2 slots to as many as 12 during a
			 * transfer and we want to be present for all of them without waiting
			 * for a 1 Hz tick to notice the change. Being on one channel in all 16
			 * slots is also phase-invariant, so the FINDINGS 17 failure (right
			 * channels, wrong times) cannot recur here by construction. */
			uint8_t want = awdl_chanseq_dominant_chan(src->sequence, src->sequence_enc,
			                                          awdl_chan_num(awdl->channel.master,
			                                                        AWDL_CHAN_ENC_OPCLASS));
			struct awdl_chan chan;

			if (!want)
				return; /* peer advertised nothing usable; keep what we have */
			if (awdl->channel.pinned_chan == want)
				return; /* already pinned there -- no log spam, no rewrite */

			chan = (struct awdl_chan) {{{want, want > 14 ? 0x80 : 0x51}}};
			awdl_chanseq_init_static(seq, &chan);
			enc = AWDL_CHAN_ENC_OPCLASS;
			awdl->channel.pinned_chan = want;
			/* Keep channel.master aligned with the peer's real social channel (44 vs 149 vs 6)
			 * so Slave TLV4/TLV18 always match the active 5 GHz channel! */
			if (want == 6 || want == 44 || want == 149)
				awdl->channel.master = chan;
			log_info("pinning channel %d in all slots (dominant channel of %s (%s))",
			         want, ether_ntoa(&src->addr), src->name);
			break;
		}
		case AWDL_CHANSEQ_ROTATE: {
			int delta = 0;
			if (src->has_sync) {
				delta = ((int) awdl_sync_current_eaw(now, &src->sync) -
				         (int) awdl_sync_current_eaw(now, &awdl->sync)) % AWDL_CHANSEQ_LENGTH;
				if (delta < 0)
					delta += AWDL_CHANSEQ_LENGTH;
			}

			/* Snap immediately when switching to a new target peer; use 2-tick hysteresis on same peer */
			if (memcmp(&awdl->channel.seq_src, &src->addr, sizeof(src->addr)) != 0 || !awdl->channel.rot_valid) {
				awdl->channel.rot_delta = delta;
				awdl->channel.rot_delta_pending = delta;
				awdl->channel.rot_valid = 1;
			} else if (delta != awdl->channel.rot_delta) {
				if (delta == awdl->channel.rot_delta_pending) {
					log_debug("rotation delta %d -> %d (confirmed)", awdl->channel.rot_delta, delta);
					awdl->channel.rot_delta = delta;
				} else {
					awdl->channel.rot_delta_pending = delta;
					return; /* unconfirmed: leave the sequence alone this tick */
				}
			}
			awdl_chanseq_rotate(seq, src->sequence, awdl->channel.rot_delta);
			enc = src->sequence_enc;
			{
				int cur_c = awdl_chan_num(awdl->channel.current, awdl->channel.enc);
				if (cur_c <= 0)
					cur_c = awdl_chan_num(awdl->channel.master, AWDL_CHAN_ENC_OPCLASS);
				int kept = 0;
				for (int i = 0; i < AWDL_CHANSEQ_LENGTH; i++) {
					uint8_t c = awdl_chan_num(seq[i], enc);
					if (!c) continue;
					if (owl_chan_supported_hw(state->io.wlan_ifindex, c, cur_c)) kept++;
					else seq[i] = (struct awdl_chan) CHAN_NULL;
				}
				if (kept == 0) return;
			}
			break;
		}
		case AWDL_CHANSEQ_WIDEN: {
			struct awdl_chan rot_src[AWDL_CHANSEQ_LENGTH];
			int delta = 0;
			if (src->has_sync) {
				delta = ((int) awdl_sync_current_eaw(now, &src->sync) -
				         (int) awdl_sync_current_eaw(now, &awdl->sync)) % AWDL_CHANSEQ_LENGTH;
				if (delta < 0)
					delta += AWDL_CHANSEQ_LENGTH;
			}
			awdl_chanseq_rotate(rot_src, src->sequence, delta);
			int filled = awdl_chanseq_widen(seq, rot_src, src->sequence_enc,
			                                awdl->channel.widen_max);
			uint8_t ours = awdl_chan_num(awdl->channel.master, AWDL_CHAN_ENC_OPCLASS);
			int kept = ours ? awdl_chanseq_count_chan(src->sequence, src->sequence_enc, ours) : 0;

			enc = src->sequence_enc;
			{
				int cur_c = awdl_chan_num(awdl->channel.current, awdl->channel.enc);
				if (cur_c <= 0)
					cur_c = awdl_chan_num(awdl->channel.master, AWDL_CHAN_ENC_OPCLASS);
				int hw_kept = 0;
				for (int i = 0; i < AWDL_CHANSEQ_LENGTH; i++) {
					uint8_t c = awdl_chan_num(seq[i], enc);
					if (!c) continue;
					if (owl_chan_supported_hw(state->io.wlan_ifindex, c, cur_c)) hw_kept++;
					else seq[i] = (struct awdl_chan) CHAN_NULL;
				}
				if (hw_kept == 0) return;
			}
			if (filled)
				log_debug("widened %s's sequence by %d slot(s)", ether_ntoa(&src->addr), filled);
			{
				uint8_t dom = awdl_chanseq_dominant_chan(src->sequence, src->sequence_enc, 0);
				if (dom == 6 || dom == 44 || dom == 149)
					awdl->channel.master = (struct awdl_chan) {{{dom, dom > 14 ? 0x80 : 0x51}}};
			}

			/* Report the overlap even though we do not act on it here. Widening
			 * changes what we ADVERTISE; it cannot move the radio, which a
			 * P2P-GO chanctx holds on one channel. So "can this peer reach us"
			 * has the same answer under every strategy, and until now it was
			 * only ever measured under intersect -- which meant that selecting
			 * widen silently blinded the one line that carries it, and anything
			 * parsing this log went on reporting a state it was no longer
			 * measuring.
			 *
			 * Control flow differs from intersect: widen has nothing to withhold,
			 * so with zero overlap it reports and continues rather than bailing.
			 *
			 * The debug line retains the literal "intersect:" prefix because it is
			 * a wire format with a consumer (airdropd greps for it), not a
			 * description, even though nothing was intersected here. */
			if (!kept) {
				uint8_t want = awdl_chanseq_dominant_chan(src->sequence, src->sequence_enc, 0);

				log_info("NO OVERLAP with %s on ch %d - peer wants ch %d",
				         ether_ntoa(&src->addr), ours, want);
			} else {
				log_debug("intersect: %d/%d slots overlap %s on ch %d",
				          kept, AWDL_CHANSEQ_LENGTH, ether_ntoa(&src->addr), ours);
			}
			break;
		}
		case AWDL_CHANSEQ_INTERSECT: {
			/* Advertise only the slots we can actually serve. Our channel is the
			 * static one from -c, which is what the P2P-GO chanctx holds the radio
			 * on; awdl_switch_channel() cannot move off it, so every other slot in
			 * the peer's sequence is a slot we would be claiming and then missing. */
			uint8_t ours = awdl_chan_num(awdl->channel.master, AWDL_CHAN_ENC_OPCLASS);
			int kept = awdl_chanseq_intersect(seq, src->sequence, src->sequence_enc, ours);

			if (!kept) {
				/* No overlap at all this tick. Keep whatever we last advertised
				 * rather than announcing an all-empty sequence, which says "never
				 * available" and would have the phone stop addressing us entirely.
				 *
				 * This is the silent-failure case: everything downstream looks
				 * healthy (owl up, awdl0 up, opendrop listening, mDNS leaving the
				 * radio) while not one slot can carry a frame to this peer. It is
				 * what "it just stopped appearing" looked like from outside, so it
				 * is logged at INFO with the channel we WOULD need, loudly enough
				 * for airdropd to notice and act on it. */
				uint8_t want = awdl_chanseq_dominant_chan(src->sequence, src->sequence_enc, 0);

				log_info("NO OVERLAP with %s on ch %d - peer wants ch %d",
				         ether_ntoa(&src->addr), ours, want);
				return;
			}
			log_debug("intersect: %d/%d slots overlap %s on ch %d",
			          kept, AWDL_CHANSEQ_LENGTH, ether_ntoa(&src->addr), ours);
			enc = src->sequence_enc;
			break;
		}
		case AWDL_CHANSEQ_VERBATIM:
		default: {
			int delta = 0;
			if (src->has_sync) {
				delta = ((int) awdl_sync_current_eaw(now, &src->sync) -
				         (int) awdl_sync_current_eaw(now, &awdl->sync)) % AWDL_CHANSEQ_LENGTH;
				if (delta < 0)
					delta += AWDL_CHANSEQ_LENGTH;
			}
			awdl_chanseq_rotate(seq, src->sequence, delta);
			enc = src->sequence_enc;
			int cur_c = awdl_chan_num(awdl->channel.current, awdl->channel.enc);
			if (cur_c <= 0)
				cur_c = awdl_chan_num(awdl->channel.master, AWDL_CHAN_ENC_OPCLASS);
			int kept = 0;
			for (int i = 0; i < AWDL_CHANSEQ_LENGTH; i++) {
				uint8_t c = awdl_chan_num(seq[i], enc);
				if (!c)
					continue;
				if (owl_chan_supported_hw(state->io.wlan_ifindex, c, cur_c)) {
					kept++;
				} else {
					seq[i] = (struct awdl_chan) CHAN_NULL;
				}
			}
			if (kept == 0)
				return;
			break;
		}
	}

	src->seq_dirty = 0;
	/* A new target can advertise exactly the same slots as the old master. */
	awdl->channel.seq_src = src->addr;
	awdl->channel.sequence_from_peer = 1;
	if (awdl->channel.enc != enc || memcmp(awdl->channel.sequence, seq, sizeof(seq))) {
		awdl->channel.enc = enc;
		memcpy(awdl->channel.sequence, seq, sizeof(seq));
		if (awdl->channel.strategy != AWDL_CHANSEQ_PIN)
			log_info("following channel sequence of sync master %s (%s), enc %d [%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d]",
			         ether_ntoa(&src->addr), src->name, enc,
			         awdl_chan_num(seq[0], enc), awdl_chan_num(seq[1], enc),
			         awdl_chan_num(seq[2], enc), awdl_chan_num(seq[3], enc),
			         awdl_chan_num(seq[4], enc), awdl_chan_num(seq[5], enc),
			         awdl_chan_num(seq[6], enc), awdl_chan_num(seq[7], enc),
			         awdl_chan_num(seq[8], enc), awdl_chan_num(seq[9], enc),
			         awdl_chan_num(seq[10], enc), awdl_chan_num(seq[11], enc),
			         awdl_chan_num(seq[12], enc), awdl_chan_num(seq[13], enc),
			         awdl_chan_num(seq[14], enc), awdl_chan_num(seq[15], enc));
		/* Immediately tune radio to current slot of newly adopted sequence! */
		awdl_switch_channel(EV_DEFAULT, &state->ev_state.chan_timer, 0);
	}
}

void awdl_clean_peers(struct ev_loop *loop, ev_timer *timer, int revents) {
	(void) loop;
	(void) revents; /* should always be EV_TIMER */
	uint64_t now, cutoff_time;
	struct daemon_state *state;

	state = (struct daemon_state *) timer->data;
	now = clock_time_us();
	owl_refresh_pinned_target(state, now, 1);
	cutoff_time = (now > state->awdl_state.peers.timeout) ? (now - state->awdl_state.peers.timeout) : 0;
	state->awdl_state.peers.sync_after = (now > AWDL_PEER_SYNC_TIMEOUT_US) ? (now - AWDL_PEER_SYNC_TIMEOUT_US) : 0;

	awdl_peers_remove(state->awdl_state.peers.peers, cutoff_time,
	                  state->awdl_state.peer_remove_cb, state->awdl_state.peer_remove_cb_data);

	if (owl_has_active_target(state, now)) {
		struct awdl_peer *tp = awdl_chanseq_source(state);
		if (tp)
			owl_sync_to_target_peer(state, tp);
		else
			awdl_election_run(&state->awdl_state.election, &state->awdl_state.peers);
	} else {
		awdl_election_run(&state->awdl_state.election, &state->awdl_state.peers);
	}

	awdl_adopt_chanseq(state);

	ev_timer_again(loop, timer);
}

void awdl_print_stats(struct ev_loop *loop, ev_signal *handle, int revents) {
	(void) loop;
	(void) revents; /* should always be EV_TIMER */
	struct awdl_stats *stats = &((struct daemon_state *) handle->data)->awdl_state.stats;

	log_info("STATISTICS");
	log_info(" TX action %llu, data %llu, unicast %llu, multicast %llu",
	         stats->tx_action, stats->tx_data, stats->tx_data_unicast, stats->tx_data_multicast);
	log_info(" RX action %llu, data %llu, unknown %llu",
	         stats->rx_action, stats->rx_data, stats->rx_unknown);
}

/*
 * The same counters on a timer, so every run records them without anyone having
 * to remember to send SIGUSR1 -- which nothing does, since the harnesses stop
 * OWL with SIGTERM.
 *
 * These split the two failure modes that look identical from outside. If a
 * transfer stalls and tx_data_unicast is NOT advancing, the scheduler is
 * refusing to transmit (awdl_can_send_unicast_in never returns 0, i.e. we
 * believe we are never on-channel with the peer). If it IS advancing while the
 * peer plainly hears nothing, the frames are leaving OWL and dying in the
 * radio. Two completely different investigations, and they were indistinguishable
 * from the capture alone during the TX regression of §23.
 */
void awdl_stats_tick(struct ev_loop *loop, ev_timer *timer, int revents) {
	(void) loop;
	(void) revents;
	struct awdl_stats *stats = &((struct daemon_state *) timer->data)->awdl_state.stats;

	log_info("STATS tx_act %llu tx_uni %llu tx_mcast %llu | "
	         "rx_act %llu rx_dat %llu rx_unk %llu | htc %llu rfc1042 %llu addba %llu/%llu other_uni %llu dup %llu",
	         stats->tx_action, stats->tx_data_unicast, stats->tx_data_multicast,
	         stats->rx_action, stats->rx_data, stats->rx_unknown,
	         stats->rx_htc, stats->rx_rfc1042, stats->rx_addba, stats->tx_addba_decl,
	         stats->rx_other_unicast, stats->rx_duplicate);
	owl_log_target(timer->data);
}

int awdl_init(struct daemon_state *state, const char *wlan, const char *host, struct awdl_chan chan, const char *dump) {
	int err;
	char hostname[HOST_NAME_LENGTH_MAX + 1];

	err = netutils_init();
	if (err < 0)
		return err;

	err = io_state_init(&state->io, wlan, host, &AWDL_BSSID);
	if (err < 0)
		return err;

	err = get_hostname(hostname, sizeof(hostname));
	if (err < 0)
		return err;

	awdl_init_state(&state->awdl_state, hostname, &state->io.if_ether_addr, chan, clock_time_us());
	state->awdl_state.peer_cb = awdl_neighbor_add;
	state->awdl_state.peer_cb_data = (void *) state;
	state->awdl_state.peer_remove_cb = awdl_neighbor_remove;
	state->awdl_state.peer_remove_cb_data = (void *) state;
	state->awdl_state.tlv_cb = awdl_on_peer_tlv;
	state->awdl_state.tlv_cb_data = (void *) state;
	/* Keep counting requests in both arms. Only the response changes. */
	const char *decline = getenv("OWL_DECLINE_ADDBA");
	const char *psf = getenv("OWL_CONTINUOUS_PSF");
	const char *retry = getenv("OWL_LINK_RETRY");
	recovery_enabled = !retry || strcmp(retry, "0");
	const char *bulk = getenv("OWL_BULK_24"), *rate = getenv("OWL_DATA_RATE");
	bulk_allowed = recovery_enabled && (!bulk || strcmp(bulk, "0")) &&
	               (!rate || !strcmp(rate, "auto"));
	state->bulk_enabled = 0;
	log_info("24 Mbps bulk TX: %s", bulk_allowed ? "adaptive" : "off");
	recovery.active = 0;
	log_info("TCP link retry: %s", recovery_enabled ? "on" : "off");
	g_continuous_psf = psf && !strcmp(psf, "1");
	log_info("Slave PSF: %s", g_continuous_psf ? "continuous" : "wake burst");
	adaptive_addba = !decline || !strcmp(decline, "auto");
	if (adaptive_addba || !strcmp(decline, "1"))
		state->awdl_state.addba_cb = awdl_on_addba_request;
	log_info("ADDBA response: %s", adaptive_addba ? "discovery fallback" :
	         (state->awdl_state.addba_cb ? "decline 37" : "passive"));
	state->awdl_state.addba_cb_data = (void *) state;
	ieee80211_init_state(&state->ieee80211_state);

	g_psf_burst_until_us = 0;
	g_psf_wake_last_us = 0;
	g_last_unicast_rx_us = 0;

	state->next = NULL;
	state->tx_queue_multicast = circular_buf_init(16);
	state->dump = dump;
	memset(&state->active_tx_peer, 0, sizeof(state->active_tx_peer));
	state->active_tx_ts = 0;
	memset(&state->pinned_target, 0, sizeof(state->pinned_target));
	state->pinned_target_valid = 0;
	state->last_target_poll_us = 0;

	return 0;
}

void awdl_free(struct daemon_state *state) {
	circular_buf_free(state->tx_queue_multicast);
	io_state_free(&state->io);
	netutils_cleanup();
}

void awdl_schedule(struct ev_loop *loop, struct daemon_state *state) {

	state->ev_state.loop = loop;

	/* Timer for channel switching */
	state->ev_state.chan_timer.data = (void *) state;
	ev_timer_init(&state->ev_state.chan_timer, awdl_switch_channel, 0, 0);
	ev_timer_start(loop, &state->ev_state.chan_timer);

	/* Timer for peer table cleanup */
	state->ev_state.peer_timer.data = (void *) state;
	ev_timer_init(&state->ev_state.peer_timer, awdl_clean_peers, 0, usec_to_sec(state->awdl_state.peers.clean_interval));
	ev_timer_again(loop, &state->ev_state.peer_timer);

	/* Trigger frame reception from WLAN device */
	state->ev_state.read_wlan.data = (void *) state;
	ev_io_init(&state->ev_state.read_wlan, wlan_device_ready, state->io.wlan_fd, EV_READ);
	ev_io_start(loop, &state->ev_state.read_wlan);

	/* Trigger frame reception from host device */
	state->ev_state.read_host.data = (void *) state;
	ev_io_init(&state->ev_state.read_host, host_device_ready, state->io.host_fd, EV_READ);
	ev_io_start(loop, &state->ev_state.read_host);

	/* Periodic counters, so a stalled transfer can be attributed without a
	 * second run. See awdl_stats_tick(). */
	state->ev_state.stats_timer.data = (void *) state;
	ev_timer_init(&state->ev_state.stats_timer, awdl_stats_tick, 5.0, 5.0);
	ev_timer_start(loop, &state->ev_state.stats_timer);

	/* Collect replies to the channel switches we no longer wait for. Without
	 * this they would pile up in the socket receive buffer until it overflowed. */
	if (!state->io.wlan_is_file && set_channel_fd() >= 0) {
		state->ev_state.read_chan_nl.data = (void *) state;
		ev_io_init(&state->ev_state.read_chan_nl, chan_nl_ready, set_channel_fd(), EV_READ);
		ev_io_start(loop, &state->ev_state.read_chan_nl);
	}

	/* Timer for PSFs */
	state->ev_state.psf_timer.data = (void *) state;
	ev_timer_init(&state->ev_state.psf_timer, awdl_send_psf,
	              usec_to_sec(ieee80211_tu_to_usec(state->awdl_state.psf_interval)),
	              usec_to_sec(ieee80211_tu_to_usec(state->awdl_state.psf_interval)));
	ev_timer_start(loop, &state->ev_state.psf_timer);

	/* Timer for MIFs */
	state->ev_state.mif_timer.data = (void *) state;
	ev_timer_init(&state->ev_state.mif_timer, awdl_send_mif, 0, 0);
	ev_timer_start(loop, &state->ev_state.mif_timer);

	/* Timer for unicast packets */
	state->ev_state.tx_timer.data = (void *) state;
	ev_timer_init(&state->ev_state.tx_timer, awdl_send_unicast, 0, 0);
	ev_timer_start(loop, &state->ev_state.tx_timer);

	/* Timer for multicast packets */
	state->ev_state.tx_mcast_timer.data = (void *) state;
	ev_timer_init(&state->ev_state.tx_mcast_timer, awdl_send_multicast, 0, 0);
	ev_timer_start(loop, &state->ev_state.tx_mcast_timer);

	/* Register signal to print statistics */
	state->ev_state.stats.data = (void *) state;
	ev_signal_init(&state->ev_state.stats, awdl_print_stats, SIGSTATS);
	ev_signal_start(loop, &state->ev_state.stats);
}

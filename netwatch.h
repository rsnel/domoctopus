/* netwatch.h - watch the network: ping the devices domoctopus talks to
 * every second and log thoroughly what happens around an outage, and the
 * gaps in the datagrams of the SMA energy meter (multicast)
 *
 * Copyright (C) 2026  Rik Snel <rik@snel.it>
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
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */
#ifndef INCLUDE_DOMOCTOPUS_NETWATCH_H
#define INCLUDE_DOMOCTOPUS_NETWATCH_H 1

#include <stdio.h>

#define NW_TARGETS	24
#define NW_RING		60	/* s of history per target, for the log around an incident */
#define NW_BEFORE	10	/* s logged before an incident */
#define NW_AFTER	10	/* s logged after it */
#define NW_DOWN		2	/* lost pings in a row: not answering */
#define NW_GAP		2.5	/* s without a datagram of the energy meter: a gap (it sends every 1 s) */
#define NW_MINUTES	1440	/* the history per minute: a day */
#define NW_EVENTS	50	/* the last warnings, for the status page */

/* a ping of one tick: the round trip in ms, or NW_LOST, or NW_NONE (not
 * sent: no address) */
#define NW_LOST		-1.0
#define NW_NONE		-2.0

typedef struct nw_target_s {
	char name[32], host[128], addr[48];	/* addr: the IPv4 address, "" not resolved */
	char ptr[128];			/* the name of a host given as an address (reverse
					   lookup), "": none (yet) */
	double rtt_warn;		/* ms: slower is slow; 0: the one of all (nw_t) */
	int via_modbus;			/* reached by a modbus read every second, not ICMP */
	double mb_result;		/* the last modbus result since the tick (ms, NW_LOST),
					   NW_NONE: none */
	double mb_when;			/* unix time of the last report */
	int history;			/* only its history (from the database), not pinged */
	int answered;			/* ever: a target that never answers (ICMP blocked) is
					   not an incident */
	int lost_row;			/* lost in a row */
	double down_since;		/* unix time, 0: up */
	long lost_down;			/* lost in this outage */
	double ring[NW_RING];		/* the last ticks, ring[tick % NW_RING] */
	double last_rtt;		/* ms of the last answer, NAN: none */
	/* per minute of the day (minute index m%NW_MINUTES): pings sent,
	 * lost, slow, the slowest answer (ms); the minute it is of */
	unsigned char m_sent[NW_MINUTES], m_lost[NW_MINUTES], m_slow[NW_MINUTES];
	float m_max[NW_MINUTES];
	/* the statistics of the summary period */
	long sent, lost;
	double rtt_min, rtt_max, rtt_sum;
	long outages, spikes;
} nw_target_t;

typedef struct nw_s {
	nw_target_t t[NW_TARGETS];
	int n;
	double rtt_warn;		/* ms: a slower answer is logged */
	long tick;			/* ticks so far */
	/* the energy meter */
	double em_last;			/* unix time of the last datagram, 0: none yet */
	char em_from[48];		/* its sender */
	double em_gap_since;		/* the start of a gap (the last datagram), 0: none */
	long em_datagrams, em_gaps;
	double em_gap_max;
	double em_ring[NW_RING];	/* age of the last datagram per tick */
	unsigned char em_gap_s[NW_MINUTES];	/* s of a gap in that minute */
	unsigned char em_has[NW_MINUTES];	/* the energy meter was heard of in that minute */
	long m_of[NW_MINUTES];		/* the minute (unix time / 60) each slot is of, 0: none */
	struct { double t; char line[200]; } ev[NW_EVENTS];	/* the warnings, ev[n_ev % NW_EVENTS] next */
	long n_ev;
	double started;
	char how[32];			/* the pings: "ICMP socket", "raw socket", "none: ..." */
	/* the incident: logging every tick until NW_AFTER s after the last sign */
	long incident_until;		/* tick, 0: none */
	long incidents;
	double summary_from;		/* unix time */
	void (*log)(void *priv, int warn, const char *line);
	void *priv;
} nw_t;

void nw_init(nw_t *w, double rtt_warn, void (*log)(void*, int, const char*), void *priv, double now);
int nw_add(nw_t *w, const char *name, const char *host);	/* -1: full or there */

/* a target reached by modbus instead of ICMP (by name, case ignored): -1
 * none; the modbus thread reports every read with nw_modbus_result (ms,
 * or NW_LOST); a tick without a report: lost (the thread is busy
 * reconnecting) */
int nw_set_modbus(nw_t *w, const char *name);
void nw_modbus_result(nw_t *w, const char *name, double ms, double now);
/* the result of a modbus target for this tick, and reset: no report in
 * this tick but one less than 2.5 s ago: NW_NONE (the reads drift against
 * the ticks), none for longer: NW_LOST */
double nw_modbus_take(nw_target_t *t, double now);

/* the slowness of a target by its name (case ignored): -1 none */
int nw_set_rtt_warn(nw_t *w, const char *name, double ms);

/* the energy meter: a datagram from addr at now */
void nw_emeter(nw_t *w, double now, const char *addr);

/* the end of a tick (now, unix time): rtt[i] of target i (ms, NW_LOST,
 * NW_NONE); logs the transitions, around an incident every tick */
void nw_tick(nw_t *w, double now, const double *rtt);

/* the summary since the last one, logged, and the statistics reset */
void nw_summary(nw_t *w, double now);

/* the status page: the history of the minutes from now - NW_MINUTES
 * minutes on; the state of a target: "up", "down", "never" (never
 * answered), "none" (not pinged: no address), "history" (only its
 * history: not in the configuration (any more)) */
const char *nw_state(const nw_target_t *t);

/* a minute as a letter, for the status page: '.' nothing (no ping, before
 * the start), 'o' all answered, 's' answered but slow, 'a' 1-2 lost, 'b'
 * 3-9, 'c' 10 or more, 'X' all; the energy meter: the seconds of a gap
 * the same way ('o' none); into buf (NW_MINUTES + 1), the oldest first,
 * the last letter the minute of now */
void nw_minutes(const nw_t *w, int target, double now, char *buf);

/* the history from the database (a restart): a minute (unix time of its
 * start) of the target name ("@emeter": the gap seconds in lost); a
 * target that isn't there yet is added (host: the name, no address; the
 * energy meter "emeter" gets its address when it sends) */
void nw_load_minute(nw_t *w, const char *name, long long minute, int sent, int lost, int slow, double max);
void nw_load_event(nw_t *w, double t, const char *line);

/* the sequence number of the ping of target i in tick, and the target of
 * a sequence number (the 16 bits wrap at a multiple of NW_TARGETS: before,
 * tick*NW_TARGETS + i wrapped at 65536, after 45 minutes the target of an
 * answer came out wrong and every answer was dropped) */
unsigned short nw_seq(long tick, int i);
int nw_seq_target(unsigned short seq);

/* the host of a URL ("https://h:443/x" -> "h") into buf */
const char *nw_url_host(const char *url, char *buf, size_t size);

#endif /* INCLUDE_DOMOCTOPUS_NETWATCH_H */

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

/* a ping of one tick: the round trip in ms, or NW_LOST, or NW_NONE (not
 * sent: no address) */
#define NW_LOST		-1.0
#define NW_NONE		-2.0

typedef struct nw_target_s {
	char name[32], host[128], addr[48];	/* addr: the IPv4 address, "" not resolved */
	int answered;			/* ever: a target that never answers (ICMP blocked) is
					   not an incident */
	int lost_row;			/* lost in a row */
	double down_since;		/* unix time, 0: up */
	long lost_down;			/* lost in this outage */
	double ring[NW_RING];		/* the last ticks, ring[tick % NW_RING] */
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
	/* the incident: logging every tick until NW_AFTER s after the last sign */
	long incident_until;		/* tick, 0: none */
	long incidents;
	double summary_from;		/* unix time */
	void (*log)(void *priv, int warn, const char *line);
	void *priv;
} nw_t;

void nw_init(nw_t *w, double rtt_warn, void (*log)(void*, int, const char*), void *priv, double now);
int nw_add(nw_t *w, const char *name, const char *host);	/* -1: full or there */

/* the energy meter: a datagram from addr at now */
void nw_emeter(nw_t *w, double now, const char *addr);

/* the end of a tick (now, unix time): rtt[i] of target i (ms, NW_LOST,
 * NW_NONE); logs the transitions, around an incident every tick */
void nw_tick(nw_t *w, double now, const double *rtt);

/* the summary since the last one, logged, and the statistics reset */
void nw_summary(nw_t *w, double now);

/* the host of a URL ("https://h:443/x" -> "h") into buf */
const char *nw_url_host(const char *url, char *buf, size_t size);

#endif /* INCLUDE_DOMOCTOPUS_NETWATCH_H */

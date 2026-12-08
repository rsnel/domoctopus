/* test_netwatch.c - the log of netwatch.c on a made-up night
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
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include "netwatch.h"

static int n_checks, n_failures;
#define CHECK(cond, ...) do { \
	n_checks++; \
	if (!(cond)) { n_failures++; printf("FAIL "); } else printf("ok   "); \
	printf(__VA_ARGS__); printf("\n"); \
} while (0)

static char logbuf[200000];
static int nlines, nwarn;
static void lg(void *priv, int warn, const char *line) {
	nlines++;
	nwarn += warn;
	strncat(logbuf, line, sizeof(logbuf) - strlen(logbuf) - 2);
	strcat(logbuf, "\n");
	if (getenv("SHOW")) printf("  %s%s\n", warn ? "warning:" : "", line);
}

static int has(const char *s) { return strstr(logbuf, s) != NULL; }
static int count(const char *s) {
	int n = 0;
	for (const char *p = logbuf; (p = strstr(p, s)); p++) n++;
	return n;
}

int main(void) {
	nw_t w;
	double t0 = 1796688000;	/* 2026-12-08 01:00 local */
	char b[64];

	nw_init(&w, 100, lg, NULL, t0);
	CHECK(!nw_add(&w, "meter", "192.0.2.10") && !nw_add(&w, "si60", "si60.example.org") &&
			!nw_add(&w, "blocked", "192.0.2.99") && nw_add(&w, "again", "192.0.2.10") == -1,
			"targets, no host twice");
	strcpy(w.t[0].addr, "192.0.2.10"); strcpy(w.t[1].addr, "192.0.2.20"); strcpy(w.t[2].addr, "192.0.2.99");

	// 120 s quiet: pings answer, the meter sends every second
	for (int s = 0; s < 120; s++) {
		nw_emeter(&w, t0 + s + 0.3, "192.0.2.10");
		nw_tick(&w, t0 + s + 0.9, (double[]){ 0.8, 1.2, NW_LOST });
	}
	CHECK(nwarn == 0 && count("answers,") == 2 && !has("incident"), "quiet: no incident, the blocked one doesn't count");

	// the meter stops for 17 s and the switch loses the pings to it for 5 s
	int before = nlines;
	for (int s = 120; s < 160; s++) {
		if (s < 130 || s >= 146) nw_emeter(&w, t0 + s + 0.3, "192.0.2.10");
		nw_tick(&w, t0 + s + 0.9, (double[]){ s >= 131 && s < 136 ? NW_LOST : 0.8, s == 140 ? 250 : 1.1, NW_LOST });
	}
	CHECK(count("net: incident 1 at") == 1 && count("net: incident 2") == 0, "one incident");
	CHECK(has("energy meter: no datagram since 01:02:09.300 (from 192.0.2.10)") &&
			has("energy meter: datagrams again at 01:02:26.300 (from 192.0.2.10), after 17.0 s without"),
			"the gap of the meter: when, from whom, how long");
	CHECK(has("meter (192.0.2.10) not answering since 01:02:11.900 (2 pings lost)") &&
			has("meter (192.0.2.10) answers again at 01:02:16.900, after 5.0 s without (5 pings lost)"),
			"the outage of the pings");
	CHECK(has("si60 (192.0.2.20) slow: 250.0 ms"), "a slow answer");
	CHECK(has("net 01:02:02.900: emeter 0.6s | meter 0.8 | si60 1.1 | blocked LOST"),
			"the seconds before it");
	CHECK(has("net 01:02:13.900: emeter 4.6s GAP | meter LOST | si60 1.1"), "every second during it");
	CHECK(has("net: incident 1 over") && !has("net 01:02:37.900"), "and 10 s after it, then quiet again");
	printf("      %d lines for the incident\n", nlines - before);

	// the history per minute and the events, for the status page
	long m = (long)((t0 + 120.9)/60);
	int mk = m%NW_MINUTES;
	CHECK(w.m_of[mk] == m && w.t[0].m_sent[mk] == 40 && w.t[0].m_lost[mk] == 5 && w.t[1].m_slow[mk] == 1 &&
			w.t[1].m_max[mk] == 250 && w.em_gap_s[mk] > 10 && w.t[2].m_lost[mk] == 40,
			"per minute: sent %d, lost %d, slow %d, gap %d s", w.t[0].m_sent[mk], w.t[0].m_lost[mk],
			w.t[1].m_slow[mk], w.em_gap_s[mk]);
	CHECK(w.n_ev == 4 && !strncmp(w.ev[0].line, "energy meter: no datagram", 25) &&
			!strcmp(nw_state(&w.t[0]), "up") && !strcmp(nw_state(&w.t[2]), "never") && w.t[1].last_rtt == 1.1,
			"the events (%ld) and the states", w.n_ev);
	{
		static char m0[NW_MINUTES + 1], me[NW_MINUTES + 1];
		nw_minutes(&w, 0, t0 + 159.9, m0);
		nw_minutes(&w, -1, t0 + 159.9, me);
		CHECK(!strcmp(m0 + NW_MINUTES - 4, ".oob") && !strcmp(me + NW_MINUTES - 3, "ooc") && m0[0] == '.',
				"the minutes as letters: [%s] [%s]", m0 + NW_MINUTES - 4, me + NW_MINUTES - 3);
	}
	nw_summary(&w, t0 + 600);
	CHECK(has("summary meter (192.0.2.10): 160 pings, 5 lost (3.12 %), rtt 0.8/0.8/0.8 ms (min/avg/max), 1 outages, 0 slow"),
			"the summary per target");
	CHECK(has("summary blocked (192.0.2.99): never answered (160 pings; ICMP blocked?)") &&
			has("energy meter 144 datagrams, 1 gaps (longest 17.0 s), 1 incidents"), "the summary: blocked, the meter");
	CHECK(!strcmp(nw_url_host("https://sb40.example.org:443/x", b, sizeof(b)), "sb40.example.org") &&
			!strcmp(nw_url_host("http://10.0.0.5", b, sizeof(b)), "10.0.0.5") &&
			!strcmp(nw_url_host("host", b, sizeof(b)), "host"), "the host of a URL");

	// a slow target: its own threshold
	{
		nw_t v;
		nw_init(&v, 100, lg, NULL, t0);
		nw_add(&v, "SB40", "192.0.2.40");
		strcpy(v.t[0].addr, "192.0.2.40");
		CHECK(!nw_set_rtt_warn(&v, "sb40", 1000) && nw_set_rtt_warn(&v, "nope", 5) == -1, "rtt_warn per target, case ignored");
		int before = count("slow:");
		nw_tick(&v, t0 + 1000.9, (double[]){ 600 });
		nw_tick(&v, t0 + 1001.9, (double[]){ 1500 });
		CHECK(count("slow:") == before + 1 && has("SB40 (192.0.2.40) slow: 1500.0 ms"), "only above its own threshold");
	}

	// a target reached by modbus: its reports, the drift, a silence
	{
		nw_t v;
		nw_init(&v, 100, lg, NULL, t0);
		nw_add(&v, "si60", "192.0.2.60");
		CHECK(!nw_set_modbus(&v, "SI60") && v.t[0].via_modbus && nw_set_modbus(&v, "x") == -1, "a modbus target");
		nw_modbus_result(&v, "si60", 35, t0 + 0.3);
		double a = nw_modbus_take(&v.t[0], t0 + 0.9);
		double b = nw_modbus_take(&v.t[0], t0 + 1.9);	/* no report: the read drifted */
		nw_modbus_result(&v, "si60", NW_LOST, t0 + 2.3);
		nw_modbus_result(&v, "si60", 20, t0 + 2.4);	/* a loss in the tick stays */
		double c = nw_modbus_take(&v.t[0], t0 + 2.9);
		double e = nw_modbus_take(&v.t[0], t0 + 5.0);	/* 2.6 s since the last answer */
		CHECK(a == 35 && b == NW_NONE && c == NW_LOST && e == NW_LOST, "the reports per tick: %g %g %g %g", a, b, c, e);
	}

	// the sequence numbers: every target found back, also after 45 minutes
	// (the 16 bits wrapped: from tick 2731 on every answer was dropped)
	int ok = 1, uniq = 1;
	for (long tick = 0; tick < 3*86400; tick++) for (int i = 0; i < NW_TARGETS; i++) {
		unsigned short s = nw_seq(tick, i);
		if (nw_seq_target(s) != i) ok = 0;
		if (tick && s == nw_seq(tick - 1, i)) uniq = 0;
	}
	CHECK(ok && uniq, "the sequence numbers: the target of every answer, 3 days long; not the one of a second ago");

	printf("test_netwatch: %d checks, %d failures\n", n_checks, n_failures);
	return n_failures != 0;
}

/* netwatch.c - watch the network (netwatch.h)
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
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <math.h>
#include "netwatch.h"

void nw_init(nw_t *w, double rtt_warn, void (*log)(void*, int, const char*), void *priv, double now) {
	memset(w, 0, sizeof(*w));
	w->rtt_warn = rtt_warn;
	w->log = log;
	w->priv = priv;
	w->summary_from = now;
	w->started = now;
	for (int k = 0; k < NW_RING; k++) w->em_ring[k] = NAN;
}

int nw_add(nw_t *w, const char *name, const char *host) {
	nw_target_t *t;

	if (w->n == NW_TARGETS || !host || !*host) return -1;
	for (int i = 0; i < w->n; i++) if (!strcmp(w->t[i].host, host)) return -1;
	t = &w->t[w->n++];
	snprintf(t->name, sizeof(t->name), "%s", name);
	snprintf(t->host, sizeof(t->host), "%s", host);
	for (int k = 0; k < NW_RING; k++) t->ring[k] = NW_NONE;
	t->rtt_min = INFINITY;
	t->last_rtt = NAN;
	return 0;
}

static void logf_(nw_t *w, int warn, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#include <stdarg.h>
static void logf_(nw_t *w, int warn, const char *fmt, ...) {
	char line[1024];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (w->log) w->log(w->priv, warn, line);
	if (warn && strncmp(line, "net: incident", 13)) {	/* the events of the status page */
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		w->ev[w->n_ev%NW_EVENTS].t = ts.tv_sec + ts.tv_nsec/1e9;
		snprintf(w->ev[w->n_ev%NW_EVENTS].line, sizeof(w->ev[0].line), "%.199s",
				!strncmp(line, "net: ", 5) ? line + 5 : line);
		w->n_ev++;
	}
}

/* local time with ms */
static const char *hms(double t, char *buf) {
	time_t s = (time_t)t;
	struct tm tm;
	int ms = (int)((t - s)*1000 + 0.5);

	if (ms > 999) ms = 999;
	localtime_r(&s, &tm);
	snprintf(buf, 48, "%02d:%02d:%02d.%03d", tm.tm_hour, tm.tm_min, tm.tm_sec, ms);
	return buf;
}

/* the line of a tick: the age of the last datagram of the energy meter and
 * every ping */
static void tick_line(nw_t *w, long tick, double t) {
	char line[1024], b[48];
	int k = tick%NW_RING, o;
	double em = w->em_ring[k];

	o = snprintf(line, sizeof(line), "net %s: emeter %s", hms(t, b), isnan(em) ? "-" : "");
	if (!isnan(em)) o += snprintf(line + o, sizeof(line) - o, "%.1fs%s", em, em > NW_GAP ? " GAP" : "");
	for (int i = 0; i < w->n && o < (int)sizeof(line); i++) {
		double r = w->t[i].ring[k];
		if (r == NW_NONE) continue;
		if (r == NW_LOST) o += snprintf(line + o, sizeof(line) - o, " | %s LOST", w->t[i].name);
		else o += snprintf(line + o, sizeof(line) - o, " | %s %.1f", w->t[i].name, r);
	}
	logf_(w, 0, "%s", line);
}

static double tick_time[NW_RING];

int nw_set_modbus(nw_t *w, const char *name) {
	for (int i = 0; i < w->n; i++) if (!strcasecmp(w->t[i].name, name)) {
		w->t[i].via_modbus = 1;
		w->t[i].mb_result = NW_NONE;
		return 0;
	}
	return -1;
}

void nw_modbus_result(nw_t *w, const char *name, double ms, double now) {
	for (int i = 0; i < w->n; i++) if (w->t[i].via_modbus && !strcasecmp(w->t[i].name, name)) {
		// a loss in the tick stays a loss
		if (w->t[i].mb_result != NW_LOST) w->t[i].mb_result = ms;
		if (ms >= 0) w->t[i].mb_when = now;
		return;
	}
}

double nw_modbus_take(nw_target_t *t, double now) {
	double r = t->mb_result;
	t->mb_result = NW_NONE;
	if (r != NW_NONE) return r;
	return t->mb_when && now - t->mb_when < 2.5 ? NW_NONE : NW_LOST;
}

int nw_set_rtt_warn(nw_t *w, const char *name, double ms) {
	for (int i = 0; i < w->n; i++) if (!strcasecmp(w->t[i].name, name)) {
		w->t[i].rtt_warn = ms;
		return 0;
	}
	return -1;
}

void nw_emeter(nw_t *w, double now, const char *addr) {
	char b[48];

	if (addr) snprintf(w->em_from, sizeof(w->em_from), "%s", addr);
	if (w->em_gap_since) {
		double gap = now - w->em_gap_since;
		logf_(w, 1, "net: energy meter: datagrams again at %s (from %s), after %.1f s without",
				hms(now, b), w->em_from, gap);
		if (gap > w->em_gap_max) w->em_gap_max = gap;
		w->em_gap_since = 0;
		if (w->incident_until < w->tick + NW_AFTER) w->incident_until = w->tick + NW_AFTER;
	}
	w->em_last = now;
	w->em_datagrams++;
}

void nw_tick(nw_t *w, double now, const double *rtt) {
	long tick = w->tick++;
	int k = tick%NW_RING, sign = 0;
	char b[48], c[48];

	long min = (long)(now/60);
	int mk = min%NW_MINUTES;

	tick_time[k] = now;
	w->em_ring[k] = w->em_last ? now - w->em_last : NAN;
	if (w->m_of[mk] != min) {	/* a new minute */
		w->m_of[mk] = min;
		w->em_gap_s[mk] = 0;
		w->em_has[mk] = 0;
		for (int i = 0; i < w->n; i++) {
			w->t[i].m_sent[mk] = w->t[i].m_lost[mk] = w->t[i].m_slow[mk] = 0;
			w->t[i].m_max[mk] = 0;
		}
	}
	if (w->em_last) w->em_has[mk] = 1;
	if (w->em_last && now - w->em_last > NW_GAP && w->em_gap_s[mk] < 255) w->em_gap_s[mk]++;
	for (int i = 0; i < w->n; i++) {
		nw_target_t *t = &w->t[i];
		double r = rtt[i];
		t->ring[k] = r;
		if (r == NW_NONE) continue;
		t->sent++;
		if (t->m_sent[mk] < 255) t->m_sent[mk]++;
		if (r < 0 && t->m_lost[mk] < 255) t->m_lost[mk]++;
		if (r >= 0) {
			t->last_rtt = r;
			if (r > t->m_max[mk]) t->m_max[mk] = r;
			double warn = t->rtt_warn > 0 ? t->rtt_warn : w->rtt_warn;
			if (r > warn && t->m_slow[mk] < 255) t->m_slow[mk]++;
			if (!t->answered) logf_(w, 0, "net: %s (%s) answers, %.1f ms", t->name, t->addr, r);
			t->answered = 1;
			if (r < t->rtt_min) t->rtt_min = r;
			if (r > t->rtt_max) t->rtt_max = r;
			t->rtt_sum += r;
			if (r > warn) {
				t->spikes++;
				logf_(w, 0, "net: %s (%s) slow: %.1f ms", t->name, t->addr, r);
				sign = 1;
			}
			if (t->down_since) {
				logf_(w, 1, "net: %s (%s) answers again at %s, after %.1f s without (%ld pings lost), %.1f ms",
						t->name, t->addr, hms(now, b), now - t->down_since, t->lost_down, r);
				t->down_since = 0;
				sign = 1;
			}
			t->lost_row = 0;
		} else {
			t->lost++;
			if (!t->answered) continue;	/* never answered: not an incident */
			if (!t->lost_row++) t->lost_down = 0;
			t->lost_down++;
			sign = 1;
			if (t->lost_row == NW_DOWN) {
				// since the first ping it lost
				double since = tick_time[(tick - NW_DOWN + 1 + NW_RING)%NW_RING];
				t->down_since = since;
				t->outages++;
				logf_(w, 1, "net: %s (%s) not answering since %s (%d pings lost)", t->name, t->addr,
						hms(since, b), NW_DOWN);
			}
		}
	}
	if (w->em_last && now - w->em_last > NW_GAP) {
		if (!w->em_gap_since) {
			w->em_gap_since = w->em_last;
			w->em_gaps++;
			logf_(w, 1, "net: energy meter: no datagram since %s (from %s), now %s", hms(w->em_last, b),
					w->em_from, hms(now, c));
		}
		sign = 1;
	}
	if (sign) {
		if (w->incident_until < tick) {
			// a new one: what came before it
			w->incidents++;
			logf_(w, 1, "net: incident %ld at %s; the %d s before it, then every second until %d s after it:",
					w->incidents, hms(now, b), NW_BEFORE, NW_AFTER);
			for (long p = tick - NW_BEFORE; p < tick; p++) if (p >= 0) tick_line(w, p, tick_time[p%NW_RING]);
		}
		w->incident_until = tick + NW_AFTER;
	}
	if (tick <= w->incident_until && w->incidents) {
		tick_line(w, tick, now);
		if (tick == w->incident_until) logf_(w, 0, "net: incident %ld over", w->incidents);
	}
}

void nw_summary(nw_t *w, double now) {
	char b[48], c[48];

	logf_(w, 0, "net: summary %s - %s: energy meter %ld datagrams, %ld gaps (longest %.1f s), %ld incidents since the start",
			hms(w->summary_from, b), hms(now, c), w->em_datagrams, w->em_gaps, w->em_gap_max, w->incidents);
	for (int i = 0; i < w->n; i++) {
		nw_target_t *t = &w->t[i];
		long ok = t->sent - t->lost;
		if (!t->sent) logf_(w, 0, "net: summary %s (%s): not pinged%s", t->name, t->host,
				t->addr[0] ? "" : " (no address)");
		else if (!t->answered) logf_(w, 0, "net: summary %s (%s): never answered (%ld pings; ICMP blocked?)",
				t->name, t->addr, t->sent);
		else logf_(w, 0, "net: summary %s (%s): %ld pings, %ld lost (%.2f %%), rtt %.1f/%.1f/%.1f ms "
				"(min/avg/max), %ld outages, %ld slow", t->name, t->addr, t->sent, t->lost,
				100.0*t->lost/t->sent, ok ? t->rtt_min : 0, ok ? t->rtt_sum/ok : 0, t->rtt_max, t->outages,
				t->spikes);
		t->sent = t->lost = t->outages = t->spikes = 0;
		t->rtt_min = INFINITY;
		t->rtt_max = t->rtt_sum = 0;
	}
	w->em_datagrams = w->em_gaps = 0;
	w->em_gap_max = 0;
	w->summary_from = now;
}

const char *nw_state(const nw_target_t *t) {
	if (t->history) return "history";
	if (!t->addr[0]) return "none";
	if (t->down_since) return "down";
	if (!t->answered) return t->sent ? "never" : "none";
	return "up";
}

static char nw_letter(int sent, int lost, int slow) {
	if (!sent) return '.';
	if (lost >= sent) return 'X';
	if (lost >= 10) return 'c';
	if (lost >= 3) return 'b';
	if (lost) return 'a';
	return slow ? 's' : 'o';
}

void nw_minutes(const nw_t *w, int target, double now, char *buf) {
	long m1 = (long)(now/60);

	for (int k = 0; k < NW_MINUTES; k++) {
		long m = m1 - NW_MINUTES + 1 + k;
		int mk = m%NW_MINUTES;
		if (w->m_of[mk] != m) buf[k] = '.';
		else if (target < 0) buf[k] = !w->em_has[mk] ? '.' : nw_letter(60, w->em_gap_s[mk], 0);
		else buf[k] = nw_letter(w->t[target].m_sent[mk], w->t[target].m_lost[mk], w->t[target].m_slow[mk]);
	}
	buf[NW_MINUTES] = '\0';
}

void nw_load_minute(nw_t *w, const char *name, long long minute, int sent, int lost, int slow, double max) {
	long m = minute/60;
	int mk = m%NW_MINUTES, i;

	if (w->m_of[mk] != m) {
		w->m_of[mk] = m;
		w->em_gap_s[mk] = w->em_has[mk] = 0;
		for (int k = 0; k < w->n; k++) {
			w->t[k].m_sent[mk] = w->t[k].m_lost[mk] = w->t[k].m_slow[mk] = 0;
			w->t[k].m_max[mk] = 0;
		}
	}
	if (!strcmp(name, "@emeter")) {
		w->em_has[mk] = 1;
		w->em_gap_s[mk] = lost > 255 ? 255 : lost;
		return;
	}
	for (i = 0; i < w->n && strcmp(w->t[i].name, name); i++);
	if (i == w->n) {
		if (nw_add(w, name, name)) return;
		w->t[i].history = 1;
	}
	w->t[i].m_sent[mk] = sent > 255 ? 255 : sent;
	w->t[i].m_lost[mk] = lost > 255 ? 255 : lost;
	w->t[i].m_slow[mk] = slow > 255 ? 255 : slow;
	w->t[i].m_max[mk] = max;
}

void nw_load_event(nw_t *w, double t, const char *line) {
	w->ev[w->n_ev%NW_EVENTS].t = t;
	snprintf(w->ev[w->n_ev%NW_EVENTS].line, sizeof(w->ev[0].line), "%s", line);
	w->n_ev++;
}

#define NW_SEQ_TICKS	(65536/NW_TARGETS)

unsigned short nw_seq(long tick, int i) {
	return (unsigned short)((tick%NW_SEQ_TICKS)*NW_TARGETS + i);
}

int nw_seq_target(unsigned short seq) {
	return seq%NW_TARGETS;
}

const char *nw_url_host(const char *url, char *buf, size_t size) {
	const char *p = strstr(url, "://"), *e;

	p = p ? p + 3 : url;
	if (*p == '[') {	/* IPv6: not pinged */
		buf[0] = 0;
		return buf;
	}
	for (e = p; *e && *e != ':' && *e != '/'; e++);
	snprintf(buf, size, "%.*s", (int)(e - p), p);
	return buf;
}

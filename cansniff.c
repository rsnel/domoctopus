/* cansniff.c - look at CAN frames published on MQTT (canbus/<id>)
 *
 * Copyright (C) 2026 Rik Snel <rik@snel.it>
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

/* frames arrive as
 *
 *   canbus/031 {"data":"04241FEAC102E301","dlc":8,"extended":false,"rtr":false}
 *
 * from MQTT, or from a file with lines as printed by
 *
 *   mosquitto_sub -v -t 'canbus/#'                       (no time)
 *   mosquitto_sub -F '%U %t %p' -t 'canbus/#'            (with time)
 *
 * by default a frame is printed when its data differs from the previous
 * frame with the same id, with the bytes that changed between [ ] and
 * what candecode.c knows about it; SDO frames are always printed, the
 * text on 0x561 as whole lines */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include <signal.h>
#include <unistd.h>
#include <getopt.h>
#include <mosquitto.h>
#include <jansson.h>
#include "verbose.h"
#include "candecode.h"

#define MAX_IDS		4096	/* standard ids and extended ids together */
#define MAX_DISTINCT	256	/* distinct data values counted per id */
#define MAX_FIND	16
#define MAX_FILTER	64


/* everything we know about one id */
typedef struct canid_s {
	uint32_t id;
	int extended;
	long count;
	int dlc;
	uint8_t data[8];
	double first, last;	/* s since the first frame */
	uint8_t changed;	/* bit per byte that ever changed */
	int no_distinct;	/* MAX_DISTINCT + 1: more */
	uint64_t distinct[MAX_DISTINCT];
	uint8_t found;		/* bit per -f value found in the last frame */
	can_info_t info;
	char text[512];		/* CAN_TEXT: the line so far */
	size_t text_len;
	char last_line[512];
} canid_t;

static struct {
	canid_t ids[MAX_IDS];
	int no_ids;

	/* options */
	int all, quiet, words, raw, summary_interval;
	long long find[MAX_FIND];
	int no_find;
	uint32_t include[MAX_FILTER], exclude[MAX_FILTER];
	int no_include, no_exclude;

	int untimed;		/* -r: lines without time, no rates */
	double t0;		/* time of the first frame, -1 = none yet */
	double last_summary;
	long frames, bad;
} s = { .t0 = -1 };

static volatile sig_atomic_t keep_running = 1;

static void on_signal(int sig) {
	keep_running = 0;
}

static double now_s(void) {
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	return ts.tv_sec + ts.tv_nsec*1e-9;
}

static canid_t *find_id(uint32_t id, int extended) {
	for (int i = 0; i < s.no_ids; i++)
		if (s.ids[i].id == id && s.ids[i].extended == extended)
			return &s.ids[i];

	if (s.no_ids == MAX_IDS) return NULL;

	// keep them sorted, for the summary
	int pos = s.no_ids;
	while (pos > 0 && (s.ids[pos-1].extended > extended ||
				(s.ids[pos-1].extended == extended && s.ids[pos-1].id > id))) pos--;
	memmove(&s.ids[pos + 1], &s.ids[pos], (s.no_ids - pos)*sizeof(*s.ids));
	s.no_ids++;

	canid_t *c = &s.ids[pos];
	memset(c, 0, sizeof(*c));
	c->id = id;
	c->extended = extended;
	return c;
}

static int in_list(const uint32_t *list, int n, uint32_t id) {
	for (int i = 0; i < n; i++) if (list[i] == id) return 1;
	return 0;
}

static const char *id_str(uint32_t id, int extended) {
	static char buf[16];

	snprintf(buf, sizeof(buf), extended ? "%08X" : "%03X", id);
	return buf;
}

/* the data as hex bytes, bytes in mask between [ ] */
static void print_data(const uint8_t *data, int dlc, uint8_t mask) {
	for (int i = 0; i < 8; i++) {
		if (i >= dlc) printf("    ");
		else if (mask & 1<<i) printf("[%02X]", data[i]);
		else printf(" %02X ", data[i]);
	}
}

/* -w: the data as little endian 16 bit signed words */
static void print_words(const uint8_t *data, int dlc) {
	printf(" |");
	for (int i = 0; i + 1 < dlc; i += 2)
		printf(" %6d", (int16_t)(data[i] | data[i + 1]<<8));
}

/* -f: look for v as 8, 16 and 32 bit, little and big endian, signed and
 * unsigned; report each place once, when it appears */
static void find_values(canid_t *c, const frame_t *f, double t) {
	static const struct { int size, big; const char *name; } enc[] = {
		{ 1, 0, "8" }, { 2, 0, "16le" }, { 2, 1, "16be" },
		{ 4, 0, "32le" }, { 4, 1, "32be" }
	};
	uint8_t found = 0;

	for (int k = 0; k < s.no_find; k++) {
		long long v = s.find[k];
		char where[256] = "";
		int len = 0;

		for (size_t e = 0; e < sizeof(enc)/sizeof(*enc); e++) {
			int size = enc[e].size;
			uint64_t mask = size == 4 ? 0xFFFFFFFFULL : (1ULL<<8*size) - 1;
			long long min = -(1LL<<(8*size - 1)), max = (1LL<<8*size) - 1;

			if (v < min || v > max) continue;
			uint64_t want = (uint64_t)v & mask;

			for (int off = 0; off + size <= f->dlc; off++) {
				uint64_t got = 0;
				for (int b = 0; b < size; b++)
					got |= (uint64_t)f->data[off + b] <<
						8*(enc[e].big ? size - 1 - b : b);
				if (got == want)
					len += snprintf(where + len, sizeof(where) - len,
							"%s byte %d as %s", len ? "," : "",
							off, enc[e].name);
			}
		}

		if (!*where) continue;
		found |= 1<<k;
		if (c->found & 1<<k) continue;	// already reported

		printf("%10.3f %-5s %-8s found %lld at%s:", t, c->info.sender,
				id_str(f->id, f->extended), v, where);
		print_data(f->data, f->dlc, 0);
		printf("\n");
	}

	c->found = found;
}

static void add_distinct(canid_t *c, const frame_t *f) {
	uint64_t v = 0;

	if (c->no_distinct > MAX_DISTINCT) return;
	for (int i = 0; i < f->dlc; i++) v |= (uint64_t)f->data[i] << 8*i;
	for (int i = 0; i < c->no_distinct; i++) if (c->distinct[i] == v) return;
	if (c->no_distinct == MAX_DISTINCT) c->no_distinct++;
	else c->distinct[c->no_distinct++] = v;
}

static void summary(void) {
	char dec[256];

	printf("\n%-5s %-8s %8s %8s %3s  %-32s %-16s %8s  %s\n", "who", "id", "frames", "Hz",
			"dlc", "last data", "changing bytes", "distinct", "decoded");
	for (int i = 0; i < s.no_ids; i++) {
		canid_t *c = &s.ids[i];
		double span = c->last - c->first;
		char mask[17] = "";
		frame_t f = { .id = c->id, .extended = c->extended, .dlc = c->dlc };

		for (int b = 0; b < 8; b++)
			strcat(mask, b >= c->dlc ? "  " : c->changed & 1<<b ? "XX" : "..");
		memcpy(f.data, c->data, sizeof(f.data));

		printf("%-5s %-8s %8ld ", c->info.sender, id_str(c->id, c->extended), c->count);
		if (c->count > 1 && span > 0 && !s.untimed) printf("%8.2f ", (c->count - 1)/span);
		else printf("%8s ", "-");
		printf("%3d  ", c->dlc);
		print_data(c->data, c->dlc, 0);
		printf(" %-16s ", mask);
		if (c->no_distinct > MAX_DISTINCT) printf("%8s", ">256");
		else printf("%8d", c->no_distinct);
		if (*c->info.name) printf("  %s", c->info.name);
		if (s.raw);
		else if (c->info.flags & CAN_TEXT) printf(", last line: %s", c->last_line);
		else if (*can_decode(&f, dec, sizeof(dec)))
			printf("%s%s", *c->info.name ? ": " : "  ", dec);
		printf("\n");
	}
	printf("%ld frames, %d ids%s\n\n", s.frames, s.no_ids,
			s.untimed ? " (no times in the input, no rates)" : "");
	if (s.bad) printf("%ld messages not understood\n\n", s.bad);
	fflush(stdout);
}

/* " [text]" for an event line ("Evt(kommend): 10427 ..."), else "" */
static const char *event_note(const char *line) {
	static char note[128];
	const char *p = strstr(line, "Evt(");
	const char *text;
	unsigned code;

	if (!p || !(p = strstr(p, "): ")) || sscanf(p + 3, "%u", &code) != 1 ||
			!(text = can_event_text(code))) return "";
	snprintf(note, sizeof(note), " [%s]", text);
	return note;
}

/* CAN_TEXT: collect the characters, print whole lines */
static void text(canid_t *c, const frame_t *f, double t) {
	for (int i = 0; i < f->dlc && f->data[i]; i++) {
		int ch = f->data[i];

		if (ch == '\r') continue;
		if (ch != '\n' && c->text_len + 1 < sizeof(c->text)) {
			c->text[c->text_len++] = isprint(ch) ? ch : '.';
			continue;
		}
		c->text[c->text_len] = '\0';
		strcpy(c->last_line, c->text);
		if (!s.quiet) printf("%10.3f %-5s %-8s text: %s%s\n", t, c->info.sender,
				id_str(f->id, f->extended), c->text, event_note(c->text));
		c->text_len = 0;
		if (ch != '\n') c->text[c->text_len++] = ch;	// line too long
	}
}

static void frame(const frame_t *f, double when) {
	canid_t *c;
	uint8_t mask = 0;
	double t;

	if (s.no_include && !in_list(s.include, s.no_include, f->id)) return;
	if (in_list(s.exclude, s.no_exclude, f->id)) return;

	if (s.t0 < 0) s.t0 = s.last_summary = when;
	t = when - s.t0;
	s.frames++;

	if (!(c = find_id(f->id, f->extended))) {
		WARNING("more than %d ids, ignoring %s", MAX_IDS, id_str(f->id, f->extended));
		return;
	}

	if (c->count) {
		for (int i = 0; i < 8; i++)
			if (i < f->dlc && (i >= c->dlc || c->data[i] != f->data[i]))
				mask |= 1<<i;
		c->changed |= mask;
	} else {
		c->first = t;
		can_info(f, &c->info);
	}

	if (!s.raw && c->info.flags & CAN_TEXT && !f->rtr) text(c, f, t);

	// print new ids and changes (-a: everything), events always, text
	// frames only with -a or -n
	if (!s.quiet && (s.all || ((!c->count || mask || f->dlc != c->dlc ||
				c->info.flags & CAN_EVENT) &&
				(s.raw || !(c->info.flags & CAN_TEXT))))) {
		char dec[256];

		printf("%10.3f %-5s %-8s ", t, c->info.sender, id_str(f->id, f->extended));
		if (c->count) printf("%+8.3f ", t - c->last);
		else printf("%8s ", "new");
		if (f->rtr) printf("RTR dlc %d", f->dlc);
		else print_data(f->data, f->dlc, mask);
		if (s.words && !f->rtr) print_words(f->data, f->dlc);
		if (!s.raw) {
			if (*c->info.name) printf("  %s", c->info.name);
			if (*can_decode(f, dec, sizeof(dec)))
				printf("%s%s", *c->info.name ? ": " : "  ", dec);
		}
		printf("\n");
	}

	if (s.no_find) find_values(c, f, t);

	c->count++;
	c->dlc = f->dlc;
	memcpy(c->data, f->data, sizeof(c->data));
	c->last = t;
	add_distinct(c, f);

	if (s.summary_interval && t - (s.last_summary - s.t0) >= s.summary_interval) {
		s.last_summary = when;
		summary();
	}
}

static int hexval(int c) {
	if (c >= '0' && c <= '9') return c - '0';
	c = toupper(c);
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

/* topic canbus/<hex id>, payload {"data": "<hex>", "dlc": n, "extended":
 * bool, "rtr": bool}; returns 0 on success */
static int parse(const char *topic, const char *payload, size_t len, frame_t *f) {
	const char *slash = strrchr(topic, '/'), *hex = NULL;
	json_t *j;
	json_error_t err;
	char *end;
	int ret = -1;

	memset(f, 0, sizeof(*f));
	if (!slash || !slash[1]) return -1;
	f->id = strtoul(slash + 1, &end, 16);
	if (*end) return -1;

	if (!(j = json_loadb(payload, len, 0, &err))) return -1;
	if (json_unpack_ex(j, &err, 0, "{s: s, s: i, s?: b, s?: b}",
				"data", &hex, "dlc", &f->dlc,
				"extended", &f->extended, "rtr", &f->rtr)) goto out;
	if (f->dlc < 0 || f->dlc > 8) goto out;
	if (!f->rtr) {
		if ((int)strlen(hex) != 2*f->dlc) goto out;
		for (int i = 0; i < f->dlc; i++) {
			int hi = hexval(hex[2*i]), lo = hexval(hex[2*i + 1]);
			if (hi < 0 || lo < 0) goto out;
			f->data[i] = hi<<4 | lo;
		}
	}
	if (f->id > (f->extended ? 0x1FFFFFFFU : 0x7FFU)) goto out;
	ret = 0;
out:
	json_decref(j);
	return ret;
}

static void message(const char *topic, const char *payload, size_t len, double when) {
	frame_t f;

	if (parse(topic, payload, len, &f)) {
		if (!s.bad++) WARNING("not a CAN frame: %s %.*s", topic, (int)len, payload);
		return;
	}
	frame(&f, when);
}

static void on_message(struct mosquitto *m, void *priv, const struct mosquitto_message *msg) {
	message(msg->topic, msg->payload, msg->payloadlen, now_s());
}

static void on_connect(struct mosquitto *m, void *priv, int rc) {
	const char *topic = priv;
	int ret;

	if (rc) {
		WARNING("connecting to the MQTT broker failed (%d)", rc);
		return;
	}
	VERBOSE("connected, subscribing to %s", topic);
	if ((ret = mosquitto_subscribe(m, NULL, topic, 0)))
		WARNING("mosquitto_subscribe: %s", mosquitto_strerror(ret));
}

/* lines "[<unix time>] <topic> <payload>" */
static void read_file(FILE *fp) {
	char *line = NULL, *p, *topic, *end;
	size_t size = 0;
	ssize_t len;
	double when;

	while (keep_running && (len = getline(&line, &size, fp)) >= 0) {
		while (len && isspace((unsigned char)line[len - 1])) line[--len] = '\0';
		p = line;
		while (isspace((unsigned char)*p)) p++;
		if (!*p) continue;

		when = strtod(p, &end);
		if (end != p && isspace((unsigned char)*end)) p = end;
		else {
			when = now_s();
			s.untimed = 1;
		}
		while (isspace((unsigned char)*p)) p++;

		topic = p;
		while (*p && !isspace((unsigned char)*p)) p++;
		if (*p) *p++ = '\0';
		while (isspace((unsigned char)*p)) p++;

		message(topic, p, strlen(p), when);
	}
	free(line);
}

static void read_mqtt(const char *host, int port, const char *topic) {
	struct mosquitto *m;
	int ret;

	mosquitto_lib_init();
	if (!(m = mosquitto_new(NULL, true, (void*)topic)))
		FATAL("mosquitto_new: %s", strerror(errno));
	mosquitto_message_callback_set(m, on_message);
	mosquitto_connect_callback_set(m, on_connect);

	if ((ret = mosquitto_connect(m, host, port, 60)))
		WARNING("connecting to %s:%d: %s, retrying", host, port, mosquitto_strerror(ret));

	while (keep_running) {
		if ((ret = mosquitto_loop(m, 200, 1))) {
			if (!keep_running) break;
			sleep(1);
			mosquitto_reconnect(m);
		}
		// summaries also when the bus is quiet
		if (s.summary_interval && s.t0 >= 0 &&
				now_s() - s.last_summary >= s.summary_interval) {
			s.last_summary = now_s();
			summary();
		}
	}

	mosquitto_disconnect(m);
	mosquitto_destroy(m);
	mosquitto_lib_cleanup();
}

static int parse_ids(const char *arg, uint32_t *list, int *n) {
	char *copy = strdup(arg), *tok, *save, *end;

	for (tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
		if (*n == MAX_FILTER) break;
		list[(*n)++] = strtoul(tok, &end, 16);
		if (*end || end == tok) {
			free(copy);
			return -1;
		}
	}
	free(copy);
	return 0;
}

static void usage(const char *argv0) {
	fprintf(stderr, "usage: %s [options]\n"
			"  -h host    MQTT broker (default localhost)\n"
			"  -p port    MQTT port (default 1883)\n"
			"  -t topic   topic to subscribe to (default canbus/#)\n"
			"  -r file    read frames from a file instead of MQTT, - for stdin, lines\n"
			"             as printed by mosquitto_sub -v or -F '%%U %%t %%p'\n"
			"  -a         print every frame (default: new ids and changed data)\n"
			"  -q         don't print frames, only the summary\n"
			"  -w         also show the data as little endian 16 bit signed words\n"
			"  -n         no decoding (and the text frames as frames)\n"
			"  -f value   report where value appears (8/16/32 bit, le/be), more -f allowed\n"
			"  -i ids     only these ids (hex, comma separated)\n"
			"  -x ids     not these ids (hex, comma separated)\n"
			"  -s secs    print a summary every secs seconds (always at the end)\n"
			"  -v         verbose\n", argv0);
	exit(1);
}

int main(int argc, char *argv[]) {
	const char *host = "localhost", *topic = "canbus/#", *file = NULL;
	int port = 1883, opt;
	char *end;

	verbose_init(argv[0]);
	verbose = 0;

	while ((opt = getopt(argc, argv, "h:p:t:r:aqwnf:i:x:s:v")) != -1) {
		switch (opt) {
			case 'h': host = optarg; break;
			case 'p': port = atoi(optarg); break;
			case 't': topic = optarg; break;
			case 'r': file = optarg; break;
			case 'a': s.all = 1; break;
			case 'q': s.quiet = 1; break;
			case 'w': s.words = 1; break;
			case 'n': s.raw = 1; break;
			case 'f':
				if (s.no_find == MAX_FIND) FATAL("at most %d values with -f", MAX_FIND);
				s.find[s.no_find++] = strtoll(optarg, &end, 0);
				if (*end || end == optarg) FATAL("-f %s: not a number", optarg);
				break;
			case 'i':
				if (parse_ids(optarg, s.include, &s.no_include))
					FATAL("-i %s: hex ids, comma separated", optarg);
				break;
			case 'x':
				if (parse_ids(optarg, s.exclude, &s.no_exclude))
					FATAL("-x %s: hex ids, comma separated", optarg);
				break;
			case 's': s.summary_interval = atoi(optarg); break;
			case 'v': verbose = 1; break;
			default: usage(argv[0]);
		}
	}
	if (optind != argc) usage(argv[0]);

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	setvbuf(stdout, NULL, _IOLBF, 0);

	if (file) {
		FILE *fp = strcmp(file, "-") ? fopen(file, "r") : stdin;
		if (!fp) FATAL("%s: %s", file, strerror(errno));
		read_file(fp);
		if (fp != stdin) fclose(fp);
	} else read_mqtt(host, port, topic);

	summary();

	return 0;
}

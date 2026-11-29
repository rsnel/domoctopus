/* fuse_sim.c - try the model of fuse.c: its trip curve, or a scenario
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
#include <unistd.h>
#include "fuse.h"

static void usage(const char *argv0) {
	fprintf(stderr, "usage: %s [options] [file]\n"
			"  -c         print the trip curve (cold and hot) and exit\n"
			"  -n <A>     rated current, default 25\n"
			"  -a <°C>    ambient temperature, default 30\n"
			"  -i <A>     start as after carrying this current long, default 0 (cold)\n"
			"  -m <frac>  margin for the limits, default 0.8\n"
			"  -T         the file has \"<time> <current>\" (absolute, e.g. unix\n"
			"             seconds; the current holds until the next line) instead\n"
			"             of \"<seconds> <current>\" (a duration per line)\n"
			"  -s <s>     print every s seconds of simulated time, default 0: per line\n"
			"input: lines with two numbers, # starts a comment; output: time,\n"
			"current, load (%% of the trip heat), time to trip at that current,\n"
			"and the largest current for the next 60 s, 5 min and 1 h\n", argv0);
	exit(1);
}

static void fmt_time(char *buf, size_t size, double t) {
	if (t < 0) snprintf(buf, size, "never");
	else if (t == 0) snprintf(buf, size, "at once");
	else if (t < 120) snprintf(buf, size, "%.1f s", t);
	else if (t < 7200) snprintf(buf, size, "%.1f min", t/60);
	else snprintf(buf, size, "%.1f h", t/3600);
}

static void curve(const fuse_params_t *p) {
	static const double m[] = { 1.0, 1.13, 1.2, 1.25, 1.3, 1.4, 1.45, 1.6, 1.8,
		2.0, 2.55, 3.0, 4.0, 5.0, 10.0 };
	fuse_t f;

	printf("rated %g A, ambient %g °C; trip time from cold and after carrying In long (hot)\n\n",
			p->in, p->ambient);
	printf("%6s %8s %12s %12s\n", "I/In", "I (A)", "cold", "hot");
	for (size_t k = 0; k < sizeof(m)/sizeof(*m); k++) {
		char cold[32], hot[32];
		fuse_init(&f, p, 0);
		fmt_time(cold, sizeof(cold), fuse_time_to_trip(&f, m[k]*p->in));
		fuse_init(&f, p, p->in);
		fmt_time(hot, sizeof(hot), fuse_time_to_trip(&f, m[k]*p->in));
		printf("%6.2f %8.1f %12s %12s\n", m[k], m[k]*p->in, cold, hot);
	}
}

static void line(const fuse_t *f, double t, double i, double margin) {
	char ttt[32];

	fmt_time(ttt, sizeof(ttt), fuse_time_to_trip(f, i));
	printf("%10.1f %7.2f %6.1f %12s %7.2f %7.2f %7.2f%s\n", t, i, 100*fuse_load(f), ttt,
			fuse_max_current(f, 60, margin), fuse_max_current(f, 300, margin),
			fuse_max_current(f, 3600, margin),
			f->tripped == 1 ? "  TRIPPED (thermal)" : f->tripped == 2 ? "  TRIPPED (magnetic)" : "");
}

int main(int argc, char *argv[]) {
	fuse_params_t p;
	fuse_t f;
	double in = 25, ambient = 30, initial = 0, margin = 0.8, every = 0;
	int opt, show_curve = 0, absolute = 0;
	FILE *in_f = stdin;
	char buf[256];

	while ((opt = getopt(argc, argv, "cn:a:i:m:Ts:h")) != -1) switch (opt) {
		case 'c': show_curve = 1; break;
		case 'n': in = atof(optarg); break;
		case 'a': ambient = atof(optarg); break;
		case 'i': initial = atof(optarg); break;
		case 'm': margin = atof(optarg); break;
		case 'T': absolute = 1; break;
		case 's': every = atof(optarg); break;
		default: usage(argv[0]);
	}
	if (in <= 0 || margin <= 0 || margin > 1 || every < 0) usage(argv[0]);

	fuse_params_default(&p, in);
	p.ambient = ambient;
	if (show_curve) {
		curve(&p);
		return 0;
	}

	if (optind < argc && !(in_f = fopen(argv[optind], "r"))) {
		perror(argv[optind]);
		return 1;
	}

	fuse_init(&f, &p, initial);
	printf("%10s %7s %6s %12s %7s %7s %7s\n", "time (s)", "I (A)", "load%", "trips in",
			"max 60s", "max 5m", "max 1h");

	double t = 0, t0 = 0, prev_time = 0, prev_i = 0, next_print = 0;
	int have_prev = 0, lineno = 0;
	while (fgets(buf, sizeof(buf), in_f)) {
		double a, b;
		char *hash = strchr(buf, '#');

		lineno++;
		if (hash) *hash = '\0';
		if (sscanf(buf, "%lf %lf", &a, &b) != 2) {
			if (strspn(buf, " \t\r\n") != strlen(buf))
				fprintf(stderr, "line %d: expected two numbers\n", lineno);
			continue;
		}

		// the current of the previous line held until now (-T), or
		// this current for a seconds
		double dur, cur;
		if (absolute) {
			if (!have_prev) { t0 = prev_time = a; prev_i = b; have_prev = 1; continue; }
			dur = a - prev_time; cur = prev_i;
			prev_time = a; prev_i = b;
		} else {
			dur = a; cur = b;
		}
		if (dur < 0) {
			fprintf(stderr, "line %d: time goes back\n", lineno);
			continue;
		}

		// in steps of 1 s, so a trip in the middle is seen
		while (dur > 0 && !f.tripped) {
			double dt = dur < 1 ? dur : 1;
			fuse_step(&f, cur, dt);
			t += dt;
			dur -= dt;
			if (every > 0 && t >= next_print) {
				line(&f, t, cur, margin);
				next_print += every;
			}
		}
		if (every == 0 || f.tripped) line(&f, absolute ? t0 + t : t, cur, margin);
		if (f.tripped) break;
	}

	return f.tripped ? 2 : 0;
}

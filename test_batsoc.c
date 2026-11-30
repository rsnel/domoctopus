/* test_batsoc.c - batsoc.c against batsoc.php: test_batsoc.ref has the
 * rows of a simulated battery (charges to full, rests in the knees,
 * current steps, a frozen meter, gaps, a counter reset, a row twice) and
 * on some rows the state that batsoc.php computed after it; the port must
 * give exactly the same numbers
 *
 * Copyright (C) 2026  Rik Snel <rik@snel.it>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "batsoc.h"

static int checks, failures;

#define CHECK(cond, ...) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
		printf(__VA_ARGS__); \
		printf("\n"); \
	} \
} while (0)

static void test_ref(const char *file) {
	bs_consts_t c;
	bs_state_t st;
	bs_row_t r;
	bs_output_t o;
	char line[512];
	int n = 0, compared = 0, seen = 0;
	FILE *f = fopen(file, "r");

	CHECK(f, "can't open %s", file);
	if (!f) return;
	bs_consts_default(&c);
	bs_state_new(&st);
	while (fgets(line, sizeof(line), f)) {
		double want[10], got[10];
		int flags, k;
		char *eq;

		if (line[0] == '#') continue;
		if (sscanf(line, "%lf,%lf,%lf,%lf,%lf", &r.ts, &r.v, &r.i, &r.ahin, &r.ahout) != 5) {
			CHECK(0, "bad line %s", line);
			break;
		}
		bs_step(&st, &c, &r, &o);
		n++;
		seen |= o.flags;
		if (!(eq = strchr(line, '='))) continue;
		if (sscanf(eq + 1, "%lf %lf %lf %lf %lf %lf %lf %lf %lf %lf %d", want, want + 1,
					want + 2, want + 3, want + 4, want + 5, want + 6, want + 7,
					want + 8, want + 9, &flags) != 11) {
			CHECK(0, "bad output %s", eq);
			break;
		}
		got[0] = st.soc; got[1] = st.var; got[2] = st.h; got[3] = st.v1 + st.v2;
		got[4] = c.cap_ah; got[5] = c.eta_chg; got[6] = c.i_drain; got[7] = c.r0;
		got[8] = st.n_learn; got[9] = o.v_model;
		for (k = 0; k < 10; k++) if (got[k] != want[k]) break;
		CHECK(k == 10 && flags == o.flags, "row %d: field %d %.17g != %.17g, flags %d != %d",
				n, k, k < 10 ? got[k] : 0, k < 10 ? want[k] : 0, o.flags, flags);
		compared++;
	}
	fclose(f);
	CHECK(n > 3000 && compared > 150, "%d rows, %d compared", n, compared);
	CHECK(seen == 0xff, "every flag seen: %02x", seen);
}

static void name_value(const char *name, double value, void *priv) {
	bs_consts_t *c = priv;
	CHECK(!bs_consts_set(c, name, value), "%s", name);
}

static int state_n;
static void count_state(const char *name, double value, void *priv) {
	state_n++;
	if (!strcmp(name, "p22")) CHECK(value == 3600.0, "p22 %g", value);
}

static void test_names(void) {
	bs_consts_t c, d;
	bs_state_t st;
	char buf[128];

	bs_consts_default(&c);
	CHECK(c.n_ocv == 27 && c.ocv_permille[1] == 5 && c.ocv[26] == 3.4408, "the OCV table");
	// what is stored comes back the same
	memset(&d, 0, sizeof(d));
	bs_consts_foreach(&c, name_value, &d);
	CHECK(!memcmp(&c, &d, sizeof(c)), "consts through names");
	// a stored value wins, a new OCV point is sorted in
	CHECK(!bs_consts_set(&c, "cap_ah", 3000) && c.cap_ah == 3000, "cap_ah");
	CHECK(!bs_consts_set(&c, "ocv_0005", 2.9) && c.ocv[1] == 2.9 && c.n_ocv == 27, "replace ocv");
	CHECK(!bs_consts_set(&c, "ocv_0985", 3.36) && c.n_ocv == 28 && c.ocv_permille[24] == 985,
			"insert ocv %d", c.ocv_permille[24]);
	CHECK(bs_consts_set(&c, "something", 1) == -1, "unknown constant");

	bs_state_new(&st);
	CHECK(!bs_state_set(&st, "last_full", 17e8) && st.last_full == 17e8, "state by name");
	CHECK(bs_state_set(&st, "x", 1) == -1, "unknown state");
	bs_state_foreach(&st, count_state, NULL);
	CHECK(state_n == 32, "32 values of state: %d", state_n);

	bs_flags(BS_FULL|BS_LEARN, buf, sizeof(buf));
	CHECK(!strcmp(buf, "full,learn"), "%s", buf);
	bs_flags(0, buf, sizeof(buf));
	CHECK(!strcmp(buf, ""), "%s", buf);
}

/* the values for Home Assistant, checked against batsoc_mqtt.php */
static void test_values(void) {
	bs_consts_t c;
	bs_state_t st;
	bs_values_t v;

	bs_consts_default(&c);
	bs_state_new(&st);
	st.soc = 0.5; st.var = 0.0001; st.v = 52.31; st.i = -100.25; st.h = 0.5;
	st.ts = 1764000000.0; st.rest_s = 610;
	bs_values(&st, &c, 3140.0, &v);
	CHECK(v.soc == 50 && v.soc_sd == 1 && v.ah_left == 1582, "soc %g sd %g ah %g", v.soc, v.soc_sd, v.ah_left);
	// batsoc_mqtt.php: round($kwh(0.5), 3), round($kwh(1.0), 2), round($kwh(1.0) - $kwh(0.5), 3)
	CHECK(v.kwh_left == 81.948 && v.cap_kwh == 166.03 && v.kwh_to_full == 84.08,
			"kwh %.3f cap %.2f to full %.3f", v.kwh_left, v.cap_kwh, v.kwh_to_full);
	CHECK(v.power == -5244 && v.soh == 100.8 && v.rest_min == 10 && v.last_full == 0 &&
			v.updated == 1764000000.0, "power %g soh %g rest %g", v.power, v.soh, v.rest_min);
}

int main(int argc, char *argv[]) {
	test_names();
	test_values();
	test_ref(argc > 1 ? argv[1] : "test_batsoc.ref");
	printf("test_batsoc: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}

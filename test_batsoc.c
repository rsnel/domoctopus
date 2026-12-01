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
	bs_row_t r = { 0 };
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
	CHECK(c.t_coef == 0 && c.t_ref == 298.15, "no temperature by default");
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
	CHECK(state_n == 36, "36 values of state (32 + cost + temp_f): %d", state_n);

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

static const bs_extract_params_t xp = { .power = 13800, .soc_floor = 0.20, .v_min = 44.8,
	.i_max = 456, .units = 3, .loss = { 25.8, 0.0094, 1.15e-5 }, .step = 30 };

static void test_extractable(void) {
	bs_consts_t c;
	bs_state_t st;
	bs_extract_t o, o2;
	bs_extract_params_t p = xp;

	bs_consts_default(&c);
	bs_state_new(&st);
	st.init = 1;

	// full to 20 %: about 0.8 x 3164 Ah x 51.6 V DC, less at the AC side
	st.soc = 1.0;
	bs_extractable(&st, &c, &p, &o);
	CHECK(o.limit == BS_LIMIT_RESERVE && fabs(o.soc_end - 0.2) < 1e-9, "to the reserve %d %f", o.limit, o.soc_end);
	CHECK(o.kwh_dc > 125 && o.kwh_dc < 135 && o.kwh_ac > 118 && o.kwh_ac < 126, "full: %.2f DC %.2f AC",
			o.kwh_dc, o.kwh_ac);
	// the inverter losses at 4600 W each: 25.8 + 43.2 + 243.3 = 312 W
	CHECK(fabs(o.kwh_ac/o.kwh_dc - 13800/(13800 + 3*312.4)) < 0.002, "inverter efficiency %.4f",
			o.kwh_ac/o.kwh_dc);
	CHECK(fabs(o.hours - o.kwh_ac*1000/13800) < 1e-9, "constant power");
	// the drain counts: without it more comes out
	c.i_drain = 0;
	bs_extractable(&st, &c, &p, &o2);
	CHECK(fabs(o2.kwh_dc/o.kwh_dc - (1 + 1.055*o.hours/(0.8*3164 - 1.055*o.hours))) < 0.01,
			"drain: %.2f against %.2f kWh", o2.kwh_dc, o.kwh_dc);
	bs_consts_default(&c);
	// a smaller step gives (almost) the same
	p.step = 5;
	bs_extractable(&st, &c, &p, &o2);
	CHECK(fabs(o2.kwh_ac - o.kwh_ac) < 0.05, "step 30 s against 5 s: %.3f %.3f", o.kwh_ac, o2.kwh_ac);
	p = xp;

	// half: half as much, from the same reserve
	st.soc = 0.6;
	bs_extractable(&st, &c, &p, &o2);
	CHECK(fabs(o2.kwh_ac/o.kwh_ac - 0.5) < 0.01, "0.6: half of full %.2f", o2.kwh_ac);
	// at or below the reserve: nothing
	st.soc = 0.2;
	bs_extractable(&st, &c, &p, &o2);
	CHECK(o2.kwh_ac == 0 && o2.limit == BS_LIMIT_NONE, "at the reserve");
	st.soc = 0.1;
	bs_extractable(&st, &c, &p, &o2);
	CHECK(o2.kwh_ac == 0 && o2.limit == BS_LIMIT_NONE, "below the reserve");
	// polarisation after a long discharge: lower voltage, but the same charge
	st.soc = 0.6; st.v1 = 0.3; st.v2 = 0.6;
	bs_extractable(&st, &c, &p, &o2);
	CHECK(o2.v_end < o.v_end && o2.kwh_ac < 0.5*o.kwh_ac*1.01, "polarised: %.2f V", o2.v_end);
	st.v1 = st.v2 = 0;

	// the voltage ends it near empty
	st.soc = 0.3; p.soc_floor = 0;
	bs_extractable(&st, &c, &p, &o2);
	CHECK(o2.limit == BS_LIMIT_VOLTAGE && o2.soc_end > 0 && o2.soc_end < 0.05 && o2.v_end >= 44.8,
			"voltage limit at %.3f, %.2f V", o2.soc_end, o2.v_end);
	// the BMS limits the current: less power, so longer
	p = xp; p.i_max = 150; st.soc = 0.6;
	bs_extractable(&st, &c, &p, &o2);
	CHECK(o2.i_end <= 150 + 1e-9 && o2.hours > 1.5*0.5*o.hours, "150 A: %.1f h", o2.hours);
}

static void test_cost(void) {
	bs_state_t st;
	double price;

	bs_state_new(&st);
	// the first time: the initial price
	price = bs_cost(&st, 100, 0, 0, 0.20);
	CHECK(fabs(price - 0.20) < 1e-12 && st.cost_value == 20, "initial %.4f", price);
	// 10 kWh more for 1 EUR: (20 + 1)/110
	price = bs_cost(&st, 110, 1.0, 0, 0.99);
	CHECK(fabs(price - 21.0/110) < 1e-12, "charged cheap %.4f", price);
	// 30 kWh delivered, 30 kWh less: the price stays
	price = bs_cost(&st, 80, 0, 30, 0.99);
	CHECK(fabs(price - 21.0/110) < 1e-12, "delivered %.4f", price);
	// losses and drain: less energy, the same value, the price rises
	price = bs_cost(&st, 79, 0, 0, 0.99);
	CHECK(fabs(price - (21.0 - 30*21.0/110)/79) < 1e-12, "drain %.4f", price);
	// charging at a negative price lowers it
	double v = st.cost_value;
	price = bs_cost(&st, 89, -0.5, 0, 0.99);
	CHECK(fabs(st.cost_value - (v - 0.5)) < 1e-12 && price < v/79, "paid to charge %.4f", price);
	// down to the reserve: nothing left, no price, the value gone
	price = bs_cost(&st, 0, 0, 89, 0.99);
	CHECK(isnan(price) && st.cost_value == 0, "empty");
	// from empty: what charging costs
	price = bs_cost(&st, 10, 2.5, 0, 0.99);
	CHECK(fabs(price - 0.25) < 1e-12, "from empty %.4f", price);
	// stored by name
	CHECK(!bs_state_set(&st, "cost_value", 3) && st.cost_value == 3 &&
			!bs_state_set(&st, "cost_kwh", 12) && !bs_state_set(&st, "cost_init", 1), "cost by name");
}

/* the energy between two socs: the same as kwh_left of bs_values */
static void test_energy(void) {
	bs_consts_t c;
	bs_state_t st;
	bs_values_t v;

	bs_consts_default(&c);
	bs_state_new(&st);
	st.soc = 0.6;
	bs_values(&st, &c, 3080, &v);
	CHECK(fabs(bs_energy_kwh(&c, 0, 0.6) - v.kwh_left) < 0.001, "%.3f kWh, kwh_left %.3f",
			bs_energy_kwh(&c, 0, 0.6), v.kwh_left);
	CHECK(fabs(bs_energy_kwh(&c, 0.25, 1) + bs_energy_kwh(&c, 0, 0.25) - v.cap_kwh) < 0.006,
			"the parts add up to the capacity");
	CHECK(bs_energy_kwh(&c, 0.6, 0.25) < 0, "downwards: negative");
	CHECK(bs_energy_kwh(&c, -1, 2) == bs_energy_kwh(&c, 0, 1), "clamped to 0..1");
}

int main(int argc, char *argv[]) {
	test_names();
	test_energy();
	test_extractable();
	test_cost();
	test_values();
	test_ref(argc > 1 ? argv[1] : "test_batsoc.ref");
	printf("test_batsoc: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}

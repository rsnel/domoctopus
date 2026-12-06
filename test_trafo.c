/* test_trafo.c - the plausible transformer temperature: jumps, the
 * slaves, the way back, dropouts
 *
 * Copyright (C) 2026  Rik Snel <rik@snel.it>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#include <stdio.h>
#include <math.h>
#include "trafo.h"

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

/* readings every 7 s of a transformer warming 0.3 K/min, the bad contact
 * as on 10 Nov 2026: +53 K, creeping up, back in steps */
static void test_no_slaves(void) {
	trafo_t f;
	double t = 0, real = 60;
	int r, became = 0, back = 0;

	trafo_init(&f, NULL);
	for (; t < 1800; t += 7, real += 0.3*7/60) {
		r = trafo_update(&f, t, real, NAN);
		CHECK(r == 0 && !f.suspect && f.value == real, "warming normally at %.0f", t);
	}
	// the contact: +53 K at once, creeping up for half an hour
	for (double k = 0; k < 1800; k += 7, t += 7) {
		r = trafo_update(&f, t, real + 53 + 0.6*k/60, NAN);
		if (r == 1) became++;
		CHECK(f.suspect && fabs(f.value - f.good) < 1e-9, "held at %.0f: %.1f", t, f.value);
	}
	CHECK(became == 1 && f.jumps == 1, "one jump, suspect once: %d", became);
	CHECK(fabs(f.value - (real - 0.3*7/60)) < 0.01, "the last good value %.2f", f.value);
	// back to about the real value, but jumping: not yet
	r = trafo_update(&f, t, real - 5, NAN); t += 7;
	CHECK(r == 0 && f.suspect, "a jump back is a jump too");
	// 10 quiet minutes, within what the transformer could have done
	for (double k = 0; k < TRAFO_QUIET + 7; k += 7, t += 7) {
		r = trafo_update(&f, t, real - 5 - 0.2*k/60, NAN);
		if (r == -1) back++;
	}
	CHECK(back == 1 && !f.suspect, "trusted again after a quiet %.0f s", TRAFO_QUIET);
	// a dropout (0.0) changes nothing
	double v = f.value;
	CHECK(trafo_update(&f, t, 0.0, NAN) == 0 && f.value == v && !f.suspect, "0.0 is a dropout");
	t += 7;
	CHECK(trafo_update(&f, t, v + 0.1, NAN) == 0 && !f.suspect, "and after it no jump");
	// stuck far away without slaves: after TRAFO_RESYNC follow the reading
	t += 7;
	trafo_update(&f, t, v + 40, NAN);
	CHECK(f.suspect, "+40 K");
	for (double k = 0; k <= TRAFO_RESYNC; k += 60, t += 60) trafo_update(&f, t, v + 40, NAN);
	CHECK(!f.suspect && f.value == v + 40, "after %.0f s the reading is followed again",
			TRAFO_RESYNC);
	// a slow step of 3 K in a minute is no jump (the transformer can't,
	// but the threshold is per reading)
	trafo_init(&f, NULL);
	trafo_update(&f, 0, 50, NAN);
	for (int k = 1; k <= 9; k++) trafo_update(&f, 7.0*k, 50 + 0.4*k, NAN);
	CHECK(!f.suspect, "0.4 K per reading: no jump");
	// readings more than a minute apart: no jump either
	trafo_update(&f, 7*9 + 120, 60, NAN);
	CHECK(!f.suspect, "after a gap of 2 min a difference is no jump");
}

/* with the slaves: the offset is learned, a smooth drift is caught, the
 * value follows the slaves while suspect */
static void test_slaves(void) {
	trafo_t f;
	double t = 0, slaves = 50;

	trafo_init(&f, NULL);
	for (int k = 0; k < 100; k++, t += 7) trafo_update(&f, t, slaves + 4, slaves);
	CHECK(f.offset_n == TRAFO_OFFSET_N && fabs(f.offset - 4) < 1e-9, "offset %.2f", f.offset);
	// a smooth drift of the master (no jumps): suspect when 15 K off
	int r = 0, k;
	for (k = 0; k < 200 && r != 1; k++, t += 7) r = trafo_update(&f, t, slaves + 4 + 0.1*k, slaves);
	CHECK(r == 1 && f.suspect && fabs(0.1*(k - 1) - TRAFO_SLAVE_DIFF) < 0.2,
			"a drift caught at %.1f K", 0.1*(k - 1));
	// while suspect the value follows the slaves
	slaves = 45;
	trafo_update(&f, t, 99, slaves); t += 7;
	CHECK(fabs(f.value - 49) < 0.1, "the slaves + offset: %.2f", f.value);
	// back within 5 K of the slaves: trusted (no quiet time needed)
	r = trafo_update(&f, t, 47, slaves); t += 7;
	CHECK(r == 0 && f.suspect, "a jump back is not trusted at once");
	r = trafo_update(&f, t, 47.5, slaves); t += 7;
	CHECK(r == -1 && !f.suspect && f.value == 47.5, "within 5 K of the slaves again");
	// not too far at the start without an offset
	trafo_init(&f, NULL);
	CHECK(trafo_update(&f, 0, 128, 60) == 1 && f.suspect && f.value == 60, "far off at the start");
	CHECK(trafo_update(&f, 7, 62, 60) == 0 && f.suspect, "the jump back");
	CHECK(trafo_update(&f, 14, 62.1, 60) == 0 && f.suspect, "no offset known yet: quiet first");
	t = 14;
	for (int j = 0; j < 100 && f.suspect; j++) trafo_update(&f, t += 7, 62.1, 60);
	CHECK(!f.suspect, "trusted after the quiet time");
	// a slave that drops out (0.0) is no slave
	trafo_init(&f, NULL);
	trafo_update(&f, 0, 60, 0.0);
	CHECK(!f.suspect && f.offset_n == 0, "slaves 0.0: unknown");
}

/* bumpy: suspect, or a jump less than hold s ago */
static void test_bumpy(void) {
	trafo_t f;
	double t;

	trafo_init(&f, NULL);
	CHECK(!trafo_bumpy(&f, 0, 1800), "no reading: not bumpy");
	for (t = 0; t < 700; t += 7) trafo_update(&f, t, 60, 60);
	CHECK(!trafo_bumpy(&f, t, 1800), "steady: not bumpy");
	// a jump of 4 K and back (within TRAFO_SLAVE_DIFF: not suspect)
	trafo_update(&f, t, 64, 60);
	t += 7;
	trafo_update(&f, t, 60, 60);	// the jump back
	t += 7;
	trafo_update(&f, t, 60, 60);
	CHECK(!f.suspect && trafo_bumpy(&f, t, 1800), "a jump (trusted again): still bumpy");
	for (t += 7; t < 2600; t += 7) trafo_update(&f, t, 60, 60);
	CHECK(!trafo_bumpy(&f, t, 1800), "half an hour calm: not bumpy");
	// a false high reading: suspect (and a jump)
	trafo_update(&f, t, 110, 60);
	CHECK(f.suspect && trafo_bumpy(&f, t, 0), "suspect: bumpy, also with hold 0");
}

/* the parameters of the configuration: a jump of 6 K within 20 s, back
 * after 2 quiet minutes */
static void test_params(void) {
	trafo_param_t p = trafo_defaults;
	trafo_t f;
	double t = 0;
	int back = 0;

	p.jump = 6;
	p.jump_dt = 20;
	p.quiet = 120;
	p.resync = 600;
	trafo_init(&f, &p);
	CHECK(f.p.jump == 6 && f.p.stop == TRAFO_STOP, "the parameters are kept");
	for (; t < 70; t += 7) trafo_update(&f, t, 50, NAN);
	trafo_update(&f, t, 55, NAN); t += 7;
	CHECK(!f.suspect && !f.jumps, "5 K: no jump with jump 6");
	trafo_update(&f, t, 62, NAN);
	CHECK(f.suspect && f.jumps == 1, "7 K: a jump");
	t += 30;
	trafo_update(&f, t, 50, NAN);
	CHECK(f.jumps == 1, "12 K back after 30 s: no jump with jump_seconds 20");
	for (double k = 0; k < 130; k += 7, t += 7) if (trafo_update(&f, t, 55.2, NAN) == -1) back++;
	CHECK(back == 1 && !f.suspect, "back after a quiet 120 s");
	trafo_init(&f, NULL);
	CHECK(f.p.jump == TRAFO_JUMP && f.p.quiet == TRAFO_QUIET, "NULL: the defaults");
}

/* a transformer of 40 kg (C 18000 J/K): 35 W without load, 6e-6 W/VA^2,
 * 2.5 W/K to air of 22 degrees and 4 W/K more with the blower at 100 %;
 * the true temperature and the unit's fan control in steps of 1 s; the
 * heat sink 7 K per kVA above the air */
static double sim_T, sim_amb = 22, sim_gf = 4, sim_fanmax, sim_false;	/* the unit's reading - sim_T */
static const double sim_a = 35, sim_b = 6e-6, sim_g = 2.5;
static double sim_C = 40*450;
static trafo_fan_t sim_ftr, sim_fhs;
static double sim_hs(double va) { return sim_amb + 0.007*va; }
static void sim(double va, double dt) {
	for (double k = 0; k < dt; k += 1) {
		int a = trafo_fan_step(&sim_ftr, sim_T + sim_false, &trafo_fan_transformer);
		int b = trafo_fan_step(&sim_fhs, sim_hs(va), &trafo_fan_heatsink);
		double fan = (a > b ? a : b)/100.0;
		if (fan > sim_fanmax) sim_fanmax = fan;
		sim_T += (sim_a + sim_b*va*va - (sim_g + sim_gf*fan)*(sim_T - sim_amb))/sim_C;
	}
}

/* the curves of the unit (si60h13_fan.c) */
static void test_fan(void) {
	trafo_fan_t c = { 0, 0 };
	const trafo_fan_curve_t *k = &trafo_fan_transformer;
	static const struct { double t; int want; } steps[] = {
		{ 60, 0 }, { 69.99, 0 }, { 70, 53 }, { 68, 53 }, { 66.99, 0 }, { 68, 0 },
		{ 80, 62 }, { 94.5, 75 }, { 119, 97 }, { 119.01, 100 }, { 122, 100 },
		{ 123.01, 0 }, { 121.5, 0 }, { 120, 100 }, { 100, 80 }, { 50, 0 },
	};
	int ok = 1;

	for (unsigned n = 0; n < sizeof(steps)/sizeof(steps[0]); n++) {
		int got = trafo_fan_step(&c, steps[n].t, k);
		if (got != steps[n].want) {
			printf("transformer curve at %.2f: %d %%, want %d %%\n", steps[n].t, got, steps[n].want);
			ok = 0;
		}
	}
	CHECK(ok, "the transformer curve: start, hysteresis, ramp, latch, release");
	trafo_t f;
	trafo_init(&f, NULL);
	CHECK(trafo_fan(&f, 60, 59) == 0 && trafo_fan(&f, 60, 60) == 53 && trafo_fan(&f, 60, 58.5) == 53 &&
			trafo_fan(&f, 80, 58.5) == 62 && f.heat.fan == 0.62 && trafo_fan(&f, 0, 70) == 79 &&
			trafo_fan(&f, NAN, 57) == 62, "the fan: the higher demand, a dropout keeps a curve");
}

/* the load of a day: idle, charging, a short peak, discharging */
static double sim_load(double t) {
	double h = fmod(t/3600, 24);
	return h < 2 ? 0 : h < 5 ? 4000 : h < 7 ? 2000 : h < 8 ? 5500 : h < 11 ? 0 : h < 14 ? 3000 : h < 15 ? 5000 :
		h < 18 ? 1000 : h < 20 ? 4500 : 0;
}

static void test_heat(void) {
	trafo_t f;
	double t = 0, va;
	int back = -1, follow = 1;

	trafo_init(&f, NULL);
	CHECK(f.heat.C == 18000 && f.heat.th[0] == TRAFO_PRIOR_A && !trafo_heat_ready(&f) &&
			isnan(trafo_heat_steady(&f)), "the prior: C %.0f", f.heat.C);
	sim_T = 30;
	// three days of readings every 7 s, the load from the master's poll
	for (; t < 3*86400; t += 7) {
		va = sim_load(t);
		trafo_load(&f, t, va, sim_amb);
		trafo_update(&f, t, round(10*sim_T)/10, NAN);
		trafo_fan(&f, round(10*sim_T)/10, sim_hs(va));
		sim(va, 7);
	}
	printf("learned in %ld windows: a %.1f W, b %.2e W/VA2, g %.2f W/K, gf %.2f W/K (true %g, %g, %g, %g; "
			"the blower ran up to %.0f %%)\n", f.heat.n, f.heat.th[0], f.heat.th[1], f.heat.th[2],
			f.heat.th[3], sim_a, sim_b, sim_g, sim_gf, 100*sim_fanmax);
	CHECK(trafo_heat_ready(&f) && f.heat.n > 600, "learned: %ld windows", f.heat.n);
	CHECK(fabs(f.heat.th[0] - sim_a) < 0.15*sim_a && fabs(f.heat.th[1] - sim_b) < 0.15*sim_b &&
			fabs(f.heat.th[2] - sim_g) < 0.15*sim_g && fabs(f.heat.th[3] - sim_gf) < 0.15*sim_gf,
			"a, b, g and gf within 15%%");
	trafo_load(&f, t, 4000, sim_amb);
	trafo_fan(&f, 60, 50);	/* the blower off */
	double want = sim_amb + (sim_a + sim_b*16e6)/sim_g;
	CHECK(fabs(trafo_heat_steady(&f) - want) < 3, "steady at 4000 VA: %.1f (true %.1f)", trafo_heat_steady(&f), want);
	// the contact goes bad while it warms at 5000 VA: the value follows
	// the model, not the last good reading
	double start = sim_T, t0 = t;
	for (; t < t0 + 3000; t += 7) {
		trafo_load(&f, t, 5000, sim_amb);
		sim_false = t - t0 < 2100 ? 55 : 0;	/* the blower runs on it too */
		trafo_update(&f, t, sim_T + sim_false, NAN);
		trafo_fan(&f, sim_T + sim_false, sim_hs(5000));
		if (f.suspect && t - t0 < 2100 && fabs(f.value - sim_T) > 1.5) follow = 0;
		if (back < 0 && !f.suspect && t > t0) back = t - t0;
		sim(5000, 7);
	}
	printf("the contact for 35 min: the real one %.1f -> %.1f, followed by the model; trusted again after %d s\n",
			start, sim_T, back);
	CHECK(sim_T - start > 5 && follow, "suspect: the value is the model, within 1.5 K of the real one");
	CHECK(back >= 2100 + TRAFO_QUIET - 7 && back <= 2100 + TRAFO_QUIET + 14,
			"trusted again after a quiet %.0f s: %d s", TRAFO_QUIET, back);
	// without the model (configuration): the last good reading
	trafo_param_t p = trafo_defaults;
	p.model = 0;
	trafo_t g;
	trafo_init(&g, &p);
	g.heat = f.heat;
	trafo_load(&g, 0, 5000, sim_amb);
	trafo_update(&g, 0, 60, NAN);
	trafo_load(&g, 7, 5000, sim_amb);
	trafo_update(&g, 7, 120, NAN);
	trafo_load(&g, 600, 5000, sim_amb);
	trafo_update(&g, 600, 121, NAN);
	CHECK(g.suspect && g.value == 60, "model off: the last good reading (%.1f)", g.value);
	// stored parameters
	double P[16] = { 1, 0, 0, 0, 0, 2, 0, 0, 0, 0, 3, 0, 0, 0, 0, 4 };
	trafo_heat_set(&g, 30, 4e-6, 2, 5, P, 16, 99);
	CHECK(g.heat.th[1] == 4e-6 && g.heat.th[3] == 5 && g.heat.P[2][2] == 3 && g.heat.P[3][3] == 4 &&
			g.heat.n == 99, "set from storage");
	double P9[9] = { 1, 0, 0, 0, 2, 0, 0, 0, 3 };
	trafo_heat_set(&g, 30, 4e-6, 2, NAN, P9, 9, 99);
	CHECK(g.heat.th[3] == TRAFO_PRIOR_GF && g.heat.P[2][2] == 3 && g.heat.P[3][3] == 36 && g.heat.P[2][3] == 0,
			"stored before the blower: its prior");
	trafo_heat_set(&g, 30, 4e-6, 2, 5, NULL, 0, 0);
	CHECK(g.heat.P[0][0] == 2500 && g.heat.P[0][1] == 0, "set without covariance: the prior's");
	// a long gap without load: the model is lost until a trusted reading
	trafo_load(&f, t + TRAFO_HEAT_LOST + 1, 0, sim_amb);
	CHECK(isnan(f.heat.T) && !trafo_heat_ready(&f), "lost after a gap");
}

/* the transformer is heavier than assumed (62 kg): the learned watts
 * come out a factor 40/62 lower, the temperatures the same */
static void test_heat_mass(void) {
	trafo_t f;
	double t = 0, va, worst = 0;

	trafo_init(&f, NULL);
	sim_C = 62*450;
	sim_T = 30;
	for (; t < 3*86400; t += 7) {
		va = sim_load(t);
		trafo_load(&f, t, va, sim_amb);
		trafo_update(&f, t, round(10*sim_T)/10, NAN);
		trafo_fan(&f, round(10*sim_T)/10, sim_hs(va));
		sim(va, 7);
	}
	double r = 40.0/62;
	CHECK(fabs(f.heat.th[0] - r*sim_a) < 0.15*r*sim_a && fabs(f.heat.th[2] - r*sim_g) < 0.15*r*sim_g &&
			fabs(f.heat.th[3] - r*sim_gf) < 0.2*r*sim_gf, "62 kg: a %.1f, g %.2f, gf %.2f (%.1f, %.2f, %.2f expected)",
			f.heat.th[0], f.heat.th[2], f.heat.th[3], r*sim_a, r*sim_g, r*sim_gf);
	// two hours on the model alone (a contact stuck high), varying load
	double t0 = t;
	for (; t < t0 + 7200; t += 7) {
		va = sim_load(t);
		trafo_load(&f, t, va, sim_amb);
		sim_false = 50;
		trafo_update(&f, t, sim_T + 50, NAN);
		trafo_fan(&f, sim_T + 50, sim_hs(va));
		if (f.suspect && fabs(f.value - sim_T) > worst) worst = fabs(f.value - sim_T);
		sim(va, 7);
	}
	printf("62 kg, two hours on the model: at most %.2f K off\n", worst);
	CHECK(worst < 1.5, "the model alone for 2 hours: at most %.2f K off", worst);
	sim_C = 40*450;
	sim_false = 0;
}

int main(void) {
	test_fan();
	test_heat();
	test_heat_mass();
	test_params();
	test_no_slaves();
	test_slaves();
	test_bumpy();
	printf("test_trafo: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}

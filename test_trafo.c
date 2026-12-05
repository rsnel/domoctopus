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

int main(void) {
	test_params();
	test_no_slaves();
	test_slaves();
	test_bumpy();
	printf("test_trafo: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}

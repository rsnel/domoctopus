/* test_fuse.c - fuse.c against the limits of IEC 60898-1 (C, In <= 32 A)
 * and against itself (stepping, time to trip and the current limit
 * agree)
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
#include "fuse.h"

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

/* run at current i in steps of dt until it trips or t_max; the time */
static double run(fuse_t *f, double i, double dt, double t_max) {
	double t = 0;
	while (t < t_max && !fuse_step(f, i, dt)) t += dt;
	return f->tripped ? t + dt : -1;
}

int main(void) {
	fuse_params_t p;
	fuse_t f;
	double t;

	fuse_params_default(&p, 25);

	// the standard, from cold
	fuse_init(&f, &p, 0);
	CHECK(run(&f, 1.13*25, 1, 3600) < 0, "1.13 In: no trip within 1 h");
	fuse_init(&f, &p, 0);
	t = run(&f, 1.45*25, 1, 3600);
	CHECK(t > 0 && t < 3600, "1.45 In: trips within 1 h (%g s)", t);
	fuse_init(&f, &p, 0);
	t = fuse_time_to_trip(&f, 2.55*25);
	CHECK(t >= 1 && t <= 60, "2.55 In: 1..60 s (%g s)", t);
	fuse_init(&f, &p, 0);
	CHECK(fuse_time_to_trip(&f, 10*25) == 0, "10 In: magnetic, at once");
	// pessimistic: the standard allows no trip in 0.1 s at 5 In
	fuse_init(&f, &p, 0);
	CHECK(fuse_step(&f, 5*25, 0.01) == 2, "5 In: magnetic (pessimistic end of 5..10 In)");
	fuse_init(&f, &p, 0);
	CHECK(fuse_step(&f, 4.9*25, 0.01) == 0, "4.9 In for 10 ms: no trip");

	// the design points of the model
	fuse_init(&f, &p, 0);
	t = fuse_time_to_trip(&f, 1.45*25);
	CHECK(fabs(t - 600) < 10, "1.45 In cold: ~10 min (%g s)", t);
	t = fuse_time_to_trip(&f, 2.55*25);
	CHECK(fabs(t - 10) < 1, "2.55 In cold: ~10 s (%g s)", t);
	CHECK(fuse_time_to_trip(&f, 1.25*25) < 0, "1.25 In: never");
	fuse_init(&f, &p, 0);
	CHECK(run(&f, 1.25*25, 10, 36000) < 0, "1.25 In for 10 h: no trip");

	// 35 A: cold ~13.5 min, after carrying 25 A ~3 min
	fuse_init(&f, &p, 0);
	t = fuse_time_to_trip(&f, 35);
	CHECK(t > 700 && t < 900, "35 A cold: %g s", t);
	fuse_init(&f, &p, 25);
	t = fuse_time_to_trip(&f, 35);
	CHECK(t > 120 && t < 240, "35 A hot: %g s", t);

	// stepping agrees with the closed form
	for (double m = 1.3; m < 4.9; m += 0.4) {
		fuse_init(&f, &p, 10);
		double want = fuse_time_to_trip(&f, m*25), got = run(&f, m*25, 0.01, 7200);
		CHECK(fabs(got - want) <= 0.02 + 1e-3*want, "%.1f In: stepped %g s, closed form %g s", m, got, want);
	}

	// the limit: running at it for t s ends at margin times the trip heat
	double states[] = { 0, 15, 25, 30 };
	for (int k = 0; k < 4; k++) for (double h = 10; h <= 3600; h *= 6) {
		fuse_init(&f, &p, states[k]);
		double i = fuse_max_current(&f, h, 0.8);
		fuse_t g = f;
		fuse_step(&g, i, h);
		CHECK(!g.tripped && (fabs(fuse_load(&g) - 0.8) < 1e-9 || i >= 0.999*5*25 - 1e-9 ||
					(fuse_load(&f) > 0.8 && i == 0)),
				"from %g A, %g s at the limit %.2f A: load %.4f", states[k], h, i, fuse_load(&g));
		g = f;
		fuse_step(&g, i*1.01, h);
		CHECK(i == 0 || i >= 0.999*5*25 - 1e-9 || fuse_load(&g) > 0.8, "1 %% more is above the margin");
	}
	fuse_init(&f, &p, 0);
	CHECK(fabs(fuse_max_current(&f, 1e9, 1) - 1.25*25) < 1e-6, "for ever: k_trip In");
	CHECK(fuse_max_current(&f, 0.001, 1) < 5*25, "a short time: below the magnetic trip");
	// above the margin already: within 10 s no current gets it below, in
	// 10 min a small one does (it cools)
	fuse_init(&f, &p, 32);
	CHECK(fuse_max_current(&f, 10, 0.5) == 0, "hotter than the margin, 10 s: 0");
	t = fuse_max_current(&f, 600, 0.5);
	CHECK(t > 5 && t < 25, "hotter than the margin, 10 min: %g A", t);

	// it cools: after 35 A for 5 min, an hour without current: nearly cold
	fuse_init(&f, &p, 0);
	fuse_step(&f, 35, 300);
	double load = fuse_load(&f);
	fuse_step(&f, 0, 3600);
	CHECK(load > 0.5 && fuse_load(&f) < 0.02, "cools: %.3f -> %.4f", load, fuse_load(&f));

	// tripped stays tripped
	fuse_init(&f, &p, 0);
	fuse_step(&f, 200, 0.01);
	CHECK(fuse_step(&f, 0, 1) == 2 && fuse_max_current(&f, 10, 1) == 0 &&
			fuse_time_to_trip(&f, 1) == 0, "tripped stays tripped");

	// a hot cabinet trips sooner
	p.ambient = 40;
	fuse_init(&f, &p, 0);
	t = fuse_time_to_trip(&f, 35);
	CHECK(t > 0 && t < 600, "35 A cold at 40 °C: %g s", t);
	CHECK(fabs(fuse_max_current(&f, 1e9, 1) - 1.25*25*sqrt(0.9)) < 1e-6, "40 °C: ~5 %% less");

	printf("%d checks, %d failures\n", checks, failures);
	return failures != 0;
}

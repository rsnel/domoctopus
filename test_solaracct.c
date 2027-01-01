/* test_solaracct.c - tests of solaracct.c: where the solar energy went
 *
 * Copyright (C) 2027  Rik Snel <rik@snel.it>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "solaracct.h"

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

#define NEAR(a, b) (fabs((a) - (b)) < 1e-9)

static sa_quarter_t qq(double pv, double gin, double gout, double bin, double bout, double stored) {
	return (sa_quarter_t){ .pv = pv, .grid_in = gin, .grid_out = gout, .bat_in = bin,
		.bat_out = bout, .stored = stored };
}

/* every kWh accounted for: the sources and the sinks */
static void balance(const sa_quarter_t *q, const sa_flows_t *f, const char *what) {
	CHECK(NEAR(f->pv_house + f->pv_bat + f->pv_grid, q->pv) || f->pv_house + f->pv_bat + f->pv_grid <= q->pv,
			"%s: solar %g", what, q->pv);
	CHECK(NEAR(f->pv_house + f->bat_house_solar + f->bat_house_grid + f->grid_house, f->usage),
			"%s: the house %g + %g + %g + %g != %g", what, f->pv_house, f->bat_house_solar,
			f->bat_house_grid, f->grid_house, f->usage);
	CHECK(NEAR(f->pv_bat + f->grid_bat, q->bat_in), "%s: battery in", what);
	CHECK(NEAR(f->bat_house_solar + f->bat_house_grid + f->bat_grid_solar + f->bat_grid_grid, q->bat_out),
			"%s: battery out", what);
	CHECK(f->pv_grid + f->bat_grid_solar + f->bat_grid_grid <= q->grid_out + 1e-9, "%s: export", what);
	CHECK(f->pv_house >= 0 && f->pv_bat >= 0 && f->pv_grid >= 0 && f->grid_house >= 0 && f->grid_bat >= 0 &&
			f->bat_house_solar >= 0 && f->bat_house_grid >= 0 && f->bat_grid_solar >= 0 &&
			f->bat_grid_grid >= 0, "%s: a negative flow", what);
}

static void test_simple(void) {
	sa_pool_t p = { 0 };
	sa_flows_t f;
	sa_quarter_t q;

	// the start: 5 kWh in it, from the grid; the house 1, solar 0.4
	q = qq(0.4, 0.6, 0, 0, 0, 5);
	sa_step(&p, &q, &f);
	balance(&q, &f, "start");
	CHECK(p.known && NEAR(p.grid, 5) && NEAR(p.solar, 0), "start %g %g", p.solar, p.grid);
	CHECK(NEAR(f.pv_house, 0.4) && NEAR(f.grid_house, 0.6) && NEAR(f.usage, 1), "start flows");

	// solar 3, the house 0.5, the battery takes 2, 0.5 exported
	q = qq(3, 0, 0.5, 2, 0, 6.9);
	sa_step(&p, &q, &f);
	balance(&q, &f, "surplus");
	CHECK(NEAR(f.pv_house, 0.5) && NEAR(f.pv_bat, 2) && NEAR(f.pv_grid, 0.5), "surplus %g %g %g",
			f.pv_house, f.pv_bat, f.pv_grid);
	// the loss 0.1 from the solar part
	CHECK(NEAR(f.loss_solar, 0.1) && NEAR(f.loss_grid, 0), "loss %g %g", f.loss_solar, f.loss_grid);
	CHECK(NEAR(p.solar, 1.9) && NEAR(p.grid, 5), "pool %g %g", p.solar, p.grid);

	// the evening: the battery gives 1 to the house, 2.5 exported: the
	// house from solar, the export from the grid part first
	q = qq(0, 0, 2.5, 0, 3.5, 3.4);
	sa_step(&p, &q, &f);
	balance(&q, &f, "evening");
	CHECK(NEAR(f.bat_house_solar, 1) && NEAR(f.bat_house_grid, 0), "evening house %g %g",
			f.bat_house_solar, f.bat_house_grid);
	CHECK(NEAR(f.bat_grid_grid, 2.5) && NEAR(f.bat_grid_solar, 0), "evening export %g %g",
			f.bat_grid_grid, f.bat_grid_solar);
	CHECK(NEAR(p.solar, 0.9) && NEAR(p.grid, 2.5), "pool %g %g", p.solar, p.grid);

	// more export than grid energy in it: the rest is solar
	q = qq(0, 0, 3, 0, 3, 0.4);
	sa_step(&p, &q, &f);
	balance(&q, &f, "drain");
	CHECK(NEAR(f.bat_grid_grid, 2.5) && NEAR(f.bat_grid_solar, 0.5), "drain %g %g",
			f.bat_grid_grid, f.bat_grid_solar);
	CHECK(NEAR(p.solar, 0.4) && NEAR(p.grid, 0), "pool %g %g", p.solar, p.grid);
}

static void test_edges(void) {
	sa_pool_t p = { 0 };
	sa_flows_t f;
	sa_quarter_t q;

	// unknown before the start: all of the battery from the grid
	q = qq(0, 0, 1, 0, 1, NAN);
	sa_step(&p, &q, &f);
	balance(&q, &f, "unknown");
	CHECK(!p.known && NEAR(f.bat_grid_grid, 1), "unknown");

	// charging from the grid at night, it holds more than it got (the
	// estimate): by the split
	q = qq(0, 2.3, 0, 2, 0, 2);
	sa_step(&p, &q, &f);
	q = qq(0, 2.3, 0, 2, 0, 4.2);
	sa_step(&p, &q, &f);
	balance(&q, &f, "gain");
	CHECK(NEAR(f.grid_bat, 2) && NEAR(f.loss_grid, -0.2) && NEAR(f.loss_solar, 0), "gain %g %g",
			f.loss_solar, f.loss_grid);
	CHECK(NEAR(p.grid, 4.2), "pool %g", p.grid);

	// solar and grid both in one quarter: the battery takes solar first
	q = qq(1, 0.5, 0, 1.2, 0, 5.3);
	sa_step(&p, &q, &f);
	balance(&q, &f, "mixed");
	CHECK(NEAR(f.pv_house, 0.3) && NEAR(f.pv_bat, 0.7) && NEAR(f.grid_bat, 0.5) && NEAR(f.grid_house, 0),
			"mixed %g %g %g %g", f.pv_house, f.pv_bat, f.grid_bat, f.grid_house);

	// imported and exported in one quarter (netted): not more exported
	// from the battery than went out
	q = qq(0, 0.2, 0.3, 0, 1, 4.3);
	sa_step(&p, &q, &f);
	balance(&q, &f, "both");
	CHECK(NEAR(f.bat_grid_grid + f.bat_grid_solar, 0.3), "both %g", f.bat_grid_grid + f.bat_grid_solar);

	// a lost estimate in between: no loss that quarter
	q = qq(0, 0, 0, 0, 1, NAN);
	sa_step(&p, &q, &f);
	balance(&q, &f, "lost");
	CHECK(NEAR(f.loss_solar + f.loss_grid, 0) && NEAR(p.solar + p.grid, 3.3), "lost %g",
			p.solar + p.grid);
}

/* a week of sunny days and nights: everything adds up, the pool is what
 * it holds, the solar exported is never more than the solar */
static void test_days(void) {
	sa_pool_t p = { 0 };
	sa_flows_t f, tot = { 0 };
	double stored = 3, pvsum = 0;

	for (int k = 0; k < 7*96; k++) {
		int h = (k % 96)/4;
		double pv = h >= 8 && h < 17 ? 1.2*sin(M_PI*(h - 8)/9.0) : 0, load = 0.15 + (h >= 17 && h < 22 ? 0.3 : 0);
		double bin = 0, bout = 0, gin = 0, gout = 0;
		if (pv > load) {
			bin = fmin(pv - load, 0.8);
			if (stored + 0.95*bin > 20) bin = fmax(0, (20 - stored)/0.95);
			gout = pv - load - bin;
		} else {
			bout = fmin(load - pv, stored);
			if (h >= 18 && h < 20) bout = fmin(stored, bout + 0.5);	/* sold at the peak */
			gout = bout - (load - pv) > 0 ? bout - (load - pv) : 0;
			gin = load - pv - bout > 0 ? load - pv - bout : 0;
		}
		stored += 0.95*bin - bout - 0.002;
		if (stored < 0) stored = 0;
		sa_quarter_t q = qq(pv, gin, gout, bin, bout, stored);
		sa_step(&p, &q, &f);
		balance(&q, &f, "days");
		CHECK(NEAR(p.solar + p.grid, stored), "pool %g != %g at %d", p.solar + p.grid, stored, k);
		pvsum += pv;
		tot.pv_grid += f.pv_grid;
		tot.bat_grid_solar += f.bat_grid_solar;
		tot.loss_solar += f.loss_solar;
		tot.pv_house += f.pv_house;
		tot.bat_house_solar += f.bat_house_solar;
	}
	double in_pool = p.solar;
	CHECK(NEAR(tot.pv_house + tot.pv_grid + tot.bat_grid_solar + tot.loss_solar + tot.bat_house_solar + in_pool, pvsum),
			"the solar of the week %g", pvsum);
	CHECK(tot.bat_grid_solar > 0, "some solar exported via the battery");
	printf("test_solaracct: a week: solar %.1f kWh, exported directly %.1f, via the battery %.1f, "
			"battery loss %.1f\n", pvsum, tot.pv_grid, tot.bat_grid_solar, tot.loss_solar);
}

int main(void) {
	test_simple();
	test_edges();
	test_days();
	printf("test_solaracct: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}

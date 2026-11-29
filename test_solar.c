/* test_solar.c - solar.c in a simulated house: loads per phase, three
 * single phase inverters that follow their limit with a lag and can't
 * produce more than the sun gives
 *
 * Copyright (C) 2026  Rik Snel <rik@snel.it>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "solar.h"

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

#define N	3
#define TAU	2.0	/* s, how fast an inverter follows its limit */

typedef struct house_s {
	double load[3];		/* W per phase */
	double sun[N];		/* W the panels of each inverter can give */
	solar_inverter_t inv[N];
	solar_control_t c;
	solar_input_t in;
	char reason[256];
	double min_grid, max_import[3];	/* since the last reset */
	int export_s;			/* seconds exporting more than 200 W */
	double battery_max;		/* W: a battery in ZERO mode that keeps the
					 * grid at 0 (charging or discharging) up to
					 * this power, 0: none */
	double battery;			/* W, + charging */
} house_t;

static void house_init(house_t *h, solar_regime_t r) {
	memset(h, 0, sizeof(*h));
	// sb15left on L1, sb40 on L2, sb15right on L3
	h->inv[0] = (solar_inverter_t){ .phases = 1, .rated = 1500, .limit = 1 };
	h->inv[1] = (solar_inverter_t){ .phases = 2, .rated = 4000, .limit = 1 };
	h->inv[2] = (solar_inverter_t){ .phases = 4, .rated = 1500, .limit = 1 };
	for (int i = 0; i < N; i++) h->sun[i] = h->inv[i].rated;
	for (int k = 0; k < 3; k++) {
		h->load[k] = 300;
		h->in.voltage[k] = 230;
		h->in.allowed[k] = 25;
	}
	h->in.regime = r;
	h->in.meter_valid = 1;
	h->in.target = 50;
	h->in.dt = 1;
	solar_control_init(&h->c);
}

static double grid_total(const house_t *h) {
	return h->in.grid[0] + h->in.grid[1] + h->in.grid[2];
}

/* one second: the inverters move towards their limit, the meter
 * measures, the control decides */
static void second(house_t *h) {
	for (int i = 0; i < N; i++) {
		double want = fmin(h->inv[i].limit*h->inv[i].rated, h->sun[i]);
		h->inv[i].power += (want - h->inv[i].power)*(1 - exp(-1/TAU));
	}
	for (int k = 0; k < 3; k++) {
		double g = h->load[k];
		for (int i = 0; i < N; i++) if (h->inv[i].phases & 1<<k) g -= h->inv[i].power;
		h->in.grid[k] = g;
	}
	// the battery on all three phases, evenly, after a lag
	if (h->battery_max > 0) {
		double want = -(h->in.grid[0] + h->in.grid[1] + h->in.grid[2]) + h->battery;
		if (want > h->battery_max) want = h->battery_max;
		if (want < -h->battery_max) want = -h->battery_max;
		h->battery += (want - h->battery)*(1 - exp(-1/TAU));
		for (int k = 0; k < 3; k++) h->in.grid[k] += h->battery/3;
	}
	for (int k = 0; k < 3; k++) {
		double g = h->in.grid[k];
		h->in.current[k] = fabs(g)/h->in.voltage[k];
		if (g/h->in.voltage[k] > h->max_import[k]) h->max_import[k] = g/h->in.voltage[k];
	}
	if (grid_total(h) < h->min_grid) h->min_grid = grid_total(h);
	if (grid_total(h) < -200) h->export_s++;
	solar_control(&h->c, &h->in, h->inv, N, h->reason, sizeof(h->reason));
}

/* no export: settles between a little export and the target (+ margin) */
static int in_band(const house_t *h) {
	return grid_total(h) > -40 && grid_total(h) < 80;
}

static void run(house_t *h, int seconds) {
	for (int s = 0; s < seconds; s++) second(h);
}

static void reset_extremes(house_t *h) {
	h->min_grid = 1e9;
	h->export_s = 0;
	for (int k = 0; k < 3; k++) h->max_import[k] = -1e9;
}

int main(void) {
	house_t h;

	// regimes from the prices
	CHECK(solar_regime(1, 25000, 5000) == SOLAR_FREE, "both positive");
	CHECK(solar_regime(1, 0, 0) == SOLAR_FREE, "zero counts as positive");
	CHECK(solar_regime(1, 18000, -300) == SOLAR_NO_EXPORT, "sell negative");
	CHECK(solar_regime(1, -500, -9000) == SOLAR_OFF, "both negative");
	CHECK(solar_regime(1, -500, 100) == SOLAR_UNKNOWN, "buy < 0 <= sell: unknown");
	CHECK(solar_regime(0, -500, -9000) == SOLAR_UNKNOWN, "no price: unknown");

	// free and unknown: never limited
	house_init(&h, SOLAR_FREE);
	run(&h, 30);
	CHECK(h.inv[0].limit == 1 && h.inv[1].limit == 1 && h.inv[2].limit == 1, "free: 100 %%");
	CHECK(grid_total(&h) < -5000, "free: exports (%.0f W)", grid_total(&h));
	h.in.regime = SOLAR_UNKNOWN;
	run(&h, 5);
	CHECK(h.inv[1].limit == 1 && strstr(h.reason, "unknown"), "unknown: 100 %%: %s", h.reason);

	// no export, from full production: down to a small import
	h.in.regime = SOLAR_NO_EXPORT;
	run(&h, 60);
	CHECK(in_band(&h), "no export after 60 s: grid %.0f W", grid_total(&h));
	reset_extremes(&h);
	run(&h, 120);
	CHECK(h.min_grid > -40, "no export, steady: at most a few W export (min %.0f W)", h.min_grid);
	CHECK(fabs(h.inv[0].limit - h.inv[1].limit) < 1e-9, "one common limit");
	CHECK(strstr(h.reason, "no export: grid"), "%s", h.reason);

	// a cloud over the sb40: the others make up for it
	h.sun[1] = 300;
	run(&h, 60);
	CHECK(in_band(&h), "sb40 in the shade: grid %.0f W", grid_total(&h));
	CHECK(h.inv[0].power > 250 && h.inv[2].power > 250, "the sb15s produce more (%.0f, %.0f W)",
			h.inv[0].power, h.inv[2].power);

	// the kettle on L1 (2 kW): the limits rise
	h.sun[1] = 4000;
	h.load[0] += 2000;
	run(&h, 60);
	CHECK(in_band(&h), "more load: grid %.0f W", grid_total(&h));
	// and off again: briefly exports, then back
	h.load[0] -= 2000;
	reset_extremes(&h);
	run(&h, 60);
	CHECK(in_band(&h), "load off: grid %.0f W", grid_total(&h));
	CHECK(h.min_grid > -2100 && h.export_s <= 8, "load off: exports at most briefly (min %.0f W, %d s)",
			h.min_grid, h.export_s);

	// between 0 and the target: the limit holds
	double held = h.inv[1].limit;
	for (int k = 0; k < 3; k++) h.load[k] += 8;
	run(&h, 30);
	CHECK(fabs(h.inv[1].limit - held) < 0.01, "grid between 0 and target: holds (%.3f -> %.3f)", held, h.inv[1].limit);

	// more load than all solar: 100 %, no wind up
	for (int k = 0; k < 3; k++) h.load[k] = 4000;
	run(&h, 60);
	CHECK(h.inv[1].limit == 1, "load above solar: 100 %%");
	for (int k = 0; k < 3; k++) h.load[k] = 300;
	reset_extremes(&h);
	run(&h, 60);
	CHECK(in_band(&h) && h.export_s <= 10, "back down quickly (min %.0f W, %d s)",
			h.min_grid, h.export_s);

	// a battery in ZERO mode (keeps the grid at 0) that can take the
	// surplus: the panels are not curtailed
	house_init(&h, SOLAR_NO_EXPORT);
	h.battery_max = 6000;
	run(&h, 300);
	CHECK(h.inv[1].limit > 0.9 && h.battery > 5000, "battery takes the surplus: solar stays (%.2f, battery %.0f W)",
			h.inv[1].limit, h.battery);
	// the battery full (it can take only 1 kW): solar goes down to no export
	h.battery_max = 1000;
	reset_extremes(&h);
	run(&h, 120);
	CHECK(grid_total(&h) > -100 && grid_total(&h) < 100, "battery nearly full: grid %.0f W", grid_total(&h));
	CHECK(h.inv[1].limit < 0.9, "battery nearly full: solar limited (%.2f)", h.inv[1].limit);

	// off: everything to 0
	house_init(&h, SOLAR_OFF);
	run(&h, 30);
	CHECK(h.inv[0].limit == 0 && h.inv[1].limit == 0 && h.inv[2].limit == 0, "off: 0 %%");
	CHECK(h.inv[1].power < 10, "off: no production (%.0f W)", h.inv[1].power);
	CHECK(!strcmp(h.reason, "off"), "%s", h.reason);

	// 30 A on L2 with 25 A allowed: the sb40 shaves the peak
	h.load[1] = 30*230;
	reset_extremes(&h);
	run(&h, 30);
	CHECK(h.inv[0].limit == 0 && h.inv[2].limit == 0, "only the inverter on L2");
	CHECK(h.inv[1].limit > 0.25 && h.inv[1].limit < 0.4, "sb40 limit %.3f", h.inv[1].limit);
	CHECK(h.in.grid[1]/230 < 25 && h.in.grid[1]/230 > 23, "L2 import %.1f A <= 25 A", h.in.grid[1]/230);
	CHECK(strstr(h.reason, "L2"), "%s", h.reason);
	// the fuse is hotter, it allows less: more shaving
	h.in.allowed[1] = 20;
	run(&h, 30);
	CHECK(h.in.grid[1]/230 < 20 && h.in.grid[1]/230 > 18, "allowed 20 A: L2 import %.1f A", h.in.grid[1]/230);
	// the load goes: the limit falls slowly, not at once
	double before = h.inv[1].limit;
	h.load[1] = 300;
	run(&h, 1);
	CHECK(h.inv[1].limit > before - 0.051 && h.inv[1].limit < before, "falls by at most 5 %%/s (%.3f -> %.3f)",
			before, h.inv[1].limit);
	run(&h, 60);
	CHECK(h.inv[1].limit == 0, "after a minute: 0 again");

	// more than the inverter of the phase can do: 100 %, said so
	h.load[0] = 40*230;
	run(&h, 20);
	CHECK(h.inv[0].limit == 1 && strstr(h.reason, "more than the solar on it"), "L1 40 A: %s", h.reason);
	// a phase without solar
	h.inv[0].phases = 2;
	run(&h, 2);
	CHECK(strstr(h.reason, "no solar on it"), "%s", h.reason);

	// exporting on a phase is never a reason to shave
	house_init(&h, SOLAR_OFF);
	h.load[1] = -2000;	/* e.g. the battery discharging on L2 */
	run(&h, 10);
	CHECK(h.inv[1].limit == 0, "export current: no shaving");

	// no fresh meter data: 100 %, then afresh
	house_init(&h, SOLAR_NO_EXPORT);
	run(&h, 60);
	h.in.meter_valid = 0;
	run(&h, 2);
	CHECK(h.inv[0].limit == 1 && h.inv[1].limit == 1 && strstr(h.reason, "no fresh grid data"), "%s", h.reason);
	h.in.meter_valid = 1;
	run(&h, 60);
	CHECK(in_band(&h), "meter back: grid %.0f W", grid_total(&h));

	// from off to no export: starts from the production (0), rises
	house_init(&h, SOLAR_OFF);
	run(&h, 20);
	h.in.regime = SOLAR_NO_EXPORT;
	reset_extremes(&h);
	run(&h, 1);
	CHECK(h.inv[1].limit < 0.05, "off -> no export: starts low (%.3f)", h.inv[1].limit);
	run(&h, 60);
	CHECK(in_band(&h) && h.min_grid > -100, "off -> no export: grid %.0f W, min %.0f W",
			grid_total(&h), h.min_grid);

	printf("%d checks, %d failures\n", checks, failures);
	return failures != 0;
}

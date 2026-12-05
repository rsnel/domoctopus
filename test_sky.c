/* test_sky.c - tests of sky.c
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
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "sky.h"

static int checks, fails;

#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* a map with every cell b and d, two inverters */
static json_t *fake_map(double b, double d) {
	json_t *j = json_pack("{s: i, s: i, s: [f, f, f, f, f], s: {}}", "version", 1, "az_step", 90,
			"elev_edges", 0.0, 5.0, 30.0, 60.0, 90.0, "devices");
	const char *names[] = { "A", "B" };
	for (int i = 0; i < 2; i++) {
		json_t *cells = json_array();
		for (int a = 0; a < 360; a += 90) for (int e = 0; e < 4; e++) {
			double el = e == 0 ? 0 : e == 1 ? 5 : e == 2 ? 30 : 60;
			json_array_append_new(cells, json_pack("[i, f, f, f]", a, el, a == 180 ? b : b/2, d));
		}
		json_object_set_new(json_object_get(j, "devices"), names[i],
				json_pack("{s: f, s: o}", "pmax", i ? 1000.0 : 4000.0, "cells", cells));
	}
	return j;
}

int main(void) {
	double az, el;
	static sky_map_t m;
	char err[128];
	json_t *j;

	// NOAA: Greenwich 21 Jun 2020 12:00 UTC: el 61.96 (solar_sky.py)
	sky_sun(1592740800, 51.4769, 0, &az, &el);
	CHECK(fabs(el - 61.96) < 0.02 && fabs(az - 179.07) < 0.05, "Greenwich: az %.2f el %.2f", az, el);
	// 52N 5E, 21 Dec 2025 11:41 UTC: el 14.62, az 180.67
	sky_sun(1766317260, 52.0, 5.0, &az, &el);
	CHECK(fabs(el - 14.62) < 0.02 && fabs(az - 180.67) < 0.05, "52N winter noon: az %.2f el %.2f", az, el);
	// 21 Jun 2026 04:00 UTC: az 56.2 el 4.2; 19:30: az 305.1 el 3.5
	sky_sun(1782014400, 52.0, 5.0, &az, &el);
	CHECK(fabs(az - 56.2) < 0.1 && fabs(el - 4.2) < 0.1, "summer morning: az %.2f el %.2f", az, el);
	sky_sun(1782070200, 52.0, 5.0, &az, &el);
	CHECK(fabs(az - 305.1) < 0.1 && fabs(el - 3.5) < 0.1, "summer evening: az %.2f el %.2f", az, el);
	// night
	sky_sun(1782014400 - 4*3600, 52.0, 5.0, &az, &el);
	CHECK(el < -5, "night: el %.2f", el);

	j = fake_map(5, 1);
	CHECK(!sky_map_load(&m, j, err, sizeof(err)), "the map loads (%s)", err);
	CHECK(m.n == 2 && m.nel == 4 && m.pmax[1] == 1000, "two inverters, 4 bands");
	// sun in the south at 40: A 5*500 + 100 = 2600, B min(1000, 2600)
	CHECK(fabs(sky_power(&m, 190, 40, 500, 100) - 3600) < 1e-9, "south: %.1f", sky_power(&m, 190, 40, 500, 100));
	// in the east: b/2: A 2.5*500 + 100 = 1350, B 1000
	CHECK(fabs(sky_power(&m, 100, 40, 500, 100) - 2350) < 1e-9, "east: %.1f", sky_power(&m, 100, 40, 500, 100));
	// A clipped at 4000
	CHECK(fabs(sky_power(&m, 190, 40, 1000, 100) - 5000) < 1e-9, "clipped: %.1f", sky_power(&m, 190, 40, 1000, 100));
	CHECK(sky_power(&m, 190, -2, 500, 100) == 0 && sky_power(&m, 359.9, 89.9, 0, 0) == 0, "below the horizon, dark");
	// a quarter: kWh
	CHECK(fabs(sky_quarter(&m, 1766317260 - 450, 52.0, 5.0, 0, 100) - 2*100/4000.0) < 1e-12,
			"a quarter of diffuse light: %.4f", sky_quarter(&m, 1766317260 - 450, 52.0, 5.0, 0, 100));
	{	// learning: the panels of A in the south give 4 W per DNI, not 5
		int a, e;
		long long t = 1780000000;
		CHECK(!sky_cell(&m, 190, 40, &a, &e) && a == 2 && e == 2, "cell of 190, 40: %d %d", a, e);
		CHECK(sky_cell(&m, 190, -0.5, &a, &e), "no cell below the horizon");
		sky_cell(&m, 190, 40, &a, &e);
		CHECK(m.b0[0][a][e] == 5 && m.nl[0][a][e] == 0 && m.tl[0][a][e] == 0, "the prior");
		// one clear quarter at the reference DNI: halfway to 4 after SKY_PRIOR
		for (int k = 0; k < SKY_PRIOR; k++) sky_learn(&m, 0, a, e, SKY_DNI_REF, 100, 4*SKY_DNI_REF + 100, t + k*86400);
		CHECK(fabs(m.b[0][a][e] - 4.5) < 1e-3, "after %d clear quarters: b %.4f", SKY_PRIOR, m.b[0][a][e]);
		CHECK(m.nl[0][a][e] == SKY_PRIOR && m.tl[0][a][e] == t + (SKY_PRIOR - 1)*86400, "counted");
		for (int k = 0; k < 200; k++) sky_learn(&m, 0, a, e, 700, 80, 4*700 + 80, t + (10 + k)*86400LL);
		CHECK(fabs(m.b[0][a][e] - 4) < 0.02, "many clear quarters: b %.4f", m.b[0][a][e]);
		CHECK(m.b[1][a][e] == 5 && m.b[0][a^1][e] == 2.5, "other inverters and cells stay");
		// a year later the old sums count half: one quarter of 3 W per DNI
		{
			double sxx = m.sxx[0][a][e], sxr = m.sxr[0][a][e];
			long long tn = m.tl[0][a][e] + (long long)SKY_HALFLIFE;
			sky_learn(&m, 0, a, e, 500, 0, 1500, tn);
			CHECK(fabs(m.sxx[0][a][e] - (sxx/2 + 250000)) < 1e-6*sxx && fabs(m.sxr[0][a][e] - (sxr/2 + 750000)) < 1e-6*sxx,
					"the decay: %g %g", m.sxx[0][a][e], m.sxr[0][a][e]);
		}
		// the sums from the database: b again
		m.sxx[0][a][e] = m.sxr[0][a][e] = 0;
		sky_cell_b(&m, 0, a, e);
		CHECK(m.b[0][a][e] == 5, "no sums: the prior");
		m.sxx[0][a][e] = 1e12; m.sxr[0][a][e] = -1e12;
		sky_cell_b(&m, 0, a, e);
		CHECK(m.b[0][a][e] == 0, "never below 0");
	}
	json_decref(j);
	// broken maps
	j = fake_map(5, 1);
	{
		// cell 3 left out
		json_t *a = json_object_get(json_object_get(j, "devices"), "A"), *old = json_object_get(a, "cells"), *cells = json_array();
		for (size_t k = 0; k < json_array_size(old); k++)
			if (k != 3) json_array_append(cells, json_array_get(old, k));
		json_object_set_new(a, "cells", cells);
	}
	CHECK(sky_map_load(&m, j, err, sizeof(err)) && strstr(err, "missing"), "a missing cell (%s)", err);
	json_object_set_new(j, "version", json_integer(2));
	CHECK(sky_map_load(&m, j, err, sizeof(err)) && strstr(err, "version"), "another version (%s)", err);
	json_decref(j);
	// learned cells, as from the database: b from the prior and the sums
	j = fake_map(5, 1);
	{
		json_t *cell = json_array_get(json_object_get(json_object_get(json_object_get(j, "devices"), "B"),
					"cells"), 10);	/* 180, 30 */
		json_array_append_new(cell, json_real(1e6));
		json_array_append_new(cell, json_real(3e6));
		json_array_append_new(cell, json_integer(7));
		json_array_append_new(cell, json_integer(1780000000));
	}
	CHECK(!sky_map_load(&m, j, err, sizeof(err)), "learned cells load (%s)", err);
	CHECK(m.b0[1][2][2] == 5 && m.nl[1][2][2] == 7 && m.tl[1][2][2] == 1780000000 &&
			fabs(m.b[1][2][2] - (5*SKY_PRIOR*250000.0 + 3e6)/(SKY_PRIOR*250000.0 + 1e6)) < 1e-5,
			"b of a learned cell: %.4f", m.b[1][2][2]);
	CHECK(m.b[1][2][1] == 5 && m.nl[1][2][1] == 0, "the others as fitted");
	json_decref(j);
	j = fake_map(5, 1);
	json_array_append_new(json_array_get(json_object_get(json_object_get(json_object_get(j, "devices"), "B"),
					"cells"), 10), json_real(0));
	CHECK(sky_map_load(&m, j, err, sizeof(err)) && strstr(err, "bad cell"), "5 numbers: %s", err);
	json_decref(j);

	printf("test_sky: %d checks, %d failures\n", checks, fails);
	return fails != 0;
}

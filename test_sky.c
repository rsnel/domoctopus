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
	sky_map_t m;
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

	printf("test_sky: %d checks, %d failures\n", checks, fails);
	return fails != 0;
}

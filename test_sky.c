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

/* a model: A flat (tilt 0), k 5, a skyline of 20 degrees at azimuth
 * 250-260 and a chimney at 100-120 below 30 (half through); B facing
 * east, steep */
static json_t *fake_model(void) {
	json_t *sa = json_array(), *sb = json_array();
	for (int i = 0; i < SKY_BINS; i++) {
		json_array_append_new(sa, json_real(i*SKY_STEP >= 250 && i*SKY_STEP < 260 ? 20 : 0));
		json_array_append_new(sb, json_real(0));
	}
	return json_pack("{s: i, s: {s: {s: f, s: [f, f, f, f], s: f, s: f, s: f, s: f, s: f, s: f, s: o, s: [[f, f, f, f]]},"
			" s: {s: f, s: [f, f, f, f], s: f, s: f, s: f, s: f, s: f, s: f, s: o}}}",
			"version", 2, "devices",
			"A", "pmax", 4000.0, "inverter", 4000.0, 0.0037, 0.0127, 0.0228, "k", 5.0, "tilt", 0.0,
			"azimuth", 180.0, "diffuse", 1.0, "gt", 0.0, "skyline_step", SKY_STEP, "skyline", sa,
			"obstacles", 100.0, 120.0, 30.0, 0.5,
			"B", "pmax", 1500.0, "inverter", 1500.0, 0.0088, 0.0, 0.0236, "k", 2.0, "tilt", 60.0,
			"azimuth", 90.0, "diffuse", 0.9, "gt", -0.004, "skyline_step", SKY_STEP, "skyline", sb);
}

/* the AC of the DC power, as the inverter of A */
static double ac_a(double pdc) {
	double pn = 4000, l0 = 0.0037, l1 = 0.0127, l2 = 0.0228, x = pdc/pn;
	return pn*(-(1 + l1) + sqrt((1 + l1)*(1 + l1) - 4*l2*(l0 - x)))/(2*l2);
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

	j = fake_model();
	CHECK(!sky_map_load(&m, j, err, sizeof(err)), "the model loads (%s)", err);
	json_decref(j);
	sky_dev_t *A = &m.dev[0], *B = &m.dev[1];
	if (strcmp(A->name, "A")) { sky_dev_t t = *A; *A = *B; *B = t; }
	CHECK(m.n == 2 && !strcmp(A->name, "A") && A->h0[sky_bin(255)] == 20 && A->h[sky_bin(255)] == 20 &&
			A->nob == 1 && B->nob == 0 && sky_bin(359.9) == SKY_BINS - 1 && sky_bin(-1) == SKY_BINS - 1,
			"the model: skyline, obstacle, bins");
	// A flat, the sun at 30: beam 500 x 0.5 x (1 - 0.05 (1/0.5 - 1)) = 237.5,
	// diffuse 100 x 0.95 = 95 (no ground for a flat panel): DC 5 x 332.5
	double p = sky_dev_power(A, 200, 30, 500, 100, NAN, 25);
	CHECK(fabs(p - ac_a(5*332.5)) < 1e-6 && p < 5*332.5 && p > 0.96*5*332.5,
			"flat at 30 degrees: %.2f W AC of %.1f W DC", p, 5*332.5);
	CHECK(fabs(sky_dev_power(A, 255, 15, 500, 100, NAN, 25) -
			ac_a(5*(500*sin(15*M_PI/180)*(1 - 0.05*(1/sin(15*M_PI/180) - 1))*SKY_TAU_H + 95))) < 1e-6,
			"behind the skyline: %.1f W", sky_dev_power(A, 255, 15, 500, 100, NAN, 25));
	CHECK(fabs(sky_dev_power(A, 110, 20, 500, 100, NAN, 25) -
			ac_a(5*(500*sin(20*M_PI/180)*(1 - 0.05*(1/sin(20*M_PI/180) - 1))*0.5 + 95))) < 1e-6,
			"the chimney: half the beam");
	CHECK(sky_dev_power(A, 200, -1, 500, 100, NAN, 25) == 0 && sky_dev_power(A, 200, 30, NAN, 100, NAN, 25) == 0,
			"no sun, no radiation: 0");
	CHECK(sky_dev_power(A, 200, 60, 1000, 300, NAN, 25) == 4000, "clipped at pmax");
	// B: warmer is less (-0.4 %/K), a steep panel sees the ground
	double cold = sky_dev_power(B, 100, 20, 600, 100, 300, 0), warm = sky_dev_power(B, 100, 20, 600, 100, 300, 30);
	CHECK(warm < cold && fabs(warm/cold - (1 - 0.004*30/(1 - 0.004*(-25 + 0)))) < 0.01,
			"temperature: %.1f W at 0, %.1f W at 30 degrees", cold, warm);
	CHECK(sky_dev_power(B, 100, 20, 600, 100, 300, 15) > sky_dev_power(B, 100, 20, 600, 100, 0, 15),
			"the ground reflects GHI");
	CHECK(sky_dev_power(B, 100, 20, 600, 100, NAN, NAN) == sky_dev_power(B, 100, 20, 600, 100,
			600*sin(20*M_PI/180) + 100, 15), "GHI NAN: from DNI and DHI; air NAN: 15 degrees");
	CHECK(sky_power(&m, 100, 20, 600, 100, 300, 15) == sky_dev_power(A, 100, 20, 600, 100, 300, 15) +
			sky_dev_power(B, 100, 20, 600, 100, 300, 15), "all inverters");
	{
		double az, el;
		sky_sun(1766317260, 52.0, 5.0, &az, &el);
		CHECK(fabs(sky_quarter(&m, 1766317260 - 450, 52.0, 5.0, 500, 100, NAN, 10) -
				sky_power(&m, az, el, 500, 100, NAN, 10)/4000) < 1e-12, "a quarter: kWh at its middle");
	}
	CHECK(sky_quarter(&m, 1766317260 - 450 + 43200, 52.0, 5.0, 500, 100, NAN, 10) == 0, "a quarter at night");
	// what got through: back from the power
	double beam, sv;
	sv = sky_through(A, 200, 30, 500, 100, NAN, 25, sky_dev_power(A, 200, 30, 500, 100, NAN, 25), &beam);
	CHECK(fabs(sv - 1) < 1e-6 && fabs(beam - 237.5) < 1e-9, "in the sun: through %.4f, beam %.1f", sv, beam);
	sv = sky_through(A, 255, 15, 500, 100, NAN, 25, sky_dev_power(A, 255, 15, 500, 100, NAN, 25), &beam);
	CHECK(fabs(sv - SKY_TAU_H) < 1e-6, "behind the skyline: %.4f", sv);
	sv = sky_through(A, 110, 20, 500, 100, NAN, 25, sky_dev_power(A, 110, 20, 500, 100, NAN, 25), &beam);
	CHECK(fabs(sv - 1) < 1e-6, "the chimney is known: through %.4f of what it leaves", sv);
	sv = sky_through(B, 100, 20, 600, 100, 300, 5, sky_dev_power(B, 100, 20, 600, 100, 300, 5), &beam);
	CHECK(fabs(sv - 1) < 1e-6, "with temperature and ground: %.6f", sv);
	CHECK(isnan(sky_through(B, 300, 20, 600, 100, 300, 5, 100, &beam)), "the sun behind the panel: unknown");
	// learning: one clear quarter is not enough to move the skyline
	int bn = sky_bin(255);
	CHECK(sky_learn(A, 255, 15, 1.0, 1000) == bn && A->h[bn] == 20, "one quarter in the sun below the skyline: %.1f",
			A->h[bn]);
	sky_learn(A, 256, 16, 0.95, 2000);
	CHECK(A->h[bn] == 15, "two: the skyline down to 15 (%.1f)", A->h[bn]);
	sky_learn(A, 256, 25, 1.0, 3000);
	CHECK(A->h[bn] == 15, "in the sun above it: still 15");
	bn = sky_bin(201);
	sky_learn(A, 201, 10, 0.05, 4000);
	CHECK(A->h[bn] == 0, "one quarter in the shade: no skyline yet");
	sky_learn(A, 201, 9, 0.02, 5000);
	CHECK(A->h[bn] == 10.5, "two: a skyline of 10.5 (%.1f)", A->h[bn]);
	CHECK(A->h[sky_bin(198)] == 0 && A->h[sky_bin(204)] == 0, "other bins stay");
	for (int k = 0; k < SKY_OBS; k++) sky_learn(A, 201, 30, 1.0, 6000 + k);
	CHECK(A->h[bn] == 0 && A->next[bn] == 2, "the shade forgotten after %d newer quarters: %.1f", SKY_OBS, A->h[bn]);
	// broken models
	j = fake_model();
	json_object_set_new(j, "version", json_integer(1));
	CHECK(sky_map_load(&m, j, err, sizeof(err)) && strstr(err, "version 2"), "version 1 (%s)", err);
	json_decref(j);
	j = fake_model();
	json_object_set_new(json_object_get(json_object_get(j, "devices"), "A"), "skyline", json_pack("[f, f]", 0.0, 0.0));
	CHECK(sky_map_load(&m, j, err, sizeof(err)) && strstr(err, "bins"), "a short skyline (%s)", err);
	json_decref(j);
	j = fake_model();
	json_object_set_new(json_object_get(json_object_get(j, "devices"), "A"), "tilt", json_real(95));
	CHECK(sky_map_load(&m, j, err, sizeof(err)) && strstr(err, "out of range"), "tilt 95 (%s)", err);
	json_decref(j);
	j = fake_model();
	json_object_del(json_object_get(json_object_get(j, "devices"), "B"), "k");
	CHECK(sky_map_load(&m, j, err, sizeof(err)) && strstr(err, "B: pmax, k"), "no k (%s)", err);
	json_decref(j);

	printf("test_sky: %d checks, %d failures\n", checks, fails);
	return fails != 0;
}

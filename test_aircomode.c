/* test_aircomode.c - tests of the modes of the aircos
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
#include "aircomode.h"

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

int main(void) {
	const char *names[4] = { "airco_kelderhal", "airco_salon", "airco_voorslaapkamer", "airco_omvormers" };
	int chosen[4], running[4];
	char why[256];
	am_wanted_t w;

	CHECK(am_mode_lookup("dry") == AM_DRY && am_mode_lookup("fan") == -1 &&
			!strcmp(am_mode_name(AM_COOL), "cool"), "names");
	CHECK(am_running(0, "heat") == AM_OFF && am_running(1, "heat") == AM_HEAT &&
			am_running(1, "H") == AM_HEAT && am_running(1, "dry") == AM_DRY &&
			am_running(1, "fan_only") == -1 && am_running(-1, "cool") == -1, "what runs");

	// winter: everything heat or off, the omvormers airco off
	int c1[4] = { AM_HEAT, AM_HEAT, AM_OFF, AM_OFF }, r1[4] = { AM_HEAT, AM_OFF, AM_OFF, AM_OFF };
	memcpy(chosen, c1, sizeof(c1)); memcpy(running, r1, sizeof(r1));
	CHECK(!am_conflict(names, chosen, running, 4, why, sizeof(why)) && !why[0], "winter: fine");

	// summer: the basement drying, two rooms cooling
	int c2[4] = { AM_DRY, AM_COOL, AM_COOL, -1 }, r2[4] = { AM_DRY, AM_COOL, AM_OFF, AM_COOL };
	memcpy(chosen, c2, sizeof(c2)); memcpy(running, r2, sizeof(r2));
	CHECK(!am_conflict(names, chosen, running, 4, why, sizeof(why)), "summer: cool and dry together");

	// the impossible choice: heat in the salon, dry in the basement
	int c3[4] = { AM_DRY, AM_HEAT, AM_OFF, -1 }, r3[4] = { AM_OFF, AM_OFF, AM_OFF, AM_OFF };
	memcpy(chosen, c3, sizeof(c3)); memcpy(running, r3, sizeof(r3));
	CHECK(am_conflict(names, chosen, running, 4, why, sizeof(why)) &&
			strstr(why, "airco_salon is set to heat") && strstr(why, "airco_kelderhal is set to dry"),
			"heat and dry chosen: %s", why);

	// chosen fine, but someone set the omvormers airco to cool by hand
	int c4[4] = { AM_HEAT, AM_HEAT, AM_OFF, -1 }, r4[4] = { AM_HEAT, AM_OFF, AM_OFF, AM_COOL };
	memcpy(chosen, c4, sizeof(c4)); memcpy(running, r4, sizeof(r4));
	CHECK(am_conflict(names, chosen, running, 4, why, sizeof(why)) &&
			strstr(why, "airco_omvormers is cooling"), "a unit cooling by hand: %s", why);

	// what is sent
	am_wanted(AM_HEAT, 1, 20.5, &w);
	CHECK(w.power == 1 && !strcmp(w.mode, "heat") && w.target == 20.5, "heat, the heat pump");
	am_wanted(AM_HEAT, 0, 20.5, &w);
	CHECK(w.power == 0 && !w.mode && strstr(w.why, "gas"), "heat, gas: off");
	am_wanted(AM_HEAT, -1, 20.5, &w);
	CHECK(w.power == 0 && strstr(w.why, "gas"), "heat, unknown: gas");
	am_wanted(AM_HEAT, 1, NAN, &w);
	CHECK(w.power == 0, "heat without a setpoint: gas");
	am_wanted(AM_COOL, 0, 20.5, &w);
	CHECK(w.power == 1 && !strcmp(w.mode, "cool") && isnan(w.target), "cool: its own target");
	am_wanted(AM_DRY, -1, NAN, &w);
	CHECK(w.power == 1 && !strcmp(w.mode, "dry"), "dry");
	am_wanted(AM_OFF, 1, 20.5, &w);
	CHECK(w.power == 0 && !w.mode, "off");
	am_wanted(-1, 1, 20.5, &w);
	CHECK(w.power == 0 && strstr(w.why, "no mode"), "not chosen: off");

	printf("test_aircomode: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}

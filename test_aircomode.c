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
	CHECK(w.power == 1 && !strcmp(w.mode, "cool") && w.target == 20.5, "cool: to the setpoint");
	am_wanted(AM_DRY, -1, NAN, &w);
	CHECK(w.power == 1 && !strcmp(w.mode, "dry"), "dry");
	am_wanted(AM_OFF, 1, 20.5, &w);
	CHECK(w.power == 0 && !w.mode, "off");
	am_wanted(-1, 1, 20.5, &w);
	CHECK(w.power == 0 && strstr(w.why, "no mode"), "not chosen: off");

	// remote control: the basement, three rooms
	{
		double temp[3] = { 19.0, 17.5, NAN }, sp[3] = { 20.0, 18.0, 19.0 };
		am_control_t c;
		am_control(AM_HEAT, temp, sp, 3, 0.5, &c);
		CHECK(c.room == 0 && c.env == 19.0 && c.lo == 19.5 && c.hi == 20.5,
				"heat: the room furthest below its setpoint (1.0 below)");
		am_control(AM_COOL, temp, sp, 3, 0.5, &c);
		CHECK(c.room == 1 && c.env == 17.5 && c.lo == 17.5 && c.hi == 18.5,
				"cool: the room furthest above it (least below), its setpoint +- band");
		am_control(AM_DRY, temp, sp, 3, 0.5, &c);
		CHECK(c.room == 1 && isnan(c.lo) && isnan(c.hi), "dry: no target");
		double t2[2] = { NAN, NAN }, s2[2] = { 20, 20 };
		am_control(AM_HEAT, t2, s2, 2, 0.5, &c);
		CHECK(c.room == -1 && isnan(c.env), "no temperature: nothing");
		double t3[1] = { 21.0 }, s3[1] = { NAN };
		am_control(AM_HEAT, t3, s3, 1, 0.5, &c);
		CHECK(c.room == 0 && c.env == 21.0 && isnan(c.lo), "no setpoint: env only");
	}

	// auto: heat in winter, cool on a hot day when a room is too warm
	{
		double temp[2] = { 23.0, 21.0 }, sp[2] = { 20.0, 20.0 };
		CHECK(am_mode_lookup("auto") == AM_AUTO, "auto is a mode");
		CHECK(am_auto(5.0, 20.0, 2.0, temp, sp, 2, 1, 0) == AM_HEAT, "winter: heat");
		CHECK(am_auto(NAN, 20.0, 2.0, temp, sp, 2, 1, 0) == AM_HEAT, "unknown outside: heat");
		CHECK(am_auto(5.0, 20.0, 2.0, temp, sp, 2, 0, 0) == AM_OFF, "winter, cooling only: off");
		CHECK(am_auto(25.0, 20.0, 2.0, temp, sp, 2, 1, 0) == AM_COOL, "hot, 3 above: cool");
		temp[0] = 21.5;
		CHECK(am_auto(25.0, 20.0, 2.0, temp, sp, 2, 1, 0) == AM_OFF, "hot, 1.5 above: off");
		CHECK(am_auto(25.0, 20.0, 2.0, temp, sp, 2, 1, 1) == AM_COOL, "cooling, until 1 above");
		temp[0] = 20.9;
		temp[1] = 20.5;
		CHECK(am_auto(25.0, 20.0, 2.0, temp, sp, 2, 1, 1) == AM_OFF, "cooled down: off");
	}

	printf("test_aircomode: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}

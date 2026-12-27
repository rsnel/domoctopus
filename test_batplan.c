/* test_batplan.c - the rules of command_from_db and the fuse protection
 * of batplan.c, also in a simulated house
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
#include "batplan.h"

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

static const bp_params_t params = { .max_power = 9000, .limit = 13800,
	.soc_min = 11, .vbat_min = 44.8, .bias = 20 };

/* a house with loads minus solar per phase (W, + consumption) and a
 * cluster delivering battery W in total, evenly over the phases */
static void house(bp_input_t *in, int cmd, double l1, double l2, double l3, double battery) {
	double load[3] = { l1, l2, l3 };

	memset(in, 0, sizeof(*in));
	in->command = cmd;
	in->meter_valid = in->battery_valid = 1;
	in->soc = 60;
	in->vbat = 52;
	in->est_valid = 1;
	in->est_soc = 55;
	for (int k = 0; k < 3; k++) {
		in->battery[k] = battery/3;
		in->grid[k] = load[k] - in->battery[k];
		in->voltage[k] = 230;
		in->allowed[k] = 25;
	}
}

static void plan(const bp_input_t *in, bp_plan_t *o, char *reason) {
	bp_plan(in, &params, o, reason, 256);
}

static void test_names(void) {
	CHECK(bp_command("IDLE") == BP_IDLE, "IDLE");
	CHECK(bp_command("NOCHRG") == BP_NOCHRG, "NOCHRG");
	CHECK(bp_command("idle") == -1, "case matters, as in the script");
	CHECK(bp_command("ZERO,IDLE") == -1, "two rows from GROUP_CONCAT");
	CHECK(bp_command(NULL) == -1, "NULL");
	CHECK(!strcmp(bp_command_name(BP_DISCHARGE), "DISCHARGE"), "name");
	CHECK(!strcmp(bp_command_name(-1), "unknown"), "unknown");
}

/* the rules of the script, the fuses far away */
static void test_script(void) {
	bp_input_t in;
	bp_plan_t o;
	char r[256];

	house(&in, BP_IDLE, 500, 500, 500, 0);
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_IDLE && o.setpoint == 0 && !o.fuse, "%s", r);
	CHECK(!strcmp(o.label, "IDLE"), "%s", o.label);

	house(&in, BP_CHARGE, 500, 500, 500, 0);
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_SETPOINT && o.setpoint == -9000 && !o.fuse, "%s", r);
	CHECK(!strcmp(o.label, "CHARGE"), "%s", o.label);

	house(&in, BP_DISCHARGE, 500, 500, 500, 0);
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_SETPOINT && o.setpoint == 9000 && !o.fuse, "%s", r);

	// ZERO: the estimate is loads and solar + 20
	house(&in, BP_ZERO, 500, 600, 700, 1000);
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_ZERO && o.setpoint == 1820, "%s %.0f", r, o.setpoint);
	CHECK(!strcmp(o.label, "ZERO"), "%s", o.label);

	// NOCHRG: discharging is fine, charging becomes IDLE
	house(&in, BP_NOCHRG, 500, 600, 700, 0);
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_ZERO && o.effective == BP_ZERO, "%s", r);
	CHECK(!strcmp(o.label, "NOCHRG (ZERO)"), "%s", o.label);
	house(&in, BP_NOCHRG, -500, -600, -700, 0);
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_IDLE && o.setpoint == 0, "%s", r);
	CHECK(!strcmp(o.label, "NOCHRG (IDLE)"), "%s", o.label);
	house(&in, BP_NOCHRG, -10, 0, -10, 0); // -20 + 20 = 0: IDLE (-le 0)
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_IDLE, "%s", r);

	// NODISC: charging is fine, discharging becomes IDLE
	house(&in, BP_NODISC, -500, -600, -700, 0);
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_ZERO && o.setpoint == -1780, "%s", r);
	CHECK(!strcmp(o.label, "NODISC (ZERO)"), "%s", o.label);
	house(&in, BP_NODISC, 500, 600, 700, 0);
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_IDLE, "%s", r);
	CHECK(!strcmp(o.label, "NODISC (IDLE)"), "%s", o.label);
	house(&in, BP_NODISC, -10, 0, -10, 0); // 0: IDLE (-ge 0)
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_IDLE, "%s", r);

	// unknown command
	house(&in, -1, 500, 500, 500, 0);
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_IDLE && !strcmp(o.label, "IDLE"), "%s %s", r, o.label);
	CHECK(strstr(r, "not recognized"), "%s", r);

	// no meter: IDLE, the label keeps NODISC
	house(&in, BP_NODISC, -500, -600, -700, 0);
	in.meter_valid = 0;
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_IDLE && !strcmp(o.label, "NODISC (IDLE)"), "%s %s", r, o.label);
	CHECK(isinf(o.lo) && isinf(o.hi), "no range without meter");

	// no battery data
	house(&in, BP_CHARGE, 500, 500, 500, 0);
	in.battery_valid = 0;
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_IDLE && strstr(r, "no data"), "%s", r);
}

static void test_low_battery(void) {
	bp_input_t in;
	bp_plan_t o;
	char r[256];

	house(&in, BP_DISCHARGE, 500, 500, 500, 0);
	in.soc = 11;
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_IDLE && strstr(r, "battery low"), "%s", r);
	CHECK(!strcmp(o.label, "IDLE"), "%s", o.label);

	house(&in, BP_ZERO, 500, 500, 500, 0);
	in.vbat = 44.8;
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_IDLE, "%s", r);

	// our own estimate at the reserve: no discharge, even if the BMS says 60 %
	house(&in, BP_DISCHARGE, 500, 500, 500, 0);
	in.est_low = 1; in.est_soc = 24.9;
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_IDLE && strstr(r, "at the reserve (24.9 %)"), "%s", r);
	house(&in, BP_ZERO, 500, 500, 500, 0);
	in.est_low = 1;
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_IDLE, "ZERO at the reserve: %s", r);
	house(&in, BP_ZERO, -500, -500, -500, 0);
	in.est_low = 1;
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_ZERO && o.setpoint < 0, "charging from solar at the reserve: %s", r);
	// no estimate: no discharge
	house(&in, BP_NOCHRG, 500, 500, 500, 0);
	in.est_valid = 0;
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_IDLE && strstr(r, "no estimate"), "%s", r);
	// the fuses don't force a discharge below the reserve either
	house(&in, BP_IDLE, 7000, 300, 300, 0);
	in.est_low = 1;
	plan(&in, &o, r);
	CHECK(o.setpoint == 0 && o.conflict, "fuse at the reserve: %s", r);

	// charging is fine with a low battery
	house(&in, BP_CHARGE, 500, 500, 500, 0);
	in.soc = 5;
	in.vbat = 44;
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_SETPOINT && o.setpoint == -9000, "%s", r);
	house(&in, BP_ZERO, -500, -500, -500, 0);
	in.soc = 5;
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_ZERO && o.setpoint == -1480, "%s", r);
}

/* below the reserve by the drain: a command that doesn't charge becomes
 * CHARGE at keep_power; one that charges stays */
static void test_keep(void) {
	bp_input_t in;
	bp_plan_t o;
	char r[256];

	house(&in, BP_NODISC, 500, 500, 500, 0);
	in.est_low = 1; in.est_soc = 19.6; in.keep = 1; in.keep_power = 4500;
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_SETPOINT && o.setpoint == -4500 && o.keep && o.effective == BP_CHARGE,
			"keep: NODISC without solar charges: %s", r);
	CHECK(!strcmp(o.label, "CHARGE (reserve)") && strstr(r, "below the reserve (19.6 %)"), "%s %s", o.label, r);
	house(&in, BP_DISCHARGE, 500, 500, 500, 0);
	in.est_low = 1; in.keep = 1; in.keep_power = 4500;
	plan(&in, &o, r);
	CHECK(o.setpoint == -4500 && o.keep, "keep: DISCHARGE below the reserve charges: %s", r);
	house(&in, BP_ZERO, -500, -500, -500, 0);
	in.est_low = 1; in.keep = 1; in.keep_power = 4500;
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_ZERO && !o.keep, "keep: charging from solar already: %s", r);
	house(&in, BP_CHARGE, 500, 500, 500, 0);
	in.keep = 1; in.keep_power = 4500;
	plan(&in, &o, r);
	CHECK(o.setpoint == -9000 && !o.keep, "keep: CHARGE stays at its power: %s", r);
	house(&in, BP_NODISC, 500, 500, 500, 0);
	in.keep = 1; in.keep_power = 4500; in.meter_valid = 0;
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_IDLE && !o.keep, "keep: not without the meter: %s", r);
	house(&in, BP_NODISC, 500, 500, 500, 0);
	in.keep = 1; in.keep_power = 4500; in.est_valid = 0;
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_IDLE && !o.keep, "keep: not without an estimate: %s", r);
}

/* the fuses: 230 V x 25 A = 5750 W per phase */
static void test_fuse(void) {
	bp_input_t in;
	bp_plan_t o;
	char r[256];

	// range: phase k allows S/3 in [other - 5750, other + 5750]
	house(&in, BP_IDLE, 0, 0, 0, 0);
	plan(&in, &o, r);
	CHECK(fabs(o.lo + 17250) < 1e-6 && fabs(o.hi - 17250) < 1e-6, "%.0f..%.0f", o.lo, o.hi);

	// CHARGE with 4 kW on L1: 4000 + 3000 > 5750, at most 1750 more
	// on L1, so charge at most 3*(4000 - 5750) = -5250
	house(&in, BP_CHARGE, 4000, 300, 300, 0);
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_SETPOINT && o.setpoint == -5250 && o.fuse && !o.conflict,
			"%s %.0f", r, o.setpoint);
	CHECK(!strcmp(o.label, "CHARGE"), "the label stays the script's: %s", o.label);

	// already charging at 9000 (3000 per phase): the same answer, the
	// battery is taken out of what the meter sees
	house(&in, BP_CHARGE, 4000, 300, 300, -9000);
	plan(&in, &o, r);
	CHECK(o.setpoint == -5250, "%s %.0f", r, o.setpoint);

	// L1 at 6 kW: even charging 0 is too much, CHARGE becomes a discharge
	house(&in, BP_CHARGE, 6500, 300, 300, 0);
	plan(&in, &o, r);
	CHECK(o.setpoint == 2250 && o.fuse, "%s %.0f", r, o.setpoint);

	// IDLE, L1 at 7 kW: discharge 3*(7000-5750) = 3750
	house(&in, BP_IDLE, 7000, 300, 300, 0);
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_SETPOINT && o.setpoint == 3750 && o.fuse, "%s %.0f", r, o.setpoint);
	CHECK(o.effective == BP_IDLE, "effective stays IDLE");

	// ... but not with an empty battery
	house(&in, BP_IDLE, 7000, 300, 300, 0);
	in.soc = 10;
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_IDLE && o.setpoint == 0 && o.conflict, "%s %.0f", r, o.setpoint);

	// DISCHARGE with 4 kW solar export on L3 (load -4000): 9000/3 more
	// export would be 7000 > 5750: at most 3*(-4000 + 5750) = 5250
	house(&in, BP_DISCHARGE, 300, 300, -4000, 0);
	plan(&in, &o, r);
	CHECK(o.setpoint == 5250 && o.fuse, "%s %.0f", r, o.setpoint);

	// ZERO, unbalanced: L1 7 kW, L2 and L3 -3 kW solar; zero export
	// would be S = 1020, L1 then 7000 - 340 > 5750: setpoint 3750
	house(&in, BP_ZERO, 7000, -3000, -3000, 0);
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_SETPOINT && o.setpoint == 3750, "%s %.0f", r, o.setpoint);
	CHECK(!strcmp(o.label, "ZERO"), "%s", o.label);

	// ZERO within the range: stays ZERO
	house(&in, BP_ZERO, 3000, 1000, 500, 0);
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_ZERO && !o.fuse, "%s", r);

	// NODISC (IDLE) with heavy export on one phase: charge
	house(&in, BP_NODISC, 300, 300, -7000, 0);
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_ZERO, "-6380 is within -16350..-3750: %s", r);
	house(&in, BP_NODISC, 3000, 4000, -7000, 0); // would discharge: IDLE
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_SETPOINT && o.setpoint == -3750 && o.fuse, "%s %.0f", r, o.setpoint);
	CHECK(!strcmp(o.label, "NODISC (IDLE)"), "%s", o.label);

	// no setpoint helps: L1 +7000, L2 -7000; range [3750, -3750]
	house(&in, BP_IDLE, 7000, -7000, 0, 0);
	plan(&in, &o, r);
	CHECK(o.conflict && o.setpoint == 0, "%s %.0f", r, o.setpoint);

	// beyond what the cluster can do
	house(&in, BP_IDLE, 11000, 11000, 11000, 0);
	plan(&in, &o, r);
	CHECK(o.setpoint == 13800 && o.conflict, "%s %.0f", r, o.setpoint);

	// the fuse is warm: allowed 20 A on L2
	house(&in, BP_CHARGE, 300, 4000, 300, 0);
	in.allowed[1] = 20;
	plan(&in, &o, r);
	CHECK(o.setpoint == round(3*(4000 - 4600.0)), "%s %.0f", r, o.setpoint);

	// no meter: no fuse protection (and IDLE)
	house(&in, BP_IDLE, 7000, 300, 300, 0);
	in.meter_valid = 0;
	plan(&in, &o, r);
	CHECK(o.mode == BP_MODE_IDLE && !o.fuse, "%s", r);
}

/* a house where loads change every second and the cluster follows its
 * setpoint (or zero export) within a second: the fuses never see more
 * than they allow, unless no setpoint can help */
static void test_sim(void) {
	bp_input_t in;
	bp_plan_t o;
	char r[256];
	double battery = 0, worst = 0;
	unsigned seed = 1;

	for (int t = 0; t < 20000; t++) {
		double load[3];
		int cmd = (t/500)%BP_COMMANDS;

		for (int k = 0; k < 3; k++) {
			seed = seed*1103515245 + 12345;
			load[k] = ((seed>>8)%14000) - 6000.0; // -6000..8000
		}
		house(&in, cmd, load[0], load[1], load[2], battery);
		in.soc = (t/1000)%3 ? 60 : 8;
		plan(&in, &o, r);
		if (o.mode == BP_MODE_IDLE) battery = 0;
		else if (o.mode == BP_MODE_SETPOINT) battery = o.setpoint;
		else { // zero export, as far as the cluster can
			battery = o.setpoint;
			if (battery > params.limit) battery = params.limit;
			if (battery < -params.limit) battery = -params.limit;
		}
		CHECK(!(battery > 0 && in.soc <= 11), "t=%d discharging an empty battery: %s", t, r);
		if (o.conflict) continue;
		for (int k = 0; k < 3; k++) {
			double g = fabs(load[k] - battery/3);
			if (g > worst) worst = g;
		}
	}
	CHECK(worst <= 5750.5, "worst phase %.0f W", worst);
}

static void test_derate(void) {
	CHECK(bp_derate(13800, NAN, 65, 78, 4000) == 13800, "no temperature: max_power");
	CHECK(bp_derate(13800, 50, 65, 78, 4000) == 13800, "cool: max_power");
	CHECK(bp_derate(13800, 65, 65, 78, 4000) == 13800, "at from: max_power");
	CHECK(bp_derate(13800, 71.5, 65, 78, 4000) == 8900, "halfway: 13800 - 4900 = 8900, %.0f",
			bp_derate(13800, 71.5, 65, 78, 4000));
	CHECK(bp_derate(13800, 70, 65, 78, 4000) == 10000, "100 W steps (10030.8 -> 10000): %.0f",
			bp_derate(13800, 70, 65, 78, 4000));
	CHECK(bp_derate(13800, 78, 65, 78, 4000) == 4000 && bp_derate(13800, 95, 65, 78, 4000) == 4000,
			"at or above to: min_power");
	CHECK(bp_derate(3000, 90, 65, 78, 4000) == 3000, "min_power above max_power: max_power");
	CHECK(bp_derate(9000, 90, 78, 65, 4000) == 9000, "from >= to: no derating");
}

/* a CHARGE or DISCHARGE that doesn't import and export in one quarter */
static void test_follow(void) {
	int f = 0;

	// DISCHARGE 1000 W expecting export: at least 1000 W, a bigger load
	// covered (NOCHRG), with hysteresis
	CHECK(bp_follow(BP_DISCHARGE, BP_FOLLOW_FLOOR, 1000, 400, &f) == BP_DISCHARGE && !f, "floor: a small load, at power");
	CHECK(bp_follow(BP_DISCHARGE, BP_FOLLOW_FLOOR, 1000, 1050, &f) == BP_DISCHARGE && !f, "floor: within the hysteresis");
	CHECK(bp_follow(BP_DISCHARGE, BP_FOLLOW_FLOOR, 1000, 2500, &f) == BP_NOCHRG && f, "floor: a bigger load, covered");
	CHECK(bp_follow(BP_DISCHARGE, BP_FOLLOW_FLOOR, 1000, 950, &f) == BP_NOCHRG && f, "floor: still following within it");
	CHECK(bp_follow(BP_DISCHARGE, BP_FOLLOW_FLOOR, 1000, 850, &f) == BP_DISCHARGE && !f, "floor: back at power");
	// DISCHARGE 1000 W expecting import: at most 1000 W, a smaller load
	// is all (NOCHRG: no export)
	f = 0;
	CHECK(bp_follow(BP_DISCHARGE, BP_FOLLOW_CAP, 1000, 3000, &f) == BP_DISCHARGE && !f, "cap: a big load, at power");
	CHECK(bp_follow(BP_DISCHARGE, BP_FOLLOW_CAP, 1000, 600, &f) == BP_NOCHRG && f, "cap: a smaller load, only that");
	CHECK(bp_follow(BP_DISCHARGE, BP_FOLLOW_CAP, 1000, -500, &f) == BP_NOCHRG && f, "cap: a surplus, nothing (NOCHRG idles)");
	CHECK(bp_follow(BP_DISCHARGE, BP_FOLLOW_CAP, 1000, 1150, &f) == BP_DISCHARGE && !f, "cap: back at power");
	// CHARGE 2000 W: the surplus (-est) the other way round
	f = 0;
	CHECK(bp_follow(BP_CHARGE, BP_FOLLOW_FLOOR, 2000, 500, &f) == BP_CHARGE && !f, "charge floor: a load, at power");
	CHECK(bp_follow(BP_CHARGE, BP_FOLLOW_FLOOR, 2000, -3000, &f) == BP_NODISC && f, "charge floor: a bigger surplus taken");
	CHECK(bp_follow(BP_CHARGE, BP_FOLLOW_FLOOR, 2000, -1800, &f) == BP_CHARGE && !f, "charge floor: back at power");
	f = 0;
	CHECK(bp_follow(BP_CHARGE, BP_FOLLOW_CAP, 2000, -3000, &f) == BP_CHARGE && !f, "charge cap: a big surplus, at power");
	CHECK(bp_follow(BP_CHARGE, BP_FOLLOW_CAP, 2000, -1000, &f) == BP_NODISC && f, "charge cap: a smaller surplus, only that");
	CHECK(bp_follow(BP_CHARGE, BP_FOLLOW_CAP, 2000, 800, &f) == BP_NODISC && f, "charge cap: a load, nothing (NODISC idles)");
	// nothing to follow
	f = 1;
	CHECK(bp_follow(BP_DISCHARGE, BP_FOLLOW_NONE, 1000, 3000, &f) == BP_DISCHARGE && !f, "none: as it was");
	CHECK(bp_follow(BP_IDLE, BP_FOLLOW_FLOOR, 1000, 3000, &f) == BP_IDLE && !f, "IDLE: as it was");
	CHECK(bp_follow(BP_DISCHARGE, BP_FOLLOW_FLOOR, 1000, NAN, &f) == BP_DISCHARGE && !f, "no estimate: as it was");
	CHECK(!strcmp(bp_follow_name(BP_FOLLOW_FLOOR), "at least") && !strcmp(bp_follow_name(BP_FOLLOW_CAP), "at most"), "names");

	// NOCHRG and NODISC do what is meant through bp_plan: the load covered,
	// nothing the other way
	bp_input_t in = { .command = BP_NOCHRG, .meter_valid = 1, .battery_valid = 1,
		.grid = { 800, 800, 900 }, .battery = { 0, 0, 0 }, .voltage = { 230, 230, 230 },
		.allowed = { 25, 25, 25 }, .soc = 60, .vbat = 52, .est_valid = 1, .est_soc = 60 };
	bp_params_t p = { .max_power = 9000, .limit = 13800, .soc_min = 11, .vbat_min = 44.8, .bias = 20 };
	bp_plan_t o;
	char r[512];
	bp_plan(&in, &p, &o, r, sizeof(r));
	CHECK(o.mode == BP_MODE_ZERO && o.effective == BP_ZERO, "NOCHRG with a load: the cluster covers it (%s)", r);
	in.grid[0] = in.grid[1] = in.grid[2] = -800;
	bp_plan(&in, &p, &o, r, sizeof(r));
	CHECK(o.mode == BP_MODE_IDLE, "NOCHRG with a surplus: idle (%s)", r);
	in.command = BP_NODISC;
	bp_plan(&in, &p, &o, r, sizeof(r));
	CHECK(o.mode == BP_MODE_ZERO && o.effective == BP_ZERO, "NODISC with a surplus: taken (%s)", r);
}

int main(void) {
	test_derate();
	test_names();
	test_script();
	test_low_battery();
	test_keep();
	test_fuse();
	test_sim();
	test_follow();
	printf("test_batplan: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}

/* batplan.h - what the battery should do, from the command in the
 * database (like command_from_db) and the main fuses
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
#ifndef INCLUDE_DOMOCTOPUS_BATPLAN_H
#define INCLUDE_DOMOCTOPUS_BATPLAN_H 1

#include <stddef.h>

/* the commands in the table commands:
 * - IDLE: do nothing (40805 On)
 * - CHARGE: charge with max_power
 * - DISCHARGE: discharge with max_power
 * - ZERO: zero export, the cluster keeps the meter at 0 itself (40151 Ina)
 * - NODISC: ZERO while that means charging, else IDLE
 * - NOCHRG: ZERO while that means discharging, else IDLE */
typedef enum { BP_IDLE, BP_CHARGE, BP_DISCHARGE, BP_ZERO, BP_NODISC, BP_NOCHRG,
	BP_COMMANDS } bp_command_t;

/* -1 if unknown */
int bp_command(const char *name);
const char *bp_command_name(int cmd);

/* what to tell the cluster: the modes of battery control (40805/40151/40149) */
typedef enum { BP_MODE_IDLE, BP_MODE_ZERO, BP_MODE_SETPOINT } bp_mode_t;

const char *bp_mode_name(bp_mode_t m);

typedef struct bp_input_s {
	int command;		/* bp_command_t, -1: not recognized */
	int meter_valid;	/* fresh data from the energy meter */
	int battery_valid;	/* fresh data from the battery inverter */
	double grid[3];		/* W per phase, + import */
	double voltage[3];	/* V per phase */
	double battery[3];	/* W per phase, + delivering (discharging) */
	double allowed[3];	/* A per phase, what the fuse allows (fuse_max_current) */
	double soc;		/* % of the BMS (only for its own limit) */
	double vbat;		/* V */
	int est_valid;		/* a fresh estimate of the state of charge (batsoc) */
	int est_low;		/* the estimate is at or below the reserve (with
				   hysteresis, decided by the caller) */
	double est_soc;		/* %, the estimate */
	int keep;		/* below the reserve (the drain): charge at keep_power
				   (with hysteresis, decided by the caller) */
	double keep_power;	/* W AC */
} bp_input_t;

typedef struct bp_params_s {
	double max_power;	/* W, CHARGE and DISCHARGE, e.g. 9000 */
	double limit;		/* W, what the cluster can do, e.g. 13800 */
	double soc_min;		/* %, at or below: no discharge, e.g. 11 */
	double vbat_min;	/* V, at or below: no discharge, e.g. 44.8 */
	double bias;		/* W, added to the estimate of ZERO, e.g. 20 */
} bp_params_t;

typedef struct bp_plan_s {
	bp_mode_t mode;
	double setpoint;	/* W AC, + discharging; ZERO: the estimate */
	double lo, hi;		/* W, the range the fuses allow (total of the cluster) */
	int effective;		/* bp_command_t of what is done: IDLE, CHARGE,
				   DISCHARGE or ZERO (the script's COMMAND) */
	int fuse;		/* 1: the fuses changed the plan */
	int conflict;		/* 1: the fuses can't be protected (lo > hi, or
				   they ask a discharge of an empty battery) */
	int keep;		/* 1: charging to keep the reserve */
	char label[32];		/* like si60h/command of the script, e.g. "NODISC (ZERO)" */
} bp_plan_t;

/* the plan; reason gets a short explanation
 *
 * First as command_from_db: an unknown command or no meter: IDLE; no
 * battery data: CHARGE, DISCHARGE, NODISC and NOCHRG become IDLE (they
 * need the power of the cluster); ZERO, NODISC and NOCHRG use the
 * estimate loads_and_solar = grid + battery + bias; IDLE when it would
 * discharge with soc <= soc_min (the BMS, the Sunny Island misbehaves
 * below 11 %) or vbat <= vbat_min, and also when our own estimate of the
 * state of charge is at the reserve (est_low) or unknown. Below the
 * reserve (keep: the drain took it there) a command that doesn't charge
 * becomes CHARGE at keep_power (label "CHARGE (reserve)").
 *
 * Then the fuses: the cluster spreads its power evenly over the phases,
 * so with S the total of the cluster, phase k carries
 *   g_k = other_k - S/3, other_k = grid_k + battery_k
 * which must stay within +/- the power the fuse allows, P_k = V_k allowed_k
 * (the old commented-out part of the script also took off the reactive
 * power; P1 doesn't measure it, so it is left out: cos phi = 1, a few %
 * too much at cos phi 0.95, within the margin of the fuse model). That gives a range lo <= S <= hi; a plan outside it
 * (IDLE is 0, ZERO is the estimate) becomes SETPOINT at the nearest end.
 * A discharge is never forced on an empty battery (conflict). */
void bp_plan(const bp_input_t *in, const bp_params_t *p, bp_plan_t *out,
		char *reason, size_t size);

/* a CHARGE or DISCHARGE (of the day planner) at power W that doesn't
 * import and export in one quarter (the meter counts both apart, and
 * they cost buy - sell): with est the loads and solar (grid + battery, W,
 * + import, as for ZERO) and the plan's expectation for the quarter:
 * - BP_FOLLOW_FLOOR: the plan expects no import while discharging (the
 *   load below the power, the rest exported) or no export while charging:
 *   at least power; a bigger load (surplus) is covered (taken) as well:
 *   NOCHRG (NODISC) while it is above power
 * - BP_FOLLOW_CAP: the plan expects import while discharging (the load
 *   above the power) or export while charging: at most power; a smaller
 *   load (surplus) is all it does: NOCHRG (NODISC) while it is below power
 * The switch has a hysteresis of BP_FOLLOW_HYST W around power; *following
 * keeps the state (0: at power, 1: following the load), start with 0.
 * Returns the command to do, cmd for others and BP_FOLLOW_NONE. */
typedef enum { BP_FOLLOW_NONE, BP_FOLLOW_FLOOR, BP_FOLLOW_CAP } bp_follow_t;
#define BP_FOLLOW_HYST	100	/* W */
int bp_follow(int cmd, bp_follow_t follow, double power, double est, int *following);
const char *bp_follow_name(bp_follow_t follow);

/* CHARGE and DISCHARGE power by the transformer temperature (the hottest
 * plausible one, NAN: unknown): max_power up to from degrees C, min_power
 * from to degrees C on, linear in between, rounded down to 100 W; never
 * more than max_power; from >= to: no derating */
double bp_derate(double max_power, double temp, double from, double to, double min_power);

#endif /* INCLUDE_DOMOCTOPUS_BATPLAN_H */

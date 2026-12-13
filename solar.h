/* solar.h - how far the solar inverters may produce, from the prices
 * and the main fuses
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
#ifndef INCLUDE_DOMOCTOPUS_SOLAR_H
#define INCLUDE_DOMOCTOPUS_SOLAR_H 1

#include <stddef.h>

/* the regime follows from the prices of the current quarter (all-in,
 * any unit, only the signs matter):
 * - FREE: buy >= 0 and sell >= 0: never limited
 * - NO_EXPORT: buy >= 0, sell < 0: limited so that the grid power,
 *   summed over the phases (the meter nets them), doesn't go below 0:
 *   the limit goes down on export, up when the import is above target,
 *   and holds in between (so a battery that keeps the grid at 0 itself
 *   is not fought)
 * - OFF: buy < 0 and sell < 0: off, except on a phase whose import is
 *   more than its fuse allows: there the inverter(s) of that phase make
 *   up the difference (peak shaving)
 * - UNKNOWN: no price (or buy < 0 with sell >= 0, which can't happen with
 *   fees and taxes): never limited, like FREE
 * Off grid (off_grid: the grid status of the battery inverter is not
 * GriConn) nothing is limited whatever the regime: the Sunny Island
 * regulates the solar inverters itself, by the frequency. */
typedef enum { SOLAR_UNKNOWN, SOLAR_FREE, SOLAR_NO_EXPORT, SOLAR_OFF } solar_regime_t;

solar_regime_t solar_regime(int valid, long long buy, long long sell);
const char *solar_regime_name(solar_regime_t r);

/* a solar inverter; phases: bit k for phase L(k+1), its power is spread
 * evenly over them; rated: W at 100 %; power: what it produces now (W);
 * limit: the result, 0..1 of rated */
typedef struct solar_inverter_s {
	int phases;
	double rated;
	double power;
	double limit;
} solar_inverter_t;

typedef struct solar_input_s {
	solar_regime_t regime;
	int meter_valid;	/* 0: fresh grid data missing, everything 100 % */
	int off_grid;		/* 1: not on the grid (or not known yet), everything 100 % */
	const char *grid_status;	/* for the reason (NULL: not known yet) */
	double grid[3];		/* W per phase, + import */
	double current[3];	/* A per phase (magnitude, the meter's) */
	double voltage[3];	/* V per phase */
	double allowed[3];	/* A per phase, what the fuse allows (fuse_max_current) */
	double target;		/* W, NO_EXPORT: above this import the limit rises, e.g. 50 */
	double dt;		/* s since the previous call */
} solar_input_t;

/* state between calls */
typedef struct solar_control_s {
	solar_regime_t prev;
	double p;		/* NO_EXPORT: the common limit, 0..1 */
} solar_control_t;

/* PI-less integral control of NO_EXPORT: per second the common limit
 * moves by SOLAR_GAIN times the error over the rated power; peak
 * shaving rises at once and falls by at most SOLAR_FALL of rated per
 * second, and adds SOLAR_SHAVE_MARGIN W */
#define SOLAR_GAIN		0.3
#define SOLAR_FALL		0.05
#define SOLAR_SHAVE_MARGIN	100.0

void solar_control_init(solar_control_t *c);

/* the limits of the n inverters from the input; reason gets a short
 * explanation */
void solar_control(solar_control_t *c, const solar_input_t *in,
		solar_inverter_t *inv, int n, char *reason, size_t size);

#endif /* INCLUDE_DOMOCTOPUS_SOLAR_H */

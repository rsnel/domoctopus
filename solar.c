/* solar.c - how far the solar inverters may produce, from the prices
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
#include <stdio.h>
#include "solar.h"

solar_regime_t solar_regime(int valid, long long buy, long long sell) {
	if (!valid) return SOLAR_UNKNOWN;
	if (buy >= 0 && sell >= 0) return SOLAR_FREE;
	if (buy >= 0) return SOLAR_NO_EXPORT;
	if (sell < 0) return SOLAR_OFF;
	return SOLAR_UNKNOWN;	/* buy < 0 <= sell: not possible, don't limit */
}

const char *solar_regime_name(solar_regime_t r) {
	switch (r) {
		case SOLAR_FREE: return "free";
		case SOLAR_NO_EXPORT: return "no export";
		case SOLAR_OFF: return "off";
		default: return "unknown";
	}
}

void solar_control_init(solar_control_t *c) {
	c->prev = SOLAR_UNKNOWN;
	c->p = 1;
}

static double clamp01(double x) {
	return x < 0 ? 0 : x > 1 ? 1 : x;
}

static int nphases(int phases) {
	return !!(phases&1) + !!(phases&2) + !!(phases&4);
}

static void all(solar_inverter_t *inv, int n, double limit) {
	for (int i = 0; i < n; i++) inv[i].limit = limit;
}

/* NO_EXPORT: one common limit for all inverters, so that one in the
 * shade doesn't take a share it can't produce: the integral of the error
 * of the grid power summed over the phases */
static void no_export(solar_control_t *c, const solar_input_t *in,
		solar_inverter_t *inv, int n, char *reason, size_t size) {
	double rated = 0, power = 0, grid = in->grid[0] + in->grid[1] + in->grid[2];

	for (int i = 0; i < n; i++) {
		rated += inv[i].rated;
		power += inv[i].power;
	}
	if (rated <= 0) {
		snprintf(reason, size, "no export: no solar inverters");
		return;
	}

	// start from what they produce now, so the first step is small
	if (c->prev != SOLAR_NO_EXPORT) c->p = clamp01(power/rated);

	// down only on real export, up only above the target import, hold
	// in between: a battery that keeps the grid at 0 itself (ZERO mode)
	// then doesn't make the panels give way
	if (grid < 0) c->p = clamp01(c->p + SOLAR_GAIN*in->dt*grid/rated);
	else if (grid > in->target) c->p = clamp01(c->p + SOLAR_GAIN*in->dt*(grid - in->target)/rated);
	all(inv, n, c->p);
	snprintf(reason, size, "no export: grid %.0f W (%s), common limit %.1f %%", grid,
			grid < 0 ? "export: down" : grid > in->target ? "import above target: up" : "hold",
			100*c->p);
}

/* OFF: 0, except on a phase that imports more than its fuse allows; the
 * load current of that phase is the measured import plus what the solar
 * inverters on it produce now (as a current); the inverters of that
 * phase get the part above the allowed current (plus a margin), as one
 * fraction of their rated power; a limit rises at once and falls slowly */
static void off(solar_control_t *c, const solar_input_t *in,
		solar_inverter_t *inv, int n, char *reason, size_t size) {
	double need[3] = { 0, 0, 0 }, rated[3] = { 0, 0, 0 }, solar[3] = { 0, 0, 0 };
	int len = snprintf(reason, size, "off");

	for (int i = 0; i < n; i++) {
		int k = nphases(inv[i].phases);
		if (!k) continue;
		for (int ph = 0; ph < 3; ph++) if (inv[i].phases & 1<<ph) {
			rated[ph] += inv[i].rated/k;
			solar[ph] += inv[i].power/k;
		}
	}

	for (int ph = 0; ph < 3; ph++) {
		double v = in->voltage[ph] > 100 ? in->voltage[ph] : 230;
		double import = in->grid[ph] >= 0 ? in->current[ph] : -in->current[ph];
		double load = import + solar[ph]/v;

		if (load <= in->allowed[ph]) continue;
		need[ph] = (load - in->allowed[ph])*v + SOLAR_SHAVE_MARGIN;
		if (len >= 0 && (size_t)len < size)
			len += snprintf(reason + len, size - len, ", L%d %.1f A > %.1f A allowed: shave %.0f W%s",
					ph + 1, load, in->allowed[ph], need[ph],
					rated[ph] <= 0 ? " (no solar on it)" : need[ph] > rated[ph] ? " (more than the solar on it)" : "");
	}

	for (int i = 0; i < n; i++) {
		double want = 0, fall;
		for (int ph = 0; ph < 3; ph++)
			if ((inv[i].phases & 1<<ph) && rated[ph] > 0 && need[ph]/rated[ph] > want)
				want = need[ph]/rated[ph];
		want = clamp01(want);

		// coming from another regime the limit starts at 0
		if (c->prev != SOLAR_OFF) inv[i].limit = 0;
		fall = SOLAR_FALL*in->dt;
		if (want >= inv[i].limit) inv[i].limit = want;
		else inv[i].limit = inv[i].limit - fall > want ? inv[i].limit - fall : want;
	}
}

void solar_control(solar_control_t *c, const solar_input_t *in,
		solar_inverter_t *inv, int n, char *reason, size_t size) {
	solar_regime_t r = in->regime;

	if (in->off_grid) {
		// the Sunny Island regulates the solar inverters by the frequency
		all(inv, n, 1);
		snprintf(reason, size, "%s: grid status %s, not limited (off grid the Sunny Island "
				"regulates the solar inverters by the frequency)", solar_regime_name(r),
				in->grid_status ? in->grid_status : "not known yet");
		r = SOLAR_UNKNOWN;	/* start afresh when the grid is back */
	} else if (!in->meter_valid) {
		// fail safe: what the inverters do without control
		all(inv, n, 1);
		snprintf(reason, size, "%s: no fresh grid data, not limited", solar_regime_name(r));
		r = SOLAR_UNKNOWN;	/* start afresh when the data is back */
	} else switch (r) {
		case SOLAR_NO_EXPORT:
			no_export(c, in, inv, n, reason, size);
			break;
		case SOLAR_OFF:
			off(c, in, inv, n, reason, size);
			break;
		case SOLAR_FREE:
			all(inv, n, 1);
			snprintf(reason, size, "free: buy and sell price >= 0, not limited");
			break;
		default:
			all(inv, n, 1);
			snprintf(reason, size, "unknown price, not limited");
			break;
	}

	c->prev = r;
}

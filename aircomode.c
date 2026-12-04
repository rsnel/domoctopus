/* aircomode.c - the mode of every airco (heat, cool, dry, off), chosen in
 * Home Assistant, what is sent to it and the impossible combinations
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
#include <string.h>
#include <math.h>
#include "aircomode.h"

static const char *am_names[AM_MODES] = { "off", "heat", "cool", "dry", "auto" };

const char *am_mode_name(int mode) {
	return mode >= 0 && mode < AM_MODES ? am_names[mode] : "?";
}

int am_mode_lookup(const char *name) {
	for (int m = 0; m < AM_MODES; m++) if (!strcmp(name, am_names[m])) return m;
	return -1;
}

int am_running(int power, const char *mode) {
	if (power == 0) return AM_OFF;
	if (power < 0 || !mode) return -1;
	// Faikin: the names of HA, older versions single letters
	if (!strcmp(mode, "heat") || !strcmp(mode, "H")) return AM_HEAT;
	if (!strcmp(mode, "cool") || !strcmp(mode, "C")) return AM_COOL;
	if (!strcmp(mode, "dry") || !strcmp(mode, "D")) return AM_DRY;
	return -1;
}

int am_auto(double t_out, double cool_from, double margin, const double *temp,
		const double *setpoint, int n, int can_heat, int cooling) {
	if (!isfinite(t_out) || t_out < cool_from) return can_heat ? AM_HEAT : AM_OFF;
	for (int i = 0; i < n; i++) {
		if (!isfinite(temp[i]) || !isfinite(setpoint[i])) continue;
		if (temp[i] >= setpoint[i] + (cooling ? margin/2 : margin)) return AM_COOL;
	}
	return AM_OFF;
}

/* heats, or cools (cool and dry), or neither */
static int am_side(int mode) {
	return mode == AM_HEAT ? 1 : mode == AM_COOL || mode == AM_DRY ? 2 : 0;
}

int am_conflict(const char *const *names, const int *chosen, const int *running, int n,
		char *why, size_t size) {
	int heat = -1, cool = -1;
	const char *heat_what = "", *cool_what = "";

	for (int i = 0; i < n; i++) {
		int c = am_side(chosen[i]), r = am_side(running[i]);
		if (heat < 0 && (c == 1 || r == 1)) {
			heat = i;
			heat_what = c == 1 ? "set to heat" : "heating";
		}
		if (cool < 0 && (c == 2 || r == 2)) {
			cool = i;
			cool_what = c == 2 ? (chosen[i] == AM_DRY ? "set to dry" : "set to cool") :
				running[i] == AM_DRY ? "drying" : "cooling";
		}
	}
	if (heat < 0 || cool < 0) {
		if (size) why[0] = '\0';
		return 0;
	}
	snprintf(why, size, "%s is %s and %s is %s: the outdoor unit can't heat and cool at "
			"the same time", names[heat], heat_what, names[cool], cool_what);
	return 1;
}

void am_wanted(int mode, int heat_pump, double setpoint, am_wanted_t *w) {
	w->power = 0;
	w->mode = NULL;
	w->target = NAN;
	switch (mode) {
	case AM_HEAT:
		if (heat_pump == 1 && isfinite(setpoint)) {
			w->power = 1;
			w->mode = "heat";
			w->target = setpoint;
			w->why = "the heat pump is cheaper than gas";
		} else w->why = heat_pump == 0 ? "gas is cheaper, the gas zones heat" :
			isfinite(setpoint) ? "unknown which is cheaper: gas" : "no setpoint of the room: gas";
		return;
	case AM_COOL:
		w->power = 1;
		w->mode = "cool";
		w->target = setpoint;
		w->why = "chosen";
		return;
	case AM_DRY:
		w->power = 1;
		w->mode = "dry";
		w->why = "chosen";
		return;
	default:
		w->why = mode == AM_OFF ? "chosen" : "no mode chosen";
		return;
	}
}

void am_control(int mode, const double *temp, const double *setpoint, int n, double band,
		am_control_t *ctl) {
	double best = -INFINITY;

	ctl->env = ctl->lo = ctl->hi = NAN;
	ctl->room = -1;
	for (int i = 0; i < n; i++) {
		double x;
		if (!isfinite(temp[i])) continue;
		// without a setpoint the room only counts if nothing else does
		x = !isfinite(setpoint[i]) ? -1e9 : mode == AM_HEAT ? setpoint[i] - temp[i] :
			temp[i] - setpoint[i];
		if (x > best) {
			best = x;
			ctl->room = i;
		}
	}
	if (ctl->room < 0) return;
	ctl->env = temp[ctl->room];
	if ((mode == AM_HEAT || mode == AM_COOL) && isfinite(setpoint[ctl->room])) {
		ctl->lo = setpoint[ctl->room] - band;
		ctl->hi = setpoint[ctl->room] + band;
	}
}

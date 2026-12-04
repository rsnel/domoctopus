/* aircomode.h - the mode of every airco (heat, cool, dry, off), chosen in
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
#ifndef INCLUDE_DOMOCTOPUS_AIRCOMODE_H
#define INCLUDE_DOMOCTOPUS_AIRCOMODE_H 1

#include <stddef.h>

/* the mode chosen for an airco (one select per airco: the basement is
 * one airco for all its rooms); heat: the day planner decides between
 * the heat pump (the airco heats to the setpoint of its room) and gas
 * (the airco is off, the gas zones heat); auto: domoctopus chooses heat,
 * cool or off (am_auto), the default of an airco without a choice */
typedef enum { AM_OFF, AM_HEAT, AM_COOL, AM_DRY, AM_AUTO, AM_MODES } am_mode_t;

const char *am_mode_name(int mode);
int am_mode_lookup(const char *name);	/* -1 if unknown */

/* what the airco reports (Faikin state power, mode): AM_OFF when off,
 * else its mode, -1 for a mode that is neither (fan_only, auto) or not
 * known */
int am_running(int power, const char *mode);

/* the mode for auto: below cool_from C outside (or not known) heat (if
 * one of its rooms is heated, can_heat, otherwise off); from cool_from
 * on cool when a room is at least margin above its setpoint, until all
 * rooms are back at setpoint + margin/2 (cooling: it cooled last time),
 * otherwise off; temp[i], setpoint[i] of its n rooms (NAN: unknown);
 * every auto airco sees the same t_out, so they never heat and cool at
 * the same time */
int am_auto(double t_out, double cool_from, double margin, const double *temp,
		const double *setpoint, int n, int can_heat, int cooling);

/* the outdoor unit (5MXM90N) heats or cools, never both: a conflict is
 * an airco that heats (or is meant to) while another cools or dries;
 * chosen[i]: the mode chosen for airco i (-1: not chosen), running[i]:
 * what it does (am_running); returns 1 and the reason in why on a
 * conflict, 0 if none */
int am_conflict(const char *const *names, const int *chosen, const int *running, int n,
		char *why, size_t size);

/* what to send to an airco: power, its mode (Faikin: heat, cool, dry)
 * and the target temperature (heat, cool: the setpoint; NAN: leave it,
 * the unit keeps its own);
 * heat_pump: the decision of the day planner for this quarter (1 heat
 * pump, 0 gas, -1 unknown: gas), setpoint of its room (NAN: unknown) */
typedef struct am_wanted_s {
	int power;
	const char *mode;	/* NULL when off */
	double target;
	const char *why;
} am_wanted_t;

void am_wanted(int mode, int heat_pump, double setpoint, am_wanted_t *w);

/* remote control of Faikout: command/<name>/control {"env": the room
 * temperature, "target": [min, max]}, sent more often than its timeout;
 * the reference room of an airco that serves more rooms (the basement):
 * heat, the room furthest below its setpoint, cool and dry the one
 * furthest above it; temp[i], setpoint[i] of its n rooms (NAN: unknown);
 * env NAN when no room has a temperature; heat and cool: target the
 * setpoint of that room +- band, dry: no target (lo = hi = NAN, the unit
 * keeps its own) */
typedef struct am_control_s {
	double env, lo, hi;
	int room;		/* index of the reference room, -1: none */
} am_control_t;

void am_control(int mode, const double *temp, const double *setpoint, int n, double band,
		am_control_t *ctl);

#endif /* INCLUDE_DOMOCTOPUS_AIRCOMODE_H */

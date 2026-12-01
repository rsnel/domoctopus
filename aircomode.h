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
 * (the airco is off, the gas zones heat) */
typedef enum { AM_OFF, AM_HEAT, AM_COOL, AM_DRY, AM_MODES } am_mode_t;

const char *am_mode_name(int mode);
int am_mode_lookup(const char *name);	/* -1 if unknown */

/* what the airco reports (Faikin state power, mode): AM_OFF when off,
 * else its mode, -1 for a mode that is neither (fan_only, auto) or not
 * known */
int am_running(int power, const char *mode);

/* the outdoor unit (5MXM90N) heats or cools, never both: a conflict is
 * an airco that heats (or is meant to) while another cools or dries;
 * chosen[i]: the mode chosen for airco i (-1: not chosen), running[i]:
 * what it does (am_running); returns 1 and the reason in why on a
 * conflict, 0 if none */
int am_conflict(const char *const *names, const int *chosen, const int *running, int n,
		char *why, size_t size);

/* what to send to an airco: power, its mode (Faikin: heat, cool, dry)
 * and the target temperature (NAN: leave it, the unit keeps its own);
 * heat_pump: the decision of the day planner for this quarter (1 heat
 * pump, 0 gas, -1 unknown: gas), setpoint of its room (NAN: unknown) */
typedef struct am_wanted_s {
	int power;
	const char *mode;	/* NULL when off */
	double target;
	const char *why;
} am_wanted_t;

void am_wanted(int mode, int heat_pump, double setpoint, am_wanted_t *w);

#endif /* INCLUDE_DOMOCTOPUS_AIRCOMODE_H */

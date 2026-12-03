/* heatloss.h - the heat loss of the house: how much heat it needs per
 * degree of indoor minus outdoor temperature, and the free heat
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
#ifndef INCLUDE_DOMOCTOPUS_HEATLOSS_H
#define INCLUDE_DOMOCTOPUS_HEATLOSS_H 1

/* per day the heat that went into the house: the boiler for heating
 * (its energy x the efficiency) plus the heat pump (its electricity x the
 * COP at the outdoor temperature), against the degree-hours (the indoor
 * minus the outdoor temperature, x hours); a straight line through the
 * heating days
 *
 *   heat (kWh/day) = H x degree-hours - G x 24
 *
 * gives H, the heat loss (kW/K: walls, windows, ventilation), and G, the
 * free heat (kW: people, appliances, sun) on top of what was paid for;
 * the house needs no heating above the balance temperature t_in - G/H */

typedef struct hl_quarter_s {
	long long start;		/* unix time */
	double heat_kwh;		/* the boiler for heating, < 0: unknown */
	double hp_kwh;			/* the heat pump (electricity), < 0: unknown */
	double t_in, t_out;		/* C, NAN: unknown */
} hl_quarter_t;

typedef struct hl_day_s {
	long long start;		/* unix time of local midnight */
	int quarters;			/* complete quarters (scaled up to the day) */
	double gas_heat, hp_heat;	/* kWh of heat */
	double heat;			/* kWh, both */
	double dh;			/* degree-hours, K h */
	double t_in, t_out;		/* C, the means */
} hl_day_t;

typedef struct hl_fit_s {
	double h;			/* kW/K */
	double gains;			/* kW */
	double rms;			/* kWh per day */
	int days;			/* 0: no fit */
} hl_fit_t;

#define HL_MIN_QUARTERS	88		/* a day counts with this many complete quarters */
#define HL_MIN_HEAT	2.0		/* kWh: a heating day */
#define HL_MIN_DAYS	7

/* quarters in the order of time; hp_required: a quarter without the heat
 * pump counter is not complete (there are aircos); eff: of the boiler;
 * cop(t_out); day_start(t): the local midnight of t; at most max days */
int hl_days(const hl_quarter_t *q, int n, double eff, double (*cop)(double t_out),
		int hp_required, long long (*day_start)(long long t), hl_day_t *days, int max);

/* the fit on the heating days; 0, or -1 if too few or no spread */
int hl_fit(const hl_day_t *days, int n, hl_fit_t *f);

/* the heat (kWh) for hours at t_in inside and t_out outside: never < 0 */
double hl_heat(const hl_fit_t *f, double t_in, double t_out, double hours);

/* the balance temperature: above it no heating; NAN without a fit */
double hl_balance(const hl_fit_t *f, double t_in);

#endif /* INCLUDE_DOMOCTOPUS_HEATLOSS_H */

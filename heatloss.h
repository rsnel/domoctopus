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
 *   heat (kWh/day) + inv = H x degree-hours - G x 24 - S x pv
 *
 * gives H, the heat loss (kW/K: walls, windows, ventilation), G, the
 * free heat (kW: people, appliances) on top of what was paid for, and S,
 * the sun: the heat that comes in through the windows per kWh that the
 * solar panels make (pv, kWh/day; the panels measure the sun); without
 * enough days with pv S is 0 and the sun is in G (its mean); inv is the
 * heat of the inverters (their losses, known: not in G); the house needs
 * no heating above the balance temperature t_in - (G + inverters +
 * sun)/H
 *
 * In summer the aircos cool: their electricity x the EER is heat taken
 * out, a negative heat, with negative degree-hours (warmer outside) on
 * the same line; days on both sides pin H down much better than winter
 * days alone, where H and G hardly separate */

typedef struct hl_quarter_s {
	long long start;		/* unix time */
	double heat_kwh;		/* the boiler for heating, < 0: unknown */
	double hp_kwh;			/* the heat pump (electricity), < 0: unknown */
	double cool_kwh;		/* of it while cooling, < 0: unknown (all heating) */
	double inv_kwh;			/* heat of the inverters, < 0: unknown */
	double t_in, t_out;		/* C, NAN: unknown */
	double pv_kwh;			/* the solar panels, < 0: unknown (curtailed) */
} hl_quarter_t;

typedef struct hl_day_s {
	long long start;		/* unix time of local midnight */
	int quarters;			/* complete quarters (scaled up to the day) */
	double gas_heat, hp_heat;	/* kWh of heat */
	double cool_heat;		/* kWh taken out by the aircos */
	double heat;			/* kWh, net: gas_heat + hp_heat - cool_heat */
	double inv;			/* kWh of the inverters, NAN: not every quarter */
	double dh;			/* degree-hours, K h */
	double t_in, t_out;		/* C, the means */
	double pv;			/* kWh of the solar panels, NAN: not every quarter */
} hl_day_t;

typedef struct hl_fit_s {
	double h, h_se;			/* kW/K, its standard error */
	double gains, gains_se;		/* kW */
	double inv;			/* kW, the mean of the inverters on the days (known), 0: not used */
	int inv_days;			/* days with it, 0: not used (in G) */
	int heat_days, cool_days;
	double sun;			/* kWh of heat per kWh of the solar panels, 0: no sun term */
	int sun_days;			/* heating days with pv, 0: fitted without it */
	double rms;			/* kWh per day */
	int days;			/* 0: no fit */
} hl_fit_t;

#define HL_MIN_QUARTERS	88		/* a day counts with this many complete quarters */
#define HL_MIN_HEAT	2.0		/* kWh: a heating day */
#define HL_MIN_DAYS	7

/* 1 a heating day, 2 a cooling day (more out than in), 0 neither */
int hl_kind(const hl_day_t *d);

/* quarters in the order of time; hp_required: a quarter without the heat
 * pump counter is not complete (there are aircos); eff: of the boiler;
 * cop(t_out), eer(t_out) (NULL: no cooling); day_start(t): the local
 * midnight of t; at most max days */
int hl_days(const hl_quarter_t *q, int n, double eff, double (*cop)(double t_out),
		double (*eer)(double t_out), int hp_required, long long (*day_start)(long long t),
		hl_day_t *days, int max);

/* the fit on the heating days from heat_from on (0: all) and the cooling
 * days: with the inverters when at least HL_MIN_DAYS of them have it
 * (then only those), with the sun when at least HL_MIN_DAYS have pv (and
 * it helps: S > 0); 0, or -1 if too few or no spread */
int hl_fit(const hl_day_t *days, int n, long long heat_from, hl_fit_t *f);

/* the heat (kWh) for hours at t_in inside and t_out outside, with pv_kw
 * the mean power of the solar panels in those hours (NAN: unknown, as
 * none): never < 0 */
double hl_heat(const hl_fit_t *f, double t_in, double t_out, double pv_kw, double hours);

/* the same for cooling: the heat to take out (kWh), never < 0 */
double hl_cool(const hl_fit_t *f, double t_in, double t_out, double pv_kw, double hours);

/* the balance temperature (without sun): above it no heating; NAN
 * without a fit */
double hl_balance(const hl_fit_t *f, double t_in);

#endif /* INCLUDE_DOMOCTOPUS_HEATLOSS_H */

/* dayplan.h - the battery commands of the coming quarters, planned from
 * the day-ahead prices and a forecast of the net load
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
#ifndef INCLUDE_DOMOCTOPUS_DAYPLAN_H
#define INCLUDE_DOMOCTOPUS_DAYPLAN_H 1

/* The model, per quarter of an hour (as tools/backtest_sim.py):
 * - E: DC kWh in the battery above the reserve, 0..emax
 * - net: the net load of the house (consumption minus solar), AC kWh,
 *   positive: needed from the grid without the battery
 * - the commands of batplan.h (bp_command_t):
 *   ZERO: discharge for a positive net load, charge for a negative,
 *   NODISC: only the charging of ZERO, NOCHRG: only the discharging,
 *   IDLE: nothing, CHARGE/DISCHARGE: pmax AC from/to the grid
 * - AC to DC and back: eta each way, the battery loses loss kWh DC every
 *   quarter (standby, drain)
 * - the cost of the grid: import x buy, export x sell
 *
 * Dynamic programming over a grid of levels values of E, backwards from
 * the end of the known prices, where every kWh left is worth term_price;
 * the result is a policy: the command for every quarter and every E, so
 * following the policy with the measured E is the same as planning
 * again every quarter (with the same forecast).
 *
 * The margin makes moving energy look more expensive: half of it is
 * added to buy, half of it is taken off sell, so charging from the grid
 * to discharge later only happens if the spread (after the losses) is
 * more than the margin. */

typedef struct dp_params_s {
	double emax;		/* DC kWh between the reserve and full */
	double eta;		/* AC <-> DC, each way */
	double pmax;		/* AC kWh per quarter, CHARGE and DISCHARGE and ZERO */
	double loss;		/* DC kWh per quarter */
	double margin;		/* EUR/kWh */
	int levels;		/* of the grid of E, >= 2 */
	unsigned modes;		/* the allowed commands, bits 1 << bp_command_t */
} dp_params_t;

typedef struct dp_quarter_s {
	double net;		/* AC kWh, forecast */
	double buy, sell;	/* EUR/kWh */
} dp_quarter_t;

typedef struct dp_plan_s {
	int n, levels;
	double emax;
	unsigned char *policy;	/* n x levels commands */
	double value0;		/* the expected cost (EUR, with the margin) from
				   E = 0 at the start, for the tests */
} dp_plan_t;

#define DP_MODES_ALL	0x3f	/* IDLE CHARGE DISCHARGE ZERO NODISC NOCHRG */

/* one quarter: E and the command, returns the new E (not clipped) and
 * the grid (AC kWh, + import) in *grid */
double dp_step(const dp_params_t *p, int cmd, double e, double net, double *grid);

/* the cost of the grid in one quarter */
double dp_cost(double grid, double buy, double sell);

/* the median of buy x eta: what a kWh left at the end is worth */
double dp_term_price(const dp_quarter_t *q, int n, double eta);

/* plan n quarters; 0 or -1 (out of memory, no modes, bad parameters) */
int dp_plan(const dp_params_t *p, const dp_quarter_t *q, int n, double term_price,
		dp_plan_t *out);

/* the command of quarter t at E (the nearest level) */
int dp_command(const dp_plan_t *pl, int t, double e);

void dp_free(dp_plan_t *pl);

#endif /* INCLUDE_DOMOCTOPUS_DAYPLAN_H */

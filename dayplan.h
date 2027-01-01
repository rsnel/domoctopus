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
 * - AC to DC and back: eta each way, or (lossmodel) a loss per direction
 *   that depends on the power: c0 + c1 P + c2 P^2 W at P kW AC (the
 *   inverters and the cells, tools/battery_fit.py); the battery loses
 *   loss kWh DC every quarter (standby, drain)
 * - CHARGE and DISCHARGE at one of nlev powers, frac[l] x pmax (frac[0]:
 *   1): with the loss model slower is more efficient, so on a calm day
 *   it charges slower over more quarters
 * - pulse: below the most efficient power P* = sqrt(c0/c2) kW of a
 *   direction (the fixed loss c0 weighs more at a low power), CHARGE or
 *   DISCHARGE at P* for part of the quarter and idle the rest (the battery
 *   plan does that): the loss is that part of the loss of a quarter at P*,
 *   so a slow CHARGE or DISCHARGE is as efficient as one at P*; only when
 *   the inverter can be idle for the rest: a DISCHARGE without a load in
 *   the forecast (net <= 0, else the battery covers the load all quarter),
 *   a CHARGE without a surplus (net >= 0, else it takes the surplus); with
 *   the inverter running anyway the loss is convex and a steady power is
 *   best
 * - the battery plan never imports and exports in one quarter more than
 *   the plan expects (the meter counts both apart): a DISCHARGE that
 *   expects export covers at least the load, one that expects import
 *   exports nothing; CHARGE the same with the surplus. With the forecast
 *   the battery does a in both cases, so the model needs nothing for it
 * - the cost of the grid: import x buy, export x sell
 *
 * Dynamic programming over a grid of levels values of E, backwards from
 * the end of the known prices, where every kWh left is worth term_price;
 * the result is a policy: the command for every quarter and every E, so
 * following the policy with the measured E is the same as planning
 * again every quarter (with the same forecast).
 *
 * The drain (loss) takes an idle battery below the reserve; with deficit
 * every DC kWh below it costs deficit EUR (more than charging it at any
 * time would), so the plan charges ahead of it in the cheapest quarter it
 * can, at the most efficient power level.
 *
 * The margin makes moving energy look more expensive: half of it is
 * added to buy, half of it is taken off sell, so charging from the grid
 * to discharge later only happens if the spread (after the losses) is
 * more than the margin. */

#define DP_LEVELS_MAX	32	/* fits in the policy: 5 bits */

typedef struct dp_params_s {
	double emax;		/* DC kWh between the reserve and full */
	double eta;		/* AC <-> DC, each way (without lossmodel; with it
				   only for valuing: the term price, dp_within) */
	int lossmodel;		/* 1: lc and ld instead of eta */
	double lc[3], ld[3];	/* W, W/kW, W/kW^2: the loss charging (AC in -
				   DC stored) and discharging (DC taken - AC out)
				   at P kW AC */
	int nlev;		/* powers of CHARGE and DISCHARGE, 1..DP_LEVELS_MAX
				   (0: 1), e.g. 20: 100%, 95%, .. 5% */
	double frac[DP_LEVELS_MAX];	/* of pmax, frac[0] = 1 */
	int pulse;		/* 1: CHARGE and DISCHARGE below P* as P* for part
				   of the quarter (only with lossmodel) */
	double pmax;		/* AC kWh per quarter, CHARGE and DISCHARGE and ZERO */
	double loss;		/* DC kWh per quarter */
	double deficit;		/* EUR per DC kWh below the reserve (E < 0: the
				   drain of an idle battery), so the plan charges
				   in time, at a good moment; 0: E is clipped at 0 */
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
	unsigned char *policy;	/* n x levels commands: bp_command_t | power
				   level << DP_LEVEL_SHIFT */
	double *value;		/* (n + 1) x levels: the expected cost from quarter
				   t at level i, with the margin; row n: the end */
	double value0;		/* the expected cost (EUR, with the margin) from
				   E = 0 at the start, for the tests */
} dp_plan_t;

#define DP_MODES_ALL	0x3f	/* IDLE CHARGE DISCHARGE ZERO NODISC NOCHRG */

/* a command with its power level (CHARGE, DISCHARGE), as in the policy */
#define DP_LEVEL_SHIFT	3
#define DP_CMD(x)	((x) & ((1 << DP_LEVEL_SHIFT) - 1))
#define DP_LEVEL(x)	((x) >> DP_LEVEL_SHIFT)

/* the fraction of pmax of a command with its level (1 for the others) */
double dp_frac(const dp_params_t *p, int cmdl);

/* DC kWh stored from a kWh AC in one quarter, DC kWh taken for a kWh AC
 * out in one quarter (a >= 0) */
double dp_dc_in(const dp_params_t *p, double a);
double dp_dc_out(const dp_params_t *p, double a);

/* AC kWh of a quarter at the most efficient power P* of cmd (BP_CHARGE:
 * lc, BP_DISCHARGE: ld; at most pmax), 0: no pulse (pulse off, no loss
 * model, c0 or c2 is 0, another command); a CHARGE or DISCHARGE below it
 * is done as P* for part of the quarter */
double dp_pulse_ac(const dp_params_t *p, int cmd);
/* DC kWh stored by a CHARGE of a kWh AC in one quarter with the net load
 * net (kWh, + import): dp_dc_in, or with pulse below P* and no surplus
 * (net >= 0) that part of a quarter at P* */
double dp_dc_in_charge(const dp_params_t *p, double a, double net);
/* DC kWh taken by a DISCHARGE of a kWh AC in one quarter with the net load
 * net: dp_dc_out, or with pulse below P* and no load (net <= 0) that part
 * of a quarter at P* */
double dp_dc_out_discharge(const dp_params_t *p, double a, double net);
/* one quarter: E and the command (with its level), returns the new E
 * (not clipped) and the grid (AC kWh, + import) in *grid */
double dp_step(const dp_params_t *p, int cmd, double e, double net, double *grid);

/* the cost of the grid in one quarter */
double dp_cost(double grid, double buy, double sell);

/* what a DC kWh below the reserve costs (deficit): twice the dearest buy
 * price through the losses, more than charging it at any moment */
double dp_deficit_price(const dp_quarter_t *q, int n, double eta);

/* the median of buy x eta: what a kWh left at the end is worth */
double dp_term_price(const dp_quarter_t *q, int n, double eta);

/* plan n quarters; 0 or -1 (out of memory, no modes, bad parameters) */
int dp_plan(const dp_params_t *p, const dp_quarter_t *q, int n, double term_price,
		dp_plan_t *out);

/* the command of quarter t at E (the nearest level of E), without and
 * with its power level */
int dp_command(const dp_plan_t *pl, int t, double e);
int dp_command_full(const dp_plan_t *pl, int t, double e);

/* within a quarter: NOCHRG (the battery supplies the deficit, keeps the
 * surplus out) becomes ZERO (it also stores a passing surplus) when a kWh
 * through the battery (eta^2) is worth more than exporting it and buying
 * it back: sell < buy x eta^2; never with saldering (sell = buy); NODISC
 * stays (the plan keeps the energy, ZERO would give some of it away) */
int dp_within(const dp_params_t *p, int cmd, double buy, double sell);

/* dp_command with dp_within on the prices of quarter t; _full: with its
 * power level */
int dp_command_q(const dp_params_t *p, const dp_plan_t *pl, const dp_quarter_t *q, int t, double e);
int dp_command_qfull(const dp_params_t *p, const dp_plan_t *pl, const dp_quarter_t *q, int t, double e);

/* what extra kWh (AC, extra > 0) of net load in quarter t cost at E,
 * EUR: the best command for the extra load and what is left after it
 * (the value of the plan from quarter t + 1 on); the prices of the
 * quarter without the margin, so this is the price the house pays at
 * the margin: buy when it comes from the grid, sell when it is not
 * exported, what it is worth in the battery when it comes from there */
/* the expected cost (EUR, with the margin) of the plan from its start with
 * e kWh in the battery; NAN without a plan */
double dp_value(const dp_plan_t *pl, double e);
double dp_marginal(const dp_params_t *p, const dp_plan_t *pl, const dp_quarter_t *q, int t,
		double e, double extra);

void dp_free(dp_plan_t *pl);

/* prices after the end of the known ones, from the share of wind and
 * solar in the load (NED): buy = offset of the hour of the day (UTC) +
 * slope x share, fitted by least squares on the known prices (an offset
 * per hour, one slope); sell = buy - the mean of buy - sell; or with
 * more variables (the German wind and solar index): one slope each */
#define DP_FIT_VARS	32
typedef struct dp_pricefit_s {
	double offset[24], slope, spread;	/* slope: slopes[0] */
	double slopes[DP_FIT_VARS];
	int k;			/* variables */
	double rms;		/* EUR/kWh, of the fit */
	int n;			/* quarters it is fitted on, 0: no fit */
} dp_pricefit_t;

/* share, buy, sell, hour (0..23) of n quarters; 0, or -1 if there are not
 * enough (min_n) or an hour has none */
int dp_fit_prices(const double *share, const double *buy, const double *sell, const int *hour,
		int n, int min_n, dp_pricefit_t *f);

double dp_fit_buy(const dp_pricefit_t *f, int hour, double share);

/* the same with k (1..DP_FIT_VARS) variables per quarter, x[i*k + j];
 * -1 also if the variables are (nearly) dependent */
int dp_fit_pricesk(const double *x, int k, const double *buy, const double *sell,
		const int *hour, int n, int min_n, dp_pricefit_t *f);

double dp_fit_buyk(const dp_pricefit_t *f, int hour, const double *x);

/* the same, every quarter with a weight w[i] >= 0 (NULL: 1): weighted
 * least squares (e.g. the same time of year and recent quarters more) */
int dp_fit_pricesw(const double *x, int k, const double *buy, const double *sell,
		const int *hour, const double *w, int n, int min_n, dp_pricefit_t *f);

/* how good the model is on quarters it was not fitted on: fitted on the
 * first quarters, the rms of the last frac of them (EUR/kWh); NAN if it
 * can't be fitted; the quarters in the order of time */
double dp_fit_holdout(const double *x, int k, const double *buy, const double *sell,
		const int *hour, int n, int min_n, double frac);
/* the same with the weights of dp_fit_pricesw for the fit (the error on
 * the last quarters is not weighted) */
double dp_fit_holdoutw(const double *x, int k, const double *buy, const double *sell,
		const int *hour, const double *w, int n, int min_n, double frac);

/* a public holiday in the Netherlands (the days that work like a
 * Sunday for the load): New Year, Easter Monday, King's Day (27 April,
 * the 26th when the 27th is a Sunday), Liberation Day (5 May, every five
 * years), Ascension Day, Whit Monday, Christmas (25, 26 December); y,
 * month 1..12, day 1..31 */
int dp_nl_holiday(int y, int month, int day);

/* the kind of day for the prices: 0 a working day, 1 Saturday, 2 Sunday
 * or a holiday; wday 0 Sunday .. 6 Saturday */
int dp_day_kind(int y, int month, int day, int wday);

/* The kind of day as variables for the prices, by the time of day: the
 * weekend is cheaper by day, hardly at night, and it starts on Friday
 * evening and ends on Monday morning (on average over 2024-2026, ct/kWh
 * against Tuesday-Thursday: Saturday 0 at midnight, -6 at 8:00, -4 in the
 * evening; Sunday -1 at night, -8 at 8:00; Monday -1 until 5:00; Friday
 * -2 in the evening). One variable as a constant per kind of day jumps at
 * midnight; these are tents (piecewise linear, 1 at their hour) of the
 * local hour, every 3 hours:
 *   Saturday 0, 3, .., 24 (9), Sunday or holiday 0, .., 24 (9),
 *   a working day after a Sunday or holiday 0, 3, 6 (to 0 at 9:00),
 *   a working day before a Saturday, Sunday or holiday 15, 18, 21, 24
 *   (from 0 at 12:00);
 * kinds as dp_day_kind of the day before, the day itself and the day
 * after, hour 0 .. 24 local */
#define DP_DAY_VARS	25
void dp_day_vars(int prev, int kind, int next, double hour, double *out);

/* heat pump (1) or gas (0) for n quarters, with lookahead: the cheapest
 * sequence (sum of w[k] times the price of a kWh of heat, hp[k] or
 * gas[k]; w NULL: 1) in which every run lasts at least min_q quarters,
 * except the last one (cut off by the end); cur: the choice in force
 * before quarter 0 (-1: none, free), run0: how many quarters it has
 * already lasted; with equal costs the fewest switches; the choice per
 * quarter in out[], returns the number of switches within out[] (-1: no
 * memory, or no sequence) */
int dp_heat_runs(const double *hp, const double *gas, const double *w, int n,
		int min_q, int cur, int run0, signed char *out);

#endif /* INCLUDE_DOMOCTOPUS_DAYPLAN_H */

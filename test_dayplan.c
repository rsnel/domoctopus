/* test_dayplan.c - tests of the day-ahead battery planner
 *
 * Copyright (C) 2026  Rik Snel <rik@snel.it>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include "batplan.h"
#include "dayplan.h"

static int checks, failures;

#define CHECK(cond, ...) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
		printf(__VA_ARGS__); \
		printf("\n"); \
	} \
} while (0)

static dp_params_t params(void) {
	dp_params_t p = { .emax = 123.8, .eta = 0.926, .pmax = 13.8/4, .loss = 0.025,
		.margin = 0, .levels = 121, .modes = DP_MODES_ALL };
	return p;
}

/* the same as the planner of the backtest (tools/dayplan_ref.py) */
static void test_reference(void) {
	FILE *f = fopen("test_dayplan.ref", "r");
	dp_params_t p = params();
	dp_quarter_t *q;
	char **pol;
	double tp, v0;
	int n, levels, diff = 0;
	dp_plan_t pl;

	CHECK(f, "test_dayplan.ref");
	if (!f) return;
	if (fscanf(f, "%d %d %lf %lf %lf %lf %lf %lf %lf", &n, &levels, &p.emax, &p.eta,
				&p.pmax, &p.loss, &p.margin, &tp, &v0) != 9) {
		CHECK(0, "the header of test_dayplan.ref");
		fclose(f);
		return;
	}
	p.levels = levels;
	q = calloc(n, sizeof(*q));
	pol = calloc(n, sizeof(*pol));
	for (int t = 0; t < n; t++) {
		pol[t] = calloc(levels + 1, 1);
		if (fscanf(f, "%lf %lf %lf %s", &q[t].net, &q[t].buy, &q[t].sell, pol[t]) != 4)
			CHECK(0, "line %d of test_dayplan.ref", t + 2);
	}
	fclose(f);

	CHECK(fabs(dp_term_price(q, n, p.eta) - tp) < 1e-12, "the term price %.15f, not %.15f",
			dp_term_price(q, n, p.eta), tp);
	CHECK(dp_plan(&p, q, n, tp, &pl) == 0, "planned");
	CHECK(fabs(pl.value0 - v0) < 1e-9, "the value %.12f, the reference %.12f", pl.value0, v0);
	for (int t = 0; t < n; t++)
		for (int i = 0; i < levels; i++)
			if (pl.policy[t*levels + i] != pol[t][i] - '0') diff++;
	CHECK(diff == 0, "%d of %d commands differ from the reference", diff, n*levels);
	// the levels are what dp_command looks up
	CHECK(dp_command(&pl, 5, p.emax*30/(levels - 1) + 0.1) == pol[5][30] - '0', "nearest level");
	CHECK(dp_command(&pl, 5, -3) == pol[5][0] - '0', "below 0: level 0");
	CHECK(dp_command(&pl, 5, 1e6) == pol[5][levels - 1] - '0', "above emax: the top");
	CHECK(dp_command(&pl, n, 10) == BP_IDLE, "after the plan: IDLE");
	dp_free(&pl);
	for (int t = 0; t < n; t++) free(pol[t]);
	free(pol);
	free(q);
}

/* a cheap night and an expensive evening, 2 days */
static void day(dp_quarter_t *q, int n, double cheap, double dear, double net) {
	for (int t = 0; t < n; t++) {
		int h = t/4%24;
		q[t].buy = q[t].sell = h < 6 ? cheap : h >= 17 && h < 21 ? dear : (cheap + dear)/2;
		q[t].net = net;
	}
}

static int count(const dp_plan_t *pl, int from, int to, double e, int cmd) {
	int k = 0;
	for (int t = from; t < to; t++) k += dp_command(pl, t, e) == cmd;
	return k;
}

static void test_arbitrage(void) {
	dp_params_t p = params();
	dp_quarter_t q[192];
	dp_plan_t pl;

	// 15 ct against 40 ct: charge in the night, discharge in the evening
	day(q, 192, 0.15, 0.40, 0.2);
	dp_plan(&p, q, 192, dp_term_price(q, 192, p.eta), &pl);
	CHECK(count(&pl, 0, 24, 0, BP_CHARGE) == 24, "empty in the night: charge");
	CHECK(count(&pl, 68, 84, 100, BP_DISCHARGE) == 16, "full in the evening: discharge");
	CHECK(count(&pl, 68, 84, 100, BP_CHARGE) == 0, "never charge when it is dear");
	dp_free(&pl);

	// 30 ct against 33 ct, selling 11 ct below buying (no saldering):
	// after the losses (0.857) nothing to gain
	day(q, 192, 0.30, 0.33, 0.2);
	for (int t = 0; t < 192; t++) q[t].sell -= 0.11;
	dp_plan(&p, q, 192, dp_term_price(q, 192, p.eta), &pl);
	CHECK(count(&pl, 0, 24, 0, BP_CHARGE) == 0, "a spread below the losses: no charging");
	CHECK(count(&pl, 68, 84, 50, BP_DISCHARGE) == 0, "and discharging only via ZERO");
	CHECK(count(&pl, 68, 84, 50, BP_NOCHRG) == 16, "the house from the battery in the evening: NOCHRG");
	// within the quarter (sell 0.22 < 0.33 x 0.857): ZERO
	{
		int k = 0;
		for (int t = 68; t < 84; t++)
			k += dp_command_q(&p, &pl, q, t, 50) == BP_ZERO;
		CHECK(k == 16, "sell below buy x eta^2: NOCHRG becomes ZERO (%d)", k);
	}
	dp_free(&pl);

	// 20 ct against 30 ct: 0.30 x 0.857 = 0.257 > 0.20, but not with 10 ct margin
	day(q, 192, 0.20, 0.30, 0.2);
	dp_plan(&p, q, 192, dp_term_price(q, 192, p.eta), &pl);
	CHECK(count(&pl, 0, 24, 0, BP_CHARGE) > 0, "a spread above the losses: charging");
	dp_free(&pl);
	p.margin = 0.10;
	dp_plan(&p, q, 192, dp_term_price(q, 192, p.eta), &pl);
	CHECK(count(&pl, 0, 24, 0, BP_CHARGE) == 0, "but not above the margin");
	dp_free(&pl);

	// only the 4 modes: never CHARGE or DISCHARGE
	p = params();
	p.modes &= ~(1u << BP_CHARGE | 1u << BP_DISCHARGE);
	// a surplus in the night (call it solar), the house needs it later
	day(q, 192, 0.15, 0.40, 0.5);
	for (int t = 0; t < 192; t++) if (t/4%24 < 6) q[t].net = -1.0;
	dp_plan(&p, q, 192, dp_term_price(q, 192, p.eta), &pl);
	int forbidden = 0;
	for (int t = 0; t < 192; t++)
		for (int i = 0; i < p.levels; i++) {
			int c = pl.policy[t*p.levels + i];
			forbidden += c == BP_CHARGE || c == BP_DISCHARGE;
		}
	CHECK(forbidden == 0, "4 modes: %d times CHARGE or DISCHARGE", forbidden);
	CHECK(count(&pl, 0, 24, 0, BP_NODISC) == 24, "solar surplus when empty: into the battery (NODISC)");
	{	// saldering (sell = buy): ZERO never, also not within the quarter
		int zero = 0;
		for (int t = 0; t < 192; t++)
			for (int i = 0; i < p.levels; i++) {
				zero += pl.policy[t*p.levels + i] == BP_ZERO;
				zero += dp_command_q(&p, &pl, q, t, i*p.emax/(p.levels - 1)) == BP_ZERO;
			}
		CHECK(zero == 0, "saldering: never ZERO (%d)", zero);
	}
	dp_free(&pl);
	// dp_within: only NOCHRG, only when sell < buy x eta^2 (0.857)
	CHECK(dp_within(&p, BP_NOCHRG, 0.30, 0.30) == BP_NOCHRG &&
			dp_within(&p, BP_NOCHRG, 0.30, 0.26) == BP_NOCHRG &&
			dp_within(&p, BP_NOCHRG, 0.30, 0.25) == BP_ZERO &&
			dp_within(&p, BP_NODISC, 0.30, 0.10) == BP_NODISC &&
			dp_within(&p, BP_IDLE, 0.30, 0.10) == BP_IDLE, "dp_within");

	CHECK(dp_plan(&p, q, 0, 0, &pl) == 0 && dp_command(&pl, 0, 0) == BP_IDLE, "nothing known");
	dp_free(&pl);
	p.modes = 0;
	CHECK(dp_plan(&p, q, 10, 0, &pl) == -1, "no modes");
}

/* the drain below the reserve: with deficit the plan charges ahead of it,
 * in the cheapest quarter, at a low (efficient) power level; without, it
 * lets the battery sink */
static void test_deficit(void) {
	dp_params_t p = params();
	dp_quarter_t q[192];
	dp_plan_t pl;

	p.lossmodel = 1;
	p.lc[0] = 29; p.lc[1] = 0; p.lc[2] = 6.68;
	p.ld[0] = 43; p.ld[1] = 1.5; p.ld[2] = 6.84;
	p.nlev = 20;
	for (int l = 0; l < 20; l++) p.frac[l] = 1 - l/20.0;
	// 30 ct, sell 11 ct lower (no arbitrage), 29 ct in quarter 80; idle house
	for (int t = 0; t < 192; t++) {
		q[t].buy = t == 80 ? 0.29 : 0.30;
		q[t].sell = q[t].buy - 0.11;
		q[t].net = 0;
	}
	for (int d = 0; d <= 1; d++) {
		double e = 3, lo = e;	/* 3 kWh: empty after 120 quarters of drain */
		int charged = 0, at80 = 0, lvl = -1, before = 0;
		p.deficit = d ? dp_deficit_price(q, 192, p.eta) : 0;
		dp_plan(&p, q, 192, dp_term_price(q, 192, p.eta), &pl);
		for (int t = 0; t < 192; t++) {
			int cmdl = dp_command_full(&pl, t, fmax(0, e));
			double g;
			if (DP_CMD(cmdl) == BP_CHARGE) {
				charged++;
				if (t == 80) { at80 = 1; lvl = DP_LEVEL(cmdl); }
				if (t < 80) before++;
			}
			e = dp_step(&p, cmdl, e, q[t].net, &g);
			if (e < lo) lo = e;
		}
		printf("  deficit %.3f: %d quarters CHARGE (quarter 80: %d, level %d), lowest %.3f kWh\n",
				p.deficit, charged, at80, lvl, lo);
		if (!d) CHECK(charged == 0 && lo < -1, "no deficit: no charging, the drain takes it below the reserve");
		else {
			CHECK(at80 && !before, "deficit: the first charge in the cheapest quarter before it runs out");
			CHECK(lo > -0.3, "deficit: hardly below the reserve (%.3f kWh)", lo);
			CHECK(lvl > 0, "deficit: not at full power (level %d)", lvl);
		}
		dp_free(&pl);
	}
}

static void test_step(void) {
	dp_params_t p = params();
	double g, e;

	e = dp_step(&p, BP_ZERO, 50, 1.0, &g);
	CHECK(fabs(g) < 1e-12 && fabs(e - (50 - 1/0.926 - 0.025)) < 1e-12, "ZERO covers the house");
	e = dp_step(&p, BP_NOCHRG, 50, -1.0, &g);
	CHECK(g == -1.0 && fabs(e - 49.975) < 1e-12, "NOCHRG exports the surplus");
	e = dp_step(&p, BP_NODISC, 50, 1.0, &g);
	CHECK(g == 1.0 && fabs(e - 49.975) < 1e-12, "NODISC imports for the house");
	e = dp_step(&p, BP_CHARGE, p.emax - 1, 0, &g);
	CHECK(fabs(g - 1/0.926) < 1e-12 && fabs(e - p.emax + 0.025) < 1e-12, "CHARGE until full");
	e = dp_step(&p, BP_DISCHARGE, 0.5, 0, &g);
	CHECK(fabs(g + 0.5*0.926) < 1e-12, "DISCHARGE until empty");
	e = dp_step(&p, BP_ZERO, 50, 10, &g);
	CHECK(fabs(g - (10 - p.pmax)) < 1e-12, "ZERO at most pmax");
}

/* what an extra kWh costs */
static void test_marginal(void) {
	dp_params_t p = params();
	dp_quarter_t q[192];
	dp_plan_t pl;
	double m;

	p.margin = 0.05;
	// flat 30 ct, sell 20 ct: empty, it comes from the grid
	for (int t = 0; t < 192; t++) {
		q[t].buy = 0.30; q[t].sell = 0.20; q[t].net = 0.2;
	}
	dp_plan(&p, q, 192, dp_term_price(q, 192, p.eta), &pl);
	m = dp_marginal(&p, &pl, q, 10, 0, 0.25);
	CHECK(fabs(m - 0.25*0.30) < 1e-9, "empty: buy, %.6f", m/0.25);
	// a surplus of 3 kWh and a full battery: it is not exported
	q[10].net = -3;
	m = dp_marginal(&p, &pl, q, 10, p.emax, 0.25);
	CHECK(fabs(m - 0.25*0.20) < 1e-9, "full, exporting: sell, %.6f", m/0.25);
	dp_free(&pl);

	// a cheap night (15 ct) and a dear evening (40 ct), selling 11 ct
	// lower: in the evening with energy in the battery an extra kWh costs
	// less than buying it, but more than the night price (losses); with
	// sell = buy it would be 40 ct, the battery sells at that anyway
	day(q, 192, 0.15, 0.40, 0.2);
	for (int t = 0; t < 192; t++) q[t].sell -= 0.11;
	dp_plan(&p, q, 192, dp_term_price(q, 192, p.eta), &pl);
	m = dp_marginal(&p, &pl, q, 72, 60, 0.25)/0.25;
	CHECK(m < 0.40 - 1e-6 && m > 0.15, "the evening from the battery: %.4f EUR/kWh", m);
	m = dp_marginal(&p, &pl, q, 72, 0, 0.25)/0.25;
	CHECK(fabs(m - 0.40) < 1e-9, "the evening, empty: the buy price, %.4f", m);
	CHECK(isnan(dp_marginal(&p, &pl, q, 192, 0, 0.25)), "after the plan: NAN");
	dp_free(&pl);
}

/* the prices from the share of wind and solar */
static void test_fit(void) {
	enum { N = 28*96 };
	static double share[N], buy[N], sell[N];
	static int hour[N];
	dp_pricefit_t f;
	unsigned r = 1;

	// buy = 0.20 + 0.05 x (hour in the evening) - 0.30 x share + noise
	for (int i = 0; i < N; i++) {
		r = r*1103515245 + 12345;
		hour[i] = i/4%24;
		share[i] = 0.1 + 0.8*((r >> 8)%1000)/1000.0;
		buy[i] = 0.20 + (hour[i] >= 17 && hour[i] < 21 ? 0.05 : 0) - 0.30*share[i] +
			0.01*(((r >> 4)%100)/100.0 - 0.5);
		sell[i] = buy[i] - 0.11;
	}
	CHECK(dp_fit_prices(share, buy, sell, hour, N, 7*96, &f) == 0, "fitted");
	CHECK(fabs(f.slope + 0.30) < 0.005, "the slope %.4f", f.slope);
	CHECK(fabs(f.offset[3] - 0.20) < 0.003 && fabs(f.offset[18] - 0.25) < 0.003,
			"the hours %.4f %.4f", f.offset[3], f.offset[18]);
	CHECK(fabs(f.spread - 0.11) < 1e-9 && f.rms < 0.004, "spread %.4f, rms %.4f", f.spread, f.rms);
	CHECK(fabs(dp_fit_buy(&f, 18, 0.5) - 0.10) < 0.005, "predicted");
	CHECK(dp_fit_prices(share, buy, sell, hour, 100, 7*96, &f) == -1 && isnan(dp_fit_buy(&f, 3, 0.5)),
			"too few: no fit");
	CHECK(dp_fit_prices(share, buy, sell, hour, 96*7, 96*7, &f) == 0, "a week is enough");
	CHECK(dp_fit_prices(share, buy, sell, hour, 60, 48, &f) == -1, "an hour without quarters");
}

/* more variables: the Dutch share and the German wind and solar index */
static void test_fitk(void) {
	enum { N = 28*96 };
	static double x[3*N], x1[N], xd[2*N], buy[N], sell[N];
	static int hour[N];
	dp_pricefit_t f, g;
	unsigned r = 7;
	double h1, h3;

	// buy = 0.25 - 0.20 share - 0.15 wind_de - 0.05 solar_de + noise
	for (int i = 0; i < N; i++) {
		double sh, w, so;
		r = r*1103515245 + 12345;
		hour[i] = i/4%24;
		sh = 0.1 + 0.8*((r >> 8)%1000)/1000.0;
		r = r*1103515245 + 12345;
		w = ((r >> 8)%1000)/1000.0;
		so = hour[i] >= 8 && hour[i] < 16 ? 0.5*((r >> 4)%100)/100.0 : 0;
		x[3*i] = sh; x[3*i + 1] = w; x[3*i + 2] = so;
		x1[i] = sh;
		xd[2*i] = sh; xd[2*i + 1] = 2*sh;	// dependent
		buy[i] = 0.25 - 0.20*sh - 0.15*w - 0.05*so + 0.01*(((r >> 12)%100)/100.0 - 0.5);
		sell[i] = buy[i] - 0.11;
	}
	CHECK(dp_fit_pricesk(x, 3, buy, sell, hour, N, 7*96, &f) == 0 && f.k == 3, "fitted, 3 variables");
	CHECK(fabs(f.slopes[0] + 0.20) < 0.005 && fabs(f.slopes[1] + 0.15) < 0.005 &&
			fabs(f.slopes[2] + 0.05) < 0.01 && f.slope == f.slopes[0],
			"the slopes %.4f %.4f %.4f", f.slopes[0], f.slopes[1], f.slopes[2]);
	CHECK(fabs(f.offset[3] - 0.25) < 0.003 && f.rms < 0.004, "offset %.4f, rms %.4f", f.offset[3], f.rms);
	{
		double xx[3] = { 0.5, 1, 0 };
		CHECK(fabs(dp_fit_buyk(&f, 3, xx) - (0.25 - 0.10 - 0.15)) < 0.005, "predicted");
	}
	CHECK(dp_fit_pricesk(x1, 1, buy, sell, hour, N, 7*96, &g) == 0 && g.rms > 3*f.rms,
			"the Dutch share alone: worse (rms %.4f against %.4f)", g.rms, f.rms);
	CHECK(dp_fit_prices(x1, buy, sell, hour, N, 7*96, &g) == 0 && fabs(g.slope - g.slopes[0]) < 1e-15 &&
			g.k == 1, "dp_fit_prices is k = 1");
	CHECK(dp_fit_pricesk(xd, 2, buy, sell, hour, N, 7*96, &g) == -1, "dependent variables: no fit");
	// on quarters it has not seen: the German index helps
	h1 = dp_fit_holdout(x1, 1, buy, sell, hour, N, 7*96, 0.25);
	h3 = dp_fit_holdout(x, 3, buy, sell, hour, N, 7*96, 0.25);
	CHECK(isfinite(h1) && isfinite(h3) && h3 < h1/3, "holdout: %.4f with, %.4f without", h3, h1);
	CHECK(isnan(dp_fit_holdout(x, 3, buy, sell, hour, 8*96, 7*96, 0.25)), "holdout: too few to fit");
	CHECK(isnan(dp_fit_holdout(x, 3, buy, sell, hour, N, 7*96, 0)), "holdout: nothing held out");
}

/* the loss model and the power levels */
static void test_levels(void) {
	dp_params_t p = params();
	double lc[3] = { 29, 0, 6.68 }, ld[3] = { 43, 1.5, 6.84 };

	p.lossmodel = 1;
	memcpy(p.lc, lc, sizeof(lc));
	memcpy(p.ld, ld, sizeof(ld));
	p.nlev = 4;
	p.frac[0] = 1; p.frac[1] = 0.75; p.frac[2] = 0.5; p.frac[3] = 0.25;
	p.emax = 30;
	p.loss = 0;
	p.levels = 151;

	// 4 kW for a quarter: 1 kWh AC, the loss (29 + 6.68 x 16)/4000
	CHECK(fabs(dp_dc_in(&p, 1) - (1 - (29 + 6.68*16)/4000)) < 1e-12, "dc in at 4 kW");
	CHECK(fabs(dp_dc_out(&p, 1) - (1 + (43 + 1.5*4 + 6.84*16)/4000)) < 1e-12, "dc out at 4 kW");
	CHECK(dp_dc_in(&p, 3.45)/3.45 < dp_dc_in(&p, 1.725)/1.725, "slower charging is more efficient");
	CHECK(dp_frac(&p, BP_CHARGE | 2 << DP_LEVEL_SHIFT) == 0.5 && dp_frac(&p, BP_ZERO) == 1, "dp_frac");

	// charging from the reserve with room: a CHARGE at half power stores
	// what it takes, the end of the battery limits the AC
	double g, e2 = dp_step(&p, BP_CHARGE | 2 << DP_LEVEL_SHIFT, 0, 0, &g);
	CHECK(fabs(g - 3.45/2) < 1e-12 && fabs(e2 - dp_dc_in(&p, 3.45/2)) < 1e-12, "CHARGE at half power");
	e2 = dp_step(&p, BP_CHARGE, 29.5, 0, &g);
	CHECK(fabs(e2 - 30) < 1e-3 && g < 0.6, "CHARGE until full: %.4f kWh, %.3f AC", e2, g);
	e2 = dp_step(&p, BP_DISCHARGE, 0.5, 0, &g);
	CHECK(fabs(e2) < 1e-3 && g > -0.5, "DISCHARGE until empty: %.4f kWh, %.3f AC", e2, g);

	// a calm day: 16 cheap quarters (0.20) for 10 kWh, then dear (0.30):
	// slower over more quarters instead of 13.8 kW for 3 of them
	enum { N = 48 };
	dp_quarter_t q[N];
	dp_plan_t pl;
	for (int t = 0; t < N; t++) {
		q[t].net = 0;
		q[t].buy = q[t].sell = t < 16 ? 0.20 + 0.0005*t : 0.30;
	}
	p.emax = 10;
	CHECK(dp_plan(&p, q, N, 0.30*0.95, &pl) == 0, "plan, calm day");
	double e = 0, imp = 0, full = 0, slow = 0;
	for (int t = 0; t < 16; t++) {
		int cl = dp_command_full(&pl, t, e);
		if (DP_CMD(cl) == BP_CHARGE) { if (DP_LEVEL(cl)) slow++; else full++; }
		e = dp_step(&p, cl, e, q[t].net, &g);
		imp += g;
	}
	printf("  calm day: %.0f quarters at full power, %.0f slower, %.2f kWh stored for %.2f kWh\n",
			full, slow, e, imp);
	CHECK(slow > full && e > 9, "a calm day: slower charging");
	dp_free(&pl);

	// a tight window: 8 cheap quarters for 20 kWh: 20 steps of 5% cost
	// less than 4 (it can't spread evenly over the window with 4)
	{
		double cost[2];
		for (int t = 0; t < N; t++) q[t].buy = q[t].sell = t < 8 ? 0.20 : 0.40;
		p.emax = 20;
		for (int v = 0; v < 2; v++) {
			dp_params_t pv = p;
			if (v) {
				pv.nlev = 20;
				for (int l = 0; l < 20; l++) pv.frac[l] = 1 - l/20.0;
			}
			CHECK(dp_plan(&pv, q, N, 0.40*0.95, &pl) == 0, "plan, tight window");
			cost[v] = pl.value0;
			dp_free(&pl);
		}
		printf("  tight window: 4 levels %.4f EUR, 20 steps %.4f EUR\n", cost[0], cost[1]);
		CHECK(cost[1] < cost[0] - 0.01, "20 steps of 5%%: cheaper than 4 levels");
		p.emax = 10;
	}

	// one cheap quarter (a dip of 0.15): full power in it
	for (int t = 0; t < N; t++) q[t].buy = q[t].sell = 0.30;
	q[10].buy = q[10].sell = 0.15;
	CHECK(dp_plan(&p, q, N, 0.30*0.95, &pl) == 0, "plan, a dip");
	CHECK(dp_command_full(&pl, 10, 0) == BP_CHARGE, "a deep short dip: full power (%d)",
			dp_command_full(&pl, 10, 0));
	dp_free(&pl);
}

/* pulse: a CHARGE below the most efficient power as that power for part
 * of the quarter */
static void test_pulse(void) {
	dp_params_t p = params();
	double lc[3] = { 29, 0, 6.68 }, ld[3] = { 43, 1.5, 6.84 };

	p.lossmodel = 1;
	memcpy(p.lc, lc, sizeof(lc));
	memcpy(p.ld, ld, sizeof(ld));
	p.nlev = 20;
	for (int l = 0; l < 20; l++) p.frac[l] = 1 - l/20.0;
	p.emax = 30;
	p.loss = 0;
	p.levels = 151;

	CHECK(dp_pulse_ac(&p, BP_CHARGE) == 0, "pulse off: no pulse");
	p.pulse = 1;
	double ap = dp_pulse_ac(&p, BP_CHARGE);
	CHECK(fabs(ap - sqrt(29/6.68)/4) < 1e-12, "P* = sqrt(c0/c2): %.3f kW", 4*ap);
	{
		dp_params_t q = p;
		q.lossmodel = 0;
		CHECK(dp_pulse_ac(&q, BP_CHARGE) == 0, "no loss model: no pulse");
		q = p;
		q.lc[0] = 0;
		CHECK(dp_pulse_ac(&q, BP_CHARGE) == 0, "no fixed loss: no pulse");
		q = p;
		q.pmax = 0.3;
		CHECK(dp_pulse_ac(&q, BP_CHARGE) == 0.3, "P* above pmax: pmax");
	}

	// P* is the most efficient power: per kWh less loss than a bit
	// slower and a bit faster
	double eff = dp_dc_in(&p, ap)/ap;
	CHECK(eff > dp_dc_in(&p, 0.9*ap)/(0.9*ap) && eff > dp_dc_in(&p, 1.1*ap)/(1.1*ap),
			"P* is the most efficient continuous power");
	// below P*: the efficiency of P*, better than continuous
	double a = 0.05*p.pmax;	/* 5 %: 0.69 kW */
	CHECK(fabs(dp_dc_in_charge(&p, a, 0) - a*eff) < 1e-12, "below P*: as P* for a/P* of the quarter");
	CHECK(dp_dc_in_charge(&p, a, 0) > dp_dc_in(&p, a), "below P*: more stored than continuously "
			"(%.4f against %.4f kWh)", dp_dc_in_charge(&p, a, 0), dp_dc_in(&p, a));
	CHECK(dp_dc_in_charge(&p, 2*ap, 0) == dp_dc_in(&p, 2*ap) && dp_dc_in_charge(&p, ap, 0) == dp_dc_in(&p, ap),
			"at and above P*: continuous");
	CHECK(dp_dc_in_charge(&p, 0, 0) == 0, "nothing: nothing");

	// a surplus (CHARGE) or a load (DISCHARGE) keeps the inverter running:
	// no pulse; the other way round it can (a load while charging goes
	// through the grid, not the battery inverter)
	CHECK(dp_dc_in_charge(&p, a, -0.05) == dp_dc_in(&p, a), "CHARGE with a surplus: not pulsed");
	CHECK(dp_dc_in_charge(&p, a, 0.3) == dp_dc_in_charge(&p, a, 0), "CHARGE with a load: pulsed");
	CHECK(dp_dc_out_discharge(&p, a, 0.05) == dp_dc_out(&p, a), "DISCHARGE with a load: not pulsed");
	CHECK(dp_dc_out_discharge(&p, a, -0.3) == dp_dc_out_discharge(&p, a, 0), "DISCHARGE with a surplus: pulsed");
	{
		double g2, e3 = dp_step(&p, BP_DISCHARGE | 19 << DP_LEVEL_SHIFT, 10, 0.1, &g2);
		CHECK(fabs(e3 - (10 - dp_dc_out(&p, a))) < 1e-12 && fabs(g2 - (0.1 - a)) < 1e-12,
				"DISCHARGE at 5 %% with a load: steady");
		e3 = dp_step(&p, BP_CHARGE | 19 << DP_LEVEL_SHIFT, 10, -0.1, &g2);
		CHECK(fabs(e3 - (10 + dp_dc_in(&p, a))) < 1e-12, "CHARGE at 5 %% with a surplus: steady");
	}

	// the step: CHARGE at 5 % pulsed, ZERO (the net load) not
	double g, e2 = dp_step(&p, BP_CHARGE | 19 << DP_LEVEL_SHIFT, 0, 0, &g);
	CHECK(fabs(g - a) < 1e-12 && fabs(e2 - a*eff) < 1e-12, "CHARGE at 5 %%: pulsed");
	e2 = dp_step(&p, BP_ZERO, 0, -a, &g);
	CHECK(fabs(e2 - dp_dc_in(&p, a)) < 1e-12 && fabs(g) < 1e-12, "a surplus (ZERO): not pulsed");
	// the room limits a pulsed CHARGE too
	e2 = dp_step(&p, BP_CHARGE | 19 << DP_LEVEL_SHIFT, 29.95, 0, &g);
	CHECK(fabs(e2 - 30) < 1e-9 && g < a, "a pulsed CHARGE until full: %.4f kWh, %.4f AC", e2, g);

	// DISCHARGE: P* of the discharge loss, sqrt(43/6.84) kW
	double dp_ = dp_pulse_ac(&p, BP_DISCHARGE);
	CHECK(fabs(dp_ - sqrt(43/6.84)/4) < 1e-12, "DISCHARGE: P* = %.3f kW", 4*dp_);
	CHECK(dp_pulse_ac(&p, BP_ZERO) == 0 && dp_pulse_ac(&p, BP_IDLE) == 0, "other commands: no pulse");
	double effo = dp_dc_out(&p, dp_)/dp_;
	CHECK(effo < dp_dc_out(&p, 0.9*dp_)/(0.9*dp_) && effo < dp_dc_out(&p, 1.1*dp_)/(1.1*dp_),
			"DISCHARGE: P* is the most efficient continuous power");
	CHECK(fabs(dp_dc_out_discharge(&p, a, 0) - a*effo) < 1e-12 && dp_dc_out_discharge(&p, a, 0) < dp_dc_out(&p, a),
			"DISCHARGE below P*: less DC taken (%.4f against %.4f kWh)", dp_dc_out_discharge(&p, a, 0),
			dp_dc_out(&p, a));
	CHECK(dp_dc_out_discharge(&p, 2*dp_, 0) == dp_dc_out(&p, 2*dp_), "DISCHARGE above P*: continuous");
	e2 = dp_step(&p, BP_DISCHARGE | 19 << DP_LEVEL_SHIFT, 10, 0, &g);
	CHECK(fabs(g + a) < 1e-12 && fabs(e2 - (10 - a*effo)) < 1e-12, "DISCHARGE at 5 %%: pulsed");
	e2 = dp_step(&p, BP_ZERO, 10, a, &g);
	CHECK(fabs(e2 - (10 - dp_dc_out(&p, a))) < 1e-12, "a deficit (ZERO): not pulsed");
	e2 = dp_step(&p, BP_DISCHARGE | 19 << DP_LEVEL_SHIFT, 0.05, 0, &g);
	CHECK(fabs(e2) < 1e-9 && g > -a, "a pulsed DISCHARGE until empty: %.4f kWh, %.4f AC", e2, g);

	// a plan that wants a little: 2 kWh of room and 16 cheap quarters:
	// with pulse it costs less (the plan knows it stores more per kWh)
	enum { N = 48 };
	dp_quarter_t q[N];
	dp_plan_t pl;
	double cost[2];
	for (int t = 0; t < N; t++) {
		q[t].net = 0;
		q[t].buy = q[t].sell = t < 16 ? 0.20 + 0.0005*t : 0.30;
	}
	p.emax = 2;
	for (int v = 0; v < 2; v++) {
		dp_params_t pv = p;
		pv.pulse = v;
		CHECK(dp_plan(&pv, q, N, 0.30*0.95, &pl) == 0, "plan, a little room");
		cost[v] = pl.value0;
		dp_free(&pl);
	}
	printf("  a little room: %.4f EUR continuous, %.4f EUR pulsed\n", cost[0], cost[1]);
	{	// the expected cost from a state of charge: value0 at 0, in between
		// interpolated, NAN without a plan
		dp_params_t pv = p;
		dp_plan_t pl2;
		CHECK(dp_plan(&pv, q, N, 0.30*0.95, &pl2) == 0, "plan for dp_value");
		CHECK(dp_value(&pl2, 0) == pl2.value0 && dp_value(&pl2, pv.emax) == pl2.value[pl2.levels - 1] &&
				dp_value(&pl2, pv.emax) < dp_value(&pl2, 0), "dp_value: from 0 and full (a full battery saves)");
		double mid = dp_value(&pl2, pv.emax/2);
		CHECK(mid <= dp_value(&pl2, 0) && mid >= dp_value(&pl2, pv.emax), "dp_value: in between");
		dp_free(&pl2);
		CHECK(isnan(dp_value(&pl2, 1)), "dp_value: no plan");
	}
	CHECK(cost[1] < cost[0], "pulsed: cheaper");

	// discharging a little: 2 kWh, dear quarters spread over the day,
	// it can't be charged again
	for (int t = 0; t < N; t++) q[t].buy = q[t].sell = t%4 == 0 ? 0.40 : 0.20;
	p.modes = 1 << BP_IDLE | 1 << BP_DISCHARGE;
	for (int v = 0; v < 2; v++) {
		dp_params_t pv = p;
		pv.pulse = v;
		CHECK(dp_plan(&pv, q, N, 0, &pl) == 0, "plan, a little to discharge");
		cost[v] = pl.value[pl.levels - 1];	/* t = 0, E = emax (2 kWh) */
		dp_free(&pl);
	}
	printf("  a little to discharge: %.4f EUR continuous, %.4f EUR pulsed\n", cost[0], cost[1]);
	CHECK(cost[1] < cost[0], "pulsed DISCHARGE: more earned");
}

static void test_heat_runs(void) {
	// a dip of the heat pump price for 2 quarters among gas: with runs of
	// at least 4 quarters (1 h) the heat pump must be cheaper over the
	// whole hour, not only in the dip
	double hp[12], gas[12];
	signed char out[12];
	int sw;
	for (int k = 0; k < 12; k++) { hp[k] = 0.20; gas[k] = 0.12; }
	hp[4] = hp[5] = 0.10;	// 0.02 cheaper for 2 quarters, 0.08 more for the other 2
	sw = dp_heat_runs(hp, gas, NULL, 12, 4, -1, 0, out);
	int nhp = 0;
	for (int k = 0; k < 12; k++) nhp += out[k];
	CHECK(sw == 0 && nhp == 0, "a short dip that doesn't pay: no switch (%d switches, %d hp)", sw, nhp);
	// a deep dip pays even with the hour: 4 quarters heat pump
	hp[4] = hp[5] = 0.01;
	sw = dp_heat_runs(hp, gas, NULL, 12, 4, -1, 0, out);
	nhp = 0;
	for (int k = 0; k < 12; k++) nhp += out[k];
	CHECK(sw == 2 && nhp == 4 && out[4] && out[5], "a deep dip: an hour of heat pump around it (%d, %d)", sw, nhp);
	// a cheap last 2 quarters: the last run may be short
	for (int k = 0; k < 12; k++) hp[k] = 0.20;
	hp[10] = hp[11] = 0.05;
	sw = dp_heat_runs(hp, gas, NULL, 12, 4, -1, 0, out);
	CHECK(sw == 1 && out[10] && out[11] && !out[9], "at the end a short run is fine");
	// in force: the heat pump for 1 quarter, gas cheaper from now: it
	// stays the heat pump until its hour is full
	hp[10] = hp[11] = 0.20;
	sw = dp_heat_runs(hp, gas, NULL, 12, 4, 1, 1, out);
	CHECK(sw == 1 && out[0] && out[1] && out[2] && !out[3], "the run in force is finished first");
	// in force long enough: switch at once
	sw = dp_heat_runs(hp, gas, NULL, 12, 4, 1, 6, out);
	CHECK(sw == 0 && !out[0] && !out[11], "a full run in force: switch at once");
	// the same prices: never switch
	for (int k = 0; k < 12; k++) hp[k] = gas[k];
	sw = dp_heat_runs(hp, gas, NULL, 12, 4, 0, 0, out);
	CHECK(sw == 0 && !out[0], "equal prices: stay");
	// the plain cheaper choice per quarter without a minimum run
	for (int k = 0; k < 12; k++) hp[k] = k%2 ? 0.10 : 0.20;
	sw = dp_heat_runs(hp, gas, NULL, 12, 1, -1, 0, out);
	CHECK(sw == 11 && out[1] && !out[0], "min_q 1: the cheaper one every quarter");
}

/* weighted: an old regime and a new one, the weights pick the new one */
static void test_weighted(void) {
	enum { N = 96*28 };
	static double x[N], b[N], s[N], w[N];
	static int h[N];
	dp_pricefit_t f;

	for (int i = 0; i < N; i++) {
		x[i] = ((i*7919)%100)/100.0;
		h[i] = i/4%24;
		b[i] = s[i] = (i < N/2 ? 0.30 - 0.20*x[i] : 0.40 - 0.40*x[i]);
		w[i] = i < N/2 ? 0.0 : 1.0;
	}
	CHECK(dp_fit_pricesw(x, 1, b, s, h, w, N, 96, &f) == 0 && fabs(f.slope + 0.40) < 1e-9 &&
			fabs(f.offset[5] - 0.40) < 1e-9 && f.rms < 1e-9, "weighted: only the new regime counts");
	CHECK(dp_fit_pricesw(x, 1, b, s, h, NULL, N, 96, &f) == 0 && fabs(f.slope + 0.30) < 0.02,
			"unweighted: in between (%.3f)", f.slope);
	for (int i = 0; i < N; i++) w[i] = i < N/2 ? 0.1 : 1.0;
	CHECK(dp_fit_pricesw(x, 1, b, s, h, w, N, 96, &f) == 0 && f.slope < -0.37,
			"the old one a little: close to the new (%.3f)", f.slope);
}

static void test_holidays(void) {
	CHECK(dp_nl_holiday(2026, 1, 1) && dp_nl_holiday(2026, 12, 25) && dp_nl_holiday(2026, 12, 26),
			"New Year, Christmas");
	// Easter 2026: 5 April; Easter Monday 6 April, Ascension 14 May, Whit Monday 25 May
	CHECK(dp_nl_holiday(2026, 4, 6) && dp_nl_holiday(2026, 5, 14) && dp_nl_holiday(2026, 5, 25),
			"Easter Monday, Ascension, Whit Monday 2026");
	CHECK(!dp_nl_holiday(2026, 4, 7) && !dp_nl_holiday(2026, 5, 13), "not the days after/before");
	// Easter 2025: 20 April; 2027: 28 March
	CHECK(dp_nl_holiday(2025, 4, 21) && dp_nl_holiday(2025, 5, 29) && dp_nl_holiday(2025, 6, 9),
			"2025: Easter Monday 21 Apr, Ascension 29 May, Whit Monday 9 Jun");
	CHECK(dp_nl_holiday(2027, 3, 29) && dp_nl_holiday(2027, 5, 6) && dp_nl_holiday(2027, 5, 17),
			"2027: Easter Monday 29 Mar, Ascension 6 May, Whit Monday 17 May");
	// King's Day: 27 April 2025 was a Sunday: the 26th
	CHECK(dp_nl_holiday(2025, 4, 26) && !dp_nl_holiday(2025, 4, 27), "King's Day 2025 on the 26th");
	CHECK(dp_nl_holiday(2026, 4, 27) && !dp_nl_holiday(2026, 4, 26), "King's Day 2026 on the 27th");
	CHECK(dp_nl_holiday(2025, 5, 5) && !dp_nl_holiday(2026, 5, 5) && dp_nl_holiday(2030, 5, 5),
			"Liberation Day every five years");
	// 5 Dec 2026 is a Saturday, 6 Dec a Sunday, 7 Dec a Monday
	CHECK(dp_day_kind(2026, 12, 5, 6) == 1 && dp_day_kind(2026, 12, 6, 0) == 2 &&
			dp_day_kind(2026, 12, 7, 1) == 0 && dp_day_kind(2026, 12, 25, 5) == 2,
			"the kinds of day");
}

/* the kind of day by the hour: tents, and a fit of a weekend that is
 * cheaper by day only, without a jump at midnight */
static void test_day_vars(void) {
	double v[DP_DAY_VARS], s;
	int ok = 1;

	for (double h = 0; h < 24; h += 0.25) {
		dp_day_vars(0, 1, 2, h, v);
		s = 0;
		for (int j = 0; j < 9; j++) s += v[j];
		for (int j = 9; j < DP_DAY_VARS; j++) if (v[j] != 0) ok = 0;
		if (fabs(s - 1) > 1e-12) ok = 0;
	}
	CHECK(ok, "Saturday: its tents add up to 1 every hour, nothing else");
	dp_day_vars(0, 1, 2, 7.5, v);
	CHECK(v[2] == 0.5 && v[3] == 0.5, "between 6:00 and 9:00: half of each");
	dp_day_vars(2, 0, 0, 1.5, v);
	CHECK(v[18] == 0.5 && v[19] == 0.5 && v[20] == 0, "Monday 1:30");
	dp_day_vars(2, 0, 0, 9, v);
	s = 0;
	for (int j = 0; j < DP_DAY_VARS; j++) s += fabs(v[j]);
	CHECK(s == 0, "Monday from 9:00: an ordinary day");
	dp_day_vars(0, 0, 1, 12, v);
	s = 0;
	for (int j = 0; j < DP_DAY_VARS; j++) s += fabs(v[j]);
	CHECK(s == 0, "Friday until 12:00: an ordinary day");
	dp_day_vars(0, 0, 1, 23.875, v);
	CHECK(fabs(v[24] - 23.875/3 + 7) < 1e-12 && fabs(v[23] + v[24] - 1) < 1e-12, "Friday 23:52: towards midnight");
	dp_day_vars(1, 2, 0, 5, v);
	CHECK(fabs(v[9 + 1] + v[9 + 2] - 1) < 1e-12 && v[18] == 0, "Sunday 5:00");
	dp_day_vars(2, 0, 1, 3, v);
	CHECK(v[19] == 1 && v[21] == 0, "a working day between a holiday and a Saturday: Monday morning, Friday evening");

	// four weeks of prices: an offset per hour, -6 ct by day (9:00-21:00)
	// on Saturdays and Sundays, ramping in from midnight, 0 at night;
	// the old model (one constant per kind of day) jumps at midnight
	enum { N = 28*96 };
	static double x[N*DP_DAY_VARS], x2[N*2], buy[N], sell[N];
	static int hour[N];
	for (int i = 0; i < N; i++) {
		int d = i/96, wd = (d + 1)%7;	/* day 0 a Monday: wday 1 */
		double h = (i%96)/4.0 + 0.125, we = 0;
		int kind = wd == 0 ? 2 : wd == 6, prev = (wd + 6)%7 == 0 ? 2 : (wd + 6)%7 == 6, next = (wd + 1)%7 == 0 ? 2 : (wd + 1)%7 == 6;
		if (kind) we = h < 9 ? -0.06*h/9 : h < 21 ? -0.06 : -0.06*(24 - h)/3;
		hour[i] = (int)h;
		buy[i] = 0.25 + 0.05*sin(hour[i]/24.0*2*M_PI) + we;	/* an offset per hour */
		sell[i] = buy[i] - 0.1;
		dp_day_vars(prev, kind, next, h, x + i*DP_DAY_VARS);
		x2[2*i] = kind == 1;
		x2[2*i + 1] = kind == 2;
	}
	dp_pricefit_t f, g;
	CHECK(!dp_fit_pricesk(x, DP_DAY_VARS, buy, sell, hour, N, 7*96, &f), "fitted with the kind of day by the hour");
	CHECK(!dp_fit_pricesk(x2, 2, buy, sell, hour, N, 7*96, &g), "and the old way");
	// Friday 23:52 -> Saturday 0:07 (day 4 -> 5), Sunday -> Monday (6 -> 7)
	double jn = 0, jo = 0;
	for (int k = 0; k < 2; k++) {
		int i = (k ? 7 : 5)*96;
		double a = dp_fit_buyk(&f, hour[i - 1], x + (i - 1)*DP_DAY_VARS), b = dp_fit_buyk(&f, hour[i], x + i*DP_DAY_VARS);
		double c = dp_fit_buyk(&g, hour[i - 1], x2 + 2*(i - 1)), e = dp_fit_buyk(&g, hour[i], x2 + 2*i);
		double real = buy[i] - buy[i - 1];
		jn = fmax(jn, fabs(b - a - real));
		jo = fmax(jo, fabs(e - c - real));
	}
	CHECK(jn < 0.0005 && jo > 0.02, "at midnight: the step as in the prices (%.2f ct off; the old way %.1f ct)",
			100*jn, 100*jo);
	CHECK(f.rms < 0.0005 && g.rms > 0.005, "the fit: rms %.2f ct (the old way %.2f)", 100*f.rms, 100*g.rms);
}

int main(void) {
	test_day_vars();
	test_weighted();
	test_holidays();
	test_levels();
	test_pulse();
	test_deficit();
	test_heat_runs();
	test_step();
	test_fit();
	test_fitk();
	test_marginal();
	test_arbitrage();
	test_reference();
	printf("test_dayplan: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}

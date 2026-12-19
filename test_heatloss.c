/* test_heatloss.c - tests of the heat loss of the house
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
#include "heatloss.h"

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

static double cop(double t_out) { return 3.0 + 0.1*t_out; }
static long long utc_day(long long t) { return t - t%86400; }
static double eer(double t_out) { return 8.0 - 0.1*t_out; }

#define DAYS	20
static hl_quarter_t q[DAYS*96];

/* a house of 250 W/K with 400 W free heat, at 20 C inside; outside
 * 0..12 C over the days plus a daily swing; the heat pump does 40 % of
 * the heat when there is any; day 5 misses 6 quarters, day 7 misses 20
 * (too few), day 9 is warm (no heating), the heat pump unknown on day 11 */
static int make(void) {
	const double h = 0.25, g = 0.4;
	long long t0 = 1796083200;	/* 2026-12-01 00:00 UTC */
	int n = 0;

	for (int d = 0; d < DAYS; d++)
		for (int k = 0; k < 96; k++) {
			hl_quarter_t *x = &q[n];
			double out = d == 9 ? 22 : (d%13) + 3*sin(k*2*M_PI/96);
			double p = h*(20 - out) - g;		/* kW of heat */
			if (p < 0) p = 0;
			x->start = t0 + d*86400LL + k*900;
			x->t_in = 20;
			x->t_out = out;
			x->cool_kwh = 0;
			x->inv_kwh = -1;
			x->heat_kwh = 0.6*p/4/0.9;		/* boiler, efficiency 0.9 */
			x->hp_kwh = 0.4*p/4/cop(out);
			if ((d == 5 && k < 6) || (d == 7 && k < 20)) x->t_in = NAN;
			if (d == 11 && k == 50) x->hp_kwh = -1;
			n++;
		}
	return n;
}

int main(void) {
	hl_day_t days[DAYS + 2];
	hl_fit_t f;
	int n = make(), nd;

	nd = hl_days(q, n, 0.9, cop, NULL, 1, utc_day, days, DAYS + 2);
	CHECK(nd == DAYS - 1, "days %d: day 7 has too few quarters", nd);
	CHECK(days[0].start == 1796083200 && days[0].quarters == 96, "day 0");
	CHECK(fabs(days[0].t_in - 20) < 1e-9 && fabs(days[0].t_out) < 1e-9, "the means: in %.3f out %.3f",
			days[0].t_in, days[0].t_out);
	CHECK(fabs(days[0].dh - 20*24) < 1e-6 && fabs(days[0].heat - (0.25*480 - 0.4*24)) < 1e-6,
			"day 0: dh %.3f, heat %.3f", days[0].dh, days[0].heat);
	CHECK(fabs(days[0].hp_heat - 0.4*days[0].heat) < 1e-6, "the heat pump: 40 %% of it");
	CHECK(days[5].quarters == 90 && fabs(days[5].heat - (0.25*days[5].dh - 9.6)) < 0.3,
			"a day with 6 quarters missing: scaled up (%d, %.3f)", days[5].quarters, days[5].heat);
	CHECK(days[8].heat == 0, "the warm day: no heat");	/* day 9, after the missing 7 */
	nd = hl_days(q, n, 0.9, cop, NULL, 1, utc_day, days, 3);
	CHECK(nd == 3, "at most max days");

	nd = hl_days(q, n, 0.9, cop, NULL, 1, utc_day, days, DAYS + 2);
	CHECK(hl_fit(days, nd, 0, &f) == 0, "fitted");
	CHECK(fabs(f.h - 0.25) < 0.01 && fabs(f.gains - 0.4) < 0.05 && f.days == nd - 1,
			"H %.4f kW/K, gains %.3f kW, %d days (the warm one not)", f.h, f.gains, f.days);
	CHECK(f.rms < 1.0, "rms %.3f kWh/day", f.rms);
	CHECK(fabs(hl_balance(&f, 20) - (20 - 0.4/0.25)) < 0.3, "balance %.2f C", hl_balance(&f, 20));
	CHECK(fabs(hl_heat(&f, 20, 4, NAN, 24) - (0.25*16 - 0.4)*24) < 2 && hl_heat(&f, 20, 25, NAN, 24) == 0 &&
			isnan(hl_heat(&f, NAN, 4, NAN, 1)), "the heat for a day");
	CHECK(f.sun == 0 && f.sun_days == 0 && hl_heat(&f, 20, 4, 3, 24) == hl_heat(&f, 20, 4, NAN, 24),
			"no sun in the data (pv 0 every day): without the sun term");

	// without the heat pump counter required: day 11 counts its quarter too
	CHECK(hl_days(q, n, 0.9, cop, NULL, 0, utc_day, days, DAYS + 2) == DAYS - 1, "hp not required");
	// too few days
	CHECK(hl_fit(days, 5, 0, &f) == -1 && f.days == 0 && isnan(hl_balance(&f, 20)) &&
			isnan(hl_heat(&f, 20, 0, NAN, 1)), "5 days: no fit");
	// no spread: all days the same
	{
		hl_day_t same[10];
		for (int i = 0; i < 10; i++) same[i] = days[0];
		CHECK(hl_fit(same, 10, 0, &f) == -1, "no spread: no fit");
	}

	// the sun: 0.3 kWh of heat per kWh of the panels; pv differs per day
	// (independent of the temperature), between 10:00 and 14:00
	{
		int m = 0;
		for (int d = 0; d < DAYS; d++)
			for (int k = 0; k < 96; k++) {
				hl_quarter_t *x = &q[m++];
				double out = (d%13) + 3*sin(k*2*M_PI/96), pv = k >= 40 && k < 56 ? ((d*7)%5)*0.4 : 0;
				double p = 0.25*(20 - out) - 0.4 - 0.3*pv;	/* kW */
				x->t_in = 20;
				x->t_out = out;
				x->pv_kwh = pv/4;
				x->heat_kwh = 0.6*p/4/0.9;
				x->hp_kwh = 0.4*p/4/cop(out);
			}
		q[3*96 + 45].pv_kwh = -1;	/* day 3: one quarter curtailed */
		nd = hl_days(q, n, 0.9, cop, NULL, 1, utc_day, days, DAYS + 2);
		CHECK(nd == DAYS && isnan(days[3].pv) && fabs(days[2].pv - 4*0.4*4) < 1e-9,
				"pv per day: %.2f kWh; unknown with a curtailed quarter", days[2].pv);
		CHECK(hl_fit(days, nd, 0, &f) == 0 && fabs(f.h - 0.25) < 0.005 && fabs(f.gains - 0.4) < 0.02 &&
				fabs(f.sun - 0.3) < 0.01 && f.sun_days == DAYS - 1,
				"with the sun: H %.4f, G %.3f, S %.3f, %d days", f.h, f.gains, f.sun, f.sun_days);
		CHECK(fabs(hl_heat(&f, 20, 4, 1.6, 1) - (0.25*16 - 0.4 - 0.3*1.6)) < 0.01,
				"the heat with 1.6 kW of the panels");
		// the panels say nothing about the heat: no sun term
		for (int i = 0; i < n; i++) q[i].pv_kwh = ((i*37)%11)/40.0*(q[i].heat_kwh > 0);
		for (int i = 0; i < n; i++) {
			double p = 0.25*(20 - q[i].t_out) - 0.4;
			q[i].heat_kwh = 0.6*p/4/0.9;
			q[i].hp_kwh = 0.4*p/4/cop(q[i].t_out);
		}
		nd = hl_days(q, n, 0.9, cop, NULL, 1, utc_day, days, DAYS + 2);
		CHECK(hl_fit(days, nd, 0, &f) == 0 && fabs(f.h - 0.25) < 0.005 && f.sun < 0.02,
				"pv unrelated: S %.4f (sun_days %d)", f.sun, f.sun_days);
	}

	// a winter like now: 12 days of 5..9 C with noise (people, wind):
	// H and G hardly separate; summer days with the aircos cooling (and
	// the inverters known) pin them down
	{
		static hl_quarter_t w[400*96];
		static hl_day_t wd[401];
		const double h = 0.15, g = 0.35, inv = 0.1;	/* kW/K, kW, kW */
		long long t0 = 1782864000;			/* 2026-07-01 */
		int m = 0, nw;
		unsigned seed = 7;
		/* 20 summer days (cooling, 24 C inside, 26..34 C outside), then 12 winter days */
		for (int d = 0; d < 32; d++) {
			int summer = d < 20;
			double base = summer ? 26 + (d*37)%9 : 5 + (d*7)%5;
			seed = seed*1103515245 + 12345;
			double noise = ((int)((seed >> 16)%2001) - 1000)/1000.0*0.35;	/* kW for the day, +-0.35 */
			for (int k = 0; k < 96; k++) {
				hl_quarter_t *x = &w[m++];
				double out = base + 3*sin(k*2*M_PI/96), in = summer ? 24 : 20;
				double p = h*(in - out) - g - inv + noise;	/* kW, < 0: to take out */
				x->start = (summer ? t0 + d*86400LL : t0 + (d + 150)*86400LL) + k*900;
				x->t_in = in;
				x->t_out = out;
				x->pv_kwh = 0;
				x->inv_kwh = inv/4;
				if (p >= 0) {
					x->heat_kwh = p/4/0.9;
					x->hp_kwh = x->cool_kwh = 0;
				} else {
					x->heat_kwh = 0;
					x->hp_kwh = x->cool_kwh = -p/4/eer(out);
				}
			}
		}
		nw = hl_days(w, m, 0.9, cop, eer, 1, utc_day, wd, 401);
		CHECK(nw == 32 && hl_kind(&wd[0]) == 2 && hl_kind(&wd[25]) == 1 && wd[0].heat < -2 &&
				fabs(wd[0].inv - 2.4) < 1e-9, "summer: cooling days (net heat %.1f kWh), the inverters %.2f kWh",
				wd[0].heat, wd[0].inv);
		hl_fit_t fw, fa;
		CHECK(hl_fit(wd + 20, 12, 0, &fw) == 0 && fw.heat_days == 12 && fw.inv_days == 12 && fw.h_se > 0.02,
				"winter alone: H %.0f +- %.0f W/K, G %.0f +- %.0f W (true 150, 350)", 1000*fw.h, 1000*fw.h_se,
				1000*fw.gains, 1000*fw.gains_se);
		CHECK(hl_fit(wd, nw, 0, &fa) == 0 && fa.cool_days == 20 && fa.heat_days == 12 && fabs(fa.h - h) < 0.01 &&
				fabs(fa.gains - g) < 0.08 && fa.h_se < fw.h_se/3 && fabs(fa.inv - inv) < 1e-9,
				"with summer: H %.0f +- %.0f W/K, G %.0f +- %.0f W, inverters %.0f W", 1000*fa.h, 1000*fa.h_se,
				1000*fa.gains, 1000*fa.gains_se, 1000*fa.inv);
		printf("winter alone: H %.0f +- %.0f W/K, G %.0f +- %.0f W; with summer: H %.0f +- %.0f, G %.0f +- %.0f "
				"(true 150, 350)\n", 1000*fw.h, 1000*fw.h_se, 1000*fw.gains, 1000*fw.gains_se, 1000*fa.h,
				1000*fa.h_se, 1000*fa.gains, 1000*fa.gains_se);
		CHECK(fabs(hl_balance(&fa, 20) - (20 - (fa.gains + inv)/fa.h)) < 1e-9, "the balance with the inverters");
		CHECK(hl_heat(&fa, 24, 30, NAN, 24) == 0 && fabs(hl_cool(&fa, 24, 30, NAN, 24) -
				(fa.h*6 + fa.gains + inv)*24) < 1e-9, "cooling needed at 30 C");
		// heating days older than heat_from don't count, cooling days do
		CHECK(hl_fit(wd, nw, wd[31].start, &fa) == 0 && fa.heat_days == 1 && fa.cool_days == 20, "heat_from");
		// the inverters unknown on most days: not used (in G)
		for (int i = 0; i < 26; i++) wd[i].inv = NAN;
		CHECK(hl_fit(wd, nw, 0, &fa) == 0 && fa.inv_days == 0 && fa.inv == 0 && fa.days == 32 &&
				fabs(fa.gains - g - inv) < 0.08, "inverters on 6 days only: in the free heat (%.0f W)", 1000*fa.gains);
	}

	printf("test_heatloss: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}

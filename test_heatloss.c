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

	nd = hl_days(q, n, 0.9, cop, 1, utc_day, days, DAYS + 2);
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
	nd = hl_days(q, n, 0.9, cop, 1, utc_day, days, 3);
	CHECK(nd == 3, "at most max days");

	nd = hl_days(q, n, 0.9, cop, 1, utc_day, days, DAYS + 2);
	CHECK(hl_fit(days, nd, &f) == 0, "fitted");
	CHECK(fabs(f.h - 0.25) < 0.01 && fabs(f.gains - 0.4) < 0.05 && f.days == nd - 1,
			"H %.4f kW/K, gains %.3f kW, %d days (the warm one not)", f.h, f.gains, f.days);
	CHECK(f.rms < 1.0, "rms %.3f kWh/day", f.rms);
	CHECK(fabs(hl_balance(&f, 20) - (20 - 0.4/0.25)) < 0.3, "balance %.2f C", hl_balance(&f, 20));
	CHECK(fabs(hl_heat(&f, 20, 4, 24) - (0.25*16 - 0.4)*24) < 2 && hl_heat(&f, 20, 25, 24) == 0 &&
			isnan(hl_heat(&f, NAN, 4, 1)), "the heat for a day");

	// without the heat pump counter required: day 11 counts its quarter too
	CHECK(hl_days(q, n, 0.9, cop, 0, utc_day, days, DAYS + 2) == DAYS - 1, "hp not required");
	// too few days
	CHECK(hl_fit(days, 5, &f) == -1 && f.days == 0 && isnan(hl_balance(&f, 20)) &&
			isnan(hl_heat(&f, 20, 0, 1)), "5 days: no fit");
	// no spread: all days the same
	{
		hl_day_t same[10];
		for (int i = 0; i < 10; i++) same[i] = days[0];
		CHECK(hl_fit(same, 10, &f) == -1, "no spread: no fit");
	}

	printf("test_heatloss: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}

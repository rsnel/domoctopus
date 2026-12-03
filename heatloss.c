/* heatloss.c - the heat loss of the house: how much heat it needs per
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
#include <math.h>
#include <string.h>
#include "heatloss.h"

int hl_days(const hl_quarter_t *q, int n, double eff, double (*cop)(double t_out),
		int hp_required, long long (*day_start)(long long t), hl_day_t *days, int max) {
	int nd = 0;
	hl_day_t cur = { 0 };
	double sum_in = 0, sum_out = 0;
	int pv_missing = 0;

	for (int i = 0; i <= n; i++) {
		long long ds = i < n ? day_start(q[i].start) : 0;
		if (i == n || (cur.quarters >= 0 && ds != cur.start)) {
			// the day before is finished
			if (cur.start && cur.quarters >= HL_MIN_QUARTERS && nd < max) {
				double s = 96.0/cur.quarters;
				cur.t_in = sum_in/cur.quarters;
				cur.t_out = sum_out/cur.quarters;
				cur.gas_heat *= s;
				cur.hp_heat *= s;
				cur.heat = cur.gas_heat + cur.hp_heat;
				cur.dh *= s;
				cur.pv = pv_missing ? NAN : cur.pv*s;
				days[nd++] = cur;
			}
			if (i == n) break;
			memset(&cur, 0, sizeof(cur));
			cur.start = ds;
			sum_in = sum_out = 0;
			pv_missing = 0;
		}
		const hl_quarter_t *x = &q[i];
		if (x->heat_kwh < 0 || isnan(x->t_in) || isnan(x->t_out) ||
				(hp_required && x->hp_kwh < 0)) continue;
		cur.quarters++;
		cur.gas_heat += x->heat_kwh*eff;
		if (x->hp_kwh > 0) cur.hp_heat += x->hp_kwh*cop(x->t_out);
		cur.dh += (x->t_in - x->t_out)/4;
		if (x->pv_kwh < 0) pv_missing = 1;
		else cur.pv += x->pv_kwh;
		sum_in += x->t_in;
		sum_out += x->t_out;
	}

	return nd;
}

/* least squares heat = a dh + b (+ c pv), on the heating days (with pv
 * when sun); 0, or -1 */
static int hl_solve(const hl_day_t *days, int n, int sun, double *a, double *b, double *c, int *m) {
	double s[3][4] = { { 0 } };	/* normal equations in (a, b, c) */
	int k = sun ? 3 : 2;

	*m = 0;
	for (int i = 0; i < n; i++) {
		double x[3] = { days[i].dh, 1, days[i].pv };
		if (days[i].heat < HL_MIN_HEAT || (sun && isnan(days[i].pv))) continue;
		for (int r = 0; r < k; r++) {
			for (int l = 0; l < k; l++) s[r][l] += x[r]*x[l];
			s[r][3] += x[r]*days[i].heat;
		}
		(*m)++;
	}
	if (*m < HL_MIN_DAYS) return -1;
	// Gauss-Jordan; a (nearly) singular system: no spread
	for (int col = 0; col < k; col++) {
		int p = col;
		for (int r = col + 1; r < k; r++) if (fabs(s[r][col]) > fabs(s[p][col])) p = r;
		if (fabs(s[p][col]) < 1e-9*(1 + fabs(s[0][0]))) return -1;
		for (int l = 0; l < 4; l++) { double t = s[col][l]; s[col][l] = s[p][l]; s[p][l] = t; }
		for (int r = 0; r < k; r++) {
			if (r == col) continue;
			double f = s[r][col]/s[col][col];
			for (int l = col; l < 4; l++) s[r][l] -= f*s[col][l];
		}
	}
	// the spread of dh: with all days the same it is not the heat loss
	{
		double sx = 0, sxx = 0;
		for (int i = 0; i < n; i++) {
			if (days[i].heat < HL_MIN_HEAT || (sun && isnan(days[i].pv))) continue;
			sx += days[i].dh;
			sxx += days[i].dh*days[i].dh;
		}
		if (*m*sxx - sx*sx <= 1e-6*(*m)*sxx) return -1;
	}
	*a = s[0][3]/s[0][0];
	*b = s[1][3]/s[1][1];
	*c = sun ? s[2][3]/s[2][2] : 0;
	return *a > 0 ? 0 : -1;		/* more heat when it is warmer: no fit */
}

int hl_fit(const hl_day_t *days, int n, hl_fit_t *f) {
	double a, b, c = 0, e2 = 0;
	int m, sun = 1;

	memset(f, 0, sizeof(*f));
	// with the sun: only when it makes the heat less (the windows let it in)
	if (hl_solve(days, n, 1, &a, &b, &c, &m) || c >= 0) {
		sun = 0;
		c = 0;
		if (hl_solve(days, n, 0, &a, &b, &c, &m)) return -1;
	}
	f->h = a;
	f->gains = -b/24;
	f->sun = -c;
	f->sun_days = sun ? m : 0;
	for (int i = 0; i < n; i++) {
		if (days[i].heat < HL_MIN_HEAT || (sun && isnan(days[i].pv))) continue;
		double r = days[i].heat - (a*days[i].dh + b + (sun ? c*days[i].pv : 0));
		e2 += r*r;
	}
	f->rms = sqrt(e2/m);
	f->days = m;

	return 0;
}

double hl_heat(const hl_fit_t *f, double t_in, double t_out, double pv_kw, double hours) {
	double p;

	if (!f->days || isnan(t_in) || isnan(t_out)) return NAN;
	p = f->h*(t_in - t_out) - f->gains - (isnan(pv_kw) ? 0 : f->sun*pv_kw);
	return p > 0 ? p*hours : 0;
}

double hl_balance(const hl_fit_t *f, double t_in) {
	return f->days ? t_in - f->gains/f->h : NAN;
}

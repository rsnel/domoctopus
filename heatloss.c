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
				days[nd++] = cur;
			}
			if (i == n) break;
			memset(&cur, 0, sizeof(cur));
			cur.start = ds;
			sum_in = sum_out = 0;
		}
		const hl_quarter_t *x = &q[i];
		if (x->heat_kwh < 0 || isnan(x->t_in) || isnan(x->t_out) ||
				(hp_required && x->hp_kwh < 0)) continue;
		cur.quarters++;
		cur.gas_heat += x->heat_kwh*eff;
		if (x->hp_kwh > 0) cur.hp_heat += x->hp_kwh*cop(x->t_out);
		cur.dh += (x->t_in - x->t_out)/4;
		sum_in += x->t_in;
		sum_out += x->t_out;
	}

	return nd;
}

int hl_fit(const hl_day_t *days, int n, hl_fit_t *f) {
	double sx = 0, sy = 0, sxx = 0, sxy = 0, e2 = 0;
	int m = 0;

	memset(f, 0, sizeof(*f));
	for (int i = 0; i < n; i++) {
		if (days[i].heat < HL_MIN_HEAT) continue;
		sx += days[i].dh;
		sy += days[i].heat;
		sxx += days[i].dh*days[i].dh;
		sxy += days[i].dh*days[i].heat;
		m++;
	}
	if (m < HL_MIN_DAYS || m*sxx - sx*sx <= 1e-9*m*sxx) return -1;
	double a = (m*sxy - sx*sy)/(m*sxx - sx*sx), b = (sy - a*sx)/m;
	if (a <= 0) return -1;		/* more heat when it is warmer: no fit */
	f->h = a;
	f->gains = -b/24;
	for (int i = 0; i < n; i++) {
		if (days[i].heat < HL_MIN_HEAT) continue;
		double r = days[i].heat - (a*days[i].dh + b);
		e2 += r*r;
	}
	f->rms = sqrt(e2/m);
	f->days = m;

	return 0;
}

double hl_heat(const hl_fit_t *f, double t_in, double t_out, double hours) {
	double p;

	if (!f->days || isnan(t_in) || isnan(t_out)) return NAN;
	p = f->h*(t_in - t_out) - f->gains;
	return p > 0 ? p*hours : 0;
}

double hl_balance(const hl_fit_t *f, double t_in) {
	return f->days ? t_in - f->gains/f->h : NAN;
}

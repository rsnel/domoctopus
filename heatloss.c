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
		double (*eer)(double t_out), int hp_required, long long (*day_start)(long long t),
		hl_day_t *days, int max) {
	int nd = 0;
	hl_day_t cur = { 0 };
	double sum_in = 0, sum_out = 0;
	int pv_missing = 0, inv_missing = 0;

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
				cur.cool_heat *= s;
				cur.heat = cur.gas_heat + cur.hp_heat - cur.cool_heat;
				cur.dh *= s;
				cur.pv = pv_missing ? NAN : cur.pv*s;
				cur.inv = inv_missing ? NAN : cur.inv*s;
				days[nd++] = cur;
			}
			if (i == n) break;
			memset(&cur, 0, sizeof(cur));
			cur.start = ds;
			sum_in = sum_out = 0;
			pv_missing = inv_missing = 0;
		}
		const hl_quarter_t *x = &q[i];
		if (x->heat_kwh < 0 || isnan(x->t_in) || isnan(x->t_out) ||
				(hp_required && x->hp_kwh < 0)) continue;
		cur.quarters++;
		cur.gas_heat += x->heat_kwh*eff;
		if (x->hp_kwh > 0) {
			// the cooling part (known, and with an EER) goes out of the house
			double cool = eer && x->cool_kwh > 0 ? (x->cool_kwh < x->hp_kwh ? x->cool_kwh : x->hp_kwh) : 0;
			cur.hp_heat += (x->hp_kwh - cool)*cop(x->t_out);
			if (cool > 0) cur.cool_heat += cool*eer(x->t_out);
		}
		cur.dh += (x->t_in - x->t_out)/4;
		if (x->pv_kwh < 0) pv_missing = 1;
		else cur.pv += x->pv_kwh;
		if (x->inv_kwh < 0) inv_missing = 1;
		else cur.inv += x->inv_kwh;
		sum_in += x->t_in;
		sum_out += x->t_out;
	}

	return nd;
}

int hl_kind(const hl_day_t *d) {
	double in = d->gas_heat + d->hp_heat;
	if (d->cool_heat >= HL_MIN_HEAT && d->cool_heat > in) return 2;
	return in >= HL_MIN_HEAT ? 1 : 0;
}

/* the days of the fit */
static int hl_use(const hl_day_t *d, long long heat_from, int sun, int inv) {
	int k = hl_kind(d);
	if (!k || (k == 1 && d->start < heat_from)) return 0;
	if (sun && isnan(d->pv)) return 0;
	if (inv && isnan(d->inv)) return 0;
	return 1;
}

/* least squares heat (+ inv) = a dh + b (+ c pv) on the days of the fit;
 * the inverse of the normal matrix for the standard errors (the sum of
 * squared residuals into *ssr); 0, or -1 */
static int hl_solve(const hl_day_t *days, int n, long long heat_from, int sun, int inv, double p[3],
		double cov[3][3], double *ssr, int *m) {
	double s[3][3] = { { 0 } }, rhs[3] = { 0 }, a[3][6];
	int k = sun ? 3 : 2;

	*m = 0;
	for (int i = 0; i < n; i++) {
		double x[3] = { days[i].dh, 1, days[i].pv }, y = days[i].heat + (inv ? days[i].inv : 0);
		if (!hl_use(&days[i], heat_from, sun, inv)) continue;
		for (int r = 0; r < k; r++) {
			for (int l = 0; l < k; l++) s[r][l] += x[r]*x[l];
			rhs[r] += x[r]*y;
		}
		(*m)++;
	}
	if (*m < HL_MIN_DAYS) return -1;
	// the spread of dh: with all days the same it is not the heat loss
	{
		double sx = 0, sxx = 0;
		for (int i = 0; i < n; i++) {
			if (!hl_use(&days[i], heat_from, sun, inv)) continue;
			sx += days[i].dh;
			sxx += days[i].dh*days[i].dh;
		}
		if (*m*sxx - sx*sx <= 1e-6*(*m)*sxx) return -1;
	}
	// Gauss-Jordan on [S | I]: the inverse; a (nearly) singular system: no spread
	for (int r = 0; r < k; r++)
		for (int l = 0; l < 2*k; l++) a[r][l] = l < k ? s[r][l] : l - k == r;
	for (int col = 0; col < k; col++) {
		int piv = col;
		for (int r = col + 1; r < k; r++) if (fabs(a[r][col]) > fabs(a[piv][col])) piv = r;
		if (fabs(a[piv][col]) < 1e-9*(1 + fabs(s[0][0]))) return -1;
		for (int l = 0; l < 2*k; l++) { double t = a[col][l]; a[col][l] = a[piv][l]; a[piv][l] = t; }
		double d = a[col][col];
		for (int l = 0; l < 2*k; l++) a[col][l] /= d;
		for (int r = 0; r < k; r++) {
			if (r == col) continue;
			double f = a[r][col];
			for (int l = 0; l < 2*k; l++) a[r][l] -= f*a[col][l];
		}
	}
	for (int r = 0; r < 3; r++) {
		p[r] = 0;
		for (int l = 0; l < 3; l++) cov[r][l] = r < k && l < k ? a[r][k + l] : 0;
		for (int l = 0; l < k && r < k; l++) p[r] += a[r][k + l]*rhs[l];
	}
	*ssr = 0;
	for (int i = 0; i < n; i++) {
		if (!hl_use(&days[i], heat_from, sun, inv)) continue;
		double e = days[i].heat + (inv ? days[i].inv : 0) - (p[0]*days[i].dh + p[1] + (sun ? p[2]*days[i].pv : 0));
		*ssr += e*e;
	}
	return p[0] > 0 ? 0 : -1;		/* more heat when it is warmer: no fit */
}

int hl_fit(const hl_day_t *days, int n, long long heat_from, hl_fit_t *f) {
	double p[3], cov[3][3], ssr;
	int m, sun = 1, inv = 0, ni = 0;

	memset(f, 0, sizeof(*f));
	// the inverters: when enough days have them (then only those days)
	for (int i = 0; i < n; i++) if (hl_use(&days[i], heat_from, 0, 1)) ni++;
	inv = ni >= HL_MIN_DAYS;
	// with the sun: only when it makes the heat less (the windows let it in)
	if (hl_solve(days, n, heat_from, 1, inv, p, cov, &ssr, &m) || p[2] >= 0) {
		sun = 0;
		if (hl_solve(days, n, heat_from, 0, inv, p, cov, &ssr, &m)) return -1;
	}
	int k = sun ? 3 : 2;
	double s2 = m > k ? ssr/(m - k) : 0;
	f->h = p[0];
	f->h_se = sqrt(s2*cov[0][0]);
	f->gains = -p[1]/24;
	f->gains_se = sqrt(s2*cov[1][1])/24;
	f->sun = sun ? -p[2] : 0;
	f->sun_days = sun ? m : 0;
	f->rms = sqrt(ssr/m);
	f->days = m;
	for (int i = 0; i < n; i++) {
		if (!hl_use(&days[i], heat_from, sun, inv)) continue;
		if (hl_kind(&days[i]) == 2) f->cool_days++;
		else f->heat_days++;
		if (inv) f->inv += days[i].inv;
	}
	if (inv) {
		f->inv /= 24.0*m;	/* kWh a day -> kW */
		f->inv_days = m;
	}
	return 0;
}

/* the power (kW) the house needs, + heating, - cooling */
static double hl_power(const hl_fit_t *f, double t_in, double t_out, double pv_kw) {
	return f->h*(t_in - t_out) - f->gains - f->inv - (isnan(pv_kw) ? 0 : f->sun*pv_kw);
}

double hl_heat(const hl_fit_t *f, double t_in, double t_out, double pv_kw, double hours) {
	double p;

	if (!f->days || isnan(t_in) || isnan(t_out)) return NAN;
	p = hl_power(f, t_in, t_out, pv_kw);
	return p > 0 ? p*hours : 0;
}

double hl_cool(const hl_fit_t *f, double t_in, double t_out, double pv_kw, double hours) {
	double p;

	if (!f->days || isnan(t_in) || isnan(t_out)) return NAN;
	p = hl_power(f, t_in, t_out, pv_kw);
	return p < 0 ? -p*hours : 0;
}

double hl_balance(const hl_fit_t *f, double t_in) {
	return f->days ? t_in - (f->gains + f->inv)/f->h : NAN;
}

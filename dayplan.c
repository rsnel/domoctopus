/* dayplan.c - the battery commands of the coming quarters, planned from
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
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "batplan.h"
#include "dayplan.h"

/* the order in which the commands are tried, the first one wins a tie;
 * per quarter (one net load) ZERO equals NODISC (surplus) or NOCHRG
 * (deficit): it only differs within the quarter, where it pumps passing
 * solar through the battery; so last of the three (see dp_within)
 * (as MODES6 in the backtest): ZERO is the natural choice */
static const int dp_order[] = { BP_NODISC, BP_NOCHRG, BP_ZERO, BP_IDLE, BP_CHARGE, BP_DISCHARGE };
#define DP_ORDER_N	((int)(sizeof(dp_order)/sizeof(dp_order[0])))

static double dp_min(double a, double b) {
	return a < b ? a : b;
}

static double dp_max(double a, double b) {
	return a > b ? a : b;
}

double dp_frac(const dp_params_t *p, int cmdl) {
	int l = DP_LEVEL(cmdl);

	if (l <= 0 || l >= p->nlev) return 1;
	return p->frac[l];
}

/* the loss (kWh) in a quarter at a kWh AC, c in W, W/kW, W/kW^2 */
static double dp_loss(const double *c, double a) {
	double pw = 4*a;	/* kW */

	return (c[0] + c[1]*pw + c[2]*pw*pw)/4000;
}

double dp_dc_in(const dp_params_t *p, double a) {
	if (a <= 0) return 0;
	if (!p->lossmodel) return a*p->eta;
	return dp_max(a - dp_loss(p->lc, a), 0);
}

double dp_dc_out(const dp_params_t *p, double a) {
	if (a <= 0) return 0;
	if (!p->lossmodel) return a/p->eta;
	return a + dp_loss(p->ld, a);
}

double dp_pulse_ac(const dp_params_t *p, int cmd) {
	const double *k = cmd == BP_CHARGE ? p->lc : cmd == BP_DISCHARGE ? p->ld : NULL;

	if (!k || !p->pulse || !p->lossmodel || !(k[0] > 0) || !(k[2] > 0)) return 0;
	return dp_min(sqrt(k[0]/k[2])/4, p->pmax);
}

double dp_dc_out_discharge(const dp_params_t *p, double a, double net) {
	double ap = dp_pulse_ac(p, BP_DISCHARGE);

	if (a <= 0) return 0;
	// a load keeps the inverter running (it is covered): no pulse
	if (ap <= 0 || a >= ap || net > 0) return dp_dc_out(p, a);
	return a/ap*dp_dc_out(p, ap);
}

double dp_dc_in_charge(const dp_params_t *p, double a, double net) {
	double ap = dp_pulse_ac(p, BP_CHARGE);

	if (a <= 0) return 0;
	// a surplus keeps the inverter running (it is taken): no pulse
	if (ap <= 0 || a >= ap || net < 0) return dp_dc_in(p, a);
	// a/ap of the quarter at P*, the rest idle (its loss is p->loss,
	// which every command has)
	return a/ap*dp_dc_in(p, ap);
}

/* DC in or out of a kWh AC: as a CHARGE or DISCHARGE with the net load
 * net (pulse), or following the net load */
static double dp_in_as(const dp_params_t *p, double a, int pulse, double net) {
	return pulse ? dp_dc_in_charge(p, a, net) : dp_dc_in(p, a);
}

static double dp_out_as(const dp_params_t *p, double a, int pulse, double net) {
	return pulse ? dp_dc_out_discharge(p, a, net) : dp_dc_out(p, a);
}

/* the most AC (at most amax) that stores at most room DC; pulse: as a
 * CHARGE with the net load net (dp_dc_in_charge), else following the net
 * load (dp_dc_in) */
static double dp_ac_for_room(const dp_params_t *p, double amax, double room, int pulse, double net) {
	double a = amax;

	if (room <= 0) return 0;
	if (dp_in_as(p, amax, pulse, net) <= room) return amax;
	// the efficiency at the power, twice (it hardly changes)
	for (int k = 0; k < 3; k++) {
		double eff = a > 0 ? dp_in_as(p, a, pulse, net)/a : 0;
		if (eff <= 0) return 0;
		a = dp_min(amax, room/eff);
	}
	return a;
}

/* the most AC out (at most amax) that takes at most e DC; pulse: as a
 * DISCHARGE with the net load net (dp_dc_out_discharge), else following
 * the net load */
static double dp_ac_for_e(const dp_params_t *p, double amax, double e, int pulse, double net) {
	double a = amax;

	if (e <= 0) return 0;
	if (dp_out_as(p, amax, pulse, net) <= e) return amax;
	for (int k = 0; k < 3; k++) {
		double r = a > 0 ? dp_out_as(p, a, pulse, net)/a : 0;
		if (r <= 0) return 0;
		a = dp_min(amax, e/r);
	}
	return a;
}

double dp_step(const dp_params_t *p, int cmdl, double e, double net, double *grid) {
	double a, g = net, pm = p->pmax*dp_frac(p, cmdl);

	switch (DP_CMD(cmdl)) {
	case BP_CHARGE:
		a = dp_ac_for_room(p, pm, p->emax - e, 1, net);
		*grid = net + a;
		return e + dp_dc_in_charge(p, a, net) - p->loss;
	case BP_DISCHARGE:
		a = dp_ac_for_e(p, pm, e, 1, net);
		*grid = net - a;
		return e - dp_dc_out_discharge(p, a, net) - p->loss;
	case BP_ZERO:
	case BP_NOCHRG:
		if (net > 0) {
			a = dp_ac_for_e(p, dp_min(net, p->pmax), e, 0, net);
			e -= dp_dc_out(p, a);
			g -= a;
		}
		if (DP_CMD(cmdl) == BP_NOCHRG) break;
		/* fall through, ZERO also charges */
	case BP_NODISC:
		if (net < 0) {
			a = dp_ac_for_room(p, dp_min(-net, p->pmax), p->emax - e, 0, net);
			e += dp_dc_in(p, a);
			g += a;
		}
		break;
	default:
		break;
	}
	*grid = g;
	return e - p->loss;
}

double dp_cost(double grid, double buy, double sell) {
	return grid > 0 ? grid*buy : grid*sell;
}

static int dp_cmp(const void *a, const void *b) {
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}

double dp_term_price(const dp_quarter_t *q, int n, double eta) {
	double *b, m;

	if (n <= 0) return 0;
	if (!(b = malloc(n*sizeof(*b)))) return 0;
	for (int i = 0; i < n; i++) b[i] = q[i].buy;
	qsort(b, n, sizeof(*b), dp_cmp);
	m = n%2 ? b[n/2] : (b[n/2 - 1] + b[n/2])/2;
	free(b);
	return m*eta;
}

double dp_deficit_price(const dp_quarter_t *q, int n, double eta) {
	double m = 0;

	for (int i = 0; i < n; i++) if (q[i].buy > m) m = q[i].buy;
	return eta > 0 ? 2*m/(eta*eta) : 2*m;
}

/* the value function at e, linear between the levels (as np.interp) */
static double dp_interp(const double *v, int levels, double emax, double e) {
	double x;
	int i;

	if (e <= 0) return v[0];
	if (e >= emax) return v[levels - 1];
	x = e/emax*(levels - 1);
	i = (int)x;
	if (i >= levels - 1) return v[levels - 1];
	return v[i] + (x - i)*(v[i + 1] - v[i]);
}

/* the power levels of a command: CHARGE and DISCHARGE nlev, the rest 1 */
static int dp_nlev(const dp_params_t *p, int cmd) {
	if (cmd != BP_CHARGE && cmd != BP_DISCHARGE) return 1;
	return p->nlev < 1 ? 1 : p->nlev > DP_LEVELS_MAX ? DP_LEVELS_MAX : p->nlev;
}

int dp_plan(const dp_params_t *p, const dp_quarter_t *q, int n, double term_price,
		dp_plan_t *out) {
	int L = p->levels;
	double *v, *nv;

	memset(out, 0, sizeof(*out));
	if (L >= 2 && n >= 0 && !(out->value = malloc((size_t)(n + 1)*L*sizeof(double))))
		return -1;
	if (L < 2 || n < 0 || p->emax <= 0 || p->eta <= 0 || !(p->modes & DP_MODES_ALL)) {
		free(out->value);
		out->value = NULL;
		return -1;
	}
	v = malloc(L*sizeof(*v));
	nv = malloc(L*sizeof(*nv));
	out->policy = malloc(n ? (size_t)n*L : 1);
	if (!v || !nv || !out->policy) {
		free(v);
		free(nv);
		free(out->policy);
		free(out->value);
		out->policy = NULL;
		out->value = NULL;
		return -1;
	}
	out->n = n;
	out->levels = L;
	out->emax = p->emax;

	for (int i = 0; i < L; i++) v[i] = -(p->emax*i/(L - 1))*term_price;
	memcpy(out->value + (size_t)n*L, v, L*sizeof(*v));

	for (int t = n - 1; t >= 0; t--) {
		double buy = q[t].buy + p->margin/2, sell = q[t].sell - p->margin/2;

		for (int i = 0; i < L; i++) {
			double e = p->emax*i/(L - 1), best = INFINITY;
			int arg = BP_ZERO;

			for (int k = 0; k < DP_ORDER_N; k++) {
				int cmd = dp_order[k], nl = dp_nlev(p, cmd);

				if (!(p->modes & (1u << cmd))) continue;
				for (int l = 0; l < nl; l++) {
					int cmdl = cmd | l << DP_LEVEL_SHIFT;
					double g, e2, c;

					e2 = dp_step(p, cmdl, e, q[t].net, &g);
					c = dp_cost(g, buy, sell);
					if (e2 < 0) {
						c -= e2*p->deficit;
						e2 = 0;
					}
					if (e2 > p->emax) e2 = p->emax;
					c += dp_interp(v, L, p->emax, e2);
					if (c < best) {
						best = c;
						arg = cmdl;
					}
				}
			}
			nv[i] = best;
			out->policy[(size_t)t*L + i] = arg;
		}
		memcpy(v, nv, L*sizeof(*v));
		memcpy(out->value + (size_t)t*L, v, L*sizeof(*v));
	}
	out->value0 = v[0];
	free(v);
	free(nv);

	return 0;
}

int dp_command_full(const dp_plan_t *pl, int t, double e) {
	int i;

	if (!pl->policy || t < 0 || t >= pl->n) return BP_IDLE;
	if (e <= 0) i = 0;
	else if (e >= pl->emax) i = pl->levels - 1;
	else i = (int)lround(e/pl->emax*(pl->levels - 1));

	return pl->policy[(size_t)t*pl->levels + i];
}

int dp_command(const dp_plan_t *pl, int t, double e) {
	return DP_CMD(dp_command_full(pl, t, e));
}

int dp_within(const dp_params_t *p, int cmd, double buy, double sell) {
	if (cmd == BP_NOCHRG && sell < buy*p->eta*p->eta) return BP_ZERO;
	return cmd;
}

int dp_command_qfull(const dp_params_t *p, const dp_plan_t *pl, const dp_quarter_t *q, int t, double e) {
	int cmdl = dp_command_full(pl, t, e), cmd = DP_CMD(cmdl);

	if (t < 0 || t >= pl->n) return cmdl;
	if (dp_within(p, cmd, q[t].buy, q[t].sell) != cmd) return dp_within(p, cmd, q[t].buy, q[t].sell);
	return cmdl;
}

int dp_command_q(const dp_params_t *p, const dp_plan_t *pl, const dp_quarter_t *q, int t, double e) {
	return DP_CMD(dp_command_qfull(p, pl, q, t, e));
}

/* the cheapest command at e with net load net in quarter t, the plan
 * after it */
static double dp_best(const dp_params_t *p, const dp_plan_t *pl, const dp_quarter_t *q, int t,
		double e, double net) {
	const double *v = pl->value + (size_t)(t + 1)*pl->levels;
	double best = INFINITY;

	for (int k = 0; k < DP_ORDER_N; k++) {
		int cmd = dp_order[k], nl = dp_nlev(p, cmd);

		if (!(p->modes & (1u << cmd))) continue;
		for (int l = 0; l < nl; l++) {
			double g, e2, c;

			e2 = dp_step(p, cmd | l << DP_LEVEL_SHIFT, e, net, &g);
			c = dp_cost(g, q[t].buy, q[t].sell);
			if (e2 < 0) {
				c -= e2*p->deficit;
				e2 = 0;
			}
			if (e2 > p->emax) e2 = p->emax;
			c += dp_interp(v, pl->levels, p->emax, e2);
			if (c < best) best = c;
		}
	}
	return best;
}

double dp_value(const dp_plan_t *pl, double e) {
	if (!pl->value || pl->levels < 2) return NAN;
	return dp_interp(pl->value, pl->levels, pl->emax, e);
}

double dp_marginal(const dp_params_t *p, const dp_plan_t *pl, const dp_quarter_t *q, int t,
		double e, double extra) {
	if (!pl->value || t < 0 || t >= pl->n) return NAN;
	return dp_best(p, pl, q, t, e, q[t].net + extra) - dp_best(p, pl, q, t, e, q[t].net);
}

void dp_free(dp_plan_t *pl) {
	free(pl->policy);
	free(pl->value);
	pl->value = NULL;
	pl->policy = NULL;
	pl->n = 0;
}

int dp_fit_pricesw(const double *x, int k, const double *buy, const double *sell,
		const int *hour, const double *w, int n, int min_n, dp_pricefit_t *f) {
	double sx[24][DP_FIT_VARS] = { { 0 } }, sy[24] = { 0 }, cnt[24] = { 0 }, spread = 0, e2 = 0, sw = 0;
	double a[DP_FIT_VARS][DP_FIT_VARS + 1] = { { 0 } };

	memset(f, 0, sizeof(*f));
	if (k < 1 || k > DP_FIT_VARS || n < min_n || n < 48) return -1;
	for (int i = 0; i < n; i++) {
		double wi = w ? w[i] : 1;
		if (hour[i] < 0 || hour[i] > 23 || !(wi >= 0)) return -1;
		for (int j = 0; j < k; j++) sx[hour[i]][j] += wi*x[i*k + j];
		sy[hour[i]] += wi*buy[i];
		cnt[hour[i]] += wi;
		spread += wi*(buy[i] - sell[i]);
		sw += wi;
	}
	for (int h = 0; h < 24; h++) if (!(cnt[h] > 0)) return -1;
	// the slopes on the deviations from the (weighted) mean of each hour:
	// the normal equations, k x k
	for (int i = 0; i < n; i++) {
		int h = hour[i];
		double d[DP_FIT_VARS], y = buy[i] - sy[h]/cnt[h], wi = w ? w[i] : 1;
		for (int j = 0; j < k; j++) d[j] = x[i*k + j] - sx[h][j]/cnt[h];
		for (int j = 0; j < k; j++) {
			for (int l = 0; l < k; l++) a[j][l] += wi*d[j]*d[l];
			a[j][k] += wi*d[j]*y;
		}
	}
	// a variable that doesn't vary in these quarters (a kind of day that
	// isn't there): slope 0
	if (k > 1) for (int c = 0; c < k; c++) if (!(a[c][c] > 1e-12)) {
		for (int l = 0; l <= k; l++) a[c][l] = 0;
		for (int r = 0; r < k; r++) a[r][c] = 0;
		a[c][c] = 1;
	}
	// Gauss-Jordan with partial pivoting; a variable without variation
	// (or one that follows from the others) gets slope 0 when k is 1,
	// else the fit fails
	for (int c = 0; c < k; c++) {
		int p = c;
		for (int r = c + 1; r < k; r++) if (fabs(a[r][c]) > fabs(a[p][c])) p = r;
		if (fabs(a[p][c]) < 1e-9*(1 + fabs(a[c][c]))) {
			if (k == 1) { a[0][0] = 1; a[0][1] = 0; break; }
			return -1;
		}
		if (p != c) for (int l = 0; l <= k; l++) {
			double t = a[c][l]; a[c][l] = a[p][l]; a[p][l] = t;
		}
		for (int r = 0; r < k; r++) {
			double m;
			if (r == c) continue;
			m = a[r][c]/a[c][c];
			for (int l = c; l <= k; l++) a[r][l] -= m*a[c][l];
		}
	}
	f->k = k;
	for (int j = 0; j < k; j++) f->slopes[j] = a[j][k]/a[j][j];
	f->slope = f->slopes[0];
	for (int h = 0; h < 24; h++) {
		double o = sy[h];
		for (int j = 0; j < k; j++) o -= f->slopes[j]*sx[h][j];
		f->offset[h] = o/cnt[h];
	}
	f->spread = spread/sw;
	f->n = n;
	for (int i = 0; i < n; i++) {
		double r = buy[i] - dp_fit_buyk(f, hour[i], x + i*k);
		e2 += (w ? w[i] : 1)*r*r;
	}
	f->rms = sqrt(e2/sw);

	return 0;
}

int dp_fit_pricesk(const double *x, int k, const double *buy, const double *sell,
		const int *hour, int n, int min_n, dp_pricefit_t *f) {
	return dp_fit_pricesw(x, k, buy, sell, hour, NULL, n, min_n, f);
}

double dp_fit_buyk(const dp_pricefit_t *f, int hour, const double *x) {
	double p;

	if (!f->n || hour < 0 || hour > 23) return NAN;
	p = f->offset[hour];
	for (int j = 0; j < f->k; j++) p += f->slopes[j]*x[j];
	return p;
}

int dp_fit_prices(const double *share, const double *buy, const double *sell, const int *hour,
		int n, int min_n, dp_pricefit_t *f) {
	return dp_fit_pricesk(share, 1, buy, sell, hour, n, min_n, f);
}

double dp_fit_buy(const dp_pricefit_t *f, int hour, double share) {
	return dp_fit_buyk(f, hour, &share);
}

double dp_fit_holdout(const double *x, int k, const double *buy, const double *sell,
		const int *hour, int n, int min_n, double frac) {
	return dp_fit_holdoutw(x, k, buy, sell, hour, NULL, n, min_n, frac);
}

double dp_fit_holdoutw(const double *x, int k, const double *buy, const double *sell,
		const int *hour, const double *w, int n, int min_n, double frac) {
	dp_pricefit_t f;
	int m = n - (int)(frac*n), cnt = 0;
	double e2 = 0;

	if (frac <= 0 || frac >= 1 || m >= n) return NAN;
	if (dp_fit_pricesw(x, k, buy, sell, hour, w, m, min_n, &f)) return NAN;
	for (int i = m; i < n; i++) {
		double r = buy[i] - dp_fit_buyk(&f, hour[i], x + i*k);
		e2 += r*r;
		cnt++;
	}
	return sqrt(e2/cnt);
}

int dp_heat_runs(const double *hp, const double *gas, const double *w, int n,
		int min_q, int cur, int run0, signed char *out) {
	// state: source s (0 gas, 1 heat pump) and the length r of its run so
	// far, 1 .. L (L: at least min_q, long enough to switch)
	int L = min_q < 1 ? 1 : min_q, ns = 2*(L + 1), switches = 0;
	const double eps = 1e-9;	// per switch: with equal costs fewer switches
	double *cost, *next;
	int *from;

	if (n <= 0) return 0;
	cost = malloc(ns*sizeof(*cost));
	next = malloc(ns*sizeof(*next));
	from = malloc((size_t)n*ns*sizeof(*from));
	if (!cost || !next || !from) {
		free(cost); free(next); free(from);
		return -1;
	}

#define ST(s, r) ((s)*(L + 1) + (r))
	for (int i = 0; i < ns; i++) cost[i] = INFINITY;
	for (int s = 0; s < 2; s++) {
		double q = (w ? w[0] : 1)*(s ? hp[0] : gas[0]);
		if (cur < 0) {
			cost[ST(s, 1)] = q;
			from[ST(s, 1)] = -1;
		} else if (s == cur) {
			int r = run0 + 1 > L ? L : run0 + 1;
			cost[ST(s, r)] = q;
			from[ST(s, r)] = -1;
		} else if (run0 >= L) {
			cost[ST(s, 1)] = q + eps;
			from[ST(s, 1)] = -1;
		}
	}
	for (int k = 1; k < n; k++) {
		int *fk = from + (size_t)k*ns;
		for (int i = 0; i < ns; i++) next[i] = INFINITY;
		for (int s = 0; s < 2; s++) for (int r = 1; r <= L; r++) {
			double c0 = cost[ST(s, r)];
			if (!isfinite(c0)) continue;
			// stay
			int r2 = r + 1 > L ? L : r + 1;
			double c1 = c0 + (w ? w[k] : 1)*(s ? hp[k] : gas[k]);
			if (c1 < next[ST(s, r2)]) {
				next[ST(s, r2)] = c1;
				fk[ST(s, r2)] = ST(s, r);
			}
			// switch, only after a full run
			if (r < L) continue;
			c1 = c0 + eps + (w ? w[k] : 1)*(s ? gas[k] : hp[k]);
			if (c1 < next[ST(!s, 1)]) {
				next[ST(!s, 1)] = c1;
				fk[ST(!s, 1)] = ST(s, r);
			}
		}
		double *t = cost; cost = next; next = t;
	}

	int best = -1;
	for (int i = 0; i < ns; i++)
		if (isfinite(cost[i]) && (best < 0 || cost[i] < cost[best])) best = i;
	if (best < 0) {
		free(cost); free(next); free(from);
		return -1;
	}
	for (int k = n - 1; k >= 0; k--) {
		out[k] = best >= L + 1;
		if (k > 0) {
			int prev = from[(size_t)k*ns + best];
			if ((prev >= L + 1) != (best >= L + 1)) switches++;
			best = prev;
		}
	}
#undef ST
	free(cost); free(next); free(from);
	return switches;
}

/* Easter Sunday (Gregorian, the anonymous algorithm), month and day */
static void dp_easter(int y, int *month, int *day) {
	int a = y%19, b = y/100, c = y%100, d = b/4, e = b%4, f = (b + 8)/25, g = (b - f + 1)/3;
	int h = (19*a + b - d - g + 15)%30, i = c/4, k = c%4, l = (32 + 2*e + 2*i - h - k)%7;
	int m = (a + 11*h + 22*l)/451;

	*month = (h + l - 7*m + 114)/31;
	*day = (h + l - 7*m + 114)%31 + 1;
}

/* days since 1 Jan of year 0 (proleptic Gregorian), to add days */
static long dp_days(int y, int m, int d) {
	if (m < 3) { y--; m += 12; }
	return 365L*y + y/4 - y/100 + y/400 + (153*(m - 3) + 2)/5 + d;
}

int dp_nl_holiday(int y, int month, int day) {
	int em, ed;
	long n = dp_days(y, month, day), easter;

	if ((month == 1 && day == 1) || (month == 12 && (day == 25 || day == 26))) return 1;
	if (month == 4) {
		// King's Day: the 27th, the 26th when the 27th is a Sunday
		// (1 Jan 2023 was a Sunday: n - that is 0 mod 7 on Sundays)
		int sun27 = (dp_days(y, 4, 27) - dp_days(2023, 1, 1))%7 == 0;
		if (day == (sun27 ? 26 : 27)) return 1;
	}
	if (month == 5 && day == 5 && y%5 == 0) return 1;
	dp_easter(y, &em, &ed);
	easter = dp_days(y, em, ed);
	return n == easter + 1 || n == easter + 39 || n == easter + 50;
}

int dp_day_kind(int y, int month, int day, int wday) {
	if (wday == 0 || dp_nl_holiday(y, month, day)) return 2;
	return wday == 6;
}

/* the tents of the knots k[0..n-1] at h (outside them: 0) into out */
static void dp_tents(const double *k, int n, double h, double *out) {
	for (int j = 0; j < n; j++) {
		out[j] = 0;
		if (j && h > k[j - 1] && h <= k[j]) out[j] = (h - k[j - 1])/(k[j] - k[j - 1]);
		else if (j + 1 < n && h >= k[j] && h < k[j + 1]) out[j] = (k[j + 1] - h)/(k[j + 1] - k[j]);
		else if (h == k[j]) out[j] = 1;
	}
}

void dp_day_vars(int prev, int kind, int next, double hour, double *out) {
	static const double day[] = { 0, 3, 6, 9, 12, 15, 18, 21, 24 },
		mon[] = { 0, 3, 6, 9 }, fri[] = { 12, 15, 18, 21, 24 };
	double t[9];

	memset(out, 0, DP_DAY_VARS*sizeof(*out));
	if (kind == 1) dp_tents(day, 9, hour, out);
	if (kind == 2) dp_tents(day, 9, hour, out + 9);
	if (kind == 0 && prev == 2) {		/* Monday: 0, 3, 6 (9 is 0) */
		dp_tents(mon, 4, hour, t);
		memcpy(out + 18, t, 3*sizeof(*t));
	}
	if (kind == 0 && next) {		/* Friday: 15 .. 24 (12 is 0) */
		dp_tents(fri, 5, hour, t);
		memcpy(out + 21, t + 1, 4*sizeof(*t));
	}
}

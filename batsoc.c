/* batsoc.c - state of charge estimator for a LiFePO4 home battery, a
 * port of batsoc.php (same model, same state, same constants)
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
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "batsoc.h"

#define GAP_S		300.0	/* s without a row that count as a gap */
#define REST_A		2.0	/* |current| below this is "at rest" */

/* limits of the learned constants */
#define CAP_AH_MIN	1500.0
#define CAP_AH_MAX	4500.0
#define ETA_CHG_MIN	0.95
#define ETA_CHG_MAX	1.15
#define I_DRAIN_MIN	0.0
#define I_DRAIN_MAX	4.0
#define R0_MIN		0.0005
#define R0_MAX		0.02

typedef struct field_s {
	const char *name;
	size_t offset;
} field_t;

#define C(x) { #x, offsetof(bs_consts_t, x) }
static const field_t consts_fields[] = {
	C(ncells), C(cap_ah), C(eta_chg), C(i_drain), C(r0), C(r0_low), C(r1),
	C(tau1), C(r2), C(tau2), C(hyst), C(hyst_low), C(hyst_gamma), C(v_full),
	C(i_tail), C(sig_v), C(tau_v), C(sig_eta), C(sig_drain), C(anchor_sd),
	C(anchor_slope), C(t_coef), C(t_ref)
};
#undef C

#define S(x) { #x, offsetof(bs_state_t, x) }
static const field_t state_fields[] = {
	S(init), S(soc), S(var), S(v1), S(v2), S(h), S(ts), S(v), S(i), S(ahin),
	S(ahout), S(frac_in), S(frac_out), S(stale_ah), S(rest_s), S(full_s),
	S(anc_ok), S(anc_soc), S(anc_var), S(anc_in), S(anc_out), S(anc_h),
	S(p00), S(p01), S(p02), S(p11), S(p12), S(p22), S(n_full), S(n_learn),
	S(n_r0), S(last_full), S(cost_init), S(cost_value), S(cost_kwh), S(temp_f)
};
#undef S

#define N(a) (sizeof(a)/sizeof((a)[0]))

static const struct { int permille; double v; } ocv_default[] = {
	{ 0, 2.8395 }, { 5, 2.8978 }, { 10, 2.9503 }, { 20, 3.0387 }, { 30, 3.0757 },
	{ 50, 3.1799 }, { 75, 3.2033 }, { 100, 3.2043 }, { 150, 3.2248 },
	{ 200, 3.2486 }, { 250, 3.2605 }, { 300, 3.2810 }, { 350, 3.2896 },
	{ 400, 3.2914 }, { 500, 3.2928 }, { 600, 3.2956 }, { 650, 3.3156 },
	{ 700, 3.3274 }, { 750, 3.3279 }, { 800, 3.3283 }, { 900, 3.3290 },
	{ 950, 3.3360 }, { 970, 3.3370 }, { 980, 3.3496 }, { 990, 3.3743 },
	{ 995, 3.3986 }, { 1000, 3.4408 }
};

void bs_consts_default(bs_consts_t *c) {
	*c = (bs_consts_t){
		.ncells = 16,
		.cap_ah = 3164.0, .eta_chg = 1.0496, .i_drain = 1.055, .r0 = 0.00254,
		.r0_low = 0.00052, .r1 = 0.00061, .tau1 = 471.0, .r2 = 0.00091,
		.tau2 = 40000.0, .hyst = 0.00717, .hyst_low = 0.02734, .hyst_gamma = 58.0,
		.v_full = 3.447, .i_tail = 30.0,
		.sig_v = 0.08, .tau_v = 3600.0, .sig_eta = 0.004, .sig_drain = 0.25,
		.anchor_sd = 0.006, .anchor_slope = 20.0,
		.t_coef = 0, .t_ref = 298.15,
	};
	for (size_t k = 0; k < N(ocv_default); k++) {
		c->ocv_permille[k] = ocv_default[k].permille;
		c->ocv[k] = ocv_default[k].v;
	}
	c->n_ocv = N(ocv_default);
}

void bs_state_new(bs_state_t *st) {
	*st = (bs_state_t){
		.soc = 0.5, .var = 0.09,
		.p00 = 1.0e-4, .p01 = 4.75e-3, .p02 = 0.0,
		.p11 = 0.25, .p12 = 0.0, .p22 = 3600.0,
		.temp_f = 1.0,
	};
}

static int set_field(void *base, const field_t *f, size_t n, const char *name, double value) {
	for (size_t k = 0; k < n; k++) if (!strcmp(f[k].name, name)) {
		*(double*)((char*)base + f[k].offset) = value;
		return 0;
	}
	return -1;
}

int bs_consts_set(bs_consts_t *c, const char *name, double value) {
	int permille, k;

	if (strncmp(name, "ocv_", 4))
		return set_field(c, consts_fields, N(consts_fields), name, value);

	// (int)substr($name, 4) in PHP: the leading digits
	permille = atoi(name + 4);
	for (k = 0; k < c->n_ocv && c->ocv_permille[k] < permille; k++);
	if (k < c->n_ocv && c->ocv_permille[k] == permille) {
		c->ocv[k] = value;
		return 0;
	}
	if (c->n_ocv == BS_OCV_MAX) return -1;
	memmove(c->ocv_permille + k + 1, c->ocv_permille + k, (c->n_ocv - k)*sizeof(int));
	memmove(c->ocv + k + 1, c->ocv + k, (c->n_ocv - k)*sizeof(double));
	c->ocv_permille[k] = permille;
	c->ocv[k] = value;
	c->n_ocv++;
	return 0;
}

int bs_state_set(bs_state_t *st, const char *name, double value) {
	return set_field(st, state_fields, N(state_fields), name, value);
}

void bs_consts_foreach(const bs_consts_t *c,
		void (*f)(const char *name, double value, void *priv), void *priv) {
	char name[16];

	for (size_t k = 0; k < N(consts_fields); k++)
		f(consts_fields[k].name, *(const double*)((const char*)c +
					consts_fields[k].offset), priv);
	for (int k = 0; k < c->n_ocv; k++) {
		snprintf(name, sizeof(name), "ocv_%04d", c->ocv_permille[k]);
		f(name, c->ocv[k], priv);
	}
}

void bs_state_foreach(const bs_state_t *st,
		void (*f)(const char *name, double value, void *priv), void *priv) {
	for (size_t k = 0; k < N(state_fields); k++)
		f(state_fields[k].name, *(const double*)((const char*)st +
					state_fields[k].offset), priv);
}

static double clamp(double x, double lo, double hi) {
	return x < lo ? lo : x > hi ? hi : x;
}

static double soc_of(const bs_consts_t *c, int k) {
	return c->ocv_permille[k]/1000.0;
}

/* OCV of one cell at soc s, and its slope dOCV/ds */
static double ocv(const bs_consts_t *c, double s, double *slope) {
	int k = 0, n = c->n_ocv;
	double d;

	while (k < n - 2 && s >= soc_of(c, k + 1)) k++;
	d = (c->ocv[k + 1] - c->ocv[k])/(soc_of(c, k + 1) - soc_of(c, k));
	if (slope) *slope = d;
	return c->ocv[k] + (s - soc_of(c, k))*d;
}

/* soc at which the cell OCV equals v (inverse of the table) */
static double ocv_inverse(const bs_consts_t *c, double v) {
	double lo = 0.0, hi = 1.0;

	for (int k = 0; k < 30; k++) {
		double mid = (lo + hi)/2;
		if (ocv(c, mid, NULL) < v) lo = mid;
		else hi = mid;
	}
	return (lo + hi)/2;
}

/* energy in Wh per Ah of one cell between soc 0 and s (integral of OCV) */
static double ocv_integral(const bs_consts_t *c, double s) {
	double sum = 0.0;

	for (int k = 0; k < c->n_ocv - 1 && soc_of(c, k) < s; k++) {
		double x1 = fmin(s, soc_of(c, k + 1));
		double y1 = ocv(c, x1, NULL);
		sum += (x1 - soc_of(c, k))*(c->ocv[k] + y1)/2;
	}
	return sum;
}

/* terminal voltage predicted by the model, its derivative to soc in dv,
 * the series resistance in r0 */
static double model(const bs_consts_t *c, const bs_state_t *st, double s, double i,
		double *dv, double *r0) {
	double docv, o = ocv(c, s, &docv);
	double el = exp(-s/0.05), eh = exp(-s/0.08);
	double r = (c->r0 + c->r0_low*el)*st->temp_f;
	double m = c->ncells*(c->hyst + c->hyst_low*eh);

	if (dv) *dv = c->ncells*docv - c->ncells*c->hyst_low/0.08*eh*st->h
		+ c->r0_low*st->temp_f/0.05*el*i;
	if (r0) *r0 = r;
	return c->ncells*o + m*st->h - r*i - st->v1 - st->v2;
}

/* one least squares step for (eta_chg, i_drain, cap_ah) with the span
 * that ends now at soc s2 (variance var2) */
static void learn(bs_state_t *st, bs_consts_t *c, double s2, double var2) {
	double phi[3] = { st->anc_in, -st->anc_h, -(s2 - st->anc_soc) };
	double theta[3] = { c->eta_chg, c->i_drain, c->cap_ah };
	double p[3][3] = {
		{ st->p00, st->p01, st->p02 },
		{ st->p01, st->p11, st->p12 },
		{ st->p02, st->p12, st->p22 },
	};
	/* noise: both end points (in Ah) plus the resolution of the counters */
	double r = c->cap_ah*c->cap_ah*(st->anc_var + var2) + 4.0;
	double pphi[3] = { 0.0, 0.0, 0.0 }, pred = 0.0, denom = r, err;

	for (int a = 0; a < 3; a++) {
		for (int b = 0; b < 3; b++) pphi[a] += p[a][b]*phi[b];
		pred += phi[a]*theta[a];
	}
	for (int a = 0; a < 3; a++) denom += phi[a]*pphi[a];
	err = st->anc_out - pred;
	for (int a = 0; a < 3; a++) {
		theta[a] += pphi[a]/denom*err;
		for (int b = 0; b < 3; b++) p[a][b] -= pphi[a]*pphi[b]/denom;
	}
	c->eta_chg = clamp(theta[0], ETA_CHG_MIN, ETA_CHG_MAX);
	c->i_drain = clamp(theta[1], I_DRAIN_MIN, I_DRAIN_MAX);
	c->cap_ah = clamp(theta[2], CAP_AH_MIN, CAP_AH_MAX);
	/* let the constants keep drifting slowly (ageing, seasons) */
	st->p00 = p[0][0] + 4.0e-8; st->p01 = p[0][1]; st->p02 = p[0][2];
	st->p11 = p[1][1] + 4.0e-4; st->p12 = p[1][2];
	st->p22 = p[2][2] + 4.0;
	st->n_learn++;
}

/* start a new span at a moment the soc is well known */
static void anchor(bs_state_t *st, double s, double var) {
	st->anc_ok = 1.0;
	st->anc_soc = s; st->anc_var = var;
	st->anc_in = 0.0; st->anc_out = 0.0; st->anc_h = 0.0;
}

static void output(const bs_state_t *st, const bs_consts_t *c, double i, int flags,
		bs_output_t *out) {
	out->soc = round(10000*st->soc)/100;
	out->soc_sd = round(10000*sqrt(st->var))/100;
	out->ah = round(10*st->soc*c->cap_ah)/10;
	out->cap_ah = round(10*c->cap_ah)/10;
	out->v_model = round(1000*model(c, st, st->soc, i, NULL, NULL))/1000;
	out->flags = flags;
}

void bs_step(bs_state_t *st, bs_consts_t *c, const bs_row_t *row, bs_output_t *out) {
	double ts = row->ts, v = row->v, i = row->i, ahin = row->ahin, ahout = row->ahout;
	int flags = 0;

	out->innov = out->r_seen = NAN;
	if (c->t_coef && row->kelvin > 0)
		st->temp_f = exp(c->t_coef*(1/row->kelvin - 1/c->t_ref));
	else if (!c->t_coef) st->temp_f = 1.0;
	if (!st->init) {
		/* first row ever: guess the soc from the voltage */
		st->init = 1.0;
		st->soc = ocv_inverse(c, (v + c->r0*i)/c->ncells);
		st->var = 0.09;
		flags |= BS_INIT;
	} else if (ts <= st->ts) {
		/* same row again, or an older one: change nothing */
		output(st, c, i, BS_IGNORED, out);
		return;
	} else {
		double dt = ts - st->ts, dtg = fmin(dt, GAP_S);
		int gap = dt > GAP_S, stale, full;
		double iavg, d_in, d_out, limit, frac, ds, sd, e, iprev, step, span;

		/* frozen readings: nothing changes although current should flow */
		if (v == st->v && i == st->i && ahin == st->ahin && ahout == st->ahout
				&& fabs(i) >= 5.0)
			st->stale_ah += fabs(i)*dtg/3600.0;
		else st->stale_ah = 0.0;
		stale = st->stale_ah > 3.0;
		if (stale) flags |= BS_STALE;

		/* charge moved since the previous row, from the Ah counters;
		 * between two ticks of a counter the current fills in the rest */
		iavg = gap ? 0.0 : (i + st->i)/2;
		d_in = ahin - st->ahin;
		d_out = ahout - st->ahout;
		limit = 500.0*dt/3600.0 + 2.0;
		if (d_in < 0 || d_out < 0 || d_in > limit || d_out > limit) {
			/* counters were reset or misread: integrate the current instead */
			d_in = fmax(0.0, -iavg)*dt/3600.0;
			d_out = fmax(0.0, iavg)*dt/3600.0;
			st->frac_in = st->frac_out = 0.0;
			st->anc_ok = 0.0;
			flags |= BS_COUNTER;
		} else {
			frac = d_in != 0 ? 0.0 :
				fmin(0.99, st->frac_in + fmax(0.0, -iavg)*dt/3600.0);
			d_in += frac - st->frac_in;
			st->frac_in = frac;
			frac = d_out != 0 ? 0.0 :
				fmin(0.99, st->frac_out + fmax(0.0, iavg)*dt/3600.0);
			d_out += frac - st->frac_out;
			st->frac_out = frac;
		}
		if (gap) {
			flags |= BS_GAP;
			if (dt > 3600) st->anc_ok = 0.0;
		}

		/* predict: soc, its uncertainty, hysteresis and polarisation */
		ds = (c->eta_chg*d_in - d_out - c->i_drain*dt/3600.0)/c->cap_ah;
		sd = sqrt(st->var) + (c->sig_eta*d_in + c->sig_drain*dt/3600.0)/c->cap_ah;
		st->var = fmin(0.09, sd*sd);
		e = exp(-c->hyst_gamma*fabs(ds));
		st->h = e*st->h + (1 - e)*(ds > 0 ? 1.0 : -1.0);
		iprev = (gap || stale) ? 0.0 : st->i;
		e = exp(-dt/c->tau1);
		st->v1 = e*st->v1 + (1 - e)*c->r1*st->temp_f*iprev;
		e = exp(-dt/c->tau2);
		st->v2 = e*st->v2 + (1 - e)*c->r2*st->temp_f*iprev;
		st->soc = clamp(st->soc + ds, 0.0, 1.0);
		st->anc_in += d_in; st->anc_out += d_out; st->anc_h += dt/3600.0;

		step = i - st->i;
		if (!stale && !gap && fabs(step) >= 80.0) {
			/* large current step: learn the series resistance from the jump */
			double r_seen = -(v - st->v)/step, r_model;
			out->r_seen = r_seen;
			model(c, st, st->soc, i, NULL, &r_model);
			if (r_seen > 0.0003 && r_seen < 0.03) {
				// r0 is at t_ref, r_model at the temperature now
				c->r0 = clamp(c->r0 + 0.02*(r_seen - r_model)/st->temp_f, R0_MIN, R0_MAX);
				st->n_r0++;
			}
		} else if (!stale && fabs(step) < 30.0) {
			/* correct the soc with the measured voltage */
			double hgain, vhat = model(c, st, st->soc, i, &hgain, NULL);
			/* the model error is correlated over tau_v, so one row
			 * carries only dt / tau_v of an independent measurement */
			double r = c->sig_v*c->sig_v*fmax(1.0, c->tau_v/dtg);
			double innov, gate, k;
			if (gap) r *= 4;
			innov = v - vhat;
			out->innov = innov;
			gate = 3*sqrt(hgain*hgain*st->var + c->sig_v*c->sig_v);
			k = st->var*hgain/(hgain*hgain*st->var + r);
			if (fabs(innov) <= gate) {
				st->soc = clamp(st->soc + k*innov, 0.0, 1.0);
				st->var = fmax(1.0e-8, (1 - k*hgain)*st->var);
			} else {
				/* voltage and estimate contradict each other: move
				 * towards the voltage at a limited rate and become
				 * less sure instead of more */
				innov = clamp(innov, -gate, gate);
				st->soc = clamp(st->soc + k*innov, 0.0, 1.0);
				st->var = fmin(0.09, st->var*(1 + dtg/600.0));
				flags |= BS_MISMATCH;
			}
		}

		/* moments at which the soc is well known */
		st->rest_s = (!stale && fabs(i) < REST_A) ? st->rest_s + dtg : 0.0;
		full = !stale && v >= c->ncells*c->v_full && i <= 0.5 && i > -c->i_tail;
		st->full_s = full ? st->full_s + dtg : 0.0;
		span = st->anc_in + st->anc_out;
		if (st->full_s >= 60.0) {
			/* a completed full charge: 100 % by definition */
			if (st->anc_ok && span >= 100.0) {
				learn(st, c, 1.0, 1.0e-5);
				flags |= BS_LEARN;
			}
			if (st->full_s - dtg < 60.0) st->n_full++;
			st->last_full = ts;
			st->soc = 1.0; st->var = 1.0e-5; st->h = 1.0;
			anchor(st, 1.0, 1.0e-5);
			flags |= BS_FULL;
		} else if (st->rest_s >= 1800.0 && sqrt(st->var) <= c->anchor_sd) {
			/* a rest on a steep part of the OCV curve, where the voltage
			 * (and not the Ah counting) decides the soc */
			double slope;
			model(c, st, st->soc, i, &slope, NULL);
			if (slope >= c->anchor_slope) {
				if (!st->anc_ok) {
					anchor(st, st->soc, st->var);
				} else if (span >= 300.0 || st->anc_h >= 4.0) {
					learn(st, c, st->soc, st->var);
					anchor(st, st->soc, st->var);
					flags |= BS_LEARN;
				}
			}
		}
	}

	st->ts = ts; st->v = v; st->i = i;
	st->ahin = ahin; st->ahout = ahout;
	output(st, c, i, flags, out);
}

void bs_flags(int flags, char *buf, size_t size) {
	static const char *const names[] = {
		"init", "ignored", "stale", "gap", "counter", "mismatch", "full", "learn"
	};
	size_t n = 0;

	if (size) buf[0] = '\0';
	for (size_t k = 0; k < N(names); k++) if (flags & (1<<k) && n < size)
		n += snprintf(buf + n, size - n, "%s%s", n ? "," : "", names[k]);
}

/* round as PHP's round($x, $prec) for these magnitudes */
static double rnd(double x, int prec) {
	double f = pow(10, prec);
	return round(x*f)/f;
}

void bs_values(const bs_state_t *st, const bs_consts_t *c, double nominal_ah, bs_values_t *v) {
	double k = c->cap_ah*c->ncells/1000;
	double kwh_s = k*ocv_integral(c, st->soc), kwh_1 = k*ocv_integral(c, 1.0);

	v->soc = rnd(100*st->soc, 2);
	v->soc_sd = rnd(100*sqrt(st->var), 2);
	v->kwh_left = rnd(kwh_s, 3);
	v->kwh_to_full = rnd(kwh_1 - kwh_s, 3);
	v->ah_left = rnd(st->soc*c->cap_ah, 1);
	v->voltage = rnd(st->v, 2);
	v->current = rnd(st->i, 2);		/* + discharging */
	v->power = rnd(st->v*st->i, 0);		/* + discharging */
	v->last_full = st->last_full > 0 ? floor(st->last_full) : 0;
	v->cap_kwh = rnd(kwh_1, 2);
	v->cap_ah = rnd(c->cap_ah, 1);
	v->soh = rnd(100*c->cap_ah/nominal_ah, 1);
	v->r0 = rnd(1000*c->r0, 4);
	v->eta_chg = rnd(c->eta_chg, 4);
	v->i_drain = rnd(c->i_drain, 3);
	v->hysteresis = rnd(st->h, 3);
	v->polarisation = rnd(st->v1 + st->v2, 4);
	v->rest_min = rnd(st->rest_s/60, 0);
	v->n_learn = st->n_learn;
	v->updated = st->ts > 0 ? floor(st->ts) : 0;
}

/* AC power that gives p_dc W DC: p_dc = p + units (l0 + l1 p/u + l2 (p/u)^2) */
static double ac_of_dc(const bs_extract_params_t *p, double p_dc) {
	double a = p->loss[2]/p->units, b = 1 + p->loss[1], c = p->units*p->loss[0] - p_dc;

	if (a <= 0) return -c/b;
	return (-b + sqrt(b*b - 4*a*c))/(2*a);
}

void bs_extractable(const bs_state_t *st, const bs_consts_t *c, const bs_extract_params_t *p,
		bs_extract_t *out) {
	bs_state_t sim = *st;
	double s = st->soc;

	memset(out, 0, sizeof(*out));
	out->soc_end = s;
	out->v_end = st->v;
	if (s <= p->soc_floor || p->power <= 0 || p->units <= 0) return;
	out->limit = BS_LIMIT_RESERVE;

	for (int n = 0; n < 1000000; n++) {
		double pu = p->power/p->units;
		double p_ac = p->power, p_dc = p_ac + p->units*(p->loss[0] + p->loss[1]*pu + p->loss[2]*pu*pu);
		double r, v0 = model(c, &sim, s, 0, NULL, NULL), disc, i, v, dt = p->step, ds, e;
		int last = 0;

		model(c, &sim, s, 0, NULL, &r);
		disc = v0*v0 - 4*r*p_dc;
		if (disc < 0) {	// the battery can't give this power any more
			out->limit = BS_LIMIT_VOLTAGE;
			break;
		}
		i = (v0 - sqrt(disc))/(2*r);
		if (i > p->i_max) {	// the BMS limits the current: less power
			i = p->i_max;
			p_dc = (v0 - r*i)*i;
			p_ac = ac_of_dc(p, p_dc);
		}
		v = v0 - r*i;
		if (v < p->v_min) {
			out->limit = BS_LIMIT_VOLTAGE;
			break;
		}
		ds = -(i + c->i_drain)*dt/3600.0/c->cap_ah;
		if (s + ds <= p->soc_floor) {
			dt *= (s - p->soc_floor)/(-ds);
			ds = p->soc_floor - s;
			last = 1;
		}
		out->kwh_ac += p_ac*dt/3.6e6;
		out->kwh_dc += v*i*dt/3.6e6;
		out->hours += dt/3600.0;
		out->v_end = v;
		out->i_end = i;
		e = exp(-c->hyst_gamma*fabs(ds));
		sim.h = e*sim.h - (1 - e);
		e = exp(-dt/c->tau1);
		sim.v1 = e*sim.v1 + (1 - e)*c->r1*sim.temp_f*i;
		e = exp(-dt/c->tau2);
		sim.v2 = e*sim.v2 + (1 - e)*c->r2*sim.temp_f*i;
		s += ds;
		if (last) break;
	}
	out->soc_end = s;
}

double bs_cost(bs_state_t *st, double extractable_kwh, double paid_eur, double delivered_kwh,
		double initial_price) {
	double price;

	if (!st->cost_init) {
		st->cost_init = 1;
		st->cost_value = extractable_kwh*initial_price;
		st->cost_kwh = extractable_kwh;
	}
	price = st->cost_kwh > BS_COST_MIN_KWH ? st->cost_value/st->cost_kwh : 0;
	// delivered energy leaves at the average cost of what was there
	st->cost_value -= price*delivered_kwh;
	st->cost_value += paid_eur;
	st->cost_kwh = extractable_kwh;
	if (extractable_kwh <= BS_COST_MIN_KWH) {
		// nothing left: what remains of the value (rounding, a wrong
		// estimate) is gone, unless it is what charging just cost
		if (paid_eur == 0) st->cost_value = 0;
		return NAN;
	}
	return st->cost_value/st->cost_kwh;
}

double bs_energy_kwh(const bs_consts_t *c, double s0, double s1) {
	s0 = clamp(s0, 0, 1);
	s1 = clamp(s1, 0, 1);
	return c->ncells*c->cap_ah*(ocv_integral(c, s1) - ocv_integral(c, s0))/1000;
}

/* trafo.c - a plausible transformer temperature from a sensor with a bad
 * contact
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
#include "trafo.h"

const trafo_param_t trafo_defaults = {
	.jump = TRAFO_JUMP, .jump_dt = TRAFO_JUMP_DT, .slave_diff = TRAFO_SLAVE_DIFF,
	.back = TRAFO_BACK, .quiet = TRAFO_QUIET, .rate = TRAFO_RATE, .margin = TRAFO_MARGIN,
	.resync = TRAFO_RESYNC, .stop = TRAFO_STOP,
	.mass = TRAFO_MASS, .cp = TRAFO_CP, .drift = TRAFO_DRIFT, .model = 1,
};

/* the spread of the prior: what the learning may move, and where the
 * covariance is capped (no wind-up while the load doesn't vary) */
static const double heat_p0[3] = { 50.0*50.0, 5e-6*5e-6, 3.0*3.0 };
static const double heat_lo[3] = { 0, 0, 0.1 }, heat_hi[3] = { 1000, 1e-4, 100 };

void trafo_heat_set(trafo_t *f, double a, double b, double g, const double *P, long n) {
	trafo_heat_t *h = &f->heat;

	h->th[0] = a;
	h->th[1] = b;
	h->th[2] = g;
	for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++)
		h->P[i][j] = P ? P[3*i + j] : i == j ? heat_p0[i] : 0;
	h->n = n;
}

void trafo_init(trafo_t *f, const trafo_param_t *p) {
	memset(f, 0, sizeof(*f));
	f->p = p ? *p : trafo_defaults;
	f->last_jump_t = -1;
	f->heat.C = f->p.mass*f->p.cp;
	f->heat.T = f->heat.t = NAN;
	f->heat.amb = TRAFO_AMBIENT;
	trafo_heat_set(f, TRAFO_PRIOR_A, TRAFO_PRIOR_B, TRAFO_PRIOR_G, NULL, 0);
}

int trafo_heat_ready(const trafo_t *f) {
	return f->heat.n >= TRAFO_HEAT_MIN && isfinite(f->heat.T);
}

double trafo_heat_steady(const trafo_t *f) {
	const trafo_heat_t *h = &f->heat;

	if (f->heat.n < TRAFO_HEAT_MIN) return NAN;
	return h->amb + (h->th[0] + h->th[1]*h->va*h->va)/h->th[2];
}

/* carry the model on to t with the load since h->t */
static void heat_carry(trafo_heat_t *h, double t) {
	double dt;

	if (isnan(h->t)) {
		h->t = t;
		return;
	}
	dt = t - h->t;
	if (!(dt > 0)) return;
	if (dt > TRAFO_HEAT_LOST) {	/* no load for long: start again */
		h->T = NAN;
		h->ok = 0;
		h->t = t;
		return;
	}
	if (dt > TRAFO_HEAT_GAP) h->ok = 0;
	if (!isnan(h->T)) {
		double inf = h->amb + (h->th[0] + h->th[1]*h->va*h->va)/h->th[2];
		h->T = inf + (h->T - inf)*exp(-h->th[2]*dt/h->C);
	}
	if (h->ok) {
		h->w_s2 += h->va*h->va*dt;
		h->w_amb += h->amb*dt;
		h->w_dt += dt;
	}
	h->t = t;
}

void trafo_load(trafo_t *f, double t, double va, double amb) {
	trafo_heat_t *h = &f->heat;

	heat_carry(h, t);
	if (isfinite(va)) h->va = fabs(va);
	else h->ok = 0;	/* the load is not known: no learning */
	h->amb = isfinite(amb) ? amb : TRAFO_AMBIENT;
}

/* one window: C dT/dt = x . th, recursive least squares with forgetting */
static void heat_rls(trafo_heat_t *h, const double x[3], double y) {
	double Px[3], s = TRAFO_HEAT_NOISE, e = y, k[3];

	for (int i = 0; i < 3; i++) {
		Px[i] = 0;
		for (int j = 0; j < 3; j++) Px[i] += h->P[i][j]*x[j];
		s += x[i]*Px[i];
		e -= x[i]*h->th[i];
	}
	for (int i = 0; i < 3; i++) k[i] = Px[i]/s;
	for (int i = 0; i < 3; i++) {
		h->th[i] += k[i]*e;
		if (h->th[i] < heat_lo[i]) h->th[i] = heat_lo[i];
		if (h->th[i] > heat_hi[i]) h->th[i] = heat_hi[i];
	}
	for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++)
		h->P[i][j] = (h->P[i][j] - k[i]*Px[j])/TRAFO_HEAT_LAMBDA;
	// no wind-up: never more spread than the prior
	for (int i = 0; i < 3; i++) if (h->P[i][i] > heat_p0[i]) {
		double c = sqrt(heat_p0[i]/h->P[i][i]);
		for (int j = 0; j < 3; j++) {
			h->P[i][j] *= c;
			h->P[j][i] *= c;
		}
	}
}

/* a trusted reading: the end of a window (learn) and the start of the
 * next; the model starts again from the reading */
static void heat_trusted(trafo_heat_t *h, double t, double raw) {
	if (isnan(h->t)) return;	/* no load ever: no model */
	heat_carry(h, t);
	if (h->ok && h->w_dt >= TRAFO_HEAT_WIN) {
		double len = t - h->w_t0;
		if (len <= TRAFO_HEAT_MAXWIN && h->w_dt >= 0.9*len) {
			double x[3] = { 1, h->w_s2/h->w_dt, -((raw + h->w_T0)/2 - h->w_amb/h->w_dt) };
			heat_rls(h, x, h->C*(raw - h->w_T0)/len);
			h->n++;
		}
		h->ok = 0;
	}
	if (!h->ok) {
		h->ok = 1;
		h->w_t0 = t;
		h->w_T0 = raw;
		h->w_s2 = h->w_amb = h->w_dt = 0;
	}
	h->T = raw;
}

/* the model may stand in for the reading */
static int heat_use(const trafo_t *f) {
	return f->p.model && trafo_heat_ready(f);
}

static void trust(trafo_t *f, double t, double raw, double slaves) {
	f->good = raw;
	f->good_t = t;
	f->value = raw;
	heat_trusted(&f->heat, t, raw);
	if (!isnan(slaves)) {	// the offset of the master against the slaves
		double d = raw - slaves;
		if (f->offset_n < TRAFO_OFFSET_N) {
			f->offset_n++;
			f->offset += (d - f->offset)/f->offset_n;
		} else if (fabs(d - f->offset) < TRAFO_OFFSET_GATE) {
			// slowly (hours), and not with a drift of the reading
			f->offset += TRAFO_OFFSET_ALPHA*(d - f->offset);
		}
	}
}

int trafo_update(trafo_t *f, double t, double raw, double slaves) {
	int jump, ret = 0;
	double est = NAN;

	// exactly 0.0: the reading wasn't there (a dropout of the logger or
	// the inverter), not a temperature; and nonsense
	if (raw == 0 || isnan(raw) || raw < -40 || raw > 250) return 0;
	if (!isnan(slaves) && (slaves == 0 || slaves < -40 || slaves > 250)) slaves = NAN;

	if (!f->init) {
		f->init = 1;
		f->raw = raw;
		f->raw_t = t;
		if (!isnan(slaves) && fabs(raw - slaves) > f->p.slave_diff) {
			// no offset known yet, but this is far off
			f->suspect = 1;
			f->suspect_since = t;
			f->value = f->good = slaves;
			f->good_t = t;
			snprintf(f->reason, sizeof(f->reason), "%.1f K from the slaves at the start",
					raw - slaves);
			return 1;
		}
		trust(f, t, raw, slaves);
		return 0;
	}

	jump = t - f->raw_t <= f->p.jump_dt && fabs(raw - f->raw) > f->p.jump;
	if (jump) {
		f->jumps++;
		f->last_jump_t = t;
	}
	if (!isnan(slaves) && f->offset_n >= TRAFO_OFFSET_N) est = slaves + f->offset;

	if (!f->suspect) {
		if (jump) snprintf(f->reason, sizeof(f->reason), "a jump of %+.1f K in %.0f s",
				raw - f->raw, t - f->raw_t);
		else if (!isnan(est) && fabs(raw - est) > f->p.slave_diff)
			snprintf(f->reason, sizeof(f->reason), "%+.1f K from the slaves", raw - est);
		else {
			trust(f, t, raw, slaves);
			goto out;
		}
		f->suspect = 1;
		f->suspect_since = t;
		f->heat.ok = 0;		/* no window over a suspect reading */
		f->value = !isnan(est) ? est : heat_use(f) ? f->heat.T : f->good;
		ret = 1;
		goto out;
	}

	// suspect: good again?
	if (!jump && !isnan(est) && fabs(raw - est) <= f->p.back) {
		f->suspect = 0;
		trust(f, t, raw, slaves);
		ret = -1;
	} else if (!jump && isnan(est) && heat_use(f) && t - f->last_jump_t >= f->p.quiet &&
			fabs(raw - f->heat.T) <= f->p.margin + f->p.drift*(t - f->good_t)/60) {
		// back within what the model allows
		f->suspect = 0;
		trust(f, t, raw, slaves);
		ret = -1;
	} else if (!jump && isnan(est) && !heat_use(f) && t - f->last_jump_t >= f->p.quiet &&
			fabs(raw - f->good) <= f->p.margin + f->p.rate*(t - f->good_t)/60) {
		f->suspect = 0;
		trust(f, t, raw, slaves);
		ret = -1;
	} else if (isnan(est) && t - f->suspect_since >= f->p.resync) {
		f->suspect = 0;
		trust(f, t, raw, slaves);
		ret = -1;
	} else f->value = !isnan(est) ? est : heat_use(f) ? f->heat.T : f->good;

out:
	f->raw = raw;
	f->raw_t = t;
	return ret;
}

int trafo_bumpy(const trafo_t *f, double t, double hold) {
	if (!f->init) return 0;
	return f->suspect || (f->jumps && t - f->last_jump_t < hold);
}

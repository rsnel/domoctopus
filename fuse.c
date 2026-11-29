/* fuse.c - thermal and magnetic model of a miniature circuit breaker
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
#include "fuse.h"

/* The parameters follow from three points of the model curve (cold,
 * k_trip = 1.25): 2.55 In trips after ~10 s, 1.45 In after ~10 min, and
 * the fast and slow element weigh the same; from cold the heat is
 * I^2 (1 - w e^(-t/tau_fast) - (1 - w) e^(-t/tau_slow)), so at 2.55 In
 * (slow element still cold) 0.5 e^(-10/tau_fast) + 0.5 = 1 - 1.25^2/2.55^2
 * gives tau_fast = 15.3 s, and at 1.45 In (fast element long saturated)
 * 0.5 e^(-600/tau_slow) = 1 - 1.25^2/1.45^2 gives tau_slow = 900 s. */
void fuse_params_default(fuse_params_t *p, double in) {
	p->in = in;
	p->k_trip = 1.25;
	p->k_mag = 5.0;
	p->w_fast = 0.5;
	p->tau_fast = 15.3;
	p->tau_slow = 900.0;
	p->ambient = 30.0;
	p->rise_at_trip = 100.0;
}

/* the heat (A^2) at which it trips, at the ambient temperature */
static double trip_heat(const fuse_params_t *p) {
	double k = (p->rise_at_trip - (p->ambient - 30.0))/p->rise_at_trip;
	double it = p->k_trip*p->in;

	if (k < 0) k = 0;
	return it*it*k;
}

static double heat(const fuse_t *f) {
	return f->p.w_fast*f->h_fast + (1 - f->p.w_fast)*f->h_slow;
}

void fuse_init(fuse_t *f, const fuse_params_t *p, double i) {
	f->p = *p;
	f->h_fast = f->h_slow = i*i;
	f->tripped = 0;
}

int fuse_step(fuse_t *f, double i, double dt) {
	double i2 = i*i;

	if (f->tripped) return f->tripped;
	if (i >= f->p.k_mag*f->p.in) return f->tripped = 2;

	f->h_fast = i2 + (f->h_fast - i2)*exp(-dt/f->p.tau_fast);
	f->h_slow = i2 + (f->h_slow - i2)*exp(-dt/f->p.tau_slow);

	if (heat(f) >= trip_heat(&f->p)) f->tripped = 1;

	return f->tripped;
}

double fuse_load(const fuse_t *f) {
	double t = trip_heat(&f->p);

	return t > 0 ? heat(f)/t : INFINITY;
}

/* the heat after t seconds of a constant current i */
static double heat_after(const fuse_t *f, double i, double t) {
	double i2 = i*i;
	double hf = i2 + (f->h_fast - i2)*exp(-t/f->p.tau_fast);
	double hs = i2 + (f->h_slow - i2)*exp(-t/f->p.tau_slow);

	return f->p.w_fast*hf + (1 - f->p.w_fast)*hs;
}

double fuse_time_to_trip(const fuse_t *f, double i) {
	double trip = trip_heat(&f->p), lo = 0, hi = 0.01;

	if (f->tripped || i >= f->p.k_mag*f->p.in || heat(f) >= trip) return 0;
	if (i*i <= trip) return -1;	/* the heat goes to i^2, below the trip */

	// the first moment the heat reaches the trip: double until past it,
	// then halve the interval
	while (heat_after(f, i, hi) < trip) {
		lo = hi;
		hi *= 2;
	}
	for (int k = 0; k < 60; k++) {
		double mid = (lo + hi)/2;
		if (heat_after(f, i, mid) < trip) lo = mid;
		else hi = mid;
	}

	return hi;
}

/* the heat after t s is i^2 (1 - a) + b, with a and b from the present
 * state; that is linear in i^2, so the largest i follows directly; it is
 * checked at the end of the interval only, which is where the heat is
 * highest when the current is above the present heat of both elements
 * (the case that matters for a limit) */
double fuse_max_current(const fuse_t *f, double t, double margin) {
	double ef = exp(-t/f->p.tau_fast), es = exp(-t/f->p.tau_slow);
	double w = f->p.w_fast;
	double a = w*ef + (1 - w)*es;
	double b = w*f->h_fast*ef + (1 - w)*f->h_slow*es;
	double room = margin*trip_heat(&f->p) - b, i, mag;

	if (f->tripped || room <= 0) return 0;
	i = a < 1 ? sqrt(room/(1 - a)) : INFINITY;

	// stay below the magnetic trip, which acts at once
	mag = 0.999*f->p.k_mag*f->p.in;
	return i < mag ? i : mag;
}

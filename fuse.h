/* fuse.h - thermal and magnetic model of a miniature circuit breaker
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
#ifndef INCLUDE_DOMOCTOPUS_FUSE_H
#define INCLUDE_DOMOCTOPUS_FUSE_H 1

/* A miniature circuit breaker (IEC 60898-1, e.g. C25) trips thermally
 * (a bimetal, slow, depends on the history of the current) or
 * magnetically (instantly, above 5..10 In for a C characteristic).
 *
 * The bimetal is modelled with two first order thermal elements, a fast
 * one (the bimetal itself, tau_fast) and a slow one (the housing and the
 * terminals, tau_slow), both heated by I^2; their weighted sum is the
 * "heat" h, in A^2, which equals I^2 after a long constant current. It
 * trips when h reaches (k_trip In)^2, corrected for the ambient
 * temperature (the curves of IEC 60898 are at 30 °C; hotter means less
 * headroom: the bimetal trips at a fixed temperature, rise_at_trip K
 * above 30 °C).
 *
 * The default parameters are slightly pessimistic, the model trips
 * earlier than a typical breaker, but within the limits of the standard
 * (C characteristic, In <= 32 A, from cold):
 *
 *   I/In    standard                model (cold)   typical breaker
 *   1.13    no trip within 1 h      no trip        no trip
 *   1.25    -                       never trips    no trip
 *   1.40    -                       ~14 min        tens of minutes or longer
 *   1.45    trips within 1 h        ~10 min        ~10..40 min
 *   2.00    -                       ~22 s          ~20..100 s
 *   2.55    trips in 1..60 s        ~10 s          ~10..30 s
 *   3.00    -                       ~6.5 s         ~5..15 s
 *   5..10   magnetic, < 0.1 s       5.0: instant   between 5 and 10
 *
 * After carrying In for a long time ("hot") it trips sooner: at 1.4 In
 * after ~3 min. Never base a limit on the exact trip moment; leave a
 * margin (fuse_max_current() with a margin < 1). */

typedef struct fuse_params_s {
	double in;		/* rated current (A), 25 for a C25 */
	double k_trip;		/* thermal trip at k_trip*In (long), 1.25 */
	double k_mag;		/* magnetic trip at k_mag*In, 5 (C: 5..10) */
	double w_fast;		/* weight of the fast element, 0.5 */
	double tau_fast;	/* s, 15.3 */
	double tau_slow;	/* s, 900 */
	double ambient;		/* °C, 30 (the reference of IEC 60898) */
	double rise_at_trip;	/* K above 30 °C at which the bimetal trips, 100 */
} fuse_params_t;

typedef struct fuse_s {
	fuse_params_t p;
	double h_fast, h_slow;	/* A^2 */
	int tripped;		/* 1 thermal, 2 magnetic */
} fuse_t;

/* the defaults for a breaker of rated current in (C characteristic) */
void fuse_params_default(fuse_params_t *p, double in);

/* cold (no current for a long time): h = 0; hot: as after carrying
 * current i for a long time */
void fuse_init(fuse_t *f, const fuse_params_t *p, double i);

/* current i (A, rms) during dt seconds (exact for a constant current);
 * returns f->tripped (0: not tripped) */
int fuse_step(fuse_t *f, double i, double dt);

/* the heat as a fraction of the heat at which it trips (1: trips) */
double fuse_load(const fuse_t *f);

/* the time (s) until it trips at a constant current i, from the present
 * state; -1 if it never trips at that current, 0 if it trips at once
 * (magnetic, or already tripped) */
double fuse_time_to_trip(const fuse_t *f, double i);

/* the largest constant current (A) that can flow for the next t
 * seconds without the heat exceeding margin times the trip heat (margin
 * <= 1, e.g. 0.8) at the end, and below the magnetic trip; 0 if even
 * no current gets it below that within t (it is hotter already); when it
 * is hotter than the margin, the limit is a current that lets it cool
 * enough within t */
double fuse_max_current(const fuse_t *f, double t, double margin);

#endif /* INCLUDE_DOMOCTOPUS_FUSE_H */

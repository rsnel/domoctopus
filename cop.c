/* cop.c - heating COP estimate of the Daikin 5MXM90N multisplit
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
 *
 * Model (see cop.h):
 * - at 7 °C the power is interpolated piecewise-linearly between the (Q, P)
 *   points min, nom and max of the combination of units that runs;
 * - at other outdoor temperatures the compressor keeps the same relative
 *   speed x = Q/Qmax(T), the COP is scaled with the ratio of Carnot COPs
 *   (condensing and evaporating temperatures depend on the load) and
 *   Qmax/Qmin are derated with the temperature;
 * - below the minimum output: on/off cycling, degradation Cd = 0.25;
 * - defrost penalty between about -10 and +6 °C.
 */
#include <stddef.h>
#include "cop.h"

#define K		273.15
#define T_RATED		7.0
#define T_ROOM		20.0

/* rated heating output of one indoor unit (the single room rows) */
#define Q_FTXP20	2.49
#define Q_FTXP25	3.11

/* estimates */
#define CAP_SLOPE	0.012	/* fraction of max capacity lost per K below 7 °C */
#define CD		0.25	/* cycling degradation coefficient (EN 14825) */

/* heating, 7 °C, kW: Qmin, Qnom, Qmax, Pmin, Pnom, Pmax per combination
 * of n FTXP20 (index) with or without the FTXP25 */
typedef struct combo_s {
	double qmin, qnom, qmax, pmin, pnom, pmax;
} combo_t;

static const combo_t table[5][2] = {	/* [n_20][n_25] */
	{ { 0 }, { 1.39, 3.11, 4.84, 0.36, 0.88, 1.47 } },
	{ { 1.33, 2.49, 4.37, 0.34, 0.67, 1.37 }, { 1.88, 5.50, 8.19, 0.39, 1.37, 2.34 } },
	{ { 1.72, 4.90, 8.02, 0.37, 1.19, 2.33 }, { 2.48, 8.00, 10.57, 0.52, 1.92, 2.54 } },
	{ { 2.33, 7.50, 10.49, 0.50, 1.77, 2.50 }, { 3.06, 10.00, 10.95, 0.55, 2.51, 2.54 } },
	{ { 2.92, 10.00, 10.86, 0.54, 2.53, 2.54 }, { 3.63, 10.00, 11.54, 0.56, 2.05, 2.66 } },
};

static double clamp(double x, double lo, double hi) {
	return x < lo ? lo : x > hi ? hi : x;
}

static double cap_factor(double t) {
	return clamp(1 + CAP_SLOPE*((t < 15.0 ? t : 15.0) - T_RATED), 0.5, 1.1);
}

static double carnot(double x, double t_out) {
	double t_cond = T_ROOM + 12 + 13*x;
	double t_evap = t_out - (2 + 6*x);

	return (t_cond + K)/(t_cond - t_evap);
}

static double defrost_loss(double t) {
	static const double pts[][2] = { { -10, 0.05 }, { -3, 0.12 }, { 2, 0.12 }, { 6, 0.0 } };
	int n = sizeof(pts)/sizeof(*pts);

	if (t <= pts[0][0]) return pts[0][1];
	if (t >= pts[n - 1][0]) return 0.0;
	for (int i = 0; i < n - 1; i++)
		if (pts[i][0] <= t && t <= pts[i + 1][0])
			return pts[i][1] + (pts[i + 1][1] - pts[i][1])*(t - pts[i][0])/(pts[i + 1][0] - pts[i][0]);

	return 0.0;	// not reached
}

/* power (kW) at 7 °C for output q */
static double power_rated(const combo_t *c, double q) {
	if (q <= c->qnom) return c->pmin + (c->pnom - c->pmin)*(q - c->qmin)/(c->qnom - c->qmin);
	return c->pnom + (c->pmax - c->pnom)*(q - c->qnom)/(c->qmax - c->qnom);
}

/* steady COP at output q, compressor speed relative to qmax(T) */
static double cop_steady(const combo_t *c, double q, double qmax, double t_out) {
	double x = q/qmax;
	double q7 = x*c->qmax;		// the same speed at 7 °C

	return q7/power_rated(c, q7)*carnot(x, t_out)/carnot(x, T_RATED);
}

double cop_5mxm90n(int n_active, double t_out, double load, int ftxp25_on,
		double *heat_kw, double *elec_kw) {
	int n20, n25;
	const combo_t *c;
	double f, qmax, qmin, demand, q, cop;

	if (heat_kw) *heat_kw = 0;
	if (elec_kw) *elec_kw = 0;
	if (n_active <= 0) return 0;

	if (n_active >= 5) {
		n20 = 4;
		n25 = 1;
	} else {
		n25 = ftxp25_on ? 1 : 0;
		n20 = n_active - n25;
	}
	c = &table[n20][n25];

	f = cap_factor(t_out);
	qmax = c->qmax*f;
	qmin = c->qmin*f;

	demand = load*(n20*Q_FTXP20 + n25*Q_FTXP25);
	q = demand < qmax ? demand : qmax;

	if (q >= qmin) cop = cop_steady(c, q, qmax, t_out);
	else cop = cop_steady(c, qmin, qmax, t_out)*(1 - CD*(1 - q/qmin));

	cop *= 1 - defrost_loss(t_out);

	if (heat_kw) *heat_kw = q;
	if (elec_kw) *elec_kw = q/cop;

	return cop;
}

/* cooling: the rated EER at 35 °C outside and full output */
#define EER_RATED	4.0
#define EER_MAX		8.0

static double carnot_cool(double t_out, double load) {
	double te = 13.0 - 4.0*load + K;		/* evaporating, °C -> K */
	double tc = t_out + 8.0 + 6.0*load + K;		/* condensing */
	return tc - te > 1 ? te/(tc - te) : te;
}

double eer_5mxm90n(double t_out, double load) {
	if (load < 0.1) load = 0.1;
	if (load > 1) load = 1;
	double e = EER_RATED*carnot_cool(t_out, load)/carnot_cool(35.0, 1.0);
	return e > EER_MAX ? EER_MAX : e;
}

/* sky.c - the position of the sun and the model of our solar panels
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
#include <stdio.h>
#include <string.h>
#include "sky.h"

#define RAD(x)	((x)*M_PI/180)
#define DEG(x)	((x)*180/M_PI)

void sky_sun(double t, double lat, double lon, double *az, double *el) {
	double jc = (t/86400.0 + 2440587.5 - 2451545.0)/36525.0;
	double l0 = fmod(280.46646 + jc*(36000.76983 + jc*0.0003032), 360);
	double m = 357.52911 + jc*(35999.05029 - 0.0001537*jc);
	double e = 0.016708634 - jc*(0.000042037 + 0.0000001267*jc);
	double mr = RAD(m);
	double c = sin(mr)*(1.914602 - jc*(0.004817 + 0.000014*jc)) +
		sin(2*mr)*(0.019993 - 0.000101*jc) + sin(3*mr)*0.000289;
	double omega = 125.04 - 1934.136*jc;
	double app = l0 + c - 0.00569 - 0.00478*sin(RAD(omega));
	double obl = 23 + (26 + (21.448 - jc*(46.815 + jc*(0.00059 - jc*0.001813)))/60)/60 +
		0.00256*cos(RAD(omega));
	double decl = DEG(asin(sin(RAD(obl))*sin(RAD(app))));
	double y = pow(tan(RAD(obl/2)), 2), l0r = RAD(l0);
	double eqt = 4*DEG(y*sin(2*l0r) - 2*e*sin(mr) + 4*e*y*sin(mr)*cos(2*l0r) -
			0.5*y*y*sin(4*l0r) - 1.25*e*e*sin(2*mr));	/* minutes */
	double tst = fmod(fmod(t, 86400)/60 + eqt + 4*lon, 1440);
	double ha, cosz, zen, r, den;

	if (tst < 0) tst += 1440;
	ha = tst/4 < 0 ? tst/4 + 180 : tst/4 - 180;
	cosz = sin(RAD(lat))*sin(RAD(decl)) + cos(RAD(lat))*cos(RAD(decl))*cos(RAD(ha));
	zen = DEG(acos(fmax(-1, fmin(1, cosz))));
	*el = 90 - zen;
	// refraction (NOAA), arc seconds
	if (*el > 85) r = 0;
	else if (*el > 5) {
		double te = tan(RAD(*el));
		r = 58.1/te - 0.07/pow(te, 3) + 0.000086/pow(te, 5);
	} else if (*el > -0.575) r = 1735 + *el*(-518.2 + *el*(103.4 + *el*(-12.79 + *el*0.711)));
	else r = -20.772/tan(RAD(*el));
	*el += r/3600;
	den = cos(RAD(lat))*sin(RAD(zen));
	if (fabs(den) < 1e-9) *az = lat > decl ? 180 : 0;
	else {
		double a = DEG(acos(fmax(-1, fmin(1, (sin(RAD(lat))*cos(RAD(zen)) - sin(RAD(decl)))/den))));
		*az = ha > 0 ? fmod(a + 180, 360) : fmod(540 - a, 360);
	}
}

static int num(const json_t *o, const char *key, double *v) {
	json_t *x = json_object_get(o, key);

	if (!json_is_number(x)) return -1;
	*v = json_number_value(x);
	return 0;
}

int sky_map_load(sky_map_t *m, const json_t *j, char *err, int errlen) {
	json_t *devs = json_object_get(j, "devices"), *v;
	const char *name;

	memset(m, 0, sizeof(*m));
	if (json_integer_value(json_object_get(j, "version")) != 2) {
		snprintf(err, errlen, "not a model of solar_sky.py --model (version 2)");
		return -1;
	}
	if (!json_is_object(devs) || !json_object_size(devs)) {
		snprintf(err, errlen, "no devices");
		return -1;
	}
	json_object_foreach(devs, name, v) {
		sky_dev_t *d = &m->dev[m->n];
		json_t *inv = json_object_get(v, "inverter"), *sky = json_object_get(v, "skyline"),
		       *obs = json_object_get(v, "obstacles"), *x;
		double step;
		size_t i;
		if (m->n == SKY_DEVICES) {
			snprintf(err, errlen, "more than %d inverters", SKY_DEVICES);
			return -1;
		}
		snprintf(d->name, sizeof(d->name), "%s", name);
		if (num(v, "pmax", &d->pmax) || num(v, "k", &d->k) || num(v, "tilt", &d->tilt) ||
				num(v, "azimuth", &d->azimuth) || num(v, "diffuse", &d->diffuse) ||
				num(v, "gt", &d->gt) || num(v, "skyline_step", &step)) {
			snprintf(err, errlen, "%s: pmax, k, tilt, azimuth, diffuse, gt and skyline_step", name);
			return -1;
		}
		if (!(d->pmax > 0) || !(d->k > 0) || !(d->tilt >= 0 && d->tilt <= 90) ||
				!(d->azimuth >= 0 && d->azimuth < 360) || !(d->diffuse >= 0 && d->diffuse <= 3) ||
				!(fabs(d->gt) < 0.02)) {
			snprintf(err, errlen, "%s: a value out of range", name);
			return -1;
		}
		if (!json_is_array(inv) || json_array_size(inv) != 4) {
			snprintf(err, errlen, "%s: inverter is [pn, l0, l1, l2]", name);
			return -1;
		}
		d->pn = json_number_value(json_array_get(inv, 0));
		d->l0 = json_number_value(json_array_get(inv, 1));
		d->l1 = json_number_value(json_array_get(inv, 2));
		d->l2 = json_number_value(json_array_get(inv, 3));
		if (!(d->pn > 0) || !(d->l0 >= 0) || !(d->l1 >= 0) || !(d->l2 > 0)) {
			snprintf(err, errlen, "%s: inverter: pn > 0, l0 and l1 >= 0, l2 > 0", name);
			return -1;
		}
		if (step != SKY_STEP || !json_is_array(sky) || json_array_size(sky) != SKY_BINS) {
			snprintf(err, errlen, "%s: the skyline: %d bins of %g degrees", name, SKY_BINS, SKY_STEP);
			return -1;
		}
		json_array_foreach(sky, i, x) {
			double h = json_number_value(x);
			if (!json_is_number(x) || !(h >= 0 && h <= SKY_H_MAX)) {
				snprintf(err, errlen, "%s: skyline %zu: 0 to %d degrees", name, i, SKY_H_MAX);
				return -1;
			}
			d->h0[i] = d->h[i] = h;
		}
		if (obs && (!json_is_array(obs) || json_array_size(obs) > SKY_OBSTACLES)) {
			snprintf(err, errlen, "%s: at most %d obstacles", name, SKY_OBSTACLES);
			return -1;
		}
		json_array_foreach(obs, i, x) {
			sky_obstacle_t *o = &d->ob[d->nob++];
			if (json_array_size(x) != 4) {
				snprintf(err, errlen, "%s: an obstacle is [a1, a2, el, tau]", name);
				return -1;
			}
			o->a1 = json_number_value(json_array_get(x, 0));
			o->a2 = json_number_value(json_array_get(x, 1));
			o->el = json_number_value(json_array_get(x, 2));
			o->tau = json_number_value(json_array_get(x, 3));
			if (!(o->a1 < o->a2) || !(o->tau >= 0 && o->tau <= 1)) {
				snprintf(err, errlen, "%s: obstacle %zu: a1 < a2, tau 0 to 1", name, i);
				return -1;
			}
		}
		m->n++;
	}
	return 0;
}

int sky_bin(double az) {
	int b = (int)floor(az/SKY_STEP)%SKY_BINS;

	return b < 0 ? b + SKY_BINS : b;
}

/* the AC power of the DC power (W): the loss model inverted */
static double sky_ac(const sky_dev_t *v, double pdc) {
	double x = pdc/v->pn, disc;

	if (!(x > v->l0)) return 0;
	disc = (1 + v->l1)*(1 + v->l1) - 4*v->l2*(v->l0 - x);
	return v->pn*(-(1 + v->l1) + sqrt(fmax(disc, 0)))/(2*v->l2);
}

static double sky_dc(const sky_dev_t *v, double pac) {
	double p = pac/v->pn;

	return p > 0 ? v->pn*(p + v->l0 + v->l1*p + v->l2*p*p) : 0;
}

/* the beam and the diffuse light (+ the ground) on the panels, W/m2; the
 * beam without the shade */
static void sky_poa(const sky_dev_t *v, double az, double el, double dni, double dhi, double ghi,
		double *beam, double *diff) {
	double b = RAD(v->tilt), cosi = sin(RAD(el))*cos(b) + cos(RAD(el))*sin(b)*cos(RAD(az - v->azimuth));
	double iam = cosi > 0.05 ? 1 - SKY_IAM_B0*(1/cosi - 1) : 0;

	if (isnan(ghi)) ghi = dni*fmax(0, sin(RAD(el))) + dhi;
	*beam = dni*fmax(0, cosi)*fmax(0, fmin(1, iam));
	*diff = v->diffuse*(dhi*(1 + cos(b))/2*SKY_DIFF_IAM + ghi*SKY_ALBEDO*(1 - cos(b))/2);
}

/* the shade: the skyline and the obstacles */
static double sky_shade(const sky_dev_t *v, double az, double el, int skyline) {
	double s = skyline && el < v->h[sky_bin(az)] ? SKY_TAU_H : 1;

	for (int i = 0; i < v->nob; i++)
		if (az >= v->ob[i].a1 && az <= v->ob[i].a2 && el <= v->ob[i].el) s *= v->ob[i].tau;
	return s;
}

static double sky_dc_of(const sky_dev_t *v, double g, double t_air) {
	return v->k*g*(1 + v->gt*(t_air + SKY_NOCT_K*g - 25));
}

double sky_dev_power(const sky_dev_t *v, double az, double el, double dni, double dhi, double ghi, double t_air) {
	double beam, diff, g;

	if (!(el > 0) || !(dni >= 0) || !(dhi >= 0)) return 0;
	if (isnan(t_air)) t_air = 15;
	sky_poa(v, az, el, dni, dhi, ghi, &beam, &diff);
	g = beam*sky_shade(v, az, el, 1) + diff;
	return fmin(v->pmax, sky_ac(v, sky_dc_of(v, g, t_air)));
}

double sky_power(const sky_map_t *m, double az, double el, double dni, double dhi, double ghi, double t_air) {
	double p = 0;

	for (int i = 0; i < m->n; i++) p += sky_dev_power(&m->dev[i], az, el, dni, dhi, ghi, t_air);
	return p;
}

double sky_quarter(const sky_map_t *m, long long s, double lat, double lon, double dni, double dhi,
		double ghi, double t_air) {
	double az, el;

	sky_sun(s + 450, lat, lon, &az, &el);
	return sky_power(m, az, el, dni, dhi, ghi, t_air)/4000;
}

double sky_through(const sky_dev_t *v, double az, double el, double dni, double dhi, double ghi,
		double t_air, double p_ac, double *beam) {
	double diff, pdc, a, b, g, ob;

	*beam = 0;
	if (!(el > 0) || !(dni >= 0) || !(dhi >= 0) || !(p_ac >= 0)) return NAN;
	if (isnan(t_air)) t_air = 15;
	sky_poa(v, az, el, dni, dhi, ghi, beam, &diff);
	ob = sky_shade(v, az, el, 0);
	if (!(*beam*ob > 1)) return NAN;
	// k g (1 + gt (t_air + c g - 25)) = pdc: g
	pdc = sky_dc(v, p_ac);
	a = v->k*v->gt*SKY_NOCT_K;
	b = v->k*(1 + v->gt*(t_air - 25));
	g = fabs(a) > 1e-12 ? (-b + sqrt(fmax(b*b + 4*a*pdc, 0)))/(2*a) : pdc/b;
	return (g - diff)/(*beam*ob);
}

/* how wrong the skyline is for a quarter with s of the beam through: 0
 * to 1, about SKY_MID the border (half through, a chimney, is not behind
 * the skyline); as sky_cost() in tools/solar_sky.py */
static double sky_cost(double s, int blocked) {
	return blocked ? fmax(0, fmin(1, (s - SKY_TAU_H)/(SKY_MID - SKY_TAU_H))) :
		fmax(0, fmin(1, (1 - s)/(1 - SKY_MID)));
}

void sky_bin_h(sky_dev_t *v, int b) {
	double best = INFINITY, bh = v->h0[b];

	for (int k = 0; k <= 2*SKY_H_MAX; k++) {
		double h = k/2.0, c = SKY_PRIOR_COST*fmin(1, fabs(h - v->h0[b])/2);
		for (int i = 0; i < SKY_OBS; i++) if (v->obs[b][i].t)
			c += sky_cost(v->obs[b][i].s, v->obs[b][i].el < h);
		// the year fit wins a tie
		if (c < best - 1e-9 || (fabs(c - best) <= 1e-9 && fabs(h - v->h0[b]) < fabs(bh - v->h0[b]))) {
			best = c;
			bh = h;
		}
	}
	v->h[b] = bh;
}

int sky_learn(sky_dev_t *v, double az, double el, double s, long long t) {
	int b = sky_bin(az);

	v->obs[b][v->next[b]].el = el;
	v->obs[b][v->next[b]].s = s;
	v->obs[b][v->next[b]].t = t;
	v->next[b] = (v->next[b] + 1)%SKY_OBS;
	sky_bin_h(v, b);
	return b;
}

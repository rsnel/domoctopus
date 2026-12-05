/* sky.c - the position of the sun and the map of our solar panels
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

int sky_map_load(sky_map_t *m, const json_t *j, char *err, int errlen) {
	json_t *edges = json_object_get(j, "elev_edges"), *devs = json_object_get(j, "devices"), *v;
	const char *name;
	size_t i;

	memset(m, 0, sizeof(*m));
	m->az_step = json_integer_value(json_object_get(j, "az_step"));
	if (json_integer_value(json_object_get(j, "version")) != 1 || m->az_step <= 0 ||
			360%m->az_step || 360/m->az_step > SKY_AZ) {
		snprintf(err, errlen, "not a map of solar_sky.py version 1 (az_step)");
		return -1;
	}
	if (!json_is_array(edges) || json_array_size(edges) < 2 || json_array_size(edges) > SKY_EL + 1) {
		snprintf(err, errlen, "elev_edges: 2 to %d edges", SKY_EL + 1);
		return -1;
	}
	m->nel = json_array_size(edges) - 1;
	json_array_foreach(edges, i, v) {
		m->edges[i] = json_number_value(v);
		if (i && !(m->edges[i] > m->edges[i - 1])) {
			snprintf(err, errlen, "elev_edges must increase");
			return -1;
		}
	}
	if (!json_is_object(devs) || !json_object_size(devs)) {
		snprintf(err, errlen, "no devices");
		return -1;
	}
	json_object_foreach(devs, name, v) {
		json_t *cells = json_object_get(v, "cells"), *cl;
		size_t k;
		if (m->n == SKY_DEVICES) {
			snprintf(err, errlen, "more than %d inverters", SKY_DEVICES);
			return -1;
		}
		snprintf(m->name[m->n], sizeof(m->name[m->n]), "%s", name);
		m->pmax[m->n] = json_number_value(json_object_get(v, "pmax"));
		if (!(m->pmax[m->n] > 0) || !json_is_array(cells)) {
			snprintf(err, errlen, "%s: pmax and cells", name);
			return -1;
		}
		for (int a = 0; a < SKY_AZ; a++) for (int e = 0; e < SKY_EL; e++)
			m->b[m->n][a][e] = m->d[m->n][a][e] = NAN;
		json_array_foreach(cells, k, cl) {
			int az = json_integer_value(json_array_get(cl, 0)), e = -1;
			double el = json_number_value(json_array_get(cl, 1));
			for (int x = 0; x < m->nel; x++) if (m->edges[x] == el) e = x;
			if ((json_array_size(cl) != 4 && json_array_size(cl) != 8) || az < 0 || az >= 360 || az%m->az_step || e < 0) {
				snprintf(err, errlen, "%s: a bad cell (%zu)", name, k);
				return -1;
			}
			m->b[m->n][az/m->az_step][e] = m->b0[m->n][az/m->az_step][e] =
				json_number_value(json_array_get(cl, 2));
			m->d[m->n][az/m->az_step][e] = json_number_value(json_array_get(cl, 3));
			if (json_array_size(cl) == 8) {	/* learned (the database) */
				int a = az/m->az_step;
				m->sxx[m->n][a][e] = json_number_value(json_array_get(cl, 4));
				m->sxr[m->n][a][e] = json_number_value(json_array_get(cl, 5));
				m->nl[m->n][a][e] = json_integer_value(json_array_get(cl, 6));
				m->tl[m->n][a][e] = json_integer_value(json_array_get(cl, 7));
				sky_cell_b(m, m->n, a, e);
			}
		}
		for (int a = 0; a < 360/m->az_step; a++) for (int e = 0; e < m->nel; e++)
			if (isnan(m->b[m->n][a][e])) {
				snprintf(err, errlen, "%s: cell %d,%g is missing", name, a*m->az_step, m->edges[e]);
				return -1;
			}
		m->n++;
	}
	return 0;
}

int sky_cell(const sky_map_t *m, double az, double el, int *a, int *e) {
	if (!(el >= m->edges[0]) || !isfinite(az)) return -1;
	*e = -1;
	for (int x = 0; x < m->nel; x++) if (el >= m->edges[x]) *e = x;
	if (*e < 0 || el >= m->edges[m->nel]) *e = m->nel - 1;
	*a = ((int)floor(az/m->az_step))%(360/m->az_step);
	if (*a < 0) *a += 360/m->az_step;
	return 0;
}

void sky_cell_b(sky_map_t *m, int i, int a, int e) {
	double k = SKY_PRIOR*(double)SKY_DNI_REF*SKY_DNI_REF;
	double b = (k*m->b0[i][a][e] + m->sxr[i][a][e])/(k + m->sxx[i][a][e]);

	m->b[i][a][e] = b > 0 ? b : 0;
}

void sky_learn(sky_map_t *m, int i, int a, int e, double dni, double dhi, double p, long long t) {
	if (m->tl[i][a][e] && t > m->tl[i][a][e]) {
		double f = exp2(-(t - m->tl[i][a][e])/SKY_HALFLIFE);
		m->sxx[i][a][e] *= f;
		m->sxr[i][a][e] *= f;
	}
	m->sxx[i][a][e] += dni*dni;
	m->sxr[i][a][e] += dni*(p - m->d[i][a][e]*dhi);
	m->nl[i][a][e]++;
	if (t > m->tl[i][a][e]) m->tl[i][a][e] = t;
	sky_cell_b(m, i, a, e);
}

double sky_power(const sky_map_t *m, double az, double el, double dni, double dhi) {
	int a, e;
	double p = 0;

	if (!(dni >= 0) || !(dhi >= 0) || sky_cell(m, az, el, &a, &e)) return 0;
	for (int i = 0; i < m->n; i++) p += fmin(m->pmax[i], m->b[i][a][e]*dni + m->d[i][a][e]*dhi);
	return p;
}

double sky_quarter(const sky_map_t *m, long long s, double lat, double lon, double dni, double dhi) {
	double az, el;

	sky_sun(s + 450, lat, lon, &az, &el);
	return sky_power(m, az, el, dni, dhi)/4000;
}

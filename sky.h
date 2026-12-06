/* sky.h - the position of the sun and the map of our solar panels: what
 * they give with the sun in a part of the sky, from the radiation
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
#ifndef INCLUDE_DOMOCTOPUS_SKY_H
#define INCLUDE_DOMOCTOPUS_SKY_H 1

#include <jansson.h>

/* the azimuth (degrees from north, clockwise) and elevation (degrees,
 * with refraction) of the sun at unix time t (UTC) at lat, lon (degrees,
 * north and east positive): the NOAA solar position algorithm, about
 * 0.01 degree (the same as tools/solar_sky.py) */
void sky_sun(double t, double lat, double lon, double *az, double *el);

#define SKY_DEVICES	8
#define SKY_STEP	2.5	/* degrees of azimuth per bin of the skyline */
#define SKY_BINS	144
#define SKY_OBSTACLES	4
#define SKY_OBS		16	/* the clear quarters kept per bin (learning) */
#define SKY_H_MAX	45	/* degrees, the highest skyline */

/* the fixed parts of the model (also in tools/solar_sky.py) */
#define SKY_IAM_B0	0.05	/* ASHRAE incidence angle modifier */
#define SKY_DIFF_IAM	0.95	/* ... of the diffuse light */
#define SKY_ALBEDO	0.2	/* the ground */
#define SKY_NOCT_K	(25.0/800)	/* K per W/m2 of the panels above the air */
#define SKY_TAU_H	0.03	/* of the beam below the skyline */
#define SKY_MID		0.3	/* learning: less of the beam through is behind it */
#define SKY_PRIOR_COST	1.5	/* moving the skyline more than 2 degrees from the
				 * year fit costs this: 2 clear quarters must say so */

/* the model of tools/solar_sky.py --model (version 2), per inverter: the
 * panels (k W per W/m2 on them at 25 degrees C, tilt, azimuth, the part
 * of the diffuse light that reaches them, the temperature coefficient),
 * the inverter (loss = pn (l0 + l1 p + l2 p^2), p = AC/pn; clipping at
 * pmax) and the shade: below the skyline (per bin of SKY_STEP degrees)
 * only SKY_TAU_H of the beam gets through, an obstacle (a chimney) lets
 * tau through below el between azimuth a1 and a2 */
typedef struct sky_obstacle_s {
	double a1, a2, el, tau;
} sky_obstacle_t;

typedef struct sky_obs_s {
	float el, s;		/* the sun, the part of the beam that got through */
	long long t;		/* unix time, 0: none */
} sky_obs_t;

typedef struct sky_dev_s {
	char name[32];
	double pmax, pn, l0, l1, l2;
	double k, tilt, azimuth, diffuse, gt;
	float h0[SKY_BINS], h[SKY_BINS];	/* the skyline: of the year fit, now */
	int nob;
	sky_obstacle_t ob[SKY_OBSTACLES];
	/* learning: per bin the last SKY_OBS clear quarters */
	sky_obs_t obs[SKY_BINS][SKY_OBS];
	int next[SKY_BINS];
} sky_dev_t;

typedef struct sky_map_s {
	int n;
	sky_dev_t dev[SKY_DEVICES];
} sky_map_t;

/* the model from the json of solar_sky.py --model; 0, or -1 with a
 * reason in err */
int sky_map_load(sky_map_t *m, const json_t *j, char *err, int errlen);

/* the bin of the skyline of azimuth az */
int sky_bin(double az);

/* the AC power (W) of an inverter with the sun at az, el, the radiation
 * DNI, DHI and GHI (W/m2; GHI NAN: from DNI and DHI) and the air at
 * t_air (degrees C, NAN: 15); 0 with the sun below the horizon */
double sky_dev_power(const sky_dev_t *v, double az, double el, double dni, double dhi, double ghi, double t_air);

/* all inverters */
double sky_power(const sky_map_t *m, double az, double el, double dni, double dhi, double ghi, double t_air);

/* the energy (kWh) in the quarter that starts at s (the sun in its
 * middle) */
double sky_quarter(const sky_map_t *m, long long s, double lat, double lon, double dni, double dhi,
		double ghi, double t_air);

/* the part of the beam (on the panels, without the skyline) that got
 * through when the inverter made p_ac (W): about 1 in the sun, about 0
 * behind the skyline; the beam on the panels (W/m2) in *beam; NAN: unknown */
double sky_through(const sky_dev_t *v, double az, double el, double dni, double dhi, double ghi,
		double t_air, double p_ac, double *beam);

/* learn from a clear quarter at t: the sun at az, el, s of the beam got
 * through (sky_through); the skyline of its bin is computed again;
 * returns the bin */
int sky_learn(sky_dev_t *v, double az, double el, double s, long long t);

/* the skyline of a bin from the year fit and the clear quarters in it */
void sky_bin_h(sky_dev_t *v, int b);

#endif /* INCLUDE_DOMOCTOPUS_SKY_H */

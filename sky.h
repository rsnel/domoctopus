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
#define SKY_AZ		72	/* cells of 5 degrees */
#define SKY_EL		20

/* the map of tools/solar_sky.py --map: per inverter its maximum and per
 * cell of the sky (azimuth in steps of az_step, elevation between
 * edges) b and d of P = min(pmax, b DNI + d DHI) (W, W/m2) */
typedef struct sky_map_s {
	int n;			/* inverters */
	char name[SKY_DEVICES][32];
	double pmax[SKY_DEVICES];
	int az_step, nel;
	double edges[SKY_EL + 1];
	float b[SKY_DEVICES][SKY_AZ][SKY_EL], d[SKY_DEVICES][SKY_AZ][SKY_EL];
} sky_map_t;

/* the map from the json of solar_sky.py; 0, or -1 with a reason in err */
int sky_map_load(sky_map_t *m, const json_t *j, char *err, int errlen);

/* the power (W, all inverters) with the sun at az, el and the radiation
 * DNI and DHI (W/m2); 0 with the sun below the horizon */
double sky_power(const sky_map_t *m, double az, double el, double dni, double dhi);

/* the energy (kWh) in the quarter that starts at s (the sun in its
 * middle) */
double sky_quarter(const sky_map_t *m, long long s, double lat, double lon, double dni, double dhi);

#endif /* INCLUDE_DOMOCTOPUS_SKY_H */

/* openmeteo.h - the answers of Open-Meteo: the forecast of the sun at
 * home (as solar_fetch.py) and the German wind and solar index and the
 * temperature of De Bilt (as de_weather.py), as rows for the table ned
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
#ifndef INCLUDE_DOMOCTOPUS_OPENMETEO_H
#define INCLUDE_DOMOCTOPUS_OPENMETEO_H 1

#include <stddef.h>
#include <time.h>

#define OM_FORECAST	"https://api.open-meteo.com/v1/forecast"

/* a row of the table ned (ned.sql): classification 1 forecast, 2 measured */
typedef struct fx_row_s {
	long long start;	/* unix, the start of the quarter */
	int type, cls;
	double cap, vol;	/* capacity (kW), volume (kWh, or the index, W/m2, C) */
	long long upd;		/* lastupdate (unix), 0: none */
} fx_row_t;

/* a growing array of rows */
typedef struct fx_rows_s {
	fx_row_t *r;
	int n, size;
} fx_rows_t;

int fx_rows_add(fx_rows_t *rows, long long start, int type, int cls, double cap, double vol, long long upd);
void fx_rows_free(fx_rows_t *rows);

/* the sun at home, types 211 global horizontal, 212 direct normal, 213
 * diffuse horizontal radiation (W/m2), 214 the temperature at 2 m (C),
 * forecasts (classification 1), per quarter */
#define OM_GHI	211
#define OM_DNI	212
#define OM_DHI	213
#define OM_TEMP	214

/* the query (after OM_FORECAST "?") for the sun at lat, lon */
void om_solar_query(char *buf, size_t size, double lat, double lon, int days_ahead);

/* the answer: 0 ok, -1 an error (err) */
int om_solar_parse(const char *text, fx_rows_t *rows, char *err, size_t errsize);

/* the German wind (201) and solar (202) index, 0 to 1, and the
 * temperature of De Bilt (203, C), per quarter, measured when the quarter
 * has passed at now, else forecast */
#define OM_DE_WIND	201
#define OM_DE_SOLAR	202
#define OM_NL_TEMP	203

void om_de_query(char *buf, size_t size, int days_back, int days_ahead);
int om_de_parse(const char *text, time_t now, fx_rows_t *rows, char *err, size_t errsize);

/* the share of the rated power of a wind turbine at v m/s (100 m) */
double om_power_curve(double v);

#endif /* INCLUDE_DOMOCTOPUS_OPENMETEO_H */

/* openmeteo.c - the answers of Open-Meteo: the forecast of the sun at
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <jansson.h>
#include "openmeteo.h"

#define QUARTER 900

int fx_rows_add(fx_rows_t *rows, long long start, int type, int cls, double cap, double vol, long long upd) {
	if (rows->n == rows->size) {
		int ns = rows->size ? 2*rows->size : 1024;
		fx_row_t *nr = realloc(rows->r, ns*sizeof(*nr));
		if (!nr) return -1;
		rows->r = nr;
		rows->size = ns;
	}
	rows->r[rows->n++] = (fx_row_t){ start, type, cls, cap, vol, upd };
	return 0;
}

void fx_rows_free(fx_rows_t *rows) {
	free(rows->r);
	rows->r = NULL;
	rows->n = rows->size = 0;
}

/* the sun at home: per 15 minutes, the radiation the average of the
 * preceding 15 minutes, the temperature at the time: both for the quarter
 * that ends at the time */
static const struct { const char *var; int type; } solar_vars[] = {
	{ "shortwave_radiation", OM_GHI }, { "direct_normal_irradiance", OM_DNI },
	{ "diffuse_radiation", OM_DHI }, { "temperature_2m", OM_TEMP },
};

void om_solar_query(char *buf, size_t size, double lat, double lon, int days_ahead) {
	snprintf(buf, size, "latitude=%.4f&longitude=%.4f&minutely_15=shortwave_radiation%%2Cdirect_normal_irradiance"
			"%%2Cdiffuse_radiation%%2Ctemperature_2m&forecast_days=%d&past_days=1&timeformat=unixtime&timezone=GMT",
			lat, lon, days_ahead);
}

int om_solar_parse(const char *text, fx_rows_t *rows, char *err, size_t errsize) {
	json_error_t je;
	json_t *j = json_loads(text, 0, &je), *m, *times;
	int r = -1;

	if (!j) {
		snprintf(err, errsize, "no json: %s", je.text);
		return -1;
	}
	m = json_object_get(j, "minutely_15");
	times = json_object_get(m, "time");
	if (!json_is_array(times)) {
		snprintf(err, errsize, "no minutely_15 in the answer");
		goto out;
	}
	for (size_t i = 0; i < json_array_size(times); i++) {
		json_t *t = json_array_get(times, i);
		if (!json_is_number(t)) continue;
		for (size_t k = 0; k < sizeof(solar_vars)/sizeof(*solar_vars); k++) {
			json_t *x = json_array_get(json_object_get(m, solar_vars[k].var), i);
			if (!json_is_number(x)) continue;
			if (fx_rows_add(rows, (long long)json_number_value(t) - QUARTER, solar_vars[k].type, 1, 0,
						json_number_value(x), 0)) {
				snprintf(err, errsize, "out of memory");
				goto out;
			}
		}
	}
	if (!rows->n) {
		snprintf(err, errsize, "an empty forecast");
		goto out;
	}
	r = 0;
out:
	json_decref(j);
	return r;
}

/* the German index: (latitude, longitude, weight as wind point, as solar
 * point, as temperature point), as de_weather.py; the coordinates as text
 * the way Python writes them */
#define WEIGHT_SEA 0.06
static const struct { const char *lat, *lon; double w, s, t; } points[] = {
	{ "54.5", "9.3", 1, 0, 0 },		/* Schleswig-Holstein */
	{ "53.3", "7.6", 1, 0, 0 },		/* Ostfriesland */
	{ "52.8", "9.8", 1, 1, 0 },		/* Lower Saxony */
	{ "53.6", "12.4", 1, 0, 0 },		/* Mecklenburg */
	{ "52.4", "13.0", 1, 1, 0 },		/* Brandenburg */
	{ "51.9", "11.6", 1, 0, 0 },		/* Saxony-Anhalt */
	{ "51.5", "7.5", 1, 1, 0 },		/* North Rhine-Westphalia */
	{ "54.2", "6.5", WEIGHT_SEA*7, 0, 0 },	/* North Sea (German Bight) */
	{ "54.8", "14.0", WEIGHT_SEA*2, 0, 0 },	/* Baltic */
	{ "48.4", "11.6", 0, 2, 0 },		/* Bavaria, north of Munich */
	{ "49.4", "11.1", 0, 1, 0 },		/* Franconia */
	{ "48.7", "9.2", 0, 2, 0 },		/* Baden-Wuerttemberg */
	{ "51.1", "13.4", 0, 1, 0 },		/* Saxony */
	{ "52.1", "5.18", 0, 0, 1 },		/* De Bilt (KNMI) */
};
#define NPOINTS ((int)(sizeof(points)/sizeof(*points)))

void om_de_query(char *buf, size_t size, int days_back, int days_ahead) {
	size_t len = 0;

	len += snprintf(buf + len, size - len, "latitude=");
	for (int i = 0; i < NPOINTS && len < size; i++)
		len += snprintf(buf + len, size - len, "%s%s", i ? "%2C" : "", points[i].lat);
	if (len < size) len += snprintf(buf + len, size - len, "&longitude=");
	for (int i = 0; i < NPOINTS && len < size; i++)
		len += snprintf(buf + len, size - len, "%s%s", i ? "%2C" : "", points[i].lon);
	if (len < size) snprintf(buf + len, size - len, "&hourly=wind_speed_100m%%2Cshortwave_radiation%%2Ctemperature_2m"
			"&wind_speed_unit=ms&timeformat=unixtime&timezone=GMT&past_days=%d&forecast_days=%d",
			days_back, days_ahead);
}

double om_power_curve(double v) {
	if (v < 3 || v > 25) return 0;
	if (v >= 12) return 1;
	return (v*v*v - 27)/(12*12*12 - 27);
}

/* an hourly series of a location: the times, the values (NaN: none) */
typedef struct series_s {
	long long *t;
	double *wind, *rad, *temp;	/* NULL: not in the answer */
	int n;
} series_t;

static double *values(json_t *a, int n) {
	double *v;

	if (!json_is_array(a)) return NULL;
	if (!(v = malloc(n*sizeof(*v)))) return NULL;
	for (int i = 0; i < n; i++) {
		json_t *x = json_array_get(a, i);
		v[i] = json_is_number(x) ? json_number_value(x) : NAN;
	}
	return v;
}

static long long floordiv(long long a, long long b) {
	long long q = a/b;
	return (a%b != 0 && (a < 0) != (b < 0)) ? q - 1 : q;
}

/* linear between the hours, NaN where a value is missing */
static double interp(const series_t *s, const double *v, long long t) {
	long long k;

	if (!v || !s->n || t < s->t[0] || t > s->t[s->n - 1]) return NAN;
	k = s->n > 1 ? floordiv(t - s->t[0], 3600) : 0;
	if (s->n > 1 && k > s->n - 2) k = s->n - 2;
	if (t == s->t[k] || s->n == 1) return v[k];
	if (isnan(v[k]) || isnan(v[k + 1])) return NAN;
	return v[k] + (v[k + 1] - v[k])*(t - s->t[k])/(double)(s->t[k + 1] - s->t[k]);
}

/* the value of the hour that ends after t (a mean of the preceding hour) */
static double preceding(const series_t *s, const double *v, long long t) {
	long long k;

	if (!v || !s->n) return NAN;
	k = floordiv(t - s->t[0], 3600) + 1;
	if (k < 0 || k >= s->n) return NAN;
	return v[k];
}

int om_de_parse(const char *text, time_t now, fx_rows_t *rows, char *err, size_t errsize) {
	json_error_t je;
	json_t *j = json_loads(text, 0, &je), *locs;
	series_t s[NPOINTS];
	int r = -1, nloc;
	long long start = 0, end = 0;

	memset(s, 0, sizeof(s));
	if (!j) {
		snprintf(err, errsize, "no json: %s", je.text);
		return -1;
	}
	if (json_is_array(j)) locs = j;
	else {
		locs = json_array();
		json_array_append(locs, j);
	}
	nloc = json_array_size(locs);
	if (nloc != NPOINTS) {
		snprintf(err, errsize, "%d locations in the answer, %d asked", nloc, NPOINTS);
		goto out;
	}
	for (int i = 0; i < NPOINTS; i++) {
		json_t *h = json_object_get(json_array_get(locs, i), "hourly"), *t = json_object_get(h, "time");
		int n = json_array_size(t);
		if (!n) {
			snprintf(err, errsize, "no hourly data in the answer");
			goto out;
		}
		if (!(s[i].t = malloc(n*sizeof(*s[i].t)))) goto oom;
		for (int k = 0; k < n; k++) s[i].t[k] = (long long)json_number_value(json_array_get(t, k));
		s[i].n = n;
		s[i].wind = values(json_object_get(h, "wind_speed_100m"), n);
		s[i].rad = values(json_object_get(h, "shortwave_radiation"), n);
		s[i].temp = values(json_object_get(h, "temperature_2m"), n);
		if (!i || s[i].t[0] > start) start = s[i].t[0];
		if (!i || s[i].t[n - 1] < end) end = s[i].t[n - 1];
	}
	start += ((-start)%QUARTER + QUARTER)%QUARTER;	/* up to a quarter (Python: -start % QUARTER) */

	for (long long q = start; q < end; q += QUARTER) {
		long long mid = q + QUARTER/2;
		double w = 0, sw = 0, so = 0, ss = 0, tt = 0, st = 0;
		int ok = 1;
		int cls = q + QUARTER <= now ? 2 : 1;

		for (int i = 0; i < NPOINTS; i++) {
			if (points[i].t && st >= 0) {
				double v = interp(&s[i], s[i].temp, mid);
				if (isnan(v)) st = -1;	/* no temperature: the others still count */
				else {
					tt += points[i].t*v;
					st += points[i].t;
				}
			}
			if (points[i].w) {
				double v = interp(&s[i], s[i].wind, mid);
				if (isnan(v)) { ok = 0; break; }
				w += points[i].w*om_power_curve(v);
				sw += points[i].w;
			}
			if (points[i].s) {
				double v = preceding(&s[i], s[i].rad, mid);
				if (isnan(v)) { ok = 0; break; }
				so += points[i].s*(v > 0 ? v : 0)/1000;
				ss += points[i].s;
			}
		}
		if (st > 0 && fx_rows_add(rows, q, OM_NL_TEMP, cls, 0, tt/st, now)) goto oom;
		if (!ok) continue;
		if (fx_rows_add(rows, q, OM_DE_WIND, cls, 0, w/sw, now)) goto oom;
		if (fx_rows_add(rows, q, OM_DE_SOLAR, cls, 0, so/ss, now)) goto oom;
	}
	r = 0;
	goto out;
oom:
	snprintf(err, errsize, "out of memory");
out:
	for (int i = 0; i < NPOINTS; i++) {
		free(s[i].t);
		free(s[i].wind);
		free(s[i].rad);
		free(s[i].temp);
	}
	if (locs != j) json_decref(locs);
	json_decref(j);
	return r;
}

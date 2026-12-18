/* test_fetchers.c - the parsing of the fetchers (openmeteo.c, ...);
 * with arguments it prints the rows of an answer, for
 * tools/test_fetch_diff.py (the same answer through the Python scripts)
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
#include "openmeteo.h"

static int n_checks, n_failures;
#define CHECK(cond, ...) do { \
	n_checks++; \
	if (!(cond)) { n_failures++; printf("FAIL "); } else printf("ok   "); \
	printf(__VA_ARGS__); printf("\n"); \
} while (0)

static char *slurp(const char *path) {
	FILE *f = fopen(path, "rb");
	char *buf;
	long n;

	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	n = ftell(f);
	fseek(f, 0, SEEK_SET);
	buf = malloc(n + 1);
	if (fread(buf, 1, n, f) != (size_t)n) n = 0;
	buf[n] = 0;
	fclose(f);
	return buf;
}

static int find(const fx_rows_t *r, long long start, int type, double *vol, int *cls) {
	for (int i = 0; i < r->n; i++) if (r->r[i].start == start && r->r[i].type == type) {
		if (vol) *vol = r->r[i].vol;
		if (cls) *cls = r->r[i].cls;
		return 1;
	}
	return 0;
}

/* the answers of the selftests of the Python scripts */
static void test_openmeteo(void) {
	char err[256] = "", q[2048];
	fx_rows_t r = { 0 };
	double v;
	int cls;
	long long t0 = 1796083200;

	om_solar_query(q, sizeof(q), 52.0, 5.0, 3);
	CHECK(strstr(q, "minutely_15=shortwave_radiation%2Cdirect_normal_irradiance%2Cdiffuse_radiation%2Ctemperature_2m") &&
			strstr(q, "latitude=52.0000") && strstr(q, "forecast_days=3"), "solar: the query");
	CHECK(om_solar_parse("{\"minutely_15\": {\"time\": [1796083200, 1796084100, 1796085000, 1796085900], "
			"\"shortwave_radiation\": [0, 10, 50, null], \"direct_normal_irradiance\": [0, 0, 120, 200], "
			"\"diffuse_radiation\": [0, 10, 30, 40], \"temperature_2m\": [3.5, 3.4, 3.6, 3.9]}}",
			&r, err, sizeof(err)) == 0, "solar: parsed (%s)", err);
	CHECK(find(&r, t0 - 900, OM_GHI, &v, &cls) && v == 0 && cls == 1 && find(&r, t0 + 900, OM_DNI, &v, NULL) && v == 120 &&
			find(&r, t0 + 1800, OM_TEMP, &v, NULL) && v == 3.9, "solar: the quarter that ends at the time");
	CHECK(!find(&r, t0 + 1800, OM_GHI, NULL, NULL) && r.n == 15, "solar: no value, no row (%d rows)", r.n);
	fx_rows_free(&r);
	CHECK(om_solar_parse("{\"minutely_15\": {\"time\": []}}", &r, err, sizeof(err)) == -1, "solar: empty: an error (%s)", err);
	CHECK(om_solar_parse("{}", &r, err, sizeof(err)) == -1, "solar: no minutely_15 (%s)", err);

	CHECK(om_power_curve(2) == 0 && om_power_curve(12) == 1 && om_power_curve(26) == 0 &&
			fabs(om_power_curve(6) - (216.0 - 27)/(1728 - 27)) < 1e-12, "the power curve");
	om_de_query(q, sizeof(q), 30, 8);
	CHECK(strstr(q, "latitude=54.5%2C53.3%2C") && strstr(q, "%2C52.1&longitude=9.3%2C") && strstr(q, "%2C5.18&hourly=") &&
			strstr(q, "past_days=30&forecast_days=8"), "de_weather: the query");

	// as the selftest of de_weather.py: every point wind 3, 6, 12, 12,
	// 30, 30 m/s; sun 0, 0, 500, 1000, 1000, 1000; De Bilt -2 .. 8 C
	char a[16000];
	size_t len = 0;
	len += snprintf(a + len, sizeof(a) - len, "[");
	for (int p = 0; p < 14; p++) {
		len += snprintf(a + len, sizeof(a) - len, "%s{\"hourly\": {\"time\": [", p ? "," : "");
		for (int k = 0; k < 6; k++) len += snprintf(a + len, sizeof(a) - len, "%s%lld", k ? "," : "", t0 + 3600*k);
		len += snprintf(a + len, sizeof(a) - len, "], \"wind_speed_100m\": [3, 6, 12, 12, 30, 30], "
				"\"shortwave_radiation\": [0, 0, 500, 1000, 1000, 1000]%s}}",
				p == 13 ? ", \"temperature_2m\": [-2, 0, 2, 4, 6, 8]" : "");
	}
	snprintf(a + len, sizeof(a) - len, "]");
	CHECK(om_de_parse(a, t0 + 2*3600, &r, err, sizeof(err)) == 0, "de_weather: parsed (%s)", err);
	CHECK(find(&r, t0, OM_DE_WIND, &v, &cls) && fabs(v - om_power_curve(3 + 3*450/3600.0)) < 1e-9 && cls == 2,
			"de_weather: the wind in the middle of the first quarter");
	CHECK(find(&r, t0, OM_DE_SOLAR, &v, NULL) && v == 0, "de_weather: the sun of the hour until 01:00");
	CHECK(find(&r, t0 + 7200, OM_DE_WIND, &v, &cls) && v == 1 && cls == 1 && find(&r, t0 + 7200, OM_DE_SOLAR, &v, NULL) && v == 1,
			"de_weather: 02:00 forecast, wind 1, sun 1");
	CHECK(find(&r, t0 + 6300, OM_DE_SOLAR, &v, &cls) && v == 0.5 && cls == 2, "de_weather: 01:45 the sun of 01:00-02:00");
	CHECK(find(&r, t0 + 4*3600, OM_DE_WIND, &v, NULL) && v == 0, "de_weather: storm stop");
	long long last = 0;
	for (int i = 0; i < r.n; i++) if (r.r[i].start > last) last = r.r[i].start;
	CHECK(last == t0 + 4*3600 + 2700, "de_weather: no quarters after 04:45");
	CHECK(find(&r, t0 + 3600, OM_NL_TEMP, &v, &cls) && fabs(v - 0.25) < 1e-9 && cls == 2, "de_weather: De Bilt 0.25 C");
	fx_rows_free(&r);
	CHECK(om_de_parse("[{\"hourly\": {\"time\": [1]}}]", 0, &r, err, sizeof(err)) == -1, "de_weather: one location (%s)", err);
	fx_rows_free(&r);
}

int main(int argc, char *argv[]) {
	if (argc == 3 || argc == 4) {
		/* the rows of an answer: start type cls cap vol */
		char err[256] = "", *text = slurp(argv[2]);
		fx_rows_t r = { 0 };
		int ret = -1;
		if (!text) return 2;
		if (!strcmp(argv[1], "solar")) ret = om_solar_parse(text, &r, err, sizeof(err));
		else if (!strcmp(argv[1], "de_weather")) ret = om_de_parse(text, argc == 4 ? atoll(argv[3]) : 0, &r, err, sizeof(err));
		if (ret) {
			printf("error %s\n", err);
			return 1;
		}
		for (int i = 0; i < r.n; i++)
			printf("%lld %d %d %.6f %.9f\n", r.r[i].start, r.r[i].type, r.r[i].cls, r.r[i].cap, r.r[i].vol);
		return 0;
	}
	test_openmeteo();
	printf("test_fetchers: %d checks, %d failures\n", n_checks, n_failures);
	return n_failures != 0;
}

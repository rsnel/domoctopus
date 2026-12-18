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
#define _GNU_SOURCE
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "openmeteo.h"
#include "plants.h"
#include "ned.h"
#include "zp.h"
#include "gas.h"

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

/* a string for the dump: \n and \t escaped */
static const char *dump_esc(const char *s) {
	static char buf[8][1024];
	static int k;
	char *o = buf[k = (k + 1)%8];
	size_t n = 0;
	for (; *s && n + 3 < sizeof(buf[0]); s++) {
		if (*s == '\n') { o[n++] = '\\'; o[n++] = 'n'; }
		else if (*s == '\t') { o[n++] = '\\'; o[n++] = 't'; }
		else if (*s == '\\') { o[n++] = '\\'; o[n++] = '\\'; }
		else o[n++] = *s;
	}
	o[n] = '\0';
	return o;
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

/* the CSV of the selftest of plants_fetch.py (cp1252) */
static void test_plants(void) {
	const char *csv =
		"\"Export de toutes les versions ( le 03/12/2026 \xe0 11:26 )\"\r\n"
		"Status;Identifiant;\"Num\xe9ro de version\";Nom;Fili\xe8re;\"Date de d\xe9" "but\";\"Date de fin\";"
		"Type;Cause;\"Information compl\xe9mentaire\";\"Puissance maximale (MW)\";"
		"\"Puissance disponible (MW)\";\"Date de publication\"\r\n"
		"Active;05470_EDF_T_00346531;2;\"PALUEL 4\";Nucl\xe9" "aire;\"2026-12-04 00:00:00\";\"2026-12-06 00:00:00\";"
		"\"Chronique aFRR\";\"Informations compl\xe9mentaires\";\"aFRR 04/12/2026 00h00 : 60MW\";;;\"2026-12-03 11:26:55\"\r\n"
		"Active;X1;1;\"FLAMANVILLE 1\";Nucl\xe9" "aire;\"2026-11-20 00:00:00\";\"2026-12-10 00:00:00\";"
		"\"Planifi\xe9" "e\";\"Maintenance\";;1330;0;\"2026-11-01 10:00:00\"\r\n"
		"Active;X1;2;\"FLAMANVILLE 1\";Nucl\xe9" "aire;\"2026-11-20 00:00:00\";\"2026-12-12 00:00:00\";"
		"\"Planifi\xe9" "e\";\"Maintenance\";;1 330;0;\"2026-12-01 10:00:00\"\r\n"
		"Active;X2;1;\"PALUEL 2\";Nucl\xe9" "aire;\"2026-12-02 06:00:00\";\"2026-12-05 00:00:00\";"
		"\"Fortuite\";\"Avarie\";;1330;900;\"2026-12-02 06:30:00\"\r\n"
		"Active;X3;1;\"PALUEL 2\";Nucl\xe9" "aire;\"2026-12-03 00:00:00\";\"2026-12-04 00:00:00\";"
		"\"Fortuite\";\"Avarie\";;1330;300;\"2026-12-03 00:30:00\"\r\n"
		"Active;X4;1;\"CATTENOM 1\";Nucl\xe9" "aire;\"2026-12-01 00:00:00\";\"2026-12-20 00:00:00\";"
		"\"Planifi\xe9" "e\";;;1300;0;\"2026-11-01 10:00:00\"\r\n"
		"Inactive;X4;2;\"CATTENOM 1\";Nucl\xe9" "aire;\"2026-12-01 00:00:00\";\"2026-12-20 00:00:00\";"
		"\"Planifi\xe9" "e\";;;1300;0;\"2026-11-15 10:00:00\"\r\n"
		"Active;X5;1;BORT;\"R\xe9servoir hydraulique\";\"2026-12-01 00:00:00\";\"2026-12-31 00:00:00\";"
		"\"Planifi\xe9" "e\";\"Travaux d'\xe9t\xe9\";;200;50;\"2026-11-01 10:00:00\"\r\n";
	plant_outage_t *o;
	int n;
	char err[256] = "";

	CHECK(cet_to_unix(2026, 12, 12, 0, 0, 0) == 1797030000, "French time: 2026-12-12 00:00 is 23:00 UTC");
	CHECK(cet_to_unix(2026, 7, 1, 12, 0, 0) == 1782900000, "French time: summer");
	CHECK(cet_to_unix(2026, 10, 25, 2, 30, 0) == 1792888200, "French time: 02:30 twice in October: the first (summer)");
	CHECK(cet_to_unix(2026, 3, 29, 2, 30, 0) == 1774747800, "French time: 02:30 doesn't exist in March: winter time");
	CHECK(plants_parse(csv, strlen(csv), &o, &n, err, sizeof(err)) == 0, "plants: parsed (%s)", err);
	CHECK(n == 4 && !strcmp(o[0].id, "X1") && !strcmp(o[1].id, "X5") && !strcmp(o[2].id, "X2") && !strcmp(o[3].id, "X3"),
			"plants: X1, X5, X2, X3 (the chronicle without powers, the withdrawn one out)");
	CHECK(o[0].version == 2 && o[0].pmax == 1330 && !strcmp(o[0].fuel, "Nucl\xc3\xa9" "aire") && o[0].end == 1797030000,
			"plants: the highest version, '1 330', UTF-8, the end in French time");
	CHECK(!strcmp(o[1].cause, "Travaux d'\xc3\xa9t\xc3\xa9") && o[1].pavail == 50, "plants: the cause with an apostrophe");
	plants_free(o, n);
	CHECK(plants_parse("nothing", 7, &o, &n, err, sizeof(err)) == -1, "plants: no header (%s)", err);
}

static void test_ned(void) {
	char path[512], next[512], err[256] = "";
	ned_span_t s[16];
	fx_rows_t rows = { 0 };
	int n, records, skipped;
	long long t;
	long today = 20423;	/* 2025-12-01 */

	ned_date(path, sizeof(path), today);
	CHECK(!strcmp(path, "2025-12-01"), "ned: day 20423 is 2025-12-01");
	n = ned_spans(today, 2, 7, s, 16);
	CHECK(n == 2 && s[0].cls == NED_CURRENT && s[0].a == today - 2 && s[0].b == today + 1 &&
			s[1].cls == NED_FORECAST && s[1].a == today - 1 && s[1].b == today + 8, "ned: 2 days back: one part and the forecast");
	n = ned_spans(today, 65, 7, s, 16);
	CHECK(n == 4 && s[1].a == today - 35 && s[2].b == today + 1, "ned: 65 days back: 3 parts");
	ned_path(path, sizeof(path), 59, NED_CURRENT, 2, today - 2, today + 1);
	CHECK(!strcmp(path, "/v1/utilizations?point=0&type=59&granularity=4&granularitytimezone=1&classification=2&activity=2"
			"&validfrom%5Bafter%5D=2025-11-29&validfrom%5Bstrictly_before%5D=2025-12-02&itemsPerPage=200"), "ned: the path");
	CHECK(ned_iso("2025-12-01T00:15:00+00:00", &t) && t == 1764548100, "ned: iso with offset");
	CHECK(ned_iso("2025-12-01T01:15:00.123+01:00", &t) && t == 1764548100, "ned: iso with fraction and +01:00");
	CHECK(ned_iso("2025-12-01T00:15:00Z", &t) && t == 1764548100, "ned: iso Z");
	CHECK(!ned_iso("yesterday", &t) && !ned_iso("2025-02-30T00:00:00Z", &t), "ned: no times");
	CHECK(ned_page("{\"hydra:member\": [{\"validfrom\": \"2025-12-01T00:00:00+00:00\", \"capacity\": 1500, "
			"\"volume\": \"375.5\", \"lastupdate\": \"2025-12-01T00:20:00+00:00\"}, {\"validfrom\": \"x\"}, "
			"{\"validfrom\": \"2025-12-01T00:15:00Z\", \"capacity\": null}], "
			"\"hydra:view\": {\"hydra:next\": \"/v1/utilizations?page=2\"}}", 1, 2, &rows, &records, &skipped,
			next, sizeof(next), err, sizeof(err)) == 0 && records == 3 && skipped == 1 && rows.n == 2,
			"ned: a page: 3 records, 1 skipped");
	CHECK(rows.r[0].start == 1764547200 && rows.r[0].cap == 1500 && rows.r[0].vol == 375.5 && rows.r[0].upd == 1764548400 &&
			rows.r[1].cap == 0 && rows.r[1].upd == 0 && rows.r[1].type == 1 && rows.r[1].cls == 2, "ned: the rows");
	CHECK(!strcmp(next, "/v1/utilizations?page=2"), "ned: the next page");
	CHECK(ned_page("[]", 1, 2, &rows, &records, &skipped, next, sizeof(next), err, sizeof(err)) == 0 && !records && !next[0],
			"ned: an empty list, no next page");
	CHECK(ned_page("<html>", 1, 2, &rows, &records, &skipped, next, sizeof(next), err, sizeof(err)) == -1, "ned: not JSON");
	fx_rows_free(&rows);
}

static void test_zp(void) {
	const char *el = "{\"data\": {\"chart\": {\"series\": {\"prices\": ["
		"{\"start_date\": \"2026-12-03T23:15:00+00:00\", \"end_date\": \"2026-12-03T23:30:00+00:00\", "
		"\"price_tax_included\": {\"amount\": 2534000}, \"price_tax_excluded\": {\"amount\": 1500000}}, "
		"{\"start_date\": \"2026-12-03T23:00:00+00:00\", \"end_date\": \"2026-12-03T23:15:00+00:00\", "
		"\"price_tax_included\": {\"amount\": 2500000}, \"price_tax_excluded\": {\"amount\": 1480000}}, "
		"{\"start_date\": \"2026-12-03T23:30:00+00:00\", \"end_date\": \"2026-12-03T23:45:00+00:00\"}]}}}}";
	const char *gas = "{\"data\": {\"chart\": {\"series\": {\"prices\": ["
		"{\"start_date\": \"2026-12-03T05:00:00+00:00\", \"end_date\": \"2026-12-04T05:00:00+00:00\", "
		"\"price_tax_included\": {\"amount\": 18337612}}]}}}}";
	zp_rows_t rows = { 0 };
	char err[256] = "", a[ZP_TOKEN_MAX] = "", r[ZP_TOKEN_MAX] = "R1", *q;
	long long exp;

	CHECK(zp_prices(el, "electricity", &rows, err, sizeof(err)) == 0 && rows.n == 2 && rows.r[0].start == 1796338800 &&
			rows.r[1].end == 1796340600 && fabs(rows.r[0].incl - 0.25) < 1e-9 && fabs(rows.r[1].excl - 0.15) < 1e-9,
			"zonneplan: electricity sorted, the one without a price skipped (%s)", err);
	CHECK(zp_prices(gas, "gas", &rows, err, sizeof(err)) == 0 && rows.n == 3 && !rows.r[2].has_excl &&
			fabs(rows.r[2].incl - 1.8337612) < 1e-9, "zonneplan: gas without excl");
	q = zp_sql(&rows, 7);
	CHECK(q && strstr(q, "('electricity', 1796338800, 1796339700, 0.2500000, 0.1480000, 7, 7)") &&
			strstr(q, "('gas', 1796274000, 1796360400, 1.8337612, NULL, 7, 7)\nON DUPLICATE KEY UPDATE") &&
			strstr(q, "zp_first = COALESCE(zp_first, VALUES(zp_first));"), "zonneplan: the SQL of the script");
	free(q);
	CHECK(zp_prices("{\"data\": {}}", "gas", &rows, err, sizeof(err)) == -1 && strstr(err, "no data.chart.series.prices"),
			"zonneplan: no prices: an error");
	zp_rows_free(&rows);
	CHECK(zp_token("{\"access_token\": \"A2\", \"refresh_token\": \"R2\", \"expires_in\": 3600}", 100, a, r, &exp,
			err, sizeof(err)) == 0 && !strcmp(a, "A2") && !strcmp(r, "R2") && exp == 3700, "zonneplan: a token");
	CHECK(zp_token("{\"access_token\": \"A3\"}", 100, a, r, &exp, err, sizeof(err)) == 0 && !strcmp(a, "A3") &&
			!strcmp(r, "R2") && exp == 3700, "zonneplan: no refresh token: the old one stays, an hour");
	CHECK(zp_token("{\"error\": \"invalid_grant\"}", 100, a, r, &exp, err, sizeof(err)) == -1 && !strcmp(a, "A3"),
			"zonneplan: no access token: an error");
}

/* an in-memory database for gas_run: egsi and gas_quote */
typedef struct mem_egsi_s { long long id, prev, start; int has_price; double price; } mem_egsi_t;
static struct {
	mem_egsi_t e[4096];
	int ne;
	gas_quote_t q[4096];
	long long qlast[4096];
	int nq;
	long long next_id;
	int fail_after;		/* statements until the database fails (-1: never) */
} mem = { .fail_after = -1 };

static int mem_fail(void) {
	if (mem.fail_after < 0) return 0;
	return mem.fail_after-- == 0 ? (mem.fail_after = 0, 1) : 0;
}

static int mem_quote_get(void *p, long long start, const char *source, double *price) {
	(void)p;
	if (mem_fail()) return -1;
	for (int i = 0; i < mem.nq; i++) if (mem.q[i].start == start && !strcmp(mem.q[i].source, source)) {
		*price = mem.q[i].price;
		return 1;
	}
	return 0;
}

static int mem_quote_add(void *p, long long start, const char *source, long long end, double price, long long now) {
	(void)p;
	if (mem_fail() || mem.nq == 4096) return -1;
	mem.q[mem.nq] = (gas_quote_t){ .start = start, .end = end, .first = now, .price = price };
	snprintf(mem.q[mem.nq].source, sizeof(mem.q[mem.nq].source), "%s", source);
	mem.qlast[mem.nq++] = now;
	return 0;
}

static int mem_quote_set(void *p, long long start, const char *source, double price, long long now) {
	(void)p;
	if (mem_fail()) return -1;
	for (int i = 0; i < mem.nq; i++) if (mem.q[i].start == start && !strcmp(mem.q[i].source, source)) {
		mem.q[i].price = price;
		mem.qlast[i] = now;
	}
	return 0;
}

static int by_quote_start(const void *a, const void *b) {
	const gas_quote_t *x = a, *y = b;
	return x->start < y->start ? -1 : x->start > y->start;
}

static int mem_quotes(void *p, long long from, gas_quote_t **q, int *n) {
	(void)p;
	if (mem_fail()) return -1;
	*q = malloc((mem.nq + 1)*sizeof(**q));
	*n = 0;
	for (int i = 0; i < mem.nq; i++) if (mem.q[i].start >= from) (*q)[(*n)++] = mem.q[i];
	qsort(*q, *n, sizeof(**q), by_quote_start);
	return 0;
}

static int mem_tail(void *p, long long *id, long long *start, int *has_price) {
	int ends = 0;
	(void)p;
	if (mem_fail()) return -1;
	for (int i = 0; i < mem.ne; i++) {
		int pointed = 0;
		for (int j = 0; j < mem.ne; j++) if (mem.e[j].prev == mem.e[i].id) pointed = 1;
		if (pointed) continue;
		ends++;
		*id = mem.e[i].id;
		*start = mem.e[i].start;
		*has_price = mem.e[i].has_price;
	}
	return ends;
}

static int mem_find(void *p, long long start, long long *id, int *has_price, double *price) {
	(void)p;
	if (mem_fail()) return -1;
	for (int i = 0; i < mem.ne; i++) if (mem.e[i].start == start) {
		*id = mem.e[i].id;
		*has_price = mem.e[i].has_price;
		*price = mem.e[i].price;
		return 1;
	}
	return 0;
}

static int mem_fill(void *p, long long id, const char *price) {
	(void)p;
	if (mem_fail()) return -1;
	for (int i = 0; i < mem.ne; i++) if (mem.e[i].id == id) {
		mem.e[i].has_price = 1;
		mem.e[i].price = atof(price);
	}
	return 0;
}

static int mem_add(void *p, long long prev, long long start, const char *price, long long *id) {
	(void)p;
	if (mem_fail() || mem.ne == 4096) return -1;
	mem.e[mem.ne] = (mem_egsi_t){ .id = ++mem.next_id, .prev = prev, .start = start, .has_price = price != NULL,
		.price = price ? atof(price) : 0 };
	*id = mem.e[mem.ne++].id;
	return 0;
}

static const gas_db_t mem_db = { NULL, mem_quote_get, mem_quote_add, mem_quote_set, mem_quotes, mem_tail, mem_find,
	mem_fill, mem_add };

/* the answers of the sources from files (as egsi_fetch.php --testdir) */
static const char *gas_dir;
static int gas_asked;
static char *gas_file_get(void *priv, const char *source, const char *date, char *err, size_t errsize) {
	char path[1024];
	(void)priv; (void)err; (void)errsize;
	gas_asked++;
	if (!strcmp(source, "frank")) snprintf(path, sizeof(path), "%s/frank-%s.json", gas_dir, date);
	else snprintf(path, sizeof(path), "%s/%.2s-%.2s-%.4s.json", gas_dir, date + 8, date + 5, date);
	char *t = slurp(path);
	return t ? t : strdup("");
}

static void gas_print(void *priv, int level, const char *msg) {
	(void)priv;
	printf("%d %s\n", level, msg);
}

static int mem_load(const char *path) {
	FILE *f = fopen(path, "r");
	char line[256];
	mem.ne = mem.nq = 0;
	mem.next_id = 0;
	if (!f) return 0;
	while (fgets(line, sizeof(line), f)) {
		if (line[0] == 'e' && mem.ne < 4096) {
			mem_egsi_t *e = &mem.e[mem.ne];
			char price[64];
			if (sscanf(line, "e %lld %lld %lld %63s", &e->id, &e->prev, &e->start, price) != 4) continue;
			e->has_price = strcmp(price, "N") != 0;
			e->price = e->has_price ? atof(price) : 0;
			if (e->id > mem.next_id) mem.next_id = e->id;
			mem.ne++;
		} else if (line[0] == 'n') sscanf(line, "n %lld", &mem.next_id);
		else if (line[0] == 'q' && mem.nq < 4096) {
			gas_quote_t *q = &mem.q[mem.nq];
			if (sscanf(line, "q %lld %16s %lld %lf %lld %lld", &q->start, q->source, &q->end, &q->price, &q->first,
						&mem.qlast[mem.nq]) == 6) mem.nq++;
		}
	}
	fclose(f);
	return 0;
}

static void mem_save(const char *path) {
	FILE *f = fopen(path, "w");
	fprintf(f, "n %lld\n", mem.next_id);
	for (int i = 0; i < mem.ne; i++) {
		if (mem.e[i].has_price) fprintf(f, "e %lld %lld %lld %.17g\n", mem.e[i].id, mem.e[i].prev, mem.e[i].start, mem.e[i].price);
		else fprintf(f, "e %lld %lld %lld N\n", mem.e[i].id, mem.e[i].prev, mem.e[i].start);
	}
	for (int i = 0; i < mem.nq; i++)
		fprintf(f, "q %lld %s %lld %.17g %lld %lld\n", mem.q[i].start, mem.q[i].source, mem.q[i].end, mem.q[i].price,
				mem.q[i].first, mem.qlast[i]);
	fclose(f);
}

/* the answers of the gas test: [source date] -> text */
static struct { const char *source, *date; char *text; } gas_answers[8];
static int gas_nanswers;
static char *gas_mem_get(void *priv, const char *source, const char *date, char *err, size_t errsize) {
	(void)priv; (void)err; (void)errsize;
	gas_asked++;
	for (int i = 0; i < gas_nanswers; i++)
		if (!strcmp(gas_answers[i].source, source) && !strcmp(gas_answers[i].date, date)) return strdup(gas_answers[i].text);
	return strdup("");
}

static void gas_answer(const char *source, const char *date, const char *fmt, ...) {
	va_list ap;
	char *t;
	va_start(ap, fmt);
	if (vasprintf(&t, fmt, ap) < 0) t = NULL;
	va_end(ap);
	gas_answers[gas_nanswers++] = (typeof(gas_answers[0])){ source, date, t };
}

/* frank: 24 hours from 05:00 UTC */
static void gas_frank_day(const char *date, long long from, double price) {
	char items[8192];
	size_t len = 0;
	for (int h = 0; h < 24; h++) {
		time_t t = from + 3600*h;
		char f[32];
		strftime(f, sizeof(f), "%Y-%m-%dT%H:%M:%S.000Z", gmtime(&t));
		len += snprintf(items + len, sizeof(items) - len, "%s{\"from\": \"%s\", \"marketPrice\": %.5f}", h ? "," : "", f, price);
	}
	gas_answer("frank", date, "{\"data\": {\"marketPrices\": {\"gasPrices\": [%s]}}}", items);
}

static void test_gas(void) {
	const long long now = 1796234400, d2 = 1796187600, d3 = 1796274000, d4 = 1796360400;
	gas_run_t run;
	char err[300] = "";
	gas_day_t days[GAS_MAX_DAYS];

	CHECK(gas_day_start(20789) == d2 && gas_day_start(20971) - gas_day_start(20970) == 86400, "gas: the gas day of 2 Dec 2026");
	CHECK(gas_day_start(20905) - gas_day_start(20904) == 23*3600, "gas: 27 Mar 2027 06:00 - 28 Mar 06:00 is 23 hours");
	CHECK(gas_round5(0.123455) == 0.12346 && gas_round5(-0.123455) == -0.12346, "gas: round as PHP");
	CHECK(gas_energyzero("{\"base\": [{\"start\": \"2026-12-02T05:00:00Z\", \"end\": \"2026-12-03T05:00:00Z\", "
			"\"price\": {\"value\": \"0.351234\"}}]}", days, err, sizeof(err)) == 1 && days[0].start == d2 &&
			days[0].end == d3 && days[0].price == 0.35123, "gas: energyzero, a string price");
	CHECK(gas_energyzero("{\"base\": [{\"start\": \"2026-12-02T05:00:00Z\", \"end\": \"2026-12-02T06:00:00Z\", "
			"\"price\": {\"value\": 0.3}}]}", days, err, sizeof(err)) == -2 && strstr(err, "is not one gas day"),
			"gas: energyzero, an hour: fatal");
	CHECK(gas_energyzero("{}", days, err, sizeof(err)) == -1, "gas: energyzero without base: the source fails");
	CHECK(gas_frank("{\"errors\": [{\"message\": \"x\"}], \"data\": null}", days, NULL, NULL, err, sizeof(err)) == 0,
			"gas: frank with errors: nothing");

	// today both, tomorrow only frank (energyzero is late)
	mem.ne = mem.nq = 0;
	mem.next_id = 0;
	gas_answer("energyzero", "2026-12-02", "{\"base\": [{\"start\": \"2026-12-02T05:00:00Z\", \"end\": "
			"\"2026-12-03T05:00:00Z\", \"price\": {\"value\": 0.35123}}]}");
	gas_frank_day("2026-12-02", d2, 0.35123);
	gas_frank_day("2026-12-03", d3, 0.36);
	CHECK(gas_run(&mem_db, gas_mem_get, NULL, NULL, now, &run, err, sizeof(err)) == 0 && run.stored == 2 && run.until == d4,
			"gas: today and tomorrow stored (%s)", err);
	CHECK(mem.ne == 3 && mem.e[0].start == d2 && mem.e[0].price == 0.35123 && mem.e[1].start == d3 && mem.e[1].price == 0.36 &&
			mem.e[1].prev == mem.e[0].id && mem.e[2].start == d4 && !mem.e[2].has_price && mem.e[2].prev == mem.e[1].id,
			"gas: the chain with the sentinel");
	CHECK(mem.nq == 3, "gas: quotes: energyzero 1, frank 2");

	// energyzero later with the same price: nothing changes; then nothing asked
	gas_answer("energyzero", "2026-12-03", "{\"base\": [{\"start\": \"2026-12-03T05:00:00Z\", \"end\": "
			"\"2026-12-04T05:00:00Z\", \"price\": {\"value\": 0.36}}]}");
	CHECK(gas_run(&mem_db, gas_mem_get, NULL, NULL, now + 1800, &run, err, sizeof(err)) == 0 && !run.stored && mem.nq == 4 &&
			mem.q[3].first == now + 1800, "gas: the same price later: nothing stored, first seen kept");
	gas_asked = 0;
	CHECK(gas_run(&mem_db, gas_mem_get, NULL, NULL, now + 3600, &run, err, sizeof(err)) == 0 && run.nothing && !gas_asked,
			"gas: known and quoted by both: nothing asked");

	// after 23:50 without tomorrow: said
	mem.ne = mem.nq = 0;
	gas_nanswers = 0;
	CHECK(gas_run(&mem_db, gas_mem_get, NULL, NULL, now + 4*3600 + 55*60, &run, err, sizeof(err)) == 0 && run.missing,
			"gas: 23:55 and tomorrow unknown: missing");
}

int main(int argc, char *argv[]) {
	if (argc == 5 && !strcmp(argv[1], "gas_run")) {
		/* state answers-dir now: one run of egsi_fetch.php -n */
		gas_run_t run;
		char err[300];
		mem_load(argv[2]);
		gas_dir = argv[3];
		int r = gas_run(&mem_db, gas_file_get, gas_print, NULL, atoll(argv[4]), &run, err, sizeof(err));
		mem_save(argv[2]);
		if (r) printf("fatal %s\n", err);
		printf("run asked %d stored %d errors %d mismatches %d missing %d nothing %d until %lld\n", run.asked, run.stored,
				run.errors, run.mismatches, run.missing, run.nothing, run.until);
		return r ? 1 : 0;
	}
	if (argc == 3 && !strcmp(argv[1], "gas_round5")) {
		printf("%.5f\n", gas_round5(atof(argv[2])));
		return 0;
	}
	if (argc == 5 && !strcmp(argv[1], "ned_spans")) {
		/* the paths every type and activity would ask: today days_back days_ahead (today: days since 1970) */
		ned_span_t s[64];
		char path[512];
		int n = ned_spans(atol(argv[2]), atoi(argv[3]), atoi(argv[4]), s, 64);
		for (int k = 0; k < NED_NTYPES; k++) {
			int acts[2], na = ned_activities(ned_types[k], acts);
			for (int i = 0; i < n; i++) for (int j = 0; j < na; j++) {
				ned_path(path, sizeof(path), ned_types[k], s[i].cls, acts[j], s[i].a, s[i].b);
				printf("%s\n", path);
			}
		}
		return 0;
	}
	if (argc >= 3 && argc <= 5) {
		/* the rows of an answer: start type cls cap vol */
		char err[256] = "", *text = slurp(argv[2]);
		if (text && !strcmp(argv[1], "zp_prices") && argc > 3) {
			/* the SQL of the prices of kind, at time 7 */
			zp_rows_t rows = { 0 };
			if (zp_prices(text, argv[3], &rows, err, sizeof(err))) {
				printf("error %s\n", err);
				return 1;
			}
			char *q = zp_sql(&rows, 7);
			printf("%s", q ? q : "");
			free(q);
			zp_rows_free(&rows);
			return 0;
		}
		if (text && !strcmp(argv[1], "ned_page") && argc > 4) {
			/* start type cls cap vol upd per row, then records skipped next */
			fx_rows_t rows = { 0 };
			char next[2048];
			int records, skipped;
			if (ned_page(text, atoi(argv[3]), atoi(argv[4]), &rows, &records, &skipped, next, sizeof(next),
						err, sizeof(err))) {
				printf("error %s\n", err);
				return 1;
			}
			for (int i = 0; i < rows.n; i++)
				printf("%lld %d %d %.6f %.6f %lld\n", rows.r[i].start, rows.r[i].type, rows.r[i].cls,
						rows.r[i].cap, rows.r[i].vol, rows.r[i].upd);
			printf("end %d %d %s\n", records, skipped, next);
			fx_rows_free(&rows);
			return 0;
		}
		if (text && !strcmp(argv[1], "plants")) {
			/* id version name fuel start end type cause pmax pavail published, tab separated */
			FILE *f = fopen(argv[2], "rb");
			fseek(f, 0, SEEK_END);
			long len = ftell(f);
			fclose(f);
			plant_outage_t *o;
			int n;
			if (plants_parse(text, len, &o, &n, err, sizeof(err))) {
				printf("error %s\n", err);
				return 1;
			}
			for (int i = 0; i < n; i++)
				printf("%s\t%ld\t%s\t%s\t%lld\t%lld\t%s\t%s\t%.1f\t%.1f\t%lld\n", dump_esc(o[i].id), o[i].version,
						dump_esc(o[i].name), dump_esc(o[i].fuel), o[i].start, o[i].end, dump_esc(o[i].type),
						dump_esc(o[i].cause), o[i].pmax, o[i].pavail, o[i].published);
			plants_free(o, n);
			return 0;
		}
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
	test_plants();
	test_ned();
	test_zp();
	test_gas();
	printf("test_fetchers: %d checks, %d failures\n", n_checks, n_failures);
	return n_failures != 0;
}

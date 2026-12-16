/* test_pricefetch.c - the easyEnergy days and the epex chain (TZ=Europe/Amsterdam)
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
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "pricefetch.h"

static int n_checks, n_failures;
#define CHECK(cond, ...) do { \
	n_checks++; \
	if (!(cond)) { n_failures++; printf("FAIL "); } else printf("ok   "); \
	printf(__VA_ARGS__); printf("\n"); \
} while (0)

/* an answer as easyEnergy gives it, for the day that starts at day, n
 * quarters (shift: s later, to make it wrong) */
static char *answer(time_t day, int n, int shift) {
	static char buf[64000];
	size_t len = 0;

	len += snprintf(buf + len, sizeof(buf) - len, "{\"providedAt\":\"2026-12-16T06:05:07.3805201Z\",\"prices\":[");
	for (int i = 0; i < n; i++) {
		time_t a = day + i*PF_QUARTER + shift, b = a + PF_QUARTER;
		char fa[32], fb[32];
		struct tm tm;
		localtime_r(&a, &tm); strftime(fa, sizeof(fa), "%Y-%m-%dT%H:%M:%S", &tm);
		localtime_r(&b, &tm); strftime(fb, sizeof(fb), "%Y-%m-%dT%H:%M:%S", &tm);
		len += snprintf(buf + len, sizeof(buf) - len, "%s{\"from\":\"%s.0000000\",\"until\":\"%s.0000000\","
				"\"price\":%.5f,\"unit\":\"kWh\",\"priceIncVat\":0.1573,\"granularity\":\"quarter\"}",
				i ? "," : "", fa, fb, 0.1 + i/10000.0);
	}
	snprintf(buf + len, sizeof(buf) - len, "]}");
	return buf;
}

/* the table epex in memory */
#define ROWS 1000
static struct { long long id, prev; time_t start; char price[24]; } rows[ROWS];
static int nrows, fail_add_at = -1, fail_price;

static int db_end(void *priv, long long *id, time_t *start, int *known) {
	if (!nrows) return 1;
	for (int i = 0; i < nrows; i++) {
		int has_next = 0;
		for (int k = 0; k < nrows; k++) if (rows[k].prev == rows[i].id) has_next = 1;
		if (!has_next) {
			*id = rows[i].id;
			*start = rows[i].start;
			*known = rows[i].price[0] != 0;
			return 0;
		}
	}
	return -1;
}
static int db_price(void *priv, long long id, const char *price) {
	if (fail_price) return -1;
	for (int i = 0; i < nrows; i++) if (rows[i].id == id) snprintf(rows[i].price, sizeof(rows[i].price), "%s", price);
	return 0;
}
static int db_add(void *priv, long long prev, time_t start, long long *id) {
	if (nrows == fail_add_at || nrows >= ROWS) return -1;
	rows[nrows].id = nrows + 1;
	rows[nrows].prev = prev;
	rows[nrows].start = start;
	rows[nrows].price[0] = 0;
	*id = rows[nrows++].id;
	return 0;
}
static const pf_db_t db = { db_end, db_price, db_add, NULL };

/* the chain is whole: one row without price, at the end, every row
 * after the one before it */
static int chain_ok(void) {
	int nulls = 0;
	for (int i = 0; i < nrows; i++) {
		if (!rows[i].price[0]) nulls++;
		if (i && (rows[i].prev != rows[i - 1].id || rows[i].start != rows[i - 1].start + PF_QUARTER)) return 0;
	}
	return nulls == 1 && !rows[nrows - 1].price[0];
}

int main(void) {
	char err[256] = "";
	pf_day_t d;
	int added;

	setenv("TZ", "Europe/Amsterdam", 1);
	tzset();

	// days: 96, 92 (summer time starts), 100 (ends)
	time_t dec15 = 1797289200;	/* 2026-12-15 00:00 CET */
	time_t mar28 = 1806188400;	/* 2027-03-28 00:00 CET */
	time_t oct25 = 1792879200;	/* 2026-10-25 00:00 CEST */
	char date[16];
	pf_date(dec15, date, sizeof(date));
	CHECK(!strcmp(date, "2026-12-15") && pf_midnight(dec15 + 12*3600, 0) == dec15 &&
			pf_midnight(dec15 + 12*3600, 1) == dec15 + 86400, "midnight and date of Dec 15");
	CHECK(pf_midnight(mar28, 1) - mar28 == 23*3600 && pf_midnight(oct25, 1) - oct25 == 25*3600,
			"the DST days: 23 and 25 hours");

	CHECK(pf_parse(answer(dec15, 96, 0), dec15, &d, err, sizeof(err)) == 0 && d.n == 96 &&
			fabs(d.price[0] - 0.1) < 1e-9 && fabs(d.price[95] - 0.1095) < 1e-9, "Dec 15: 96 quarters (%s)", err);
	err[0] = 0;
	CHECK(pf_parse(answer(mar28, 92, 0), mar28, &d, err, sizeof(err)) == 0 && d.n == 92,
			"Mar 28: 92 quarters (%s)", err);
	err[0] = 0;
	CHECK(pf_parse(answer(oct25, 100, 0), oct25, &d, err, sizeof(err)) == 0 && d.n == 100,
			"Oct 25: 100 quarters, 02:00-03:00 twice (%s)", err);
	CHECK(pf_parse(answer(dec15, 0, 0), dec15, &d, err, sizeof(err)) == 1, "no prices yet: 1 (%s)", err);
	CHECK(pf_parse(answer(dec15, 24, 0), dec15, &d, err, sizeof(err)) == 1, "24 entries (hours?): 1 (%s)", err);
	CHECK(pf_parse(answer(dec15, 96, 3600), dec15, &d, err, sizeof(err)) == -1, "an hour off (UTC?): -1 (%s)", err);
	CHECK(pf_parse("<html>", dec15, &d, err, sizeof(err)) == -1, "no json: -1 (%s)", err);
	CHECK(pf_parse("{\"prices\":[{\"from\":\"2026-12-15T00:00:00\",\"until\":\"2026-12-15T00:15:00\"}]}", dec15, &d,
				err, sizeof(err)) == 1, "one entry: 1 (%s)", err);

	// the chain: empty, then the day; a second time nothing; the next day on
	pf_parse(answer(dec15, 96, 0), dec15, &d, err, sizeof(err));
	CHECK(pf_store(&db, &d, &added, err, sizeof(err)) == 0 && added == 96 && nrows == 97 && chain_ok() &&
			rows[nrows - 1].start == dec15 + 86400 && !strcmp(rows[0].price, "0.10000"),
			"empty table: the day stored, the end at midnight");
	CHECK(pf_store(&db, &d, &added, err, sizeof(err)) == 0 && added == 0 && nrows == 97, "again: nothing");
	time_t dec17 = dec15 + 2*86400;
	pf_parse(answer(dec17, 96, 0), dec17, &d, err, sizeof(err));
	CHECK(pf_store(&db, &d, &added, err, sizeof(err)) == 1 && added == 0 && nrows == 97, "Dec 17 before Dec 16: a gap, nothing (%s)", err);
	time_t dec16 = dec15 + 86400;
	pf_parse(answer(dec16, 96, 0), dec16, &d, err, sizeof(err));
	CHECK(pf_store(&db, &d, &added, err, sizeof(err)) == 0 && added == 96 && chain_ok(), "Dec 16 on the end");

	// stopped halfway (the new end not added after the price): picked up
	pf_parse(answer(dec17, 96, 0), dec17, &d, err, sizeof(err));
	fail_add_at = nrows + 10;
	CHECK(pf_store(&db, &d, &added, err, sizeof(err)) == -1 && added == 10, "Dec 17: the database fails after 10 (%s)", err);
	CHECK(rows[nrows - 1].price[0], "the end has its price, no new end");
	fail_add_at = -1;
	CHECK(pf_store(&db, &d, &added, err, sizeof(err)) == 0 && added == 86 && chain_ok() &&
			rows[nrows - 1].start == dec17 + 86400, "picked up: the rest of Dec 17, the chain whole");
	fail_price = 1;
	time_t dec18 = dec17 + 86400;
	pf_parse(answer(dec18, 96, 0), dec18, &d, err, sizeof(err));
	CHECK(pf_store(&db, &d, &added, err, sizeof(err)) == -1 && added == 0 && chain_ok(), "a price not stored: -1, the chain whole");
	fail_price = 0;

	// the DST days in a row: the chain keeps its quarters
	nrows = 0;
	pf_parse(answer(oct25, 100, 0), oct25, &d, err, sizeof(err));
	CHECK(pf_store(&db, &d, &added, err, sizeof(err)) == 0 && added == 100 && chain_ok() &&
			rows[nrows - 1].start == oct25 + 25*3600, "Oct 25: 100 quarters in the chain");

	printf("test_pricefetch: %d checks, %d failures\n", n_checks, n_failures);
	return n_failures != 0;
}

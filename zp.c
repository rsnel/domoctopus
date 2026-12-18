/* zp.c - the prices of the Zonneplan contract from the API of the
 * Zonneplan app, as zonneplan_fetch.py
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
#include <jansson.h>
#include "zp.h"
#include "ned.h"		/* ned_iso */

void zp_rows_free(zp_rows_t *rows) {
	free(rows->r);
	rows->r = NULL;
	rows->n = rows->size = 0;
}

static int by_time(const void *a, const void *b) {
	const zp_row_t *x = a, *y = b;
	if (x->start != y->start) return x->start < y->start ? -1 : 1;
	if (x->end != y->end) return x->end < y->end ? -1 : 1;
	if (x->incl != y->incl) return x->incl < y->incl ? -1 : 1;
	return 0;
}

/* (p.get(key) or {}).get("amount") as a number; 0 when there is none */
static int amount(json_t *p, const char *key, double *v) {
	json_t *o = json_object_get(p, key), *a;

	if (!json_is_object(o) || !(a = json_object_get(o, "amount"))) return 0;
	if (json_is_number(a)) *v = json_number_value(a);
	else if (json_is_boolean(a)) *v = json_is_true(a);
	else return 0;
	return 1;
}

/* a truthy string */
static const char *date_of(json_t *p, const char *key) {
	json_t *v = json_object_get(p, key);
	return json_is_string(v) && json_string_length(v) ? json_string_value(v) : NULL;
}

int zp_prices(const char *text, const char *kind, zp_rows_t *rows, char *err, size_t errsize) {
	json_error_t je;
	json_t *root = json_loads(text, JSON_DECODE_ANY, &je), *prices, *p;
	int first = rows->n;
	size_t i;

	if (!root) {
		snprintf(err, errsize, "%s: not JSON: %s", kind, je.text);
		return -1;
	}
	prices = json_object_get(json_object_get(json_object_get(json_object_get(root, "data"), "chart"), "series"), "prices");
	if (!json_is_array(prices)) {
		snprintf(err, errsize, "%s: no data.chart.series.prices in the answer", kind);
		json_decref(root);
		return -1;
	}
	json_array_foreach(prices, i, p) {
		const char *s = date_of(p, "start_date"), *e = date_of(p, "end_date");
		double incl, excl = 0;
		int has_excl = amount(p, "price_tax_excluded", &excl);
		long long start, end;
		if (!json_is_object(p) || !amount(p, "price_tax_included", &incl) || !s || !e) continue;
		if (!ned_iso(s, &start) || !ned_iso(e, &end)) {
			snprintf(err, errsize, "%s: a time that isn't one: %.40s", kind, ned_iso(s, &start) ? e : s);
			json_decref(root);
			rows->n = first;
			return -1;
		}
		if (rows->n == rows->size) {
			int ns = rows->size ? 2*rows->size : 256;
			zp_row_t *nr = realloc(rows->r, ns*sizeof(*nr));
			if (!nr) {
				snprintf(err, errsize, "out of memory");
				json_decref(root);
				rows->n = first;
				return -1;
			}
			rows->r = nr;
			rows->size = ns;
		}
		rows->r[rows->n++] = (zp_row_t){ .kind = !strcmp(kind, "gas") ? "gas" : "electricity", .start = start,
			.end = end, .incl = incl*ZP_AMOUNT, .excl = excl*ZP_AMOUNT, .has_excl = has_excl };
	}
	json_decref(root);
	qsort(rows->r + first, rows->n - first, sizeof(*rows->r), by_time);
	return 0;
}

int zp_token(const char *text, long long now, char access[ZP_TOKEN_MAX], char refresh[ZP_TOKEN_MAX],
		long long *expires, char *err, size_t errsize) {
	json_error_t je;
	json_t *root = json_loads(text, 0, &je), *a, *r, *at, *in;

	if (!root) {
		snprintf(err, errsize, "the token: not JSON: %s", je.text);
		return -1;
	}
	a = json_object_get(root, "access_token");
	r = json_object_get(root, "refresh_token");
	if (!json_is_string(a) || json_string_length(a) >= ZP_TOKEN_MAX || (r && (!json_is_string(r) ||
			json_string_length(r) >= ZP_TOKEN_MAX))) {
		snprintf(err, errsize, "no access token in the answer");
		json_decref(root);
		return -1;
	}
	at = json_object_get(root, "expires_at");
	in = json_object_get(root, "expires_in");
	if (json_is_number(at)) *expires = (long long)json_number_value(at);
	else if (json_is_integer(in)) *expires = now + json_integer_value(in);
	else if (json_is_string(in) && atoll(json_string_value(in)) > 0) *expires = now + atoll(json_string_value(in));
	else *expires = now + 3600;
	snprintf(access, ZP_TOKEN_MAX, "%s", json_string_value(a));
	if (r) snprintf(refresh, ZP_TOKEN_MAX, "%s", json_string_value(r));
	json_decref(root);
	return 0;
}

char *zp_sql(const zp_rows_t *rows, long long now) {
	static const char head[] = "INSERT INTO zonneplan_price (zp_kind, zp_start, zp_end, zp_incl, zp_excl, "
		"zp_fetched, zp_first) VALUES\n";
	static const char tail[] = "\nON DUPLICATE KEY UPDATE zp_end = VALUES(zp_end), zp_incl = VALUES(zp_incl), "
		"zp_excl = VALUES(zp_excl),\n\tzp_fetched = VALUES(zp_fetched), zp_first = COALESCE(zp_first, VALUES(zp_first));";
	size_t size = sizeof(head) + sizeof(tail) + rows->n*160, len;
	char *q;

	if (!rows->n || !(q = malloc(size))) return NULL;
	len = snprintf(q, size, "%s", head);
	for (int i = 0; i < rows->n; i++) {
		const zp_row_t *r = &rows->r[i];
		char excl[40];
		if (r->has_excl) snprintf(excl, sizeof(excl), "%.7f", r->excl);
		else snprintf(excl, sizeof(excl), "NULL");
		len += snprintf(q + len, size - len, "%s('%s', %lld, %lld, %.7f, %s, %lld, %lld)", i ? ",\n" : "",
				r->kind, r->start, r->end, r->incl, excl, now, now);
	}
	snprintf(q + len, size - len, "%s", tail);
	return q;
}

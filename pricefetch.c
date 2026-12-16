/* pricefetch.c - the electricity prices of a day from easyEnergy, into the
 * chain of the table epex (as readeasy_stdin.php did)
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
#include <math.h>
#include <jansson.h>
#include "pricefetch.h"

time_t pf_midnight(time_t t, int days_later) {
	struct tm tm;

	localtime_r(&t, &tm);
	tm.tm_mday += days_later;
	tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
	tm.tm_isdst = -1;

	return mktime(&tm);
}

void pf_date(time_t day, char *buf, size_t size) {
	struct tm tm;

	localtime_r(&day, &tm);
	strftime(buf, size, "%Y-%m-%d", &tm);
}

/* "YYYY-MM-DDTHH:MM:SS" of t in local time */
static void local_iso(time_t t, char buf[24]) {
	struct tm tm;

	localtime_r(&t, &tm);
	strftime(buf, 24, "%Y-%m-%dT%H:%M:%S", &tm);
}

int pf_parse(const char *text, time_t day, pf_day_t *out, char *err, size_t errsize) {
	json_error_t je;
	json_t *j, *prices;
	size_t n;

	out->day = day;
	out->next = pf_midnight(day, 1);
	out->n = (out->next - day)/PF_QUARTER;
	if (out->n < 1 || out->n > PF_QMAX) {
		snprintf(err, errsize, "a day of %d quarters?", out->n);
		return -1;
	}

	if (!(j = json_loads(text, 0, &je))) {
		snprintf(err, errsize, "no json: %s", je.text);
		return -1;
	}
	prices = json_object_get(j, "prices");
	if (!json_is_array(prices) || !(n = json_array_size(prices))) {
		json_decref(j);
		snprintf(err, errsize, "no prices (yet)");
		return 1;
	}
	if (n != (size_t)out->n) {
		json_decref(j);
		snprintf(err, errsize, "%zu quarters instead of %d", n, out->n);
		return 1;
	}

	for (int i = 0; i < out->n; i++) {
		json_t *q = json_array_get(prices, i);
		const char *from = json_string_value(json_object_get(q, "from"));
		const char *until = json_string_value(json_object_get(q, "until"));
		json_t *p = json_object_get(q, "price");
		char want_from[24], want_until[24];

		local_iso(day + i*PF_QUARTER, want_from);
		local_iso(day + (i + 1)*PF_QUARTER, want_until);
		if (!from || !until || strncmp(from, want_from, 19) || strncmp(until, want_until, 19)) {
			snprintf(err, errsize, "quarter %d: %s..%s, expected %s..%s", i,
					from ? from : "(none)", until ? until : "(none)", want_from, want_until);
			json_decref(j);
			return -1;
		}
		if (!json_is_number(p) || !isfinite(json_number_value(p)) || fabs(json_number_value(p)) >= 10) {
			snprintf(err, errsize, "quarter %d (%s): no usable price", i, want_from);
			json_decref(j);
			return -1;
		}
		out->price[i] = json_number_value(p);
	}

	json_decref(j);
	return 0;
}

int pf_store(const pf_db_t *db, const pf_day_t *d, int *added, char *err, size_t errsize) {
	long long id;
	time_t start;
	int known, r;

	*added = 0;
	if ((r = db->end(db->priv, &id, &start, &known)) < 0) {
		snprintf(err, errsize, "the end of the chain not found");
		return -1;
	}
	if (r == 1) {
		// an empty table: start the chain at this day
		if (db->add(db->priv, 0, d->day, &id)) {
			snprintf(err, errsize, "adding the first row failed");
			return -1;
		}
		start = d->day;
		known = 0;
	}

	if (start >= d->next) return 0;		/* there already */
	if (start < d->day || (start - d->day)%PF_QUARTER) {
		snprintf(err, errsize, "the chain ends before this day (a gap)");
		return 1;
	}

	for (int i = (start - d->day)/PF_QUARTER; i < d->n; i++) {
		char price[24];

		if (!known) {
			snprintf(price, sizeof(price), "%.5f", d->price[i]);
			if (db->set_price(db->priv, id, price)) {
				snprintf(err, errsize, "storing the price of %lld failed", id);
				return -1;
			}
		}
		if (db->add(db->priv, id, d->day + (i + 1)*PF_QUARTER, &id)) {
			snprintf(err, errsize, "adding the new end failed");
			return -1;
		}
		known = 0;
		(*added)++;
	}

	return 0;
}

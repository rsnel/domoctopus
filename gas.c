/* gas.c - the bare gas price per gas day (06:00-06:00) in the table egsi,
 * from EnergyZero and Frank Energie, as egsi_fetch.php does from cron
 * (the manual input, -i, and --report stay in egsi_fetch.php)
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
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <jansson.h>
#include "gas.h"
#include "plants.h"	/* cet_to_unix, cet_offset */
#include "ned.h"	/* ned_iso */

static const char *const sources[] = { "manual", "energyzero", "frank" };	/* the best first */
static const char *const fetched[] = { "energyzero", "frank" };

double gas_round5(double x) {
	/* PHP (before 8.4) rounds the value to 15 significant digits
	 * first, then half away from zero */
	char buf[64];
	double v;

	snprintf(buf, sizeof(buf), "%.15g", x*1e5);
	v = strtod(buf, NULL);
	return round(v)/1e5;
}

static void civil(long z, int *y, int *m, int *d) {
	z += 719468;
	long era = (z >= 0 ? z : z - 146096)/146097;
	unsigned doe = (unsigned)(z - era*146097);
	unsigned yoe = (doe - doe/1460 + doe/36524 - doe/146096)/365;
	unsigned doy = doe - (365*yoe + yoe/4 - yoe/100);
	unsigned mp = (5*doy + 2)/153;
	*d = doy - (153*mp + 2)/5 + 1;
	*m = mp < 10 ? mp + 3 : mp - 9;
	*y = (int)(yoe + era*400) + (*m <= 2);
}

static long floordiv(long long a, long b) {
	return a >= 0 ? a/b : -((-a + b - 1)/b);
}

/* the local date (days since 1970) and seconds since midnight of t */
static long local_day(long long t, long *sec) {
	long long l = t + cet_offset(t);
	long day = floordiv(l, 86400);
	if (sec) *sec = l - (long long)day*86400;
	return day;
}

long long gas_day_start(long day) {
	int y, m, d;

	civil(day, &y, &m, &d);
	return cet_to_unix(y, m, d, 6, 0, 0);
}

/* local midnight of a date */
static long long local_midnight(long day) {
	int y, m, d;

	civil(day, &y, &m, &d);
	return cet_to_unix(y, m, d, 0, 0, 0);
}

/* empty() of PHP on a JSON value (a missing one is empty) */
static int php_empty(json_t *v) {
	if (!v || json_is_null(v) || json_is_false(v)) return 1;
	if (json_is_integer(v)) return !json_integer_value(v);
	if (json_is_real(v)) return json_real_value(v) == 0;
	if (json_is_string(v)) return !json_string_length(v) || !strcmp(json_string_value(v), "0");
	if (json_is_array(v)) return !json_array_size(v);
	if (json_is_object(v)) return !json_object_size(v);
	return 0;
}

/* the gas day that contains t */
static void gas_day_of(long long t, long long *start, long long *end) {
	long sec, day = local_day(t, &sec);

	if (sec < 6*3600) day--;
	*start = gas_day_start(day);
	*end = gas_day_start(day + 1);
}

/* 'D d-m-Y H:i' local, as egsi_fetch.php says it */
static const char *local(long long t, char *buf, size_t size) {
	static const char *wd[] = { "Thu", "Fri", "Sat", "Sun", "Mon", "Tue", "Wed" };
	long sec, day = local_day(t, &sec);
	int y, m, d;

	civil(day, &y, &m, &d);
	snprintf(buf, size, "%s %02d-%02d-%04d %02ld:%02ld", wd[((day%7) + 7)%7], d, m, y, sec/3600, sec/60%60);
	return buf;
}

static void sayf(gas_say_t say, void *priv, int level, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void sayf(gas_say_t say, void *priv, int level, const char *fmt, ...) {
	char msg[512];
	va_list ap;

	if (!say) return;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	say(priv, level, msg);
}

/* is_numeric() of PHP on a JSON value, its value */
static int numeric(json_t *v, double *x) {
	if (json_is_number(v)) {
		*x = json_number_value(v);
		return 1;
	}
	if (!json_is_string(v)) return 0;
	const char *s = json_string_value(v), *p;
	char *e;
	for (p = s; *p; p++) if (isalpha((unsigned char)*p) && *p != 'e' && *p != 'E') return 0;
	while (isspace((unsigned char)*s)) s++;
	if (!*s) return 0;
	*x = strtod(s, &e);
	if (e == s) return 0;
	while (isspace((unsigned char)*e)) e++;
	return !*e;
}

/* strtotime() of PHP for the ISO times of the sources */
static int totime(json_t *v, long long *t) {
	return json_is_string(v) && ned_iso(json_string_value(v), t) && *t;
}

static int check_day(const char *what, long long start, long long end, char *err, size_t errsize) {
	char a[40], b[40];

	if (end - start < 23*3600 || end - start > 25*3600) {
		snprintf(err, errsize, "%s: %s - %s is not one gas day", what, local(start, a, sizeof(a)), local(end, b, sizeof(b)));
		return -1;
	}
	return 0;
}

/* a gas day into days (keyed by start: the same start replaces) */
static int put(gas_day_t *days, int n, long long start, long long end, double price) {
	for (int i = 0; i < n; i++) if (days[i].start == start) {
		days[i].end = end;
		days[i].price = price;
		return n;
	}
	if (n == GAS_MAX_DAYS) return n;
	days[n] = (gas_day_t){ start, end, price };
	return n + 1;
}

int gas_energyzero(const char *text, gas_day_t *days, char *err, size_t errsize) {
	json_t *root = json_loads(text, JSON_DECODE_ANY, NULL), *base, *item;
	int n = 0;
	size_t i;

	if (!json_is_object(root) || !(base = json_object_get(root, "base")) || json_is_null(base)) {
		snprintf(err, errsize, "no 'base' in the answer");
		json_decref(root);
		return -1;
	}
	json_array_foreach(base, i, item) {
		long long start, end;
		double price;
		json_t *pr = json_object_get(json_object_get(item, "price"), "value");
		if (!totime(json_object_get(item, "start"), &start) || !totime(json_object_get(item, "end"), &end) ||
				!numeric(pr, &price)) {
			char *s = json_dumps(item, JSON_COMPACT | JSON_ENCODE_ANY);
			snprintf(err, errsize, "unexpected item %.200s", s ? s : "?");
			free(s);
			json_decref(root);
			return -2;
		}
		if (check_day("energyzero", start, end, err, errsize)) {
			json_decref(root);
			return -2;
		}
		n = put(days, n, start, end, gas_round5(price));
	}
	json_decref(root);
	return n;
}

int gas_frank(const char *text, gas_day_t *days, gas_say_t say, void *priv, char *err, size_t errsize) {
	json_t *root = json_loads(text, JSON_DECODE_ANY, NULL), *list, *item, *errors;
	int n = 0;
	size_t i;

	list = json_object_get(json_object_get(json_object_get(root, "data"), "marketPrices"), "gasPrices");
	if (json_is_null(list)) list = NULL;
	errors = json_object_get(root, "errors");
	if (!json_is_object(root) && !json_is_array(root)) {
		sayf(say, priv, 0, "frank: no gasPrices in the answer");
		json_decref(root);
		return 0;
	}
	if (!list && !php_empty(errors)) {
		json_t *m = json_object_get(json_array_get(errors, 0), "message");
		sayf(say, priv, 0, "frank: %s", json_is_string(m) ? json_string_value(m) : "no gasPrices in the answer");
		json_decref(root);
		return 0;
	}
	if (!json_is_array(list) && !json_is_object(list)) {
		json_decref(root);
		return 0;
	}
	/* (an object is a PHP array too: its values in order) */
	size_t size = json_is_array(list) ? json_array_size(list) : json_object_size(list);
	void *iter = json_is_object(list) ? json_object_iter(list) : NULL;
	for (i = 0; i < size; i++) {
		long long from, start, end;
		double price, p;
		if (json_is_array(list)) item = json_array_get(list, i);
		else {
			item = json_object_iter_value(iter);
			iter = json_object_iter_next(list, iter);
		}
		if (!totime(json_object_get(item, "from"), &from) || !numeric(json_object_get(item, "marketPrice"), &price)) {
			char *s = json_dumps(item, JSON_COMPACT | JSON_ENCODE_ANY);
			snprintf(err, errsize, "frank: unexpected item %.200s", s ? s : "?");
			free(s);
			json_decref(root);
			return -2;
		}
		gas_day_of(from, &start, &end);
		p = gas_round5(price);
		int k;
		for (k = 0; k < n && days[k].start != start; k++);
		if (k < n && fabs(days[k].price - p) > 0.00001) {
			char a[40];
			sayf(say, priv, 1, "frank: two prices in the gas day of %s: %.5f %.5f", local(start, a, sizeof(a)),
					days[k].price, p);
			continue;
		}
		n = put(days, n, start, end, p);
	}
	json_decref(root);
	return n;
}

/* quote(): keep a price of a source; 1 new, 0 known, -1 an error */
static int quote(const gas_db_t *db, gas_say_t say, void *priv, const char *source, const gas_day_t *day, long long now) {
	double old;
	int r = db->quote_get(db->priv, day->start, source, &old);
	char a[40];

	if (r < 0) return -1;
	if (!r) return db->quote_add(db->priv, day->start, source, day->end, day->price, now) < 0 ? -1 : 1;
	if (fabs(old - day->price) > 0.000005)
		sayf(say, priv, 0, "egsi: %s changed its price of %s: %g -> %g EUR/m3", source, local(day->start, a, sizeof(a)),
				old, day->price);
	return db->quote_set(db->priv, day->start, source, day->price, now) < 0 ? -1 : 0;
}

/* the quotes of one gas day: [first, last) of q */
static int day_end(const gas_quote_t *q, int n, int first) {
	int last = first;
	while (last < n && q[last].start == q[first].start) last++;
	return last;
}

static const gas_quote_t *best(const gas_quote_t *q, int first, int last) {
	for (size_t s = 0; s < sizeof(sources)/sizeof(*sources); s++)
		for (int i = first; i < last; i++) if (!strcmp(q[i].source, sources[s])) return &q[i];
	return NULL;
}

static int mismatch(gas_say_t say, void *priv, const gas_quote_t *q, int first, int last) {
	double lo = INFINITY, hi = -INFINITY;
	char list[300] = "", a[40];
	size_t len = 0;

	if (last - first < 2) return 0;
	for (int i = first; i < last; i++) {
		if (q[i].price < lo) lo = q[i].price;
		if (q[i].price > hi) hi = q[i].price;
	}
	if (hi - lo <= GAS_MISMATCH) return 0;
	for (int i = first; i < last; i++)
		len += snprintf(list + len, len < sizeof(list) ? sizeof(list) - len : 0, "%s%s %.5f", i > first ? ", " : "",
				q[i].source, q[i].price);
	sayf(say, priv, 1, "egsi: the sources disagree about %s: %s EUR/m3", local(q[first].start, a, sizeof(a)), list);
	return 1;
}

/* the gas days of the quotes into the chain (store() of the PHP) */
static int store(const gas_db_t *db, gas_say_t say, void *priv, const gas_quote_t *q, int n, gas_run_t *run,
		char *err, size_t errsize) {
	long long tid = 0, tstart = 0;
	int has_tail, tprice = 0;
	char a[40], b[40];

	if ((has_tail = db->tail(db->priv, &tid, &tstart, &tprice)) < 0) goto dberr;
	if (has_tail > 1) {
		snprintf(err, errsize, "the chain in egsi has %d ends, fix the table first", has_tail);
		return -1;
	}
	for (int first = 0, last; first < n; first = last) {
		last = day_end(q, n, first);
		const gas_quote_t *bq = best(q, first, last);
		long long start = q[first].start, end = bq->end, id;
		char price[40];
		snprintf(price, sizeof(price), "%.5f", bq->price);
		if (has_tail && start < tstart) {
			int hp;
			double old;
			int r = db->find(db->priv, start, &id, &hp, &old);
			if (r < 0) goto dberr;
			if (!r || !hp || fabs(old - atof(price)) <= 0.000005) continue;
			if (db->fill(db->priv, id, price) < 0) goto dberr;
			sayf(say, priv, 0, "egsi %s - %s: %s EUR/m3 (%s, was %g)", local(start, a, sizeof(a)), local(end, b, sizeof(b)),
					price, bq->source, old);
			run->stored++;
			continue;
		}
		if (has_tail && start == tstart) {
			if (tprice) continue;
			if (db->fill(db->priv, tid, price) < 0) goto dberr;
			id = tid;
		} else {
			if (has_tail && tprice)
				sayf(say, priv, 1, "warning: last row (%s) has no sentinel, it now lasts until %s",
						local(tstart, a, sizeof(a)), local(start, b, sizeof(b)));
			if (db->add(db->priv, has_tail ? tid : 0, start, price, &id) < 0) goto dberr;
		}
		if (db->add(db->priv, id, end, NULL, &tid) < 0) goto dberr;
		has_tail = 1;
		tstart = end;
		tprice = 0;
		sayf(say, priv, 0, "egsi %s - %s: %s EUR/m3 (%s)", local(start, a, sizeof(a)), local(end, b, sizeof(b)), price,
				bq->source);
		run->stored++;
	}
	return 0;
dberr:
	snprintf(err, errsize, "database");
	return -1;
}

int gas_run(const gas_db_t *db, gas_get_t get, gas_say_t say, void *priv, long long now, gas_run_t *run,
		char *err, size_t errsize) {
	long long tid, tstart = 0, tomorrow, needed, known;
	int has_tail, tprice = 0, r, nq = 0;
	long today = local_day(now, NULL), first, sec;
	gas_quote_t *q = NULL;
	long long newly[256];	/* the gas days with a new quote */
	int nnew = 0;
	char a[40];

	memset(run, 0, sizeof(*run));
	if ((has_tail = db->tail(db->priv, &tid, &tstart, &tprice)) < 0) goto dberr;
	if (has_tail > 1) {
		snprintf(err, errsize, "the chain in egsi has %d ends, fix the table first", has_tail);
		return -1;
	}
	tomorrow = gas_day_start(today + 1);
	needed = gas_day_start(today + 2);
	known = has_tail && !tprice ? tstart : 0;
	if (db->quotes(db->priv, tomorrow, &q, &nq) < 0) goto dberr;
	int all = 1;
	for (size_t s = 0; s < sizeof(fetched)/sizeof(*fetched); s++) {
		int found = 0;
		for (int i = 0; i < nq; i++) if (q[i].start == tomorrow && !strcmp(q[i].source, fetched[s])) found = 1;
		if (!found) all = 0;
	}
	free(q);
	q = NULL;
	if (known >= needed && all) {
		run->nothing = 1;
		run->until = known;
		return 0;
	}
	if (known >= needed) first = today + 1;
	else if (has_tail) first = local_day(tstart, NULL);
	else first = today;

	/* fetch_all */
	for (size_t s = 0; s < sizeof(fetched)/sizeof(*fetched); s++) {
		for (long day = first; day <= today + GAS_DAYS_AHEAD; day++) {
			gas_day_t days[GAS_MAX_DAYS];
			char date[16], e[300] = "";
			int y, m, d;
			civil(day, &y, &m, &d);
			snprintf(date, sizeof(date), "%04d-%02d-%02d", y, m, d);
			run->asked++;
			char *text = get(priv, fetched[s], date, e, sizeof(e));
			if (!text) {
				sayf(say, priv, 2, "%s %s: %s", fetched[s], date, e);
				run->errors++;
				break;
			}
			if (!*text) r = 0;
			else if (s == 0) r = gas_energyzero(text, days, e, sizeof(e));
			else r = gas_frank(text, days, say, priv, e, sizeof(e));
			free(text);
			if (r == -2) {
				snprintf(err, errsize, "%s %s: %s", fetched[s], date, e);
				return -1;
			}
			if (r < 0) {
				sayf(say, priv, 2, "%s %s: %s", fetched[s], date, e);
				run->errors++;
				break;
			}
			for (int i = 0; i < r; i++) {
				int k = quote(db, say, priv, fetched[s], &days[i], now);
				if (k < 0) goto dberr;
				if (k && nnew < (int)(sizeof(newly)/sizeof(*newly))) newly[nnew++] = days[i].start;
			}
			if (!r && day > today) break;
		}
	}
	if (db->quotes(db->priv, local_midnight(first) - 86400, &q, &nq) < 0) goto dberr;
	for (int f = 0, l; f < nq; f = l) {
		l = day_end(q, nq, f);
		int isnew = 0;
		for (int i = 0; i < nnew; i++) if (newly[i] == q[f].start) isnew = 1;
		if (isnew) run->mismatches += mismatch(say, priv, q, f, l);
	}
	if (store(db, say, priv, q, nq, run, err, errsize)) {
		free(q);
		return -1;
	}
	free(q);
	if ((has_tail = db->tail(db->priv, &tid, &tstart, &tprice)) < 0) goto dberr;
	run->until = has_tail == 1 && !tprice ? tstart : 0;
	local_day(now, &sec);
	if ((has_tail != 1 || tstart < needed) && sec >= 23*3600 + 50*60) {
		sayf(say, priv, 1, "egsi: the gas price of tomorrow (%s) is still not known (egsi_fetch.php -i: type it in)",
				local(tomorrow, a, sizeof(a)));
		run->missing = 1;
	}
	return 0;
dberr:
	free(q);
	snprintf(err, errsize, "database");
	return -1;
}

/* ned.c - wind, solar and load of the Netherlands per quarter from the
 * API of NED (api.ned.nl), as ned_fetch.py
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
#include <ctype.h>
#include <time.h>
#include <jansson.h>
#include "ned.h"

#define POINT		0	/* the Netherlands */
#define GRANULARITY	4	/* 15 minutes */
#define TIMEZONE	1	/* CET (the times come in UTC) */
#define PER_PAGE	200

const int ned_types[NED_NTYPES] = { 1, 2, 51, 59 };

const char *ned_type_name(int type) {
	switch (type) {
	case 1: return "wind";
	case 2: return "solar";
	case 51: return "wind_offshore";
	case 59: return "load";
	default: return "?";
	}
}

int ned_activities(int type, int acts[2]) {
	if (type == 59) {
		/* the load: consuming (2), else providing */
		acts[0] = 2;
		acts[1] = 1;
		return 2;
	}
	acts[0] = 1;
	return 1;
}

int ned_spans(long today, int days_back, int days_ahead, ned_span_t *s, int max) {
	int n = 0;

	for (long a = today - days_back; a < today + 1 && n < max; ) {
		long b = a + NED_CHUNK_DAYS < today + 1 ? a + NED_CHUNK_DAYS : today + 1;
		s[n++] = (ned_span_t){ NED_CURRENT, a, b };
		a = b;
	}
	if (n < max) s[n++] = (ned_span_t){ NED_FORECAST, today - 1, today + days_ahead + 1 };
	return n;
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

static long long days_from_civil(int y, int m, int d) {
	y -= m <= 2;
	long long era = (y >= 0 ? y : y - 399)/400;
	unsigned yoe = (unsigned)(y - era*400);
	unsigned doy = (153*(m + (m > 2 ? -3 : 9)) + 2)/5 + d - 1;
	unsigned doe = yoe*365 + yoe/4 - yoe/100 + doy;
	return era*146097 + (long long)doe - 719468;
}

void ned_date(char *buf, size_t size, long day) {
	int y, m, d;

	civil(day, &y, &m, &d);
	snprintf(buf, size, "%04d-%02d-%02d", y, m, d);
}

void ned_path(char *buf, size_t size, int type, int cls, int act, long a, long b) {
	char da[16], db[16];

	ned_date(da, sizeof(da), a);
	ned_date(db, sizeof(db), b);
	snprintf(buf, size, "/v1/utilizations?point=%d&type=%d&granularity=%d&granularitytimezone=%d"
			"&classification=%d&activity=%d&validfrom%%5Bafter%%5D=%s"
			"&validfrom%%5Bstrictly_before%%5D=%s&itemsPerPage=%d",
			POINT, type, GRANULARITY, TIMEZONE, cls, act, da, db, PER_PAGE);
}

static int digits(const char **p, int n, int *v) {
	*v = 0;
	for (int i = 0; i < n; i++) {
		if (!isdigit((unsigned char)(*p)[i])) return 0;
		*v = *v*10 + (*p)[i] - '0';
	}
	*p += n;
	return 1;
}

static int days_in(int y, int m) {
	static const int n[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	return m == 2 && ((y%4 == 0 && y%100 != 0) || y%400 == 0) ? 29 : n[m - 1];
}

/* YYYY-MM-DD[(T| )HH[:MM[:SS[.f...]]]][Z|(+|-)HH[:MM]] */
int ned_iso(const char *s, long long *t) {
	int y, mo, d, h = 0, mi = 0, sec = 0, off = 0, has_off = 0;
	const char *p = s;

	if (!digits(&p, 4, &y) || *p++ != '-' || !digits(&p, 2, &mo) || *p++ != '-' || !digits(&p, 2, &d)) return 0;
	if (mo < 1 || mo > 12 || d < 1 || d > days_in(y, mo)) return 0;
	if (*p == 'T' || *p == ' ') {
		p++;
		if (!digits(&p, 2, &h) || h > 23) return 0;
		if (*p == ':') {
			p++;
			if (!digits(&p, 2, &mi) || mi > 59) return 0;
			if (*p == ':') {
				p++;
				if (!digits(&p, 2, &sec) || sec > 59) return 0;
				if (*p == '.' || *p == ',') {
					int n = 0;
					p++;
					while (isdigit((unsigned char)*p)) p++, n++;
					if (n != 3 && n != 6) return 0;
				}
			}
		}
		if (*p == 'Z') {
			has_off = 1;
			p++;
		} else if (*p == '+' || *p == '-') {
			int sign = *p++ == '-' ? -1 : 1, oh, om = 0;
			if (!digits(&p, 2, &oh) || oh > 23) return 0;
			if (*p == ':') {
				p++;
				if (!digits(&p, 2, &om) || om > 59) return 0;
			} else if (*p && !digits(&p, 2, &om)) return 0;		/* +HHMM */
			else if (om > 59) return 0;
			off = sign*(oh*3600 + om*60);
			has_off = 1;
		}
	}
	if (*p) return 0;
	if (has_off) {
		*t = days_from_civil(y, mo, d)*86400 + h*3600 + mi*60 + sec - off;
		return 1;
	}
	struct tm tm = { .tm_year = y - 1900, .tm_mon = mo - 1, .tm_mday = d, .tm_hour = h, .tm_min = mi,
		.tm_sec = sec, .tm_isdst = -1 };
	*t = mktime(&tm);
	return 1;
}

/* the truth of a value in Python */
static int truthy(json_t *v) {
	if (!v || json_is_null(v) || json_is_false(v)) return 0;
	if (json_is_integer(v)) return json_integer_value(v) != 0;
	if (json_is_real(v)) return json_real_value(v) != 0;
	if (json_is_string(v)) return json_string_length(v) != 0;
	if (json_is_array(v)) return json_array_size(v) != 0;
	if (json_is_object(v)) return json_object_size(v) != 0;
	return 1;
}

/* float(x or 0) of Python: 0 when not usable */
static int pyfloat(json_t *v, double *x) {
	if (!v || json_is_null(v) || json_is_false(v)) {
		*x = 0;
		return 1;
	}
	if (json_is_true(v)) {
		*x = 1;
		return 1;
	}
	if (json_is_number(v)) {
		*x = json_number_value(v);
		return 1;
	}
	if (json_is_string(v)) {
		const char *s = json_string_value(v);
		char *e;
		while (isspace((unsigned char)*s)) s++;
		if (!*s) {
			if (!json_string_length(v)) {
				*x = 0;	/* "" is falsy */
				return 1;
			}
			return 0;
		}
		*x = strtod(s, &e);
		while (isspace((unsigned char)*e)) e++;
		return *e == '\0' && !strchr(s, 'x') && !strchr(s, 'X');
	}
	return 0;
}

int ned_page(const char *text, int type, int cls, fx_rows_t *rows, int *records, int *skipped,
		char *next, size_t nextsize, char *err, size_t errsize) {
	json_error_t je;
	json_t *root = json_loads(text, JSON_DECODE_ANY, &je), *members = NULL, *view, *nx;

	next[0] = '\0';
	*records = *skipped = 0;
	if (!root) {
		snprintf(err, errsize, "not JSON: %s", je.text);
		return -1;
	}
	if (json_is_array(root)) members = root;
	else if (json_is_object(root)) {
		if (!(members = json_object_get(root, "hydra:member"))) members = json_object_get(root, "member");
		/* answer.get("hydra:view") or answer.get("view"), its
		 * "hydra:next" or "next" */
		view = json_object_get(root, "hydra:view");
		if (!truthy(view)) view = json_object_get(root, "view");
		if (truthy(view) && json_is_object(view)) {
			nx = json_object_get(view, "hydra:next");
			if (!truthy(nx)) nx = json_object_get(view, "next");
			if (truthy(nx) && json_is_string(nx)) snprintf(next, nextsize, "%s", json_string_value(nx));
		}
	}
	size_t i;
	json_t *r;
	if (json_is_array(members)) json_array_foreach(members, i, r) {
		json_t *vf = json_object_get(r, "validfrom"), *lu = json_object_get(r, "lastupdate");
		long long start, upd = 0;
		double cap, vol;
		(*records)++;
		if (!json_is_object(r) || !json_is_string(vf) || !ned_iso(json_string_value(vf), &start) ||
				!pyfloat(json_object_get(r, "capacity"), &cap) ||
				!pyfloat(json_object_get(r, "volume"), &vol)) {
			(*skipped)++;
			continue;
		}
		/* if r.get("lastupdate"): a falsy one is no time */
		if (truthy(lu)) {
			if (!json_is_string(lu) || !ned_iso(json_string_value(lu), &upd)) {
				(*skipped)++;
				continue;
			}
		}
		if (fx_rows_add(rows, start, type, cls, cap, vol, upd)) {
			snprintf(err, errsize, "out of memory");
			json_decref(root);
			return -1;
		}
	}
	json_decref(root);
	return 0;
}

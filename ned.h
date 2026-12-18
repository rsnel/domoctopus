/* ned.h - wind, solar and load of the Netherlands per quarter from the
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
#ifndef INCLUDE_DOMOCTOPUS_NED_H
#define INCLUDE_DOMOCTOPUS_NED_H 1

#include <stddef.h>
#include "openmeteo.h"		/* fx_rows_t */

#define NED_BASE	"https://api.ned.nl"
#define NED_FORECAST	1	/* classification */
#define NED_CURRENT	2
#define NED_CHUNK_DAYS	30
#define NED_RATE_N	190	/* at most 200 requests per 5 minutes: stay below */
#define NED_RATE_S	300
#define NED_NTYPES	4

/* the types (wind, solar, wind_offshore, load) and their names */
extern const int ned_types[NED_NTYPES];
const char *ned_type_name(int type);

/* the activities to try for a type, in order: n of them into acts */
int ned_activities(int type, int acts[2]);

/* a span of days: classification, from day a to day b (days since
 * 1970-01-01, b not included) */
typedef struct ned_span_s {
	int cls;
	long a, b;
} ned_span_t;

/* the spans of a type: the measurements of the last days_back days to
 * today in parts of NED_CHUNK_DAYS, then the forecast of yesterday to
 * days_ahead days ahead; the number of spans (at most max) */
int ned_spans(long today, int days_back, int days_ahead, ned_span_t *s, int max);

/* the path of the utilizations of a type, classification and activity
 * in a span (as urlencode of ned_fetch.py) */
void ned_path(char *buf, size_t size, int type, int cls, int act, long a, long b);

/* one page of the API (JSON-LD): its records as rows of type and cls
 * appended to rows, *skipped the records that weren't usable, the next
 * page into next (empty: the last); 0, or -1 when it isn't JSON (err) */
int ned_page(const char *text, int type, int cls, fx_rows_t *rows, int *records, int *skipped,
		char *next, size_t nextsize, char *err, size_t errsize);

/* an ISO time as Python's datetime.fromisoformat (with Z), in the
 * extended format (2025-12-01T00:00:00+01:00, also +0100): unix time;
 * without an offset local time; 0 not a time */
int ned_iso(const char *s, long long *t);

/* days since 1970-01-01 as YYYY-MM-DD */
void ned_date(char *buf, size_t size, long day);

#endif /* INCLUDE_DOMOCTOPUS_NED_H */

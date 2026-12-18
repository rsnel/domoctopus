/* plants.c - the outages of EDF's power stations (REMIT), from EDF's CSV
 * of all versions of all publications, as plants_fetch.py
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
#include <strings.h>
#include <ctype.h>
#include "plants.h"

/* cp1252 0x80-0x9f; 0: not defined (U+FFFD, as Python's "replace") */
static const unsigned short cp1252[32] = {
	0x20ac, 0, 0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021, 0x02c6, 0x2030, 0x0160, 0x2039, 0x0152, 0, 0x017d, 0,
	0, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014, 0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0, 0x017e, 0x0178,
};

/* cp1252 to UTF-8, the line ends as \n (Python: splitlines, "\n".join) */
static char *to_utf8(const char *in, size_t len) {
	char *out = malloc(3*len + 1), *o = out;

	if (!out) return NULL;
	for (size_t i = 0; i < len; i++) {
		unsigned c = (unsigned char)in[i];
		if (c == '\r') {
			*o++ = '\n';
			if (i + 1 < len && in[i + 1] == '\n') i++;
			continue;
		}
		if (c >= 0x80 && c < 0xa0) c = cp1252[c - 0x80] ? cp1252[c - 0x80] : 0xfffd;
		if (c < 0x80) *o++ = c;
		else if (c < 0x800) {
			*o++ = 0xc0 | c >> 6;
			*o++ = 0x80 | (c & 0x3f);
		} else {
			*o++ = 0xe0 | c >> 12;
			*o++ = 0x80 | (c >> 6 & 0x3f);
			*o++ = 0x80 | (c & 0x3f);
		}
	}
	*o = '\0';
	return out;
}

/* Python's str.strip() for what can come from cp1252: ASCII white space,
 * 0x1c-0x1f and the no-break space (U+00A0) */
static int space_at(const char *s, const char *end) {
	unsigned char c = *s;
	if (c == ' ' || (c >= '\t' && c <= '\r') || (c >= 0x1c && c <= 0x1f)) return 1;
	if (c == 0xc2 && s + 1 < end && (unsigned char)s[1] == 0xa0) return 2;
	return 0;
}

static char *strip(const char *s) {
	const char *end = s + strlen(s), *e = end;
	int k;
	char *r;

	while (s < end && (k = space_at(s, end))) s += k;
	for (;;) {
		if (e > s && space_at(e - 1, end) == 1) e--;
		else if (e - 1 > s && space_at(e - 2, end) == 2) e -= 2;
		else break;
	}
	r = malloc(e - s + 1);
	if (r) {
		memcpy(r, s, e - s);
		r[e - s] = '\0';
	}
	return r;
}

/* a row of the CSV (';', '"', as Python's csv.reader with the excel
 * dialect): the fields (malloc'ed) and how many; *p after the row */
typedef struct row_s {
	char **f;
	int n, size;
} row_t;

static void row_free(row_t *r) {
	for (int i = 0; i < r->n; i++) free(r->f[i]);
	r->n = 0;
}

static int row_add(row_t *r, const char *s, size_t len) {
	if (r->n == r->size) {
		int ns = r->size ? 2*r->size : 16;
		char **nf = realloc(r->f, ns*sizeof(*nf));
		if (!nf) return -1;
		r->f = nf;
		r->size = ns;
	}
	if (!(r->f[r->n] = malloc(len + 1))) return -1;
	memcpy(r->f[r->n], s, len);
	r->f[r->n++][len] = '\0';
	return 0;
}

/* 0: a row, 1: the end of the text, -1: out of memory */
static int csv_row(const char **p, row_t *r) {
	const char *s = *p;
	char *buf;
	size_t blen = 0, bsize;

	row_free(r);
	if (!*s) return 1;
	bsize = strlen(s) + 1;
	if (!(buf = malloc(bsize))) return -1;
	if (*s == '\n') {
		/* an empty line: no fields */
		*p = s + 1;
		free(buf);
		return 0;
	}
	for (;;) {
		blen = 0;
		if (*s == '"') {
			s++;
			for (;;) {
				if (!*s) break;
				if (*s == '"') {
					if (s[1] == '"') {
						buf[blen++] = '"';
						s += 2;
						continue;
					}
					s++;
					break;
				}
				buf[blen++] = *s++;
			}
			/* after the closing quote: up to the delimiter (strict off) */
			while (*s && *s != ';' && *s != '\n') buf[blen++] = *s++;
		} else while (*s && *s != ';' && *s != '\n') buf[blen++] = *s++;
		if (row_add(r, buf, blen)) {
			free(buf);
			return -1;
		}
		if (*s == ';') {
			s++;
			continue;
		}
		if (*s == '\n') s++;
		break;
	}
	free(buf);
	*p = s;
	return 0;
}

static int last_sunday(int y, int mo) {
	/* the day of the week of the 31st (Sakamoto), March and October */
	static const int t[] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
	int yy = mo < 3 ? y - 1 : y;
	int dow = (yy + yy/4 - yy/100 + yy/400 + t[mo - 1] + 31)%7;
	return 31 - dow;
}

static long long days_from_civil(int y, int m, int d) {
	y -= m <= 2;
	long long era = (y >= 0 ? y : y - 399)/400;
	unsigned yoe = (unsigned)(y - era*400);
	unsigned doy = (153*(m + (m > 2 ? -3 : 9)) + 2)/5 + d - 1;
	unsigned doe = yoe*365 + yoe/4 - yoe/100 + doy;
	return era*146097 + (long long)doe - 719468;
}

/* summer time at t (unix): from the last Sunday of March 01:00 UTC to the
 * last Sunday of October 01:00 UTC */
static int eu_dst(long long t) {
	long long days = t >= 0 ? t/86400 : (t - 86399)/86400;
	/* the year of t */
	int y = 1970 + (int)(days/365.2425);
	while (days_from_civil(y, 1, 1) > days) y--;
	while (days_from_civil(y + 1, 1, 1) <= days) y++;
	long long a = days_from_civil(y, 3, last_sunday(y, 3))*86400 + 3600;
	long long b = days_from_civil(y, 10, last_sunday(y, 10))*86400 + 3600;
	return t >= a && t < b;
}

int cet_offset(long long t) {
	return eu_dst(t) ? 7200 : 3600;
}

long long cet_to_unix(int y, int mo, int d, int h, int mi, int s) {
	long long wall = days_from_civil(y, mo, d)*86400 + h*3600 + mi*60 + s;

	if (eu_dst(wall - 7200)) return wall - 7200;	/* summer time (the first in October) */
	if (!eu_dst(wall - 3600)) return wall - 3600;	/* winter time */
	return wall - 3600;				/* the hour that doesn't exist */
}

static int days_in(int y, int m) {
	static const int n[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	return m == 2 && ((y%4 == 0 && y%100 != 0) || y%400 == 0) ? 29 : n[m - 1];
}

/* 'YYYY-MM-DD HH:MM[:SS]' or 'DD/MM/YYYY HH:MM[:SS]' in French time; 0
 * when empty or not a time (plants_fetch.py: None) */
static int all_digits(const char *s, int n) {
	for (int i = 0; i < n; i++) if (!isdigit((unsigned char)s[i])) return 0;
	return 1;
}

static int paris(const char *s, long long *t) {
	int y, mo, d, h, mi, sec = 0, len = strlen(s);

	if ((len == 19 || len == 16) && all_digits(s, 4) && s[4] == '-' && all_digits(s + 5, 2) && s[7] == '-' &&
			all_digits(s + 8, 2) && s[10] == ' ' && all_digits(s + 11, 2) && s[13] == ':' && all_digits(s + 14, 2) &&
			(len == 16 || (s[16] == ':' && all_digits(s + 17, 2)))) {
		y = atoi(s); mo = atoi(s + 5); d = atoi(s + 8); h = atoi(s + 11); mi = atoi(s + 14);
		if (len == 19) sec = atoi(s + 17);
	} else if ((len == 19 || len == 16) && all_digits(s, 2) && s[2] == '/' && all_digits(s + 3, 2) && s[5] == '/' &&
			all_digits(s + 6, 4) && s[10] == ' ' && all_digits(s + 11, 2) && s[13] == ':' && all_digits(s + 14, 2) &&
			(len == 16 || (s[16] == ':' && all_digits(s + 17, 2)))) {
		d = atoi(s); mo = atoi(s + 3); y = atoi(s + 6); h = atoi(s + 11); mi = atoi(s + 14);
		if (len == 19) sec = atoi(s + 17);
	} else return 0;
	if (mo < 1 || mo > 12 || d < 1 || d > days_in(y, mo) || h > 23 || mi > 59 || sec > 59) return 0;
	*t = cet_to_unix(y, mo, d, h, mi, sec);
	return 1;
}

/* MW: '1300', '1 300', '1300,5'; 0: empty or not a number */
static int number(const char *s, double *v) {
	char buf[64], *e;
	size_t n = 0;

	for (; *s && n + 1 < sizeof(buf); s++) {
		if (*s == ' ') continue;
		if ((unsigned char)s[0] == 0xc2 && (unsigned char)s[1] == 0xa0) {
			s++;
			continue;
		}
		buf[n++] = *s == ',' ? '.' : *s;
	}
	buf[n] = '\0';
	if (!n) return 0;
	*v = strtod(buf, &e);
	return *e == '\0';
}

static int integer(const char *s, long *v) {
	char *e;

	if (!*s) return 0;
	*v = strtol(s, &e, 10);
	return *e == '\0';
}

void plants_free(plant_outage_t *o, int n) {
	for (int i = 0; i < n; i++) {
		free(o[i].id); free(o[i].name); free(o[i].fuel); free(o[i].type); free(o[i].cause);
	}
	free(o);
}

/* the latest version per identifier: a hash would be faster, but the CSV
 * has some ten thousand rows; a sorted search keeps it simple */
typedef struct latest_s {
	plant_outage_t o;
	char *status;
	int has_pmax, has_pavail, has_start, has_end;
} latest_t;

static int by_id(const void *a, const void *b) {
	return strcmp(((const latest_t*)a)->o.id, ((const latest_t*)b)->o.id);
}

static int by_start_name(const void *a, const void *b) {
	const plant_outage_t *x = a, *y = b;
	if (x->start != y->start) return x->start < y->start ? -1 : 1;
	return strcmp(x->name, y->name);
}

int plants_parse(const char *csv, size_t len, plant_outage_t **out, int *n, char *err, size_t errsize) {
	static const struct { const char *key, *prefix; } need[] = {
		{ "status", "Status" }, { "id", "Identifiant" }, { "version", "Num" }, { "name", "Nom" },
		{ "fuel", "Fili" }, { "start", "Date de d" }, { "end", "Date de fin" }, { "type", "Type" },
		{ "cause", "Cause" }, { "pmax", "Puissance maximale" }, { "pavail", "Puissance disponible" },
		{ "published", "Date de publication" },
	};
	enum { STATUS, ID, VERSION, NAME, FUEL, START, END, TYPE, CAUSE, PMAX, PAVAIL, PUBLISHED, NEED };
	char *text = to_utf8(csv, len), *p;
	const char *q;
	row_t row = { 0 };
	int col[NEED], nhead, nl = 0, r = -1, any_active = 0;
	latest_t *l = NULL;
	int nlat = 0, slat = 0;

	*out = NULL;
	*n = 0;
	if (!text) goto oom;
	/* the title line before the header: the header in the first 5 lines */
	p = text;
	for (nl = 0; nl < 5 && *p; nl++) {
		if (!strncmp(p, "Status;", 7)) break;
		p = strchr(p, '\n');
		if (!p) break;
		p++;
	}
	if (!p || nl == 5 || strncmp(p, "Status;", 7)) {
		snprintf(err, errsize, "no header line (Status;...) in the CSV");
		goto out;
	}
	q = p;
	if (csv_row(&q, &row)) goto oom;
	nhead = row.n;
	for (int k = 0; k < NEED; k++) {
		col[k] = -1;
		for (int i = 0; i < row.n && col[k] < 0; i++) {
			char *h = strip(row.f[i]);
			if (!h) goto oom;
			if (!strncmp(h, need[k].prefix, strlen(need[k].prefix))) col[k] = i;
			free(h);
		}
		if (col[k] < 0) {
			snprintf(err, errsize, "no column %s... in the header", need[k].prefix);
			goto out;
		}
	}

	for (;;) {
		int c = csv_row(&q, &row);
		if (c == 1) break;
		if (c < 0) goto oom;
		if (row.n < nhead) continue;
		char *f[NEED];
		for (int k = 0; k < NEED; k++) if (!(f[k] = strip(row.f[col[k]]))) goto oom;
		long version;
		int keep = integer(f[VERSION], &version);
		latest_t key = { .o.id = f[ID] }, *hit = NULL;
		if (keep && nlat) hit = bsearch(&key, l, nlat, sizeof(*l), by_id);
		if (keep && hit && hit->o.version >= version) keep = 0;
		if (!keep) {
			for (int k = 0; k < NEED; k++) free(f[k]);
			continue;
		}
		if (!hit) {
			if (nlat == slat) {
				int ns = slat ? 2*slat : 256;
				latest_t *nl2 = realloc(l, ns*sizeof(*l));
				if (!nl2) goto oom;
				l = nl2;
				slat = ns;
			}
			/* insert sorted */
			int lo = 0, hi = nlat;
			while (lo < hi) {
				int mid = (lo + hi)/2;
				if (strcmp(l[mid].o.id, f[ID]) < 0) lo = mid + 1;
				else hi = mid;
			}
			memmove(l + lo + 1, l + lo, (nlat - lo)*sizeof(*l));
			memset(&l[lo], 0, sizeof(*l));
			hit = &l[lo];
			nlat++;
			hit->o.id = f[ID];
		} else {
			free(f[ID]);
			free(hit->o.name); free(hit->o.fuel); free(hit->o.type); free(hit->o.cause); free(hit->status);
		}
		hit->o.version = version;
		hit->status = f[STATUS];
		hit->o.name = f[NAME];
		hit->o.fuel = f[FUEL];
		hit->o.type = f[TYPE];
		hit->o.cause = f[CAUSE];
		hit->has_start = paris(f[START], &hit->o.start);
		hit->has_end = paris(f[END], &hit->o.end);
		if (!paris(f[PUBLISHED], &hit->o.published)) hit->o.published = 0;
		hit->has_pmax = number(f[PMAX], &hit->o.pmax);
		hit->has_pavail = number(f[PAVAIL], &hit->o.pavail);
		free(f[VERSION]); free(f[START]); free(f[END]); free(f[PUBLISHED]); free(f[PMAX]); free(f[PAVAIL]);
	}

	if (!(*out = calloc(nlat ? nlat : 1, sizeof(**out)))) goto oom;
	for (int i = 0; i < nlat; i++) {
		int active = !strncasecmp(l[i].status, "activ", 5);
		if (active) any_active = 1;
		if (active && l[i].has_pmax && l[i].has_pavail && l[i].has_start && l[i].has_end &&
				l[i].o.pavail < l[i].o.pmax) {
			(*out)[(*n)++] = l[i].o;
			memset(&l[i].o, 0, sizeof(l[i].o));
		}
	}
	if (nlat && !*n && !any_active) {
		snprintf(err, errsize, "no Active publications: has the CSV changed?");
		plants_free(*out, *n);
		*out = NULL;
		*n = 0;
		goto out;
	}
	qsort(*out, *n, sizeof(**out), by_start_name);
	r = 0;
	goto out;
oom:
	snprintf(err, errsize, "out of memory");
out:
	for (int i = 0; i < nlat; i++) {
		free(l[i].o.id); free(l[i].o.name); free(l[i].o.fuel); free(l[i].o.type); free(l[i].o.cause);
		free(l[i].status);
	}
	free(l);
	row_free(&row);
	free(row.f);
	free(text);
	return r;
}

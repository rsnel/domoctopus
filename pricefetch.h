/* pricefetch.h - the electricity prices of a day from easyEnergy, into the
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
#ifndef INCLUDE_DOMOCTOPUS_PRICEFETCH_H
#define INCLUDE_DOMOCTOPUS_PRICEFETCH_H 1

#include <stddef.h>
#include <time.h>

/* the table epex is a chain: every row points to the one before it
 * (prev_epex_id), a row holds the price (EUR/kWh, without VAT) from its
 * epex_start until the epex_start of the next row; the last row (the
 * end) has no price yet: prices are added by giving the end its price
 * and adding a new end at the end of that quarter */

#define PF_QUARTER	900
#define PF_QMAX		100	/* quarters in a day (25 hours) */

/* a day of prices, from local midnight (day) to the next (next) */
typedef struct pf_day_s {
	time_t day, next;
	int n;				/* quarters, (next - day)/900 */
	double price[PF_QMAX];		/* EUR/kWh without VAT */
} pf_day_t;

/* local midnight of the day of t, and of the day after (DST: 23 or 25 h) */
time_t pf_midnight(time_t t, int days_later);

/* "YYYY-MM-DD" of the local day that starts at day */
void pf_date(time_t day, char *buf, size_t size);

/* the easyEnergy answer (?start=<date>&end=<next date>&type=electricity
 * &granularity=quarter) for the day that starts at day: every quarter of
 * the day in order, its "from" and "until" in local time without zone
 * ("2026-12-15T00:00:00.0000000"; checked against the position, so the
 * double hour at the end of summer time is no problem); 0: complete,
 * 1: not (yet) there (no or no complete list), -1: an error (err) */
int pf_parse(const char *text, time_t day, pf_day_t *out, char *err, size_t errsize);

/* the database, for pf_store */
typedef struct pf_db_s {
	/* the end of the chain: its id and start, price_known: it has a
	 * price (the new end was not added); 0: found, 1: the table is
	 * empty, -1: an error */
	int (*end)(void *priv, long long *id, time_t *start, int *price_known);
	/* give row id its price (5 decimals as text, e.g. "0.13000") */
	int (*set_price)(void *priv, long long id, const char *price);
	/* add a row without price after prev (0: the first row), its id */
	int (*add)(void *priv, long long prev, time_t start, long long *id);
	void *priv;
} pf_db_t;

/* the quarters of d into the chain, from its end on; quarters before the
 * end are there already; an end after the day: nothing to do; an end
 * before the day: a gap, nothing is stored (1); the end has a price
 * already (stopped between the two steps): only the new end is added;
 * an empty table starts at the day; *added: quarters stored; 0: done
 * (the end now at d->next), 1: gap, -1: database error (err) */
int pf_store(const pf_db_t *db, const pf_day_t *d, int *added, char *err, size_t errsize);

#endif /* INCLUDE_DOMOCTOPUS_PRICEFETCH_H */

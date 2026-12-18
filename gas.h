/* gas.h - the bare gas price per gas day (06:00-06:00) in the table egsi,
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
#ifndef INCLUDE_DOMOCTOPUS_GAS_H
#define INCLUDE_DOMOCTOPUS_GAS_H 1

#include <stddef.h>

#define GAS_ENERGYZERO	"https://public.api.energyzero.nl/public/v1/prices"
#define GAS_FRANK	"https://graphql.frankenergie.nl/"
#define GAS_DAYS_AHEAD	7
#define GAS_MISMATCH	0.005	/* EUR/m3 (about 0.5 EUR/MWh): sources disagree */
#define GAS_MAX_DAYS	64	/* gas days in an answer */

/* a gas day of a source */
typedef struct gas_day_s {
	long long start, end;
	double price;		/* EUR/m3, bare, excl. btw, rounded to 5 decimals */
} gas_day_t;

/* a row of gas_quote */
typedef struct gas_quote_s {
	long long start, end, first;
	char source[17];
	double price;
} gas_quote_t;

/* the database (the tables egsi and gas_quote); every function: < 0 on
 * an error */
typedef struct gas_db_s {
	void *priv;
	/* the price of a source for a gas day: 1 (*price), 0 none */
	int (*quote_get)(void *priv, long long start, const char *source, double *price);
	int (*quote_add)(void *priv, long long start, const char *source, long long end, double price, long long now);
	int (*quote_set)(void *priv, long long start, const char *source, double price, long long now);
	/* the quotes from a start on, by start (malloc'ed, *n of them) */
	int (*quotes)(void *priv, long long from, gas_quote_t **q, int *n);
	/* the end of the chain: 1 (*id, *start, *has_price), 0 empty, more
	 * than one end: the number of them */
	int (*tail)(void *priv, long long *id, long long *start, int *has_price);
	/* the row of egsi that starts at start: 1 (*id, *has_price, *price), 0 none */
	int (*find)(void *priv, long long start, long long *id, int *has_price, double *price);
	int (*fill)(void *priv, long long id, const char *price);
	/* a new row (prev 0: NULL, price NULL: the sentinel), its id */
	int (*add)(void *priv, long long prev, long long start, const char *price, long long *id);
} gas_db_t;

/* the network: the answer of a source for a date (YYYY-MM-DD), NULL on an
 * error (err), "" when the source doesn't have it (HTTP 404) */
typedef char *(*gas_get_t)(void *priv, const char *source, const char *date, char *err, size_t errsize);

/* what a run says (stored, a change, a disagreement, an error); level 0:
 * information, 1: a warning, 2: an error of a source */
typedef void (*gas_say_t)(void *priv, int level, const char *msg);

typedef struct gas_run_s {
	int asked;		/* requests */
	int stored;		/* gas days into egsi */
	int errors;		/* sources that failed */
	int mismatches;
	int missing;		/* after 23:50 tomorrow is still not known */
	int nothing;		/* known and quoted by every source: nothing asked */
	long long until;	/* egsi known until (the sentinel), 0 not known */
} gas_run_t;

/* one run of egsi_fetch.php -n at now; 0, -1 a fatal error (err): the
 * database, a broken chain or an answer that isn't what it should be */
int gas_run(const gas_db_t *db, gas_get_t get, gas_say_t say, void *priv, long long now, gas_run_t *run,
		char *err, size_t errsize);

/* the answers of the sources: the gas days (at most GAS_MAX_DAYS), their
 * number; -1 an error of the answer (the source fails), -2 a fatal one
 * (an item that isn't what it should be: err) */
int gas_energyzero(const char *text, gas_day_t *days, char *err, size_t errsize);
int gas_frank(const char *text, gas_day_t *days, gas_say_t say, void *priv, char *err, size_t errsize);

/* round as PHP's round(x, 5) */
double gas_round5(double x);

/* the start of the gas day of a date (days since 1970, local) */
long long gas_day_start(long day);

#endif /* INCLUDE_DOMOCTOPUS_GAS_H */

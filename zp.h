/* zp.h - the prices of the Zonneplan contract from the API of the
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
#ifndef INCLUDE_DOMOCTOPUS_ZP_H
#define INCLUDE_DOMOCTOPUS_ZP_H 1

#include <stddef.h>

#define ZP_API		"https://app-api.zonneplan.nl/"
#define ZP_TOKEN	ZP_API "oauth/token"
#define ZP_CHART_ELECTRICITY ZP_API "api/consumer-prices/charts/electricity-quarter-hourly"
#define ZP_CHART_GAS	ZP_API "api/consumer-prices/charts/gas-daily"
#define ZP_APP_VERSION	"5.10.1"
#define ZP_AMOUNT	1e-7		/* EUR per unit of "amount" */
#define ZP_TOKEN_MAX	4096

typedef struct zp_row_s {
	const char *kind;		/* "electricity" or "gas" */
	long long start, end;
	double incl, excl;		/* EUR per kWh or m3 */
	int has_excl;
} zp_row_t;

typedef struct zp_rows_s {
	zp_row_t *r;
	int n, size;
} zp_rows_t;

void zp_rows_free(zp_rows_t *rows);

/* the prices of an answer of a chart (data.chart.series.prices) of kind
 * appended to rows, sorted by start; a price without an all-in amount or
 * times is skipped; 0, -1 (err) */
int zp_prices(const char *text, const char *kind, zp_rows_t *rows, char *err, size_t errsize);

/* the answer of the token endpoint: the access token, the refresh token
 * (when the answer has none, refresh stays as it is) and when it
 * expires (expires_at, else now + expires_in, default 3600 s); 0, -1
 * (err) */
int zp_token(const char *text, long long now, char access[ZP_TOKEN_MAX], char refresh[ZP_TOKEN_MAX],
		long long *expires, char *err, size_t errsize);

/* the INSERT ... ON DUPLICATE KEY UPDATE of zonneplan_fetch.py --sql
 * (malloc'ed), NULL when there are no rows or no memory */
char *zp_sql(const zp_rows_t *rows, long long now);

#endif /* INCLUDE_DOMOCTOPUS_ZP_H */

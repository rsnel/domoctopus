/* plants.h - the outages of EDF's power stations (REMIT), from EDF's CSV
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
#ifndef INCLUDE_DOMOCTOPUS_PLANTS_H
#define INCLUDE_DOMOCTOPUS_PLANTS_H 1

#include <stddef.h>
#include <time.h>

#define PLANTS_URL "https://www.edf.fr/doaat/export/light/csv"

/* an outage, the strings in UTF-8 */
typedef struct plant_outage_s {
	char *id, *name, *fuel, *type, *cause;
	long version;
	long long start, end, published;	/* unix; published 0: none */
	double pmax, pavail;			/* MW */
} plant_outage_t;

/* the current outages of the CSV (cp1252) of len bytes: per Identifiant
 * the highest version, when it is Active, has both powers, a start and an
 * end, and less available than maximal; sorted by start and name; 0 ok,
 * -1 an error (err); free them with plants_free */
int plants_parse(const char *csv, size_t len, plant_outage_t **out, int *n, char *err, size_t errsize);
void plants_free(plant_outage_t *o, int n);

/* French (and Dutch) local time as unix time; in the hour that comes
 * twice in October the first (summer time), in the hour that doesn't
 * exist in March winter time (as Python's zoneinfo with fold 0) */
long long cet_to_unix(int y, int mo, int d, int h, int mi, int s);

/* the offset of French (and Dutch) time from UTC at t: 3600 or 7200 */
int cet_offset(long long t);

#endif /* INCLUDE_DOMOCTOPUS_PLANTS_H */

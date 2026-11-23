/* strenum.h - helper functions for string enums (in JSON data from sensors)
 *
 * Copyright (C) 2022  Rik Snel <rik@snel.it>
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
#ifndef INCLUDE_DOMOCTOPUS_STRENUM_H
#define INCLUDE_DOMOCTOPUS_STRENUM_H 1

#include<stdint.h>
#include<stdbool.h>

typedef struct strenum_s {
	const char **keys;
	int no_keys;
	uint32_t tweak;
	const char ***lookup;
	int bits;
} strenum_t;

bool strenum_setup_and_check(strenum_t*);

void strenum_init(strenum_t*, const char**, int, uint32_t, const char***, int);

bool strenum_to_enum(strenum_t*, const char*, void*);

const char *strenum_to_string(strenum_t*, int);

#endif /* INCLUDE_DOMOCTOPUS_STRENUM_H */

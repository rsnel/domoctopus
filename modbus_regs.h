/* modbus_regs.h - writable SMA modbus registers and value conversion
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
#ifndef INCLUDE_DOMOCTOPUS_MODBUS_REGS_H
#define INCLUDE_DOMOCTOPUS_MODBUS_REGS_H 1

#include <stdint.h>
#include <stddef.h>

typedef enum mb_type_e {
	MB_U16, MB_S16, MB_U32, MB_S32, MB_U64
} mb_type_t;

typedef enum mb_format_e {
	MB_FIX,	/* number with 'decimals' decimals (FIXn, TEMP, Dauer, DT, RAW) */
	MB_TAG,	/* SMA tag (TAGLIST, FUNKTION_SEC) */
	MB_TM	/* time of day in seconds, HH:MM[:SS] accepted */
} mb_format_t;

#define MB_WO		0x01	/* write only (commands and setpoints) */
#define MB_CYCLIC	0x02	/* SMA: warning against cyclical writing */
#define MB_GRIDGUARD	0x04	/* SMA Grid Guard code required */
#define MB_RANGE	0x08	/* min and max are valid */
#define MB_RO		0x10	/* read only (measured values, nameplate), read with "?" */

typedef struct mb_tag_s {
	uint32_t value;
	const char *abbr;	/* e.g. "Act", may be "" */
	const char *text;	/* e.g. "Active" */
} mb_tag_t;

typedef struct mb_reg_s {
	uint16_t addr;
	uint8_t type;		/* mb_type_t */
	uint8_t format;		/* mb_format_t */
	uint8_t decimals;
	uint8_t flags;
	int64_t min, max;	/* raw (scaled) values, if MB_RANGE */
	const mb_tag_t *tags;	/* allowed values, if format == MB_TAG */
	int no_tags;		/* 0: no list in spec, accept any SMA tag */
	const char *name;
	const char *unit;
} mb_reg_t;

typedef struct mb_model_s {
	const char *name;
	const mb_reg_t *regs;	/* sorted by addr */
	size_t no_regs;
} mb_model_t;

extern const mb_model_t mb_model_sb15, mb_model_sb40, mb_model_si60;

/* returns NULL if addr is not a writable register of this model */
const mb_reg_t *mb_find_reg(const mb_model_t*, int addr);

/* number of 16 bit registers occupied by the type */
int mb_type_size(mb_type_t);

/* convert payload (NUL terminated, surrounding whitespace allowed) to
 * the raw value for reg, and put a canonical text representation of
 * the value in canon (used for the state topic); returns NULL on
 * success or an error message */
const char *mb_parse_value(const mb_reg_t *reg, const char *payload,
		int64_t *raw, char *canon, size_t canon_size);

/* the inverse of mb_encode(): the raw value and its canonical text
 * (as in mb_parse_value(), NaN for the 'no value' code) */
void mb_decode(const mb_reg_t *reg, const uint16_t *regs, int64_t *raw,
		char *canon, size_t canon_size);

/* big endian (high word first) as SMA wants it, returns the number of
 * registers written to regs (at most 4) */
int mb_encode(const mb_reg_t *reg, int64_t raw, uint16_t regs[4]);

/* several values for consecutive registers, written in one modbus
 * request; 30 U64 values are 120 registers, a write may have 123 */
#define MB_MAX_VALUES	30
#define MB_CANON_SIZE	64

typedef struct mb_values_s {
	int n;
	const mb_reg_t *regs[MB_MAX_VALUES];
	int64_t raw[MB_MAX_VALUES];
	char canon[MB_MAX_VALUES][MB_CANON_SIZE];
} mb_values_t;

/* payload has one or more values separated by whitespace or ';' (a ','
 * is a decimal separator); value i goes to the register at
 * first->addr + i*(size of the type), all those registers must be
 * writable and have the same type, format, decimals and unit as first;
 * returns NULL on success or an error message, written to errbuf */
const char *mb_parse_values(const mb_model_t *model, const mb_reg_t *first,
		const char *payload, mb_values_t *v, char *errbuf, size_t errsize);

/* encode all values, regs needs room for 4*MB_MAX_VALUES registers,
 * returns the number of registers */
int mb_encode_values(const mb_values_t*, uint16_t *regs);

/* the value that means 'not a number' for this type, written when the
 * payload is "NaN" */
int64_t mb_nan(mb_type_t);

#endif /* INCLUDE_DOMOCTOPUS_MODBUS_REGS_H */

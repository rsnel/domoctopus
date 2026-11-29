/* mbcmd.c - convert MQTT payloads to SMA modbus register values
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
#include <assert.h>
#include "modbus_regs.h"
#include "sma.h"

const mb_reg_t *mb_find_reg(const mb_model_t *m, int addr) {
	size_t lo = 0, hi = m->no_regs;

	while (lo < hi) {
		size_t mid = (lo + hi)/2;
		if (m->regs[mid].addr == addr) return &m->regs[mid];
		if (m->regs[mid].addr < addr) lo = mid + 1;
		else hi = mid;
	}

	return NULL;
}

int mb_type_size(mb_type_t t) {
	switch (t) {
		case MB_U16:
		case MB_S16:
			return 1;
		case MB_U32:
		case MB_S32:
			return 2;
		case MB_U64:
			return 4;
	}
	assert(0);
	return 0;
}

int64_t mb_nan(mb_type_t t) {
	switch (t) {
		case MB_U16: return 0xFFFF;
		case MB_S16: return -0x8000;
		case MB_U32: return 0xFFFFFFFFLL;
		case MB_S32: return -0x80000000LL;
		case MB_U64: return -1; // all bits set
	}
	assert(0);
	return 0;
}

/* valid values, excluding the NaN value of each type */
static void type_limits(mb_type_t t, int64_t *min, int64_t *max) {
	switch (t) {
		case MB_U16: *min = 0; *max = 0xFFFE; return;
		case MB_S16: *min = -0x7FFF; *max = 0x7FFF; return;
		case MB_U32: *min = 0; *max = 0xFFFFFFFELL; return;
		case MB_S32: *min = -0x7FFFFFFFLL; *max = 0x7FFFFFFFLL; return;
		case MB_U64: *min = 0; *max = INT64_MAX; return;
	}
	assert(0);
}

/* parse [+-]digits[(.|,)digits] exactly, with at most 'decimals'
 * digits after the decimal separator, *out is scaled by 10^decimals */
static const char *parse_decimal(const char *in, int decimals, int64_t *out) {
	int neg = 0, frac = -1, digits = 0;
	int64_t v = 0;

	if (*in == '-' || *in == '+') neg = *in++ == '-';

	for (; *in; in++) {
		if (*in == '.' || *in == ',') {
			if (frac != -1) return "more than one decimal separator";
			frac = 0;
			continue;
		}
		if (!isdigit((unsigned char)*in)) return "not a number";
		if (frac != -1 && ++frac > decimals) {
			if (*in != '0') return "too many decimals for this register";
			continue; // trailing zeroes are harmless
		}
		if (v > (INT64_MAX - 9)/10) return "number too large";
		v = 10*v + (*in - '0');
		digits++;
	}

	if (!digits) return "not a number";

	for (int i = frac == -1 ? 0 : frac; i < decimals; i++) {
		if (v > INT64_MAX/10) return "number too large";
		v *= 10;
	}

	*out = neg ? -v : v;

	return NULL;
}

static void format_decimal(char *out, size_t size, int64_t v, int decimals) {
	if (decimals == 0) {
		snprintf(out, size, "%lld", (long long)v);
		return;
	}

	int64_t scale = 1;
	for (int i = 0; i < decimals; i++) scale *= 10;

	snprintf(out, size, "%s%lld.%0*lld", v < 0 ? "-" : "",
			(long long)((v < 0 ? -v : v)/scale), decimals,
			(long long)((v < 0 ? -v : v)%scale));
}

/* <number>/<name>, as domoctopus shows tags elsewhere (sma_tag()),
 * the abbreviation of the register if SMA has no name for it */
static void tag_canon(const mb_reg_t *reg, uint32_t value, char *canon, size_t canon_size) {
	const char *name = sma_tag_name(value);

	for (int i = 0; i < reg->no_tags && !name; i++)
		if (reg->tags[i].value == value && *reg->tags[i].abbr)
			name = reg->tags[i].abbr;

	if (name) snprintf(canon, canon_size, "%u/%s", value, name);
	else snprintf(canon, canon_size, "%u", value);
}

static const char *parse_tag(const mb_reg_t *reg, const char *in,
		int64_t *raw, char *canon, size_t canon_size) {
	uint32_t value;
	const mb_tag_t *found = NULL;
	char *end;

	// abbreviation or text from the spec, case insensitive; first,
	// because some abbreviations start with a digit (1Phs, 230V_50Hz)
	for (int i = 0; i < reg->no_tags; i++) {
		const mb_tag_t *t = &reg->tags[i];
		if ((*t->abbr && !strcasecmp(t->abbr, in)) ||
				!strcasecmp(t->text, in)) {
			found = t;
			break;
		}
	}

	if (found) value = found->value;
	else if (isdigit((unsigned char)*in)) {
		unsigned long l = strtoul(in, &end, 10);
		if (l > 0xFFFFFFFFUL) return "unknown value for this register";
		value = l;
		// <number>/<name>, as it is shown and published, the name
		// must belong to the number
		if (*end == '/' && end[1]) {
			const char *name = sma_tag_name(value);
			int match = name && !strcasecmp(name, end + 1);
			for (int i = 0; i < reg->no_tags && !match; i++)
				if (reg->tags[i].value == value && ((*reg->tags[i].abbr &&
						!strcasecmp(reg->tags[i].abbr, end + 1)) ||
						!strcasecmp(reg->tags[i].text, end + 1))) match = 1;
			if (!match) return "the name after the / doesn't belong to the number";
		} else if (*end) return "unknown value for this register";
	} else if (!sma_tag_lookup(in, &value))
		return "unknown value for this register";

	if (reg->no_tags && !found) {
		for (int i = 0; i < reg->no_tags; i++)
			if (reg->tags[i].value == value) found = &reg->tags[i];
		if (!found) return "value not allowed for this register";
	}

	*raw = value;

	tag_canon(reg, value, canon, canon_size);

	return NULL;
}

static const char *parse_tm(const char *in, int64_t *raw, char *canon, size_t canon_size) {
	int h, m, s = 0, n;

	if (strchr(in, ':')) {
		if ((sscanf(in, "%2d:%2d%n", &h, &m, &n) != 2 || in[n]) &&
				(sscanf(in, "%2d:%2d:%2d%n", &h, &m, &s, &n) != 3 || in[n]))
			return "time must be HH:MM or HH:MM:SS";
		if (h > 23 || m > 59 || s > 59 || h < 0 || m < 0 || s < 0)
			return "invalid time of day";
		*raw = 3600*h + 60*m + s;
	} else {
		const char *err = parse_decimal(in, 0, raw);
		if (err) return err;
		if (*raw < 0 || *raw > 86399) return "seconds since midnight must be 0 to 86399";
	}

	snprintf(canon, canon_size, "%02d:%02d:%02d", (int)(*raw/3600),
			(int)(*raw/60%60), (int)(*raw%60));

	return NULL;
}

const char *mb_parse_value(const mb_reg_t *reg, const char *payload,
		int64_t *raw, char *canon, size_t canon_size) {
	char in[64];
	size_t len;
	const char *err;
	int64_t min, max;

	// strip surrounding whitespace (echo | mosquitto_pub -l, etc)
	while (isspace((unsigned char)*payload)) payload++;
	len = strlen(payload);
	while (len && isspace((unsigned char)payload[len - 1])) len--;
	if (len == 0) return "empty value";
	if (len >= sizeof(in)) return "value too long";
	memcpy(in, payload, len);
	in[len] = '\0';

	if (reg->format == MB_TAG)
		return parse_tag(reg, in, raw, canon, canon_size);

	if (!strcasecmp(in, "NaN")) {
		*raw = mb_nan(reg->type);
		snprintf(canon, canon_size, "NaN");
		return NULL;
	}

	if (reg->format == MB_TM) err = parse_tm(in, raw, canon, canon_size);
	else err = parse_decimal(in, reg->decimals, raw);

	if (err) return err;

	type_limits(reg->type, &min, &max);
	if (*raw < min || *raw > max) return "value out of range for the data type";

	if (reg->flags&MB_RANGE && (*raw < reg->min || *raw > reg->max))
		return "value outside the range given in the SMA documentation";

	if (reg->format == MB_FIX)
		format_decimal(canon, canon_size, *raw, reg->decimals);

	return NULL;
}

void mb_decode(const mb_reg_t *reg, const uint16_t *regs, int64_t *raw,
		char *canon, size_t canon_size) {
	int n = mb_type_size(reg->type);
	uint64_t u = 0;

	for (int i = 0; i < n; i++) u = u<<16 | regs[i];

	switch (reg->type) {
		case MB_S16: *raw = (int16_t)u; break;
		case MB_S32: *raw = (int32_t)u; break;
		default: *raw = (int64_t)u; break;
	}

	if (*raw == mb_nan(reg->type)) snprintf(canon, canon_size, "NaN");
	else if (reg->format == MB_TAG) tag_canon(reg, *raw, canon, canon_size);
	else if (reg->format == MB_TM) snprintf(canon, canon_size, "%02d:%02d:%02d",
			(int)(*raw/3600), (int)(*raw/60%60), (int)(*raw%60));
	else format_decimal(canon, canon_size, *raw, reg->decimals);
}

int mb_encode(const mb_reg_t *reg, int64_t raw, uint16_t regs[4]) {
	uint64_t u = (uint64_t)raw;
	int n = mb_type_size(reg->type);

	for (int i = 0; i < n; i++)
		regs[i] = u>>(16*(n - 1 - i));

	return n;
}

const char *mb_parse_values(const mb_model_t *model, const mb_reg_t *first,
		const char *payload, mb_values_t *v, char *errbuf, size_t errsize) {
	int size = mb_type_size(first->type);
	const char *p = payload, *err;

	v->n = 0;

	while (1) {
		char token[64];
		size_t len;
		const mb_reg_t *reg;

		while (isspace((unsigned char)*p) || *p == ';') p++;
		if (!*p) break;

		len = strcspn(p, " \t\r\n;");
		if (len >= sizeof(token)) {
			snprintf(errbuf, errsize, "value %d too long", v->n + 1);
			return errbuf;
		}
		memcpy(token, p, len);
		token[len] = '\0';
		p += len;

		if (v->n == MB_MAX_VALUES) {
			snprintf(errbuf, errsize, "more than %d values", MB_MAX_VALUES);
			return errbuf;
		}

		int addr = first->addr + v->n*size;
		if (!(reg = mb_find_reg(model, addr)) || reg->flags&MB_RO) {
			if (v->n == 0) snprintf(errbuf, errsize, "register %d is read only "
					"(read it with \"?\")", addr);
			else snprintf(errbuf, errsize, "value %d would go to register %d, "
					"which is not writable", v->n + 1, addr);
			return errbuf;
		}

		// a list must not spill over into registers that mean
		// something else, like W setpoints into VAr setpoints
		if (reg->type != first->type || reg->format != first->format ||
				reg->decimals != first->decimals ||
				strcmp(reg->unit, first->unit)) {
			snprintf(errbuf, errsize, "value %d would go to register %d "
					"(%s), which is not of the same form as register %d",
					v->n + 1, addr, reg->name, first->addr);
			return errbuf;
		}

		if ((err = mb_parse_value(reg, token, &v->raw[v->n],
						v->canon[v->n], MB_CANON_SIZE))) {
			// "0,100,200" looks like a list, but ',' is a decimal separator
			const char *hint = strchr(token, ',') && strchr(token, ',') != strrchr(token, ',') ?
				" (separate values with spaces or ';')" : "";
			if (v->n == 0 && !*p) snprintf(errbuf, errsize, "%s%s", err, hint);
			else snprintf(errbuf, errsize, "value %d (\"%s\", register %d): %s%s",
					v->n + 1, token, addr, err, hint);
			return errbuf;
		}

		v->regs[v->n++] = reg;
	}

	if (v->n == 0) {
		snprintf(errbuf, errsize, "empty value");
		return errbuf;
	}

	return NULL;
}

int mb_encode_values(const mb_values_t *v, uint16_t *regs) {
	int n = 0;

	for (int i = 0; i < v->n; i++)
		n += mb_encode(v->regs[i], v->raw[i], regs + n);

	return n;
}

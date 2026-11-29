/* test_mbcmd.c - unit tests for mbcmd.c and modbus_regs.c, run with: make check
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
#include "verbose.h"
#include "codec.h"
#include "modbus_regs.h"

static int failures = 0, checks = 0;

#define CHECK(cond, ...) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
		fprintf(stderr, __VA_ARGS__); \
		fprintf(stderr, "\n"); \
	} \
} while (0)

/* parse payload for model/addr, compare raw value, canonical text and
 * the register words that go on the wire */
static void ok(const mb_model_t *m, int addr, const char *payload,
		int64_t want_raw, const char *want_canon, int n, uint16_t w0,
		uint16_t w1) {
	const mb_reg_t *r = mb_find_reg(m, addr);
	int64_t raw;
	char canon[MB_CANON_SIZE];
	uint16_t regs[4];

	CHECK(r != NULL, "%s %d not found", m->name, addr);
	if (!r) return;

	const char *err = mb_parse_value(r, payload, &raw, canon, sizeof(canon));
	CHECK(err == NULL, "%s %d \"%s\": %s", m->name, addr, payload, err);
	if (err) return;

	CHECK(raw == want_raw, "%s %d \"%s\": raw %lld", m->name, addr, payload, (long long)raw);
	CHECK(!strcmp(canon, want_canon), "%s %d \"%s\": canon %s", m->name, addr, payload, canon);
	CHECK(mb_encode(r, raw, regs) == n, "%s %d size", m->name, addr);
	CHECK(regs[0] == w0, "%s %d \"%s\": regs[0]=0x%04x", m->name, addr, payload, regs[0]);
	if (n > 1) CHECK(regs[1] == w1, "%s %d \"%s\": regs[1]=0x%04x", m->name, addr, payload, regs[1]);

	// reading it back ("?") gives the same raw value and text
	int64_t back;
	char canon2[MB_CANON_SIZE];
	mb_decode(r, regs, &back, canon2, sizeof(canon2));
	CHECK(back == raw && !strcmp(canon2, canon), "%s %d \"%s\": decoded %lld %s",
			m->name, addr, payload, (long long)back, canon2);
}

static void bad(const mb_model_t *m, int addr, const char *payload) {
	const mb_reg_t *r = mb_find_reg(m, addr);
	int64_t raw;
	char canon[MB_CANON_SIZE];

	CHECK(r != NULL, "%s %d not found", m->name, addr);
	if (!r) return;
	CHECK(mb_parse_value(r, payload, &raw, canon, sizeof(canon)) != NULL,
			"%s %d \"%s\" accepted as %lld", m->name, addr, payload, (long long)raw);
}

static void test_examples(void) {
	// mbpoll -B -0 -r 40151 -t 4:int 802 writes 0x0000 0x0322
	ok(&mb_model_si60, 40151, "Act", 802, "802/Active", 2, 0x0000, 0x0322);
	ok(&mb_model_si60, 40151, "802", 802, "802/Active", 2, 0x0000, 0x0322);
	ok(&mb_model_si60, 40151, "active\n", 802, "802/Active", 2, 0x0000, 0x0322);
	ok(&mb_model_si60, 40151, "Ina", 803, "803/InActive", 2, 0x0000, 0x0323);
	bad(&mb_model_si60, 40151, "Stop");
	bad(&mb_model_si60, 40151, "804");
	bad(&mb_model_si60, 40151, "NaN");

	// mbpoll -B -0 -r 40149 -t 4:int -- 13800 writes 0x0000 0x35e8
	ok(&mb_model_si60, 40149, "13800", 13800, "13800", 2, 0x0000, 0x35E8);
	ok(&mb_model_si60, 40149, " 13800.0 ", 13800, "13800", 2, 0x0000, 0x35E8);
	ok(&mb_model_si60, 40149, "-5000", -5000, "-5000", 2, 0xFFFF, 0xEC78);
	ok(&mb_model_si60, 40149, "NaN", -0x80000000LL, "NaN", 2, 0x8000, 0x0000);
	bad(&mb_model_si60, 40149, "13800.5");
	bad(&mb_model_si60, 40149, "13k");
	bad(&mb_model_si60, 40149, "");
	bad(&mb_model_si60, 40149, "3000000000");

	ok(&mb_model_si60, 40236, "BatChaMod", 2289, "2289/BatChaMod", 2, 0x0000, 0x08F1);
	ok(&mb_model_si60, 40795, "2500", 2500, "2500", 2, 0x0000, 0x09C4);
	bad(&mb_model_si60, 40795, "-1");

	// FIX2 S16: percent with two decimals
	ok(&mb_model_sb40, 41255, "50.5", 5050, "50.50", 1, 0x13BA, 0);
	ok(&mb_model_sb40, 41255, "-1,25", -125, "-1.25", 1, 0xFF83, 0);
	bad(&mb_model_sb40, 41255, "1.234");

	// range from the documentation (0 W to 6000 W)
	ok(&mb_model_sb40, 40212, "6000", 6000, "6000", 2, 0x0000, 0x1770);
	bad(&mb_model_sb40, 40212, "6001");
	ok(&mb_model_sb15, 40212, "2500", 2500, "2500", 2, 0x0000, 0x09C4);
	bad(&mb_model_sb15, 40212, "2501");

	// no value list in the si60 spec: names from sma.c are accepted
	ok(&mb_model_si60, 40018, "Stop", 381, "381/Stop", 2, 0x0000, 0x017D);
	ok(&mb_model_si60, 40018, "1467", 1467, "1467/Start", 2, 0x0000, 0x05BB);
	bad(&mb_model_si60, 40018, "NoSuchTag");
	// as published on the state topic: <number>/<name>
	ok(&mb_model_si60, 40151, "802/Active", 802, "802/Active", 2, 0x0000, 0x0322);
	ok(&mb_model_si60, 40151, "802/act", 802, "802/Active", 2, 0x0000, 0x0322);
	ok(&mb_model_si60, 40018, "381/Stop", 381, "381/Stop", 2, 0x0000, 0x017D);
	bad(&mb_model_si60, 40151, "802/InActive");
	bad(&mb_model_si60, 40151, "802x");
	ok(&mb_model_si60, 40236, "2289/BatChaMod", 2289, "2289/BatChaMod", 2, 0x0000, 0x08F1);
	// but the sb40 has a list, and there "Str" is the abbreviation
	ok(&mb_model_sb40, 40018, "Str", 1467, "1467/Start", 2, 0x0000, 0x05BB);

	// time of day
	ok(&mb_model_si60, 40541, "06:30", 23400, "06:30:00", 2, 0x0000, 0x5B68);
	ok(&mb_model_si60, 40541, "23:59:59", 86399, "23:59:59", 2, 0x0001, 0x517F);
	ok(&mb_model_si60, 40541, "60", 60, "00:01:00", 2, 0x0000, 0x003C);
	bad(&mb_model_si60, 40541, "24:00");
	bad(&mb_model_si60, 40541, "86400");

	// TEMP is FIX1
	ok(&mb_model_si60, 40033, "45.5", 455, "45.5", 2, 0x0000, 0x01C7);

	// read only registers are in the table (to read them), but not
	// writable; unknown registers are not in the table
	const mb_reg_t *ro = mb_find_reg(&mb_model_si60, 30057);
	CHECK(ro && ro->flags&MB_RO, "serial number is in the table, read only");
	ro = mb_find_reg(&mb_model_si60, 40783);
	CHECK(ro && ro->flags&MB_RO && ro->type == MB_U32, "serial number of slave 1");
	{
		mb_values_t v;
		char err[160];
		CHECK(mb_parse_values(&mb_model_si60, ro, "1", &v, err, sizeof(err)) &&
				strstr(err, "read only"), "writing a read only register refused");
	}
	CHECK(mb_find_reg(&mb_model_si60, 40150) == NULL, "middle of 40149");
}

static void test_tables(const mb_model_t *m) {
	for (size_t i = 0; i < m->no_regs; i++) {
		const mb_reg_t *r = &m->regs[i];
		CHECK(i == 0 || r->addr > m->regs[i-1].addr, "%s not sorted at %d", m->name, r->addr);
		CHECK(mb_find_reg(m, r->addr) == r, "%s %d not found", m->name, r->addr);
		CHECK(r->format != MB_TAG || r->type == MB_U32, "%s %d tag not U32", m->name, r->addr);
		CHECK(!(r->flags&MB_RANGE) || r->min <= r->max, "%s %d range", m->name, r->addr);
		CHECK(r->decimals <= 4, "%s %d decimals", m->name, r->addr);
		for (int j = 0; j < r->no_tags; j++) {
			// every tag must be accepted by number and by abbreviation
			char num[16], canon[MB_CANON_SIZE];
			int64_t raw;
			snprintf(num, sizeof(num), "%u", r->tags[j].value);
			CHECK(!mb_parse_value(r, num, &raw, canon, sizeof(canon)) && raw == r->tags[j].value,
					"%s %d tag %s", m->name, r->addr, num);
			if (*r->tags[j].abbr)
				CHECK(!mb_parse_value(r, r->tags[j].abbr, &raw, canon, sizeof(canon)),
						"%s %d tag %s", m->name, r->addr, r->tags[j].abbr);
		}
	}
	size_t ro = 0;
	for (size_t i = 0; i < m->no_regs; i++) if (m->regs[i].flags&MB_RO) ro++;
	printf("%s: %zu registers, %zu writable\n", m->name, m->no_regs, m->no_regs - ro);
}

static void test_lists(void) {
	const mb_reg_t *r = mb_find_reg(&mb_model_si60, 41175);
	mb_values_t v;
	uint16_t regs[4*MB_MAX_VALUES];
	char err[160];
	const char *e;

	// per phase active power setpoints, one write of 6 registers
	e = mb_parse_values(&mb_model_si60, r, "0 100 200", &v, err, sizeof(err));
	CHECK(e == NULL, "%s", e);
	CHECK(v.n == 3 && v.regs[1]->addr == 41177 && v.regs[2]->addr == 41179, "n=%d", v.n);
	CHECK(!strcmp(v.canon[0], "0") && !strcmp(v.canon[2], "200"), "%s", v.canon[2]);
	CHECK(mb_encode_values(&v, regs) == 6, "six registers");
	CHECK(regs[0] == 0 && regs[1] == 0 && regs[2] == 0 && regs[3] == 100 &&
			regs[4] == 0 && regs[5] == 200, "%04x %04x %04x %04x %04x %04x",
			regs[0], regs[1], regs[2], regs[3], regs[4], regs[5]);

	e = mb_parse_values(&mb_model_si60, r, " -1000;0 ;\t1000\n", &v, err, sizeof(err));
	CHECK(e == NULL && v.n == 3 && v.raw[0] == -1000 && v.raw[2] == 1000, "%s", e);
	CHECK(mb_encode_values(&v, regs) == 6 && regs[0] == 0xFFFF && regs[1] == 0xFC18, "-1000");

	// a single value is a list of one
	e = mb_parse_values(&mb_model_si60, r, "500", &v, err, sizeof(err));
	CHECK(e == NULL && v.n == 1 && v.raw[0] == 500, "%s", e);

	// the fourth would be the VAr setpoint of phase A: refused
	e = mb_parse_values(&mb_model_si60, r, "0 100 200 300", &v, err, sizeof(err));
	CHECK(e && strstr(e, "41181"), "%s", e ? e : "accepted");

	// a bad value anywhere refuses everything
	e = mb_parse_values(&mb_model_si60, r, "0 abc 200", &v, err, sizeof(err));
	CHECK(e && strstr(e, "value 2"), "%s", e ? e : "accepted");

	// commas are decimal separators, give a hint
	e = mb_parse_values(&mb_model_si60, r, "0,100,200", &v, err, sizeof(err));
	CHECK(e && strstr(e, "spaces"), "%s", e ? e : "accepted");

	e = mb_parse_values(&mb_model_si60, r, " ; ", &v, err, sizeof(err));
	CHECK(e != NULL, "empty accepted");

	// a list of decimals: FIX2 with decimal commas still works
	r = mb_find_reg(&mb_model_sb40, 41255);
	e = mb_parse_values(&mb_model_sb40, r, "50,5", &v, err, sizeof(err));
	CHECK(e == NULL && v.n == 1 && v.raw[0] == 5050, "%s", e);

	// battery control: setpoint (S32, + discharging) and Act are of a
	// different form, so they are two writes
	r = mb_find_reg(&mb_model_si60, 40149);
	e = mb_parse_values(&mb_model_si60, r, "-500", &v, err, sizeof(err));
	CHECK(e == NULL && v.n == 1 && v.raw[0] == -500, "%s", e);
	e = mb_parse_values(&mb_model_si60, r, "-500 Act", &v, err, sizeof(err));
	CHECK(e != NULL, "accepted");
	r = mb_find_reg(&mb_model_si60, 40805);
	e = mb_parse_values(&mb_model_si60, r, "On", &v, err, sizeof(err));
	CHECK(e == NULL && v.n == 1 && v.raw[0] == 308, "%s", e);

	// tags in a list: 40151 is followed by nothing writable of that form
	r = mb_find_reg(&mb_model_si60, 40151);
	e = mb_parse_values(&mb_model_si60, r, "Act Act", &v, err, sizeof(err));
	CHECK(e != NULL, "accepted");
}

int main(int argc, char *argv[]) {
	verbose_init(argv[0]);

	test_examples();
	test_lists();
	test_tables(&mb_model_sb15);
	test_tables(&mb_model_sb40);
	test_tables(&mb_model_si60);

	printf("%d checks, %d failures\n", checks, failures);

	return failures?EXIT_FAILURE:EXIT_SUCCESS;
}

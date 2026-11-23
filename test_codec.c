/* test_codec.c - unit tests for codec.c, run with: make check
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
#include <errno.h>
#include <time.h>
#include "verbose.h"
#include "codec.h"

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

static void test_fletcher16(void) {
	CHECK(fletcher16_calc((const uint8_t*)"abcde", 5) == 0xC8F0, "abcde");
	CHECK(fletcher16_calc((const uint8_t*)"abcdef", 6) == 0x2057, "abcdef");
	CHECK(fletcher16_calc(NULL, 0) == 0, "empty");
}

/* simulate arduino link: payload -> +checksum -> COBS -> (wire) ->
 * decode as arduino_in() does it */
static int roundtrip(const unsigned char *payload, size_t len) {
	unsigned char buf[len + 3];
	uint16_t sum;

	memcpy(buf, payload, len);
	sum = fletcher16_calc(buf, len);
	memcpy(buf + len, &sum, 2);
	inplace_COBS_encode(buf, len + 2);

	for (size_t i = 0; i < len + 3; i++)
		if (buf[i] == 0) return -1; // no delimiters allowed on the wire

	if (inplace_COBS_decode(buf, len + 3)) return -2;
	if (!fletcher16_check(buf, len)) return -3;
	if (memcmp(buf, payload, len)) return -4;

	return 0;
}

static void test_cobs(void) {
	unsigned char p[250];

	CHECK(roundtrip((const unsigned char*)"", 0) == 0, "empty (RESET)");
	CHECK(roundtrip((const unsigned char*)"\xAA", 1) == 0, "PING");
	CHECK(roundtrip((const unsigned char*)"\xAA\x02\x00\x00\xff", 5) == 0, "zeros");
	CHECK(roundtrip((const unsigned char*)"\x00\x00\x00", 3) == 0, "only zeros");

	srand(42);
	for (int n = 0; n < 2000; n++) {
		size_t len = rand()%sizeof(p);
		for (size_t i = 0; i < len; i++) p[i] = (rand()%4 == 0)?0:rand();
		int ret = roundtrip(p, len);
		CHECK(ret == 0, "random packet %d of len %zu: %d", n, len, ret);
		if (ret) break;
	}

	unsigned char bad1[] = { 0x05, 0x01, 0x02 };
	CHECK(inplace_COBS_decode(bad1, sizeof(bad1)) == -1, "run too long");
	unsigned char bad2[] = { 0x00, 0x01, 0x02 };
	CHECK(inplace_COBS_decode(bad2, sizeof(bad2)) == -1, "run of zero");
	unsigned char bad3[] = { 0x03, 0x00, 0x02 };
	CHECK(inplace_COBS_decode(bad3, sizeof(bad3)) == -1, "embedded zero");
}

static void test_crc16(void) {
	// CRC-16/ARC check value
	CHECK(calc_crc16("123456789", 9) == 0xBB3D, "0x%04x", calc_crc16("123456789", 9));
}

static void test_read_uint(void) {
	uint16_t u16;
	uint32_t u32;
	uint64_t u64;
	const unsigned char a[] = { 0xFF, 0xFE, 0xFD, 0xFC };
	const unsigned char b[] = { 0x00, 0x00, 0x00, 0x04, 0x80, 0x00, 0x00, 0x01 };
	const unsigned char c[] = { 0x81, 0x02, 0x03, 0x04, 0xF5, 0x06, 0x07, 0x08 };

	read_uint16(&u16, a);
	CHECK(u16 == 0xFFFE, "0x%04x", u16);
	read_uint32(&u32, a);
	CHECK(u32 == 0xFFFEFDFC, "0x%08x", u32);
	read_uint64(&u64, b);
	CHECK(u64 == 0x0000000480000001ULL, "0x%016llx", (unsigned long long)u64);
	read_uint64(&u64, c);
	CHECK(u64 == 0x81020304F5060708ULL, "0x%016llx", (unsigned long long)u64);
}

static void test_p1(void) {
	char id[18];
	time_t t;
	double d;

	CHECK(p1_parse_id(id, "4530303531303030303030303030303031", 34) == 0, "id ok");
	CHECK(!strcmp(id, "E0051000000000001"), "%s", id);
	CHECK(p1_parse_id(id, "45303035313030303030303030303030", 32) == -1, "id short");
	CHECK(p1_parse_id(id, "453030353130303030303030303030G031", 34) == -1, "id hex");
	CHECK(p1_parse_id(id, "0130303531303034343038303335363138", 34) == -1, "id unprintable");

	CHECK(p1_parse_time(&t, "240630144919S", 13) == 0 && t == 1719751759, "summer %ld", (long)t);
	CHECK(p1_parse_time(&t, "240122164056W", 13) == 0 && t == 1705938056, "winter %ld", (long)t);
	CHECK(p1_parse_time(&t, "240122164056X", 13) == -1, "bad DST flag");
	CHECK(p1_parse_time(&t, "2401221640", 10) == -1, "bad length");

	CHECK(p1_parse_num(&d, "005333.144", 10) == 0 && d == 5333.144, "%f", d);
	CHECK(p1_parse_num(&d, "2439", 4) == 0 && d == 2439, "%f", d);
	CHECK(p1_parse_num(&d, "0", 1) == 0 && d == 0, "zero");
	CHECK(p1_parse_num(&d, "abc", 3) == -1, "garbage");
	CHECK(p1_parse_num(&d, "1.5x", 4) == -1, "trailing garbage");
	errno = ERANGE;
	CHECK(p1_parse_num(&d, "233.4", 5) == 0 && d == 233.4, "stale errno");
}

int main(int argc, char *argv[]) {
	verbose_init(argv[0]);
	// expected WARNING()s are printed on stderr, that is fine

	// P1 timestamps are local Dutch time, main() does the same
	setenv("TZ", "/usr/share/zoneinfo/Europe/Amsterdam", 1);
	tzset();

	test_fletcher16();
	test_cobs();
	test_crc16();
	test_read_uint();
	test_p1();

	printf("%d checks, %d failures\n", checks, failures);

	return failures?EXIT_FAILURE:EXIT_SUCCESS;
}

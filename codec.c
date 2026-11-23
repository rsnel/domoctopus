/* codec.c - pure encode/decode helpers (no I/O, unit testable)
 *
 * Copyright (C) 2021-2026  Rik Snel <rik@snel.it>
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
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <time.h>
#include <assert.h>
#include "verbose.h"
#include "codec.h"

uint16_t fletcher16_calc(const uint8_t *buf, size_t len) {
	uint16_t sum1 = 0, sum2 = 0;
	assert((len > 0 && buf != NULL) || len == 0);

	for (size_t i = 0; i < len; i++) {
		sum1 = (sum1 + buf[i])%255;
		sum2 = (sum2 + sum1)%255;
	}

	return (sum2<<8)|sum1;
}

int fletcher16_check(const uint8_t *buf, size_t len) {
	uint16_t sum;

	// memcpy, because buf + len is not necessarily aligned
	memcpy(&sum, buf + len, sizeof(sum));

	return sum == fletcher16_calc(buf, len);
}

// len <= 253 because we use the simplified algorithm (251 bytes + 2bytes
// checksum should be long enough for our purposes)
// buf must be 1 byte longer than the message it contains
// to accommodate one byte for COBS encoding
void inplace_COBS_encode(unsigned char *buf, size_t len) {
	unsigned char ctr = 1;
	assert(len <= 253);

	// we go through the buffer from back to front
	while (len--) {
		unsigned char next = buf[len];
		if (buf[len] == 0x00) {
			next = ctr;
			ctr = 0;
		}
		ctr++;
		buf[len+1] = next;
	}
	buf[0] = ctr;
}

// len is the length BEFORE decoding
int inplace_COBS_decode(unsigned char *buf, size_t len) {
	unsigned char run;

	while (len) {
		run = *buf;
		// a run of 0 is impossible, it would loop forever
		if (run == 0 || run > len) return -1; // framing error
		len -= run;
		while (--run > 0) {
			*buf = *(buf+1);
			// a corrupt packet must not kill the daemon
			if (*buf == 0) return -1;
			buf++;
		}
		*(buf++) = 0;
	}

	return 0; //ok
}

uint16_t calc_crc16(const void* in, size_t size_in) {
	const uint8_t *buf = in;
	uint16_t crc = 0;
	for (size_t j = 0; j < size_in; j++) {
		uint8_t b = buf[j];
		for (int i = 0; i < 8; i++) {
			crc = ((b^((uint8_t)crc))&1)?((crc>>1)^0xA001):(crc>>1);
			b >>= 1;
		}
	}

	return crc;
}

void read_uint16(void *out, const void *ptr) {
	const uint8_t *buf = ptr;
	*((uint16_t*)out) = ((uint16_t)buf[0]<<8) | buf[1];
}

void read_uint32(void *out, const void *ptr) {
	const uint8_t *buf = ptr;
	*((uint32_t*)out) = ((uint32_t)buf[0]<<24) | ((uint32_t)buf[1]<<16) |
		((uint32_t)buf[2]<<8) | buf[3];
}

// the original version did (buf[4]<<24) in int arithmetic, which
// sign extends if bit 7 of buf[4] is set, the result was then
// 2^32 too small (for the energy counters: 1193 kWh)
void read_uint64(void *out, const void *ptr) {
	const uint8_t *buf = ptr;
	*((uint64_t*)out) = ((uint64_t)buf[0]<<56) | ((uint64_t)buf[1]<<48) |
		((uint64_t)buf[2]<<40) | ((uint64_t)buf[3]<<32) |
		((uint64_t)buf[4]<<24) | ((uint64_t)buf[5]<<16) |
		((uint64_t)buf[6]<<8) | buf[7];
}

static int parse_dec_char(int *out, char in) {
	if (in >= '0' && in <= '9') {
		*out = in - '0';
	} else {
		WARNING("impossible decimal digit %c, sbould be 0-9", in);
		return -1;
	}

	return 0;
}

static int parse_hex_char(int *out, char in) {
	if (in >= '0' && in <= '9') {
		*out = in - '0';
	} else if (in >= 'A' && in <= 'F') {
		*out = in - 'A' + 10;
	} else if (in >= 'a' && in <= 'f') {
		*out = in - 'a' + 10;
	} else {
		WARNING("impossible hex digit %c, sbould be 0-9, A-F or a-f", in);
		return -1;
	}

	return 0;
}

// out must have room for 18 characters
int p1_parse_id(void *o, const char *in, size_t in_size) {
	char *out = o;
	if (in[in_size] != 0) BUG("last character of null terminated string must be 0");
	if (in_size != 34) {
		WARNING("unexpected in_size of %zu, should be 34", in_size);
		return -1;
	}
	size_t i;
	for (i = 0; i < in_size/2; i++) {
		int high, low;
		if (parse_hex_char(&high, in[i<<1])) return -1;
		if (parse_hex_char(&low, in[(i<<1)+1])) return -1;
		out[i] = (high<<4) + low;
		if (!isprint((unsigned char)out[i])) {
			WARNING("unprintable character code=%02x in meter ID",
					(unsigned char)out[i]);
			return -1;
		}
	}

	out[i] = '\0';

	return 0;
}

// format YYMMDDhhmmssX, X=S (summer, DST) or W (winter)
int p1_parse_time(void *o, const char *in, size_t in_size) {
	struct tm tm = { };
	time_t *t = o;
	int high, low;
	if (in_size != 13) {
		WARNING("unexpected length of P1 time %zu, expected length 13", in_size);
		return -1;
	}

	if (parse_dec_char(&high, *in++)) return -1;
	if (parse_dec_char(&low, *in++)) return -1;
	tm.tm_year = 100 + high*10 + low;

	if (parse_dec_char(&high, *in++)) return -1;
	if (parse_dec_char(&low, *in++)) return -1;
	tm.tm_mon = high*10 + low - 1;

	if (parse_dec_char(&high, *in++)) return -1;
	if (parse_dec_char(&low, *in++)) return -1;
	tm.tm_mday = high*10 + low;

	if (parse_dec_char(&high, *in++)) return -1;
	if (parse_dec_char(&low, *in++)) return -1;
	tm.tm_hour = high*10 + low;

	if (parse_dec_char(&high, *in++)) return -1;
	if (parse_dec_char(&low, *in++)) return -1;
	tm.tm_min = high*10 + low;

	if (parse_dec_char(&high, *in++)) return -1;
	if (parse_dec_char(&low, *in++)) return -1;
	tm.tm_sec = high*10 + low;

	if (*in == 'S') {
		tm.tm_isdst = 1;
	} else if (*in == 'W') {
		tm.tm_isdst = 0;
	} else {
		WARNING("time field of P1 meter should end with S or W");
		return -1;
	}

	if ((*t = mktime(&tm)) == (time_t)-1) {
		WARNING("error converting P1 time");
		return -1;
	}

	return 0;
}

int p1_parse_num(void *o, const char *in, size_t in_size) {
	double *d = o;
	char *endptr;
	if (in[in_size] != 0) BUG("last character of null terminated string must be 0");

	// strtod does not reset errno on success, so a stale ERANGE
	// from somewhere else would make us reject a valid number
	errno = 0;
	*d = strtod(in, &endptr);
	if (endptr == in) {
		WARNING("no conversion occured, invalid input data");
		return -1;
	}
	if (errno == ERANGE) {
		WARNING("underflow or overflow while converting input to double");
		return -1;
	}

	if (*endptr) {
		WARNING("contents of endptr expected to be 0 after conversion to double");
		return -1;
	}

	return 0;
}

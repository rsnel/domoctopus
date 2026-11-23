/* codec.h - pure encode/decode helpers (no I/O, unit testable)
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
#ifndef INCLUDE_DOMOCTOPUS_CODEC_H
#define INCLUDE_DOMOCTOPUS_CODEC_H 1

#include <stdint.h>
#include <stddef.h>

#define ARRAY_SIZE(a) (sizeof(a)/sizeof(*(a)))

/* arduino link: fletcher16 checksum + COBS framing */
uint16_t fletcher16_calc(const uint8_t*, size_t);

/* checks the (host order) checksum stored right after buf[len-1] */
int fletcher16_check(const uint8_t*, size_t);

/* buf must have room for len + 1 bytes, len <= 253 */
void inplace_COBS_encode(unsigned char*, size_t);

/* len is the length BEFORE decoding, returns 0 on success, -1 on
 * framing error */
int inplace_COBS_decode(unsigned char*, size_t);

/* P1 (DSMR) telegram checksum, CRC16/ARC */
uint16_t calc_crc16(const void*, size_t);

/* big endian readers for SMA speedwire data */
void read_uint16(void*, const void*);
void read_uint32(void*, const void*);
void read_uint64(void*, const void*);

/* P1 field parsers, the input must be NUL terminated at in[in_size],
 * they return 0 on success and -1 on failure */
int p1_parse_id(void*, const char*, size_t);
int p1_parse_time(void*, const char*, size_t);
int p1_parse_num(void*, const char*, size_t);

#endif /* INCLUDE_DOMOCTOPUS_CODEC_H */

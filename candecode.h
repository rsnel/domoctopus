/* candecode.h - what we know about the frames on the cluster bus
 *
 * Copyright (C) 2026 Rik Snel <rik@snel.it>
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
#ifndef INCLUDE_CANDECODE_H
#define INCLUDE_CANDECODE_H 1

#include <stdint.h>
#include <stddef.h>

typedef struct frame_s {
	uint32_t id;
	int extended, rtr;
	int dlc;
	uint8_t data[8];
} frame_t;

#define CAN_EVENT	0x01	/* print every frame, also without change (SDO) */
#define CAN_TEXT	0x02	/* text in chunks, print whole lines */

typedef struct can_info_s {
	char sender[8];		/* MSTR, SLV1, BMS, ... a ? when guessed */
	char name[32];		/* short description, "": unknown */
	int flags;
} can_info_t;

/* what we know about this id (always returns something) */
void can_info(const frame_t *f, can_info_t *info);

/* decoded data, "" if nothing is known */
const char *can_decode(const frame_t *f, char *buf, size_t size);

/* the short text of an event code from the operating manual, NULL if
 * unknown */
const char *can_event_text(unsigned code);

#endif /* INCLUDE_CANDECODE_H */

/* beamer.h - a Hitachi projector (PJ-TX100) over RS-232C: the commands of
 * its manual, their CRC, the replies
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
#ifndef INCLUDE_DOMOCTOPUS_BEAMER_H
#define INCLUDE_DOMOCTOPUS_BEAMER_H 1

#include <stddef.h>
#include <stdint.h>

/* a command: header BE EF 03 06 00, CRC (2 bytes, as printed in the
 * manual), action, 00, type (2 bytes), setting code (2 bytes, low first) */
#define BM_PACKET	13

/* actions */
#define BM_SET		1
#define BM_GET		2
#define BM_INC		4
#define BM_DEC		5
#define BM_EXEC		6

/* kinds of control */
enum { BM_POWER, BM_SELECT, BM_VALUE, BM_SENSOR, BM_BUTTON };

typedef struct bm_option_s {
	const char *name;
	uint16_t code;
	int get_only;			/* reported, can't be set (e.g. Custom) */
} bm_option_t;

typedef struct bm_control_s {
	const char *id;			/* topic, unique_id: snake_case */
	const char *name;		/* in HA */
	uint8_t type[2];		/* as printed */
	int kind;
	const bm_option_t *options;	/* BM_SELECT, BM_SENSOR with names; ends with name NULL */
	int is_unsigned;		/* BM_VALUE, BM_SENSOR: the 2 bytes unsigned (else signed) */
	const char *unit;		/* BM_SENSOR, BM_VALUE */
	int action;			/* BM_BUTTON: BM_EXEC or BM_SET */
	uint16_t code;			/* BM_BUTTON with BM_SET: the setting code */
	int config;			/* in HA: entity_category config (picture settings etc.) */
} bm_control_t;

extern const bm_control_t bm_controls[];
extern const int bm_ncontrols;

/* the CRC of the command data (6 bytes), the high byte first as printed */
uint16_t bm_crc(const uint8_t data[6]);

/* the 13 bytes of a command */
void bm_packet(uint8_t out[BM_PACKET], int action, const uint8_t type[2], uint16_t code);

/* a reply in buf (n bytes, test output in front skipped): */
enum {
	BM_MORE = 0,		/* not complete yet */
	BM_ACK,			/* 06: done */
	BM_NAK,			/* 15: not understood, send again */
	BM_FAIL,		/* 1C + 2 bytes: can't execute (*value: its code) */
	BM_DATA,		/* 1D + 2 bytes: *value (low first, unsigned) */
};
/* the kind of reply, *used the bytes up to its end */
int bm_reply(const uint8_t *buf, int n, int *used, unsigned *value);

/* the control by id, the option by name (case ignored) or code */
const bm_control_t *bm_control(const char *id);
const bm_option_t *bm_option_by_name(const bm_control_t *c, const char *name);
const bm_option_t *bm_option_by_code(const bm_control_t *c, unsigned code);

/* a command in words: "Get Brightness", "Set Input S-VIDEO", "Execute
 * Brightness reset", else its bytes ("action 02, type 12 34, code 0000") */
const char *bm_describe(char *buf, size_t size, int action, const uint8_t type[2], unsigned code);

/* the value of a Get of c (signed unless is_unsigned) */
int bm_value(const bm_control_t *c, unsigned raw);

/* the power states of a Get of Power */
#define BM_POWER_OFF	0	/* standby */
#define BM_POWER_ON	1
#define BM_POWER_COOL	2	/* cooling down */

#endif /* INCLUDE_DOMOCTOPUS_BEAMER_H */

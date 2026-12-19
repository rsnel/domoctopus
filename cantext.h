/* cantext.h - the debug text of the communication boards of a Sunny
 * Island cluster (CAN id 0x561) as whole lines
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
#ifndef INCLUDE_DOMOCTOPUS_CANTEXT_H
#define INCLUDE_DOMOCTOPUS_CANTEXT_H 1

#include <stddef.h>
#include <stdint.h>

#define CANTEXT_ID	0x561
#define CANTEXT_MAX	512	/* a longer line is cut in pieces */

/* the line so far; zeroed: empty */
typedef struct cantext_s {
	char line[CANTEXT_MAX];
	size_t len;
} cantext_t;

typedef void (*cantext_line_t)(void *priv, const char *line);

/* the bytes of a frame (up to the first 0): \r is skipped, \n ends a
 * line, what isn't printable becomes '.'; every whole line to fn. All
 * three communication boards use this id, so while they boot together
 * their lines are mixed character by character: no way to separate them */
void cantext_feed(cantext_t *t, const uint8_t *data, int len, cantext_line_t fn, void *priv);

/* " [text]" for an event line ("Evt(kommend): 10427 ..."), else "" */
const char *cantext_event_note(const char *line, char *buf, size_t size);

#endif /* INCLUDE_DOMOCTOPUS_CANTEXT_H */

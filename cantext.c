/* cantext.c - the debug text of the communication boards of a Sunny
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
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include "cantext.h"
#include "candecode.h"

void cantext_feed(cantext_t *t, const uint8_t *data, int len, cantext_line_t fn, void *priv) {
	for (int i = 0; i < len && data[i]; i++) {
		int ch = data[i];

		if (ch == '\r') continue;
		if (ch != '\n' && t->len + 1 < sizeof(t->line)) {
			t->line[t->len++] = isprint(ch) ? ch : '.';
			continue;
		}
		t->line[t->len] = '\0';
		if (fn) fn(priv, t->line);
		t->len = 0;
		if (ch != '\n') t->line[t->len++] = isprint(ch) ? ch : '.';	// the line was too long
	}
}

const char *cantext_event_note(const char *line, char *buf, size_t size) {
	const char *p = strstr(line, "Evt("), *text;
	unsigned code;

	if (!p || !(p = strstr(p, "): ")) || sscanf(p + 3, "%u", &code) != 1 || !(text = can_event_text(code))) return "";
	snprintf(buf, size, " [%s]", text);
	return buf;
}

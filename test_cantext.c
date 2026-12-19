/* test_cantext.c - the debug text of CAN 0x561 as whole lines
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
#include "cantext.h"

static int checks, failures;
#define CHECK(c, ...) do { checks++; if (c) printf("ok   "); else { failures++; printf("FAIL "); } \
	printf(__VA_ARGS__); printf("\n"); } while (0)

static char got[8][CANTEXT_MAX];
static int n;

static void line(void *priv, const char *l) {
	(void)priv;
	if (n < 8) snprintf(got[n], sizeof(got[n]), "%s", l);
	n++;
}

/* the text in frames of size bytes */
static void feed(cantext_t *t, const char *s, size_t len, int size) {
	for (size_t i = 0; i < len; i += size)
		cantext_feed(t, (const uint8_t*)s + i, len - i < (size_t)size ? (int)(len - i) : size, line, NULL);
}

int main(void) {
	cantext_t t = { 0 };
	char note[128], big[1200];

	feed(&t, "Hello\r\nWorld\nhalf", 17, 3);
	CHECK(n == 2 && !strcmp(got[0], "Hello") && !strcmp(got[1], "World") && t.len == 4,
			"two lines over frames of 3, \\r skipped, the rest waits");
	feed(&t, " a line\n", 8, 8);
	CHECK(n == 3 && !strcmp(got[2], "half a line"), "the rest completed by the next frame");
	n = 0;
	cantext_feed(&t, (const uint8_t*)"ab\0cd\n", 6, line, NULL);
	CHECK(n == 0 && t.len == 2, "a 0 ends the text of a frame");
	cantext_feed(&t, (const uint8_t*)"\x01\xff\n", 3, line, NULL);
	CHECK(n == 1 && !strcmp(got[0], "ab.."), "unprintable as '.'");
	n = 0;
	memset(big, 'x', sizeof(big));
	feed(&t, big, sizeof(big), 8);
	CHECK(n == 2 && strlen(got[0]) == CANTEXT_MAX - 1 && t.len == sizeof(big) - 2*(CANTEXT_MAX - 1),
			"a long line in pieces of %d", CANTEXT_MAX - 1);
	CHECK(!strcmp(cantext_event_note("Evt(kommend): 1601 Sa 19.12.2026", note, sizeof(note)),
			" [Automatic generator start due to set criteria, e.g. battery state of charge]"), "an event: its text");
	CHECK(!*cantext_event_note("Evt(kommend): 99999", note, sizeof(note)) && !*cantext_event_note("Object LRI", note,
			sizeof(note)), "an unknown event, no event: nothing");
	printf("test_cantext: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}

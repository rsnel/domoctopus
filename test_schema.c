/* test_schema.c - the statements of the schema files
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
#include "schema.h"

static int n_checks, n_failures;

#define CHECK(cond, ...) do { \
	n_checks++; \
	if (!(cond)) { n_failures++; printf("FAIL "); } else printf("ok   "); \
	printf(__VA_ARGS__); printf("\n"); \
} while (0)

int main(void) {
	char **s, h1[17], h2[17];
	int n;

	n = schema_split("-- a comment; with a ;\nCREATE TABLE a (x INT -- the x; really\n);\n"
			"\n  ALTER TABLE a ADD COLUMN IF NOT EXISTS y INT;\nINSERT INTO a VALUES ('--;', \"x;\", 'it\\'s;');\n"
			"SELECT 1 --no comment, not a space after it\n- 1;\n-- the end\n", &s);
	CHECK(n == 4, "four statements (%d)", n);
	CHECK(n == 4 && !strcmp(s[0], "CREATE TABLE a (x INT \n)"), "comments out, ; in a comment is no end: [%s]", n ? s[0] : "");
	CHECK(n == 4 && !strcmp(s[1], "ALTER TABLE a ADD COLUMN IF NOT EXISTS y INT"), "trimmed");
	CHECK(n == 4 && !strcmp(s[2], "INSERT INTO a VALUES ('--;', \"x;\", 'it\\'s;')"), "quotes: [%s]", n > 2 ? s[2] : "");
	CHECK(n == 4 && !strcmp(s[3], "SELECT 1 --no comment, not a space after it\n- 1"), "-- without a space is no comment");
	CHECK(!strcmp(schema_rights(s[0]), "CREATE") && !strcmp(schema_rights(s[1]), "ALTER") &&
			!strcmp(schema_rights("create or replace view v AS SELECT 1"), "CREATE VIEW, DROP") &&
			!strcmp(schema_rights(s[2]), "INSERT"), "the rights per statement");
	schema_free(s, n);
	CHECK(schema_denied(1142) && schema_denied(1044) && !schema_denied(1146) && !schema_denied(1064), "access denied");
	CHECK(!strcmp(schema_hash_hex("", h1), "cbf29ce484222325") && strcmp(schema_hash_hex("a", h1),
			schema_hash_hex("b", h2)), "the hash: FNV-1a");

	// the files of the source
	int ok = 1, total = 0;
	for (int i = 0; i < schema_nfiles; i++) {
		n = schema_split(schema_files[i].sql, &s);
		total += n;
		for (int k = 0; k < n; k++) {
			// only what can be applied again
			if (!(!strncmp(s[k], "CREATE TABLE IF NOT EXISTS ", 27) || !strncmp(s[k], "CREATE OR REPLACE VIEW ", 23) ||
					(!strncmp(s[k], "ALTER TABLE ", 12) && strstr(s[k], " IF NOT EXISTS ")))) {
				printf("%s: not idempotent: %.60s\n", schema_files[i].name, s[k]);
				ok = 0;
			}
			if (strstr(s[k], "--")) {
				printf("%s: a comment left: %.60s\n", schema_files[i].name, s[k]);
				ok = 0;
			}
		}
		schema_free(s, n);
	}
	CHECK(schema_nfiles >= 7 && ok, "the %d files, %d statements: each can be applied again", schema_nfiles, total);
	CHECK(!strcmp(schema_files[0].name, "price_views.sql"), "the views of the prices first");

	printf("test_schema: %d checks, %d failures\n", n_checks, n_failures);
	return n_failures != 0;
}

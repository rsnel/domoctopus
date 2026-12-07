/* schema.c - the tables and views of domoctopus in the database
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
#include <strings.h>
#include <ctype.h>
#include "schema.h"

uint64_t schema_hash(const char *s) {
	uint64_t h = 0xcbf29ce484222325ULL;

	while (*s) {
		h ^= (unsigned char)*s++;
		h *= 0x100000001b3ULL;
	}
	return h;
}

char *schema_hash_hex(const char *s, char *buf) {
	snprintf(buf, 17, "%016llx", (unsigned long long)schema_hash(s));
	return buf;
}

static void add(char ***stmts, int *n, const char *b, size_t len) {
	char *s;

	while (len && isspace((unsigned char)*b)) b++, len--;
	while (len && isspace((unsigned char)b[len - 1])) len--;
	if (!len) return;
	if (!(*stmts = realloc(*stmts, (*n + 1)*sizeof(char*))) || !(s = malloc(len + 1))) {
		fprintf(stderr, "schema: out of memory\n");
		exit(1);
	}
	memcpy(s, b, len);
	s[len] = '\0';
	(*stmts)[(*n)++] = s;
}

int schema_split(const char *sql, char ***stmts) {
	size_t len = strlen(sql), o = 0;
	char *buf = malloc(len + 1), quote = 0;
	int n = 0;

	*stmts = NULL;
	if (!buf) {
		fprintf(stderr, "schema: out of memory\n");
		exit(1);
	}
	for (const char *p = sql; *p; p++) {
		if (quote) {
			buf[o++] = *p;
			if (*p == '\\' && p[1]) buf[o++] = *++p;
			else if (*p == quote) quote = 0;
		} else if (*p == '\'' || *p == '"' || *p == '`') {
			buf[o++] = quote = *p;
		} else if (p[0] == '-' && p[1] == '-' && (!p[2] || isspace((unsigned char)p[2]))) {
			while (p[1] && p[1] != '\n') p++;	/* the comment, not its newline */
		} else if (*p == ';') {
			add(stmts, &n, buf, o);
			o = 0;
		} else buf[o++] = *p;
	}
	add(stmts, &n, buf, o);
	free(buf);
	return n;
}

void schema_free(char **stmts, int n) {
	for (int i = 0; i < n; i++) free(stmts[i]);
	free(stmts);
}

static int starts(const char *s, const char *w) {
	return !strncasecmp(s, w, strlen(w));
}

const char *schema_rights(const char *s) {
	if (starts(s, "CREATE OR REPLACE VIEW") || starts(s, "CREATE VIEW")) return "CREATE VIEW, DROP";
	if (starts(s, "CREATE INDEX") || starts(s, "CREATE UNIQUE INDEX")) return "INDEX";
	if (starts(s, "CREATE")) return "CREATE";
	if (starts(s, "ALTER")) return "ALTER";
	if (starts(s, "DROP")) return "DROP";
	if (starts(s, "INSERT") || starts(s, "REPLACE")) return "INSERT";
	if (starts(s, "UPDATE")) return "UPDATE";
	if (starts(s, "DELETE")) return "DELETE";
	return "SELECT";
}

int schema_denied(unsigned int err) {
	switch (err) {
		case 1044:	/* ER_DBACCESS_DENIED_ERROR */
		case 1045:	/* ER_ACCESS_DENIED_ERROR */
		case 1142:	/* ER_TABLEACCESS_DENIED_ERROR */
		case 1143:	/* ER_COLUMNACCESS_DENIED_ERROR */
		case 1227:	/* ER_SPECIFIC_ACCESS_DENIED_ERROR */
		case 1370:	/* ER_PROCACCESS_DENIED_ERROR */
			return 1;
	}
	return 0;
}

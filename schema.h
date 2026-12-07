/* schema.h - the tables and views of domoctopus in the database: the .sql
 * files of the source, applied by domoctopus itself when they changed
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
#ifndef INCLUDE_DOMOCTOPUS_SCHEMA_H
#define INCLUDE_DOMOCTOPUS_SCHEMA_H 1

#include <stdint.h>

/* The files (schema_sql.c, made by make from the .sql files in the order
 * of SCHEMA_SQL in the Makefile: a view after what it uses). Each must be
 * idempotent: CREATE TABLE IF NOT EXISTS, ALTER TABLE ... ADD COLUMN IF
 * NOT EXISTS, CREATE OR REPLACE VIEW; a file that changed is applied again
 * as a whole. The table domoctopus_schema keeps the hash of each file as
 * it was applied. */
typedef struct schema_file_s {
	const char *name;
	const char *sql;
} schema_file_t;

extern const schema_file_t schema_files[];
extern const int schema_nfiles;

/* FNV-1a, 64 bits, as 16 hex digits in buf (17 bytes) */
uint64_t schema_hash(const char *s);
char *schema_hash_hex(const char *s, char *buf);

/* the statements of a file, without the comments (-- to the end of the
 * line, outside quotes) and the ;, in *stmts (malloc, each malloc);
 * returns how many */
int schema_split(const char *sql, char ***stmts);
void schema_free(char **stmts, int n);

/* the rights a statement needs, as in GRANT ("CREATE", "ALTER", "CREATE
 * VIEW, DROP", ...) */
const char *schema_rights(const char *stmt);

/* a MariaDB error that is about rights (access denied) */
int schema_denied(unsigned int err);

/* the rights domoctopus needs to apply all files and to run, for GRANT */
#define SCHEMA_GRANT "SELECT, INSERT, UPDATE, DELETE, CREATE, ALTER, INDEX, DROP, CREATE VIEW"
#define SCHEMA_RUN "SELECT, INSERT, UPDATE, DELETE"

#endif /* INCLUDE_DOMOCTOPUS_SCHEMA_H */

/* http.h - minimal HTTP server for the status page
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
#ifndef INCLUDE_DOMOCTOPUS_HTTP_H
#define INCLUDE_DOMOCTOPUS_HTTP_H 1

#include <stddef.h>

typedef struct http_response_s {
	int status;			/* 200 (default), 404, ... */
	const char *type;		/* Content-Type */
	const char *body;
	size_t len;
	char *to_free;			/* freed after sending, may be NULL */
} http_response_t;

/* called for every GET (and HEAD), path without query string; fill in r,
 * leave it as it is for a 404 */
typedef void (*http_handler_t)(const char *path, http_response_t *r, void *priv);

typedef struct http_s http_t;

/* listen on address:port (address NULL: every address) and serve
 * requests one at a time in a thread of its own; NULL on failure
 * (with a warning) */
http_t *http_start(const char *address, int port, http_handler_t handler, void *priv);

/* stop the thread and close the socket */
void http_stop(http_t*);

#endif /* INCLUDE_DOMOCTOPUS_HTTP_H */

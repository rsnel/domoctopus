/* http.c - minimal HTTP server for the status page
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
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <poll.h>
#include <netdb.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include "http.h"
#include "verbose.h"

/* the request line and headers, a GET has no body */
#define HTTP_MAX_REQUEST	4096

/* a client that doesn't send its request (or doesn't read the answer)
 * within this time is dropped */
#define HTTP_TIMEOUT		3

struct http_s {
	int fd;
	volatile int stop;
	pthread_t thread;
	http_handler_t handler;
	void *priv;
};

static const char *reason(int status) {
	switch (status) {
		case 200: return "OK";
		case 400: return "Bad Request";
		case 404: return "Not Found";
		case 405: return "Method Not Allowed";
		default: return "Internal Server Error";
	}
}

static int send_all(int fd, const char *buf, size_t len) {
	while (len) {
		// MSG_NOSIGNAL: a client that went away gives EPIPE, not SIGPIPE
		ssize_t ret = send(fd, buf, len, MSG_NOSIGNAL);
		if (ret < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		buf += ret;
		len -= ret;
	}

	return 0;
}

static void respond(int fd, http_response_t *r, int head) {
	char header[256];
	int len;

	len = snprintf(header, sizeof(header), "HTTP/1.0 %d %s\r\n"
			"Content-Type: %s\r\n"
			"Content-Length: %zu\r\n"
			"Cache-Control: no-store\r\n"
			"Connection: close\r\n\r\n", r->status, reason(r->status),
			r->type, r->len);

	if (send_all(fd, header, len) == 0 && !head) send_all(fd, r->body, r->len);
}

static void serve(http_t *h, int fd) {
	char buf[HTTP_MAX_REQUEST + 1];
	size_t got = 0;
	char *method, *path, *version, *save;
	http_response_t r = { .status = 404, .type = "text/plain; charset=utf-8",
		.body = "not found\n" };
	struct timeval tv = { .tv_sec = HTTP_TIMEOUT };
	int head = 0;

	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	// the request line and the headers, ending in an empty line
	while (got < HTTP_MAX_REQUEST) {
		ssize_t ret = recv(fd, buf + got, HTTP_MAX_REQUEST - got, 0);
		if (ret < 0 && errno == EINTR) continue;
		if (ret <= 0) return;
		got += ret;
		buf[got] = '\0';
		if (strstr(buf, "\r\n\r\n") || strstr(buf, "\n\n")) break;
	}
	buf[got] = '\0';

	method = strtok_r(buf, " ", &save);
	path = strtok_r(NULL, " ", &save);
	version = strtok_r(NULL, "\r\n", &save);

	if (!method || !path || !version || strncmp(version, "HTTP/", 5) || path[0] != '/') {
		r.status = 400;
		r.body = "bad request\n";
	} else if (strcmp(method, "GET") && !(head = !strcmp(method, "HEAD"))) {
		r.status = 405;
		r.body = "only GET\n";
	} else {
		path[strcspn(path, "?#")] = '\0';
		(*h->handler)(path, &r, h->priv);
	}

	if (r.status != 200 || !r.len) r.len = strlen(r.body);
	respond(fd, &r, head);
	free(r.to_free);
}

static void *http_thread(void *arg) {
	http_t *h = arg;
	struct pollfd p = { .fd = h->fd, .events = POLLIN };

	verbose_set_thread_name("http");

	while (!h->stop) {
		int fd, ret;

		// a timeout, so that stop is noticed
		if ((ret = poll(&p, 1, 1000)) <= 0) {
			if (ret < 0 && errno != EINTR) {
				WARNING("poll: %s", strerror(errno));
				sleep(1);
			}
			continue;
		}

		if ((fd = accept(h->fd, NULL, NULL)) < 0) {
			if (errno != EINTR && errno != EAGAIN && errno != ECONNABORTED)
				WARNING("accept: %s", strerror(errno));
			continue;
		}

		serve(h, fd);
		close(fd);
	}

	return NULL;
}

http_t *http_start(const char *address, int port, http_handler_t handler, void *priv) {
	struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM,
		.ai_flags = AI_PASSIVE }, *res, *ai;
	char service[16];
	http_t *h;
	int ret, err = EADDRNOTAVAIL, one = 1;

	if (!(h = calloc(1, sizeof(*h)))) FATAL("out of memory");
	h->handler = handler;
	h->priv = priv;
	h->fd = -1;

	snprintf(service, sizeof(service), "%d", port);
	if ((ret = getaddrinfo(address, service, &hints, &res))) {
		WARNING("http: %s: %s", address ? address : "*", gai_strerror(ret));
		free(h);
		return NULL;
	}

	// prefer IPv6, that gets IPv4 too (unless IPV6_V6ONLY is the default)
	for (int pass = 0; pass < 2 && h->fd < 0; pass++) for (ai = res; ai; ai = ai->ai_next) {
		if ((ai->ai_family == AF_INET6) != (pass == 0)) continue;
		if ((h->fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol)) < 0) {
			err = errno;
			continue;
		}
		setsockopt(h->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		if (bind(h->fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen(h->fd, 8) == 0) break;
		err = errno;
		close(h->fd);
		h->fd = -1;
	}
	freeaddrinfo(res);

	if (h->fd < 0) {
		WARNING("http: unable to listen on %s port %d: %s",
				address ? address : "*", port, strerror(err));
		free(h);
		return NULL;
	}

	if ((ret = pthread_create(&h->thread, NULL, http_thread, h)))
		FATAL("pthread_create: %s", strerror(ret));

	VERBOSE("status page on http://%s:%d/", address ? address : "*", port);

	return h;
}

void http_stop(http_t *h) {
	if (!h) return;

	h->stop = 1;
	pthread_join(h->thread, NULL);
	close(h->fd);
	free(h);
}

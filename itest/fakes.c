/* fakes.c - for the integration tests (itest/README): mosquitto,
 * libmodbus, the MariaDB client, curl and libev, with the real jansson;
 * what is published goes into fake_log (fakes.h)
 *
 * Copyright (C) 2026  Rik Snel <rik@snel.it>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <stdbool.h>
#include <mosquitto.h>
#include <modbus.h>
#include <mariadb/mysql.h>
#define CURL_DISABLE_TYPECHECK
#include <curl/curl.h>
#include <ev.h>
#include "fakes.h"

char fake_log[FAKE_LOG_N][FAKE_LOG_LEN]; int fake_n;
static pthread_mutex_t fake_mutex = PTHREAD_MUTEX_INITIALIZER;
int fake_connects;

static void logf_(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	pthread_mutex_lock(&fake_mutex);
	if (fake_n < FAKE_LOG_N) vsnprintf(fake_log[fake_n++], FAKE_LOG_LEN, fmt, ap);
	pthread_mutex_unlock(&fake_mutex);
	va_end(ap);
}

/* mosquitto */
int mosquitto_publish(struct mosquitto *m, int *mid, const char *t, int len, const void *p, int q, bool r) {
	logf_("PUB %s=%.*s", t, len, (const char*)p); return 0; }
int mosquitto_topic_matches_sub(const char *sub, const char *topic, bool *res) {
	// + one level, # the rest
	while (*sub && *topic) {
		if (*sub == '#') { *res = true; return 0; }
		if (*sub == '+') {
			while (*topic && *topic != '/') topic++;
			sub++;
			continue;
		}
		if (*sub != *topic) { *res = false; return 0; }
		sub++, topic++;
	}
	*res = !*sub && !*topic;
	if (!*topic && !strcmp(sub, "/#")) *res = true;
	return 0;
}
const char *mosquitto_strerror(int e) { return "x"; }
int mosquitto_lib_init(void) { return 0; }
struct mosquitto *mosquitto_new(const char *a, bool b, void *c) { return (void*)1; }
int mosquitto_threaded_set(struct mosquitto *m, bool b) { return 0; }
int mosquitto_connect(struct mosquitto *m, const char *h, int p, int k) { return 0; }
int mosquitto_subscribe(struct mosquitto *m, int *i, const char *s, int q) { return 0; }
int mosquitto_unsubscribe(struct mosquitto *m, int *i, const char *s) { return 0; }
int mosquitto_will_set(struct mosquitto *m, const char *t, int l, const void *p, int q, bool r) { return 0; }
int mosquitto_loop(struct mosquitto *m, int a, int b) { usleep(1000*(a > 0 ? a : 10)); return 0; }
void mosquitto_message_callback_set(struct mosquitto *m, void (*f)(struct mosquitto*, void*, const struct mosquitto_message*)) {}
void mosquitto_connect_callback_set(struct mosquitto *m, void (*f)(struct mosquitto*, void*, int)) {}

/* libmodbus: registers read as 0 */
modbus_t *modbus_new_tcp_pi(const char *h, const char *p) { logf_("NEW %s:%s", h, p); return malloc(1); }
modbus_t *modbus_new_rtu(const char *d, int b, char p, int x, int s) { errno = ENOENT; return NULL; }
int modbus_set_slave(modbus_t *m, int s) { logf_("SLAVE %d", s); return 0; }
int modbus_set_response_timeout(modbus_t *m, uint32_t s, uint32_t u) { return 0; }
int modbus_connect(modbus_t *m) { __atomic_add_fetch(&fake_connects, 1, __ATOMIC_SEQ_CST); return 0; }
void modbus_close(modbus_t *m) { logf_("CLOSE"); }
void modbus_free(modbus_t *m) { free(m); }
const char *modbus_strerror(int e) { return e == ECONNRESET ? "Connection reset" : e >= EMBXILFUN ? "Illegal data value" : "err"; }
int modbus_read_registers(modbus_t *m, int a, int n, uint16_t *r) { memset(r, 0, n*sizeof(*r)); return n; }
int modbus_read_input_registers(modbus_t *m, int a, int n, uint16_t *r) { memset(r, 0, n*sizeof(*r)); return n; }
int modbus_write_registers(modbus_t *m, int a, int n, const uint16_t *r) {
	logf_("WRITE %d n=%d first=%u", a, n, n ? r[0] : 0); return n; }

/* MariaDB: connects, every query and statement succeeds without rows (the
 * itests that need the database serve its queue themselves) */
unsigned fake_errno; const char *fake_errmsg = "";
int fake_ping_ms;
MYSQL *mysql_init(MYSQL *m) { return m ? m : calloc(1, 4096); }
int mysql_options(MYSQL *m, enum mysql_option o, const void *a) { return 0; }
MYSQL *mysql_real_connect(MYSQL *m, const char *h, const char *u, const char *p, const char *d,
		unsigned int port, const char *s, unsigned long f) { return m; }
unsigned mysql_errno(MYSQL *m) { return fake_errno; }
const char *mysql_error(MYSQL *m) { return fake_errmsg; }
int mysql_query(MYSQL *m, const char *q) { logf_("SQL %s", q); return 0; }
MYSQL_RES *mysql_store_result(MYSQL *m) { return NULL; }
MYSQL_ROW mysql_fetch_row(MYSQL_RES *r) { return NULL; }
void mysql_free_result(MYSQL_RES *r) { free(r); }
void mysql_close(MYSQL *m) {}
int mysql_ping(MYSQL *m) { if (fake_ping_ms) usleep(1000*fake_ping_ms); return 0; }
MYSQL_STMT *mysql_stmt_init(MYSQL *m) { return calloc(1, 4096); }
int mysql_stmt_prepare(MYSQL_STMT *s, const char *q, unsigned long l) { return 0; }
unsigned int mysql_stmt_field_count(MYSQL_STMT *s) { return 0; }
my_bool mysql_stmt_bind_param(MYSQL_STMT *s, MYSQL_BIND *b) { return 0; }
my_bool mysql_stmt_bind_result(MYSQL_STMT *s, MYSQL_BIND *b) { return 0; }
int mysql_stmt_execute(MYSQL_STMT *s) { return 0; }
int mysql_stmt_fetch(MYSQL_STMT *s) { return MYSQL_NO_DATA; }
my_bool mysql_stmt_free_result(MYSQL_STMT *s) { return 0; }
my_bool mysql_stmt_close(MYSQL_STMT *s) { free(s); return 0; }
unsigned int mysql_stmt_errno(MYSQL_STMT *s) { return 0; }
const char *mysql_stmt_error(MYSQL_STMT *s) { return ""; }
unsigned long long mysql_stmt_insert_id(MYSQL_STMT *s) { return 1; }

/* curl: fake_curl_answer(url) is the body (NULL: a failure), with
 * fake_curl_code as the HTTP status */
const char *(*fake_curl_answer)(const char *url);
int fake_curl_n;
long fake_curl_code = 200;
typedef struct { char url[2048]; curl_write_callback write; void *data; } fake_curl_t;
CURLcode curl_global_init(long f) { return CURLE_OK; }
CURL *curl_easy_init(void) { return calloc(1, sizeof(fake_curl_t)); }
void curl_easy_cleanup(CURL *c) { free(c); }
CURLcode curl_easy_setopt(CURL *c, CURLoption o, ...) {
	fake_curl_t *f = (fake_curl_t*)c;
	va_list ap;
	va_start(ap, o);
	if (o == CURLOPT_URL) snprintf(f->url, sizeof(f->url), "%s", va_arg(ap, const char *));
	else if (o == CURLOPT_WRITEFUNCTION) f->write = va_arg(ap, curl_write_callback);
	else if (o == CURLOPT_WRITEDATA) f->data = va_arg(ap, void *);
	va_end(ap);
	return CURLE_OK;
}
CURLcode curl_easy_perform(CURL *c) {
	fake_curl_t *f = (fake_curl_t*)c;
	const char *a = fake_curl_answer ? fake_curl_answer(f->url) : NULL;
	__atomic_add_fetch(&fake_curl_n, 1, __ATOMIC_SEQ_CST);
	if (!a) return CURLE_COULDNT_CONNECT;
	if (f->write && *a) f->write((char*)a, 1, strlen(a), f->data);
	return CURLE_OK;
}
CURLcode curl_easy_getinfo(CURL *c, CURLINFO i, ...) {
	va_list ap;
	va_start(ap, i);
	if (i == CURLINFO_RESPONSE_CODE) *va_arg(ap, long *) = fake_curl_code;
	va_end(ap);
	return CURLE_OK;
}
const char *curl_easy_strerror(CURLcode e) { return "fake curl error"; }
struct curl_slist *curl_slist_append(struct curl_slist *l, const char *s) { return l ? l : (void*)1; }
void curl_slist_free_all(struct curl_slist *l) {}
CURLU *curl_url(void) { return calloc(1, 1); }
void curl_url_cleanup(CURLU *u) { free(u); }
CURLUcode curl_url_set(CURLU *u, CURLUPart w, const char *p, unsigned int f) { return CURLUE_OK; }
const char *curl_url_strerror(CURLUcode e) { return "fake url error"; }

/* libev: main's loop only */
struct ev_loop *ev_default_loop(unsigned int f) { return (void*)1; }
void ev_timer_start(struct ev_loop *l, ev_timer *w) {}
void ev_periodic_start(struct ev_loop *l, ev_periodic *w) {}
int ev_run(struct ev_loop *l, int f) { return 0; }
void ev_break(struct ev_loop *l, int how) {}

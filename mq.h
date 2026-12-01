/* mq.h - helper functions for libmosquitto
 *
 * Copyright (C) 2021  Rik Snel <rik@snel.it>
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
#ifndef INCLUDE_DOMOCTOPUS_MC_H
#define INCLUDE_DOMOCTOPUS_MC_H 1

#include <mosquitto.h>
#include <stdarg.h>
#include <jansson.h>
#include <curl/curl.h>

#define mosquitto_call(a,...) do { \
        int mosquitto_ret; \
        switch (mosquitto_ret = mosquitto_##a(__VA_ARGS__)) { \
                case MOSQ_ERR_SUCCESS: \
                        break; \
                case MOSQ_ERR_ERRNO: \
                        FATAL("mosquitto_" #a ": %s", strerror(errno)); \
                default: \
                        FATAL("mosquitto_" #a ": %s", mosquitto_strerror(mosquitto_ret)); \
        } \
} while (0)

void mq_publishf(struct mosquitto*, const char*, const char*, ...);

void mq_publishs(struct mosquitto*, const char*, const char*);

void mq_commands(struct mosquitto*, const char*, const char*);

void mq_will_setf(struct mosquitto*, const char*, const char*, ...);

void mq_publishj(struct mosquitto*, const char*, const char*, ...);

bool mq_unpackj(json_t*, const char*, const char*, ...);

json_t *mq_packj_fatal(const char *format, ...);

typedef struct curl_s {
        CURL *ch;
        CURLU *url;
} curl_t;

int curl_init(curl_t *c, const char*);

void curl_cleanup(curl_t *c);

json_t *jcurl(curl_t*, const char*, const char*, ...);

json_t *json_vofe(json_t*);

#endif /* INCLUDE_DOMOCTOPUS_MC_H */

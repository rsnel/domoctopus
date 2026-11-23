/* verbose.c - verbosity stuff
 *
 * Copyright (C) 2010  Rik Snel <rik@snel.it>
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
#include <assert.h>
#include <pthread.h>

#include "verbose.h"

pthread_key_t verbose_prefix_key;

int debug = 1;
int verbose = 1;

void verbose_set_thread_name(const char *name) {
        assert(!pthread_getspecific(verbose_prefix_key));
        pthread_setspecific(verbose_prefix_key, name);
}

void verbose_init(char *argv0) {
	if (pthread_key_create(&verbose_prefix_key, NULL))
                FATAL("unable to allocate pthread key for verbose_prefix");
	verbose_set_thread_name("main_thread");
}

void verbose_buffer(const char *id, const void *buf, size_t size) {
	char tmp[strlen(id) + 3*size + 1], *ptr = tmp;
	int ret;

	ret = snprintf(ptr, strlen(id) + 1, "%s", id);
	if (ret < 0 || ret >= strlen(id) + 2 + 1) FATAL("this can't happen");

	ptr += ret;

	while (size) {
		ret = snprintf(ptr, 4, " %02x", *(unsigned char*)buf++);
		if (ret < 0 || ret >= 2 + 1 + 1) FATAL("this can't happen");
		ptr += ret;
		size--;
	}

	VERBOSE("%s", tmp);
}


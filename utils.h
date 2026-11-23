/* utils.h - some utils
 *
 * Copyright (C) 2009  Rik Snel <rik@snel.it>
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
#ifndef INCLUDE_TAGMEISTER_UTILS_H
#define INCLUDE_TAGMEISTER_UTILS_H 1

#include "verbose.h"

#define init_fatal(a, b, c, ...) do { \
	if (!a##_init_##b(c, ## __VA_ARGS__)) FATAL("initializing " #a); \
} while (0)

#define init_error(a, b, c, ...) do { \
	if (!a##_init_##b(c, ## __VA_ARGS__)) FATAL("initializing " #a); \
} while (0)

#define initp_fatal(a, b, ...) do { \
	if (!(a = b(__VA_ARGS__))) FATAL(#b "()"); \
} while (0)

#define initp_error(a, b, ...) do { \
	if (!(a = b(__VA_ARGS__))) ERROR(#b "()"); \
} while (0)

#define initp_fatal_errno(a, b, ...) do { \
	if (!(a = b(__VA_ARGS__))) FATAL_errno(#b "()"); \
} while (0)

#define initp_error_errno(a, b, ...) do { \
	if (!(b = a(__VA_ARGS__))) ERROR_errno(#a "()"); \
} while (0)

#endif /* INCLUDE_TAGMEISTER_UTILS_H */

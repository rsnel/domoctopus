/* trafo.h - a plausible transformer temperature from a sensor with a bad
 * contact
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
#ifndef INCLUDE_DOMOCTOPUS_TRAFO_H
#define INCLUDE_DOMOCTOPUS_TRAFO_H 1

#include <stddef.h>

/* The PTC of the master's transformer has a bad contact: the reading
 * jumps tens of kelvin within seconds (and stays off for up to half an
 * hour), mostly when it is warm; the transformer itself, tens of kg,
 * changes at most about 0.5 K/min (Oct/Nov 2026). The Sunny Island acts
 * on the raw reading (it stopped at 300 A on a false 128 degrees C).
 *
 * A reading becomes suspect after a jump (more than TRAFO_JUMP K between
 * readings at most TRAFO_JUMP_DT s apart), or when it is more than
 * TRAFO_SLAVE_DIFF K from what the slaves (0x191/0x192 on the CAN bus,
 * the same load) say plus the learned offset of the master against them.
 * While suspect the value is that of the slaves (with the offset) or else
 * the last good one. It is trusted again when it is back within
 * TRAFO_BACK K of the slaves, or, without slaves, within what the
 * transformer could have done since the last good reading (TRAFO_MARGIN +
 * TRAFO_RATE per minute) and no jump for TRAFO_QUIET s; without slaves
 * the reading is followed again after TRAFO_RESYNC s anyway. */
#define TRAFO_JUMP	3.0	/* K */
#define TRAFO_JUMP_DT	60.0	/* s */
#define TRAFO_RATE	1.0	/* K/min, the transformer can't change faster */
#define TRAFO_MARGIN	3.0	/* K */
#define TRAFO_SLAVE_DIFF 15.0	/* K, from the slaves: suspect */
#define TRAFO_BACK	5.0	/* K, from the slaves: good again */
#define TRAFO_QUIET	600.0	/* s without a jump, without slaves */
#define TRAFO_RESYNC	21600.0	/* s, without slaves: follow the reading again */
#define TRAFO_OFFSET_N	30	/* readings with slaves before the offset counts */
#define TRAFO_OFFSET_ALPHA 0.001 /* then learned this slowly (about 2 h at a reading per 7 s) */
#define TRAFO_OFFSET_GATE 2.0	/* K, and only from readings this close to it */
#define TRAFO_STOP	80.0	/* degrees C: a suspect reading above this may stop the cluster */

/* the jump detector and when a reading is plausible again (the
 * configuration: "transformer"); the defaults are the macros above */
typedef struct trafo_param_s {
	double jump, jump_dt;		/* K within s: a jump */
	double slave_diff, back;	/* K from the slaves: suspect, good again */
	double quiet, rate, margin;	/* without slaves: s without a jump, and the
					 * reading within margin + rate (K/min) of
					 * the last trusted one: good again */
	double resync;			/* s, without slaves: follow the reading again */
	double stop;			/* degrees C: a suspect reading above this
					 * may stop the cluster */
} trafo_param_t;

extern const trafo_param_t trafo_defaults;

typedef struct trafo_s {
	trafo_param_t p;
	int init;
	double raw, raw_t;		/* the last reading and its time (s) */
	double good, good_t;		/* the last trusted reading */
	double value;			/* the plausible temperature now */
	int suspect;
	double suspect_since;
	double last_jump_t;		/* -1: none */
	double offset;			/* master - mean of the slaves when good */
	int offset_n;
	long jumps;			/* counted jumps */
	char reason[80];		/* why suspect */
} trafo_t;

void trafo_init(trafo_t *f, const trafo_param_t *p);	/* p NULL: trafo_defaults */

/* a reading raw (degrees C) at t (s, monotonic); slaves: the mean of the
 * transformer temperatures of the slaves, NAN if not known; returns 1
 * when the reading became suspect, -1 when it is trusted again, 0
 * otherwise; a reading of exactly 0.0 (a dropout) is ignored */
int trafo_update(trafo_t *f, double t, double raw, double slaves);

/* the reading is bumpy at t: suspect now, or a jump less than hold s ago
 * (the Sunny Island acts on the raw reading: a jump to a false high value
 * at full power stops it); 0 before the first reading */
int trafo_bumpy(const trafo_t *f, double t, double hold);

#endif /* INCLUDE_DOMOCTOPUS_TRAFO_H */

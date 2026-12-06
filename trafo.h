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

/* The thermal model (TRANSFORMER_TEMPERATURE_NORMALIZATION.md): one heat
 * capacity C (mass x specific heat) that the losses warm and the air
 * cools,
 *	C dT/dt = a + b S^2 - (g + gf F) (T - T_amb)
 * with S the apparent power through the unit (VA), a the loss without
 * load (W), b S^2 the loss of the current (W), g the conductance to
 * the air (W/K) and gf what the blower adds at full demand (F 0..1, from
 * the unit's own fan control, see below). a, b, g and gf are learned (recursive least squares) from
 * windows of TRAFO_HEAT_WIN s between trusted readings. While a reading
 * is suspect and no other transformer gives an estimate, the value is
 * the model, carried on from the last trusted reading with the load since
 * then; it is trusted again within margin + drift per minute of it. */
#define TRAFO_MASS	40.0	/* kg, at least (the whole inverter is 62 kg) */
#define TRAFO_CP	450.0	/* J/(kg K): iron 450, copper 385 */
#define TRAFO_DRIFT	0.2	/* K/min, how fast the model may be off */
#define TRAFO_HEAT_WIN	300.0	/* s, a window of learning */
#define TRAFO_HEAT_MAXWIN 900.0	/* s, a longer window is not learned from */
#define TRAFO_HEAT_GAP	120.0	/* s without a load: the window ends */
#define TRAFO_HEAT_LOST	1800.0	/* s without a load: the model is lost */
#define TRAFO_HEAT_MIN	12	/* windows learned before the model is used */
#define TRAFO_HEAT_LAMBDA 0.998	/* forgetting per window (about 2 days of windows) */
#define TRAFO_HEAT_NOISE 100.0	/* W^2, the noise of C dT/dt over a window */
#define TRAFO_AMBIENT	20.0	/* degrees C, the air when no sensor says */
/* the prior: SI 6.0H, about 150 W in the transformer at its 4600 VA,
 * 45 K above the air there */
#define TRAFO_PRIOR_A	40.0	/* W */
#define TRAFO_PRIOR_B	5.0e-6	/* W/VA^2 */
#define TRAFO_PRIOR_G	3.0	/* W/K */
#define TRAFO_PRIOR_GF	6.0	/* W/K more with the blower at 100 % */

/* The blower of an SI 6.0H-13: one fan, two curves (the transformer and
 * the heat sink), the fan runs at the higher demand. Per curve, in
 * degrees C: off below lo; 53 % from start, linearly to 100 % at end;
 * 100 % up to hi; above hi latched off until below release. Running, it
 * stays at 53 % below start until it is below lo. The temperatures in
 * steps of 0.01 degrees C, as the unit does. The unit acts on its own
 * (raw) readings, so the fan follows a false transformer reading too. */
typedef struct trafo_fan_curve_s {
	int lo, start, end, release, hi;	/* 0.01 degrees C */
	int base, full;				/* % */
} trafo_fan_curve_t;

extern const trafo_fan_curve_t trafo_fan_transformer, trafo_fan_heatsink;

typedef struct trafo_fan_s {
	int state;		/* 0 off, 1 base, 2 ramp, 3 full, 4 latched */
	int level;		/* % */
} trafo_fan_t;

/* one step of a curve with temperature t (degrees C), returns the demand (%) */
int trafo_fan_step(trafo_fan_t *c, double t, const trafo_fan_curve_t *k);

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
	double mass, cp;		/* kg, J/(kg K): the heat capacity */
	double drift;			/* K/min: how fast the model may be off */
	int model;			/* use the model (learning goes on anyway) */
} trafo_param_t;

typedef struct trafo_heat_s {
	double C;			/* J/K */
	double th[4];			/* a (W), b (W/VA^2), g (W/K), gf (W/K
					 * more with the blower at 100 %) */
	double P[4][4];			/* their covariance */
	long n;				/* windows learned */
	double T, t;			/* the modelled temperature (NAN: none), when */
	double va, amb;			/* the load and the air since t */
	double fan;			/* the blower since t, 0..1 */
	trafo_fan_t fan_tr, fan_hs;	/* its curves: transformer, heat sink */
	int ok;				/* a window is open */
	double w_t0, w_T0;		/* it started at a trusted reading */
	double w_s2, w_amb, w_dt;	/* integrals of S^2 and the air, its length */
	double w_dT, w_fdT;		/* integrals of T - T_amb, and times the blower */
} trafo_heat_t;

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
	trafo_heat_t heat;		/* the thermal model */
} trafo_t;

void trafo_init(trafo_t *f, const trafo_param_t *p);	/* p NULL: trafo_defaults */

/* a reading raw (degrees C) at t (s, monotonic); slaves: the mean of the
 * transformer temperatures of the slaves, NAN if not known; returns 1
 * when the reading became suspect, -1 when it is trusted again, 0
 * otherwise; a reading of exactly 0.0 (a dropout) is ignored */
int trafo_update(trafo_t *f, double t, double raw, double slaves);

/* the load before a reading: S (VA) through the unit and the air (degrees
 * C, NAN: TRAFO_AMBIENT) from t (s, monotonic) on; the model is carried on
 * to t with the load of before */
void trafo_load(trafo_t *f, double t, double va, double amb);

/* after the readings at t: the blower from the unit's own (raw)
 * transformer reading and its heat sink temperature (NAN: not known, that
 * curve stays as it was); returns the demand (%); from t on the model
 * cools with it */
int trafo_fan(trafo_t *f, double transformer, double heatsink);

/* the model is learned enough to be used */
int trafo_heat_ready(const trafo_t *f);

/* the temperature of the model where it would settle with the load and
 * the air now; NAN: not ready */
double trafo_heat_steady(const trafo_t *f);

/* the learned parameters from storage (n windows; P the np numbers of the
 * covariance: 16, or 9 without the blower (gf NAN: the prior's), NULL:
 * the prior's) */
void trafo_heat_set(trafo_t *f, double a, double b, double g, double gf, const double *P, int np, long n);

/* the reading is bumpy at t: suspect now, or a jump less than hold s ago
 * (the Sunny Island acts on the raw reading: a jump to a false high value
 * at full power stops it); 0 before the first reading */
int trafo_bumpy(const trafo_t *f, double t, double hold);

#endif /* INCLUDE_DOMOCTOPUS_TRAFO_H */

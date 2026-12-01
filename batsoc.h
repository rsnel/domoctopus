/* batsoc.h - state of charge estimator for a LiFePO4 home battery, a
 * port of batsoc.php (same model, same state, same constants)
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
#ifndef INCLUDE_DOMOCTOPUS_BATSOC_H
#define INCLUDE_DOMOCTOPUS_BATSOC_H 1

#include <stddef.h>

/* MODEL (enhanced self-correcting cell model, Plett 2004, applied to the
 * whole pack):
 *
 *     v = ncells * OCV(s) + M(s) * h - R0(s) * i - v1 - v2
 *
 * s is moved by the Ah counters of the pack, an extended Kalman filter
 * corrects it with the voltage (strong in the knees of the OCV curve),
 * a completed CV charge pins it to 100 %; between two moments at which
 * s is well known eta_chg, i_drain and cap_ah are learned with
 * recursive least squares, r0 from the voltage jump at current steps.
 * See batsoc.php for the full description, this is the same code. */

#define BS_OCV_MAX	64	/* points of the OCV table */

/* the constants, stored in the table batconsts (name, value) */
typedef struct bs_consts_s {
	double ncells;
	double cap_ah, eta_chg, i_drain, r0;		/* learned */
	double r0_low, r1, tau1, r2, tau2;		/* fitted once */
	double hyst, hyst_low, hyst_gamma;
	double v_full, i_tail;				/* full charge */
	double sig_v, tau_v, sig_eta, sig_drain;	/* filter tuning */
	double anchor_sd, anchor_slope;
	/* not in batsoc.php: the resistances r0, r0_low, r1, r2 scale with
	 * the battery temperature as exp(t_coef (1/T - 1/t_ref)), T in K;
	 * t_coef 0: no temperature (as batsoc.php) */
	double t_coef, t_ref;
	int n_ocv;					/* OCV of one cell at rest */
	int ocv_permille[BS_OCV_MAX];			/* soc in 0.1 %, sorted */
	double ocv[BS_OCV_MAX];				/* V */
} bs_consts_t;

/* the running state, stored in the table batstate (name, value) */
typedef struct bs_state_s {
	double init;
	double soc, var;		/* estimate 0..1 and its variance */
	double v1, v2, h;		/* model states */
	double ts, v, i;		/* previous row */
	double ahin, ahout;
	double frac_in, frac_out;	/* Ah since the counters last moved */
	double stale_ah;		/* Ah the frozen readings claim to have moved */
	double rest_s, full_s;		/* s at rest / at full */
	double anc_ok, anc_soc, anc_var, anc_in, anc_out, anc_h;
	double p00, p01, p02, p11, p12, p22;	/* covariance of the fit */
	double n_full, n_learn, n_r0;
	double last_full;		/* timestamp of the last full charge */
	/* not in batsoc.php (which keeps them untouched): the cost of the
	 * extractable energy, see bs_cost() */
	double cost_init;		/* 1: cost_value is set */
	double cost_value;		/* EUR, what the extractable energy cost */
	double cost_kwh;		/* kWh, the extractable energy then */
	double temp_f;			/* the factor of the resistances now (1: t_ref) */
} bs_state_t;

/* one row of batstats */
typedef struct bs_row_s {
	double ts;		/* batstat_timestamp */
	double v;		/* batstat_voltage */
	double i;		/* batstat_current, + discharge */
	double ahin, ahout;	/* batstat_ahin, batstat_ahout */
	double kelvin;		/* battery temperature in K, 0: unknown (the last
				   one known counts) */
} bs_row_t;

/* flags of a step */
#define BS_INIT		0x01
#define BS_IGNORED	0x02
#define BS_STALE	0x04
#define BS_GAP		0x08
#define BS_COUNTER	0x10
#define BS_MISMATCH	0x20
#define BS_FULL		0x40
#define BS_LEARN	0x80

typedef struct bs_output_s {
	double soc;		/* %, 2 decimals */
	double soc_sd;		/* %, 1 sigma */
	double ah;		/* Ah left */
	double cap_ah;
	double v_model;
	int flags;
	/* diagnostics (not in batsoc.php): the measured minus the model
	 * voltage when the voltage corrects the soc, the resistance seen at
	 * a current step; NAN otherwise */
	double innov;
	double r_seen;
} bs_output_t;

/* the values shown in Home Assistant (batsoc_mqtt_values) */
typedef struct bs_values_s {
	double soc, soc_sd, kwh_left, kwh_to_full, ah_left, voltage, current, power;
	double last_full;	/* unix time, 0: never */
	double cap_kwh, cap_ah, soh, r0, eta_chg, i_drain, hysteresis, polarisation;
	double rest_min, n_learn;
	double updated;		/* unix time of the last row, 0: never */
} bs_values_t;

void bs_consts_default(bs_consts_t *c);
void bs_state_new(bs_state_t *st);

/* set a value by its name in the table; 0: known, -1: unknown name or a
 * full OCV table (ignored) */
int bs_consts_set(bs_consts_t *c, const char *name, double value);
int bs_state_set(bs_state_t *st, const char *name, double value);

/* every name and value, for storing (ocv_xxxx in order of soc) */
void bs_consts_foreach(const bs_consts_t *c,
		void (*f)(const char *name, double value, void *priv), void *priv);
void bs_state_foreach(const bs_state_t *st,
		void (*f)(const char *name, double value, void *priv), void *priv);

/* the estimator: one row (in order of batstat_id) */
void bs_step(bs_state_t *st, bs_consts_t *c, const bs_row_t *row, bs_output_t *out);

/* names of the flags, comma separated, into buf */
void bs_flags(int flags, char *buf, size_t size);

void bs_values(const bs_state_t *st, const bs_consts_t *c, double nominal_ah, bs_values_t *v);

/* the energy that can still be delivered to the house/grid (AC) in the
 * worst case: at a constant high AC power, from the present state down to
 * the reserve; the battery follows the model (OCV, hysteresis, the series
 * resistance and the polarisation, the drain), the inverters lose
 * loss[0] + loss[1] P + loss[2] P^2 W each at P W AC each; it stops early
 * when the pack voltage falls below v_min or the power can't be delivered;
 * above i_max A the power is reduced to what i_max gives */
typedef struct bs_extract_params_s {
	double power;		/* W AC of the cluster */
	double soc_floor;	/* 0..1, the reserve that is kept */
	double v_min;		/* V of the pack */
	double i_max;		/* A, discharge current limit of the BMS */
	double units;		/* inverters sharing the power */
	double loss[3];		/* W, -, 1/W per inverter */
	double step;		/* s of the simulation */
} bs_extract_params_t;

#define BS_LIMIT_NONE		0	/* nothing to extract (at or below the reserve) */
#define BS_LIMIT_RESERVE	1	/* down to the reserve */
#define BS_LIMIT_VOLTAGE	2	/* the voltage ends it before the reserve */

typedef struct bs_extract_s {
	double kwh_ac;		/* to the house/grid */
	double kwh_dc;		/* out of the battery */
	double hours;
	double soc_end;		/* 0..1 */
	double v_end;		/* V at the end */
	double i_end;		/* A at the end */
	int limit;		/* BS_LIMIT_* */
} bs_extract_t;

void bs_extractable(const bs_state_t *st, const bs_consts_t *c, const bs_extract_params_t *p,
		bs_extract_t *out);

/* the cost price of the extractable energy, by average cost: what was
 * paid for charging is added to the value, energy delivered (AC) takes
 * the average cost with it, and every other change of the extractable
 * energy (losses, drain, a correction of the estimate, learning) leaves
 * the value as it is and so changes the cost price; the first time the
 * value is extractable kWh x initial_price; at (almost) nothing
 * extractable the value is 0; returns the cost price in EUR/kWh, NAN if
 * nothing is extractable */
#define BS_COST_MIN_KWH	0.1

double bs_cost(bs_state_t *st, double extractable_kwh, double paid_eur, double delivered_kwh,
		double initial_price);

/* DC kWh at rest (the OCV) between soc s0 and s1 (0..1), the full
 * capacity cap_ah; negative if s1 < s0 */
double bs_energy_kwh(const bs_consts_t *c, double s0, double s1);

#endif /* INCLUDE_DOMOCTOPUS_BATSOC_H */

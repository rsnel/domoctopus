/* batplan.c - what the battery should do, from the command in the
 * database (like command_from_db) and the main fuses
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
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>
#include "batplan.h"

static const char *const bp_names[BP_COMMANDS] = {
	"IDLE", "CHARGE", "DISCHARGE", "ZERO", "NODISC", "NOCHRG"
};

int bp_command(const char *name) {
	if (!name) return -1;
	for (int i = 0; i < BP_COMMANDS; i++)
		if (!strcmp(name, bp_names[i])) return i;
	return -1;
}

const char *bp_command_name(int cmd) {
	if (cmd < 0 || cmd >= BP_COMMANDS) return "unknown";
	return bp_names[cmd];
}

const char *bp_mode_name(bp_mode_t m) {
	switch (m) {
		case BP_MODE_IDLE: return "Idle";
		case BP_MODE_ZERO: return "Zero Export";
		case BP_MODE_SETPOINT: return "Setpoint";
	}
	return "unknown";
}

static void add(char *reason, size_t size, const char *fmt, ...) {
	size_t n = strlen(reason);
	va_list ap;

	if (n + 1 >= size) return;
	va_start(ap, fmt);
	vsnprintf(reason + n, size - n, fmt, ap);
	va_end(ap);
}

void bp_plan(const bp_input_t *in, const bp_params_t *p, bp_plan_t *out,
		char *reason, size_t size) {
	int cmd = in->command, eff;
	double est = p->bias, req = 0, s;
	int low = in->soc <= p->soc_min || in->vbat <= p->vbat_min || !in->est_valid || in->est_low;

	memset(out, 0, sizeof(*out));
	if (size) reason[0] = '\0';
	out->lo = -INFINITY;
	out->hi = INFINITY;

	for (int k = 0; k < 3; k++) est += in->grid[k] + in->battery[k];

	if (cmd < 0) {
		add(reason, size, "command not recognized: IDLE");
		cmd = BP_IDLE;
	} else add(reason, size, "%s", bp_names[cmd]);
	eff = cmd;
	if (!in->meter_valid && eff != BP_IDLE) {
		add(reason, size, ", no energy meter: IDLE");
		eff = BP_IDLE;
	}
	if (!in->battery_valid && eff != BP_IDLE) {
		add(reason, size, ", no data of the battery: IDLE");
		eff = BP_IDLE;
	}

	switch (eff) {
		case BP_CHARGE:
			req = -p->max_power;
			break;
		case BP_DISCHARGE:
			req = p->max_power;
			break;
		case BP_ZERO:
			req = est;
			break;
		case BP_NOCHRG:
			req = est;
			if (req <= 0) {
				add(reason, size, ", loads and solar %.0f W would charge: IDLE", est);
				eff = BP_IDLE;
			} else eff = BP_ZERO;
			break;
		case BP_NODISC:
			req = est;
			if (req >= 0) {
				add(reason, size, ", loads and solar %.0f W would discharge: IDLE", est);
				eff = BP_IDLE;
			} else eff = BP_ZERO;
			break;
		default:
			eff = BP_IDLE;
	}

	if (eff != BP_IDLE && req >= 0 && low) {
		if (!in->est_valid) add(reason, size, ", no estimate of the state of charge: no discharge, IDLE");
		else if (in->est_low) add(reason, size, ", at the reserve (%.1f %%): IDLE", in->est_soc);
		else add(reason, size, ", battery low (BMS %.0f %%, %.2f V): IDLE", in->soc, in->vbat);
		eff = BP_IDLE;
	}

	// the drain took it below the reserve: charge a little, unless it
	// charges already
	if (in->keep && in->est_valid && in->keep_power > 0 && in->meter_valid &&
			in->battery_valid && !(eff != BP_IDLE && req < 0)) {
		add(reason, size, ", below the reserve (%.1f %%): CHARGE to keep it", in->est_soc);
		eff = BP_CHARGE;
		req = -in->keep_power;
		out->keep = 1;
	}

	out->effective = eff;
	if (eff == BP_ZERO) {
		out->mode = BP_MODE_ZERO;
		add(reason, size, ", zero export (loads and solar %.0f W)", est);
	} else if (eff == BP_IDLE) {
		out->mode = BP_MODE_IDLE;
		req = 0;
	} else {
		out->mode = BP_MODE_SETPOINT;
		add(reason, size, ", %.0f W", req);
	}
	out->setpoint = req;

	if (out->keep) snprintf(out->label, sizeof(out->label), "CHARGE (reserve)");
	else if (eff == BP_ZERO) {
		if (in->command == BP_NODISC || in->command == BP_NOCHRG)
			snprintf(out->label, sizeof(out->label), "%s (ZERO)", bp_names[in->command]);
		else snprintf(out->label, sizeof(out->label), "ZERO");
	} else if (in->command == BP_NODISC || in->command == BP_NOCHRG)
		snprintf(out->label, sizeof(out->label), "%s (IDLE)", bp_names[in->command]);
	else snprintf(out->label, sizeof(out->label), "%s", bp_names[eff]);

	// nothing known about the fuses, or about what the cluster does now
	if (!in->meter_valid || !in->battery_valid) return;

	for (int k = 0; k < 3; k++) {
		double other = in->grid[k] + in->battery[k];
		double pk = in->voltage[k]*in->allowed[k];
		double lo = 3*(other - pk), hi = 3*(other + pk);

		if (lo > out->lo) out->lo = lo;
		if (hi < out->hi) out->hi = hi;
	}

	// what the cluster would do (ZERO: the cluster can't go beyond its limit)
	s = req;
	if (s > p->limit) s = p->limit;
	if (s < -p->limit) s = -p->limit;

	if (out->lo > out->hi) {
		out->conflict = 1;
		s = (out->lo + out->hi)/2; // the overload spread evenly
		add(reason, size, "; fuses: no setpoint protects all phases (%.0f > %.0f W), %.0f W",
				out->lo, out->hi, s);
	} else if (s < out->lo) {
		s = out->lo;
		add(reason, size, "; fuses: at least %.0f W", s);
	} else if (s > out->hi) {
		s = out->hi;
		add(reason, size, "; fuses: at most %.0f W", s);
	} else return; // the plan is fine

	out->fuse = 1;
	if (s > p->limit) {
		s = p->limit;
		out->conflict = 1;
		add(reason, size, ", beyond the cluster: %.0f W", s);
	} else if (s < -p->limit) {
		s = -p->limit;
		out->conflict = 1;
		add(reason, size, ", beyond the cluster: %.0f W", s);
	}
	if (s > 0 && low) {
		s = 0;
		out->conflict = 1;
		add(reason, size, ", but the battery is low: 0 W");
	}
	out->setpoint = round(s);
	out->mode = out->setpoint == 0 && eff == BP_IDLE ? BP_MODE_IDLE : BP_MODE_SETPOINT;
}

double bp_derate(double max_power, double temp, double from, double to, double min_power) {
	double p;

	if (isnan(temp) || from >= to || temp <= from) return max_power;
	if (min_power > max_power) min_power = max_power;
	if (temp >= to) return min_power;
	p = max_power - (temp - from)/(to - from)*(max_power - min_power);
	p = floor(p/100)*100;
	return p < min_power ? min_power : p;
}

int bp_follow(int cmd, bp_follow_t follow, double power, double est, int *following) {
	// what the battery would do following the load: the load (DISCHARGE)
	// or the surplus (CHARGE), W
	double w = cmd == BP_DISCHARGE ? est : cmd == BP_CHARGE ? -est : NAN;

	if (follow == BP_FOLLOW_NONE || isnan(w) || isnan(est) || isnan(power)) {
		*following = 0;
		return cmd;
	}
	if (follow == BP_FOLLOW_FLOOR) {
		if (w > power + BP_FOLLOW_HYST) *following = 1;
		else if (w < power - BP_FOLLOW_HYST) *following = 0;
	} else {
		if (w < power - BP_FOLLOW_HYST) *following = 1;
		else if (w > power + BP_FOLLOW_HYST) *following = 0;
	}
	if (!*following) return cmd;
	return cmd == BP_DISCHARGE ? BP_NOCHRG : BP_NODISC;
}

const char *bp_follow_name(bp_follow_t follow) {
	return follow == BP_FOLLOW_FLOOR ? "at least" : follow == BP_FOLLOW_CAP ? "at most" : "";
}

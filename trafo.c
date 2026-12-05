/* trafo.c - a plausible transformer temperature from a sensor with a bad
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
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "trafo.h"

const trafo_param_t trafo_defaults = {
	.jump = TRAFO_JUMP, .jump_dt = TRAFO_JUMP_DT, .slave_diff = TRAFO_SLAVE_DIFF,
	.back = TRAFO_BACK, .quiet = TRAFO_QUIET, .rate = TRAFO_RATE, .margin = TRAFO_MARGIN,
	.resync = TRAFO_RESYNC, .stop = TRAFO_STOP,
};

void trafo_init(trafo_t *f, const trafo_param_t *p) {
	memset(f, 0, sizeof(*f));
	f->p = p ? *p : trafo_defaults;
	f->last_jump_t = -1;
}

static void trust(trafo_t *f, double t, double raw, double slaves) {
	f->good = raw;
	f->good_t = t;
	f->value = raw;
	if (!isnan(slaves)) {	// the offset of the master against the slaves
		double d = raw - slaves;
		if (f->offset_n < TRAFO_OFFSET_N) {
			f->offset_n++;
			f->offset += (d - f->offset)/f->offset_n;
		} else if (fabs(d - f->offset) < TRAFO_OFFSET_GATE) {
			// slowly (hours), and not with a drift of the reading
			f->offset += TRAFO_OFFSET_ALPHA*(d - f->offset);
		}
	}
}

int trafo_update(trafo_t *f, double t, double raw, double slaves) {
	int jump, ret = 0;
	double est = NAN;

	// exactly 0.0: the reading wasn't there (a dropout of the logger or
	// the inverter), not a temperature; and nonsense
	if (raw == 0 || isnan(raw) || raw < -40 || raw > 250) return 0;
	if (!isnan(slaves) && (slaves == 0 || slaves < -40 || slaves > 250)) slaves = NAN;

	if (!f->init) {
		f->init = 1;
		f->raw = raw;
		f->raw_t = t;
		if (!isnan(slaves) && fabs(raw - slaves) > f->p.slave_diff) {
			// no offset known yet, but this is far off
			f->suspect = 1;
			f->suspect_since = t;
			f->value = f->good = slaves;
			f->good_t = t;
			snprintf(f->reason, sizeof(f->reason), "%.1f K from the slaves at the start",
					raw - slaves);
			return 1;
		}
		trust(f, t, raw, slaves);
		return 0;
	}

	jump = t - f->raw_t <= f->p.jump_dt && fabs(raw - f->raw) > f->p.jump;
	if (jump) {
		f->jumps++;
		f->last_jump_t = t;
	}
	if (!isnan(slaves) && f->offset_n >= TRAFO_OFFSET_N) est = slaves + f->offset;

	if (!f->suspect) {
		if (jump) snprintf(f->reason, sizeof(f->reason), "a jump of %+.1f K in %.0f s",
				raw - f->raw, t - f->raw_t);
		else if (!isnan(est) && fabs(raw - est) > f->p.slave_diff)
			snprintf(f->reason, sizeof(f->reason), "%+.1f K from the slaves", raw - est);
		else {
			trust(f, t, raw, slaves);
			goto out;
		}
		f->suspect = 1;
		f->suspect_since = t;
		f->value = isnan(est) ? f->good : est;
		ret = 1;
		goto out;
	}

	// suspect: good again?
	if (!jump && !isnan(est) && fabs(raw - est) <= f->p.back) {
		f->suspect = 0;
		trust(f, t, raw, slaves);
		ret = -1;
	} else if (!jump && isnan(est) && t - f->last_jump_t >= f->p.quiet &&
			fabs(raw - f->good) <= f->p.margin + f->p.rate*(t - f->good_t)/60) {
		f->suspect = 0;
		trust(f, t, raw, slaves);
		ret = -1;
	} else if (isnan(est) && t - f->suspect_since >= f->p.resync) {
		f->suspect = 0;
		trust(f, t, raw, slaves);
		ret = -1;
	} else f->value = isnan(est) ? f->good : est;

out:
	f->raw = raw;
	f->raw_t = t;
	return ret;
}

int trafo_bumpy(const trafo_t *f, double t, double hold) {
	if (!f->init) return 0;
	return f->suspect || (f->jumps && t - f->last_jump_t < hold);
}

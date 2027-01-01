/* solaracct.c - where the solar energy went: the house, the battery,
 * the grid (directly or via the battery); see SOLAR_ACCOUNTING.md
 *
 * Copyright (C) 2027  Rik Snel <rik@snel.it>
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
#include <math.h>
#include <string.h>
#include "solaracct.h"

static double pos(double x) {
	return x > 0 ? x : 0;
}

static double min2(double a, double b) {
	return a < b ? a : b;
}

/* take want from the first, then the second; what they have not is
 * returned */
static double take(double want, double *first, double *second, double *from_first,
		double *from_second) {
	*from_first = min2(want, pos(*first));
	*first -= *from_first;
	want -= *from_first;
	*from_second = min2(want, pos(*second));
	*second -= *from_second;
	return want - *from_second;
}

void sa_step(sa_pool_t *p, const sa_quarter_t *q, sa_flows_t *f) {
	double pv = pos(q->pv), gin = pos(q->grid_in), gout = pos(q->grid_out);
	double bin = pos(q->bat_in), bout = pos(q->bat_out);
	double left, bat_house, bat_grid;

	memset(f, 0, sizeof(*f));
	f->usage = pos(pv + gin - gout + bout - bin);

	// the solar panels: the house, the battery, the grid
	f->pv_house = min2(pv, f->usage);
	left = pv - f->pv_house;
	f->pv_bat = min2(left, bin);
	left -= f->pv_bat;
	f->pv_grid = min2(left, gout);		/* (left <= gout by the balance) */
	f->grid_bat = bin - f->pv_bat;

	// the battery: what was exported and not solar (imported and exported
	// in one quarter: the meter's export, not what is left netted), the
	// rest to the house
	bat_grid = min2(bout, pos(gout - f->pv_grid));
	bat_house = bout - bat_grid;
	f->grid_house = pos(f->usage - f->pv_house - bat_house);

	if (!p->known) {
		// the start: what it held before this quarter, from the grid
		if (isnan(q->stored)) {
			// nothing known yet: by origin as if it were empty
			f->bat_house_grid = bat_house;
			f->bat_grid_grid = bat_grid;
			return;
		}
		p->solar = 0;
		p->grid = pos(q->stored - bin + bout);
		p->known = 1;
	}

	p->solar += f->pv_bat;
	p->grid += f->grid_bat;
	if (!isnan(q->stored)) {
		// the loss: what it held and got minus what it gave and holds
		double loss = p->solar + p->grid - bout - pos(q->stored);
		if (loss >= 0) take(loss, &p->solar, &p->grid, &f->loss_solar, &f->loss_grid);
		else {
			// it holds more than it got (the estimate): by the split
			double tot = p->solar + p->grid, s = tot > 0 ? p->solar/tot : 0;
			f->loss_solar = loss*s;
			f->loss_grid = loss - f->loss_solar;
			p->solar -= f->loss_solar;
			p->grid -= f->loss_grid;
		}
	}
	// what it had not (the estimate unknown): counted as from the grid
	f->bat_house_grid = take(bat_house, &p->solar, &p->grid, &f->bat_house_solar, &left);
	f->bat_house_grid += left;
	f->bat_grid_grid = take(bat_grid, &p->grid, &p->solar, &left, &f->bat_grid_solar);
	f->bat_grid_grid += left;
	p->solar = pos(p->solar);
	p->grid = pos(p->grid);
}

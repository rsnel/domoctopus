/* solaracct.h - where the solar energy went: the house, the battery,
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
#ifndef INCLUDE_DOMOCTOPUS_SOLARACCT_H
#define INCLUDE_DOMOCTOPUS_SOLARACCT_H 1

/* what the battery holds (kWh, as netload_stored: above the reserve),
 * split by where it came from; known 0: not yet (the first quarter with
 * a known netload_stored starts it, all of it counted as from the grid) */
typedef struct sa_pool_s {
	double solar, grid;
	int known;
} sa_pool_t;

/* one quarter of netload (kWh, AC; stored: at the end, NAN: unknown) */
typedef struct sa_quarter_s {
	double pv, grid_in, grid_out, bat_in, bat_out, stored;
} sa_quarter_t;

/* where it went in that quarter (kWh) */
typedef struct sa_flows_s {
	double usage;
	double pv_house, pv_bat, pv_grid;	/* the solar panels */
	double grid_house, grid_bat;		/* the grid (imported) */
	double bat_house_solar, bat_house_grid;	/* the battery to the house, */
	double bat_grid_solar, bat_grid_grid;	/* to the grid, by origin */
	double loss_solar, loss_grid;		/* battery loss by origin
						   (negative: it holds more
						   than it got, an error of
						   the estimate) */
} sa_flows_t;

/* one quarter: the flows, and the pool moved to its end; solar first to
 * the house, then into the battery, the rest exported; the battery's
 * loss first from its solar part, then what it gives the house from its
 * solar part first, what it exports from its grid part first */
void sa_step(sa_pool_t *p, const sa_quarter_t *q, sa_flows_t *f);

#endif /* INCLUDE_DOMOCTOPUS_SOLARACCT_H */

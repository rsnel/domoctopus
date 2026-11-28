/* cop.h - heating COP estimate of the Daikin 5MXM90N multisplit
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
#ifndef INCLUDE_DOMOCTOPUS_COP_H
#define INCLUDE_DOMOCTOPUS_COP_H 1

/* heating COP of the 5MXM90N with FTXP20 and FTXP25 indoor units;
 * n_active: indoor units running (0..5), t_out: outdoor temperature (°C),
 * load: fraction of its rated output each active unit asks for (1.0 heavy
 * demand, 0.5 maintaining), ftxp25_on: the FTXP25 is one of them (always
 * with 5); heat_kw and elec_kw (may be NULL) get the heat output (lower
 * than asked when the outdoor unit runs out of capacity) and the electric
 * input; returns the COP, 0 when nothing runs
 *
 * Only the 7 °C data is Daikin's (R32 MultiSplit brochure); the derating
 * with temperature, the Carnot shape and the defrost penalty are
 * estimates, a port of daikin_5mxm90n_cop.py */
double cop_5mxm90n(int n_active, double t_out, double load, int ftxp25_on,
		double *heat_kw, double *elec_kw);

#endif /* INCLUDE_DOMOCTOPUS_COP_H */

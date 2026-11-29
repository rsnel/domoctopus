/* cluster.h - the state of a Sunny Island cluster from its CAN bus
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
#ifndef INCLUDE_DOMOCTOPUS_CLUSTER_H
#define INCLUDE_DOMOCTOPUS_CLUSTER_H 1

#include <stdint.h>
#include <stddef.h>

/* The master sends two frames at 100 Hz (see candecode.c):
 * - 0x010, its command to the cluster: state (byte 0), inverters on and
 *   grid relays closed (byte 1), frequency setpoint (bytes 2-3, 1/256
 *   Hz), voltage setpoint (bytes 4-5, about 0.01 V), energy saving
 *   (byte 6), phase (byte 7)
 * - 0x070, the power reference: bytes 6-7 are half the effective
 *   setpoint of the cluster (the latched 40149 after 40151 = Act, with
 *   a ramp of a few seconds), + discharging; in energy saving mode it
 *   keeps its last value, it is not the setpoint then
 * and the slaves send 0x191/0x192 at 0.4 Hz: transformer and inverter
 * temperature in m°C (s32 each); the only place where the temperatures
 * of the slaves are available (not in the master's log, not in Modbus) */
#define CLUSTER_SLAVES 2
typedef struct cluster_s {
	int have_cmd, have_ref;		/* frames received */
	uint8_t cmd[8];			/* last 0x010 */
	int ref;			/* bytes 6-7 of the last 0x070 */
	int have_temp[CLUSTER_SLAVES];
	int32_t temp_tr[CLUSTER_SLAVES], temp_inv[CLUSTER_SLAVES];	/* m°C */
} cluster_t;

/* "0300..." (the data of a frame as hex, as the MQTT bridge sends it)
 * into data; returns the number of bytes, -1 if it is not hex or longer
 * than max */
int cluster_hex(const char *hex, uint8_t *data, int max);

/* a frame of the bus: id 0x010, 0x070, 0x191 or 0x192, others are
 * ignored; returns 1
 * if it was used, 0 if not, -1 if it is too short */
int cluster_frame(cluster_t *c, unsigned id, const uint8_t *data, int len);

/* the state as JSON (for domoctopus/<inverter>/cluster), without the
 * setpoints of frequency and voltage, which change all the time, if
 * with_setpoints is 0; the temperatures of the slaves (0.1 °C) as
 * "slave1": {"transformer_temp": .., "inverter_temp": ..}; returns the
 * length as snprintf() does, 0 if there are no frames of 0x010 yet */
int cluster_json(const cluster_t *c, int with_setpoints, char *buf, size_t size);

/* the power reference of the cluster in W (+ discharging): the
 * effective setpoint after 40151 = Act (ramping to a new 40149 in a few
 * seconds), the output of the master's own control otherwise; valid:
 * the cluster is active, on the grid and not in energy saving mode, else
 * the value is a leftover */
int cluster_power(const cluster_t *c);
int cluster_power_valid(const cluster_t *c);

/* the master runs the cluster in energy saving mode (0x010 byte 6) */
int cluster_energy_saving(const cluster_t *c);

#endif /* INCLUDE_DOMOCTOPUS_CLUSTER_H */

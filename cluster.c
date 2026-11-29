/* cluster.c - the state of a Sunny Island cluster from its CAN bus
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
#include <ctype.h>
#include "cluster.h"

#define CMD_STATE	0	/* 1 starting, 2 standby, 3 active */
#define CMD_BITS	1	/* bit 0 relays closed, bit 1 inverters on */
#define CMD_SAVING	6	/* 0x0F energy saving */
#define CMD_PHASE	7	/* 0x04 voltage up, 0x08 synchronising/on grid */

static int hexval(int ch) {
	if (ch >= '0' && ch <= '9') return ch - '0';
	ch = tolower(ch);
	if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
	return -1;
}

int cluster_hex(const char *hex, uint8_t *data, int max) {
	int n = 0;

	while (*hex) {
		int hi = hexval(hex[0]), lo = hi < 0 ? -1 : hexval(hex[1]);
		if (hi < 0 || lo < 0 || n == max) return -1;
		data[n++] = hi<<4 | lo;
		hex += 2;
	}

	return n;
}

int cluster_frame(cluster_t *c, unsigned id, const uint8_t *data, int len) {
	switch (id) {
		case 0x010:
			if (len < 8) return -1;
			memcpy(c->cmd, data, 8);
			c->have_cmd = 1;
			return 1;
		case 0x070:
			if (len < 8) return -1;
			c->ref = (int16_t)(data[6] | data[7]<<8);
			c->have_ref = 1;
			return 1;
		case 0x191:
		case 0x192:
			if (len < 8) return -1;
			c->temp_tr[id - 0x191] = (int32_t)((uint32_t)data[0] | (uint32_t)data[1]<<8 |
					(uint32_t)data[2]<<16 | (uint32_t)data[3]<<24);
			c->temp_inv[id - 0x191] = (int32_t)((uint32_t)data[4] | (uint32_t)data[5]<<8 |
					(uint32_t)data[6]<<16 | (uint32_t)data[7]<<24);
			c->have_temp[id - 0x191] = 1;
			return 1;
		default:
			return 0;
	}
}

static const char *state_name(const cluster_t *c) {
	switch (c->cmd[CMD_STATE]) {
		case 1: return "starting";
		case 2: return "standby";
		case 3: return "active";
		default: return "unknown";
	}
}

static const char *phase_name(const cluster_t *c) {
	if (c->cmd[CMD_BITS] & 0x01) return "on the grid";
	if (c->cmd[CMD_PHASE] & 0x08) return "synchronising";
	if (c->cmd[CMD_PHASE] & 0x04) return "voltage up";
	if (c->cmd[CMD_BITS] & 0x02) return "inverters on";
	return "inverters off";
}

int cluster_energy_saving(const cluster_t *c) {
	return c->cmd[CMD_SAVING] == 0x0F;
}

int cluster_power(const cluster_t *c) {
	return 2*c->ref;
}

int cluster_power_valid(const cluster_t *c) {
	return c->have_cmd && c->have_ref && c->cmd[CMD_STATE] == 3 &&
		(c->cmd[CMD_BITS] & 0x01) && !cluster_energy_saving(c);
}

int cluster_json(const cluster_t *c, int with_setpoints, char *buf, size_t size) {
	int n;

	if (!c->have_cmd) return 0;

	n = snprintf(buf, size, "{\"state\": \"%s\", \"phase\": \"%s\", "
			"\"energy_saving\": %s", state_name(c), phase_name(c),
			cluster_energy_saving(c) ? "true" : "false");
	if (c->have_ref && n >= 0 && (size_t)n < size)
		n += snprintf(buf + n, size - n, ", \"power\": %d, \"power_valid\": %s",
				cluster_power(c), cluster_power_valid(c) ? "true" : "false");
	if (with_setpoints && n >= 0 && (size_t)n < size)
		n += snprintf(buf + n, size - n, ", \"frequency_setpoint\": %.3f, "
				"\"voltage_setpoint\": %.2f",
				(c->cmd[2] | c->cmd[3]<<8)/256.0, (c->cmd[4] | c->cmd[5]<<8)/100.0);
	for (int i = 0; i < CLUSTER_SLAVES; i++) if (c->have_temp[i] && n >= 0 && (size_t)n < size)
		n += snprintf(buf + n, size - n, ", \"slave%d\": {\"transformer_temp\": %.1f, "
				"\"inverter_temp\": %.1f}", i + 1, c->temp_tr[i]/1000.0, c->temp_inv[i]/1000.0);
	if (n >= 0 && (size_t)n < size) n += snprintf(buf + n, size - n, "}");

	return n;
}

/* candecode.c - what we know about the frames on the cluster bus
 *
 * Copyright (C) 2026 Rik Snel <rik@snel.it>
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

/* bus: BMS <-> master <-> slave 1 <-> slave 2, three Sunny Islands and a
 * JK-BMS; little endian everywhere
 *
 * - 0x0n0..0x110, low digit 0: master (guessed)
 * - 0x031..0x201, low digit 1 or 2: slave 1 or 2, the same layout each
 * - 0x300..0x30a: Sunny Island to the battery (SMA battery protocol)
 * - 0x351..0x381: BMS, the Victron CAN-bus BMS protocol (verified against
 *   a public checker that decodes "according to the Victron Energy
 *   specifications" and the BYD reverse engineering, see below)
 * - 0x561: text, the debug output of the communication boards (Sunny
 *   Communication Board, K66, each with its own serial number); all three
 *   use this id, so while the slaves boot the lines of the three boards
 *   are interleaved character by character (cluster boot log); "TLC" is
 *   the link of a board with its own inverter (DSP, "TLC slave"), not
 *   with the cluster slaves (master boot log: "TLC-Slave now online" with
 *   the slaves off); the "Object LRI value" table is the 5 minute data
 *   logger
 * - 0x000, 0x700+n: CANopen NMT; at the cluster start the slaves send a
 *   boot-up (0x701/0x702 00) and the master answers with "start all
 *   nodes" (0x000 01 00); 0x7C0 05: node 0x40 operational (who?)
 * - 0x080+n: zero-length frames at 50 Hz for about 3 s during the cluster
 *   start, while 0x070 byte 4 is 6: phase synchronisation of the slaves?
 * - 0x580+n/0x600+n: CANopen SDO; at the cluster start the master writes
 *   about 60 parameters to each slave (nominal values, grid limits), and
 *   it sets the date (2D67) and time (2D68) of the slaves with it
 *
 * cluster start (button on the master, the slaves are off):
 *     0 s   only the BMS is on the bus (that does not wake the slaves)
 *   + 0     the master's communication board boots
 *   + 5.3   the master's DSP starts sending 0x010/0x070/0x001/0x020/0x110
 *   + 5.6   the communication boards of both slaves boot (woken by the
 *           master's frames, or by another wire in the cluster cable)
 *   + 8.6   0x300..0x30A to the battery (0x305 T bogus once), 0x060
 *   +10.7   the slave DSPs send 0x03n, 0x04n (own use ramps up to 28 W)
 *   +11.7   0x306 state 2, error 847, for 5 s
 *   +13     CANopen boot-up of the slaves, NMT start, SDO parameters
 *   +13.7   0x309 has the voltages of L2 and L3 (from the slaves)
 *   +15.4   0x070 byte 4 6, 0x081/0x082 at 50 Hz for 3 s
 *   +16     0x010 byte 0 1 -> 2
 *   +18.4   0x070 byte 4 0x14: cluster complete
 *
 * a field name with a ? is a guess */
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include "candecode.h"

static unsigned u16(const frame_t *f, int off) {
	return f->data[off] | f->data[off + 1]<<8;
}

static int s16(const frame_t *f, int off) {
	return (int16_t)u16(f, off);
}

static uint32_t u32(const frame_t *f, int off) {
	return u16(f, off) | (uint32_t)u16(f, off + 2)<<16;
}

static int32_t s32(const frame_t *f, int off) {
	return (int32_t)u32(f, off);
}

/* printable ASCII up to the first NUL */
static int ascii(const frame_t *f, char *buf, size_t size) {
	size_t n = 0;

	for (int i = 0; i < f->dlc && f->data[i] && n + 1 < size; i++)
		buf[n++] = isprint(f->data[i]) ? f->data[i] : '.';
	buf[n] = '\0';
	return n > 0;
}

/* --- slaves ------------------------------------------------------------ */

static int dec_volts(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "V1=%.3f V, V2=%.3f V", u32(f, 0)/1000.0, u32(f, 4)/1000.0);
}

static int dec_temps(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "T_t=%.3f °C, T_i=%.3f °C", s32(f, 0)/1000.0, s32(f, 4)/1000.0);
}

static int dec_freq_cur(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "f=%.3f Hz, I=%.3f A", u32(f, 0)/1000.0, s32(f, 4)/1000.0);
}

static int dec_2s32(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "%d %d", s32(f, 0), s32(f, 4));
}

static int dec_4s16(const frame_t *f, char *buf, size_t size) {
	int n = 0;

	for (int i = 0; i + 1 < f->dlc && (size_t)n < size; i += 2)
		n += snprintf(buf + n, size - n, "%s%d", i ? " " : "", s16(f, i));
	return n;
}

/* 0x010: bytes 2-3 the frequency in 1/256 Hz (12800 = 50.000 Hz just
 * after boot, 12772 = 49.89 Hz like 0x304); bytes 4-5 23683 (236.83 V?);
 * byte 6 0x00 while the cluster delivers, 0x0F in idle (energy saving),
 * it changes when 40805 switches (test2, test3); bit 4 of byte 1 is set
 * every 250 ms (a subcycle marker?); byte 0 is the cluster state, not
 * the number of units: 1 while the master starts (also with the slaves
 * on, until they are configured), 2 standby, 3 running; the low bits of
 * byte 1 (3) and bit 3 of byte 7 (0x0A instead of 0x02) are only set
 * while running */
static int dec_010(const frame_t *f, char *buf, size_t size) {
	// 0x00 also just after the boot, with the inverter not running
	const char *what = f->data[6] == 0x0F ? "energy saving" :
		f->data[6] == 0x00 ? "no energy saving" : "?";
	const char *state = f->data[0] == 1 ? "starting" : f->data[0] == 2 ? "standby" :
		f->data[0] == 3 ? "running" : "?";
	return snprintf(buf, size, "f=%.3f Hz?, state %u (%s?), byte 1 0x%02X, %d, "
			"byte 6 0x%02X (%s?), byte 7 0x%02X", u16(f, 2)/256.0,
			f->data[0], state, f->data[1], s16(f, 4), f->data[6], what,
			f->data[7]);
}

/* 0x070: bytes 6-7 follow the effective setpoint (33120, after 40151 =
 * Act), with a ramp of a few seconds, half the total: 1203 W ->
 * 598..600, 903 W -> 448 (test2, test3), 13800 W -> 6828, charging
 * -6939 (October), -9000 W -> -4489 (test4); it stays in idle; in
 * ZERO (40151 = Ina) the master's own controller sends its output here,
 * e.g. +190 for the house load; byte 4: bit 4 cluster complete (0x04/
 * 0x05 with the master alone and during the start, 0x06 while the slaves
 * synchronise, then 0x14), bit 0 alternates */
static int dec_070(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "%d, %d W total? (+: discharging), byte 4 0x%02X",
			s16(f, 6), 2*s16(f, 6), f->data[4]);
}

/* 0x03n: byte 0 4 while delivering, 0x0B in idle, 2 in standby (and
 * during the start); the other values change with the power
 * (measurements) */
static int dec_03n(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "state %u?, %d %d %d", f->data[0],
			s16(f, 2), s16(f, 4), s16(f, 6));
}

/* 0x1Dn: -380 W while the cluster delivered 1203 W, +2983 W charging at
 * 9000 W (test4), 22 W idle; the second
 * value went from about -213 to 0 at the same time (not Q in VAr: at
 * 0.14 A idle S is only about 30 VA) */
static int dec_pq(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "P=%d W? (+: charging), %d", s32(f, 0), s32(f, 4));
}

/* 0x20n: the first value is V*I of 0x18n/0x1Bn (459 at 230 V, 2.0 A;
 * 4573 at 228.2 V, 20.04 A in October): apparent power; the second 3
 * (idle) or 4 (delivering) */
static int dec_20n(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "S=%u VA?, state %u?", u32(f, 0), u16(f, 4));
}

/* 0x04n: word 0 is a bit more than the AC power: 175 at 150 W, 311 at
 * 279 W, about 4840 at 4600 W (October, ~95 %), -5 idle: DC power,
 * positive discharging; in standby 27-28 W, the own consumption (it
 * ramps up from 0 in a second when the slave starts) */
static int dec_04n(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "P_dc=%d W? (+: discharging), %d %d %d", s16(f, 0), s16(f, 2),
			s16(f, 4), s16(f, 6));
}

/* 0x060: 02 28, big endian 552 = 55.2 V like 0x306 and 0x351; after a
 * boot 02 1E = 54.2 V, again the same as 0x306 */
static int dec_volt_be(const frame_t *f, char *buf, size_t size) {
	if (f->dlc < 2) return 0;
	return snprintf(buf, size, "%.1f V", (f->data[0]<<8 | f->data[1])/10.0);
}

/* --- Sunny Island to the battery --------------------------------------- */

static int dec_ac(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "V=%.1f/%.1f/%.1f V, f=%.2f Hz",
			u16(f, 0)/10.0, u16(f, 2)/10.0, u16(f, 4)/10.0, u16(f, 6)/100.0);
}

static int dec_phases(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "L1 %d, L2 %d, L3 %d", s16(f, 0), s16(f, 2), s16(f, 4));
}

/* the first 0x305 after a boot has T=66.7 °C: the 67 °C maximum in the
 * daily data on restart days */
static int dec_si_bat(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "V=%.1f V, I=%.1f A (+: discharging), T=%.1f °C, SOC=%.1f %%",
			u16(f, 0)/10.0, s16(f, 2)/10.0, s16(f, 4)/10.0, u16(f, 6)/10.0);
}

static int dec_si_state(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "SOH=%u %%, charge procedure %u, state %u, error %u, "
			"charge voltage setpoint %.1f V", u16(f, 0), f->data[2],
			f->data[3], u16(f, 4), u16(f, 6)/10.0);
}

/* --- BMS: Victron CAN-bus BMS protocol --------------------------------- *
 *
 * verified (2026-11-29) against
 * - gist.github.com/dirkjanfaber/4fdecc859b1dab1377cb096ad5bf06f5: 0x351,
 *   0x355, 0x356 field layouts, mandatory 0x351/0x355/0x356/0x35A/0x35E/
 *   0x35F, optional 0x370-0x381
 * - github.com/dfch/BydCanProtocol: 0x35A bits, 0x35F, 0x360, 0x372-0x379
 * and against the data:
 * - 0x355 high res SOC is 0.01 % (2640 with SOC 26 %; the checker uses 1)
 * - 0x356 current: negative is discharging (-24.3 A while the Sunny
 *   Islands delivered 1203 W), the opposite of the Sunny Island's 0x305
 * - 0x35F bytes 4-5 is the available capacity: 826 Ah at SOC 26.3 % of
 *   3140 Ah (826), 653 at 21 % in October (659)
 * - 0x35A: 2 bits per item, 10 ok (AA per byte), 01 active; bytes 0-3
 *   alarms, 4-7 warnings */

static int dec_limits(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "charge V=%.1f V, charge I=%.1f A, discharge I=%.1f A, "
			"discharge V=%.1f V", u16(f, 0)/10.0, s16(f, 2)/10.0,
			s16(f, 4)/10.0, u16(f, 6)/10.0);
}

static int dec_soc(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "SOC=%u %%, SOH=%u %%, SOC=%.2f %%",
			u16(f, 0), u16(f, 2), u16(f, 4)/100.0);
}

static int dec_bms_bat(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "V=%.2f V, I=%.1f A (+: charging), T=%.1f °C",
			s16(f, 0)/100.0, s16(f, 2)/10.0, s16(f, 4)/10.0);
}

/* 2 bits per item, 01: active, 10: ok; bytes 0-3 alarms, 4-7 warnings */
static int dec_alarms(const frame_t *f, char *buf, size_t size) {
	int n = 0, active = 0;

	for (int i = 0; i < f->dlc; i++)
		for (int b = 0; b < 8; b += 2)
			if ((f->data[i]>>b & 3) == 1) {
				n += snprintf(buf + n, size - n, "%s%s %d.%d", active++ ? ", " : "",
						i < 4 ? "alarm" : "warning", i, b/2);
				if ((size_t)n >= size) return n;
			}
	if (!active) n = snprintf(buf, size, "no alarms, no warnings");
	return n;
}

static int dec_bat_info(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "product 0x%04X, firmware %u.%u, available %u Ah",
			u16(f, 0), f->data[2], f->data[3], u16(f, 4));
}

static int dec_modules(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "online %u, %u %u, offline %u",
			u16(f, 0), u16(f, 2), u16(f, 4), u16(f, 6));
}

static int dec_cells(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "cell V=%.3f..%.3f V, T=%.1f..%.1f °C",
			u16(f, 0)/1000.0, u16(f, 2)/1000.0,
			u16(f, 4) - 273.15, u16(f, 6) - 273.15);
}

static int dec_energy(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "charged %.1f kWh, discharged %.1f kWh",
			u32(f, 0)/10.0, u32(f, 4)/10.0);
}

static int dec_capacity(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "installed capacity %u Ah", u16(f, 0));
}

/* --- CANopen SDO ------------------------------------------------------- */

static int dec_sdo(const frame_t *f, char *buf, size_t size) {
	int cs = f->data[0], n;
	unsigned index = u16(f, 1), sub = f->data[3];
	int len = (cs & 0x01) ? 4 - (cs>>2 & 3) : 4;	// expedited with size

	if (f->dlc != 8) return snprintf(buf, size, "SDO, dlc %d?", f->dlc);

	switch (cs>>5) {
		case 1:		// download (write) request
			// the master sets the date and time of the slaves
			if (cs == 0x23 && index == 0x2D67 && sub == 0)
				return snprintf(buf, size, "write 2D67:00 := date %04u-%02u-%02u",
						u16(f, 6), f->data[5], f->data[4]);
			if (cs == 0x23 && index == 0x2D68 && sub == 0)
				return snprintf(buf, size, "write 2D68:00 := time %02u:%02u:%02u",
						f->data[6], f->data[5], f->data[4]);
			if (cs & 0x02) {
				uint32_t v = u32(f, 4) & (len == 4 ? 0xFFFFFFFFU : (1U<<8*len) - 1);
				return snprintf(buf, size, "write %04X:%02X := 0x%0*X (%u, %d bytes)",
						index, sub, 2*len, v, v, len);
			}
			return snprintf(buf, size, "write %04X:%02X, segmented, %u bytes",
					index, sub, u32(f, 4));
		case 3:		// download response
			return snprintf(buf, size, "write %04X:%02X ok", index, sub);
		case 2:
			// upload: request (cs 0x40) or response with data
			if (cs == 0x40) return snprintf(buf, size, "read %04X:%02X", index, sub);
			if (cs & 0x02) {
				uint32_t v = u32(f, 4) & (len == 4 ? 0xFFFFFFFFU : (1U<<8*len) - 1);
				return snprintf(buf, size, "read %04X:%02X = 0x%0*X (%u)",
						index, sub, 2*len, v, v);
			}
			return snprintf(buf, size, "read %04X:%02X, segmented, %u bytes",
					index, sub, u32(f, 4));
		case 4:
			return snprintf(buf, size, "abort %04X:%02X, code 0x%08X", index, sub, u32(f, 4));
		default:
			n = snprintf(buf, size, "SDO cs 0x%02X %04X:%02X", cs, index, sub);
			return n;
	}
}

/* --- CANopen NMT ------------------------------------------------------- */

static int dec_nmt(const frame_t *f, char *buf, size_t size) {
	static const char *cmd[256] = { [1] = "start", [2] = "stop",
		[0x80] = "pre-operational", [0x81] = "reset", [0x82] = "reset comm" };

	if (f->dlc != 2) return 0;
	if (f->data[1]) return snprintf(buf, size, "%s node %u",
			cmd[f->data[0]] ? cmd[f->data[0]] : "?", f->data[1]);
	return snprintf(buf, size, "%s all nodes",
			cmd[f->data[0]] ? cmd[f->data[0]] : "?");
}

static int dec_heartbeat(const frame_t *f, char *buf, size_t size) {
	static const char *state[256] = { [0] = "boot-up", [4] = "stopped",
		[5] = "operational", [0x7F] = "pre-operational" };

	if (f->dlc != 1) return 0;
	return snprintf(buf, size, "node %u %s", f->id & 0x7F,
			state[f->data[0]] ? state[f->data[0]] : "?");
}

/* --- the table --------------------------------------------------------- */

typedef struct known_s {
	uint32_t id, mask;	/* matches if (frame id & mask) == id */
	const char *sender;	/* %d: the low digit of the id (the node) */
	const char *name;
	int flags;
	int (*decode)(const frame_t*, char*, size_t);
} known_t;

static const known_t known[] = {
	/* slaves, low digit 1 or 2 */
	{ 0x030, 0x7F0, "SLV%d", "100 Hz", 0, dec_03n },
	{ 0x040, 0x7F0, "SLV%d", "DC power?", 0, dec_04n },
	{ 0x180, 0x7F0, "SLV%d", "AC voltages", 0, dec_volts },
	{ 0x190, 0x7F0, "SLV%d", "temperatures", 0, dec_temps },
	{ 0x1A0, 0x7F0, "SLV%d", NULL, 0, dec_2s32 },
	{ 0x1B0, 0x7F0, "SLV%d", "frequency, current", 0, dec_freq_cur },
	{ 0x1C0, 0x7F0, "SLV%d", NULL, 0, dec_2s32 },
	{ 0x1D0, 0x7F0, "SLV%d", "AC power?", 0, dec_pq },
	// second value: steps of 100, survives a power cycle (29046500 and
	// 27404000): a lifetime counter, operating time in s?
	{ 0x1E0, 0x7F0, "SLV%d", NULL, 0, dec_2s32 },
	{ 0x1F0, 0x7F0, "SLV%d", "follows the load?", 0, dec_2s32 },
	{ 0x200, 0x7F0, "SLV%d", NULL, 0, dec_20n },

	/* low digit 0, probably the master */
	{ 0x010, 0x7FF, "MSTR?", "100 Hz", 0, dec_010 },
	{ 0x020, 0x7FF, "MSTR?", NULL, 0, dec_4s16 },
	{ 0x060, 0x7FF, "MSTR", "charge voltage setpoint", 0, dec_volt_be },
	{ 0x070, 0x7FF, "MSTR?", "power reference?", 0, dec_070 },
	{ 0x110, 0x7FF, "MSTR?", NULL, 0, dec_4s16 },

	/* Sunny Island to the battery */
	{ 0x300, 0x7FF, "MSTR?", "per phase?", 0, dec_phases },
	{ 0x301, 0x7FF, "MSTR?", "per phase?", 0, dec_phases },
	{ 0x302, 0x7FF, "MSTR?", "per phase?", 0, dec_phases },
	{ 0x303, 0x7FF, "MSTR?", "per phase?", 0, dec_phases },
	{ 0x304, 0x7FF, "MSTR?", "AC (inverter?)", 0, dec_ac },
	{ 0x305, 0x7FF, "MSTR", "battery", 0, dec_si_bat },
	{ 0x306, 0x7FF, "MSTR", "state", 0, dec_si_state },
	{ 0x307, 0x7FF, "MSTR?", NULL, 0, dec_4s16 },
	{ 0x308, 0x7FF, "MSTR?", "per phase?", 0, dec_phases },
	{ 0x309, 0x7FF, "MSTR?", "AC (grid?)", 0, dec_ac },
	{ 0x30A, 0x7FF, "MSTR?", "per phase?", 0, dec_phases },

	/* BMS */
	{ 0x351, 0x7FF, "BMS", "limits", 0, dec_limits },
	{ 0x355, 0x7FF, "BMS", "state of charge", 0, dec_soc },
	{ 0x356, 0x7FF, "BMS", "battery", 0, dec_bms_bat },
	{ 0x35A, 0x7FF, "BMS", "alarms", 0, dec_alarms },
	{ 0x35E, 0x7FF, "BMS", "manufacturer", 0, ascii },
	{ 0x35F, 0x7FF, "BMS", "battery info", 0, dec_bat_info },
	{ 0x360, 0x7FF, "BMS", "always 0", 0, dec_4s16 },
	{ 0x370, 0x7FF, "BMS", "name", 0, ascii },
	{ 0x371, 0x7FF, "BMS", "name, part 2", 0, ascii },
	{ 0x372, 0x7FF, "BMS", "batteries", 0, dec_modules },
	{ 0x373, 0x7FF, "BMS", "cell extremes", 0, dec_cells },
	{ 0x374, 0x7FF, "BMS", "lowest cell V", 0, ascii },
	{ 0x375, 0x7FF, "BMS", "highest cell V", 0, ascii },
	{ 0x376, 0x7FF, "BMS", "lowest cell T", 0, ascii },
	{ 0x377, 0x7FF, "BMS", "highest cell T", 0, ascii },
	{ 0x378, 0x7FF, "BMS", "energy", 0, dec_energy },
	{ 0x379, 0x7FF, "BMS", "capacity", 0, dec_capacity },
	{ 0x380, 0x7FF, "BMS", "serial 1", 0, ascii },
	{ 0x381, 0x7FF, "BMS", "serial 2", 0, ascii },

	/* CANopen */
	{ 0x000, 0x7FF, "MSTR?", "NMT", CAN_EVENT, dec_nmt },
	{ 0x080, 0x7F0, "?", "sync? for node %d (start)", 0, NULL },
	{ 0x700, 0x780, "SLV%d", "heartbeat", CAN_EVENT, dec_heartbeat },
	{ 0x7C0, 0x7FF, "?", "heartbeat", CAN_EVENT, dec_heartbeat },

	/* text and SDO */
	{ 0x561, 0x7FF, "MSTR", "text", CAN_TEXT, ascii },
	{ 0x580, 0x780, "SLV%d", "SDO response", CAN_EVENT, dec_sdo },
	{ 0x600, 0x780, "MSTR", "SDO to SLV%d", CAN_EVENT, dec_sdo },
};

static const known_t *lookup(const frame_t *f) {
	if (f->extended) return NULL;
	for (size_t i = 0; i < sizeof(known)/sizeof(*known); i++)
		if ((f->id & known[i].mask) == known[i].id) return &known[i];
	return NULL;
}

void can_info(const frame_t *f, can_info_t *info) {
	const known_t *k = lookup(f);
	int node = f->id & ~(k ? k->mask : 0x7FF);

	memset(info, 0, sizeof(*info));
	if (!k) {
		snprintf(info->sender, sizeof(info->sender), "UNK");
		return;
	}

	snprintf(info->sender, sizeof(info->sender), k->sender, node);
	if (k->name) snprintf(info->name, sizeof(info->name), k->name, node);
	info->flags = k->flags;
}

const char *can_decode(const frame_t *f, char *buf, size_t size) {
	const known_t *k = lookup(f);

	*buf = '\0';
	if (!k || !k->decode || f->rtr || !k->decode(f, buf, size)) *buf = '\0';
	return buf;
}

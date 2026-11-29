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
 * - serial numbers (master 3012345678, slave 1 3012345674, slave 2
 *   3012345677, Modbus 30057/40783/40785) are in no frame of the
 *   captures, not even 24 bits of them; only in the text of 0x561 (each
 *   communication board: "ODBWA API: Found 0x0172_<serial> ... for own
 *   ODB Address", "NBNS0=SMA<serial>"); the master knows the slaves by
 *   node number (1 = L2, 2 = L3), probably assigned once by serial number
 *   in the installation assistant and stored in the slaves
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
 * going on the grid (button on the master until the beep), all through
 * the 100 Hz 0x010, no SDO or NMT:
 *     0 s   0x010 byte 0 2 -> 3
 *   + 0.4   the slaves go to state 3 (each on its own: the click that is
 *           not synchronous)
 *   + 0.8   the inverters ramp up to 230.0 V, 50.000 Hz in 2 s, relays
 *           to the grid open (0x18n/0x304 inverter side, 0x309 grid)
 *   + 2     0x010 byte 7 0x04; then the master waits (here 47 s), with
 *           nothing on the bus that ends the wait: a timer in the master
 *   +50.3   0x010 byte 7 0x0A: voltage setpoint up to the grid voltage,
 *           frequency setpoint 0.1 Hz below the grid (slip)
 *   +61.6   phases match: 0x010 byte 1 bit 0, both slaves set their relay
 *           bit in the same 2 ms (the synchronous click), state 4, 0x070
 *           starts to carry the power reference, event 10061
 * going off the grid (the same button): SDO 2D6F := 1 to both slaves,
 * 0.3 s later 0x010 state 2, the slaves open their relays within 8 ms,
 * the inverter voltages decay in 1.3 s; 0x070 keeps its last value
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

/* 0x18n: first the inverter side (0 in standby, ramps up in 2 s at the
 * soft start, decays in ~1.3 s at the stop), then the grid side */
static int dec_volts(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "inverter %.3f V, grid %.3f V", u32(f, 0)/1000.0,
			u32(f, 4)/1000.0);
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

/* 0x010, the master's command to the cluster, 100 Hz (activate and
 * deactivate logs):
 * - byte 0: cluster state: 1 the master starts (also with the slaves on,
 *   until they are configured), 2 standby, 3 active (from the button
 *   press: soft start, waiting, synchronising, on the grid)
 * - byte 1: bit 1 inverters on (bridges run), bit 0 grid relays closed
 *   (all slaves close in the same 2 ms: the synchronous click), bit 4 set
 *   every 250 ms, bit 7 once at the start
 * - bytes 2-3: frequency setpoint in 1/256 Hz: the slaves run at exactly
 *   this frequency before the grid relays close (0x1Bn: 49.88 Hz when it
 *   is 12769); 12800 = 50.000 Hz in standby and while waiting; to
 *   synchronise the master sets it about 0.1 Hz below the grid, so the
 *   phase slips through the grid phase once per ~10 s; on the grid it
 *   stays below the grid frequency with a sawtooth (power control?)
 * - bytes 4-5: voltage setpoint, about 0.01 V but ~3 % above the
 *   measured voltage (23712 at 230.0 V); raised to the grid voltage
 *   before closing
 * - byte 6: 0x00 normal, 0x0F energy saving (changes with 40805, but only
 *   while 40151 = Act: with Ina (the cluster's own self-consumption
 *   control) 40805 = On is ignored, it decides on energy saving itself)
 * - byte 7: 0x02 standby, 0x04 voltage built up (island at the nominal
 *   230 V / 50 Hz, relays open), 0x0A synchronising and on the grid
 *
 * When the synchronous click comes (three stop/start runs, 2026-11-29,
 * CAN at full rate next to the 1 s log of the master):
 * - 0x04 -> 0x0A (synchronise) waits for a reconnection timer: 64.2-64.3 s
 *   after the cluster went to standby (byte 0 = 2: after a stop, or after
 *   the master booted); a start later than that goes on to 0x0A at once
 *   (0x04 for 30 ms instead of 3 or 17 s): the reconnection time after
 *   grid fault (1.00 min in the parameter export, SDO 2E53 := 60) plus
 *   ~4 s
 * - in 0x0A the frequency goes to the measured grid frequency - 0.10 Hz
 *   (grid 49.99 -> 49.89, grid 49.97 -> 49.875) in ~2.5 s; each unit sets
 *   its amplitude to its own grid phase (0x304 against 0x309: within
 *   0.5-1 V per phase)
 * - the master closes at a fixed point of the slip: 10.3-13.7 s after the
 *   start of 0x0A, but always 10-26 degrees (0.3-0.7 s) before the
 *   maximum of a quantity of the slaves that follows the phase difference
 *   (0x04n bytes 2-3, 3..12 with the relays open, one period per slip
 *   cycle): the closing is phase controlled, at about the same phase
 *   each time; nothing from the slaves changes before it (no "ready"
 *   frame): the master decides alone (it measures L1 inverter and grid
 *   itself) and the slaves follow the bit within 3 ms (0x03n byte 1 bit 2)
 * - 0x010 is sent with the master's crystal (99.99 Hz, also while the
 *   inverters run at 49.88 Hz), so CAN carries no phase: that is the job
 *   of the separate SYNC pair of the ComSync cable (pins 3/6)
 * - in parallel the master downloads ~70 parameters into both slaves by
 *   SDO (nominal values, droops, EN 50549 grid monitoring, matched
 *   against the parameter export in CAN.md); the click
 *   is not tied to its end (run 1 and 2 during it, run 3 11 s after it) */
static int dec_010(const frame_t *f, char *buf, size_t size) {
	const char *what = f->data[6] == 0x0F ? ", energy saving" : "";
	const char *state = f->data[0] == 1 ? "starting" : f->data[0] == 2 ? "standby" :
		f->data[0] == 3 ? "active" : "?";
	const char *phase = (f->data[1] & 0x01) ? "on the grid" :
		f->data[7] & 0x08 ? "synchronising" : f->data[7] & 0x04 ? "voltage up" :
		(f->data[1] & 0x02) ? "inverters on" : "inverters off";
	return snprintf(buf, size, "state %u (%s, %s%s), f=%.3f Hz, V=%.2f, "
			"bytes 1/7 0x%02X/0x%02X", f->data[0], state, phase, what,
			u16(f, 2)/256.0, u16(f, 4)/100.0, f->data[1], f->data[7]);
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

/* 0x03n: byte 0 the state of the slave: 2 standby, 3 inverter on but
 * not on the grid (soft start, waiting, synchronising; 9/0x0A briefly
 * before), 4 on the grid, 0x0B energy saving (0x0B/0x0D briefly when the
 * relays close); byte 1 bit 2 (0x24 instead of 0x20) grid relay closed,
 * set in the same 2 ms by both slaves after the master's 0x010; bytes
 * 2-3 0x8001 (invalid) when the inverter is off, the other values change
 * with the power */
static int dec_03n(const frame_t *f, char *buf, size_t size) {
	const char *st = f->data[0] == 2 ? "standby" : f->data[0] == 3 ? "off grid" :
		f->data[0] == 4 ? "on the grid" : f->data[0] == 0x0B ? "energy saving" : "?";
	return snprintf(buf, size, "state %u (%s?), relay %s, %d %d %d", f->data[0], st,
			(f->data[1] & 0x04) ? "closed" : "open", s16(f, 2), s16(f, 4), s16(f, 6));
}

/* 0x1Dn: -380 W while the cluster delivered 1203 W, +2983 W charging at
 * 9000 W (test4), 22 W idle; the second
 * value went from about -213 to 0 at the same time (not Q in VAr: at
 * 0.14 A idle S is only about 30 VA) */
static int dec_pq(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "P=%d W? (+: charging), %d", s32(f, 0), s32(f, 4));
}

static int dec_pq_1f(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "P=%d W (+: discharging), Q=%d var", s32(f, 0), s32(f, 4));
}

/* 0x20n: the first value is V*I of 0x18n/0x1Bn (459 at 230 V, 2.0 A;
 * 4573 at 228.2 V, 20.04 A in October): apparent power; the second 3
 * (inverter off) or 4 (inverter on, also before the relays close) */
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
 * boot 02 1E = 54.2 V, again the same as 0x306; 54.2 V in standby,
 * 55.2 V a second after the cluster goes on the grid */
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

static int dec_meter(const frame_t *f, char *buf, size_t size) {
	return snprintf(buf, size, "grid import %d W, export %d W (100 W steps)",
			100*s16(f, 2), 100*s16(f, 4));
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

/* --- event messages (the "Evt(kommend)" lines on 0x561) ----------------- */

/* event codes and their short text, from the operating manual
 * SI44M-80H-13-BE-en-15, section 14.2 "Event Messages" */
static const struct { unsigned code; const char *text; } events[] = {
	{ 204, "Grid incident" },
	{ 301, "Rise-in-voltage protection" },
	{ 405, "External grid disconnection due to undesired electrical island" },
	{ 505, "Grid incident" },
	{ 803, "Grid incident" },
	{ 1304, "Grid connection installation error" },
	{ 1402, "Grid incident" },
	{ 1403, "Grid incident" },
	{ 1404, "Grid incident" },
	{ 1405, "Grid incident" },
	{ 1407, "Grid incident" },
	{ 1408, "Grid incident" },
	{ 1409, "Grid incident" },
	{ 1410, "Grid incident" },
	{ 1411, "Grid incident" },
	{ 1412, "Grid incident" },
	{ 1413, "Grid incident" },
	{ 1415, "Grid incident" },
	{ 1416, "Grid incident" },
	{ 1601, "Automatic generator start due to set criteria, e.g. battery state of charge" },
	{ 1602, "Automatic generator stop due to set criteria, e.g. battery state of charge" },
	{ 1603, "Manual generator start" },
	{ 1604, "Manual generator stop" },
	{ 1605, "Manual error acknowledgment of generator error" },
	{ 1606, "Generator requested" },
	{ 1607, "Generator started in current-controlled operation" },
	{ 1608, "Generator stopped in current-controlled operation" },
	{ 1609, "Grid request due to low battery state of charge" },
	{ 1610, "Release of grid disconnection due to sufficient battery state of charge" },
	{ 1611, "Grid request due to power limit being exceeded" },
	{ 1612, "Grid disconnection release as power limit not reached" },
	{ 1613, "Manual grid request" },
	{ 1614, "Manual grid disconnection release" },
	{ 1615, "Locking of generator due to excessive connect. processes" },
	{ 1616, "Synchronization not executed" },
	{ 1701, "Automatic frequency control intervenes" },
	{ 1702, "Automatic frequency control ends" },
	{ 1704, "Generator operation not possible" },
	{ 1705, "No valid grid voltage for requested grid operation" },
	{ 1706, "System failure" },
	{ 1707, "Stand-alone grid" },
	{ 1708, "Stand-alone grid" },
	{ 1709, "Stand-alone grid" },
	{ 1710, "Stand-alone grid" },
	{ 1711, "Stand-alone grid" },
	{ 1712, "Stand-alone grid" },
	{ 1713, "System failure" },
	{ 3809, "Overcurrent in inverter bridge at line conductor Lxx" },
	{ 6316, "Device fault" },
	{ 6463, "Device fault" },
	{ 6465, "Device fault" },
	{ 6466, "System failure" },
	{ 6609, "Overload" },
	{ 6610, "Overload" },
	{ 6612, "Overload" },
	{ 6613, "Overload" },
	{ 6614, "Overload" },
	{ 6615, "Overload" },
	{ 6616, "Overload" },
	{ 7002, "Fan sensor error permanently on" },
	{ 7003, "There is a short circuit or cable break at a temperature sensor of the device at line conductor" },
	{ 7010, "Short circuit battery temp. sensor > Check sensor status and function" },
	{ 7011, "Cable break battery temp. sensor > Check sensor status and function" },
	{ 7101, "SD memory card defective" },
	{ 7102, "Parameter file not found or defective" },
	{ 7105, "Parameter setting failed" },
	{ 7106, "Update file defective" },
	{ 7110, "No update file found" },
	{ 7112, "Update file successfully copied" },
	{ 7113, "The memory card is full or write-protected" },
	{ 7303, "Host computer update failed" },
	{ 7320, "The device was successfully updated" },
	{ 7329, "Condition test successful" },
	{ 7330, "Condition test failed" },
	{ 7331, "Update transport started" },
	{ 7332, "Update transport successful" },
	{ 7333, "Update transport failed" },
	{ 7341, "Update Bootloader" },
	{ 7342, "Update Bootloader failed" },
	{ 7345, "Master starts firmware update of cluster" },
	{ 7347, "Incompatible file" },
	{ 7348, "Incorrect file format" },
	{ 7349, "Incorrect login rights for configuration file" },
	{ 7350, "Transfer of a configuration file has started" },
	{ 7351, "Update Wi-Fi" },
	{ 7352, "Update of Wi-Fi not successful" },
	{ 7353, "Update time zone database" },
	{ 7354, "Update of time zone database not successful" },
	{ 7355, "Update WebUI" },
	{ 7356, "Update of the WebUI not successful" },
	{ 7601, "Communication impaired > Communication error IPC" },
	{ 7602, "Communication failure" },
	{ 7608, "Communication failure" },
	{ 7609, "Communication failure" },
	{ 7611, "Communication failure" },
	{ 7613, "CAN communication with energy meter is faulty." },
	{ 7616, "Communication failure" },
	{ 7617, "Communication with MC-BOX interrupted" },
	{ 7618, "Communication failure" },
	{ 7619, "Communication fault with meter unit" },
	{ 7620, "Communication with grid power meter faulty" },
	{ 7716, "Section switch does not open" },
	{ 7717, "Device fault" },
	{ 7718, "Device fault" },
	{ 7719, "Plausibility check MC-BOX failed" },
	{ 8003, "Derating occurred" },
	{ 8101, "Communication failure" },
	{ 8609, "A slave is in error state, cluster is stopped" },
	{ 8611, "Error in the cluster configuration" },
	{ 8612, "No message from cluster master (only slave)" },
	{ 8613, "Cluster incomplete" },
	{ 8615, "Box encoding does not correspond to software settings" },
	{ 8616, "Cluster incomplete" },
	{ 8617, "Extension clusters have a country data set configured that is different to that of the" },
	{ 8618, "System failure" },
	{ 8619, "Tie contactor or tie switch does not open." },
	{ 8620, "System failure" },
	{ 8706, "System control: Setpoint spec. activated" },
	{ 8707, "System control: Setpoint spec. deactivated" },
	{ 8716, "Inverter switches to energy saving mode because battery range reached" },
	{ 9002, "SMA Grid Guard code invalid" },
	{ 9003, "Grid parameters locked" },
	{ 9301, "Reset battery management due to new battery" },
	{ 9308, "Battery error" },
	{ 9313, "Battery error" },
	{ 9314, "Battery error" },
	{ 9318, "Emergency charge" },
	{ 9319, "Status change to battery float charge" },
	{ 9320, "Status change to battery boost charge" },
	{ 9321, "Status change to battery full charge" },
	{ 9324, "Battery error" },
	{ 9325, "Battery error" },
	{ 9326, "Battery error" },
	{ 9331, "Battery error" },
	{ 9332, "Battery error" },
	{ 9333, "Battery error" },
	{ 9341, "Status change to battery equalization charge" },
	{ 9362, "Battery error" },
	{ 9397, "Equalization charge interrupted" },
	{ 9401, "Energy saving mode of slaves in single-phase parallel operation" },
	{ 9402, "Energy saving at the grid" },
	{ 9403, "Energy saving mode start" },
	{ 9404, "Energy saving mode stop" },
	{ 9601, "Digital input at [xx] has changed its status to [xx]" },
	{ 10001, "Parallel grid operation" },
	{ 10003, "Operation status" },
	{ 10004, "Cold start status" },
	{ 10006, "Startup status" },
	{ 10007, "Stop status" },
	{ 10010, "Restart diagnosis system in device" },
	{ 10060, "Operation at generator (at external input)" },
	{ 10061, "Feeding network op (at external input)" },
	{ 10100, "Parameter [xx] set successfully. [xx] to [xx]" },
	{ 10101, "Setting of parameter [xx] failed. |xx| to |xx|" },
	{ 10102, "Parameter [xx] set successfully. |xx| to |xx|" },
	{ 10103, "Setting of parameter [xx] failed. |xx| to |xx|" },
	{ 10108, "Time adjusted / old time" },
	{ 10109, "Time adjusted / new time" },
	{ 10110, "Time synchronization failed: |xx|" },
	{ 10114, "No time information could be called up from the set NTP server." },
	{ 10117, "Invalid date > Set time and date" },
	{ 10118, "Parameter upload successfully performed" },
	{ 10121, "Setting of parameter [xx] failed. Device must be stopped first" },
	{ 10122, "Setting of parameter Lxx failed. Installation assistant must be started" },
	{ 10248, "Network busy > Network overloaded" },
	{ 10249, "The network is busy. Data exchange between the devices is not at an optimum and is greatly" },
	{ 10250, "Package error rate [ok / high]" },
	{ 10251, "Communication status goes to [OK / Warning / Error / Not connected]" },
	{ 10252, "Communication impaired" },
	{ 10253, "Connection speed goes to [100 Mbit / 10 Mbit]" },
	{ 10254, "Duplex mode goes to [Full / Half]" },
	{ 10255, "Network load OK" },
	{ 10282, "[User group]-Login via [protocol] locked" },
	{ 10283, "Wi-Fi module faulty" },
	{ 10284, "No Wi-Fi connection possible" },
	{ 10285, "Wi-Fi connection established" },
	{ 10286, "Wi-Fi connection lost" },
	{ 10287, "Wi-Fi module detected" },
	{ 10339, "Webconnect enabled" },
	{ 10340, "Webconnect disabled" },
	{ 10414, "Shutdown due to fault" },
	{ 10415, "Automatic start" },
	{ 10416, "Manual start (change-over from standby to op)" },
	{ 10417, "Manual stop (change-over from op to standby)" },
	{ 10418, "Ext. start via system control (chg-over from op to standby)" },
	{ 10419, "Ext. stop via system control (chg-over from op to standby)" },
	{ 10420, "Self-consumption control was started" },
	{ 10421, "Self-consumption control was stopped" },
	{ 10422, "Only charging operation in self-consumption mode" },
	{ 10423, "Full or equalization charge with active increased self-consumption" },
	{ 10424, "Switch back to increased self-consumption after completion of full or equalization" },
	{ 10425, "The device switches off" },
	{ 10426, "Multifunction relay [xx] of device at Lxx is [xx]" },
	{ 10427, "Transfer relay [xx] of device at Lxx is [xx]" },
	{ 10428, "Event [xx] of process interface" },
	{ 10429, "Message from process interface: [xx]" },
	{ 10517, "Dynamic active power limitation started." },
	{ 10518, "Dynamic active power limitation terminated." },
	{ 10520, "Supplied power: [xx] W (permitted value: [xx] W)" },
	{ 10521, "Active power was limited today for [xx] minutes." },
	{ 10528, "System password of the connected device |xx| invalid" },
	{ 10704, "The current sensor is not connected, not available or defective" },
	{ 27103, "Set parameter" },
	{ 27104, "Parameters set successfully" },
	{ 27107, "Update file OK" },
	{ 27108, "SD memory card is read" },
	{ 27109, "No new update SD memory card" },
	{ 27301, "Update communication" },
	{ 27302, "Update main CPU" },
	{ 27312, "Update completed" },
	{ 29001, "Grid Guard code valid" },
	{ 29004, "Grid parameter unchanged" },
};

const char *can_event_text(unsigned code) {
	for (size_t i = 0; i < sizeof(events)/sizeof(*events); i++)
		if (events[i].code == code) return events[i].text;
	return NULL;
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
	{ 0x030, 0x7F0, "SLV%d", "state", 0, dec_03n },
	{ 0x040, 0x7F0, "SLV%d", "DC power?", 0, dec_04n },
	{ 0x180, 0x7F0, "SLV%d", "AC voltages", 0, dec_volts },
	// transformer, inverter temperature (the slaves' temperatures are
	// in neither the 1 s log of the master nor Modbus)
	{ 0x190, 0x7F0, "SLV%d", "temperatures", 0, dec_temps },
	{ 0x1A0, 0x7F0, "SLV%d", NULL, 0, dec_2s32 },
	{ 0x1B0, 0x7F0, "SLV%d", "frequency, current", 0, dec_freq_cur },
	{ 0x1C0, 0x7F0, "SLV%d", NULL, 0, dec_2s32 },
	{ 0x1D0, 0x7F0, "SLV%d", "AC power?", 0, dec_pq },
	// first value: grid-side current in mA (ExtGridMs.A.phsB/C of the
	// master's 1 s log); second value: steps of 100, survives a power
	// cycle (29046500 and 27404000): a lifetime counter, operating time?
	{ 0x1E0, 0x7F0, "SLV%d", "grid current mA, counter", 0, dec_2s32 },
	// P and Q of the slave's phase, the same as GridMs.W/VAr.phsB/C in
	// the 1 s log of the master (-1031 W, -222 var while charging 3100 W)
	{ 0x1F0, 0x7F0, "SLV%d", "AC P, Q", 0, dec_pq_1f },
	{ 0x200, 0x7F0, "SLV%d", NULL, 0, dec_20n },

	/* low digit 0, probably the master */
	{ 0x010, 0x7FF, "MSTR", "cluster command", 0, dec_010 },
	{ 0x020, 0x7FF, "MSTR?", NULL, 0, dec_4s16 },
	{ 0x060, 0x7FF, "MSTR", "charge voltage setpoint", 0, dec_volt_be },
	{ 0x070, 0x7FF, "MSTR?", "power reference?", 0, dec_070 },
	{ 0x110, 0x7FF, "MSTR?", NULL, 0, dec_4s16 },

	/* Sunny Island to the battery */
	// 0x301: P per phase in 100 W (+ discharging), 0x300 the same
	// negative, 0x303 Q per phase in 100 var (the master's 1 s log)
	{ 0x300, 0x7FF, "MSTR", "-P per phase, 100 W", 0, dec_phases },
	{ 0x301, 0x7FF, "MSTR", "P per phase, 100 W", 0, dec_phases },
	{ 0x302, 0x7FF, "MSTR?", "per phase?", 0, dec_phases },
	{ 0x303, 0x7FF, "MSTR", "Q per phase, 100 var", 0, dec_phases },
	{ 0x304, 0x7FF, "MSTR", "AC inverter side", 0, dec_ac },
	{ 0x305, 0x7FF, "MSTR", "battery", 0, dec_si_bat },
	{ 0x306, 0x7FF, "MSTR", "state", 0, dec_si_state },
	{ 0x307, 0x7FF, "MSTR?", NULL, 0, dec_4s16 },
	{ 0x308, 0x7FF, "MSTR?", "per phase?", 0, dec_phases },
	{ 0x309, 0x7FF, "MSTR", "AC grid side", 0, dec_ac },
	// bytes 2-3 grid import, 4-5 grid export (energy meter), 100 W
	{ 0x30A, 0x7FF, "MSTR", "energy meter", 0, dec_meter },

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

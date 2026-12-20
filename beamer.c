/* beamer.c - a Hitachi projector (PJ-TX100) over RS-232C: the commands of
 * its manual, their CRC, the replies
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
#include <strings.h>
#include "beamer.h"

/* the CRC: CRC-16 (polynomial 0x8005, reflected 0xA001) over the 6 bytes
 * of command data, starting at 0x1C17; that gives every CRC printed in the
 * manual, except 4 misprints (TINT Get: a byte missing, COLOR TEMP GAIN G
 * Get and Increment: F7 for F4, H SIZE Reset: 63 for 68) */
#define BM_CRC_INIT	0x1C17

uint16_t bm_crc(const uint8_t data[6]) {
	uint16_t crc = BM_CRC_INIT;

	for (int i = 0; i < 6; i++) {
		crc ^= data[i];
		for (int bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ (crc & 1 ? 0xA001 : 0);
	}
	return crc;
}

void bm_packet(uint8_t out[BM_PACKET], int action, const uint8_t type[2], uint16_t code) {
	uint8_t data[6] = { action, 0, type[0], type[1], code & 0xff, code >> 8 };
	uint16_t crc = bm_crc(data);

	out[0] = 0xBE;
	out[1] = 0xEF;
	out[2] = 0x03;
	out[3] = 0x06;
	out[4] = 0x00;
	out[5] = crc >> 8;
	out[6] = crc & 0xff;
	memcpy(out + 7, data, 6);
}

int bm_reply(const uint8_t *buf, int n, int *used, unsigned *value) {
	for (int i = 0; i < n; i++) {
		switch (buf[i]) {
		case 0x06:
			*used = i + 1;
			return BM_ACK;
		case 0x15:
			*used = i + 1;
			return BM_NAK;
		case 0x1C:
		case 0x1D:
			if (n - i < 3) return BM_MORE;
			*value = buf[i + 1] | buf[i + 2] << 8;
			*used = i + 3;
			return buf[i] == 0x1C ? BM_FAIL : BM_DATA;
		default:
			continue;	/* test output of the projector (power on, lamp lit) */
		}
	}
	return BM_MORE;
}

/* the options */
static const bm_option_t o_input[] = {
	{ "COMPUTER", 0x00 }, { "VIDEO", 0x01 }, { "S-VIDEO", 0x02 }, { "DVI", 0x03 }, { "COMPONENT", 0x05 }, { NULL } };
static const bm_option_t o_error[] = {
	{ "normal", 0x00 }, { "cover error", 0x01 }, { "fan error", 0x02 }, { "lamp error", 0x03 },
	{ "temperature error", 0x04 }, { "air flow error", 0x05 }, { "lamp time error", 0x06 }, { "cool error", 0x07 },
	{ "filter error", 0x08 }, { "filter missing error", 0x09 },
	/* printed as "10 00" after 09: 0x10, or 10 = 0x0A */
	{ "inner sensor error", 0x10 }, { "inner sensor error", 0x0A }, { NULL } };
static const bm_option_t o_mode[] = {
	{ "NORMAL", 0x00 }, { "CINEMA", 0x01 }, { "MUSIC", 0x02 }, { "SPORTS", 0x03 }, { "DYNAMIC", 0x04 },
	{ "CUSTOM", 0x10, 1 }, { NULL } };
static const bm_option_t o_gamma[] = {
	{ "#1 DEFAULT", 0x20 }, { "#1 CUSTOM", 0x10 }, { "#2 DEFAULT", 0x21 }, { "#2 CUSTOM", 0x11 },
	{ "#3 DEFAULT", 0x22 }, { "#3 CUSTOM", 0x12 }, { "#4 DEFAULT", 0x23 }, { "#4 CUSTOM", 0x13 }, { NULL } };
static const bm_option_t o_gamma_pattern[] = {
	{ "OFF", 0x00 }, { "9 STEP GRAY SCALE", 0x01 }, { "15 STEPS GRAY SCALE", 0x02 }, { "RAMP", 0x03 }, { NULL } };
static const bm_option_t o_color_temp[] = {
	{ "6500K", 0x41 }, { "7500K", 0x4B }, { "8000K", 0x50 }, { "8500K", 0x55 }, { "9300K", 0x5D },
	{ "DYNAMIC", 0x08 }, { "CUSTOM", 0x10 }, { NULL } };
static const bm_option_t o_progressive[] = { { "TURN OFF", 0x00 }, { "TV", 0x01 }, { "FILM", 0x02 }, { NULL } };
static const bm_option_t o_aspect[] = {
	{ "4:3", 0x00 }, { "16:9", 0x01 }, { "WIDE", 0x05 }, { "MOVIE1", 0x06 }, { "MOVIE2", 0x07 }, { "NORMAL", 0x10 },
	{ NULL } };
static const bm_option_t o_color_space[] = {
	{ "AUTO", 0x00 }, { "RGB", 0x01 }, { "SMPTE240", 0x02 }, { "REC709", 0x03 }, { "REC601", 0x04 }, { NULL } };
static const bm_option_t o_component[] = { { "COMPONENT", 0x00 }, { "SCART RGB", 0x01 }, { NULL } };
static const bm_option_t o_video_format[] = {
	{ "AUTO", 0x0A }, { "NTSC", 0x04 }, { "PAL", 0x05 }, { "SECAM", 0x09 }, { "NTSC4.43", 0x02 }, { "M-PAL", 0x08 },
	{ "N-PAL", 0x07 }, { NULL } };
static const bm_option_t o_dvi[] = { { "DVD", 0x00 }, { "COMPUTER", 0x01 }, { NULL } };
static const bm_option_t o_off_on[] = { { "TURN OFF", 0x00 }, { "TURN ON", 0x01 }, { NULL } };
static const bm_option_t o_optical_black[] = {
	{ "OFF", 0x00 }, { "NATURAL", 0x01 }, { "DEEP", 0x02 }, { "CUSTOM", 0x03, 1 }, { NULL } };
static const bm_option_t o_whisper[] = { { "NORMAL", 0x00 }, { "WHISPER", 0x01 }, { NULL } };
static const bm_option_t o_mirror[] = {
	{ "NORMAL", 0x00 }, { "H:INVERT", 0x01 }, { "V:INVERT", 0x02 }, { "H&V:INVERT", 0x03 }, { NULL } };
static const bm_option_t o_language[] = {
	{ "ENGLISH", 0x00 }, { "FRANÇAIS", 0x01 }, { "DEUTSCH", 0x02 }, { "ESPAÑOL", 0x03 }, { "ITALIANO", 0x04 },
	{ "NORSK", 0x05 }, { "NEDERLANDS", 0x06 }, { "PORTUGUÊS", 0x07 }, { "日本語", 0x08 }, { "中文", 0x09 },
	{ "한글", 0x0A }, { "SVENSKA", 0x0B }, { "РУССКИЙ", 0x0C }, { "SUOMI", 0x0D }, { "POLSKI", 0x0E }, { NULL } };
static const bm_option_t o_start_up[] = { { "MY SCREEN", 0x20 }, { "ORIGINAL", 0x00 }, { "TURN OFF", 0x01 }, { NULL } };

#define T(a, b) { 0x##a, 0x##b }
#define SELECT(id, name, t, o) { id, name, t, BM_SELECT, o, .config = 1 }
#define VALUE(id, name, t) { id, name, t, BM_VALUE, .config = 1 }
#define RESET(id, name, t) { id, name, t, BM_BUTTON, .action = BM_EXEC, .config = 1 }
#define SETBUTTON(id, name, t, c) { id, name, t, BM_BUTTON, .action = BM_SET, .code = c, .config = 1 }

const bm_control_t bm_controls[] = {
	{ "power", "Power", T(00, 60), BM_POWER },
	{ "input", "Input", T(00, 20), BM_SELECT, o_input },
	{ "error", "Error status", T(20, 60), BM_SENSOR, o_error },
	{ "lamp_time", "Lamp time", T(90, 10), BM_SENSOR, .is_unsigned = 1, .unit = "h" },
	{ "filter_time", "Filter time", T(A0, 10), BM_SENSOR, .is_unsigned = 1, .unit = "h" },
	RESET("lamp_time_reset", "Lamp time reset", T(30, 70)),
	RESET("filter_time_reset", "Filter time reset", T(40, 70)),

	VALUE("brightness", "Brightness", T(03, 20)),
	RESET("brightness_reset", "Brightness reset", T(00, 70)),
	VALUE("contrast", "Contrast", T(04, 20)),
	RESET("contrast_reset", "Contrast reset", T(01, 70)),
	SELECT("mode", "Mode", T(BA, 30), o_mode),
	SELECT("gamma", "Gamma", T(A1, 30), o_gamma),
	SELECT("user_gamma_pattern", "User gamma pattern", T(80, 30), o_gamma_pattern),
	VALUE("user_gamma_point_1", "User gamma point 1", T(90, 30)),
	VALUE("user_gamma_point_2", "User gamma point 2", T(91, 30)),
	VALUE("user_gamma_point_3", "User gamma point 3", T(92, 30)),
	VALUE("user_gamma_point_4", "User gamma point 4", T(93, 30)),
	VALUE("user_gamma_point_5", "User gamma point 5", T(94, 30)),
	VALUE("user_gamma_point_6", "User gamma point 6", T(95, 30)),
	VALUE("user_gamma_point_7", "User gamma point 7", T(96, 30)),
	VALUE("user_gamma_point_8", "User gamma point 8", T(97, 30)),
	SELECT("color_temp", "Color temp", T(B0, 30), o_color_temp),
	VALUE("color_temp_gain_r", "Color temp gain R", T(B1, 30)),
	VALUE("color_temp_gain_g", "Color temp gain G", T(B2, 30)),
	VALUE("color_temp_gain_b", "Color temp gain B", T(B3, 30)),
	VALUE("color_temp_offset_r", "Color temp offset R", T(B5, 30)),
	VALUE("color_temp_offset_g", "Color temp offset G", T(B6, 30)),
	VALUE("color_temp_offset_b", "Color temp offset B", T(B7, 30)),
	VALUE("color", "Color", T(02, 22)),
	RESET("color_reset", "Color reset", T(0A, 70)),
	VALUE("tint", "Tint", T(03, 22)),
	RESET("tint_reset", "Tint reset", T(0B, 70)),
	VALUE("sharpness", "Sharpness", T(01, 22)),
	RESET("sharpness_reset", "Sharpness reset", T(09, 70)),
	SETBUTTON("my_memory_load_1", "My memory load 1", T(14, 20), 0),
	SETBUTTON("my_memory_load_2", "My memory load 2", T(14, 20), 1),
	SETBUTTON("my_memory_load_3", "My memory load 3", T(14, 20), 2),
	SETBUTTON("my_memory_load_4", "My memory load 4", T(14, 20), 3),
	SETBUTTON("my_memory_save_1", "My memory save 1", T(15, 20), 0),
	SETBUTTON("my_memory_save_2", "My memory save 2", T(15, 20), 1),
	SETBUTTON("my_memory_save_3", "My memory save 3", T(15, 20), 2),
	SETBUTTON("my_memory_save_4", "My memory save 4", T(15, 20), 3),
	SELECT("progressive", "Progressive", T(07, 22), o_progressive),

	SELECT("aspect", "Aspect", T(08, 20), o_aspect),
	VALUE("over_scan", "Over scan", T(09, 22)),
	RESET("over_scan_reset", "Over scan reset", T(27, 70)),
	VALUE("v_position", "V position", T(00, 21)),
	RESET("v_position_reset", "V position reset", T(02, 70)),
	VALUE("h_position", "H position", T(01, 21)),
	RESET("h_position_reset", "H position reset", T(03, 70)),
	VALUE("h_phase", "H phase", T(03, 21)),
	VALUE("h_size", "H size", T(02, 21)),
	RESET("h_size_reset", "H size reset", T(04, 70)),
	RESET("auto_adjust", "Auto adjust", T(0A, 20)),

	SELECT("color_space", "Color space", T(04, 22), o_color_space),
	SELECT("component", "Component", T(17, 20), o_component),
	SELECT("video_format", "Video format", T(00, 22), o_video_format),
	SELECT("dvi", "DVI", T(20, 20), o_dvi),
	SELECT("s_aspect", "S-aspect", T(0B, 22), o_off_on),

	VALUE("keystone_v", "Keystone V", T(07, 20)),
	RESET("keystone_v_reset", "Keystone V reset", T(0C, 70)),
	SELECT("optical_black", "Optical black", T(03, 33), o_optical_black),
	SELECT("whisper", "Whisper", T(00, 33), o_whisper),
	VALUE("iris", "Iris", T(02, 33)),
	SELECT("mirror", "Mirror", T(01, 30), o_mirror),
	SELECT("language", "Language", T(05, 30), o_language),
	VALUE("menu_position_h", "Menu position H", T(15, 30)),
	RESET("menu_position_h_reset", "Menu position H reset", T(43, 70)),
	VALUE("menu_position_v", "Menu position V", T(16, 30)),
	RESET("menu_position_v_reset", "Menu position V reset", T(44, 70)),

	VALUE("osd_bright", "OSD bright", T(18, 30)),
	SELECT("start_up", "Start up", T(04, 30), o_start_up),
	SELECT("my_screen_lock", "My Screen lock", T(C0, 30), o_off_on),
	SELECT("message", "Message", T(17, 30), o_off_on),
	{ "auto_power_off", "Auto power off", T(10, 31), BM_VALUE, .is_unsigned = 1, .unit = "min", .config = 1 },
};
#undef T
#undef SELECT
#undef VALUE
#undef RESET
#undef SETBUTTON

const int bm_ncontrols = sizeof(bm_controls)/sizeof(*bm_controls);

const bm_control_t *bm_control(const char *id) {
	for (int i = 0; i < bm_ncontrols; i++) if (!strcmp(bm_controls[i].id, id)) return &bm_controls[i];
	return NULL;
}

const bm_option_t *bm_option_by_name(const bm_control_t *c, const char *name) {
	if (!c->options) return NULL;
	for (const bm_option_t *o = c->options; o->name; o++) if (!strcasecmp(o->name, name)) return o;
	return NULL;
}

const bm_option_t *bm_option_by_code(const bm_control_t *c, unsigned code) {
	if (!c->options) return NULL;
	for (const bm_option_t *o = c->options; o->name; o++) if (o->code == code) return o;
	return NULL;
}

const char *bm_describe(char *buf, size_t size, int action, const uint8_t type[2], unsigned code) {
	static const char *actions[] = { NULL, "Set", "Get", NULL, "Increment", "Decrement", "Execute" };
	const bm_control_t *c = NULL;

	for (int i = 0; i < bm_ncontrols && !c; i++) {
		const bm_control_t *x = &bm_controls[i];
		if (x->type[0] != type[0] || x->type[1] != type[1]) continue;
		if (x->kind == BM_BUTTON && (action != x->action || (action == BM_SET && code != x->code))) continue;
		if (x->kind != BM_BUTTON && action == BM_EXEC) continue;
		c = x;
	}
	if (!c || action < 1 || action > 6 || !actions[action]) {
		snprintf(buf, size, "action %02X, type %02X %02X, code %04X", action, type[0], type[1], code);
		return buf;
	}
	if (c->kind == BM_BUTTON) snprintf(buf, size, "%s", c->name);
	else if (action == BM_SET && c->kind == BM_POWER) snprintf(buf, size, "Power %s", code ? "on" : "off");
	else if (action == BM_SET && bm_option_by_code(c, code))
		snprintf(buf, size, "Set %s %s", c->name, bm_option_by_code(c, code)->name);
	else if (action == BM_SET) snprintf(buf, size, "Set %s %u", c->name, code);
	else snprintf(buf, size, "%s %s", actions[action], c->name);
	return buf;
}

int bm_value(const bm_control_t *c, unsigned raw) {
	return c->is_unsigned ? (int)(raw & 0xffff) : (int)(int16_t)(raw & 0xffff);
}

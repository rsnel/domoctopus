/* test_cluster.c - cluster.c against frames from the captures
 *
 * Copyright (C) 2026  Rik Snel <rik@snel.it>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#include <stdio.h>
#include <string.h>
#include "cluster.h"

static int checks, failures;

#define CHECK(cond, ...) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
		printf(__VA_ARGS__); \
		printf("\n"); \
	} \
} while (0)

static void frame(cluster_t *c, unsigned id, const char *hex) {
	uint8_t data[8];
	int len = cluster_hex(hex, data, sizeof(data));
	CHECK(len == 8, "%s: %d bytes", hex, len);
	CHECK(cluster_frame(c, id, data, len) == 1, "%03X %s", id, hex);
}

static void json(const cluster_t *c, int with, const char *want) {
	char buf[256];
	int n = cluster_json(c, with, buf, sizeof(buf));
	CHECK(n > 0 && !strcmp(buf, want), "got %s, want %s", n > 0 ? buf : "nothing", want);
}

int main(int argc, char *argv[]) {
	cluster_t c;
	uint8_t data[8];
	char buf[256];

	// hex
	CHECK(cluster_hex("00a0FF", data, 8) == 3 && data[1] == 0xA0 && data[2] == 0xFF, "hex");
	CHECK(cluster_hex("", data, 8) == 0, "empty");
	CHECK(cluster_hex("0", data, 8) == -1, "odd length");
	CHECK(cluster_hex("0g", data, 8) == -1, "not hex");
	CHECK(cluster_hex("000000000000000000", data, 8) == -1, "too long");
	CHECK(cluster_hex("0302003260 5C0004", data, 8) == -1, "space");

	// nothing yet
	memset(&c, 0, sizeof(c));
	CHECK(cluster_json(&c, 1, buf, sizeof(buf)) == 0, "no frames, no JSON");
	CHECK(!cluster_power_valid(&c), "no frames, not valid");

	// other ids are ignored, short frames refused
	CHECK(cluster_frame(&c, 0x031, data, 8) == 0, "0x031 ignored");
	CHECK(cluster_frame(&c, 0x010, data, 7) == -1, "short 0x010");

	// standby (boot capture), the reference stays from before
	frame(&c, 0x010, "02000032835C0002");
	json(&c, 0, "{\"state\": \"standby\", \"phase\": \"inverters off\", \"energy_saving\": false}");
	frame(&c, 0x070, "00000000140000D7");
	json(&c, 0, "{\"state\": \"standby\", \"phase\": \"inverters off\", \"energy_saving\": false, "
			"\"power\": -20992, \"power_valid\": false}");

	// soft start, waiting, synchronising (activate capture)
	frame(&c, 0x010, "03020032835C0002");
	json(&c, 0, "{\"state\": \"active\", \"phase\": \"inverters on\", \"energy_saving\": false, "
			"\"power\": -20992, \"power_valid\": false}");
	frame(&c, 0x010, "03020032B75C0004");
	json(&c, 1, "{\"state\": \"active\", \"phase\": \"voltage up\", \"energy_saving\": false, "
			"\"power\": -20992, \"power_valid\": false, "
			"\"frequency_setpoint\": 50.000, \"voltage_setpoint\": 237.35}");
	frame(&c, 0x010, "03020732315E000A");
	json(&c, 0, "{\"state\": \"active\", \"phase\": \"synchronising\", \"energy_saving\": false, "
			"\"power\": -20992, \"power_valid\": false}");

	// on the grid, delivering (deactivate capture): 965 -> 1930 W
	frame(&c, 0x010, "0303D731425E000A");
	frame(&c, 0x070, "000000001400C503");
	json(&c, 1, "{\"state\": \"active\", \"phase\": \"on the grid\", \"energy_saving\": false, "
			"\"power\": 1930, \"power_valid\": true, "
			"\"frequency_setpoint\": 49.840, \"voltage_setpoint\": 241.30}");
	CHECK(cluster_power(&c) == 1930 && cluster_power_valid(&c), "1930 W valid");

	// 40149 = 1234 W: 618
	frame(&c, 0x070, "0000000014006A02");
	CHECK(cluster_power(&c) == 1236, "%d", cluster_power(&c));

	// charging: negative (-9000 W -> -4489)
	frame(&c, 0x070, "00000000140077EE");
	CHECK(cluster_power(&c) == -8978, "%d", cluster_power(&c));

	// energy saving: the reference is a leftover
	frame(&c, 0x010, "0303D731425E0F0A");
	CHECK(!cluster_power_valid(&c), "energy saving, not valid");
	CHECK(cluster_energy_saving(&c), "energy saving");
	json(&c, 0, "{\"state\": \"active\", \"phase\": \"on the grid\", \"energy_saving\": true, "
			"\"power\": -8978, \"power_valid\": false}");

	// temperatures of the slaves: transformer, inverter in m°C
	frame(&c, 0x191, "FA910000E25B0000");
	json(&c, 0, "{\"state\": \"active\", \"phase\": \"on the grid\", \"energy_saving\": true, "
			"\"power\": -8978, \"power_valid\": false, "
			"\"slave1\": {\"transformer_temp\": 37.4, \"inverter_temp\": 23.5}}");
	frame(&c, 0x192, "7EEBFFFF00000000");
	CHECK(c.have_temp[1] && c.temp_tr[1] == -5250 && c.temp_inv[1] == 0, "negative temperature");
	CHECK(cluster_frame(&c, 0x191, (const uint8_t *)"\x01\x02", 2) == -1, "short 0x191");
	CHECK(cluster_frame(&c, 0x193, (const uint8_t *)"12345678", 8) == 0, "0x193 is not used");

	// a buffer that is too small: snprintf semantics, no overflow
	CHECK(cluster_json(&c, 1, buf, 10) > 10 && strlen(buf) == 9, "truncated");

	printf("%d checks, %d failures\n", checks, failures);
	return failures != 0;
}

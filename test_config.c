/* test_config.c - tests for config.c, run with: make check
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
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <sys/stat.h>
#include "verbose.h"
#include "config.h"

static int failures = 0, checks = 0;

#define CHECK(cond, ...) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
		fprintf(stderr, __VA_ARGS__); \
		fprintf(stderr, "\n"); \
	} \
} while (0)

static char *text;	/* the good configuration */

static char *read_file(const char *path) {
	FILE *f = fopen(path, "r");
	char *buf = NULL;
	size_t size = 0;

	if (!f) FATAL("unable to open %s", path);
	if (getdelim(&buf, &size, '\0', f) == -1) FATAL("unable to read %s", path);
	fclose(f);

	return buf;
}

/* load the good configuration with one replacement, must fail with a
 * message that contains expect */
static void broken(const char *what, const char *old, const char *new,
		const char *expect) {
	char path[] = "/tmp/test_config_XXXXXX";
	char *p = strstr(text, old);
	config_t c;
	FILE *f;
	int fd;

	CHECK(p != NULL, "%s: \"%s\" not in the configuration", what, old);
	if (!p) return;

	if ((fd = mkstemp(path)) == -1 || !(f = fdopen(fd, "w"))) FATAL("mkstemp");
	fwrite(text, 1, p - text, f);
	fputs(new, f);
	fputs(p + strlen(old), f);
	fclose(f);

	CHECK(config_load(&c, path) == -1, "%s: accepted", what);
	CHECK(strstr(c.error, expect) != NULL, "%s: message \"%s\" does not "
			"contain \"%s\"", what, c.error, expect);
	unlink(path);
}

static room_t *room(config_t *c, const char *id) {
	for (int i = 0; i < c->no_rooms; i++)
		if (!strcmp(c->rooms[i].id, id)) return &c->rooms[i];
	return NULL;
}

static void test_good(const char *path) {
	config_t c;
	room_t *r;

	CHECK(config_load(&c, path) == 0, "%s refused: %s", path, c.error);
	CHECK(c.error[0] == '\0', "error set: %s", c.error);
	if (c.root == NULL) return;

	CHECK(c.no_pumps == 3 && c.no_rooms == 13 && c.no_radiators == 6, "counts");
	CHECK(!strcmp(c.pumps[0].relay.topic, "/dingtian/relay1234/in/r5"), "%s", c.pumps[0].relay.topic);
	CHECK(!strcmp(c.pumps[0].relay.state_topic, "/dingtian/relay1234/out/r5"), "state topic");
	CHECK(!strcmp(c.pumps[0].zones[0].relay.active, "OFF"), "NO valve opens with OFF");
	CHECK(c.pumps[2].zones[1].disconnected && !c.pumps[2].zones[1].room, "loop8 disconnected");
	CHECK(!strcmp(c.inverters[0].url, "https://sb40.sma.example.org"), "// in a string is not a comment");
	CHECK(!strcmp(c.inverters[0].right, "istl"), "sma_login");
	CHECK(c.fuse_rated == 25 && c.fuse_ambient == 30, "fuses");
	CHECK(c.solar_mode == SOLAR_MODE_DRY_RUN && c.solar_target == 50 && c.solar_margin == 0.8 &&
			c.solar_horizon == 300 && c.solar_write_interval == 20, "solar_control");
	CHECK(c.battery_control && c.battery_keepalive == 60 && c.battery_limit == 13800 &&
			c.battery_step == 100, "battery_control");
	CHECK(c.plan_mode == PLAN_MODE_DRY_RUN && c.plan_max_power == 9000 && c.plan_soc_min == 11 &&
			c.plan_vbat_min == 44.8 && c.plan_bias == 20 && c.plan_margin == 0.8 &&
			c.plan_horizon == 300 && c.plan_refresh == 30 && 1, "battery_plan");
	CHECK(c.soc_mode == SOC_MODE_FOLLOW && c.soc_interval == 10 && c.soc_nominal_ah == 3140 &&
			!strcmp(c.soc_base, "batsoc") && !strcmp(c.soc_node, "batsoc") &&
			!strcmp(c.soc_device_name, "Thuisbatterij") && c.soc_expire == 300, "battery_soc");
	CHECK(c.soc_reserve == 25 && c.soc_worst_power == 13800 && c.soc_vbat_cutoff == 44.8 &&
			c.soc_i_max == 456 && c.soc_inverters == 3 && c.soc_loss[0] == 25.8 &&
			c.soc_loss[1] == 0.0094 && c.soc_loss[2] == 1.15e-5 && c.soc_initial_price == 0.25 &&
			c.soc_t_coef == 3000,
			"battery_soc: extractable and cost");
	CHECK(c.soc_keep == 1 && c.soc_keep_band == 0.3 && c.soc_keep_power == 0 && c.dayplan_standby_learned == 1,
			"battery_soc: keep the reserve; day_planner: the learned drain");
	CHECK(c.dayplan_mode == PLAN_MODE_DRY_RUN && c.dayplan_margin == 0.05 &&
			c.dayplan_power == 9000 && c.dayplan_eta == 0.926 && c.dayplan_standby == 100 &&
			c.dayplan_levels == 121 && c.dayplan_days == 7 && c.dayplan_modes == 0x3f &&
			c.dayplan_heat_pump == 1 && c.dayplan_extend == 24 && c.dayplan_fit_days == 400 && c.dayplan_fit_season == 30 && c.dayplan_fit_level == 3 && c.netwatch == 1 && c.netwatch_n == 2 && !strcmp(c.netwatch_names[1], "switch") && c.dayplan_sky_learn == 1 &&
			c.airco_remote == 1 && c.airco_control_interval == 60 && c.airco_band == 0.5 &&
			c.airco_send == 0 && c.plan_derate_from == 82 && c.plan_derate_to == 90 &&
			c.plan_derate_min == 4000 && c.plan_bumpy_power == 4000 && c.plan_bumpy_hold == 1800 && c.dayplan_heat_min_run == 3600 &&
			c.dayplan_lossmodel && c.dayplan_lc[0] == 29 && c.dayplan_lc[2] == 6.68 &&
			c.dayplan_ld[1] == 1.5 && c.dayplan_nlev == 20 && c.dayplan_frac[0] == 1 &&
			c.dayplan_frac[1] == 0.95 && fabs(c.dayplan_frac[19] - 0.05) < 1e-12 && c.dayplan_pulse == 1,
			"day_planner, power 0: max_power of battery_plan");
	CHECK(c.inverters[0].rated_power == 4000 && c.inverters[2].rated_power == 1500 &&
			c.inverters[1].rated_power == 6000, "rated_power by model");
	CHECK(c.hl_battery_inside == 1 && fabs(c.hl_solar_loss - 0.035) < 1e-12, "heat_loss defaults");
	CHECK(c.beamer && !strcmp(c.beamer_device, "/dev/ttyUSB_RB") && c.beamer_rtscts && c.beamer_has_relay &&
			c.beamer_relay.channel == 6 && c.beamer_relay.board && !strcmp(c.beamer_relay.active, "ON") &&
			c.beamer_settle == 3 && c.beamer_cool_down == 180, "beamer: device, relay, timings");
	CHECK(!c.inverters[0].canbus && c.inverters[1].canbus &&
			!strcmp(c.inverters[1].canbus, "canbus"), "canbus of the si60 only");

	r = room(&c, "salon");
	CHECK(r && r->no_sensors == 4 && r->no_radiators == 1 && r->max_age == 3600, "salon");
	CHECK(r && !strcmp(r->sensors[1].sensor->topic, "ems-esp/thermostat_data") &&
			!strcmp(r->sensors[1].sensor->temperature_path, "hc1.currtemp"), "thermostat sensor");
	CHECK(r && !strcmp(r->sensors[3].sensor->topic, "state/salon.daikin.iot"), "faikin topic");
	CHECK(r && !r->sensors[1].sensor->availability_topic && !r->sensors[3].sensor->availability_topic,
			"thermostat, airco: no availability topic");
	r = room(&c, "dakterraskeuken");
	CHECK(r && r->sensors[0].sensor->availability_topic &&
			!strcmp(r->sensors[0].sensor->availability_topic, "zigbee2mqtt/sensor_dakterraskeuken/availability"),
			"zigbee2mqtt: <topic>/availability");
	r = room(&c, "salon");
	CHECK(r && !strcmp(r->current_temperature, "domoctopus/radiator_salon/current_temperature"), "topic");

	r = room(&c, "douchekamer");
	CHECK(r && r->no_zones == 1 && r->no_radiators == 1 &&
			r->radiators[0]->type == RADIATOR_VALVE &&
			!strcmp(r->radiators[0]->relay.topic, "/dingtian/relay1234/in/r8") &&
			!strcmp(r->radiators[0]->relay.active, "ON"), "douchekamer radiator on r8");

	// inverters: phases, several solar inverters
	int nsolar = 0, ph[4] = { 0 };
	for (int i = 0; i < c.no_inverters; i++) {
		if (c.inverters[i].mangrid && !strcmp(c.inverters[i].mangrid, "solar")) nsolar++;
		ph[i] = c.inverters[i].phases;
	}
	CHECK(nsolar == 3, "three mangrid solar inverters (%d)", nsolar);
	CHECK(ph[0] == PHASE_L2 && ph[1] == (PHASE_L1|PHASE_L2|PHASE_L3) && ph[2] == PHASE_L1 &&
			ph[3] == PHASE_L3, "phases sb40 L2, si60 all, sb15left L1, sb15right L3");

	// heat price: outdoor sensors, boiler efficiency, FTXP25
	CHECK(c.no_outdoor == 4 && !strcmp(c.outdoor[0]->id, "outside_salon") &&
			!strcmp(c.outdoor[3]->id, "outside_voor") &&
			!strcmp(c.outdoor[3]->topic, "rtl_433/Nexus-TH/1") &&
			!strcmp(c.outdoor[3]->temperature_path, "temperature_C"),
			"outdoor sensors: the outdoor unit and rtl_433");
	CHECK(c.airco_keep_floor == 1, "keep_floor_heating");
	broken("keep floor", "\"keep_floor_heating\": true", "\"keep_floor_heating\": 1",
			"airco_defaults");
	CHECK(c.boiler_efficiency == 0.94, "boiler efficiency %.2f", c.boiler_efficiency);
	int f25 = 0;
	for (int i = 0; i < c.no_aircos; i++) if (c.aircos[i].ftxp25) f25++;
	CHECK(f25 == 1 && c.aircos[4].ftxp25, "airco_omvormers is the only FTXP25");

	// floor heating maintenance, defaults and the configured values
	CHECK(c.maint_enabled && c.maint_interval == 7*86400 && c.maint_duration == 900 &&
			c.maint_from == 10 && c.maint_to == 17, "floor_maintenance");
	CHECK(!strcmp(c.pumps[0].zones[0].flow_topic, "domoctopus/zone_recreatiekamer/last_flow"), "flow topic");

	// status page
	CHECK(c.http_port == 8088 && !c.http_listen, "http: port %d", c.http_port);
	CHECK(c.no_boards == 2 && !strcmp(c.boards[1].out_topic, "/dingtian/relay5678/out/#"), "boards");
	CHECK(c.pricefetch == 1 && c.pricefetch_interval == 900 && c.pricefetch_after == 13 &&
			!strcmp(c.pricefetch_url, "https://price-graph.mijn.easyenergy.com/api/prices"), "price_fetch");
	CHECK(!c.boards[0].host && c.boards[1].host && !strcmp(c.boards[1].host, "dingtian02.example.org") &&
			c.boiler_host && !strcmp(c.boiler_host, "ems-esp.example.org"), "boards and boiler: host for netwatch");
	CHECK(c.trafo.jump == 3 && c.trafo.jump_dt == 60 && c.trafo.slave_diff == 15 && c.trafo.back == 5 &&
			c.trafo.quiet == 600 && c.trafo.rate == 1 && c.trafo.margin == 3 && c.trafo.resync == 21600 &&
			c.trafo.stop == 80, "transformer: the jump detector");
	CHECK(c.trafo.mass == 40 && c.trafo.cp == 450 && c.trafo.drift == 0.2 && c.trafo.model == 1 &&
			!c.trafo_ambient, "transformer: the model");
	CHECK(c.boards[0].no_notes == 2 && c.boards[0].notes[0].channel == 6 &&
			!strcmp(c.boards[0].notes[1].text, "spare, wired to the attic") && c.boards[1].no_notes == 0,
			"notes on the channels of a board");
	CHECK(c.pumps[0].relay.board == &c.boards[0] && c.pumps[0].relay.channel == 5, "relay board/channel");
	CHECK(c.no_aircos == 5 && !strcmp(c.aircos[1].state_topic, "state/salon.daikin.iot") &&
			!strcmp(c.aircos[1].host, "salon.daikin.iot.example.org"), "aircos");
	r = NULL;
	for (int i = 0; i < c.no_rooms; i++) if (!strcmp(c.rooms[i].id, "salon")) r = &c.rooms[i];
	CHECK(r && r->no_aircos == 1 && r->aircos[0] == &c.aircos[1], "airco of the salon");
	CHECK(r && r->sensors[3].sensor->topic == c.aircos[1].state_topic, "airco sensor shares the topic");

	// one airco for the basement rooms
	airco_t *kh = NULL;
	for (int i = 0; i < c.no_aircos; i++) if (!strcmp(c.aircos[i].id, "airco_kelderhal")) kh = &c.aircos[i];
	int found = 0;
	for (int i = 0; kh && i < kh->no_rooms; i++)
		for (const char **n = (const char*[]){ "kelderhal", "recreatiekamer", "logeerkamer", "opslaghok", NULL }; *n; n++)
			if (!strcmp(kh->rooms[i]->id, *n)) found++;
	CHECK(kh && kh->no_rooms == 4 && found == 4, "airco_kelderhal serves 4 rooms (%d)", kh ? kh->no_rooms : -1);
	CHECK(c.aircos[1].no_rooms == 1 && !strcmp(c.aircos[1].rooms[0]->id, "salon"), "airco_salon serves the salon");
	r = NULL;
	for (int i = 0; i < c.no_rooms; i++) if (!strcmp(c.rooms[i].id, "logeerkamer")) r = &c.rooms[i];
	CHECK(r && r->no_zones == 1 && r->no_aircos == 1 && r->aircos[0] == kh, "logeerkamer: zone and airco");
}

static void test_broken(void) {
	broken("typo in a key", "\"max_age\": 3600,", "\"maxage\": 3600,",
			"rooms.salon: 1 object item(s) left unpacked: maxage");
	broken("unknown sensor", "{ \"sensor\": \"sensor_keuken\" }", "{ \"sensor\": \"sensor_kitchen\" }",
			"rooms.keuken.sensors[0]: unknown sensor sensor_kitchen");
	broken("unknown zone", "[ \"zone_opslaghok\" ]", "[ \"zone_attic\" ]",
			"rooms.opslaghok.heat_sources: unknown zone zone_attic");
	broken("zone in two rooms", "[ \"zone_opslaghok\" ]", "[ \"zone_logeerkamer\" ]",
			"zone zone_logeerkamer is already in room logeerkamer");
	broken("radiator in no room", "\"radiators\": [ \"radiator_keuken\" ]", "\"zones\": []",
			"radiator radiator_keuken is in no room");
	broken("transformer jump", "\"jump\": 3,", "\"jump\": 0,",
			"transformer: jump must be above 0 and at most 50 (K)");
	broken("transformer back", "\"back\": 5,", "\"back\": 15,",
			"transformer: back must be above 0 and below slave_diff (K)");
	broken("transformer resync", "\"resync\": 21600,", "\"resync\": 60,",
			"transformer: resync must be at least quiet and at most 604800 (s)");
	broken("transformer key", "\"jump\": 3,", "\"jmp\": 3,", "transformer: ");
	broken("transformer mass", "\"mass\": 40,", "\"mass\": 0,", "transformer: mass must be between 1 and 1000 (kg)");
	broken("transformer ambient", "\"mass\": 40,", "\"mass\": 40, \"ambient\": \"nowhere\",",
			"transformer: ambient: no sensor nowhere");
	broken("board notes channel", "\"6\": \"garden", "\"r6\": \"garden",
			"relay_boards.dingtian01.notes: \"r6\" is not a channel (1, 2, ...)");
	broken("board notes zero", "\"6\": \"garden", "\"0\": \"garden",
			"relay_boards.dingtian01.notes: \"0\" is not a channel (1, 2, ...)");
	broken("board notes text", "\"7\": \"spare, wired to the attic\"", "\"7\": 7",
			"relay_boards.dingtian01.notes: channel 7: a text, what it is for");
	broken("board notes object", "\"notes\": { \"6\": \"garden lights (switched by hand)\", \"7\": \"spare, wired to the attic\" }",
			"\"notes\": [ \"garden lights\" ]",
			"relay_boards.dingtian01.notes: must be an object");
	broken("unknown relay board", "\"board\": \"dingtian01\", \"channel\": 5", "\"board\": \"dingtian03\", \"channel\": 5",
			"pumps.vloerverwarming: unknown relay board \"dingtian03\"");
	broken("bad id", "\"opslaghok\":      {", "\"opslag-hok\":      {",
			"rooms.opslag-hok: id \"opslag-hok\" may only contain");
	broken("duplicate key", "\"name\": \"Pomp badkamer\",", "\"name\": \"Pomp badkamer\", \"name\": \"x\",",
			"duplicate object key");
	broken("missing password", "\"password\": \"the_password_goes_here\",\n", "",
			"database: ");
	broken("syntax error", "\"timezone\": \"Europe/Amsterdam\",", "\"timezone\": \"Europe/Amsterdam\"",
			"'}' expected");
	broken("bad combine", "\"name\": \"Salon\",", "\"name\": \"Salon\", \"combine\": \"max\",",
			"rooms.salon: combine must be priority, median or mean");
	broken("no sensor source", "{ \"topic\": \"zigbee2mqtt/sensor_keuken\",", "{",
			"sensors.sensor_keuken: needs exactly one of");
	broken("TRV sensor on a valve", "{ \"radiator\": \"radiator_salon\", \"temperature\"",
			"{ \"radiator\": \"radiator_badkamer\", \"temperature\"",
			"radiator radiator_badkamer has no sensor");
	broken("min above max", "\"min_supply_temp\": 45,", "\"min_supply_temp\": 75,",
			"boiler: min_supply_temp is above max_supply_temp");
	broken("solar mode", "\"mode\": \"dry_run\"", "\"mode\": \"maybe\"",
			"solar_control: mode must be \"off\", \"dry_run\" or \"on\"");
	broken("solar margin", "\"margin\": 0.8", "\"margin\": 1.5",
			"solar_control: margin must be above 0 and at most 1");
	broken("battery keepalive", "\"keepalive\": 60", "\"keepalive\": 300",
			"battery_control: keepalive must be between 5 and 250 (s)");
	broken("battery step", "\"step\": 100", "\"step\": 20000",
			"battery_control: step must be between 1 W and the limit");
	broken("battery without battery", "\"mangrid\": \"battery\", ", "",
			"battery_control: no inverter with \"mangrid\": \"battery\"");
	broken("plan mode", "\"mode\": \"dry_run\", \"max_power\"", "\"mode\": \"auto\", \"max_power\"",
			"battery_plan: mode must be \"off\", \"dry_run\" or \"on\"");
	broken("plan max_power", "\"max_power\": 9000", "\"max_power\": 20000",
			"battery_plan: max_power must be between 0 and the limit");
	broken("plan refresh", "\"refresh\": 30", "\"refresh\": 1",
			"battery_plan: refresh must be between 5 and 900 (s)");
	broken("soc mode", "\"mode\": \"follow\"", "\"mode\": \"replay\"",
			"battery_soc: mode must be \"off\", \"follow\" or \"log\"");
	broken("plan without soc", "\"mode\": \"follow\"", "\"mode\": \"off\"",
			"battery_plan: needs \"battery_soc\"");
	broken("dayplan mode", "\"mode\": \"dry_run\", \"margin\": 0.05", "\"mode\": \"auto\", \"margin\": 0.05",
			"day_planner: mode must be \"off\", \"dry_run\" or \"on\"");
	broken("dayplan modes", "\"IDLE\", \"CHARGE\"", "\"IDLE\", \"CHARGE_FAST\"",
			"day_planner: modes: unknown command");
	broken("dayplan without plan", "\"mode\": \"dry_run\", \"max_power\"", "\"mode\": \"off\", \"max_power\"",
			"day_planner: needs \"battery_plan\"");
	broken("dayplan margin", "\"margin\": 0.05", "\"margin\": -0.05",
			"day_planner: margin must be between 0 and 1");
	broken("dayplan loss", "\"charge\": [ 29, 0.0, 6.68 ]", "\"charge\": [ 29, 0.0 ]",
			"day_planner.loss: charge and discharge");
	broken("dayplan loss value", "\"charge\": [ 29, 0.0, 6.68 ]", "\"charge\": [ 29, -1, 6.68 ]",
			"day_planner.loss: the coefficients");
	broken("dayplan power_levels", "\"power_steps\": 20", "\"power_levels\": [ 0.5, 1 ]",
			"day_planner: power_levels: 1 first");
	broken("dayplan solar_model without place", "\"power_steps\": 20", "\"power_steps\": 20, \"solar_model\": \"/nonexistent.json\"",
			"day_planner: the solar model needs latitude and longitude");
	broken("dayplan latitude without longitude", "\"power_steps\": 20", "\"power_steps\": 20, \"latitude\": 52.0",
			"day_planner: the solar model needs latitude and longitude");
	broken("dayplan solar_model missing", "\"power_steps\": 20", "\"power_steps\": 20, \"solar_model\": \"/nonexistent.json\", "
			"\"latitude\": 52.0, \"longitude\": 5.0", "day_planner: solar_model /nonexistent.json:");
	broken("dayplan solar_map of before", "\"power_steps\": 20", "\"power_steps\": 20, \"solar_map\": \"/x.json\"",
			"day_planner: solar_map (the map of before) is replaced by solar_model");
	broken("dayplan fit_season", "\"fit_season\": 30", "\"fit_season\": 200",
			"day_planner: fit_season must be between 0 (off) and 180 days");
	broken("netwatch rtt_warn_for", "\"rtt_warn_for\": { \"sb40\": 1000 }", "\"rtt_warn_for\": { \"sb40\": 0 }",
			"netwatch: rtt_warn_for: sb40 must be between 1 and 60000 ms");
	broken("netwatch modbus", "\"modbus\": [ \"si60\", \"sb15left\", \"sb15right\" ]", "\"modbus\": [ \"nope\" ]",
			"netwatch: modbus: nope is no inverter with a modbus_host");
	broken("netwatch keep_days", "\"summary\": 600,", "\"summary\": 600, \"keep_days\": 0,",
			"netwatch: keep_days must be between 1 and 3650");
	broken("netwatch rtt_warn", "\"rtt_warn\": 100", "\"rtt_warn\": 0",
			"netwatch: rtt_warn must be between 1 and 10000 ms");
	broken("netwatch targets", "\"router\": \"router.example.org\"", "\"router\": 5",
			"netwatch: targets: router must be a host name or address");
	broken("dayplan fit_level", "\"fit_level\": 3,", "\"fit_level\": 31,",
			"day_planner: fit_level must be between 0 (off) and 30 days");
	broken("dayplan pulse not a boolean", "\"pulse\": true", "\"pulse\": 1",
			"day_planner");
	broken("dayplan power_steps", "\"power_steps\": 20", "\"power_steps\": 33",
			"day_planner: power_steps must be between 1 and 32");
	broken("airco send", "\"send\": \"dry_run\",", "\"send\": \"yes\",",
			"airco_defaults: send must be");
	broken("bumpy hold", "\"bumpy_hold\": 1800", "\"bumpy_hold\": -1",
			"battery_plan.derate: bumpy_hold must be between 0 and 86400");
	broken("derate", "\"from\": 82, \"to\": 90", "\"from\": 92, \"to\": 90",
			"battery_plan.derate: needs 20 <= from < to <= 120");
	broken("soc reserve", "\"reserve\": 25", "\"reserve\": 100",
			"battery_soc: reserve must be between 0 and 100 (%)");
	broken("soc loss", "\"loss\": [ 25.8, 0.0094, 1.15e-5 ]", "\"loss\": [ 25.8, -0.0094, 1.15e-5 ]",
			"battery_soc: loss: three numbers");
	broken("soc node", "\"node\": \"batsoc\"", "\"node\": \"bat/soc\"",
			"battery_soc: base and node must be MQTT topic levels");
	broken("fuse rated", "\"rated\": 25", "\"rated\": 0",
			"fuses: rated must be between 1 and 200 (A)");
	broken("rated_power", "\"canbus\": \"canbus\" }", "\"canbus\": \"canbus\", \"rated_power\": 5 }",
			"inverters.si60: rated_power must be between 100 and 100000 (W)");
	broken("canbus on a single inverter", "\"mangrid\": \"solar\", \"phases\": [ \"L2\" ] }",
			"\"mangrid\": \"solar\", \"phases\": [ \"L2\" ], \"canbus\": \"canbus\" }",
			"inverters.sb40: canbus is only for the si60 (the cluster)");
	broken("canbus with a slash", "\"canbus\": \"canbus\"", "\"canbus\": \"canbus/\"",
			"inverters.si60: canbus is a topic prefix like \"canbus\", without a trailing / or wildcards");
	broken("canbus wildcard", "\"canbus\": \"canbus\"", "\"canbus\": \"canbus/#\"",
			"inverters.si60: canbus is a topic prefix like \"canbus\", without a trailing / or wildcards");
	broken("beamer relay board", "\"board\": \"dingtian01\", \"channel\": 6", "\"board\": \"nope\", \"channel\": 6",
			"beamer: relay: unknown relay board \"nope\"");
	broken("beamer poll", "\"poll\": 10, \"poll_all\": 60", "\"poll\": 10, \"poll_all\": 5",
			"beamer: poll must be 1 s or more, poll_all at least poll");
	broken("solar inverter loss", "\"solar_inverter_loss\": 0.035", "\"solar_inverter_loss\": 0.5",
			"heat_loss: solar_inverter_loss must be 0 to 0.2 (a fraction of what they make)");
	broken("opening type", "\"raam_links\": { \"type\": \"window\",", "\"raam_links\": { \"type\": \"skylight\",",
			"rooms.voorslaapkamer.openings.raam_links: type must be window or door");
	broken("opening topic twice", "\"zigbee2mqtt/voorslaapkamerraam rechts\"", "\"zigbee2mqtt/voorslaapkamerraam links\"",
			"rooms.voorslaapkamer.openings.raam_rechts: topic zigbee2mqtt/voorslaapkamerraam links is also used by voorslaapkamer.openings.raam_links");
	broken("open_delay", "\"open_delay\": 60,", "\"open_delay\": -1,",
			"rooms.voorslaapkamer: open_delay must be between 0 and 3600");
	broken("opening typo", "\"type\": \"window\", \"topic\": \"zigbee2mqtt/voorslaapkamerraam rechts\"",
			"\"type\": \"window\", \"topci\": \"zigbee2mqtt/voorslaapkamerraam rechts\"",
			"rooms.voorslaapkamer.openings.raam_rechts");
	broken("supply control", "\"control\": \"deficit\",", "\"control\": \"pid\",",
			"boiler.supply: control must be \"onoff\" or \"deficit\"");
	broken("full_deficit", "\"full_deficit\": 2.0,", "\"full_deficit\": 0,",
			"boiler.supply: full_deficit must be between 0.1 and 10");
	broken("supply typo", "\"min_change\": 2,", "\"min_chnage\": 2,",
			"boiler.supply");
	broken("default_setpoint", "\"default_setpoint\": 18,", "\"default_setpoint\": 40,",
			"rooms.douchekamer: default_setpoint must be between 5 and 30");
	broken("airco twice", "\"aircos\": [ \"airco_kelderhal\" ] } },\n\t\t\"logeerkamer\"",
			"\"aircos\": [ \"airco_kelderhal\", \"airco_kelderhal\" ] } },\n\t\t\"logeerkamer\"",
			"airco airco_kelderhal listed twice");
	broken("maintenance hours", "\"hours\": [ 10, 17 ]", "\"hours\": [ 17, 10 ]",
			"floor_maintenance: hours must be [from, to] with 0 <= from < to <= 24");
	broken("maintenance duration", "\"duration\": 900", "\"duration\": 5",
			"floor_maintenance: duration must be between 60 and 7200 (s)");
	broken("phase", "\"phases\": [ \"L2\" ]", "\"phases\": [ \"L4\" ]",
			"inverters.sb40: a phase is \"L1\", \"L2\" or \"L3\"");
	broken("phase twice", "\"phases\": [ \"L2\" ]", "\"phases\": [ \"L2\", \"L2\" ]",
			"inverters.sb40: phase L2 listed twice");
	broken("no phases", ", \"phases\": [ \"L2\" ]", "",
			"inverters.sb40");
	broken("two batteries", "\"mangrid\": \"solar\", \"phases\": [ \"L2\" ]", "\"mangrid\": \"battery\", \"phases\": [ \"L2\" ]",
			"at most one inverter can be mangrid battery");
	broken("indoor", "\"indoor\": \"ftxp25\"", "\"indoor\": \"ftxp35\"",
			"aircos.airco_omvormers: indoor must be \"ftxp20\" or \"ftxp25\"");
	broken("outdoor sensor", "\"outside_voor\" ]", "\"outside_garden\" ]",
			"heat_price.outdoor_temperature: unknown sensor outside_garden");
	broken("efficiency", "\"boiler_efficiency\": 0.94", "\"boiler_efficiency\": 9.4",
			"heat_price.gas: boiler_efficiency must be a number between 0.5 and 1.1");
	broken("http port", "\"http\": { \"port\": 8088 }", "\"http\": { \"port\": 0 }",
			"http: port must be between 1 and 65535");
	broken("http typo", "\"http\": { \"port\": 8088 }", "\"http\": { \"port\": 8088, \"listn\": \"::\" }",
			"http: 1 object item(s) left unpacked: listn");
	broken("airco type", "\"type\": \"faikin\", \"host\": \"salon", "\"type\": \"midea\", \"host\": \"salon",
			"aircos.airco_salon: unknown type \"midea\"");
	broken("unsupported model", "\"model\": \"sb40\"", "\"model\": \"sb50\"",
			"inverters.sb40: model must be sb15, sb40 or si60");
}

/* the file contains passwords: others may not read it */
static void test_insecure(void) {
	char path[] = "/tmp/test_config_XXXXXX";
	config_t c;
	FILE *f;
	int fd;

	if ((fd = mkstemp(path)) == -1 || !(f = fdopen(fd, "w"))) FATAL("mkstemp");
	fputs(text, f);
	fclose(f);

	// mkstemp creates the file with mode 0600
	CHECK(config_load(&c, path) == 0 && !c.insecure, "0600 is fine");
	chmod(path, 0644);
	CHECK(config_load(&c, path) == 0 && c.insecure, "0644 must be reported");
	unlink(path);

	CHECK(config_load(&c, "/nonexistent/domoctopus.jsonc") == -1 &&
			strstr(c.error, "unable to open"), "missing file: %s", c.error);
}

static void test_room_temperature(void) {
	sensor_t s[3] = { { .id = "a" }, { .id = "b" }, { .id = "c" } };
	room_sensor_t rs[3] = { { &s[0], 0 }, { &s[1], -1.0 }, { &s[2], 0 } };
	room_t r = { .id = "test", .sensors = rs, .no_sensors = 3, .max_age = 600 };
	double t;

	CHECK(!room_temperature(&r, 1000, &t), "no readings");

	s[1].valid = 1; s[1].temp = 21.0; s[1].when = 900;
	s[2].valid = 1; s[2].temp = 19.0; s[2].when = 990;
	CHECK(room_temperature(&r, 1000, &t) && t == 20.0, "priority falls back to b with offset: %f", t);

	s[0].valid = 1; s[0].temp = 22.0; s[0].when = 999;
	CHECK(room_temperature(&r, 1000, &t) && t == 22.0, "priority takes a: %f", t);
	CHECK(room_temperature(&r, 1700, &t) == 0, "all too old");
	CHECK(room_temperature(&r, 1550, &t) && t == 22.0, "b too old, a still fresh: %f", t);

	r.combine = COMBINE_MEDIAN;
	CHECK(room_temperature(&r, 1000, &t) && t == 20.0, "median of 22, 20, 19: %f", t);
	r.combine = COMBINE_MEAN;
	CHECK(room_temperature(&r, 1000, &t) && t > 20.33 && t < 20.34, "mean: %f", t);

	r.max_age = 0;
	r.combine = COMBINE_PRIORITY;
	CHECK(room_temperature(&r, 1000000, &t) && t == 22.0, "max_age 0: never too old");

	// an offline sensor (its availability topic) does not count
	s[0].offline = 1;
	CHECK(room_temperature(&r, 1000, &t) && t == 20.0, "a offline: priority falls back to b: %f", t);
	s[1].offline = s[2].offline = 1;
	CHECK(!room_temperature(&r, 1000, &t), "all offline: no temperature");
}

static void test_path(void) {
	json_t *j = json_loads("{\"hc1\": {\"currtemp\": 20.5, \"x\": \"s\"}, \"t\": 3}", 0, NULL);
	double v;

	CHECK(!json_path_number(j, "hc1.currtemp", &v) && v == 20.5, "a.b");
	CHECK(!json_path_number(j, "t", &v) && v == 3, "integer");
	CHECK(json_path_number(j, "hc1.x", &v), "string is not a number");
	CHECK(json_path_number(j, "hc2.currtemp", &v), "missing");
	CHECK(json_path_number(j, "t.u", &v), "below a number");
	json_decref(j);
}

static void test_bool(void) {
	/* part of the payload EMS-ESP actually sends with booleans as on/off */
	json_t *j = json_loads("{\"heatingactive\":\"off\",\"tapwateractive\":\"off\","
			"\"selflowtemp\":55,\"heatingtemp\":55,\"heatingpump\":\"on\","
			"\"a\":true,\"b\":false,\"c\":1,\"d\":0,\"e\":\"TRUE\",\"f\":\"0\","
			"\"g\":2,\"h\":\"maybe\",\"i\":0.5}", 0, NULL);
	int v;
	double t;

	CHECK(j != NULL, "payload");
	CHECK(!json_path_bool(j, "tapwateractive", &v) && v == 0, "\"off\"");
	CHECK(!json_path_bool(j, "heatingpump", &v) && v == 1, "\"on\"");
	CHECK(!json_path_number(j, "heatingtemp", &t) && t == 55, "heatingtemp");
	CHECK(!json_path_bool(j, "a", &v) && v == 1, "true");
	CHECK(!json_path_bool(j, "b", &v) && v == 0, "false");
	CHECK(!json_path_bool(j, "c", &v) && v == 1, "1");
	CHECK(!json_path_bool(j, "d", &v) && v == 0, "0");
	CHECK(!json_path_bool(j, "e", &v) && v == 1, "\"TRUE\"");
	CHECK(!json_path_bool(j, "f", &v) && v == 0, "\"0\"");
	CHECK(json_path_bool(j, "g", &v), "2 is not a boolean");
	CHECK(json_path_bool(j, "h", &v), "\"maybe\" is not a boolean");
	CHECK(json_path_bool(j, "i", &v), "0.5 is not a boolean");
	CHECK(json_path_bool(j, "missing", &v), "missing");
	json_decref(j);
}

int main(int argc, char *argv[]) {
	const char *path = argc > 1 ? argv[1] : "domoctopus.jsonc";

	verbose_init(argv[0]);

	text = read_file(path);

	test_good(path);
	test_broken();
	test_insecure();
	test_room_temperature();
	test_path();
	test_bool();

	printf("%d checks, %d failures\n", checks, failures);

	return failures?EXIT_FAILURE:EXIT_SUCCESS;
}

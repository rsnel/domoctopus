/* the modes of the aircos in domoctopus: the selects in HA, restoring
 * them, the conflict (heat and cool), what would be sent (dry run) */
#define main new_main
#include "domoctopus.c"
#undef main
#include "fakes.h"
static int count(const char *s) { int n = 0; for (int i = 0; i < fake_n; i++) if (strstr(fake_log[i], s)) n++; return n; }
static const char *last(const char *s) { for (int i = fake_n - 1; i >= 0; i--) if (strstr(fake_log[i], s)) return fake_log[i]; return ""; }
int fails;
#define CHECK(c, m) do { if (c) printf("ok:   %s\n", m); else { printf("FAIL: %s\n", m); fails++; } } while (0)

static airco_t *airco(const char *id) {
	for (int i = 0; i < data.cfg.no_aircos; i++) if (!strcmp(data.cfg.aircos[i].id, id)) return &data.cfg.aircos[i];
	return NULL;
}

static void choose(const char *id, const char *mode) {
	airco_t *a = airco(id);
	struct mosquitto_message msg = { .topic = a->am_command, .payload = (void*)mode, .payloadlen = strlen(mode) };
	on_airco_mode_command(&data, &msg, a);
}

static void faikin(const char *id, int power, const char *mode) {
	airco_t *a = airco(id);
	json_decref(a->state);
	a->state = json_pack("{s: b, s: s, s: f}", "power", power, "mode", mode, "Wh", 1000.0);
	a->heard = monotonic_s();
}

/* what would be sent to an airco (from the status of airco_manage) */
static json_t *wanted(const char *id) {
	static json_t *all;
	json_decref(all);
	all = json_loads(data.airco_json, 0, NULL);
	size_t i; json_t *a;
	json_array_foreach(json_object_get(all, "aircos"), i, a)
		if (!strcmp(json_string_value(json_object_get(a, "airco")), id)) return a;
	return NULL;
}

static void run(void) {
	fake_n = 0;
	airco_manage(&data);
	airco_manage(&data);	/* within 10 s: nothing */
}

int main(int argc, char *argv[]) {
	verbose_init(argv[0]); verbose = 0;
	strenum_init(&hvacmode, hvacmode_elts, 6, 58, hvacmode_lookup, 3);
	if (config_load(&data.cfg, argv[1])) { fprintf(stderr, "%s\n", data.cfg.error); return 1; }
	setup_inverters(&data); data.m = (void*)1; data.device = json_object();
	pthread_mutex_init(&data.mutex, NULL);
	pthread_mutex_init(&data.solar_mutex, NULL);
	shashtbl_init_simple(&data.topics, 5, 1);
	add_config_topics(&data);

	airco_t *kelder = airco("airco_kelderhal"), *salon = airco("airco_salon");
	CHECK(kelder && kelder->am_command && !strcmp(kelder->am_command, "domoctopus/airco_kelderhal/mode/command") &&
			shashtbl_search_elt_bykey(&data.topics, kelder->am_command) &&
			shashtbl_search_elt_bykey(&data.topics, kelder->am_state), "a select per airco, subscribed");
	CHECK(kelder->am_mode == -1, "no mode until chosen or restored");

	// discovery
	fake_n = 0;
	on_airco_mode_init(&data, kelder);
	on_airco_mode_init(&data, salon);
	CHECK(count("homeassistant/select/airco_kelderhal_mode/config") == 1 &&
			strstr(last("airco_kelderhal_mode/config"), "\"command_topic\": \"domoctopus/airco_kelderhal/mode/command\""),
			"the select in HA (the log cuts off the options)");
	CHECK(count("homeassistant/binary_sensor/airco_conflict/config") == 1, "the conflict sensor, once");

	// restored from the retained state, but not over a choice
	json_t *j = json_pack("{s: s}", "mode", "heat");
	on_airco_mode_state(&data, j, kelder->am_state, kelder);
	CHECK(kelder->am_mode == AM_HEAT, "restored: heat");
	choose("airco_salon", "heat");
	CHECK(salon->am_mode == AM_HEAT && strstr(last("domoctopus/airco_salon/mode/state"), "\"mode\": \"heat\""),
			"chosen in HA: state published");
	json_decref(j);
	j = json_pack("{s: s}", "mode", "cool");
	on_airco_mode_state(&data, j, salon->am_state, salon);
	CHECK(salon->am_mode == AM_HEAT, "a late retained state does not override the choice");
	json_decref(j);
	choose("airco_salon", "fan");
	CHECK(salon->am_mode == AM_HEAT, "an unknown mode is ignored");

	// winter, the CV auto switch on, the heat pump is cheaper this quarter
	data.on = 1;
	time_t t = time(NULL);
	dayplan.cmd_start = t - t%900; dayplan.cmd_heat = 1;
	for (int i = 0; i < data.cfg.no_aircos; i++) faikin(data.cfg.aircos[i].id, 0, "heat");
	for (int r = 0; r < kelder->no_rooms; r++) {
		kelder->rooms[r]->setpoint = 19 + r; kelder->rooms[r]->setpoint_valid = 1;
		kelder->rooms[r]->temp = 18.6 + 1.0*r; kelder->rooms[r]->temp_valid = 1;	/* 0.4 below, 0.4 below ... */
	}
	if (kelder->no_rooms > 1) kelder->rooms[1]->temp = 19.2;	/* 0.8 below: the reference */
	run();
	CHECK(strstr(last("domoctopus/airco/conflict"), "\"conflict\": false"), "winter: no conflict");
	char want[96];
	snprintf(want, sizeof(want), "\"target\":%.1f", 19.0 + kelder->no_rooms - 1);
	CHECK(strstr(last("domoctopus/airco_kelderhal/wanted"), "\"power\":true") &&
			strstr(last("domoctopus/airco_kelderhal/wanted"), "\"mode\":\"heat\"") &&
			strstr(last("domoctopus/airco_kelderhal/wanted"), want) &&
			strstr(last("domoctopus/airco_kelderhal/wanted"), "\"sent\":false"),
			"heat pump cheaper: on, heat, the highest setpoint of the basement rooms, not sent");
	CHECK(count("domoctopus/airco_kelderhal/wanted") == 1, "once, then only on a change");
	{
		json_t *w = wanted("airco_kelderhal"), *p = json_object_get(w, "payload");
		int ref = kelder->no_rooms > 1 ? 1 : 0;
		double env = kelder->rooms[ref]->temp, sp = kelder->rooms[ref]->setpoint;
		CHECK(!strcmp(json_string_value(json_object_get(w, "topic")), "command/kelder.daikin.iot/control"),
				"remote: to command/<name>/control");
		CHECK(json_is_true(json_object_get(p, "power")) &&
				!strcmp(json_string_value(json_object_get(p, "mode")), "H") &&
				fabs(json_real_value(json_object_get(p, "env")) - env) < 1e-9 &&
				fabs(json_real_value(json_array_get(json_object_get(p, "target"), 0)) - (sp - 0.5)) < 1e-9 &&
				fabs(json_real_value(json_array_get(json_object_get(p, "target"), 1)) - (sp + 0.5)) < 1e-9,
				"power, H, env of the room furthest below its setpoint, target its setpoint +- 0.5");
		CHECK(!strcmp(json_string_value(json_object_get(w, "reference_room")), kelder->rooms[ref]->id) &&
				json_integer_value(json_object_get(w, "every")) == 60, "the reference room, every 60 s");
		CHECK(json_is_false(json_object_get(p, "econo")) && json_is_false(json_object_get(w, "sent")),
				"not discharging: econo false; dry run: not sent");
		CHECK(count("PUB command/") == 0, "dry run: nothing to the aircos");
	}

	// the battery discharges for profit: economic mode
	snprintf(data.plan_command, sizeof(data.plan_command), "DISCHARGE");
	airco_last = 0;
	run();
	CHECK(json_is_true(json_object_get(json_object_get(wanted("airco_kelderhal"), "payload"), "econo")),
			"DISCHARGE: econo true");
	snprintf(data.plan_command, sizeof(data.plan_command), "ZERO");

	// the CV auto switch off: hands off
	data.on = 0;
	airco_last = 0;
	run();
	CHECK(json_is_null(json_object_get(wanted("airco_kelderhal"), "payload")) &&
			strstr(json_string_value(json_object_get(wanted("airco_kelderhal"), "why")), "CV auto"),
			"CV auto off: nothing for the airco");
	data.on = 1;

	// really sending: on a change, again after control_interval, not retained
	data.cfg.airco_send = 1;
	airco_last = 0;
	run();
	CHECK(count("PUB command/kelder.daikin.iot/control={\"power\":true,\"econo\":false,\"mode\":\"H\"") == 1,
			"send on: the control message to the kelder");
	CHECK(count("PUB command/voorslaapkamer.daikin.iot/control=") == 1 &&
			strstr(last("domoctopus/airco_voorslaapkamer/wanted"), "\"chosen\":\"auto (heat)\""),
			"no mode chosen: auto (heat: outside unknown), controlled (no setpoint here: off, gas)");
	CHECK(json_is_true(json_object_get(wanted("airco_kelderhal"), "sent")), "sent: true");
	airco_last = 0;
	run();
	CHECK(count("PUB command/kelder.daikin.iot/control") == 0, "unchanged within 60 s: not again");
	data.on = 0;
	airco_last = 0;
	run();
	CHECK(count("PUB command/") == 0, "CV auto off: nothing sent");
	data.on = 1;
	airco_last = 0;
	run();
	CHECK(count("PUB command/kelder.daikin.iot/control") == 1, "CV auto on again: sent at once");

	// the gas heating of the basement rooms: off while the airco heats
	// a basement room with gas heating (the kelderhal itself has none)
	room_t *kr = NULL;
	for (int r = 0; r < kelder->no_rooms && !kr; r++)
		if (kelder->rooms[r]->no_zones || kelder->rooms[r]->no_radiators) kr = kelder->rooms[r];
	CHECK(kr->airco_heats != 0, "the basement rooms are marked heated by the airco");
	for (int r = 0; r < kelder->no_rooms; r++) { kelder->rooms[r]->temp = 15; kelder->rooms[r]->mode = MODE_HEAT; }
	// warmtevraag works out the temperature itself: give the sensors one
	for (int r = 0; r < kelder->no_rooms; r++)
		for (int k = 0; k < kelder->rooms[r]->no_sensors; k++) {
			sensor_t *se = kelder->rooms[r]->sensors[k].sensor;
			se->temp = 15; se->valid = 1; se->when = monotonic_s();
		}
	fake_n = 0;
	data.cfg.airco_keep_floor = 0;
	warmtevraag(&data);
	int any_open = 0;
	for (int r = 0; r < kelder->no_rooms; r++) any_open |= kelder->rooms[r]->open;
	CHECK(!any_open && kr->by_airco && !kr->floor_only,
			"keep_floor_heating false: 15 degrees, but the airco heats: no gas (zones and valves closed)");
	// keep_floor_heating (the default): the floor heating stays, the airco on top
	data.cfg.airco_keep_floor = 1;
	warmtevraag(&data);
	any_open = 0;
	for (int r = 0; r < kelder->no_rooms; r++) any_open |= kelder->rooms[r]->open;
	CHECK(kr->no_zones && any_open && kr->open && kr->by_airco && kr->floor_only && data.demand,
			"keep_floor_heating: the zones of the room stay open, warmtevraag");
	// it can't keep up for an hour: gas should help (a notice, nothing switches)
	for (int r = 0; r < kelder->no_rooms; r++) kelder->rooms[r]->behind_since = monotonic_s() - 3700;
	airco_last = 0;
	run();
	CHECK(strstr(last("domoctopus/airco/behind"), "\"behind\": true") &&
			strstr(last("domoctopus/airco/behind"), "gas should help"), "behind for an hour: the notice");
	CHECK(kr->airco_heats != 0, "and the airco keeps heating");


	// dry run: the gas heating as always
	data.cfg.airco_send = 0;
	airco_last = 0;
	run();
	CHECK(kr->airco_heats == 0 && strstr(last("domoctopus/airco/behind"), "\"behind\": false"),
			"dry run: not heated by the airco, no notice");

	// a room with only an airco (the kelderhal): its own temperature
	// and setpoint, but never a question for the boiler
	{
		room_t *ah = NULL;
		for (int r = 0; r < data.cfg.no_rooms && !ah; r++)
			if (!strcmp(data.cfg.rooms[r].id, "kelderhal")) ah = &data.cfg.rooms[r];
		CHECK(ah && !ah->no_zones && !ah->no_radiators && ah->no_aircos, "kelderhal: only the airco");
		for (int k = 0; k < ah->no_sensors; k++) {
			sensor_t *se = ah->sensors[k].sensor;
			se->temp = 14; se->valid = 1; se->when = monotonic_s();
		}
		ah->setpoint = 20; ah->setpoint_valid = 1; ah->mode = MODE_HEAT;
		warmtevraag(&data);
		CHECK(ah->temp_valid && fabs(ah->temp - (14 + ah->sensors[0].offset)) < 1e-9 && !ah->open,
				"airco-only room: temperature from its first sensor, never open (no gas)");
	}

	// the climate of all its rooms off in HA: the airco off as well
	data.cfg.airco_send = 1;
	for (int r = 0; r < kelder->no_rooms; r++) kelder->rooms[r]->mode = MODE_OFF;
	airco_last = 0;
	run();
	CHECK(count("PUB command/kelder.daikin.iot/control={\"power\":false}") == 1 &&
			strstr(last("domoctopus/airco_kelderhal/wanted"), "is off\""),
			"climate off: the airco off, the reason");
	CHECK(kr->airco_heats == 0, "and it no longer heats the room");
	for (int r = 0; r < kelder->no_rooms; r++) kelder->rooms[r]->mode = MODE_HEAT;
	airco_last = 0;
	run();
	CHECK(count("PUB command/kelder.daikin.iot/control={\"power\":true") == 1, "climate auto again: on");

	// a room set to cool in HA: its airco cools to its setpoint, an auto
	// airco that would heat is off (gas), a room set to cool has no gas
	{
		room_t *rc = NULL;
		for (int r = 0; r < kelder->no_rooms; r++)
			if (kelder->rooms[r]->no_zones) rc = kelder->rooms[r];
		rc->mode = MODE_COOL; rc->temp = 24; rc->temp_valid = 1; rc->setpoint = 21; rc->setpoint_valid = 1;
		// only an airco in auto follows a room set to cool, and only when
		// no room asks for heat (then nothing cools): the kelder in auto,
		// the other rooms at their setpoint (restored after this block)
		int kelder_mode = kelder->am_mode;
		choose("airco_kelderhal", "auto");
		double saved_temp[64];
		for (int r = 0; r < data.cfg.no_rooms && r < 64; r++) {
			room_t *room = &data.cfg.rooms[r];
			saved_temp[r] = room->temp;
			if (room != rc && room->setpoint_valid) room->temp = room->setpoint;
		}
		airco_last = 0;
		run();
		CHECK(count("PUB command/kelder.daikin.iot/control={\"power\":true,\"econo\":false,\"mode\":\"C\",\"env\":24.0,\"target\":[20.5,21.5]}") == 1,
				"a room set to cool: the airco cools to its setpoint");
		CHECK(strstr(last("domoctopus/airco_kelderhal/wanted"), "a room is set to cool") != NULL, "the reason");
		CHECK(strstr(last("domoctopus/airco_voorslaapkamer/wanted"), "another airco cools") != NULL &&
				strstr(last("domoctopus/airco_voorslaapkamer/wanted"), "\"power\":false"),
				"an auto airco that would heat: off");
		warmtevraag(&data);
		CHECK(!rc->open && rc->airco_cools && rc->airco_heats == 0, "a room set to cool: no gas, cooled");
		rc->mode = MODE_HEAT;
		for (int r = 0; r < data.cfg.no_rooms && r < 64; r++) data.cfg.rooms[r].temp = saved_temp[r];
		choose("airco_kelderhal", kelder_mode == AM_HEAT ? "heat" : "auto");

		// the modes from HA: auto of before is heat, cool only with an airco
		room_t *bad = NULL;
		for (int r = 0; r < data.cfg.no_rooms; r++)
			if (!data.cfg.rooms[r].no_aircos && data.cfg.rooms[r].no_zones) bad = &data.cfg.rooms[r];
		json_t *js = json_string("auto");
		on_room_mode_command(&data, js, "t", rc);
		CHECK(rc->mode == MODE_HEAT, "auto: heat");
		json_decref(js); js = json_string("cool");
		on_room_mode_command(&data, js, "t", rc);
		CHECK(rc->mode == MODE_COOL, "cool with an airco");
		on_room_mode_command(&data, js, "t", bad);
		CHECK(bad->mode == MODE_HEAT, "cool without an airco: heat");
		json_decref(js);
		rc->mode = MODE_HEAT;
		airco_last = 0;
		run();
	}
	data.cfg.airco_send = 0;
	airco_last = 0;
	run();
	warmtevraag(&data);
	any_open = 0;
	for (int r = 0; r < kelder->no_rooms; r++) any_open |= kelder->rooms[r]->open;
	CHECK(any_open && !kr->by_airco, "dry run: 15 degrees, the gas heats");

	// a stale confirmation (mangrid stopped): gas again
	data.cfg.airco_send = 1;
	airco_last = 0;
	run();
	for (int r = 0; r < kelder->no_rooms; r++) kelder->rooms[r]->airco_heats = monotonic_s() - AIRCO_HEATS_FRESH - 1;
	warmtevraag(&data);
	any_open = 0;
	for (int r = 0; r < kelder->no_rooms; r++) any_open |= kelder->rooms[r]->open;
	CHECK(any_open, "no confirmation for 2 minutes: the gas heats again");
	data.cfg.airco_send = 0;

	// within 10 s nothing new
	run();
	CHECK(count("domoctopus/airco_kelderhal/wanted") == 0, "within 10 s: nothing");

	// gas cheaper (the next round)
	dayplan.cmd_heat = 0;
	airco_last = 0;
	run();
	CHECK(strstr(last("domoctopus/airco_kelderhal/wanted"), "\"power\":false") &&
			strstr(last("domoctopus/airco_kelderhal/wanted"), "gas is cheaper"), "gas cheaper: off");
	CHECK(json_dumps(json_object_get(wanted("airco_kelderhal"), "payload"), JSON_COMPACT) &&
			!strcmp(json_dumps(json_object_get(wanted("airco_kelderhal"), "payload"), JSON_COMPACT),
				"{\"power\":false}"), "off: only power false");

	// the impossible choice: the basement on dry, the salon on heat
	choose("airco_kelderhal", "dry");
	run();
	CHECK(strstr(last("domoctopus/airco/conflict"), "\"conflict\": true") &&
			strstr(last("domoctopus/airco/conflict"), "airco_kelderhal is set to dry") &&
			strstr(last("domoctopus/airco/conflict"), "airco_salon is set to heat"),
			"a choice takes effect at once: heat and dry is a conflict");
	CHECK(strstr(last("domoctopus/airco_kelderhal/wanted"), "\"mode\":\"dry\""), "dry wanted anyway");
	{
		json_t *p = json_object_get(wanted("airco_kelderhal"), "payload");
		CHECK(!strcmp(json_string_value(json_object_get(p, "mode")), "D") && json_object_get(p, "env") &&
				!json_object_get(p, "target"), "dry: D, env, no target (the unit keeps its own)");
	}
	fake_n = 0;
	airco_last = 0;
	airco_manage(&data);
	CHECK(count("domoctopus/airco/conflict") == 0, "the same conflict: not again");

	// summer: everything cool or dry (or off), but someone heats in the voorslaapkamer
	for (int i = 0; i < data.cfg.no_aircos; i++)
		if (strcmp(data.cfg.aircos[i].id, "airco_kelderhal") && strcmp(data.cfg.aircos[i].id, "airco_salon"))
			choose(data.cfg.aircos[i].id, "off");
	choose("airco_salon", "cool");
	run();
	CHECK(strstr(last("domoctopus/airco/conflict"), "\"conflict\": false"), "dry and cool: fine");
	faikin("airco_voorslaapkamer", 1, "heat");
	airco_last = 0;
	run();
	CHECK(strstr(last("domoctopus/airco/conflict"), "airco_voorslaapkamer is heating"),
			"a unit heating by hand: a conflict");

	// the status page
	pthread_mutex_lock(&data.mutex);
	json_t *s = status_json(&data);
	pthread_mutex_unlock(&data.mutex);
	CHECK(json_is_true(json_object_get(json_object_get(s, "airco_modes"), "conflict")) &&
			json_array_size(json_object_get(json_object_get(s, "airco_modes"), "aircos")) == (size_t)data.cfg.no_aircos,
			"on the status page");
	json_decref(s);

	printf(fails ? "%d FAILURES\n" : "ALL OK\n", fails);
	return fails != 0;
}

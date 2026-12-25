/* config.c - read and check domoctopus.jsonc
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
#include <strings.h>
#include <stdarg.h>
#include <errno.h>
#include <sys/stat.h>
#include "verbose.h"
#include "config.h"
#include "sky.h"
#include "batplan.h"
#include "dayplan.h"

/* the file is JSON with // comments; every error message names the
 * place in the file like rooms.salon.sensors[2] */

static config_t *current; // the one config_load() works on

static int fail(const char *where, const char *fmt, ...) {
	va_list ap;
	char msg[256];

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);

	// the first error is the interesting one
	if (!current->error[0])
		snprintf(current->error, sizeof(current->error), "%s: %s", where, msg);

	return -1;
}

/* strict unpack: keys that are not in the format are errors (typos) */
static int unpack(json_t *j, const char *where, const char *fmt, ...) {
	json_error_t error;
	va_list ap;

	va_start(ap, fmt);
	int ret = json_vunpack_ex(j, &error, JSON_STRICT, fmt, ap);
	va_end(ap);

	if (ret) return fail(where, "%s", error.text);

	return 0;
}

static char *xasprintf(const char *fmt, ...) {
	va_list ap;
	char *s;

	va_start(ap, fmt);
	if (vasprintf(&s, fmt, ap) == -1) FATAL("out of memory");
	va_end(ap);

	return s;
}

static void *xcalloc(size_t n, size_t size) {
	void *p = calloc(n ? n : 1, size);
	if (!p) FATAL("out of memory");
	return p;
}

/* ids end up in MQTT topics */
static int check_id(const char *where, const char *id) {
	if (!*id) return fail(where, "empty id");
	for (const char *p = id; *p; p++)
		if (!(*p >= 'a' && *p <= 'z') && !(*p >= '0' && *p <= '9') && *p != '_')
			return fail(where, "id \"%s\" may only contain a-z, 0-9 and _", id);
	return 0;
}

/* replace // comments outside strings by spaces, newlines stay, so
 * line numbers in error messages are right */
static void strip_comments(char *s, size_t len) {
	int in_string = 0;

	for (size_t i = 0; i < len; i++) {
		if (in_string) {
			if (s[i] == '\\' && i + 1 < len) i++;
			else if (s[i] == '"') in_string = 0;
		} else if (s[i] == '"') {
			in_string = 1;
		} else if (s[i] == '/' && i + 1 < len && s[i+1] == '/') {
			while (i < len && s[i] != '\n') s[i++] = ' ';
		}
	}
}

/* the value at path a.b.c, or NULL */
static json_t *json_path(json_t *j, const char *path) {
	char key[64];

	while (j && *path) {
		size_t len = strcspn(path, ".");
		if (len >= sizeof(key)) return NULL;
		memcpy(key, path, len);
		key[len] = '\0';
		j = json_object_get(j, key);
		path += len;
		if (*path == '.') path++;
	}

	return j;
}

int json_path_number(json_t *j, const char *path, double *out) {
	j = json_path(j, path);

	if (!json_is_number(j)) return -1;

	*out = json_number_value(j);

	return 0;
}

int json_path_bool(json_t *j, const char *path, int *out) {
	const char *s;

	j = json_path(j, path);

	if (json_is_boolean(j)) {
		*out = json_is_true(j);
		return 0;
	}

	if (json_is_integer(j) && (json_integer_value(j) == 0 || json_integer_value(j) == 1)) {
		*out = json_integer_value(j);
		return 0;
	}

	if (!json_is_string(j)) return -1;

	s = json_string_value(j);
	if (!strcasecmp(s, "on") || !strcasecmp(s, "true") || !strcmp(s, "1")) *out = 1;
	else if (!strcasecmp(s, "off") || !strcasecmp(s, "false") || !strcmp(s, "0")) *out = 0;
	else return -1;

	return 0;
}

static int sensor_fresh(const sensor_t *s, int max_age, time_t now) {
	return s->valid && !s->offline && (max_age == 0 || now - s->when <= max_age);
}

static int cmp_double(const void *a, const void *b) {
	double x = *(const double*)a, y = *(const double*)b;
	return (x > y) - (x < y);
}

int room_temperature(const room_t *r, time_t now, double *out) {
	double v[r->no_sensors ? r->no_sensors : 1];
	int n = 0;

	for (int i = 0; i < r->no_sensors; i++) {
		const room_sensor_t *rs = &r->sensors[i];
		if (!sensor_fresh(rs->sensor, r->max_age, now)) continue;
		v[n++] = rs->sensor->temp + rs->offset;
		if (r->combine == COMBINE_PRIORITY) break;
	}

	if (!n) return 0;

	if (r->combine == COMBINE_MEDIAN) {
		qsort(v, n, sizeof(*v), cmp_double);
		*out = n%2 ? v[n/2] : (v[n/2 - 1] + v[n/2])/2;
	} else {
		double sum = 0;
		for (int i = 0; i < n; i++) sum += v[i];
		*out = sum/n;
	}

	return 1;
}

/* { "board": <id>, "channel": <n>, <active_key>: s, <inactive_key>: s } */
static int parse_relay(json_t *j, const char *where, json_t *boards,
		const char *active_key, const char *inactive_key, relay_t *r) {
	const char *board;
	int channel;
	json_t *b, *notes;
	const char *btopic;

	if (unpack(j, where, "{s: s, s: i, s: s, s: s}", "board", &board,
				"channel", &channel, active_key, &r->active,
				inactive_key, &r->inactive)) return -1;

	if (!(b = json_object_get(boards, board)))
		return fail(where, "unknown relay board \"%s\"", board);

	if (unpack(b, "relay_boards", "{s: s, s?: o, s?: s}", "topic", &btopic, "notes", &notes,
				"host", &(const char *){ NULL })) return -1;

	if (channel < 1) return fail(where, "channel must be 1 or more");

	r->topic = xasprintf("%s/in/r%d", btopic, channel);
	r->state_topic = xasprintf("%s/out/r%d", btopic, channel);
	r->channel = channel;
	for (int i = 0; i < current->no_boards; i++)
		if (!strcmp(current->boards[i].id, board)) r->board = &current->boards[i];

	return 0;
}

static int parse_boards(config_t *c, json_t *j) {
	const char *id;
	json_t *b;
	int i = 0;

	if (!json_is_object(j)) return fail("relay_boards", "must be an object");

	c->no_boards = json_object_size(j);
	c->boards = xcalloc(c->no_boards, sizeof(*c->boards));

	json_object_foreach(j, id, b) {
		board_t *board = &c->boards[i++];
		char where[128];

		json_t *notes = NULL, *v;
		const char *ch;

		snprintf(where, sizeof(where), "relay_boards.%s", id);
		if (unpack(b, where, "{s: s, s?: o, s?: s}", "topic", &board->topic, "notes", &notes,
					"host", &board->host)) return -1;
		board->id = id;
		board->out_topic = xasprintf("%s/out/#", board->topic);
		if (!notes) continue;
		snprintf(where, sizeof(where), "relay_boards.%s.notes", id);
		if (!json_is_object(notes)) return fail(where, "must be an object: { \"<channel>\": \"what it is for\" }");
		board->notes = xcalloc(json_object_size(notes), sizeof(*board->notes));
		json_object_foreach(notes, ch, v) {
			char *end;
			long n = strtol(ch, &end, 10);
			if (!*ch || *end || ch[0] == '0' || n < 1 || n > 1000)
				return fail(where, "\"%s\" is not a channel (1, 2, ...)", ch);
			if (!json_is_string(v) || !*json_string_value(v))
				return fail(where, "channel %ld: a text, what it is for", n);
			board->notes[board->no_notes].channel = n;
			board->notes[board->no_notes++].text = json_string_value(v);
		}
	}

	return 0;
}

static airco_t *find_airco(config_t *c, const char *id) {
	for (int i = 0; i < c->no_aircos; i++)
		if (!strcmp(c->aircos[i].id, id)) return &c->aircos[i];
	return NULL;
}

/* only what the status page and the sensors need, the rest of an
 * airco (control, band, cop, ...) is checked in a later version */
/* the parts of heat_price that are used already (the rest is checked
 * in a later version): outdoor_temperature (sensors) and
 * gas.boiler_efficiency */
static int parse_heat_price(config_t *c, json_t *j) {
	json_t *outdoor, *gas, *e;
	size_t k;

	c->boiler_efficiency = 0.94;	// Nefit TrendLine II, seasonal, upper value
	if (!j) return 0;
	if (!json_is_object(j)) return fail("heat_price", "must be an object");

	if ((gas = json_object_get(j, "gas")) && json_object_get(gas, "boiler_efficiency")) {
		e = json_object_get(gas, "boiler_efficiency");
		if (!json_is_number(e) || json_number_value(e) < 0.5 || json_number_value(e) > 1.1)
			return fail("heat_price.gas", "boiler_efficiency must be a number between 0.5 and 1.1");
		c->boiler_efficiency = json_number_value(e);
	}

	if (!(outdoor = json_object_get(j, "outdoor_temperature"))) return 0;
	if (!json_is_array(outdoor)) return fail("heat_price", "outdoor_temperature must be a list of sensors");
	c->no_outdoor = json_array_size(outdoor);
	c->outdoor = xcalloc(c->no_outdoor ? c->no_outdoor : 1, sizeof(*c->outdoor));
	json_array_foreach(outdoor, k, e) {
		const char *id = json_string_value(e);
		for (int i = 0; id && i < c->no_sensors; i++)
			if (!strcmp(c->sensors[i].id, id)) c->outdoor[k] = &c->sensors[i];
		if (!c->outdoor[k]) return fail("heat_price.outdoor_temperature", "unknown sensor %s",
				id ? id : "(not a string)");
	}

	return 0;
}

/* airco -> the rooms that list it */
static void link_aircos(config_t *c) {
	for (int i = 0; i < c->no_aircos; i++) {
		airco_t *a = &c->aircos[i];

		a->rooms = xcalloc(c->no_rooms ? c->no_rooms : 1, sizeof(*a->rooms));
		for (int r = 0; r < c->no_rooms; r++)
			for (int k = 0; k < c->rooms[r].no_aircos; k++)
				if (c->rooms[r].aircos[k] == a) a->rooms[a->no_rooms++] = &c->rooms[r];
	}
}

static int parse_aircos(config_t *c, json_t *j) {
	const char *id;
	json_t *a;
	int i = 0;

	if (!j) return 0;
	if (!json_is_object(j)) return fail("aircos", "must be an object");

	c->no_aircos = json_object_size(j);
	c->aircos = xcalloc(c->no_aircos ? c->no_aircos : 1, sizeof(*c->aircos));

	json_object_foreach(j, id, a) {
		airco_t *airco = &c->aircos[i++];
		char where[128];

		snprintf(where, sizeof(where), "aircos.%s", id);
		if (check_id(where, id)) return -1;
		airco->id = id;
		const char *indoor = "ftxp20";
		if (json_unpack(a, "{s: s, s?: s, s: s, s?: s}", "type", &airco->type,
					"host", &airco->host, "mqtt_name", &airco->mqtt_name,
					"indoor", &indoor))
			return fail(where, "needs type and mqtt_name (strings), and maybe host and indoor");
		airco->am_mode = -1;
		if (!strcmp(indoor, "ftxp25")) airco->ftxp25 = 1;
		else if (strcmp(indoor, "ftxp20"))
			return fail(where, "indoor must be \"ftxp20\" or \"ftxp25\"");
		if (strcmp(airco->type, "faikin"))
			return fail(where, "unknown type \"%s\", only faikin is supported", airco->type);
		// Faikin publishes its state on state/<name>
		airco->state_topic = xasprintf("state/%s", airco->mqtt_name);
	}

	return 0;
}

static sensor_t *find_sensor(config_t *c, const char *id) {
	for (int i = 0; i < c->no_sensors; i++)
		if (!strcmp(c->sensors[i].id, id)) return &c->sensors[i];
	return NULL;
}

static radiator_t *find_radiator(config_t *c, const char *id) {
	for (int i = 0; i < c->no_radiators; i++)
		if (!strcmp(c->radiators[i].id, id)) return &c->radiators[i];
	return NULL;
}

static zone_t *find_zone(config_t *c, const char *id) {
	for (int i = 0; i < c->no_pumps; i++)
		for (int j = 0; j < c->pumps[i].no_zones; j++)
			if (!strcmp(c->pumps[i].zones[j].id, id)) return &c->pumps[i].zones[j];
	return NULL;
}

/* all ids of zones, radiators, sensors and rooms must be different from
 * each other within their kind; jansson already refuses duplicate keys
 * within one object, zones of different pumps are checked here */
static int check_zone_ids(config_t *c) {
	for (int i = 0; i < c->no_pumps; i++)
		for (int j = 0; j < c->pumps[i].no_zones; j++)
			if (find_zone(c, c->pumps[i].zones[j].id) != &c->pumps[i].zones[j])
				return fail("pumps", "zone %s exists twice", c->pumps[i].zones[j].id);
	return 0;
}

/* optional boiler.supply, without it: onoff */
static int parse_supply(config_t *c, json_t *j) {
	const char *control = "onoff";

	c->supply_control = SUPPLY_ONOFF;
	c->full_deficit = 2.0;
	c->supply_min_change = 2.0;
	c->supply_min_interval = 300;

	if (!j) return 0;

	if (unpack(j, "boiler.supply", "{s?: s, s?: F, s?: F, s?: i}",
				"control", &control,
				"full_deficit", &c->full_deficit,
				"min_change", &c->supply_min_change,
				"min_interval", &c->supply_min_interval)) return -1;

	if (!strcmp(control, "onoff")) c->supply_control = SUPPLY_ONOFF;
	else if (!strcmp(control, "deficit")) c->supply_control = SUPPLY_DEFICIT;
	else return fail("boiler.supply", "control must be \"onoff\" or \"deficit\"");

	if (c->full_deficit < 0.1 || c->full_deficit > 10)
		return fail("boiler.supply", "full_deficit must be between 0.1 and 10");
	if (c->supply_min_change < 1 || c->supply_min_change > 20)
		return fail("boiler.supply", "min_change must be between 1 and 20");
	if (c->supply_min_interval < 0 || c->supply_min_interval > 3600)
		return fail("boiler.supply", "min_interval must be between 0 and 3600");

	return 0;
}

static int parse_boiler(config_t *c, json_t *j) {
	json_t *t, *supply = NULL;

	if (unpack(j, "boiler", "{s: s, s: s, s: F, s: F, s?: o, s: o, s?: s}",
				"data_topic", &c->boiler_topic,
				"heatingtemp_topic", &c->heatingtemp_topic,
				"min_supply_temp", &c->min_supply_temp,
				"max_supply_temp", &c->max_supply_temp,
				"supply", &supply,
				"thermostat", &t, "host", &c->boiler_host)) return -1;

	if (c->min_supply_temp > c->max_supply_temp)
		return fail("boiler", "min_supply_temp is above max_supply_temp");

	if (parse_supply(c, supply)) return -1;

	return unpack(t, "boiler.thermostat", "{s: s, s: s, s: s, s: s, s: F}",
			"data_topic", &c->thermostat_topic,
			"temperature", &c->thermostat_temperature,
			"setpoint", &c->thermostat_setpoint,
			"setpoint_topic", &c->thermostat_setpoint_topic,
			"nudge", &c->nudge);
}

static int parse_pumps(config_t *c, json_t *j, json_t *boards) {
	const char *id;
	json_t *p;
	int i = 0;

	if (!json_is_object(j)) return fail("pumps", "must be an object");

	c->no_pumps = json_object_size(j);
	c->pumps = xcalloc(c->no_pumps, sizeof(*c->pumps));

	json_object_foreach(j, id, p) {
		pump_t *pump = &c->pumps[i++];
		char where[128];
		json_t *relay, *zones, *z;
		const char *idle = "open", *zid;
		int mixing = 0, k = 0;

		snprintf(where, sizeof(where), "pumps.%s", id);
		if (check_id(where, id)) return -1;
		pump->id = id;

		pump->name = id;
		if (unpack(p, where, "{s?: s, s?: b, s: o, s?: s, s: o}",
					"name", &pump->name,
					"mixing_valve", &mixing, "relay", &relay,
					"zones_when_idle", &idle, "zones", &zones)) return -1;

		pump->mixing_valve = mixing;
		if (!strcmp(idle, "open")) pump->idle_open = 1;
		else if (!strcmp(idle, "closed")) pump->idle_open = 0;
		else return fail(where, "zones_when_idle must be \"open\" or \"closed\"");

		if (parse_relay(relay, where, boards, "on", "off", &pump->relay)) return -1;

		if (!json_is_object(zones)) return fail(where, "zones must be an object");
		pump->no_zones = json_object_size(zones);
		pump->zones = xcalloc(pump->no_zones, sizeof(*pump->zones));

		json_object_foreach(zones, zid, z) {
			zone_t *zone = &pump->zones[k++];
			char zwhere[192];
			int disconnected = 0;

			snprintf(zwhere, sizeof(zwhere), "%s.zones.%s", where, zid);
			if (check_id(zwhere, zid)) return -1;
			zone->id = zid;
			zone->pump = pump;
			zone->flow_topic = xasprintf("domoctopus/%s/last_flow", zid);

			if (unpack(z, zwhere, "{s: o, s?: b}", "relay", &relay,
						"disconnected", &disconnected)) return -1;
			zone->disconnected = disconnected;

			if (parse_relay(relay, zwhere, boards, "open", "close", &zone->relay))
				return -1;
		}
	}

	return check_zone_ids(c);
}

static int parse_radiators(config_t *c, json_t *j, json_t *boards) {
	const char *id;
	json_t *r;
	int i = 0;

	if (!json_is_object(j)) return fail("radiators", "must be an object");

	c->no_radiators = json_object_size(j);
	c->radiators = xcalloc(c->no_radiators, sizeof(*c->radiators));

	json_object_foreach(j, id, r) {
		radiator_t *rad = &c->radiators[i++];
		char where[128];
		const char *type;
		json_t *relay;

		snprintf(where, sizeof(where), "radiators.%s", id);
		if (check_id(where, id)) return -1;
		rad->id = id;
		rad->area = id; // until it is assigned to a room

		if (json_unpack(r, "{s: s}", "type", &type))
			return fail(where, "type must be \"trv\" or \"valve\"");

		if (!strcmp(type, "trv")) {
			rad->type = RADIATOR_TRV;
			if (unpack(r, where, "{s: s, s: s, s: s, s: s}",
						"type", &type, "topic", &rad->topic,
						"set_topic", &rad->set_topic,
						"position", &rad->position_path)) return -1;
			rad->availability_topic = xasprintf("%s/availability", rad->topic);
		} else if (!strcmp(type, "valve")) {
			rad->type = RADIATOR_VALVE;
			if (unpack(r, where, "{s: s, s: o}", "type", &type,
						"relay", &relay)) return -1;
			if (parse_relay(relay, where, boards, "open", "close", &rad->relay))
				return -1;
		} else return fail(where, "type must be \"trv\" or \"valve\"");
	}

	return 0;
}

static int parse_sensors(config_t *c, json_t *j) {
	const char *id;
	json_t *s;
	int i = 0;

	if (!json_is_object(j)) return fail("sensors", "must be an object");

	c->no_sensors = json_object_size(j);
	c->sensors = xcalloc(c->no_sensors, sizeof(*c->sensors));

	json_object_foreach(j, id, s) {
		sensor_t *sensor = &c->sensors[i++];
		char where[128];
		const char *topic = NULL, *radiator = NULL, *airco = NULL, *availability = NULL;
		int thermostat = 0, sources;

		snprintf(where, sizeof(where), "sensors.%s", id);
		if (check_id(where, id)) return -1;
		sensor->id = id;

		if (unpack(s, where, "{s?: s, s?: s, s?: s, s?: b, s?: s, s?: s, s?: s, s?: i, s?: s}",
					"topic", &topic, "radiator", &radiator,
					"airco", &airco, "thermostat", &thermostat,
					"temperature", &sensor->temperature_path,
					"humidity", &sensor->humidity_path,
					"battery", &sensor->battery_path,
					"channel", &sensor->channel,
					"availability", &availability)) return -1;

		sources = !!topic + !!radiator + !!airco + !!thermostat;
		if (sources != 1)
			return fail(where, "needs exactly one of topic, radiator, airco or thermostat");

		if (topic) {
			sensor->topic = topic;
			// zigbee2mqtt: <topic>/availability (if enabled there),
			// "availability": "" for none
			if (availability) sensor->availability_topic = *availability ? availability : NULL;
			else if (!strncmp(topic, "zigbee2mqtt/", 12)) {
				char *a;
				if (asprintf(&a, "%s/availability", topic) < 0) return fail(where, "out of memory");
				sensor->availability_topic = a;
			}
		} else if (availability) {
			return fail(where, "availability only with topic");
		} else if (radiator) {
			radiator_t *r = find_radiator(c, radiator);
			if (!r) return fail(where, "unknown radiator %s", radiator);
			if (r->type != RADIATOR_TRV)
				return fail(where, "radiator %s has no sensor (not a TRV)", radiator);
			sensor->topic = r->topic;
		} else if (airco) {
			airco_t *a = find_airco(c, airco);
			if (!a) return fail(where, "unknown airco %s", airco);
			sensor->topic = a->state_topic;
		} else {
			sensor->topic = c->thermostat_topic;
			if (!sensor->temperature_path) sensor->temperature_path = c->thermostat_temperature;
		}

		if (!sensor->temperature_path) return fail(where, "temperature (path in the payload) missing");
		if (sensor->channel < 0) return fail(where, "channel must be positive");
	}

	return 0;
}

/* rooms.<room>.openings: { "<id>": { "type": "window"|"door",
 * "topic": ..., "contact": "contact", "heat_off": bool }, ... } */
static int parse_openings(config_t *c, room_t *room, const char *where, json_t *j) {
	const char *id;
	json_t *o;
	int i = 0;

	if (!json_is_object(j)) return fail(where, "openings must be an object");

	room->no_openings = json_object_size(j);
	room->openings = xcalloc(room->no_openings, sizeof(*room->openings));

	json_object_foreach(j, id, o) {
		opening_t *op = &room->openings[i++];
		char owhere[192];
		int heat_off = -1;

		snprintf(owhere, sizeof(owhere), "%s.openings.%s", where, id);
		if (check_id(owhere, id)) return -1;
		op->id = id;
		op->room = room;
		op->contact_path = "contact";

		if (unpack(o, owhere, "{s: s, s: s, s?: s, s?: b}",
					"type", &op->type, "topic", &op->topic,
					"contact", &op->contact_path,
					"heat_off", &heat_off)) return -1;

		if (strcmp(op->type, "window") && strcmp(op->type, "door"))
			return fail(owhere, "type must be window or door");

		op->heat_off = heat_off == -1 ? !strcmp(op->type, "window") : heat_off;

		// one handler per topic
		for (int r = 0; r < c->no_rooms && c->rooms[r].id; r++)
			for (int k = 0; k < c->rooms[r].no_openings; k++) {
				opening_t *other = &c->rooms[r].openings[k];
				if (other != op && other->topic && !strcmp(other->topic, op->topic))
					return fail(owhere, "topic %s is also used by %s.openings.%s",
							op->topic, c->rooms[r].id, other->id);
			}
	}

	return 0;
}

static int parse_rooms(config_t *c, json_t *j) {
	const char *id;
	json_t *r;
	int i = 0;

	if (!json_is_object(j)) return fail("rooms", "must be an object");

	c->no_rooms = json_object_size(j);
	c->rooms = xcalloc(c->no_rooms, sizeof(*c->rooms));

	json_object_foreach(j, id, r) {
		room_t *room = &c->rooms[i++];
		char where[128];
		const char *combine = "priority";
		json_t *sensors, *hs, *zones = NULL, *radiators = NULL, *raircos = NULL,
		       *relays = NULL, *humidity = NULL, *cool_for = NULL, *openings = NULL, *e;
		int cooling_only = 0;
		size_t k;

		snprintf(where, sizeof(where), "rooms.%s", id);
		if (check_id(where, id)) return -1;
		room->id = id;
		room->setpoint_step = 0.5;
		room->default_setpoint = 18;
		room->open_delay = 60;

		if (unpack(r, where, "{s: s, s?: s, s?: i, s?: F, s?: F, s: o, s: o, s?: o, s?: o, s?: b, s?: o, s?: i}",
					"name", &room->name, "combine", &combine,
					"max_age", &room->max_age,
					"setpoint_step", &room->setpoint_step,
					"default_setpoint", &room->default_setpoint,
					"sensors", &sensors, "heat_sources", &hs,
					"humidity", &humidity, "cool_for", &cool_for,
					"cooling_only", &cooling_only,
					"openings", &openings,
					"open_delay", &room->open_delay)) return -1;

		room->cooling_only = cooling_only;
		if (room->open_delay < 0 || room->open_delay > 3600)
			return fail(where, "open_delay must be between 0 and 3600");
		if (openings && parse_openings(c, room, where, openings)) return -1;

		if (!strcmp(combine, "priority")) room->combine = COMBINE_PRIORITY;
		else if (!strcmp(combine, "median")) room->combine = COMBINE_MEDIAN;
		else if (!strcmp(combine, "mean")) room->combine = COMBINE_MEAN;
		else return fail(where, "combine must be priority, median or mean");

		if (room->max_age < 0) return fail(where, "max_age must be 0 or more");
		if (room->default_setpoint < 5 || room->default_setpoint > 30)
			return fail(where, "default_setpoint must be between 5 and 30");

		if (!json_is_array(sensors)) return fail(where, "sensors must be an array");
		room->no_sensors = json_array_size(sensors);
		room->sensors = xcalloc(room->no_sensors, sizeof(*room->sensors));
		json_array_foreach(sensors, k, e) {
			char swhere[160];
			const char *sid;
			snprintf(swhere, sizeof(swhere), "%s.sensors[%zu]", where, k);
			if (unpack(e, swhere, "{s: s, s?: F}", "sensor", &sid,
						"offset", &room->sensors[k].offset)) return -1;
			if (!(room->sensors[k].sensor = find_sensor(c, sid)))
				return fail(swhere, "unknown sensor %s", sid);
		}

		char hwhere[160];
		snprintf(hwhere, sizeof(hwhere), "%s.heat_sources", where);
		if (unpack(hs, hwhere, "{s?: o, s?: o, s?: o, s?: o}", "zones", &zones,
					"radiators", &radiators, "aircos", &raircos,
					"relays", &relays)) return -1;

		if (relays) return fail(hwhere, "relays are not supported (yet), "
				"a radiator of type valve does the same");

		if (zones) {
			if (!json_is_array(zones)) return fail(hwhere, "zones must be an array");
			room->no_zones = json_array_size(zones);
			room->zones = xcalloc(room->no_zones, sizeof(*room->zones));
			json_array_foreach(zones, k, e) {
				zone_t *z;
				if (!json_is_string(e) || !(z = find_zone(c, json_string_value(e))))
					return fail(hwhere, "unknown zone %s", json_is_string(e) ?
							json_string_value(e) : "(not a string)");
				if (z->disconnected) return fail(hwhere, "zone %s is disconnected", z->id);
				if (z->room) return fail(hwhere, "zone %s is already in room %s",
						z->id, z->room->id);
				z->room = room;
				room->zones[k] = z;
			}
		}

		if (radiators) {
			if (!json_is_array(radiators)) return fail(hwhere, "radiators must be an array");
			room->no_radiators = json_array_size(radiators);
			room->radiators = xcalloc(room->no_radiators, sizeof(*room->radiators));
			json_array_foreach(radiators, k, e) {
				radiator_t *rad;
				if (!json_is_string(e) || !(rad = find_radiator(c, json_string_value(e))))
					return fail(hwhere, "unknown radiator %s", json_is_string(e) ?
							json_string_value(e) : "(not a string)");
				if (rad->room) return fail(hwhere, "radiator %s is already in room %s",
						rad->id, rad->room->id);
				rad->room = room;
				rad->area = room->id;
				room->radiators[k] = rad;
			}
		}

		if (raircos) {
			if (!json_is_array(raircos)) return fail(hwhere, "aircos must be an array");
			room->no_aircos = json_array_size(raircos);
			room->aircos = xcalloc(room->no_aircos ? room->no_aircos : 1, sizeof(*room->aircos));
			json_array_foreach(raircos, k, e) {
				airco_t *a = json_is_string(e) ? find_airco(c, json_string_value(e)) : NULL;
				if (!a) return fail(hwhere, "unknown airco");
				for (size_t l = 0; l < k; l++)
					if (room->aircos[l] == a)
						return fail(hwhere, "airco %s listed twice", a->id);
				room->aircos[k] = a;
			}
		}

		room->action = xasprintf("domoctopus/radiator_%s/action", id);
		room->setpoint_state = xasprintf("domoctopus/radiator_%s/temperature_state", id);
		room->setpoint_command = xasprintf("domoctopus/radiator_%s/temperature_command", id);
		room->mode_state = xasprintf("domoctopus/radiator_%s/mode_state", id);
		room->mode_command = xasprintf("domoctopus/radiator_%s/mode_command", id);
		room->current_temperature = xasprintf("domoctopus/radiator_%s/current_temperature", id);
		room->mode = room->cooling_only ? MODE_OFF : MODE_HEAT;
	}

	// every connected zone and every radiator must be in a room
	for (int p = 0; p < c->no_pumps; p++)
		for (int z = 0; z < c->pumps[p].no_zones; z++) {
			zone_t *zone = &c->pumps[p].zones[z];
			if (!zone->disconnected && !zone->room)
				return fail("rooms", "zone %s is in no room (or mark it disconnected)",
						zone->id);
		}
	for (int k = 0; k < c->no_radiators; k++)
		if (!c->radiators[k].room)
			return fail("rooms", "radiator %s is in no room", c->radiators[k].id);

	return 0;
}

/* the main circuit breakers, one per phase (fuse.c) */
static int parse_fuses(config_t *c, json_t *j) {
	c->fuse_rated = 25;
	c->fuse_ambient = 30;
	if (!j) return 0;
	if (unpack(j, "fuses", "{s?: F, s?: F}", "rated", &c->fuse_rated,
				"ambient", &c->fuse_ambient)) return -1;
	if (c->fuse_rated < 1 || c->fuse_rated > 200)
		return fail("fuses", "rated must be between 1 and 200 (A)");
	if (c->fuse_ambient < -20 || c->fuse_ambient > 80)
		return fail("fuses", "ambient must be between -20 and 80 (°C)");
	return 0;
}

/* what the solar inverters (mangrid "solar") may produce, from the
 * prices and the fuses (solar.c) */
static int parse_solar_control(config_t *c, json_t *j) {
	const char *mode = "off";

	c->solar_mode = SOLAR_MODE_OFF;
	c->solar_target = 50;
	c->solar_margin = 0.8;
	c->solar_horizon = 300;
	c->solar_write_interval = 20;
	if (!j) return 0;
	if (unpack(j, "solar_control", "{s?: s, s?: F, s?: F, s?: F, s?: i}", "mode", &mode,
				"target", &c->solar_target, "margin", &c->solar_margin,
				"horizon", &c->solar_horizon,
				"write_interval", &c->solar_write_interval)) return -1;
	if (!strcmp(mode, "off")) c->solar_mode = SOLAR_MODE_OFF;
	else if (!strcmp(mode, "dry_run")) c->solar_mode = SOLAR_MODE_DRY_RUN;
	else if (!strcmp(mode, "on")) c->solar_mode = SOLAR_MODE_ON;
	else return fail("solar_control", "mode must be \"off\", \"dry_run\" or \"on\"");
	if (c->solar_target < 0 || c->solar_target > 2000)
		return fail("solar_control", "target must be between 0 and 2000 (W)");
	if (c->solar_margin <= 0 || c->solar_margin > 1)
		return fail("solar_control", "margin must be above 0 and at most 1");
	if (c->solar_horizon < 10 || c->solar_horizon > 3600)
		return fail("solar_control", "horizon must be between 10 and 3600 (s)");
	if (c->solar_write_interval < 1 || c->solar_write_interval > 300)
		return fail("solar_control", "write_interval must be between 1 and 300 (s)");
	if (c->solar_mode != SOLAR_MODE_OFF) {
		int n = 0;
		for (int i = 0; i < c->no_inverters; i++) {
			inverter_config_t *inv = &c->inverters[i];
			if (!inv->mangrid || strcmp(inv->mangrid, "solar")) continue;
			n++;
			if (c->solar_mode == SOLAR_MODE_ON && !inv->modbus_host)
				return fail("solar_control", "inverter %s has no modbus_host, "
						"its limit can't be written", inv->name);
		}
		if (!n) return fail("solar_control", "no inverter with \"mangrid\": \"solar\"");
	}
	return 0;
}

/* the HA controls of the battery inverter: needs the inverter with
 * "mangrid": "battery", an si60 with modbus */
static int parse_battery_control(config_t *c, json_t *j) {
	const inverter_config_t *bat = NULL;

	c->battery_keepalive = 60;
	c->battery_limit = 13800;
	c->battery_step = 100;
	if (!j) return 0;
	c->battery_control = 1;
	if (unpack(j, "battery_control", "{s?: i, s?: i, s?: i}", "keepalive", &c->battery_keepalive,
				"limit", &c->battery_limit, "step", &c->battery_step)) return -1;
	if (c->battery_keepalive < 5 || c->battery_keepalive > 250)
		return fail("battery_control", "keepalive must be between 5 and 250 (s), "
				"below the timeout of the cluster (41195)");
	if (c->battery_limit < 100 || c->battery_limit > 100000)
		return fail("battery_control", "limit must be between 100 and 100000 (W)");
	if (c->battery_step < 1 || c->battery_step > c->battery_limit)
		return fail("battery_control", "step must be between 1 W and the limit");
	for (int i = 0; i < c->no_inverters; i++)
		if (c->inverters[i].mangrid && !strcmp(c->inverters[i].mangrid, "battery"))
			bat = &c->inverters[i];
	if (!bat) return fail("battery_control", "no inverter with \"mangrid\": \"battery\"");
	if (strcmp(bat->model, "si60") || !bat->modbus_host)
		return fail("battery_control", "the battery inverter %s must be an si60 with a modbus_host",
				bat->name);
	return 0;
}

/* what the battery should do from the commands in the database (like
 * command_from_db), with the fuses; dry_run: decide and publish, on: the
 * battery mode select of battery_control also gets "Automatic", which
 * makes the plan steer the cluster */
static int parse_battery_plan(config_t *c, json_t *j) {
	const char *mode = "off";
	int bat = 0;

	c->plan_mode = PLAN_MODE_OFF;
	c->plan_max_power = 9000;
	c->plan_soc_min = 11;
	c->plan_vbat_min = 44.8;
	c->plan_bias = 20;
	c->plan_margin = 0.8;
	c->plan_horizon = 300;
	c->plan_refresh = 30;
	c->plan_derate_from = 82;
	c->plan_derate_to = 90;
	c->plan_derate_min = 4000;
	c->plan_bumpy_power = NAN;	// min_power
	c->plan_bumpy_hold = 1800;
	json_t *derate = NULL;
	const char *compare = NULL;
	if (!j) return 0;
	if (unpack(j, "battery_plan", "{s?: s, s?: F, s?: F, s?: F, s?: F, s?: F, s?: F, s?: i, s?: s, "
				"s?: o}",
				"mode", &mode, "max_power", &c->plan_max_power,
				"soc_min", &c->plan_soc_min, "vbat_min", &c->plan_vbat_min,
				"bias", &c->plan_bias, "margin", &c->plan_margin,
				"horizon", &c->plan_horizon, "refresh", &c->plan_refresh,
				"compare_topic", &compare, "derate", &derate)) return -1;
	// the comparison with the script is gone: an old config still loads
	if (compare) WARNING("battery_plan.compare_topic is no longer used, remove it");
	if (json_is_false(derate)) c->plan_derate_from = c->plan_derate_to = 0;
	else if (derate && unpack(derate, "battery_plan.derate", "{s?: F, s?: F, s?: F, s?: F, s?: F}",
				"from", &c->plan_derate_from, "to", &c->plan_derate_to,
				"min_power", &c->plan_derate_min, "bumpy_power", &c->plan_bumpy_power,
				"bumpy_hold", &c->plan_bumpy_hold)) return -1;
	if (isnan(c->plan_bumpy_power)) c->plan_bumpy_power = c->plan_derate_min;
	if (c->plan_derate_to && (c->plan_derate_from < 20 || c->plan_derate_to <= c->plan_derate_from ||
				c->plan_derate_to > 120))
		return fail("battery_plan.derate", "needs 20 <= from < to <= 120 (degrees C)");
	if (c->plan_derate_min < 0 || c->plan_bumpy_power < 0)
		return fail("battery_plan.derate", "min_power and bumpy_power must be positive (W)");
	if (c->plan_bumpy_hold < 0 || c->plan_bumpy_hold > 86400)
		return fail("battery_plan.derate", "bumpy_hold must be between 0 and 86400 (s)");
	if (!strcmp(mode, "off")) c->plan_mode = PLAN_MODE_OFF;
	else if (!strcmp(mode, "dry_run")) c->plan_mode = PLAN_MODE_DRY_RUN;
	else if (!strcmp(mode, "on")) c->plan_mode = PLAN_MODE_ON;
	else return fail("battery_plan", "mode must be \"off\", \"dry_run\" or \"on\"");
	if (c->plan_max_power < 0 || c->plan_max_power > c->battery_limit)
		return fail("battery_plan", "max_power must be between 0 and the limit of "
				"battery_control (%d W)", c->battery_limit);
	if (c->plan_soc_min < 0 || c->plan_soc_min > 100)
		return fail("battery_plan", "soc_min must be between 0 and 100 (%%)");
	if (c->plan_vbat_min < 0 || c->plan_vbat_min > 1000)
		return fail("battery_plan", "vbat_min must be between 0 and 1000 (V)");
	if (fabs(c->plan_bias) > 1000)
		return fail("battery_plan", "bias must be between -1000 and 1000 (W)");
	if (c->plan_margin <= 0 || c->plan_margin > 1)
		return fail("battery_plan", "margin must be above 0 and at most 1");
	if (c->plan_horizon < 10 || c->plan_horizon > 3600)
		return fail("battery_plan", "horizon must be between 10 and 3600 (s)");
	if (c->plan_refresh < 5 || c->plan_refresh > 900)
		return fail("battery_plan", "refresh must be between 5 and 900 (s)");
	if (c->plan_mode == PLAN_MODE_OFF) return 0;
	for (int i = 0; i < c->no_inverters; i++)
		if (c->inverters[i].mangrid && !strcmp(c->inverters[i].mangrid, "battery")) bat = 1;
	if (!bat) return fail("battery_plan", "no inverter with \"mangrid\": \"battery\"");
	if (c->plan_mode == PLAN_MODE_ON && !c->battery_control)
		return fail("battery_plan", "\"on\" needs \"battery_control\" (the mode Automatic)");
	return 0;
}

/* the day-ahead planner (dayplan.c) */
static int parse_day_planner(config_t *c, json_t *j) {
	const char *mode = "off";
	json_t *modes = NULL, *m;
	size_t i;

	c->dayplan_mode = PLAN_MODE_OFF;
	c->dayplan_margin = 0.05;
	c->dayplan_power = 0;
	c->dayplan_eta = 0.926;		/* the counters of the cluster, Oct/Nov 2026 */
	c->dayplan_standby = 100;
	c->dayplan_standby_learned = 1;
	c->dayplan_levels = 121;
	c->dayplan_modes = DP_MODES_ALL;
	c->dayplan_days = 7;
	c->dayplan_heat_pump = 1;
	c->dayplan_extend = 24;
	c->dayplan_fit_days = 400;
	c->dayplan_fit_season = 30;
	c->dayplan_fit_level = 3;
	c->dayplan_heat_min_run = 3600;
	double heat_margin = -1;
	json_t *loss = NULL, *plev = NULL;
	const char *solar_map = NULL, *old_map = NULL;
	c->dayplan_lat = c->dayplan_lon = NAN;
	c->dayplan_sky_learn = 1;
	int steps = 20;
	c->dayplan_nlev = 0;
	c->dayplan_pulse = 1;
	if (!j) return 0;
	if (unpack(j, "day_planner", "{s?: s, s?: F, s?: F, s?: F, s?: F, s?: i, s?: o, s?: i, s?: b, "
				"s?: i, s?: i, s?: i, s?: F, s?: o, s?: o, s?: i, s?: i, s?: s, s?: F, s?: F, s?: b, s?: s, s?: i, s?: b, s?: b}",
				"mode", &mode, "margin", &c->dayplan_margin,
				"power", &c->dayplan_power, "eta", &c->dayplan_eta,
				"standby", &c->dayplan_standby, "levels", &c->dayplan_levels,
				"modes", &modes, "days", &c->dayplan_days,
				"heat_pump", &c->dayplan_heat_pump, "extend", &c->dayplan_extend,
				"fit_days", &c->dayplan_fit_days, "heat_min_run", &c->dayplan_heat_min_run,
				"heat_margin", &heat_margin, "loss", &loss, "power_levels", &plev,
				"power_steps", &steps, "fit_season", &c->dayplan_fit_season,
				"solar_model", &solar_map, "latitude", &c->dayplan_lat,
				"longitude", &c->dayplan_lon, "solar_learn", &c->dayplan_sky_learn,
				"solar_map", &old_map, "fit_level", &c->dayplan_fit_level,
				"standby_learned", &c->dayplan_standby_learned,
				"pulse", &c->dayplan_pulse)) return -1;
	if (old_map)
		return fail("day_planner", "solar_map (the map of before) is replaced by solar_model: "
				"make it with tools/solar_sky.py --model");
	if ((solar_map || !isnan(c->dayplan_lat) || !isnan(c->dayplan_lon)) &&
			!(c->dayplan_lat >= -90 && c->dayplan_lat <= 90 && c->dayplan_lon >= -180 &&
				c->dayplan_lon <= 180))
		return fail("day_planner", "the solar model needs latitude and longitude (degrees)");
	if (solar_map) {
		json_error_t je;
		json_t *m;
		char err[160];
		if (!(m = json_load_file(solar_map, 0, &je)))
			return fail("day_planner", "solar_model %s: %s (line %d)", solar_map, je.text, je.line);
		if (!(c->dayplan_sky = malloc(sizeof(sky_map_t)))) {
			json_decref(m);
			return fail("day_planner", "solar_model: out of memory");
		}
		if (sky_map_load(c->dayplan_sky, m, err, sizeof(err))) {
			json_decref(m);
			free(c->dayplan_sky);
			c->dayplan_sky = NULL;
			return fail("day_planner", "solar_model %s: %s", solar_map, err);
		}
		c->dayplan_sky_json = m;	/* to fill an empty database */
	}
	if (loss) {
		json_t *ch = NULL, *dis = NULL;
		if (unpack(loss, "day_planner.loss", "{s: o, s: o}", "charge", &ch, "discharge", &dis)) return -1;
		for (int k = 0; k < 2; k++) {
			json_t *a = k ? dis : ch;
			double *dst = k ? c->dayplan_ld : c->dayplan_lc;
			if (!json_is_array(a) || json_array_size(a) != 3)
				return fail("day_planner.loss", "charge and discharge: [ W, W/kW, W/kW^2 ]");
			for (int l = 0; l < 3; l++) {
				json_t *x = json_array_get(a, l);
				if (!json_is_number(x) || json_number_value(x) < 0 || json_number_value(x) > 1000)
					return fail("day_planner.loss", "the coefficients must be numbers between 0 and 1000");
				dst[l] = json_number_value(x);
			}
		}
		c->dayplan_lossmodel = 1;
	}
	if (plev) {
		size_t n = json_is_array(plev) ? json_array_size(plev) : 0;
		if (n < 1 || n > DP_LEVELS_MAX)
			return fail("day_planner", "power_levels must be a list of 1 to 32 fractions of power");
		for (size_t l = 0; l < n; l++) {
			json_t *x = json_array_get(plev, l);
			double f = json_is_number(x) ? json_number_value(x) : -1;
			if (!(f > 0 && f <= 1) || (l == 0 && f != 1) || (l > 0 && f >= c->dayplan_frac[l - 1]))
				return fail("day_planner", "power_levels: 1 first, then decreasing fractions above 0");
			c->dayplan_frac[l] = f;
		}
		c->dayplan_nlev = (int)n;
	} else {
		// power_steps: 100%, then down in equal steps
		if (steps < 1 || steps > DP_LEVELS_MAX)
			return fail("day_planner", "power_steps must be between 1 and 32");
		for (int l = 0; l < steps; l++) c->dayplan_frac[l] = 1 - (double)l/steps;
		c->dayplan_nlev = steps;
	}
	if (heat_margin >= 0) WARNING("day_planner.heat_margin is no longer used, remove it");
	if (c->dayplan_heat_min_run < 0 || c->dayplan_heat_min_run > 86400)
		return fail("day_planner", "heat_min_run must be between 0 and 86400 (s)");
	if (c->dayplan_extend < 0 || c->dayplan_extend > 48)
		return fail("day_planner", "extend must be between 0 and 48 (h)");
	if (c->dayplan_fit_level < 0 || c->dayplan_fit_level > 30)
		return fail("day_planner", "fit_level must be between 0 (off) and 30 days");
	if (c->dayplan_fit_season < 0 || c->dayplan_fit_season > 180)
		return fail("day_planner", "fit_season must be between 0 (off) and 180 days");
	if (c->dayplan_fit_days < 7 || c->dayplan_fit_days > 400)
		return fail("day_planner", "fit_days must be between 7 and 400");
	if (!strcmp(mode, "off")) c->dayplan_mode = PLAN_MODE_OFF;
	else if (!strcmp(mode, "dry_run")) c->dayplan_mode = PLAN_MODE_DRY_RUN;
	else if (!strcmp(mode, "on")) c->dayplan_mode = PLAN_MODE_ON;
	else return fail("day_planner", "mode must be \"off\", \"dry_run\" or \"on\"");
	if (c->dayplan_margin < 0 || c->dayplan_margin > 1)
		return fail("day_planner", "margin must be between 0 and 1 (EUR/kWh)");
	if (c->dayplan_power == 0) c->dayplan_power = c->plan_max_power;
	if (c->dayplan_power <= 0 || c->dayplan_power > 100000)
		return fail("day_planner", "power must be between 0 and 100000 (W)");
	if (c->dayplan_eta <= 0.5 || c->dayplan_eta > 1)
		return fail("day_planner", "eta must be above 0.5 and at most 1");
	if (c->dayplan_standby < 0 || c->dayplan_standby > 10000)
		return fail("day_planner", "standby must be between 0 and 10000 (W)");
	if (c->dayplan_levels < 11 || c->dayplan_levels > 1001)
		return fail("day_planner", "levels must be between 11 and 1001");
	if (c->dayplan_days < 1 || c->dayplan_days > 28)
		return fail("day_planner", "days must be between 1 and 28");
	if (modes) {
		if (!json_is_array(modes) || !json_array_size(modes))
			return fail("day_planner", "modes must be a list of commands");
		c->dayplan_modes = 0;
		json_array_foreach(modes, i, m) {
			int cmd = json_is_string(m) ? bp_command(json_string_value(m)) : -1;
			if (cmd < 0) return fail("day_planner", "modes: unknown command, use IDLE, "
					"CHARGE, DISCHARGE, ZERO, NODISC or NOCHRG");
			c->dayplan_modes |= 1u << cmd;
		}
	}
	if (c->dayplan_mode == PLAN_MODE_OFF) return 0;
	if (c->plan_mode == PLAN_MODE_OFF)
		return fail("day_planner", "needs \"battery_plan\" (the fuses, the reserve)");
	return 0;
}

/* the state of charge estimator (batsoc.c, a port of batsoc.php and
 * batstat_program.php): "follow" reads the rows others add to batstats,
 * "log" adds them itself (as command_from_db did) */
/* the jump detector of the transformer temperatures (trafo.c) */
static int parse_transformer(config_t *c, json_t *j) {
	trafo_param_t *p = &c->trafo;

	p->jump = TRAFO_JUMP;
	p->jump_dt = TRAFO_JUMP_DT;
	p->slave_diff = TRAFO_SLAVE_DIFF;
	p->back = TRAFO_BACK;
	p->quiet = TRAFO_QUIET;
	p->rate = TRAFO_RATE;
	p->margin = TRAFO_MARGIN;
	p->resync = TRAFO_RESYNC;
	p->stop = TRAFO_STOP;
	p->mass = TRAFO_MASS;
	p->cp = TRAFO_CP;
	p->drift = TRAFO_DRIFT;
	p->model = 1;
	c->trafo_ambient = NULL;
	if (!j) return 0;
	const char *ambient = NULL;
	if (unpack(j, "transformer", "{s?: F, s?: F, s?: F, s?: F, s?: F, s?: F, s?: F, s?: F, s?: F, "
				"s?: F, s?: F, s?: F, s?: b, s?: s}",
				"jump", &p->jump, "jump_seconds", &p->jump_dt,
				"slave_diff", &p->slave_diff, "back", &p->back,
				"quiet", &p->quiet, "rate", &p->rate, "margin", &p->margin,
				"resync", &p->resync, "stop", &p->stop, "mass", &p->mass,
				"specific_heat", &p->cp, "drift", &p->drift, "model", &p->model,
				"ambient", &ambient)) return -1;
	if (ambient && !(c->trafo_ambient = find_sensor(c, ambient)))
		return fail("transformer", "ambient: no sensor %s", ambient);
	if (!(p->mass >= 1 && p->mass <= 1000))
		return fail("transformer", "mass must be between 1 and 1000 (kg)");
	if (!(p->cp >= 100 && p->cp <= 2000))
		return fail("transformer", "specific_heat must be between 100 and 2000 (J/(kg K))");
	if (!(p->drift >= 0 && p->drift <= 10))
		return fail("transformer", "drift must be between 0 and 10 (K/min)");
	if (!(p->jump > 0 && p->jump <= 50))
		return fail("transformer", "jump must be above 0 and at most 50 (K)");
	if (!(p->jump_dt >= 1 && p->jump_dt <= 3600))
		return fail("transformer", "jump_seconds must be between 1 and 3600 (s)");
	if (!(p->slave_diff > 0 && p->slave_diff <= 100))
		return fail("transformer", "slave_diff must be above 0 and at most 100 (K)");
	if (!(p->back > 0 && p->back < p->slave_diff))
		return fail("transformer", "back must be above 0 and below slave_diff (K)");
	if (!(p->quiet >= 0 && p->quiet <= 86400))
		return fail("transformer", "quiet must be between 0 and 86400 (s)");
	if (!(p->rate >= 0 && p->rate <= 10))
		return fail("transformer", "rate must be between 0 and 10 (K/min)");
	if (!(p->margin >= 0 && p->margin <= 50))
		return fail("transformer", "margin must be between 0 and 50 (K)");
	if (!(p->resync >= p->quiet && p->resync <= 7*86400))
		return fail("transformer", "resync must be at least quiet and at most 604800 (s)");
	if (!(p->stop >= 40 && p->stop <= 200))
		return fail("transformer", "stop must be between 40 and 200 (C)");
	return 0;
}

static int parse_battery_soc(config_t *c, json_t *j) {
	const char *mode = "off";
	int bat = 0;

	c->soc_mode = SOC_MODE_OFF;
	c->soc_interval = 10;
	c->soc_nominal_ah = 3140;
	c->soc_base = "batsoc";
	c->soc_node = "batsoc";
	c->soc_device_name = "Thuisbatterij";
	c->soc_expire = 300;
	c->soc_reserve = 25;
	c->soc_worst_power = 13800;
	c->soc_vbat_cutoff = 44.8;
	c->soc_i_max = 456;
	c->soc_inverters = 3;
	c->soc_loss[0] = 25.8;		/* no-load consumption (data sheet) */
	c->soc_loss[1] = 0.0094;	/* with 25.8 W: 95.8 % at best (data sheet) */
	c->soc_loss[2] = 1.15e-5;	/* the best at about 1.5 kW */
	c->soc_initial_price = 0.25;
	c->soc_t_coef = 3000;		/* fitted on the batstats of Oct/Nov 2026 */
	c->soc_keep = 1;
	c->soc_keep_band = 0.3;
	c->soc_keep_power = 0;
	if (!j) return 0;
	if (unpack(j, "battery_soc", "{s?: s, s?: i, s?: F, s?: s, s?: s, s?: s, s?: i, s?: F, s?: F, "
				"s?: F, s?: F, s?: i, s?: [F, F, F], s?: F, s?: F, s?: b, s?: F, s?: F}",
				"mode", &mode, "interval", &c->soc_interval,
				"nominal_ah", &c->soc_nominal_ah, "base", &c->soc_base,
				"node", &c->soc_node, "device_name", &c->soc_device_name,
				"expire", &c->soc_expire, "reserve", &c->soc_reserve,
				"worst_power", &c->soc_worst_power, "vbat_cutoff", &c->soc_vbat_cutoff,
				"i_max", &c->soc_i_max, "inverters", &c->soc_inverters,
				"loss", &c->soc_loss[0], &c->soc_loss[1], &c->soc_loss[2],
				"initial_price", &c->soc_initial_price, "t_coef", &c->soc_t_coef,
				"keep_reserve", &c->soc_keep, "keep_band", &c->soc_keep_band,
				"keep_power", &c->soc_keep_power)) return -1;
	if (!strcmp(mode, "off")) c->soc_mode = SOC_MODE_OFF;
	else if (!strcmp(mode, "follow")) c->soc_mode = SOC_MODE_FOLLOW;
	else if (!strcmp(mode, "log")) c->soc_mode = SOC_MODE_LOG;
	else return fail("battery_soc", "mode must be \"off\", \"follow\" or \"log\"");
	if (c->soc_interval < 1 || c->soc_interval > 3600)
		return fail("battery_soc", "interval must be between 1 and 3600 (s)");
	if (c->soc_nominal_ah <= 0)
		return fail("battery_soc", "nominal_ah must be above 0 (Ah)");
	if (c->soc_expire < 10)
		return fail("battery_soc", "expire must be at least 10 (s)");
	if (c->soc_reserve < 0 || c->soc_reserve >= 100)
		return fail("battery_soc", "reserve must be between 0 and 100 (%%)");
	if (c->soc_worst_power <= 0 || c->soc_worst_power > 100000)
		return fail("battery_soc", "worst_power must be between 0 and 100000 (W)");
	if (c->soc_vbat_cutoff < 0 || c->soc_i_max <= 0)
		return fail("battery_soc", "vbat_cutoff must be at least 0 (V), i_max above 0 (A)");
	if (c->soc_inverters < 1 || c->soc_inverters > 12)
		return fail("battery_soc", "inverters must be between 1 and 12");
	if (c->soc_keep_band < 0.05 || c->soc_keep_band > 5)
		return fail("battery_soc", "keep_band must be between 0.05 and 5 (%%)");
	if (c->soc_keep_power < 0 || c->soc_keep_power > 100000)
		return fail("battery_soc", "keep_power must be between 0 (the most efficient) and 100000 (W)");
	if (c->soc_loss[0] < 0 || c->soc_loss[1] < 0 || c->soc_loss[2] < 0)
		return fail("battery_soc", "loss: three numbers of at least 0 (W, -, 1/W)");
	if (c->soc_t_coef < 0 || c->soc_t_coef > 20000)
		return fail("battery_soc", "t_coef must be between 0 and 20000 (K)");
	if (fabs(c->soc_initial_price) > 10)
		return fail("battery_soc", "initial_price must be between -10 and 10 (EUR/kWh)");
	if (!*c->soc_base || strpbrk(c->soc_base, "#+") || !*c->soc_node || strpbrk(c->soc_node, "#+/"))
		return fail("battery_soc", "base and node must be MQTT topic levels");
	if (c->soc_mode != SOC_MODE_LOG) return 0;
	for (int i = 0; i < c->no_inverters; i++)
		if (c->inverters[i].mangrid && !strcmp(c->inverters[i].mangrid, "battery")) bat = 1;
	if (!bat) return fail("battery_soc", "\"log\" needs an inverter with \"mangrid\": \"battery\"");
	return 0;
}

/* "heat_loss": what the inverters lose is heat in the house (a known
 * part of the free heat): the battery inverters (their loss model,
 * battery_soc.loss, and the drain of the battery) when battery_inside, the
 * solar inverters a fraction of what they make (0: outside the house) */
static int parse_heat_loss(config_t *c, json_t *j) {
	int inside = 1;

	c->hl_solar_loss = 0.035;	/* SMA Sunny Boy: about 96.5 % (European efficiency) */
	c->hl_battery_inside = 1;
	if (!j) return 0;
	if (unpack(j, "heat_loss", "{s?: b, s?: F}", "battery_inside", &inside,
				"solar_inverter_loss", &c->hl_solar_loss)) return -1;
	c->hl_battery_inside = inside;
	if (c->hl_solar_loss < 0 || c->hl_solar_loss > 0.2)
		return fail("heat_loss", "solar_inverter_loss must be 0 to 0.2 (a fraction of what they make)");
	return 0;
}

/* "beamer": a Hitachi projector (PJ-TX100) on a serial port, the relay
 * of its mains optional */
static int parse_beamer(config_t *c, json_t *j, json_t *boards) {
	json_t *relay = NULL;
	int rtscts = 1;

	c->beamer_name = "Beamer";
	c->beamer_settle = 3;
	c->beamer_warm_up = 60;
	c->beamer_cool_down = 180;
	c->beamer_poll = 10;
	c->beamer_poll_all = 60;
	if (!j) return 0;
	if (unpack(j, "beamer", "{s: s, s?: b, s?: o, s?: s, s?: i, s?: i, s?: i, s?: i, s?: i}",
				"device", &c->beamer_device, "rtscts", &rtscts, "relay", &relay,
				"name", &c->beamer_name, "settle", &c->beamer_settle, "warm_up", &c->beamer_warm_up,
				"cool_down", &c->beamer_cool_down, "poll", &c->beamer_poll,
				"poll_all", &c->beamer_poll_all)) return -1;
	c->beamer_rtscts = rtscts;
	if (relay) {
		if (parse_relay(relay, "beamer: relay", boards, "on", "off", &c->beamer_relay)) return -1;
		c->beamer_has_relay = 1;
	}
	if (c->beamer_settle < 0 || c->beamer_settle > 60) return fail("beamer", "settle must be 0 to 60 s");
	if (c->beamer_warm_up < 5 || c->beamer_cool_down < 5) return fail("beamer", "warm_up and cool_down must be 5 s or more");
	if (c->beamer_poll < 1 || c->beamer_poll_all < c->beamer_poll)
		return fail("beamer", "poll must be 1 s or more, poll_all at least poll");
	c->beamer = 1;
	return 0;
}

/* "fetch": the fetchers that replace the cron jobs; each one has enabled
 * (default false) and minute (every hour at that minute, the default as
 * the cron lines of the README) */
static int parse_fetch(config_t *c, json_t *j) {
	json_t *solar = NULL, *de = NULL, *plants = NULL, *ned = NULL, *zp = NULL, *gas = NULL;

	c->fetch_solar_minute = 7; c->fetch_solar_days = 7;
	c->fetch_de_minute = 23; c->fetch_de_back = 30; c->fetch_de_ahead = 8;
	c->fetch_plants_minute = 53;
	c->fetch_ned_minute = 17; c->fetch_ned_back = 2; c->fetch_ned_ahead = 7;
	c->fetch_ned_key_file = "~/.ned.key";
	c->fetch_zp_minute = 37;
	c->fetch_gas_from = 18; c->fetch_gas_every = 6;
	if (!j) return 0;
	if (unpack(j, "fetch", "{s?: s, s?: o, s?: o, s?: o, s?: o, s?: o, s?: o}", "user_agent", &c->fetch_user_agent,
				"solar", &solar, "de_weather", &de, "plants", &plants, "ned", &ned,
				"zonneplan", &zp, "gas", &gas)) return -1;
	if (solar && unpack(solar, "fetch.solar", "{s?: b, s?: i, s?: i}", "enabled", &c->fetch_solar,
				"minute", &c->fetch_solar_minute, "days_ahead", &c->fetch_solar_days)) return -1;
	if (de && unpack(de, "fetch.de_weather", "{s?: b, s?: i, s?: i, s?: i}", "enabled", &c->fetch_de,
				"minute", &c->fetch_de_minute, "days_back", &c->fetch_de_back,
				"days_ahead", &c->fetch_de_ahead)) return -1;
	if (plants && unpack(plants, "fetch.plants", "{s?: b, s?: i}", "enabled", &c->fetch_plants,
				"minute", &c->fetch_plants_minute)) return -1;
	if (ned && unpack(ned, "fetch.ned", "{s?: b, s?: i, s?: i, s?: i, s?: s}", "enabled", &c->fetch_ned,
				"minute", &c->fetch_ned_minute, "days_back", &c->fetch_ned_back,
				"days_ahead", &c->fetch_ned_ahead, "key_file", &c->fetch_ned_key_file)) return -1;
	if (zp && unpack(zp, "fetch.zonneplan", "{s?: b, s?: i}", "enabled", &c->fetch_zp,
				"minute", &c->fetch_zp_minute)) return -1;
	if (gas && unpack(gas, "fetch.gas", "{s?: b, s?: i, s?: i}", "enabled", &c->fetch_gas,
				"from_hour", &c->fetch_gas_from, "every", &c->fetch_gas_every)) return -1;

	int minutes[] = { c->fetch_solar_minute, c->fetch_de_minute, c->fetch_plants_minute,
		c->fetch_ned_minute, c->fetch_zp_minute };
	for (size_t i = 0; i < sizeof(minutes)/sizeof(*minutes); i++)
		if (minutes[i] < 0 || minutes[i] > 59) return fail("fetch", "a minute must be 0 to 59");
	if (c->fetch_solar_days < 1 || c->fetch_solar_days > 16)
		return fail("fetch.solar", "days_ahead must be 1 to 16 (Open-Meteo)");
	if (c->fetch_de_back < 0 || c->fetch_de_back > 92 || c->fetch_de_ahead < 1 || c->fetch_de_ahead > 16)
		return fail("fetch.de_weather", "days_back must be 0 to 92, days_ahead 1 to 16 (Open-Meteo)");
	if (c->fetch_ned_back < 0 || c->fetch_ned_back > 31 || c->fetch_ned_ahead < 1 || c->fetch_ned_ahead > 14)
		return fail("fetch.ned", "days_back must be 0 to 31 (more: ned_fetch.py by hand), days_ahead 1 to 14");
	if (c->fetch_gas_from < 0 || c->fetch_gas_from > 23 || c->fetch_gas_every < 1 || c->fetch_gas_every > 60)
		return fail("fetch.gas", "from_hour must be 0 to 23, every 1 to 60 (minutes)");
	return 0;
}

static int parse_inverters(config_t *c, json_t *j, json_t *login) {
	const char *id, *right, *password;
	json_t *v;
	int i = 0, solar = 0, battery = 0;

	right = "istl";
	if (unpack(login, "sma_login", "{s?: s, s: s}", "right", &right,
				"password", &password)) return -1;

	if (!json_is_object(j)) return fail("inverters", "must be an object");

	c->no_inverters = json_object_size(j);
	c->inverters = xcalloc(c->no_inverters, sizeof(*c->inverters));

	json_object_foreach(j, id, v) {
		inverter_config_t *inv = &c->inverters[i++];
		char where[128];
		json_t *phases, *e;
		size_t k;

		snprintf(where, sizeof(where), "inverters.%s", id);
		if (check_id(where, id)) return -1;
		inv->name = id;
		inv->unit_id = 3; // SMA
		inv->right = right;
		inv->password = password;

		inv->rated_power = -1;
		if (unpack(v, where, "{s: s, s: s, s: o, s?: s, s?: i, s?: s, s?: s, s?: s, s?: F}",
					"model", &inv->model, "url", &inv->url, "phases", &phases,
					"modbus_host", &inv->modbus_host,
					"unit_id", &inv->unit_id,
					"mangrid", &inv->mangrid,
					"password", &inv->password,
					"canbus", &inv->canbus,
					"rated_power", &inv->rated_power)) return -1;

		if (strcmp(inv->model, "sb15") && strcmp(inv->model, "sb40") &&
				strcmp(inv->model, "si60"))
			return fail(where, "model must be sb15, sb40 or si60");

		// W at a limit of 100 % (41255)
		if (inv->rated_power < 0)
			inv->rated_power = !strcmp(inv->model, "sb40") ? 4000 :
				!strcmp(inv->model, "sb15") ? 1500 : 6000;
		else if (inv->rated_power < 100 || inv->rated_power > 100000)
			return fail(where, "rated_power must be between 100 and 100000 (W)");

		// the CAN bus of a Sunny Island cluster, through an MQTT bridge
		// that publishes every frame on <canbus>/<id>
		if (inv->canbus) {
			size_t len = strlen(inv->canbus);
			if (strcmp(inv->model, "si60"))
				return fail(where, "canbus is only for the si60 (the cluster)");
			if (!len || inv->canbus[len - 1] == '/' || strpbrk(inv->canbus, "+#"))
				return fail(where, "canbus is a topic prefix like \"canbus\", "
						"without a trailing / or wildcards");
		}

		// the grid phases it feeds: one for a single phase inverter,
		// all three for a three phase one (or a cluster)
		if (!json_is_array(phases) || !json_array_size(phases))
			return fail(where, "phases must be a list like [ \"L1\" ]");
		json_array_foreach(phases, k, e) {
			const char *p = json_string_value(e);
			int bit = !p ? 0 : !strcmp(p, "L1") ? PHASE_L1 : !strcmp(p, "L2") ? PHASE_L2 :
				!strcmp(p, "L3") ? PHASE_L3 : 0;
			if (!bit) return fail(where, "a phase is \"L1\", \"L2\" or \"L3\"");
			if (inv->phases & bit) return fail(where, "phase %s listed twice", p);
			inv->phases |= bit;
		}

		if (inv->mangrid) {
			if (!strcmp(inv->mangrid, "solar")) solar++;
			else if (!strcmp(inv->mangrid, "battery")) battery++;
			else return fail(where, "mangrid must be \"solar\" or \"battery\"");
		}
	}

	// any number of solar inverters, they are added up
	(void)solar;
	if (battery > 1)
		return fail("inverters", "at most one inverter can be mangrid battery");

	return 0;
}

int config_load(config_t *c, const char *path) {
	json_error_t error;
	json_t *boards, *boiler, *pumps, *radiators, *sensors, *rooms, *inverters,
	       *mqtt, *database, *serial, *emeter, *login, *aircos = NULL, *dummy, *airco_defaults = NULL,
	       *http = NULL, *maint = NULL, *heat_price = NULL, *fuses = NULL, *solar = NULL, *battery = NULL,
	       *plan = NULL, *soc = NULL, *dayplan = NULL, *trafo = NULL, *netwatch = NULL, *pricefetch = NULL, *fetch = NULL,
	       *heatloss = NULL, *beamer = NULL;
	struct stat st;
	FILE *f;
	char *buf;
	long len;

	memset(c, 0, sizeof(*c));
	c->path = path;
	current = c;

	if (!(f = fopen(path, "r")))
		return fail(path, "unable to open: %s", strerror(errno));

	// it contains passwords
	if (fstat(fileno(f), &st) == 0 && st.st_mode&(S_IRWXG|S_IRWXO))
		c->insecure = 1;

	if (fseek(f, 0, SEEK_END) || (len = ftell(f)) < 0 || fseek(f, 0, SEEK_SET)) {
		fclose(f);
		return fail(path, "unable to read");
	}

	buf = xcalloc(len + 1, 1);
	if (fread(buf, 1, len, f) != (size_t)len) {
		fclose(f);
		free(buf);
		return fail(path, "unable to read");
	}
	fclose(f);

	strip_comments(buf, len);

	c->root = json_loadb(buf, len, JSON_REJECT_DUPLICATES, &error);
	free(buf);
	if (!c->root)
		return fail(path, "line %d column %d: %s", error.line,
				error.column, error.text);

	c->mqtt_host = "localhost";
	c->mqtt_port = 1883;
	c->mqtt_keepalive = 300;
	c->db_host = "localhost";
	c->db_port = 0;
	c->db_migrate = 1;
	c->netwatch = 1;
	c->netwatch_rtt_warn = 100;
	c->netwatch_summary = 600;
	c->netwatch_keep_days = 30;

	// aircos, airco_defaults, fans and heat_price are checked and used
	// in a later version, the parts that refer to them in rooms too
	if (unpack(c->root, "top level", "{s: s, s: o, s: o, s: o, s: o, s: o, s: o, s: o, "
				"s: o, s: o, s: o, s: o, s: o, "
				"s?: o, s?: o, s?: o, s?: o, s?: o, s?: o, s?: o, s?: o, s?: o, s?: o, s?: o, s?: o, s?: o, s?: o, s?: o, s?: o, s?: o, s?: o}",
				"timezone", &c->timezone, "mqtt", &mqtt,
				"database", &database, "serial", &serial,
				"emeter", &emeter, "sma_login", &login,
				"inverters", &inverters,
				"relay_boards", &boards, "boiler", &boiler,
				"pumps", &pumps, "radiators", &radiators,
				"sensors", &sensors, "rooms", &rooms,
				"aircos", &aircos, "airco_defaults", &airco_defaults,
				"fans", &dummy, "heat_price", &heat_price,
				"http", &http, "floor_maintenance", &maint,
				"fuses", &fuses, "solar_control", &solar,
				"battery_control", &battery, "battery_plan", &plan,
				"battery_soc", &soc, "day_planner", &dayplan, "transformer", &trafo,
				"netwatch", &netwatch, "price_fetch", &pricefetch, "fetch", &fetch,
				"heat_loss", &heatloss, "beamer", &beamer)) return -1;
	if (parse_fetch(c, fetch)) return -1;
	if (parse_heat_loss(c, heatloss)) return -1;
	c->pricefetch_url = "https://price-graph.mijn.easyenergy.com/api/prices";
	c->pricefetch_interval = 900;
	c->pricefetch_after = 13;
	if (pricefetch) {
		if (unpack(pricefetch, "price_fetch", "{s?: b, s?: s, s?: i, s?: i}", "enabled", &c->pricefetch,
					"url", &c->pricefetch_url, "interval", &c->pricefetch_interval,
					"after", &c->pricefetch_after)) return -1;
		if (c->pricefetch_interval < 60 || c->pricefetch_interval > 86400)
			return fail("price_fetch", "interval must be between 60 and 86400 s");
		if (c->pricefetch_after < 0 || c->pricefetch_after > 23)
			return fail("price_fetch", "after must be an hour, 0 to 23");
		if (strncmp(c->pricefetch_url, "https://", 8) && strncmp(c->pricefetch_url, "http://", 7))
			return fail("price_fetch", "url must start with https:// or http://");
	}
	if (netwatch) {
		json_t *targets = NULL, *slow = NULL, *mb = NULL, *v;
		size_t ix;
		const char *k;
		if (unpack(netwatch, "netwatch", "{s?: b, s?: F, s?: i, s?: o, s?: i, s?: o, s?: o}", "enabled", &c->netwatch,
					"rtt_warn", &c->netwatch_rtt_warn, "summary", &c->netwatch_summary,
					"targets", &targets, "keep_days", &c->netwatch_keep_days,
					"rtt_warn_for", &slow, "modbus", &mb)) return -1;
		if (mb && !json_is_array(mb)) return fail("netwatch", "modbus must be a list of inverters");
		if (mb) json_array_foreach(mb, ix, v) {	/* checked after the inverters */
			if (!json_is_string(v)) return fail("netwatch", "modbus: the names of inverters");
			if (c->netwatch_modbus_n == 16) return fail("netwatch", "modbus: at most 16");
			c->netwatch_modbus[c->netwatch_modbus_n++] = json_string_value(v);
		}
		if (slow && !json_is_object(slow)) return fail("netwatch", "rtt_warn_for must be an object of name: ms");
		if (slow) json_object_foreach(slow, k, v) {
			if (!json_is_number(v) || json_number_value(v) < 1 || json_number_value(v) > 60000)
				return fail("netwatch", "rtt_warn_for: %s must be between 1 and 60000 ms", k);
			if (c->netwatch_slow_n == 16) return fail("netwatch", "rtt_warn_for: at most 16");
			c->netwatch_slow_names[c->netwatch_slow_n] = k;
			c->netwatch_slow_ms[c->netwatch_slow_n++] = json_number_value(v);
		}
		if (c->netwatch_keep_days < 1 || c->netwatch_keep_days > 3650)
			return fail("netwatch", "keep_days must be between 1 and 3650");
		if (c->netwatch_rtt_warn < 1 || c->netwatch_rtt_warn > 10000)
			return fail("netwatch", "rtt_warn must be between 1 and 10000 ms");
		if (c->netwatch_summary < 60 || c->netwatch_summary > 86400)
			return fail("netwatch", "summary must be between 60 and 86400 s");
		if (targets && !json_is_object(targets)) return fail("netwatch", "targets must be an object of name: host");
		if (targets) json_object_foreach(targets, k, v) {
			if (!json_is_string(v)) return fail("netwatch", "targets: %s must be a host name or address", k);
			if (c->netwatch_n == 16) return fail("netwatch", "targets: at most 16");
			c->netwatch_names[c->netwatch_n] = k;
			c->netwatch_hosts[c->netwatch_n++] = json_string_value(v);
		}
	}

	if (unpack(mqtt, "mqtt", "{s?: s, s?: i, s?: i}", "host", &c->mqtt_host,
				"port", &c->mqtt_port, "keepalive", &c->mqtt_keepalive) ||
			unpack(database, "database", "{s?: s, s?: i, s: s, s: s, s: s, s?: b}",
				"host", &c->db_host, "port", &c->db_port,
				"user", &c->db_user, "password", &c->db_password,
				"database", &c->db_name, "migrate", &c->db_migrate) ||
			unpack(serial, "serial", "{s: s, s: s, s: s}",
				"p1", &c->serial_p1, "arduino", &c->serial_arduino,
				"ups_modbus", &c->serial_ups) ||
			unpack(emeter, "emeter", "{s: s}", "local_ip", &c->emeter_local_ip))
		return -1;

	if (http) {
		if (unpack(http, "http", "{s?: s, s: i}", "listen", &c->http_listen,
					"port", &c->http_port)) return -1;
		if (c->http_port < 1 || c->http_port > 65535)
			return fail("http", "port must be between 1 and 65535");
	}

	c->maint_enabled = 1;
	c->maint_interval = 7*86400;
	c->maint_duration = 900;
	c->maint_from = 10;
	c->maint_to = 17;
	if (maint) {
		if (unpack(maint, "floor_maintenance", "{s?: b, s?: i, s?: i, s?: [i, i]}",
					"enabled", &c->maint_enabled,
					"interval", &c->maint_interval,
					"duration", &c->maint_duration,
					"hours", &c->maint_from, &c->maint_to)) return -1;
		if (c->maint_interval < 3600)
			return fail("floor_maintenance", "interval must be at least 3600 (s)");
		if (c->maint_duration < 60 || c->maint_duration > 7200)
			return fail("floor_maintenance", "duration must be between 60 and 7200 (s)");
		if (c->maint_from < 0 || c->maint_from > 23 || c->maint_to < 1 ||
				c->maint_to > 24 || c->maint_from >= c->maint_to)
			return fail("floor_maintenance", "hours must be [from, to] with 0 <= from < to <= 24");
	}

	if (parse_boards(c, boards) ||
			parse_aircos(c, aircos) ||
			parse_boiler(c, boiler) ||
			parse_pumps(c, pumps, boards) ||
			parse_radiators(c, radiators, boards) ||
			parse_sensors(c, sensors) ||
			parse_rooms(c, rooms) ||
			parse_inverters(c, inverters, login) ||
			parse_beamer(c, beamer, boards)) return -1;
	for (int k = 0; k < c->netwatch_modbus_n; k++) {
		int found = 0;
		for (int i = 0; i < c->no_inverters; i++)
			if (!strcmp(c->inverters[i].name, c->netwatch_modbus[k]) && c->inverters[i].modbus_host) found = 1;
		if (!found) return fail("netwatch", "modbus: %s is no inverter with a modbus_host", c->netwatch_modbus[k]);
	}

	link_aircos(c);

	if (parse_heat_price(c, heat_price)) return -1;

	// how the aircos are controlled (the cop curve is not used, cop.c is)
	c->airco_send = 0;
	c->airco_remote = 1;
	c->airco_control_interval = 60;
	c->airco_band = 0.5;
	c->airco_keep_floor = 1;
	c->airco_cool_from = 20;
	c->airco_cool_margin = 2;
	if (airco_defaults) {
		const char *control = "remote", *send = "dry_run";
		json_t *cop;
		if (unpack(airco_defaults, "airco_defaults", "{s?: s, s?: s, s?: i, s?: F, s?: o, s?: b, s?: F, s?: F}",
					"send", &send, "control", &control,
					"control_interval", &c->airco_control_interval,
					"band", &c->airco_band, "cop", &cop,
					"keep_floor_heating", &c->airco_keep_floor,
					"auto_cool_from", &c->airco_cool_from,
					"auto_cool_margin", &c->airco_cool_margin)) return -1;
		if (!strcmp(send, "dry_run")) c->airco_send = 0;
		else if (!strcmp(send, "on")) c->airco_send = 1;
		else return fail("airco_defaults", "send must be \"dry_run\" or \"on\"");
		if (!strcmp(control, "remote")) c->airco_remote = 1;
		else if (!strcmp(control, "local")) c->airco_remote = 0;
		else return fail("airco_defaults", "control must be \"remote\" or \"local\"");
		if (c->airco_control_interval < 10 || c->airco_control_interval > 600)
			return fail("airco_defaults", "control_interval must be between 10 and 600 (s)");
		if (c->airco_band < 0.1 || c->airco_band > 3)
			return fail("airco_defaults", "band must be between 0.1 and 3 (C)");
		if (c->airco_cool_margin < 0.5 || c->airco_cool_margin > 10)
			return fail("airco_defaults", "auto_cool_margin must be between 0.5 and 10 (C)");
	}

	if (parse_transformer(c, trafo)) return -1;
	if (parse_fuses(c, fuses) || parse_solar_control(c, solar) ||
			parse_battery_control(c, battery) || parse_battery_plan(c, plan) ||
			parse_battery_soc(c, soc) || parse_day_planner(c, dayplan)) return -1;
	if (c->airco_send && (c->dayplan_mode == PLAN_MODE_OFF || !c->dayplan_heat_pump))
		return fail("airco_defaults", "send \"on\" needs day_planner with heat_pump "
				"(the modes of the aircos and heat pump or gas)");
	// the reserve of the plan is in our own estimate of the state of charge
	if (c->plan_mode != PLAN_MODE_OFF && c->soc_mode == SOC_MODE_OFF)
		return fail("battery_plan", "needs \"battery_soc\" (its estimate of the state of "
				"charge decides the reserve)");

	return 0;
}

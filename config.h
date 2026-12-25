/* config.h - configuration file and the heating model built from it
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
#ifndef INCLUDE_DOMOCTOPUS_CONFIG_H
#define INCLUDE_DOMOCTOPUS_CONFIG_H 1

#include <stdbool.h>
#include <time.h>
#include <jansson.h>
#include "modbus_regs.h"
#include "trafo.h"

#define CONFIG_DEFAULT_PATH	"/etc/domoctopus/domoctopus.jsonc"

/* a room uses off, heat and cool (with an airco); auto (of before) is
 * read as heat */
typedef enum climate_mode_e {
	MODE_AUTO, MODE_OFF, MODE_COOL, MODE_HEAT, MODE_DRY, MODE_FAN_ONLY
} climate_mode_t;

typedef struct room_s room_t;
typedef struct pump_s pump_t;

/* last payload on <board>/out/<sub> */
typedef struct board_value_s {
	char *sub;			/* r1, i1, ... */
	char *value;
	time_t when;			/* monotonic */
} board_value_t;

/* a Dingtian relay board, everything it publishes is kept for the
 * status page */
typedef struct board_s {
	const char *id;
	const char *topic;		/* /dingtian/relay1234 */
	const char *host;		/* for netwatch, NULL: not pinged */
	char *out_topic;		/* <topic>/out/#, subscribed */
	/* notes: what a channel that domoctopus does not use is for (the
	 * status page) */
	struct board_note_s {
		int channel;
		const char *text;
	} *notes;
	int no_notes;

	/* state */
	board_value_t *values;
	int no_values;
	time_t heard;			/* monotonic, 0 = never */
} board_t;

/* a relay (or any MQTT switch): topic and the payloads that mean
 * active (zone/valve open, pump on) and inactive */
typedef struct relay_s {
	char *topic;			/* <board>/in/r<n> */
	char *state_topic;		/* <board>/out/r<n> */
	const char *active, *inactive;
	board_t *board;
	int channel;

	/* state */
	const char *sent;		/* last payload sent, NULL = never */
	time_t sent_when;		/* monotonic */
} relay_t;

/* an airco; only its state is used, for sensors and the status page */
typedef struct airco_s {
	const char *id;
	const char *type;		/* faikin */
	const char *host;		/* its web interface */
	const char *mqtt_name;
	char *state_topic;		/* state/<mqtt_name> */
	int ftxp25;			/* indoor unit FTXP25 (else FTXP20), for the COP */

	/* the rooms it heats (or cools): every room that lists it in its
	 * heat_sources; more than one if they are open to each other,
	 * like the basement, it is then one heat source for all of them */
	room_t **rooms;
	int no_rooms;

	/* state */
	json_t *state;			/* last payload, NULL = none yet */
	time_t heard;			/* monotonic */

	/* the mode chosen in HA (aircomode.h, -1: none yet), its topics */
	int am_mode;
	char *am_command, *am_state;
} airco_t;

/* a source of temperature (and maybe humidity, battery) */
typedef struct sensor_s {
	const char *id;
	const char *topic;
	const char *temperature_path;	/* in the JSON payload, a.b.c */
	const char *humidity_path;	/* NULL if not there */
	const char *battery_path;	/* NULL if not there */
	int channel;			/* > 0: republish on home/temp */
	const char *availability_topic;	/* online/offline (zigbee2mqtt), NULL: none */

	/* state */
	double temp, humidity;
	int battery_percent, linkquality;
	bool valid;
	time_t when;			/* monotonic, last reading */
	bool warned_missing;		/* its value was not in a message */
	bool offline;			/* its availability topic says so */
} sensor_t;

typedef struct room_sensor_s {
	sensor_t *sensor;
	double offset;
} room_sensor_t;

typedef struct zone_s {
	const char *id;
	relay_t relay;			/* active = open */
	int disconnected;		/* no room; relay always "open" (NO: unpowered) */
	pump_t *pump;
	room_t *room;

	/* maintenance: when water last flowed through it (pump on, zone
	 * open), wall clock, kept (retained) on flow_topic over restarts */
	char *flow_topic;		/* domoctopus/<id>/last_flow */
	time_t last_flow;		/* 0 = not known (yet) */
	time_t published_flow;
	int flowing;
} zone_t;

struct pump_s {
	const char *id;			/* HA: pomp_<id> */
	const char *name;
	relay_t relay;			/* active = on */
	int idle_open;			/* zones open while the pump is off */
	int mixing_valve;
	zone_t *zones;
	int no_zones;

	/* state */
	time_t maintenance_until;	/* monotonic, 0 = no maintenance run */
};

typedef enum radiator_type_e { RADIATOR_TRV, RADIATOR_VALVE } radiator_type_t;

typedef enum radiator_preset_e {
	PRESET_UNKNOWN, PRESET_ON, PRESET_OFF, PRESET_OTHER
} radiator_preset_t;

typedef struct radiator_s {
	const char *id;
	radiator_type_t type;
	room_t *room;
	const char *area;		/* name of the room, for messages */

	/* TRV */
	const char *topic, *set_topic, *availability_topic;
	const char *position_path;
	/* valve */
	relay_t relay;			/* active = open */

	/* state of a TRV */
	int position;
	double setpoint, temp;
	bool valid;

	radiator_preset_t preset;	/* as reported by the TRV */
	radiator_preset_t preset_sent;	/* last value we sent */
	time_t last_send;		/* monotonic, 0 = never */
	time_t heard;			/* monotonic, last state message */
	int backoff;			/* s, before repeating preset_sent */
	int offline;			/* zigbee2mqtt availability says offline */
	int retry_now;			/* it is back, don't wait for the backoff */
	json_t *state;			/* last payload, for the status page */
} radiator_t;

typedef enum combine_e { COMBINE_PRIORITY, COMBINE_MEDIAN, COMBINE_MEAN } combine_t;

/* a door or window contact sensor of a room (zigbee2mqtt: contact true
 * means closed); one with heat_off stops the heating of its room when
 * it is open for open_delay seconds */
typedef struct opening_s {
	const char *id;			/* key in rooms.<room>.openings */
	const char *type;		/* window or door */
	const char *topic;
	const char *contact_path;	/* default "contact" */
	int heat_off;			/* default: windows yes, doors no */
	room_t *room;

	/* state */
	int known;			/* a contact value has arrived */
	int open;
	time_t since;			/* monotonic, when it opened/closed */
	time_t heard;			/* monotonic, last message, 0 = never */
	int warned_missing;
} opening_t;

struct room_s {
	const char *id;			/* used in topics and HA ids */
	const char *name;
	combine_t combine;
	int max_age;			/* s, 0: readings never get old */
	double setpoint_step;

	room_sensor_t *sensors;
	int no_sensors;
	zone_t **zones;
	int no_zones;
	radiator_t **radiators;
	int no_radiators;
	airco_t **aircos;
	int no_aircos;
	opening_t *openings;
	int no_openings;
	int open_delay;			/* s an opening must be open to stop heating */
	int cooling_only;		/* not heated: not in the indoor temperature */

	/* domoctopus/radiator_<id>/... */
	char *action, *setpoint_state, *setpoint_command, *mode_state,
	     *mode_command, *current_temperature;

	/* state */
	double temp;			/* combined */
	bool temp_valid;
	double published_temp;		/* last value on current_temperature */
	double setpoint;
	double default_setpoint;		/* when MQTT has none (new room) */
	bool setpoint_valid;
	climate_mode_t mode;
	int open;			/* asks for heat */
	int heat_off;			/* an opening with heat_off is open (long enough) */
	/* an airco is sent to heat this room (airco_manage, mangrid thread,
	 * under data.mutex): its gas heating stays off while this is fresh */
	time_t airco_heats;		/* monotonic, 0: no */
	time_t airco_cools;		/* the same, an airco is sent to cool it */
	int by_airco;			/* warmtevraag: that is fresh */
	int floor_only;			/* by_airco, but its zones stay (airco_keep_floor) */
	time_t behind_since;		/* monotonic, the airco heats and it is
					   more than AIRCO_BEHIND below its setpoint */
};

typedef enum supply_control_e { SUPPLY_ONOFF, SUPPLY_DEFICIT } supply_control_t;

#define PHASE_L1	1
#define PHASE_L2	2
#define PHASE_L3	4

typedef struct inverter_config_s {
	const char *name;
	const char *model;		/* sb15, sb40, si60 */
	const char *url;
	const char *modbus_host;
	int unit_id;
	const char *mangrid;		/* "solar", "battery" or NULL */
	int phases;			/* PHASE_L1|PHASE_L2|PHASE_L3 it is connected to */
	const char *right, *password;	/* login of the web interface */
	const char *canbus;		/* si60: MQTT prefix of the CAN bridge, or NULL */
	double rated_power;		/* W at 100 % (sb40 4000, sb15 1500) */
} inverter_config_t;

typedef enum { SOLAR_MODE_OFF, SOLAR_MODE_DRY_RUN, SOLAR_MODE_ON } solar_mode_t;
typedef enum { PLAN_MODE_OFF, PLAN_MODE_DRY_RUN, PLAN_MODE_ON } plan_mode_t;
typedef enum { SOC_MODE_OFF, SOC_MODE_FOLLOW, SOC_MODE_LOG } soc_mode_t;

typedef struct config_s {
	json_t *root;			/* all strings point into this */
	const char *path;

	/* config_load() prints nothing, the caller decides */
	char error[512];		/* why config_load() failed */
	int insecure;			/* readable by others than the owner */

	const char *timezone;

	const char *mqtt_host;
	int mqtt_port, mqtt_keepalive;

	const char *db_host, *db_user, *db_password, *db_name;
	int db_port;
	int db_migrate;		/* apply the schema files (schema.h) when they changed */

	const char *serial_p1, *serial_arduino, *serial_ups;

	const char *emeter_local_ip;

	/* floor heating maintenance: a connected zone without flow for
	 * maint_interval seconds gets its pump running for maint_duration
	 * seconds, between maint_from and maint_to o'clock (local time),
	 * without heat demand; one pump at a time */
	int maint_enabled;
	int maint_interval, maint_duration;
	int maint_from, maint_to;

	/* heat price: the median of the fresh outdoor sensors goes into
	 * the COP of the aircos; the boiler efficiency (upper calorific
	 * value) turns the gas price into a price of heat */
	sensor_t **outdoor;
	int no_outdoor;
	double boiler_efficiency;

	/* status page, port 0: no web server */
	const char *http_listen;	/* NULL: every address */
	int http_port;

	/* boiler and thermostat */
	const char *boiler_topic, *heatingtemp_topic;
	const char *boiler_host;	/* the EMS gateway (ems-esp), for netwatch, NULL: not pinged */
	double min_supply_temp, max_supply_temp;
	/* boiler.supply: how the supply temperature (heatingtemp, the
	 * boiler's own cap on the flow temperature) is chosen; ONOFF:
	 * min or max, DEFICIT: in between, from the radiator room that is
	 * furthest below its setpoint */
	supply_control_t supply_control;
	double full_deficit;		/* degrees below setpoint for max */
	double supply_min_change;	/* degrees */
	int supply_min_interval;	/* s between changes */
	const char *thermostat_topic, *thermostat_temperature,
	      *thermostat_setpoint, *thermostat_setpoint_topic;
	double nudge;

	board_t *boards;
	int no_boards;
	airco_t *aircos;
	int no_aircos;
	sensor_t *sensors;
	int no_sensors;
	pump_t *pumps;
	int no_pumps;
	radiator_t *radiators;
	int no_radiators;
	room_t *rooms;
	int no_rooms;
	inverter_config_t *inverters;
	int no_inverters;

	/* the main circuit breakers (fuse.c), the same on every phase */
	double fuse_rated, fuse_ambient;

	/* solar_control: the limits of the mangrid solar inverters from
	 * the prices and the fuses (solar.c); dry_run: decide and publish,
	 * don't write */
	solar_mode_t solar_mode;
	double solar_target;		/* W import to aim at without export */
	double solar_margin;		/* fraction of the trip heat */
	double solar_horizon;		/* s ahead for the fuse */
	int solar_write_interval;	/* s, rewrite an unchanged limit */

	/* battery_control: a select (mode) and a slider (setpoint) in HA
	 * for the mangrid battery inverter (the si60 cluster) */
	int battery_control;		/* the section is there */
	int battery_keepalive;		/* s, rewrite the registers */
	int battery_limit;		/* W, the slider goes from -limit to limit */
	int battery_step;		/* W, step of the slider */

	/* battery_plan: what the battery should do from the commands in
	 * the database (like command_from_db) and the fuses (batplan.c);
	 * dry_run: decide and publish, don't write; on: the mode Automatic
	 * of battery_control writes the plan */
	plan_mode_t plan_mode;
	double plan_max_power;		/* W, CHARGE and DISCHARGE */
	trafo_param_t trafo;		/* the jump detector and the model (transformer) */
	struct sensor_s *trafo_ambient;	/* the air around the inverters, NULL: none */
	double plan_derate_from;	/* C, the hottest plausible transformer: */
	double plan_derate_to;		/* from max_power down to min_power at to */
	double plan_derate_min;		/* W */
	double plan_bumpy_power;	/* W, at most while a transformer reading is bumpy */
	double plan_bumpy_hold;		/* s, after the last jump */
	double plan_soc_min;		/* %, at or below no discharge */
	double plan_vbat_min;		/* V, at or below no discharge */
	double plan_bias;		/* W, added to the zero export estimate */
	double plan_margin;		/* fraction of the trip heat */
	double plan_horizon;		/* s ahead for the fuse */
	int plan_refresh;		/* s, read the commands again */

	/* battery_soc: the state of charge estimator (batsoc.c) on the rows
	 * of batstats; follow: rows from others, log: domoctopus adds them */
	soc_mode_t soc_mode;
	int soc_interval;		/* s, add a row / look for new rows */
	double soc_nominal_ah;		/* Ah, for the state of health */
	const char *soc_base;		/* topic prefix of the state */
	const char *soc_node;		/* device id in Home Assistant */
	const char *soc_device_name;
	int soc_expire;			/* s without update: unavailable */
	/* the extractable energy (worst case) and its cost price */
	double soc_reserve;		/* %, the state of charge that is kept */
	double soc_worst_power;		/* W AC, the discharge power of the worst case */
	double soc_vbat_cutoff;		/* V, the discharge ends below */
	double soc_i_max;		/* A, discharge current limit of the BMS */
	int soc_inverters;		/* that share the power */
	double soc_loss[3];		/* W, -, 1/W: loss per inverter a + b P + c P^2 */
	double soc_initial_price;	/* EUR/kWh, the first value of what is in it */
	double soc_t_coef;		/* K, the resistances scale with exp(t_coef (1/T - 1/298.15)) */
	int soc_keep;			/* 1: charge a little when the drain took the
					   estimate below the reserve */
	double soc_keep_band;		/* %, below reserve - band: charge up to reserve + band */
	double soc_keep_power;		/* W AC, 0: the most efficient power (the loss model) */

	/* day_planner: the commands of the battery planned from the
	 * day-ahead prices and the net load of yesterday (dayplan.c);
	 * dry_run: plan, store in dayplan and publish; on: battery_plan
	 * takes the command from the planner instead of the table commands */
	plan_mode_t dayplan_mode;
	double dayplan_margin;		/* EUR/kWh that moving energy must earn */
	double dayplan_power;		/* W AC of CHARGE and DISCHARGE in the model */
	double dayplan_eta;		/* AC <-> DC, each way */
	int dayplan_lossmodel;		/* 1: dayplan_lc, dayplan_ld instead of eta */
	double dayplan_lc[3], dayplan_ld[3];	/* W, W/kW, W/kW^2 (tools/battery_fit.py) */
	int dayplan_nlev;		/* power levels of CHARGE and DISCHARGE */
	int dayplan_pulse;		/* 1: a CHARGE below the most efficient power is
					   that power for part of the quarter (dayplan.h) */
	double dayplan_frac[32];	/* of power, [0] = 1 (DP_LEVELS_MAX) */
	double dayplan_standby;		/* W DC lost all the time */
	int dayplan_standby_learned;	/* 1: the drain learned by battery_soc (once it
					   has calibrated) instead of dayplan_standby */
	int dayplan_levels;		/* of the state of charge in the planning */
	unsigned dayplan_modes;		/* allowed commands, 1 << bp_command_t */
	int dayplan_days;		/* look back at most this many days for the net load */
	int dayplan_extend;		/* h of predicted prices after the known ones (NED), 0: none */
	struct sky_map_s *dayplan_sky;	/* the model of our panels (solar_model), NULL: none */
	json_t *dayplan_sky_json;	/* ... as in the file */
	double dayplan_lat, dayplan_lon;	/* degrees, for the position of the sun */
	int dayplan_sky_learn;		/* refine the map on clear quarters (solar_learn) */
	int dayplan_fit_days;		/* days of prices and NED data to fit on */
	int dayplan_fit_season;		/* days: the weight of a day of an earlier
					   year, by its distance in the year; 0: all 1 */
	int dayplan_fit_level;		/* days: the estimate shifted by what it was off
					   (on average) on the last of them; 0: not */
	int dayplan_heat_pump;		/* decide heat pump or gas per quarter (the rooms
					   with an airco) */
	int dayplan_heat_min_run;	/* s, a choice stays at least this long */

	/* airco_defaults: remote: domoctopus sends the room temperature (env)
	 * and the band around the setpoint (target) to Faikout every
	 * control_interval s (command/<name>/control); local: the unit uses
	 * its own sensor and the setpoint as its target */
	int airco_send;			/* 0: dry run, 1: the control messages are sent */
	int airco_remote;
	int airco_control_interval;	/* s */
	double airco_band;		/* C, target = [setpoint - band, setpoint + band] */
	/* a room with floor heating (zones) keeps it while its airco heats:
	 * floor heating is slow, the airco boosts on top of it; only the
	 * radiators (valves, TRVs) of the room close; 0: everything closes */
	int airco_keep_floor;
	double airco_cool_from;		/* C outside, auto: cool from here on, below heat */
	double airco_cool_margin;	/* C, auto: cool a room this much above its setpoint */
	/* netwatch.h: ping the devices every second, log around an outage */
	int netwatch;			/* on (default) */
	double netwatch_rtt_warn;	/* ms */
	int netwatch_summary;		/* s between the summaries */
	int netwatch_keep_days;		/* days of minutes in netwatch_minute */
	const char *netwatch_names[16], *netwatch_hosts[16];	/* more targets */
	int netwatch_n;
	const char *netwatch_slow_names[16];	/* rtt_warn per target (its name) */
	double netwatch_slow_ms[16];
	int netwatch_slow_n;
	const char *netwatch_modbus[16];	/* inverters reached by modbus, not ICMP */
	int netwatch_modbus_n;
	/* pricefetch.h: the electricity prices from easyEnergy into epex */
	int pricefetch;			/* on (default off) */
	const char *pricefetch_url;	/* without the query */
	int pricefetch_interval;	/* s between the attempts */
	int pricefetch_after;		/* hour (local) from which tomorrow is tried */
	/* the other fetchers (section "fetch"), each off by default; minute:
	 * every hour at that minute, as cron did */
	const char *fetch_user_agent;	/* NULL: none (NED's Cloudflare wants one) */
	int fetch_solar, fetch_solar_minute, fetch_solar_days;		/* was attic/solar_fetch.py */
	int fetch_de, fetch_de_minute, fetch_de_back, fetch_de_ahead;	/* de_weather.py */
	int fetch_plants, fetch_plants_minute;				/* was attic/plants_fetch.py */
	int fetch_ned, fetch_ned_minute, fetch_ned_back, fetch_ned_ahead;	/* ned_fetch.py */
	const char *fetch_ned_key_file;
	int fetch_zp, fetch_zp_minute;					/* zonneplan_fetch.py */
	int fetch_gas, fetch_gas_from, fetch_gas_every;			/* egsi_fetch.php */

	/* heat_loss: the losses of the inverters are heat in the house */
	int hl_battery_inside;		/* the battery inverters (loss model) and the battery drain */
	double hl_solar_loss;		/* of what the solar inverters make, 0: outside */

	/* beamer: a Hitachi projector over RS-232C (beamer.h), its mains on a relay */
	int beamer;			/* configured */
	const char *beamer_device;	/* the serial port */
	int beamer_rtscts;		/* hardware flow control (the cable has RTS/CTS) */
	int beamer_has_relay;
	relay_t beamer_relay;		/* active = mains on */
	const char *beamer_name;	/* in HA */
	int beamer_settle;		/* s after the mains go on before it answers */
	int beamer_warm_up;		/* s at most from Power on until on */
	int beamer_cool_down;		/* s at most from standby until it has cooled down */
	int beamer_poll;		/* s: the power state, the error, while it has mains */
	int beamer_poll_all;		/* s: all the settings, while it is on */
} config_t;

/* read and check the configuration; on error return -1, with the
 * reason in c->error (first error only) */
int config_load(config_t*, const char *path);

/* number at path (a.b.c) in j, returns 0 on success */
int json_path_number(json_t *j, const char *path, double *out);

/* boolean at path; EMS-ESP sends, depending on its settings, true/false,
 * "on"/"off", "true"/"false", 1/0 or "1"/"0"; returns 0 on success */
int json_path_bool(json_t *j, const char *path, int *out);

/* combined temperature of the room at time now (monotonic), returns 0
 * if there is no fresh reading */
int room_temperature(const room_t*, time_t now, double *out);

#endif /* INCLUDE_DOMOCTOPUS_CONFIG_H */

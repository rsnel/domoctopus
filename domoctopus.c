#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/serial.h>
#include <linux/tty_flags.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <signal.h>
#include <stdint.h>
#include <fcntl.h>
#include <sys/file.h>
#include <termios.h>
#include <time.h>
#include <mosquitto.h>
#include <math.h>
#include <ev.h>
#include <assert.h>
#include <jansson.h>
#include <math.h>
#include <float.h>
#include <pthread.h>
#include <modbus.h>
#include <poll.h>
#include <time.h>
#include <mariadb/mysql.h>
#include <mariadb/errmsg.h>
#include <curl/curl.h>
#include <ctype.h>
#include <getopt.h>
#include <stddef.h>
#include <strings.h>

#include "verbose.h"
#include "strenum.h"
#include "shashtbl.h"
#include "mq.h"
#include "sma.h"
#include "http.h"
#include "cop.h"
#include "codec.h"
#include "modbus_regs.h"
#include "config.h"
#include "cluster.h"
#include "fuse.h"
#include "solar.h"
#include "batplan.h"
#include "batsoc.h"
#include "solaracct.h"
#include "trafo.h"
#include "schema.h"
#include "netwatch.h"
#include "pricefetch.h"
#include "openmeteo.h"
#include "plants.h"
#include "ned.h"
#include "zp.h"
#include "gas.h"
#include "cantext.h"
#include "beamer.h"
#include <netdb.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include "dayplan.h"
#include "heatloss.h"
#include "sky.h"
#include "aircomode.h"

/* above this current (in A) on any phase, the emeter and P1 threads
 * signal the mangrid thread */
#define OVERCURRENT_A			35

pthread_mutex_t interruptible_sleep_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t interruptible_sleep_cond = PTHREAD_COND_INITIALIZER;

static volatile sig_atomic_t keep_running = 1;

/* verbose logging per subsystem, a switch in HA for each; without it
 * only startup, state changes, warnings and errors are logged */
typedef enum logsub_e {
	LOG_HEATING, LOG_TRV, LOG_SENSORS, LOG_BOILER, LOG_MQTT, LOG_INVERTERS,
	LOG_MANGRID, LOG_DATABASE, LOG_P1, LOG_ARDUINO, LOG_BATTERY, LOG_CANTEXT, LOG_NETWATCH, LOG_BEAMER, LOG_N
} logsub_t;

typedef struct logsub_s {
	const char *id;			/* domoctopus/<id>_debug/... */
	const char *name;		/* in HA: "<name> debug" */
	const char *unique_id;		/* NULL: domoctopus_<id>_debug */
	int own;			/* only its own switch: not on with -v (too many lines) */
	volatile sig_atomic_t on;
	char state_topic[64], command_topic[64];
} logsub_info_t;

static logsub_info_t logsub[LOG_N] = {
	[LOG_HEATING] = { "heating", "Heating" },
	[LOG_TRV] = { "trv", "TRV" },
	[LOG_SENSORS] = { "sensors", "Sensors" },
	[LOG_BOILER] = { "boiler", "Boiler" },
	[LOG_MQTT] = { "mqtt", "MQTT" },
	[LOG_INVERTERS] = { "inverters", "Inverters" },
	[LOG_MANGRID] = { "mangrid", "Mangrid" },
	[LOG_DATABASE] = { "database", "Database" },
	[LOG_P1] = { "p1", "P1", "p1_debug" },	/* the old switch */
	[LOG_ARDUINO] = { "arduino", "Arduino" },
	[LOG_BATTERY] = { "battery", "Battery" },
	/* the debug text of the cluster's communication boards (CAN 0x561):
	 * many lines (the data logger table every 5 minutes), so not with -v */
	[LOG_CANTEXT] = { "cantext", "CAN text", .own = 1 },
	/* the details of netwatch: the table of every second around an
	 * incident, the summaries, slow answers; off: its warnings only */
	[LOG_NETWATCH] = { "netwatch", "Netwatch", .own = 1 },
	/* every command to the beamer and its reply, what it says by itself */
	[LOG_BEAMER] = { "beamer", "Beamer", .own = 1 },
};

/* -v: all on (except CAN text and Netwatch), the switches in HA don't turn them off */
static int logsub_forced = 0;

#define SUBVERBOSE(sub, a, ...) do { \
	if (logsub[sub].on) WHINE(a, ## __VA_ARGS__); } while (0)

typedef struct common_value_info_s {
	uint64_t expiry_ms;
	int device_id;
	int source_id;
} common_value_info_t;

typedef struct last_value_info_s {
	int prev_value_id;
	uint64_t value_lastseen_ms;
	int value;
} last_value_info_t;

typedef struct value_info_s {
	const char *unit;
	int unit_id;
	const char *quantity;
	int quantity_id;
	int aspect_id;
	int info_ok;
	last_value_info_t info;
	signed char exponent;
	common_value_info_t *c;
} value_info_t;

// return value
// 1: wait was interrupted, calling thread should cleanup and exit
// 0: timer has expired normally
int interruptible_sleep(int milliseconds) {
	struct timeval now;
        struct timespec timeout;
	int ret_timedwait;
	int seconds = milliseconds/1000;
	int nanos = (milliseconds%1000)*1000000;

	//VERBOSE("interruptile sleep called for %d.%09d seconds", seconds, nanos);

	int ret = pthread_mutex_lock(&interruptible_sleep_mutex);
	if (ret) FATAL("pthread_mutex_lock: %s", strerror(ret));

	/* main() broadcasts the condition only once, at shutdown; a
	 * thread that starts sleeping after that would otherwise sleep
	 * the full duration (up to 64 seconds) */
	if (!keep_running) {
		pthread_mutex_unlock(&interruptible_sleep_mutex);
		return 1;
	}

	ret = gettimeofday(&now, NULL);
	if (ret) FATAL("gettimeofday: %s", strerror(errno));
	timeout.tv_nsec = now.tv_usec*1000 + nanos;
	timeout.tv_sec = now.tv_sec + seconds;
	if (timeout.tv_nsec > 999999999) {
		timeout.tv_nsec -= 1000000000;
		timeout.tv_sec += 1;
	}
	//VERBOSE("now     %ld.%06ld000", now.tv_sec, now.tv_usec);
	//VERBOSE("timeout %ld.%09ld", timeout.tv_sec, timeout.tv_nsec);
	//VERBOSE("waiting with timeout");

	/* also guard against spurious wakeups: only a wakeup while
	 * keep_running == 0 counts as an interruption */
	do {
		ret_timedwait = pthread_cond_timedwait(&interruptible_sleep_cond, &interruptible_sleep_mutex, &timeout);
		//VERBOSE("return code %d", ret_timedwait);
	} while (ret_timedwait == EINTR || (ret_timedwait == 0 && keep_running));

	ret = pthread_mutex_unlock(&interruptible_sleep_mutex);
	if (ret) FATAL("pthread_mutex_unlock: %s", strerror(ret));

	if (ret_timedwait == 0) return 1;
	else if (ret_timedwait == ETIMEDOUT) return 0;
	else FATAL("unknown error from pthread_cond_timedwait: %s", strerror(ret_timedwait));
}

static void sig_handler(int s)
{
    keep_running = 0;
}

strenum_t boolean;
const char *boolean_elts[] = { "false", "true" };
const char **boolean_lookup[2];


strenum_t hvacmode;
const char *hvacmode_elts[] = { "auto", "off", "cool", "heat", "dry", "fan_only" };
const char **hvacmode_lookup[8];

typedef enum offon_e {
	OFFON_OFF, OFFON_ON
} offon_t;

strenum_t offon;
const char *offon_elts[] = { "OFF", "ON" };
const char **offon_lookup[2];

/* we used to send preset to every TRV every 6 seconds, whatever it
 * reported; zigbee2mqtt handles the sets to one device one at a time,
 * to an unreachable TRV each takes ~25 s to fail, so they piled up and
 * the whole backlog was sent at full speed when the TRV came back (and
 * once the coordinator ran out of resources)
 *
 * now preset is only sent if the TRV reports something else than we
 * want; not at all while zigbee2mqtt says the TRV is offline; a new
 * wish at most once per RADIATOR_MIN_INTERVAL; the same wish again with
 * exponential backoff, except right after the TRV reports again for the
 * first time after a set it never confirmed (it rejoined); all
 * intervals are much longer than a set needs to fail, so no backlog can
 * build up */
#define RADIATOR_MIN_INTERVAL	60	/* s, between two sets to one TRV */
#define RADIATOR_BACKOFF_MIN	300	/* s, before repeating the same set */
#define RADIATOR_BACKOFF_MAX	3600
#define RADIATOR_STARTUP_WAIT	60	/* s, wait for state before first set */

#define ARDUINO_MAX_IN_PACKET_SIZE 128
#define ARDUINO_MAX_OUT_PACKET_SIZE 20

typedef enum expect_s { RESET, EVEN, ODD } expect_t;

typedef struct arduino_command_s {
	struct arduino_command_s *next;

	unsigned char buffer_in[ARDUINO_MAX_IN_PACKET_SIZE-1];
        unsigned char buffer_out[ARDUINO_MAX_OUT_PACKET_SIZE-1];
        ssize_t buffer_in_size, buffer_out_size;

	void (*callback)(struct arduino_command_s*);
	void *priv;
} arduino_command_t;

typedef struct arduino_s {
	struct pollfd fds[1];
	unsigned char buffer_in[ARDUINO_MAX_IN_PACKET_SIZE];
	unsigned char buffer_out[ARDUINO_MAX_OUT_PACKET_SIZE];
	ssize_t buffer_in_size, buffer_out_size;
	expect_t expect;
	arduino_command_t *first, **last;
	pthread_mutex_t mutex;
	pthread_cond_t cond;

	// ledstrip
	unsigned char r, g, b, brightness, state;
} arduino_t;

typedef struct mysql_command_s {
	struct mysql_command_s *next;

	const char *query;
	MYSQL_BIND *bind_param, *bind_result;

	/* if set: every row is fetched into bind_result and row() is
	 * called (in the mysql thread) after each one */
	void (*row)(void *row_priv);
	void *row_priv;

	void *priv;

	int ret;
	int done;

	pthread_mutex_t mutex;
	pthread_cond_t cond;
} mysql_command_t;

typedef struct mysql_s {
	MYSQL *mysql;
	mysql_command_t *first, **last;
	shashtbl_t stmts;
	int nstmts;		/* in stmts (the mysql thread only) */
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	int stopped; /* set by mysql thread on exit, protected by mutex */
	int stop; /* set by main at shutdown, protected by mutex */
	int down; /* no connection: requests fail at once (not queued for the
		     minute the reconnect may take); protected by mutex */
} mysql_t;

typedef struct version_s {
        uint8_t major;
        uint8_t minor;
        uint8_t build;
        char revision; /* S, A, B, R, E or N */
	//uint32_t clobber[16];
} version_t;

typedef struct obis_data_s {
        int valid;
        union {
                double number;
                version_t version;
        };
} obis_data_t;

typedef struct pef_s {
        obis_data_t active_power_in;
        obis_data_t active_energy_in;
        obis_data_t active_power_out;
        obis_data_t active_energy_out;
        obis_data_t reactive_power_in;
        obis_data_t reactive_energy_in;
        obis_data_t reactive_power_out;
        obis_data_t reactive_energy_out;
        obis_data_t apparent_power_in;
        obis_data_t apparent_energy_in;
        obis_data_t apparent_power_out;
        obis_data_t apparent_energy_out;
        obis_data_t power_factor;
} pef_t;

typedef struct va_s {
        obis_data_t voltage;
        obis_data_t current;
} va_t;

typedef struct obis_phase_s {
        pef_t pef;
        va_t va;
} obis_phase_t;

#define MANGRID_INTERVAL		0x01
/* an airco heats a room (airco_manage confirms it every 10 s): its gas
 * heating stays off this long without a new confirmation */
#define AIRCO_HEATS_FRESH		120	/* s */
#define AIRCO_HEAT_FIRST	0.3	/* C below its setpoint: a room asks for heat, no cooling */
#define AIRCO_BEHIND			1.0	/* C below the setpoint ... */
#define AIRCO_BEHIND_TIME		3600	/* s ... this long: gas should help */
#define MANGRID_EMETER_OVERCURRENT_L1	0x02
#define MANGRID_EMETER_OVERCURRENT_L2	0x04
#define MANGRID_EMETER_OVERCURRENT_L3	0x08
#define MANGRID_P1_OVERCURRENT_L1	0x10
#define MANGRID_P1_OVERCURRENT_L2	0x20
#define MANGRID_P1_OVERCURRENT_L3	0x40
#define MANGRID_EMETER			0x80	/* new grid data: energy meter, or P1 when
						   the energy meter is gone */

/* the grid data (and the fuse model) come from the energy meter; P1 takes
 * over when no datagram came for GRID_EMETER_FRESH s, and is good for
 * GRID_P1_FRESH s (a DSMR 4 meter sends every 10 s) */
#define GRID_EMETER_FRESH	5
#define GRID_P1_FRESH		15
enum { GRID_NONE, GRID_EMETER, GRID_P1 };
static const char *const grid_source_names[] = { "none", "emeter", "p1" };

typedef struct mangrid_s {
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	int reason;
} mangrid_t;

/* a pending write to an SMA inverter over modbus TCP, one or more
 * values for consecutive registers, written in one modbus request */
typedef struct modbus_cmd_s {
	struct modbus_cmd_s *next;
	const mb_reg_t *reg;	/* first register, same as v.regs[0] */
	int read;		/* payload "?": read v.n registers instead */
	int tries;
	mb_values_t v;		/* v.canon[] is published on the state topics */
} modbus_cmd_t;

/* persistent modbus TCP connection to one inverter, commands arrive
 * on MQTT and are queued here, the modbus_io thread writes them */
typedef struct modbus_io_s {
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	modbus_t *mb;

	const char *host;
	int unit_id;
	const mb_model_t *model;

	/* protected by mutex */
	modbus_cmd_t *first, **last;
	int connected;			/* serial number read, writes possible */
	time_t down_since;		/* monotonic, when not connected */

	/* only used in the mqtt thread: cyclic write warning given */
	uint8_t *warned;

	char thread_name[24];
	int nw_ping;			/* netwatch: read every second, report the time */
} modbus_io_t;

typedef struct emeter_s {
	pthread_mutex_t mutex;
        int valid;

	struct timeval timestamp;
        uint16_t susy_id;
        uint32_t serial_number;
        uint32_t ticker_measuring_time;

        pef_t sum_pef;

        obis_phase_t l1, l2, l3;

        obis_data_t version;
} emeter_t;

struct obis_info_s;

typedef struct obis_rsp_info_s {
        int size;
        void (*read)(void*, const void*);
        int (*store)(struct obis_info_s*, void*);
        int (*print)(int (*)(void*, const char*, ...), void*, struct obis_info_s*);
} obis_rsp_info_t;

typedef struct obis_info_s {
        const char *name;
        const char *state_class;
        const char *measurement_class;
        const char *si_unit;
        obis_rsp_info_t *info;
        void *priv;
        double factor;
        size_t offset;
} obis_info_t;

typedef struct obis_s {
        uint8_t channel;
        uint8_t index;
        uint8_t type;
        uint8_t tariff;
        obis_info_t info;
} obis_t;

typedef struct sma_io_s {
        int (*parse)(void*, json_t*, double);
        int (*print)(int (*)(void*, const char*, ...), void*, void*, char*);
} sma_io_t;

typedef struct inverter_info_s {
        size_t flags;
        char *id, *name;
        size_t offset, index;
        char *si_unit;
        char *format;
        double factor;
        sma_io_t *io;
} inverter_info_t;

typedef struct solar_s {
        double power;
        double current;
        double voltage;
} solar_t;

typedef struct phase_s {
        double current;
        double voltage;
        double power;
} phase_t;

typedef struct inverter_s {
        const char *name; /* used in topics: domoctopus/<name>/... */
        size_t target;
        const char *url;
        const char *right, *password; /* login of the web interface */
        const char *data_topic;
        const char *status_topic;
	int phases;		/* PHASE_L1|PHASE_L2|PHASE_L3 */

	struct timespec clock_realtime_coarse;

        /* the request object is built based
         * on the type in inverter that needs
         * to be queried */
        json_t *request;

        /* data below is protected by this mutex */
        pthread_mutex_t mutex;

        sma_tag_t device_type;
        json_int_t serial_number;
        sma_tag_t operation_health;
        sma_tag_t operation_opstt;
        sma_tag_t operation_rstrlokstt;
        sma_tag_t operation_runstt;
        sma_tag_t operation_griswstt;
        sma_tag_t operation_drtstt;
        sma_tag_t operation_standbystt;
        sma_tag_t operation_inverter_health;
        sma_tag_t operation_evtmsg;
        sma_tag_t operation_evtdsc;
        json_int_t operation_evtno;
        sma_tag_t operation_evtprio;
        solar_t solar_A, solar_B;
        double isolation_flta;
        double isolation_leakris;
        double total_energy_out;
        double total_energy_in;
        double total_power;
        double total_reactive;
        double grid_freq;
        double inverter_temp;
        double transformer_temp;
        double battery_temp;
        double battery_soc;
        double battery_voltage;
        double battery_rcv;
        double battery_current;
	double battery_chrg_in;
	double battery_chrg_out;
	double data_when;		/* monotonic_d(), last complete data, 0: never */
        sma_tag_t battery_opstt;
        sma_tag_t grid_pfext;
        phase_t l1, l2, l3;
        sma_tag_t grid_connection;
        sma_tag_t grid_status;
	sma_tag_t digital_input;

	modbus_io_t io;

	/* si60 with canbus: the state of the cluster from its CAN bus
	 * (frames 0x010 and 0x070 on <canbus>/010 and <canbus>/070),
	 * published on domoctopus/<name>/cluster; protected by data.mutex
	 * (the MQTT handlers) */
	char *can_cmd_topic, *can_ref_topic, *can_temp_topic[CLUSTER_SLAVES], *cluster_topic;
	char *can_text_topic;		/* <canbus>/561: the debug text */
	cantext_t can_text;
	/* the transformer temperature of a Sunny Island: the PTC has a bad
	 * contact, trafo.c makes a plausible value of it with the slaves'
	 * temperatures from the CAN bus; under trafo_mutex */
	pthread_mutex_t trafo_mutex;
	trafo_t trafo;
	double slave_tr[CLUSTER_SLAVES];	/* degrees C */
	double slave_inv[CLUSTER_SLAVES];	/* the inverter (heat sink), degrees C */
	double slave_tr_when[CLUSTER_SLAVES];	/* monotonic, 0: never */
	int trafo_false_stop;			/* probably stopped on a false reading */
	char *trafo_topic;
	time_t trafo_published;
	/* the same for the transformers of the slaves (from the CAN bus,
	 * against the master and the other slave) */
	trafo_t trafo_slave[CLUSTER_SLAVES];
	double slave_tr_used[CLUSTER_SLAVES];	/* slave_tr_when of the last update */
	int trafo_slave_false_stop[CLUSTER_SLAVES];
	char *trafo_slave_topic[CLUSTER_SLAVES];
	time_t trafo_slave_published[CLUSTER_SLAVES];
	cluster_t cluster;
	char cluster_last[512];		/* last published, without setpoints */
	time_t cluster_published;	/* monotonic */
	time_t cluster_heard;		/* monotonic, last frame */
	uint8_t cluster_logged[3];	/* state, bits, energy saving, logged */
	int cluster_have_logged;

	/* solar control (mangrid thread only) */
	double rated_power;		/* W at 100 % */
	double solar_limit;		/* 0..1, decided */
	double solar_written;		/* 0..1, last written, -1: never */
	time_t solar_written_when;	/* monotonic */
	int solar_warned;		/* no register 41255 */
} inverter_t;

typedef struct p1_data_s {
	int valid;
	char elec_id[18];
	time_t elec_time;
	double energy_in_1;
	double energy_in_2;
	double energy_out_1;
	double energy_out_2;
	double power_in;
	double power_out;
	double voltage_l1;
	double current_l1;
	double power_in_l1;
	double power_out_l1;

	/* phase 2 and 3 only avalable
	 * on a 3phase meter */
	double voltage_l2;
	double current_l2;
	double power_in_l2;
	double power_out_l2;
	double voltage_l3;
	double current_l3;
	double power_in_l3;
	double power_out_l3;

	/* gas meter */
	char gas_id[18];
	time_t gas_time;
	double gas;
} p1_data_t;

/* the fetchers: the price fetch and the ones that replace cron jobs */
enum { FETCH_PRICES, FETCH_SOLAR, FETCH_DE_WEATHER, FETCH_PLANTS, FETCH_NED, FETCH_ZONNEPLAN, FETCH_GAS, FETCH_N };
static const struct { const char *name, *what, *script; } fetch_info[FETCH_N] = {
	{ "price_fetch", "electricity prices (easyEnergy)", "get_prices.sh" },
	{ "solar", "the sun at home (Open-Meteo)", "attic/solar_fetch.py" },
	{ "de_weather", "German wind and sun (Open-Meteo)", "de_weather.py" },
	{ "plants", "power station outages (EDF)", "attic/plants_fetch.py" },
	{ "ned", "wind, sun and load (NED)", "ned_fetch.py" },
	{ "zonneplan", "Zonneplan prices", "zonneplan_fetch.py" },
	{ "gas", "gas price per gas day", "egsi_fetch.php" },
};

typedef struct data_s {
	pthread_mutex_t mutex;
	pthread_cond_t cond;

	arduino_t a;

	mysql_t sql;

	json_t *device;
	shashtbl_t topics;
	struct mosquitto *m;

	/* everything from the configuration file, including the rooms,
	 * pumps, zones, radiators and sensors with their state */
	config_t cfg;

	/* topic -> sensors on that topic (several sensors can share a
	 * topic, and a topic can also have a handler in topics) */
	shashtbl_t sensor_topics;

	/* last payloads and when they came (monotonic), status page */
	json_t *boiler_json, *thermostat_json;
	time_t boiler_heard, thermostat_heard;

	/* outcome of the last warmtevraag(), status page */
	bool demand, hot;
	double requested_heatingtemp;
	const char *steering;		/* deficit control: room or TRV, or NULL */
	double deficit;
	double supply_target;		/* deficit control: 0 = none yet */
	time_t supply_changed;		/* monotonic */
	time_t warmtevraag_when;	/* monotonic, 0 = not yet */

	time_t started;			/* monotonic */
	time_t mqtt_connected;		/* monotonic, 0 = not yet */

	/* boiler */
	int pump_active_for_heating;
	double heatingtemp;
	bool boiler_valid;
	double max_heatingtemp;
	bool max_heatingtemp_valid;
	double min_heatingtemp;
	const char *max_heatingtemp_state;

	/* thermostat */
	double temp;
	double setpoint;
	bool valid;

	/* int, not bool, because json_unpack("i") writes an int */
	int on;

	emeter_t e;
	mangrid_t g;

	inverter_t *inverters;
	int no_inverters;
	inverter_t **solar;		/* for mangrid: the solar inverters */
	int no_solar;
	inverter_t *battery;		/* for mangrid, may be NULL */

	/* the main circuit breakers per phase, stepped by the emeter
	 * thread with every datagram; protected by e.mutex */
	fuse_t fuse[3];
	double fuse_heard;		/* monotonic s (fraction), 0: never */
	double emeter_heard;		/* monotonic s, last valid datagram, 0: never */
	nw_t nw;			/* netwatch.h, under nw_mutex */
	pthread_mutex_t nw_mutex;
	int nw_on;
	/* the fetchers (the price fetch, pricefetch.h, and the ones that
	 * replace cron jobs), for the status page, under pf_mutex */
	pthread_mutex_t pf_mutex;
	struct fetch_s {
		time_t tried, ok;	/* unix, the last download, the last round without problem */
		time_t next;		/* unix, the next round */
		time_t stored;		/* unix, the last time something was stored */
		time_t until;		/* unix, the prices: known until (the end of the chain) */
		int problem;		/* the last attempt had one */
		char result[256];	/* what it did or what went wrong */
		char day[16];		/* the prices: the last day stored */
	} fetch[FETCH_N];
	/* the last complete P1 telegram, the fallback for the grid and the
	 * fuses when the energy meter is gone (under e.mutex) */
	struct {
		double power[3];	/* W, + import */
		double current[3];	/* A, what the fuse sees */
		double voltage[3];	/* V */
		double when;		/* monotonic s, 0: never */
	} p1g;

	/* solar control: the last state as JSON, for the status page
	 * (mangrid thread writes, http thread reads) */
	pthread_mutex_t solar_mutex;
	char *solar_json;

	/* battery_plan: the last plan as JSON (mangrid thread writes, http
	 * thread reads); protected by solar_mutex */
	char *plan_json;
	char plan_command[16];		/* what the plan does (IDLE, CHARGE, ...), "": none */
	double plan_setpoint;		/* W, what the plan asks (ZERO: the estimate) */

	/* battery_soc: the last values for Home Assistant as JSON (batsoc
	 * thread writes, http thread reads; under solar_mutex) */
	char *soc_json;
	/* what the cluster took and gave since the last round of the batsoc
	 * thread (mangrid thread adds, batsoc thread takes; solar_mutex) */
	double soc_paid;		/* EUR for charging */
	double soc_delivered;		/* kWh AC delivered */
	double soc_charged;		/* kWh AC charged */
	double soc_unpriced;		/* kWh AC charged without a known price */
	double soc_est;			/* %, the estimate of the state of charge */
	double soc_est_sd;		/* %, its uncertainty */
	double soc_est_when;		/* monotonic, 0: none */
	double soc_e_kwh;		/* DC kWh above the reserve (at rest), for the day planner */
	double soc_emax_kwh;		/* DC kWh between the reserve and full, 0: unknown */
	double soc_drain_w;		/* W DC, the drain the estimator learned (i_drain at
					   the battery voltage), if soc_drain_ok */
	int soc_drain_ok;		/* the estimator has calibrated */
	double soc_cost_price;		/* EUR per extractable kWh AC, NAN: unknown */
	/* day_planner: the last plan as JSON (mangrid writes, http reads) */
	char *dayplan_json;
	char *ned_json;			/* NED: the data and the coming days, the same */
	char *heatloss_json;		/* the heat loss of the house, the same */
	char *airco_json;		/* the modes of the aircos, the same */

	/* battery_control: the mode and setpoint of the cluster from the
	 * select and the slider in HA; protected by bc_mutex (the MQTT
	 * handlers hold data.mutex too, the mangrid thread only bc_mutex) */
	pthread_mutex_t bc_mutex;
	int bc_mode, bc_mode_valid, bc_setpoint_valid;
	double bc_setpoint;		/* W AC of the cluster, + to the AC side */
	/* Automatic: what the battery plan wants (mangrid thread writes) */
	int bc_auto_mode;		/* BC_SETPOINT, BC_ZERO or BC_IDLE */
	double bc_auto_setpoint;	/* W */
	time_t bc_auto_when;		/* monotonic, the last plan, 0: none */
	double bc_auto_written;		/* W, the setpoint last written in Automatic */
	time_t bc_auto_fuse;		/* monotonic, the fuses forced a setpoint */
	time_t bc_written;		/* monotonic, 0: never */
	double bc_written_d;		/* monotonic_d() of the last write */
	/* interference: someone else steering the battery inverter */
	int bc_ext;			/* BC_EXT_*, as published */
	char bc_ext_detail[160];
	double bc_mqtt_when;		/* last write via .../modbus/<reg>, 0: never */
	char bc_mqtt_what[96];
	double bc_mismatch_since, bc_mismatch_when;	/* CAN differs from us */
	char bc_mismatch_what[96], bc_mismatch_first[96];
	double bc_ready_since;		/* cluster on the grid or saving energy */
	/* the grid status of the battery inverter (6180_0846A700): only
	 * GriConn (1461) is controlled, anything else (a grid outage, the
	 * cluster off grid) leaves it to the cluster itself */
	int bc_grid_known;		/* 0: no (fresh) reading yet */
	int bc_grid_ok;			/* known and GriConn */
	uint32_t bc_grid_tag;		/* the last reading */
	time_t bc_grid_since;		/* monotonic, the last change of bc_grid_ok */

	/* the last power summary of mangrid (W, + import / discharging /
	 * producing), for the status page; also protected by solar_mutex */
	double mg_loads, mg_solar, mg_battery, mg_grid;
	double mg_solar_phase[3], mg_battery_phase[3];
	time_t mg_when;			/* monotonic, 0: never */

	p1_data_t p1;

	/* the solar accounting (solar_account, SOLAR_ACCOUNTING.md): the
	 * thread's progress for the status page, under solar_mutex */
	long long sa_last;		/* the last quarter accounted, 0: none */
	long long sa_done;		/* quarters accounted since the start */
	int sa_warned;
} data_t;

typedef struct topic_s {
	shashtbl_elt_t elt; /* key may contain MQTT wildcards */
	void (*handler)(data_t*, json_t *j, const char*, void*);
	/* if set, called instead of handler with the payload as it is */
	void (*raw_handler)(data_t*, const struct mosquitto_message*, void*);
	void (*init)(data_t*, void*);
	void *priv;
	int oneshot;
} topic_t;

/* the modes of a room in HA: off, heat (gas, or the heat pump: the day
 * planner decides) and cool (with an airco); a cooling_only room: off and
 * cool; "auto" of before is heat (cooling_only: off) */
static climate_mode_t room_mode_fix(const room_t *r, climate_mode_t m) {
	if (m == MODE_OFF) return m;
	if (m == MODE_COOL && r->no_aircos) return m;
	if (r->cooling_only) return MODE_OFF;
	return MODE_HEAT;
}

void on_room_mode_state(data_t *d, json_t *j, const char *topic, void *priv) {
	room_t *r = priv;
	const char *mode;

	if (!mq_unpackj(j, topic, "{ s: s }", "mode", &mode)) return;

	climate_mode_t m;
	if (!strenum_to_enum(&hvacmode, mode, &m)) {
		WARNING("unexpected HVAC mode: %s", mode);
		return;
	}
	// "auto" (before heat and cool) is heat now: put it right in HA
	r->mode = room_mode_fix(r, m);
	if (r->mode != m) mq_publishj(d->m, r->mode_state, "{ s: s }", "mode",
			strenum_to_string(&hvacmode, r->mode));
}

void on_room_setpoint_state(data_t *d, json_t *j, const char *topic, void *priv) {
	room_t *r = priv;
	if (!r->setpoint_valid)
		r->setpoint_valid = mq_unpackj(j, topic, "{ s: F }", "setpoint", &r->setpoint);
}

void on_room_setpoint_command(data_t *d, json_t *j, const char *topic, void *priv) {
	room_t *r = priv;
	SUBVERBOSE(LOG_HEATING, "received command on %s", r->id);
	if (!(r->setpoint_valid = mq_unpackj(j, topic, "F", &r->setpoint))) return;

	mq_publishj(d->m, r->setpoint_state, "{ s: f }", "setpoint", r->setpoint);
}

void on_room_mode_command(data_t *d, json_t *j, const char *topic, void *priv) {
	room_t *r = priv;
	const char *mode;

        if (!mq_unpackj(j, topic, "s", &mode)) return;

	climate_mode_t m;
	if (!strenum_to_enum(&hvacmode, mode, &m)) {
		WARNING("unexpected HVAC mode: %s", mode);
		return;
	}
	m = room_mode_fix(r, m);
	if (strcmp(mode, strenum_to_string(&hvacmode, m)))
		WARNING("room %s: mode \"%s\" not supported, \"%s\" instead", r->id, mode,
				strenum_to_string(&hvacmode, m));
	r->mode = m;

	mq_publishj(d->m, r->mode_state, "{ s: s }", "mode", strenum_to_string(&hvacmode, r->mode));
}

static const char *preset_str(radiator_preset_t p) {
	switch (p) {
		case PRESET_ON: return "on";
		case PRESET_OFF: return "off";
		case PRESET_OTHER: return "other";
		default: return "unknown";
	}
}

static double monotonic_d(void) {
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);

	return ts.tv_sec + ts.tv_nsec/1e9;
}

static time_t monotonic_s(void) {
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);

	return ts.tv_sec;
}

/* make the TRV follow open through its preset; now is a monotonic
 * time in seconds (a parameter, so it can be tested) */
void force_radiator(data_t *d, int open, radiator_t *r, time_t now) {
	static time_t first_call = 0;
	radiator_preset_t want = open ? PRESET_ON : PRESET_OFF;

	if (!first_call) first_call = now;

	if (r->valid && r->preset == want) {
		// done, a later change can be sent without delay
		r->backoff = RADIATOR_BACKOFF_MIN;
		return;
	}

	// unreachable: anything we send now ends up in the backlog
	if (r->offline) return;

	// after startup, give zigbee2mqtt a chance to tell us the state
	if (!r->valid && now - first_call < RADIATOR_STARTUP_WAIT) return;

	if (want != r->preset_sent) {
		// a new wish, but not more often than once a minute
		if (r->last_send && now - r->last_send < RADIATOR_MIN_INTERVAL) return;
		r->backoff = RADIATOR_BACKOFF_MIN;
	} else if (r->retry_now) {
		// it rejoined and still has the old preset
		if (now - r->last_send < RADIATOR_MIN_INTERVAL) return;
		r->backoff = RADIATOR_BACKOFF_MIN;
		WARNING("radiator %s is back with preset %s instead of %s, sending again",
				r->area, preset_str(r->preset), preset_str(want));
	} else {
		// we sent this already and the TRV doesn't report it:
		// unreachable, or it refuses; repeat with exponential backoff
		if (now - r->last_send < r->backoff) return;
		WARNING("radiator %s still reports preset %s instead of %s, "
				"sending again (next retry after %d s)", r->area,
				preset_str(r->preset), preset_str(want),
				r->backoff*2 > RADIATOR_BACKOFF_MAX ?
				RADIATOR_BACKOFF_MAX : r->backoff*2);
		r->backoff *= 2;
		if (r->backoff > RADIATOR_BACKOFF_MAX) r->backoff = RADIATOR_BACKOFF_MAX;
	}

	SUBVERBOSE(LOG_TRV, "radiator %s: preset %s -> %s", r->area, preset_str(r->preset),
			preset_str(want));
	mq_publishj(d->m, r->set_topic, "{ s: s }", "preset", preset_str(want));
	r->preset_sent = want;
	r->last_send = now;
	r->retry_now = 0;
}

static void set_relay(data_t *d, relay_t *r, int active) {
	r->sent = active ? r->active : r->inactive;
	r->sent_when = monotonic_s();
	mq_publishf(d->m, r->topic, "%s", r->sent);
}

/* replace *old by j (keeps a reference) */
static void keep_json(json_t **old, json_t *j) {
	json_incref(j);
	json_decref(*old);
	*old = j;
}

/* a room only takes part if domoctopus can heat (or cool) it: gas
 * (zones, radiators) or an airco; a room with only an airco gets a
 * climate entity, a temperature and a setpoint, but never asks the
 * boiler for heat */
static int room_controlled(const room_t *r) {
	return r->no_zones || r->no_radiators || r->no_aircos;
}

/* seconds after connecting to MQTT within which the retained setpoints
 * must have arrived */
#define SETPOINT_GRACE 15

/* while water flows through a zone, its last_flow is published (retained)
 * at most this often, and when the flow stops */
#define FLOW_PUBLISH_INTERVAL 3600

/* zones that have water flowing (pump on, zone open) get last_flow = now */
static void track_flow(data_t *d, pump_t *pump, int on) {
	time_t wall = time(NULL);

	for (int z = 0; z < pump->no_zones; z++) {
		zone_t *zone = &pump->zones[z];
		int flowing = on && !zone->disconnected && zone->relay.sent == zone->relay.active;

		if (flowing) {
			zone->last_flow = wall;
			if (wall - zone->published_flow >= FLOW_PUBLISH_INTERVAL) {
				mq_publishj(d->m, zone->flow_topic, "{ s: I }", "time", (json_int_t)wall);
				zone->published_flow = wall;
			}
		} else if (zone->flowing) {
			mq_publishj(d->m, zone->flow_topic, "{ s: I }", "time", (json_int_t)zone->last_flow);
			zone->published_flow = zone->last_flow;
		}
		zone->flowing = flowing;
	}
}

/* the zone of a pump that waits longest for flow, NULL if none is due */
static zone_t *maintenance_due(data_t *d, pump_t *pump, time_t wall) {
	zone_t *due = NULL;

	for (int z = 0; z < pump->no_zones; z++) {
		zone_t *zone = &pump->zones[z];
		if (zone->disconnected || !zone->last_flow) continue;
		if (wall - zone->last_flow < d->cfg.maint_interval) continue;
		if (!due || zone->last_flow < due->last_flow) due = zone;
	}

	return due;
}

/* end maintenance runs that are over, start one if a zone is due */
static void maintenance_start(data_t *d, time_t now) {
	config_t *c = &d->cfg;
	time_t wall = time(NULL);
	int running = 0;
	struct tm tm;

	for (int p = 0; p < c->no_pumps; p++) {
		pump_t *pump = &c->pumps[p];

		for (int z = 0; z < pump->no_zones; z++) {
			zone_t *zone = &pump->zones[z];
			// a zone that never had flow (new, or the retained
			// message is gone): count from now
			if (!zone->disconnected && !zone->last_flow && d->mqtt_connected &&
					now - d->mqtt_connected >= SETPOINT_GRACE) {
				VERBOSE("zone %s: no last flow on %s, counting from now",
						zone->id, zone->flow_topic);
				zone->last_flow = zone->published_flow = wall;
				mq_publishj(d->m, zone->flow_topic, "{ s: I }", "time", (json_int_t)wall);
			}
		}

		if (!pump->maintenance_until) continue;
		if (now < pump->maintenance_until) {
			running = 1;
			continue;
		}
		VERBOSE("floor heating maintenance of %s done", pump->id);
		pump->maintenance_until = 0;
	}

	if (!c->maint_enabled || running) return;

	// not while the boiler heats: the pump would take hot water
	// to rooms that don't need it
	if (d->pump_active_for_heating) return;

	localtime_r(&wall, &tm);
	if (tm.tm_hour < c->maint_from || tm.tm_hour >= c->maint_to) return;

	for (int p = 0; p < c->no_pumps; p++) {
		pump_t *pump = &c->pumps[p];
		zone_t *zone = maintenance_due(d, pump, wall);

		if (!zone) continue;
		VERBOSE("floor heating maintenance: %s runs for %d s, %s had no flow "
				"for %.1f days", pump->id, c->maint_duration, zone->id,
				(wall - zone->last_flow)/86400.);
		pump->maintenance_until = now + c->maint_duration;
		return;		// one pump at a time
	}
}

/* an opening with heat_off that is open for at least open_delay seconds;
 * an opening that never reported counts as closed */
static int room_heat_off(const room_t *r, time_t now) {
	for (int k = 0; k < r->no_openings; k++) {
		const opening_t *o = &r->openings[k];
		if (o->heat_off && o->known && o->open && now - o->since >= r->open_delay)
			return 1;
	}
	return 0;
}

/* deficit control: the supply temperature goes from min (no deficit)
 * to max (full_deficit or more below the setpoint) linearly with the
 * largest deficit of a radiator room (or fully open TRV); the
 * thermostat is still pushed up by nudge, so it asks for more than
 * this and the boiler's own cap (heatingtemp) decides the flow
 *
 * heatingtemp is a setting of the boiler, so it is only changed when
 * the target moved min_change degrees (or reaches min or max) and at
 * most once every min_interval seconds */
static double supply_from_deficit(data_t *d, double deficit, time_t now) {
	config_t *c = &d->cfg;
	double lo = d->min_heatingtemp, hi = d->max_heatingtemp, f, t;

	if (hi < lo) hi = lo;
	f = deficit/c->full_deficit;
	if (f < 0) f = 0;
	if (f > 1) f = 1;
	t = round(lo + f*(hi - lo));

	// the HA value of max_heatingtemp may have moved below the target
	if (d->supply_target > hi) d->supply_target = hi;

	if (d->supply_target == 0 || (t != d->supply_target &&
				(fabs(t - d->supply_target) >= c->supply_min_change ||
				 t == lo || t == hi) &&
				now - d->supply_changed >= c->supply_min_interval)) {
		if (t != d->supply_target)
			SUBVERBOSE(LOG_HEATING, "supply %.0f -> %.0f, deficit %.2f", d->supply_target, t, deficit);
		d->supply_target = t;
		d->supply_changed = now;
	}

	return d->supply_target;
}

/* the action of a room in HA that its gas heating doesn't decide */
static const char *room_action(const room_t *r, int by_airco, time_t now) {
	int t = r->temp_valid && r->setpoint_valid;
	if (r->heat_off || r->mode == MODE_OFF) return "off";
	if (r->mode == MODE_COOL)
		return r->airco_cools && now - r->airco_cools < AIRCO_HEATS_FRESH &&
			t && r->temp > r->setpoint ? "cooling" : "idle";
	return by_airco && t && r->setpoint > r->temp ? "heating" : "idle";
}

void warmtevraag(data_t *d) {
	config_t *c = &d->cfg;
	bool vraag = false, hot = false;
	double requested_heatingtemp, deficit = 0;
	const char *steering = NULL;
	time_t now = monotonic_s();

	for (int i = 0; i < c->no_rooms; i++) {
		room_t *r = &c->rooms[i];

		if (!room_controlled(r)) continue;

		r->temp_valid = room_temperature(r, now, &r->temp);

		// the setpoint is kept (retained) on MQTT; a room that has
		// never had one (new in the configuration) gets the default,
		// otherwise HA shows no setpoint and the room is never heated
		if (!r->setpoint_valid && d->mqtt_connected &&
				now - d->mqtt_connected >= SETPOINT_GRACE) {
			SUBVERBOSE(LOG_HEATING, "room %s has no setpoint on %s, using %.1f", r->id,
					r->setpoint_state, r->default_setpoint);
			r->setpoint = r->default_setpoint;
			r->setpoint_valid = 1;
			mq_publishj(d->m, r->setpoint_state, "{ s: f }", "setpoint", r->setpoint);
		}

		// the temperature HA shows, from the sensor(s) of the room
		if (r->temp_valid && fabs(r->temp - r->published_temp) >= 0.005) {
			mq_publishj(d->m, r->current_temperature, "{ s: f }",
					"temperature", round(100*r->temp)/100);
			r->published_temp = r->temp;
		}

		// an open window stops the heating of its room
		int heat_off = room_heat_off(r, now);
		if (heat_off != r->heat_off) {
			VERBOSE("room %s: %s", r->id, heat_off ? "open window/door, heating off" :
					"windows/doors closed, heating allowed");
			r->heat_off = heat_off;
		}

		SUBVERBOSE(LOG_HEATING, "room %s set %3.1f (%s) current %4.2f (%s), mode: %s", r->id, r->setpoint, r->setpoint_valid?"valid":"invalid", r->temp, r->temp_valid?"valid":"invalid", strenum_to_string(&hvacmode, r->mode));
		// the heat pump (an airco) heats it: no gas, as an open window
		// (airco_keep_floor: its floor heating stays, the radiators close)
		int by_airco = r->airco_heats && now - r->airco_heats < AIRCO_HEATS_FRESH;
		int floor_only = by_airco && c->airco_keep_floor && r->no_zones;
		if (by_airco != r->by_airco || floor_only != r->floor_only) {
			VERBOSE("room %s: %s", r->id, !by_airco ? "gas heating allowed again" :
					floor_only ? "heated by the airco (heat pump), floor heating "
					"stays, radiators off" : "heated by the airco (heat pump), "
					"gas heating off");
			r->by_airco = by_airco;
			r->floor_only = floor_only;
		}
		if (!r->no_zones && !r->no_radiators) {
			// only an airco: nothing for the boiler
			r->open = false;
			mq_publishf(d->m, r->action, room_action(r, by_airco, now));
		} else if (r->mode == MODE_COOL) {
			// cooled by its airco: no gas
			for (int k = 0; k < r->no_radiators; k++)
				if (r->radiators[k]->type == RADIATOR_VALVE)
					set_relay(d, &r->radiators[k]->relay, 0);
			r->open = false;
			mq_publishf(d->m, r->action, room_action(r, by_airco, now));
		} else if (r->heat_off || (by_airco && !floor_only)) {
			for (int k = 0; k < r->no_radiators; k++)
				if (r->radiators[k]->type == RADIATOR_VALVE)
					set_relay(d, &r->radiators[k]->relay, 0);
			r->open = false;
			mq_publishf(d->m, r->action, r->heat_off ? "off" : r->temp_valid && r->setpoint_valid &&
					r->setpoint > r->temp ? "heating" : "idle");
		} else if (r->temp_valid && r->setpoint_valid) {
			if (r->setpoint > r->temp && r->mode == MODE_HEAT) {
				for (int k = 0; k < r->no_radiators; k++)
					if (r->radiators[k]->type == RADIATOR_VALVE)
						set_relay(d, &r->radiators[k]->relay, !floor_only);
				mq_publishf(d->m, r->action, d->pump_active_for_heating?"heating":"idle");
				r->open = true;
				vraag = true;
				// radiators need the higher supply temperature
				if (r->no_radiators && !floor_only) {
					hot = true;
					if (r->setpoint - r->temp > deficit) {
						deficit = r->setpoint - r->temp;
						steering = r->id;
					}
				}
			} else {
				for (int k = 0; k < r->no_radiators; k++)
					if (r->radiators[k]->type == RADIATOR_VALVE)
						set_relay(d, &r->radiators[k]->relay, 0);
				r->open = false;
				mq_publishf(d->m, r->action, r->mode == MODE_OFF?"off":"idle");
			}

		}
	}

	// a TRV that is fully open needs heat, whatever the room sensor says
	for (int i = 0; i < c->no_radiators; i++) {
		radiator_t *r = &c->radiators[i];
		if (r->type != RADIATOR_TRV) continue;
		SUBVERBOSE(LOG_TRV, "radiator %s valve=%d%% setpoint=%3.1f temp=%3.1f preset=%s (%s)", r->area, r->position, r->setpoint, r->temp, preset_str(r->preset), r->valid?"valid":"invalid");
		// its preset is forced off (below), the valve closes soon
		if (r->room->heat_off || r->room->by_airco) continue;
		if (r->valid && r->position == 100) {
			vraag = true;
			hot = true;
			if (r->setpoint - r->temp > deficit) {
				deficit = r->setpoint - r->temp;
				steering = r->area;
			}
		}
	}

	if (c->supply_control == SUPPLY_DEFICIT)
		requested_heatingtemp = supply_from_deficit(d, deficit, now);
	else requested_heatingtemp = hot ? d->max_heatingtemp : d->min_heatingtemp;
	if (requested_heatingtemp > d->max_heatingtemp) requested_heatingtemp = d->max_heatingtemp;

	d->demand = vraag;
	d->hot = hot;
	d->steering = steering;
	d->deficit = deficit;
	d->requested_heatingtemp = requested_heatingtemp;
	d->warmtevraag_when = now;

	if (vraag) {
		SUBVERBOSE(LOG_HEATING, "warmtevraag on %3.1f d->temp, d->valid %d", d->temp, d->valid);
		mq_publishf(d->m, "domoctopus/warmtevraag/state", "true");
		if (d->on && d->setpoint < d->temp + c->nudge/2 && d->valid)
			mq_publishf(d->m, c->thermostat_setpoint_topic, "%3.1f",
                                        roundf(2*(d->temp + c->nudge))/2.);
		if (d->boiler_valid && d->heatingtemp != requested_heatingtemp)
			mq_publishf(d->m, c->heatingtemp_topic, "%2.0f", requested_heatingtemp);
	} else {
		mq_publishf(d->m, "domoctopus/warmtevraag/state", "false");
		if (d->on && d->setpoint > d->temp - c->nudge/2 && d->valid)
			mq_publishf(d->m, c->thermostat_setpoint_topic, "%3.1f",
                                        roundf(2*(d->temp - c->nudge))/2.);
	}

	// a pump runs while one of its zones is open and the boiler heats;
	// when it doesn't, its zones are open (or closed, zones_when_idle);
	// a disconnected zone always gets its open payload: its circuit is
	// closed anyway and for an NO valve that means it is not powered
	//
	// maintenance: a pump also runs, with all its zones open, for a
	// while when one of its zones had no flow for a week; that is not
	// heat demand (vraag above is only about rooms and TRVs)
	maintenance_start(d, now);
	for (int p = 0; p < c->no_pumps; p++) {
		pump_t *pump = &c->pumps[p];
		int open = 0, on;

		for (int z = 0; z < pump->no_zones; z++)
			if (!pump->zones[z].disconnected && pump->zones[z].room->open) open = 1;

		if (d->pump_active_for_heating && open) {
			for (int z = 0; z < pump->no_zones; z++) {
				zone_t *zone = &pump->zones[z];
				set_relay(d, &zone->relay, zone->disconnected || zone->room->open);
			}
			on = 1;
		} else if (pump->maintenance_until) {
			for (int z = 0; z < pump->no_zones; z++)
				set_relay(d, &pump->zones[z].relay, 1);
			on = 1;
		} else {
			for (int z = 0; z < pump->no_zones; z++) {
				zone_t *zone = &pump->zones[z];
				set_relay(d, &zone->relay, zone->disconnected || pump->idle_open);
			}
			on = 0;
		}
		set_relay(d, &pump->relay, on);

		track_flow(d, pump, on);
	}

	for (int i = 0; i < c->no_radiators; i++) {
		radiator_t *r = &c->radiators[i];
		// the airco heats the room: its TRVs close (also when the floor
		// heating of the room stays open)
		if (r->type == RADIATOR_TRV) force_radiator(d, r->room->open && !r->room->by_airco, r, now);
	}
}

/* a message on a topic with one or more sensors */
void on_sensors(data_t *d, json_t *j, const char *topic, sensor_t **sensors, int n) {
	for (int i = 0; i < n; i++) {
		sensor_t *s = sensors[i];
		double v;

		if (json_path_number(j, s->temperature_path, &s->temp)) {
			// on a shared topic (TRV, airco, inverter data) not
			// every message has the value, but a sensor that never
			// gets one probably has the wrong path: say so, once
			if (s->humidity_path) WARNING("%s: no %s in message", topic, s->temperature_path);
			else if (!s->valid && !s->warned_missing) {
				WARNING("sensor %s: no number \"%s\" in the message on %s "
						"(wrong path in the configuration?)", s->id,
						s->temperature_path, topic);
				s->warned_missing = true;
			}
			continue;
		}

		s->valid = true;
		s->when = monotonic_s();

		int has_humidity = s->humidity_path && !json_path_number(j, s->humidity_path, &s->humidity);
		int has_battery = s->battery_path && !json_path_number(j, s->battery_path, &v);
		if (has_battery) s->battery_percent = v;
		int has_lq = !json_path_number(j, "linkquality", &v);
		if (has_lq) s->linkquality = v;

		// as before: zigbee sensors that have a channel are also
		// published in the format of rtl_433
		if (s->channel && has_humidity && has_battery && has_lq)
			mq_publishj(d->m, "home/temp", "{s: s, s: i, s: f, s: f, s: i, s: i, "
					"s: s, s: s, s: i, s: i, s: i, s: i }",
					"model", "Zigbee", "id", 0, "temperature_C", s->temp,
					"humidity", s->humidity, "battery_ok", s->battery_percent>10?1:0,
					"channel", s->channel, "test", "no", "mod", "ASK",
					"freq", 2400, "rssi", 0, "snr", s->linkquality, "noise", 0);

		SUBVERBOSE(LOG_SENSORS, "temperature of %s (%s) is %4.2f", s->id, topic, s->temp);
	}
}

void on_radiator(data_t *d, json_t *j, const char *topic, void *priv) {
	radiator_t *r = priv;
	const char *preset = NULL;
	double position;

	// nothing is sent from here: zigbee2mqtt publishes the state after
	// each set, reacting to that is how the backlog would grow again
	if (json_path_number(j, r->position_path, &position)) {
		WARNING("%s: no %s in message", topic, r->position_path);
		r->valid = 0;
		return;
	}
	r->position = position;
	r->valid = 1;
	keep_json(&r->state, j);

	// only for the log
	json_path_number(j, "current_heating_setpoint", &r->setpoint);
	json_path_number(j, "local_temperature", &r->temp);

	json_unpack(j, "{s: s}", "preset", &preset);
	if (!preset) r->preset = PRESET_UNKNOWN;
	else if (!strcmp(preset, "on")) r->preset = PRESET_ON;
	else if (!strcmp(preset, "off")) r->preset = PRESET_OFF;
	else r->preset = PRESET_OTHER;

	// zigbee2mqtt only publishes after a report of the TRV or after a
	// successful set, so it is reachable
	time_t now = monotonic_s();

	// the first report since a set, and not the immediate answer to
	// that set: it was away and is back
	if (r->last_send && r->heard < r->last_send &&
			now - r->last_send >= RADIATOR_MIN_INTERVAL)
		r->retry_now = 1;

	r->heard = now;
	r->offline = 0;
}

/* zigbee2mqtt/<radiator>/availability, {"state":"online"} or (legacy)
 * plain online/offline; only there if availability is enabled in
 * zigbee2mqtt; battery devices are only marked offline after a long
 * timeout, so this is extra, the backoff in force_radiator() remains */
void on_radiator_availability(data_t *d, const struct mosquitto_message *msg, void *priv) {
	radiator_t *r = priv;
	char payload[64];
	int offline;

	if (msg->payloadlen >= sizeof(payload)) return;
	memcpy(payload, msg->payload, msg->payloadlen);
	payload[msg->payloadlen] = '\0';

	if (strstr(payload, "offline")) offline = 1;
	else if (strstr(payload, "online")) offline = 0;
	else {
		WARNING("%s: unknown availability %s", msg->topic, payload);
		return;
	}

	if (offline != r->offline)
		VERBOSE("radiator %s is %s", r->area, offline ? "offline" : "online");

	if (r->offline && !offline) r->retry_now = 1; // back

	r->offline = offline;
}

/* <sensor>/availability (zigbee2mqtt): while offline its last reading
 * does not count (room temperatures, the outdoor temperature) */
void on_sensor_availability(data_t *d, const struct mosquitto_message *msg, void *priv) {
	sensor_t *s = priv;
	char payload[64];
	int offline;

	if (msg->payloadlen < 0 || msg->payloadlen >= (int)sizeof(payload)) return;
	memcpy(payload, msg->payload, msg->payloadlen);
	payload[msg->payloadlen] = '\0';

	if (strstr(payload, "offline")) offline = 1;
	else if (strstr(payload, "online")) offline = 0;
	else {
		WARNING("%s: unknown availability %s", msg->topic, payload);
		return;
	}

	if (offline && !s->offline) WARNING("sensor %s is offline, its readings don't count", s->id);
	else if (!offline && s->offline) VERBOSE("sensor %s is online again", s->id);
	s->offline = offline;
}

void on_thermostat(data_t *d, json_t *j, const char *topic, void *priv) {
	keep_json(&d->thermostat_json, j);
	d->thermostat_heard = monotonic_s();

	if (!(d->valid = !json_path_number(j, d->cfg.thermostat_temperature, &d->temp) &&
				!json_path_number(j, d->cfg.thermostat_setpoint, &d->setpoint))) {
		WARNING("%s: no %s or %s in message", topic, d->cfg.thermostat_temperature,
				d->cfg.thermostat_setpoint);
		return;
	}

	SUBVERBOSE(LOG_BOILER, "thermostat currtemp %3.1f, setpoint %3.1f", d->temp, d->setpoint);
}

void on_room_init(data_t *d, void *priv) {
	room_t *r = priv;
	char topic[128];
	json_t *modes = json_pack("[s]", "off");

	if (!r->cooling_only) json_array_append_new(modes, json_string("heat"));
	if (r->no_aircos) json_array_append_new(modes, json_string("cool"));

	if (snprintf(topic, sizeof(topic),"homeassistant/climate/vloerverwarming_%s/config",
				r->id) >= sizeof(topic))
		BUG("not enough memory reserved to store topic of "
				"homeassistant autoconfig for vloerverwarming_%s", r->id);

	mq_publishj(d->m, topic,
			"{ s: s, s: s+, s: s, s: s, s: s, s: s, s: s, s: s, s: s, "
			"s: s, s: s, s: s, s: s, s: o, s: f, s: O }",
			"name", r->name,
			"unique_id", "vloerverwarming_", r->id,
			"availability_topic", "domoctopus/status",
			"action_topic", r->action,
			"current_temperature_topic", r->current_temperature,
			"current_temperature_template", "{{ value_json.temperature }}",
			"temperature_command_topic", r->setpoint_command,
			"temperature_state_template", "{{value_json.setpoint}}",
			"temperature_state_topic", r->setpoint_state,
			"mode_command_template", "{{value|to_json}}",
			"mode_command_topic", r->mode_command,
			"mode_state_template", "{{value_json.mode}}",
			"mode_state_topic", r->mode_state,
			"modes", modes,
			"temp_step", r->setpoint_step, "device", d->device);
}

void on_logsub_init(data_t *d, void *priv) {
	logsub_info_t *l = priv;
	char config[128], unique_id[64], name[64];

	snprintf(config, sizeof(config), "homeassistant/switch/domoctopus_%s_debug/config", l->id);
	snprintf(unique_id, sizeof(unique_id), "domoctopus_%s_debug", l->id);
	snprintf(name, sizeof(name), "%s debug", l->name);

	mq_publishj(d->m, config,
			"{ s: s, s: s, s: s, s: s, s: s, s: s, s: s, s: s, s: i, s: i, s: O }",
			"name", name,
			"availability_topic", "domoctopus/status",
			"unique_id", l->unique_id ? l->unique_id : unique_id,
			"entity_category", "config",
			"icon", "mdi:text-box-search-outline",
			"command_topic", l->command_topic,
			"state_topic", l->state_topic,
			"value_template", "{{value_json.state}}",
			"payload_off", 0,
			"payload_on", 1, "device", d->device);
}

void on_auto_init(data_t *d, void *priv) {
	mq_publishj(d->m, "homeassistant/switch/domoctopus_auto/config",
			"{ s: s, s: s, s: s, s: s, s: s, s: s, s: i, s: i, s: O }",
			"name", "CV auto",
			"availability_topic", "domoctopus/status",
			"unique_id", "domoctopus_auto",
			"command_topic", "domoctopus/auto/command",
			"state_topic", "domoctopus/auto/state",
			"value_template", "{{value_json.state}}",
			"payload_off", 0,
			"payload_on", 1, "device", d->device);
}

static void logsub_set(data_t *d, logsub_info_t *l, int on) {
	if (logsub_forced && !l->own) on = 1;
	if (!!on != !!l->on)
		VERBOSE("verbose logging of %s %s", l->id, on ? "on" : "off");
	l->on = !!on;
}

/* retained, once at startup */
void on_logsub_state(data_t *d, json_t *j, const char *topic, void *priv) {
	int on = 0;

	if (!mq_unpackj(j, topic, "{s: i}", "state", &on)) return;
	logsub_set(d, priv, on);
}

void on_auto_state(data_t *d, json_t *j, const char *topic, void *priv) {
	mq_unpackj(j, topic, "{s: i}", "state", &d->on);
	VERBOSE("retrieved state %d", d->on);
}

void on_logsub_command(data_t *d, json_t *j, const char *topic, void *priv) {
	logsub_info_t *l = priv;
	int on;

	if (!mq_unpackj(j, topic, "i", &on)) return;
	logsub_set(d, l, on);
	mq_publishj(d->m, l->state_topic, "{s: i}",  "state", (int)l->on);
}

void on_auto_command(data_t *d, json_t *j, const char *topic, void *priv) {
	VERBOSE("on auto command");
	mq_unpackj(j, topic, "i", &d->on);
	mq_publishj(d->m, "domoctopus/auto/state", "{s: i}",  "state", d->on);
}

void on_max_heatingtemp_init(data_t *d, void *priv) {
	mq_publishj(d->m, "homeassistant/number/max_heatingtemp/config",
			"{ s: s, s: s, s: s, s: s, s: s, s: i, s: i, s: i, s: s, s: s, s: O }",
			"unique_id", "max_heatingtemp",
			"name", "Max Heatingtemp",
			"command_topic", "domoctopus/max_heatingtemp/command",
			"state_topic", "domoctopus/max_heatingtemp/state",
			"value_template", "{{value_json.max_heatingtemp}}",
			"min", (int)d->min_heatingtemp,
			"max", 80,
			"step", 5,
			"unit_of_measurement", "°C",
			"availability_topic", "domoctopus/status",
			"device", d->device);
}

void on_max_heatingtemp_state(data_t *d, json_t *j, const char *topic, void *priv) {
	if (!d->max_heatingtemp_valid)
		d->max_heatingtemp_valid = mq_unpackj(j, topic, "{ s: F }", "max_heatingtemp", &d->max_heatingtemp);
}

void on_max_heatingtemp_command(data_t *d, json_t *j, const char *topic, void *priv) {
	if (!(d->max_heatingtemp_valid = mq_unpackj(j, topic, "F", &d->max_heatingtemp))) return;

	mq_publishj(d->m, d->max_heatingtemp_state, "{ s: f }", "max_heatingtemp", d->max_heatingtemp);
}

static int mysql_query_common(data_t *d, MYSQL_BIND *bind_result, const char *query,
		MYSQL_BIND *bind_param, void (*row)(void*), void *row_priv) {
	mysql_command_t c = {
		.next = NULL,
		.query = query,
		.bind_param = bind_param,
		.bind_result = bind_result,
		.row = row,
		.row_priv = row_priv,
		.priv = d,
		.mutex = PTHREAD_MUTEX_INITIALIZER,
                .cond = PTHREAD_COND_INITIALIZER,
		.ret = -1,
		.done = 0
	};

	if (!keep_running) return -1;

	pthread_mutex_lock(&c.mutex);
	pthread_mutex_lock(&d->sql.mutex);
	if (d->sql.stopped || d->sql.down) {
		// the mysql thread is gone, nobody would ever answer; or the
		// database is away: fail now, the callers carry on with what
		// they have (the battery control may not wait for a reconnect)
		pthread_mutex_unlock(&d->sql.mutex);
		pthread_mutex_unlock(&c.mutex);
		return -1;
	}
	*d->sql.last = &c;
	d->sql.last = &c.next;
	pthread_cond_signal(&d->sql.cond);
	pthread_mutex_unlock(&d->sql.mutex);
	while (!c.done) pthread_cond_wait(&c.cond, &c.mutex);
	pthread_mutex_unlock(&c.mutex);

	return c.ret;
}

/* one row (or none) into bind_result */
int do_mysql_query(data_t *d, MYSQL_BIND *bind_result, const char *query, MYSQL_BIND *bind_param) {
	return mysql_query_common(d, bind_result, query, bind_param, NULL, NULL);
}

/* every row into bind_result, row(row_priv) after each; 0 on success */
int do_mysql_query_rows(data_t *d, MYSQL_BIND *bind_result, const char *query,
		MYSQL_BIND *bind_param, void (*row)(void*), void *row_priv) {
	return mysql_query_common(d, bind_result, query, bind_param, row, row_priv);
}

void queue_arduino_command(data_t *d, void (*callback)(arduino_command_t*), int cmdlen, ...) {
	va_list ap;

	arduino_command_t *c;

	assert(cmdlen >= 0 && cmdlen <= sizeof(c->buffer_out));

	c = calloc(1, sizeof(*c));

	if (!c) {
		WARNING("unable to allocate memory for arduino command");
		return;
	}

	c->buffer_out_size = cmdlen;

	va_start(ap, cmdlen);
	for (int i = 0; i < cmdlen; i++) {
		c->buffer_out[i] = va_arg(ap, int);
	}
	va_end(ap);
	c->priv = d;
	c->callback = callback;

	pthread_mutex_lock(&d->a.mutex);
	*d->a.last = c;
	d->a.last = &c->next;
	pthread_cond_signal(&d->a.cond);
	pthread_mutex_unlock(&d->a.mutex);
}

void on_lichtvandevisjes_callback(arduino_command_t *c) {
	data_t *d = c->priv;
	mq_publishf(d->m, "domoctopus/arduino/lichtvandevisjes/state", "%d", c->buffer_out[1]);
}

void on_lichtvandevisjes_command(data_t *d, json_t *j, const char *topic, void *priv) {
	int state;
	if (!mq_unpackj(j, topic, "i", &state)) return;

	//do_mysql_query(d, "SELECT * FROM btw");

	queue_arduino_command(d, on_lichtvandevisjes_callback, 2, 0x05, state?0x01:0x00);
}

void on_ledstrip_callback(arduino_command_t *c) {
	data_t *d = c->priv;
	pthread_mutex_lock(&d->mutex);
	mq_publishj(d->m, "domoctopus/arduino/ledstrip/rgb_state",
			"{ s: { s: i, s: i, s: i }, s: s, s: i, s: s }",
			"color", "r", d->a.r, "g", d->a.g, "b", d->a.b,
			"state", d->a.state?"ON":"OFF",
			"brightness", d->a.brightness,
			"color_mode", "rgb");
	pthread_mutex_unlock(&d->mutex);
}

void on_ledstrip_rgb_command(data_t *d, json_t *j, const char *topic, void *priv) {
	int r = -1, g = -1, b = -1, on, brightness = -1;
	char *state;
	if (!mq_unpackj(j, topic, "{ s?: { s: i, s: i, s: i }, s: s, s?: i }",
				"color", "r", &r, "g", &g, "b", &b,
				"state", &state, "brightness", &brightness))
		return;

	if (!strenum_to_enum(&offon, state, &on)) {
		WARNING("invalid string value of field \"state\" in topic %s", topic);
		return;
	}

	if (brightness != -1) d->a.brightness = brightness;
	d->a.state = on;
	if (r != -1) {
		d->a.r = r;
		assert(g >= 0 && b >= 0);
		d->a.g = g;
		d->a.b = b;
	}

	queue_arduino_command(d, &on_ledstrip_callback, 4, 0x02,
			on?(d->a.r*d->a.brightness/255):0x00,
			on?(d->a.g*d->a.brightness/255):0x00,
			on?(d->a.b*d->a.brightness/255):0x00);
}

void on_geldla_callback(arduino_command_t *c) {
	data_t *d = c->priv;
	mq_publishf(d->m, "domoctopus/arduino/geldla/state", "%d", c->buffer_out[1]);
}

void on_geldla_command(data_t *d, json_t *j, const char *topic, void *priv) {
	int state;
	if (!mq_unpackj(j, topic, "i", &state)) return;

	queue_arduino_command(d, on_geldla_callback, 2, 0x04, state?0x01:0x00);
}

void on_boiler(data_t *d, json_t *j, const char *topic, void *priv) {
	int t, h;

	keep_json(&d->boiler_json, j);
	d->boiler_heard = monotonic_s();

	// EMS-ESP sends booleans in the format chosen in its settings
	// ("on"/"off", true/false, 1/0, ...), all of them are accepted
	if (json_path_bool(j, "tapwateractive", &t) || json_path_bool(j, "heatingpump", &h) ||
			json_path_number(j, "heatingtemp", &d->heatingtemp)) {
		WARNING("%s: tapwateractive, heatingpump (booleans) or heatingtemp "
				"(number) missing or of an unexpected type", topic);
		d->boiler_valid = 0;
		return;
	}
	d->boiler_valid = 1;

	if (t == 0 && h == 1) d->pump_active_for_heating = 1;
	else d->pump_active_for_heating = 0;

#if 0
	if (d->pump_active_for_heating) {
		VERBOSE("pomp mag aan");
	} else {
		VERBOSE("pomp moet uit");
	}
#endif
}

/* MQTT topics for modbus commands, per inverter:
 *   domoctopus/<name>/modbus/<register>        command (not retained)
 *   domoctopus/<name>/modbus/<register>/state  last value written (retained)
 *   domoctopus/<name>/modbus/<register>/value  value read with payload "?"
 *   domoctopus/<name>/modbus_status            online/offline */
#define MODBUS_TOPIC_FMT	"domoctopus/%s/modbus/%d"
#define MODBUS_STATE_FMT	"domoctopus/%s/modbus/%d/state"
#define MODBUS_VALUE_FMT	"domoctopus/%s/modbus/%d/value"
#define MODBUS_STATUS_FMT	"domoctopus/%s/modbus_status"

/* the values of a command as one string, for log messages */
static const char *modbus_values_str(const mb_values_t *v, char *buf, size_t size) {
	size_t len = 0;

	buf[0] = '\0';
	for (int i = 0; i < v->n && len < size; i++)
		len += snprintf(buf + len, size - len, "%s%s", i ? " " : "", v->canon[i]);

	return buf;
}

/* called with io->mutex held, a pending command for the same registers */
static modbus_cmd_t *find_modbus_cmd(modbus_io_t *io, const mb_reg_t *reg, int n, int read) {
	for (modbus_cmd_t *c = io->first; c; c = c->next)
		if (c->reg == reg && c->v.n == n && c->read == read) return c;

	return NULL;
}

static void queue_modbus_command(const char *name, modbus_io_t *io,
		const mb_values_t *v, int read) {
	modbus_cmd_t *c;
	char old[256], new[256];

	pthread_mutex_lock(&io->mutex);

	// setpoints that are still waiting are replaced, the inverter
	// doesn't need to see values we already know are outdated
	if ((c = find_modbus_cmd(io, v->regs[0], v->n, read))) {
		if (read) {
			pthread_mutex_unlock(&io->mutex);
			return;
		}
		SUBVERBOSE(LOG_INVERTERS, "%s: replacing pending value(s) %s of register %d by %s",
				name, modbus_values_str(&c->v, old, sizeof(old)),
				v->regs[0]->addr, modbus_values_str(v, new, sizeof(new)));
	} else if ((c = calloc(1, sizeof(*c)))) {
		c->reg = v->regs[0];
		*io->last = c;
		io->last = &c->next;
	} else {
		pthread_mutex_unlock(&io->mutex);
		WARNING("unable to allocate memory for modbus command");
		return;
	}

	c->v = *v;
	c->read = read;
	c->tries = 0;

	// writes are logged when they are done; without a connection that
	// can take a while, so say why nothing happens
	if (!io->connected && read)
		WARNING("%s: no modbus connection with %s (for %ld s), register %d "
				"is read when it is there", name, io->host,
				(long)(monotonic_s() - io->down_since), v->regs[0]->addr);
	else if (!io->connected)
		WARNING("%s: no modbus connection with %s (for %ld s), register %d := %s "
				"is sent when it is there", name, io->host,
				(long)(monotonic_s() - io->down_since), v->regs[0]->addr,
				modbus_values_str(v, new, sizeof(new)));

	pthread_cond_signal(&io->cond);
	pthread_mutex_unlock(&io->mutex);
}

/* battery_control: what domoctopus makes the cluster do, chosen in HA
 * - Not controlled: domoctopus writes nothing (another program may)
 * - Setpoint: 40805 := Off, 40149 := setpoint, 40151 := Act (Act
 *   latches the last written setpoint); the setpoint is the AC power
 *   of the cluster (+: the inverters deliver AC power), not the power
 *   of the battery, which differs by the losses (and own consumption)
 * - Zero Export: 40805 := Off, 40151 := Ina (the cluster's own
 *   self-consumption control)
 * - Idle: 40149 := 0, 40151 := Act, 40805 := On (energy saving only
 *   works while 40151 is Act)
 * everything is written again every keepalive s, below the timeout of
 * the cluster (41195), after which it would use its fallback */
enum { BC_UNCONTROLLED, BC_SETPOINT, BC_ZERO, BC_IDLE, BC_AUTO, BC_N };
static const char *bc_mode_name[BC_N] = { "Not controlled", "Setpoint", "Zero Export", "Idle", "Automatic" };

/* Automatic (only with "battery_plan": {"mode": "on"}): the battery plan
 * (the commands in the database, the fuses) decides on every evaluation
 * (about once a second) which of Setpoint, Zero Export and Idle, and the
 * setpoint; a new mode is written at once, a new setpoint when it moved
 * BC_AUTO_DEADBAND W or more, or at once when the written one is outside
 * what the fuses allow; after the fuses forced a setpoint, Zero Export
 * comes back only after BC_AUTO_FUSE_HOLD s (no flapping between Act and
 * Ina at the edge); a plan older than BC_AUTO_STALE s is not used */
#define BC_AUTO_DEADBAND	100	/* W */
#define BC_AUTO_FUSE_HOLD	30	/* s */
#define BC_AUTO_STALE		30	/* s */

static int bc_modes(const data_t *d) {
	return d->cfg.plan_mode == PLAN_MODE_ON ? BC_N : BC_AUTO;
}

/* what is written in the present mode: for Automatic the mode and the
 * setpoint of the plan; 0: nothing (yet); with bc_mutex */
/* the name of a grid status tag, "1461" if unknown */
static const char *bc_grid_name(uint32_t tag) {
	static __thread char buf[16];
	const char *n = sma_tag_name(tag);

	if (n) return n;
	snprintf(buf, sizeof(buf), "%u", tag);
	return buf;
}

static int bc_effective(const data_t *d, int *mode, double *sp) {
	if (!d->bc_mode_valid || !d->bc_grid_ok) return 0;
	if (d->bc_mode != BC_AUTO) {
		*mode = d->bc_mode;
		*sp = d->bc_mode == BC_IDLE ? 0 : d->bc_setpoint;
		return d->bc_mode != BC_SETPOINT || d->bc_setpoint_valid;
	}
	if (!d->bc_auto_when || monotonic_s() - d->bc_auto_when > BC_AUTO_STALE) return 0;
	*mode = d->bc_auto_mode;
	*sp = d->bc_auto_mode == BC_SETPOINT ? d->bc_auto_setpoint : 0;
	return 1;
}

/* interference: someone else steers the battery inverter
 * - through MQTT: a write via domoctopus/<si60>/modbus/<register>
 * - through modbus (mbpoll and the like, invisible to us): seen on the
 *   CAN bus (needs "canbus" at the si60), in the modes Setpoint and Idle
 *   only (in Zero Export and Not controlled there is nothing to expect):
 *   the power reference of the cluster (0x070) differs from what we
 *   wrote (more than 100 W + 3 %), or the cluster is in energy saving in
 *   the mode Setpoint, for BC_EXT_PERSIST s, not in the BC_EXT_SETTLE s
 *   after our last write or after the cluster got on the grid (ramp);
 *   the cluster limiting the power itself (battery full or empty, BMS
 *   limits) looks the same
 * it is reported until BC_EXT_HOLD s after the last sign (an external
 * script writes every minute or so, and our keepalive overwrites it in
 * between) */
enum { BC_EXT_NONE, BC_EXT_MQTT, BC_EXT_MODBUS };
static const char *bc_ext_name[] = { "no interference", "controlled through mqtt", "controlled through modbus" };
#define BC_EXT_HOLD	300
#define BC_GRID_FRESH	60	/* s, a reading of the grid status counts this long */
#define BC_EXT_SETTLE	15
#define BC_EXT_PERSIST	10
#define BC_EXT_TOLERANCE 100	/* W, 0x070 has 2 W steps, 1234 -> 1236 */
#define BC_EXT_TOLERANCE_REL 0.03	/* + 3 %: 8600 W gives 8500 W */
#define BC_EXT_HYSTERESIS 0.7	/* a difference ends below 70 % of the tolerance */

#define BC_EXT_STATE		"domoctopus/battery/interference/state"

#define BC_MODE_STATE		"domoctopus/battery/mode/state"
#define BC_MODE_COMMAND		"domoctopus/battery/mode/command"
#define BC_SETPOINT_STATE	"domoctopus/battery/setpoint/state"
#define BC_SETPOINT_COMMAND	"domoctopus/battery/setpoint/command"

/* local time with milliseconds, to compare with the logs of the CAN bus
 * and of the Sunny Island */
static const char *bc_timestamp(char *buf, size_t size) {
	struct timeval tv;
	struct tm tm;
	size_t n;

	gettimeofday(&tv, NULL);
	localtime_r(&tv.tv_sec, &tm);
	n = strftime(buf, size, "%Y-%m-%d %H:%M:%S", &tm);
	snprintf(buf + n, size - n, ".%03ld", (long)(tv.tv_usec/1000));

	return buf;
}

/* queue a write of payload to register addr of the battery inverter;
 * appends "addr := payload" to done */
static void bc_write(data_t *d, int addr, const char *payload, char *done, size_t size) {
	inverter_t *inv = d->battery;
	const mb_reg_t *reg = mb_find_reg(inv->io.model, addr);
	const char *err = "not in the register list";
	char errbuf[160];
	mb_values_t v;
	size_t len = strlen(done);

	if (!reg || (err = mb_parse_values(inv->io.model, reg, payload, &v, errbuf, sizeof(errbuf)))) {
		WARNING("battery control: %d := %s refused: %s", addr, payload, err);
		return;
	}
	queue_modbus_command(inv->name, &inv->io, &v, 0);
	snprintf(done + len, size - len, "%s%d := %s", len ? ", " : "", addr, payload);
}

/* write the registers of the present mode, with bc_mutex; keepalive
 * only writes 40149/40151 again (those time out), 40805 is only
 * written when the mode changes */
static void bc_apply(data_t *d, const char *why, int keepalive) {
	char done[256] = "", sp[32], ts[40];
	int mode;
	double setpoint;

	if (!d->battery || !d->bc_mode_valid) return;
	bc_timestamp(ts, sizeof(ts));
	if (!d->bc_grid_ok) {
		SUBVERBOSE(LOG_BATTERY, "%s %s: mode %s, but the grid status is %s, nothing written", ts, why,
				bc_mode_name[d->bc_mode], d->bc_grid_known ? bc_grid_name(d->bc_grid_tag) : "unknown");
		return;
	}
	if (!bc_effective(d, &mode, &setpoint)) {
		SUBVERBOSE(LOG_BATTERY, "%s %s: mode %s, but no %s yet, nothing written", ts, why,
				bc_mode_name[d->bc_mode], d->bc_mode == BC_AUTO ? "(fresh) plan" : "setpoint");
		return;
	}
	switch (mode) {
		case BC_SETPOINT:
			if (!keepalive) bc_write(d, 40805, "Off", done, sizeof(done));
			snprintf(sp, sizeof(sp), "%.0f", setpoint);
			bc_write(d, 40149, sp, done, sizeof(done));
			bc_write(d, 40151, "Act", done, sizeof(done));
			break;
		case BC_ZERO:
			if (!keepalive) bc_write(d, 40805, "Off", done, sizeof(done));
			bc_write(d, 40151, "Ina", done, sizeof(done));
			break;
		case BC_IDLE:
			bc_write(d, 40149, "0", done, sizeof(done));
			bc_write(d, 40151, "Act", done, sizeof(done));
			if (!keepalive) bc_write(d, 40805, "On", done, sizeof(done));
			break;
		default:
			SUBVERBOSE(LOG_BATTERY, "%s %s: mode Not controlled, nothing written "
					"(after its timeout the cluster uses its fallback)", ts, why);
			return;
	}
	d->bc_written = monotonic_s();
	d->bc_written_d = monotonic_d();
	if (d->bc_mode == BC_AUTO) d->bc_auto_written = setpoint;
	if (mode == BC_SETPOINT) snprintf(sp, sizeof(sp), "%.0f W", setpoint);
	else if (d->bc_setpoint_valid) snprintf(sp, sizeof(sp), "%.0f W", d->bc_setpoint);
	else snprintf(sp, sizeof(sp), "none");
	SUBVERBOSE(LOG_BATTERY, "%s %s: mode %s%s%s, setpoint %s; queued %s", ts, why,
			bc_mode_name[d->bc_mode], d->bc_mode == BC_AUTO ? " -> " : "",
			d->bc_mode == BC_AUTO ? bc_mode_name[mode] : "", sp, *done ? done : "nothing");
}

/* Automatic: a new plan (mangrid thread); writes what changed */
static void bc_auto(data_t *d, const bp_plan_t *o) {
	time_t now = monotonic_s();
	int mode, old_mode, have_old;
	double sp = round(o->setpoint), old_sp;
	char ts[40];

	mode = o->mode == BP_MODE_SETPOINT ? BC_SETPOINT : o->mode == BP_MODE_ZERO ? BC_ZERO : BC_IDLE;
	pthread_mutex_lock(&d->bc_mutex);
	if (o->fuse && mode == BC_SETPOINT) d->bc_auto_fuse = now;
	else if (mode == BC_ZERO && d->bc_auto_fuse && now - d->bc_auto_fuse < BC_AUTO_FUSE_HOLD) {
		// just after the fuses: stay on a setpoint, at the estimate
		// of zero export (within the range, or the plan would say so)
		mode = BC_SETPOINT;
		if (sp > d->cfg.battery_limit) sp = d->cfg.battery_limit;
		if (sp < -d->cfg.battery_limit) sp = -d->cfg.battery_limit;
	}
	have_old = d->bc_mode == BC_AUTO && bc_effective(d, &old_mode, &old_sp);
	d->bc_auto_mode = mode;
	d->bc_auto_setpoint = sp;
	d->bc_auto_when = now;
	if (d->bc_mode == BC_AUTO) {
		if (!have_old || old_mode != mode) {
			SUBVERBOSE(LOG_BATTERY, "%s plan: %s -> %s", bc_timestamp(ts, sizeof(ts)),
					have_old ? bc_mode_name[old_mode] : "nothing", bc_mode_name[mode]);
			bc_apply(d, "plan", 0);
		} else if (mode == BC_SETPOINT && (fabs(sp - d->bc_auto_written) >= BC_AUTO_DEADBAND ||
					d->bc_auto_written < o->lo || d->bc_auto_written > o->hi))
			bc_apply(d, "plan", 1);
	}
	pthread_mutex_unlock(&d->bc_mutex);
}

/* the interference state from the signs; publishes and logs a change;
 * with bc_mutex */
static void bc_ext_update(data_t *d) {
	double now = monotonic_d();
	char detail[sizeof(d->bc_ext_detail)], ts[40];
	int ext = BC_EXT_NONE;

	if (d->bc_mqtt_when && now - d->bc_mqtt_when < BC_EXT_HOLD) {
		ext = BC_EXT_MQTT;
		snprintf(detail, sizeof(detail), "%s", d->bc_mqtt_what);
	} else if (d->bc_mismatch_when && now - d->bc_mismatch_when < BC_EXT_HOLD) {
		ext = BC_EXT_MODBUS;
		snprintf(detail, sizeof(detail), "%s, %s", d->bc_mismatch_what, d->bc_mismatch_since ?
				"now" : "until recently");
	} else snprintf(detail, sizeof(detail), "%s", "");

	if (ext != d->bc_ext || strcmp(detail, d->bc_ext_detail)) {
		if (ext != d->bc_ext) {
			if (ext != BC_EXT_NONE) WARNING("battery control: %s (%s)", bc_ext_name[ext], detail);
			else VERBOSE("battery control: %s (for %d s)", bc_ext_name[ext], BC_EXT_HOLD);
		}
		SUBVERBOSE(LOG_BATTERY, "%s interference: %s -> %s%s%s", bc_timestamp(ts, sizeof(ts)),
				bc_ext_name[d->bc_ext], bc_ext_name[ext], *detail ? ": " : "", detail);
		d->bc_ext = ext;
		snprintf(d->bc_ext_detail, sizeof(d->bc_ext_detail), "%s", detail);
		mq_publishj(d->m, BC_EXT_STATE, "{s: s, s: s}", "state", bc_ext_name[ext], "detail", detail);
	}
}

/* a write via domoctopus/<battery inverter>/modbus/<register>: not ours */
static void bc_ext_mqtt(data_t *d, const char *topic, const char *payload) {
	char ts[40];

	pthread_mutex_lock(&d->bc_mutex);
	d->bc_mqtt_when = monotonic_d();
	snprintf(d->bc_mqtt_what, sizeof(d->bc_mqtt_what), "%s := %s via MQTT", strrchr(topic, '/') + 1, payload);
	SUBVERBOSE(LOG_BATTERY, "%s MQTT (not us): %s := %s (our mode %s)", bc_timestamp(ts, sizeof(ts)),
			topic, payload, d->bc_mode_valid ? bc_mode_name[d->bc_mode] : "unknown");
	bc_ext_update(d);
	pthread_mutex_unlock(&d->bc_mutex);
}

/* a frame of the cluster: does it do what we told it? */
static void bc_ext_can(data_t *d, inverter_t *inv) {
	const cluster_t *c = &inv->cluster;
	double now = monotonic_d(), expect, tol, diff;
	char what[sizeof(d->bc_mismatch_what)] = "", ts[40];
	int ready, mismatch = -1;	/* -1: keep the present state (hysteresis) */

	if (inv != d->battery) return;
	pthread_mutex_lock(&d->bc_mutex);

	// the cluster does something we can judge: on the grid (power
	// reference valid) or in energy saving; while it starts, synchronises
	// or is in standby nothing is expected, and after it gets there it
	// needs to ramp in like after our own write
	ready = cluster_power_valid(c) || cluster_energy_saving(c);
	if (!ready) d->bc_ready_since = 0;
	else if (!d->bc_ready_since) d->bc_ready_since = now;
	if (!ready || now - d->bc_ready_since < BC_EXT_SETTLE ||
			(d->bc_written_d && now - d->bc_written_d < BC_EXT_SETTLE)) {
		if (d->bc_ext != BC_EXT_NONE) bc_ext_update(d);
		pthread_mutex_unlock(&d->bc_mutex);
		return;
	}

	int mode;
	if (d->bc_written_d && bc_effective(d, &mode, &expect) &&
			(mode == BC_IDLE || mode == BC_SETPOINT)) {
		tol = BC_EXT_TOLERANCE + BC_EXT_TOLERANCE_REL*fabs(expect);
		if (cluster_power_valid(c)) {
			diff = fabs(cluster_power(c) - expect);
			if (diff > tol) {
				mismatch = 1;
				snprintf(what, sizeof(what), "power reference %d W, we wrote %.0f W",
						cluster_power(c), expect);
			} else if (diff < BC_EXT_HYSTERESIS*tol) mismatch = 0;
		} else if (mode == BC_SETPOINT) {
			mismatch = 1;	/* energy saving */
			snprintf(what, sizeof(what), "energy saving is on, we wrote %.0f W "
					"with 40805 := Off", expect);
		} else mismatch = 0;
	} else mismatch = 0;

	if (mismatch == 1) {
		if (!d->bc_mismatch_since) {
			// the text of the start is kept, so that the state isn't
			// published again for every new value of the power reference
			d->bc_mismatch_since = now;
			snprintf(d->bc_mismatch_first, sizeof(d->bc_mismatch_first), "%s", what);
			SUBVERBOSE(LOG_BATTERY, "%s CAN: %s (mode %s)", bc_timestamp(ts, sizeof(ts)),
					what, bc_mode_name[d->bc_mode]);
		}
		if (now - d->bc_mismatch_since >= BC_EXT_PERSIST) {
			d->bc_mismatch_when = now;
			snprintf(d->bc_mismatch_what, sizeof(d->bc_mismatch_what), "%s",
					d->bc_mismatch_first);
		}
	} else if (mismatch == 0 && d->bc_mismatch_since) {
		SUBVERBOSE(LOG_BATTERY, "%s CAN: no difference anymore after %.1f s", bc_timestamp(ts, sizeof(ts)),
				now - d->bc_mismatch_since);
		d->bc_mismatch_since = 0;
	}
	if (mismatch == 1 || d->bc_ext != BC_EXT_NONE) bc_ext_update(d);
	pthread_mutex_unlock(&d->bc_mutex);
}

/* the grid status of the battery inverter, from its last (fresh) data:
 * only GriConn is controlled; a stale reading keeps the last state (a
 * hiccup of the polling doesn't stop the control); with bc_mutex.
 * Back on the grid everything is written again. */
static void bc_grid_check(data_t *d, int fresh, uint32_t tag) {
	int ok, was_known = d->bc_grid_known;

	if (!fresh) return;
	ok = tag == SMA_GriConn;
	if (d->bc_grid_known && ok == d->bc_grid_ok) {
		d->bc_grid_tag = tag;
		return;
	}
	if (!ok) WARNING("grid status %s (%u): the battery is not controlled and the solar inverters "
			"not limited until it is GriConn again", bc_grid_name(tag), tag);
	else if (d->bc_grid_known) VERBOSE("grid status GriConn again (was %s): controlling again",
			bc_grid_name(d->bc_grid_tag));
	d->bc_grid_known = 1;
	d->bc_grid_ok = ok;
	d->bc_grid_tag = tag;
	d->bc_grid_since = monotonic_s();
	if (ok) bc_apply(d, was_known ? "grid back" : "grid status known", 0);
}

/* from the mangrid thread, before solar control and the battery: the
 * grid status of the battery inverter (also without battery_control) */
static void grid_update(data_t *d) {
	inverter_t *b = d->battery;
	uint32_t tag;
	int fresh;

	/* (before bc_mutex: the inverter's mutex is never taken inside it) */
	pthread_mutex_lock(&b->mutex);
	fresh = b->data_when && monotonic_d() - b->data_when < BC_GRID_FRESH;
	tag = b->grid_status;
	pthread_mutex_unlock(&b->mutex);
	pthread_mutex_lock(&d->bc_mutex);
	bc_grid_check(d, fresh, tag);
	pthread_mutex_unlock(&d->bc_mutex);
}

/* from the mangrid thread: write again before the cluster times out */
static void bc_keepalive(data_t *d) {
	pthread_mutex_lock(&d->bc_mutex);
	bc_ext_update(d);
	if (d->bc_mode_valid && d->bc_mode != BC_UNCONTROLLED &&
			monotonic_s() - d->bc_written >= d->cfg.battery_keepalive)
		bc_apply(d, "keepalive", 1);
	pthread_mutex_unlock(&d->bc_mutex);
}

static void bc_publish_mode(data_t *d) {
	mq_publishj(d->m, BC_MODE_STATE, "{s: s}", "mode", bc_mode_name[d->bc_mode]);
}

static void bc_publish_setpoint(data_t *d) {
	mq_publishj(d->m, BC_SETPOINT_STATE, "{s: f}", "setpoint", d->bc_setpoint);
}

static int bc_mode_lookup(const data_t *d, const char *name) {
	for (int m = 0; m < bc_modes(d); m++) if (!strcmp(name, bc_mode_name[m])) return m;
	return -1;
}

static void on_battery_init(data_t *d, void *priv) {
	json_t *options = json_array();
	for (int m = 0; m < bc_modes(d); m++) json_array_append_new(options, json_string(bc_mode_name[m]));

	mq_publishj(d->m, "homeassistant/select/battery_mode/config",
			"{ s: s, s: s, s: s, s: s, s: s, s: o, s: s, s: O }",
			"unique_id", "domoctopus_battery_mode",
			"name", "Battery mode",
			"command_topic", BC_MODE_COMMAND,
			"state_topic", BC_MODE_STATE,
			"value_template", "{{ value_json.mode }}",
			"options", options,
			"availability_topic", "domoctopus/status",
			"device", d->device);
	mq_publishj(d->m, "homeassistant/sensor/battery_interference/config",
			"{ s: s, s: s, s: s, s: s, s: s, s: s, s: O }",
			"unique_id", "domoctopus_battery_interference",
			"name", "Battery control interference",
			"state_topic", BC_EXT_STATE,
			"value_template", "{{ value_json.state }}",
			"json_attributes_topic", BC_EXT_STATE,
			"availability_topic", "domoctopus/status",
			"device", d->device);
	pthread_mutex_lock(&d->bc_mutex);
	mq_publishj(d->m, BC_EXT_STATE, "{s: s, s: s}", "state", bc_ext_name[d->bc_ext],
			"detail", d->bc_ext_detail);
	pthread_mutex_unlock(&d->bc_mutex);
	mq_publishj(d->m, "homeassistant/number/battery_setpoint/config",
			"{ s: s, s: s, s: s, s: s, s: s, s: i, s: i, s: i, s: s, s: s, s: s, s: O }",
			"unique_id", "domoctopus_battery_setpoint",
			"name", "Battery inverter AC setpoint (+ delivering)",
			"command_topic", BC_SETPOINT_COMMAND,
			"state_topic", BC_SETPOINT_STATE,
			"value_template", "{{ value_json.setpoint }}",
			"min", -d->cfg.battery_limit,
			"max", d->cfg.battery_limit,
			"step", d->cfg.battery_step,
			"mode", "slider",
			"unit_of_measurement", "W",
			"availability_topic", "domoctopus/status",
			"device", d->device);
}

/* the select in HA: the option as plain text */
static void on_battery_mode_command(data_t *d, const struct mosquitto_message *msg, void *priv) {
	char name[64], ts[40];
	int m;

	if (msg->payloadlen <= 0 || msg->payloadlen >= (int)sizeof(name)) return;
	memcpy(name, msg->payload, msg->payloadlen);
	name[msg->payloadlen] = '\0';
	if ((m = bc_mode_lookup(d, name)) < 0) {
		WARNING("%s: unknown battery mode \"%s\"%s", msg->topic, name, !strcmp(name, "Automatic") ?
				" (needs \"battery_plan\": {\"mode\": \"on\"})" : "");
		return;
	}

	pthread_mutex_lock(&d->bc_mutex);
	SUBVERBOSE(LOG_BATTERY, "%s HA: mode %s -> %s", bc_timestamp(ts, sizeof(ts)),
			d->bc_mode_valid ? bc_mode_name[d->bc_mode] : "unknown", bc_mode_name[m]);
	d->bc_mode = m;
	d->bc_mode_valid = 1;
	bc_publish_mode(d);
	bc_apply(d, "HA mode", 0);
	pthread_mutex_unlock(&d->bc_mutex);
}

/* the slider in HA: a number */
static void on_battery_setpoint_command(data_t *d, json_t *j, const char *topic, void *priv) {
	double sp;
	char ts[40], old[32];

	if (!mq_unpackj(j, topic, "F", &sp)) return;
	if (sp > d->cfg.battery_limit) sp = d->cfg.battery_limit;
	if (sp < -d->cfg.battery_limit) sp = -d->cfg.battery_limit;

	pthread_mutex_lock(&d->bc_mutex);
	if (d->bc_setpoint_valid) snprintf(old, sizeof(old), "%.0f W", d->bc_setpoint);
	else snprintf(old, sizeof(old), "none");
	SUBVERBOSE(LOG_BATTERY, "%s HA: setpoint %s -> %.0f W", bc_timestamp(ts, sizeof(ts)), old, sp);
	d->bc_setpoint = sp;
	d->bc_setpoint_valid = 1;
	bc_publish_setpoint(d);
	if (d->bc_mode_valid && d->bc_mode == BC_SETPOINT) bc_apply(d, "HA setpoint", 1);
	pthread_mutex_unlock(&d->bc_mutex);
}

/* our own retained state after a restart: carry on where we were */
static void on_battery_mode_state(data_t *d, json_t *j, const char *topic, void *priv) {
	const char *name;
	int m;

	pthread_mutex_lock(&d->bc_mutex);
	if (!d->bc_mode_valid && mq_unpackj(j, topic, "{s: s}", "mode", &name)) {
		if ((m = bc_mode_lookup(d, name)) < 0) {
			WARNING("battery control: not restoring mode %s%s, Not controlled", name,
					!strcmp(name, "Automatic") ? " (battery_plan is not \"on\")" : "");
			pthread_mutex_unlock(&d->bc_mutex);
			return;
		}
		d->bc_mode = m;
		d->bc_mode_valid = 1;
		VERBOSE("battery control: restored mode %s", bc_mode_name[m]);
		bc_apply(d, "restored", 0);
	}
	pthread_mutex_unlock(&d->bc_mutex);
}

static void on_battery_setpoint_state(data_t *d, json_t *j, const char *topic, void *priv) {
	double sp;

	pthread_mutex_lock(&d->bc_mutex);
	if (!d->bc_setpoint_valid && mq_unpackj(j, topic, "{s: F}", "setpoint", &sp)) {
		d->bc_setpoint = sp;
		d->bc_setpoint_valid = 1;
		VERBOSE("battery control: restored setpoint %.0f W", sp);
		if (d->bc_mode_valid && d->bc_mode == BC_SETPOINT) bc_apply(d, "restored", 0);
	}
	pthread_mutex_unlock(&d->bc_mutex);
}

/* Home Assistant entities for the cluster state, on every (re)connect */
static void on_cluster_init(data_t *d, void *priv) {
	inverter_t *inv = priv;
	char config[128];

	snprintf(config, sizeof(config), "homeassistant/sensor/%s_cluster_power/config", inv->name);
	mq_publishj(d->m, config, "{ s: s+, s: s, s: s, s: s+, s: s, s: s, s: s, s: s, s: i, s: O }",
			"name", inv->name, " cluster power reference",
			"state_topic", inv->cluster_topic,
			"availability_topic", "domoctopus/status",
			"unique_id", inv->name, "_cluster_power",
			"device_class", "power",
			"state_class", "measurement",
			"unit_of_measurement", "W",
			"value_template", "{{ value_json.power }}",
			"expire_after", 180,
			"device", d->device);

	snprintf(config, sizeof(config), "homeassistant/sensor/%s_cluster_phase/config", inv->name);
	mq_publishj(d->m, config, "{ s: s+, s: s, s: s, s: s+, s: s, s: i, s: O }",
			"name", inv->name, " cluster phase",
			"state_topic", inv->cluster_topic,
			"availability_topic", "domoctopus/status",
			"unique_id", inv->name, "_cluster_phase",
			"value_template", "{{ value_json.phase }}",
			"expire_after", 180,
			"device", d->device);

	snprintf(config, sizeof(config), "homeassistant/binary_sensor/%s_cluster_power_valid/config",
			inv->name);
	mq_publishj(d->m, config, "{ s: s+, s: s, s: s, s: s+, s: s, s: i, s: O }",
			"name", inv->name, " cluster power reference valid",
			"state_topic", inv->cluster_topic,
			"availability_topic", "domoctopus/status",
			"unique_id", inv->name, "_cluster_power_valid",
			"value_template", "{{ 'ON' if value_json.power_valid else 'OFF' }}",
			"expire_after", 180,
			"device", d->device);

	// the temperatures of the slaves: only on the CAN bus (0x191/0x192)
	for (int n = 1; n <= CLUSTER_SLAVES; n++) for (int k = 0; k < 2; k++) {
		const char *what = k ? "inverter" : "transformer";
		char uid[96], tmpl[96], name[128];
		snprintf(uid, sizeof(uid), "%s_slave%d_%s_temp", inv->name, n, what);
		snprintf(name, sizeof(name), "%s slave %d (L%d) %s temperature", inv->name, n, n + 1, what);
		snprintf(tmpl, sizeof(tmpl), "{{ value_json.slave%d.%s_temp }}", n, what);
		snprintf(config, sizeof(config), "homeassistant/sensor/%s/config", uid);
		mq_publishj(d->m, config, "{ s: s, s: s, s: s, s: s, s: s, s: s, s: s, s: s, s: i, s: O }",
				"name", name,
				"state_topic", inv->cluster_topic,
				"availability_topic", "domoctopus/status",
				"unique_id", uid,
				"device_class", "temperature",
				"state_class", "measurement",
				"unit_of_measurement", "°C",
				"value_template", tmpl,
				"expire_after", 180,
				"device", d->device);
	}
}

/* a frame from the CAN bridge: <canbus>/<id> {"data": "<hex>", "dlc": 8,
 * "extended": false, "rtr": false}; 0x010 and 0x070 come at 100 Hz,
 * domoctopus/<name>/cluster is published when something changes (at
 * most once a second, the power ramps in steps) and once a minute */
static void on_canbus(data_t *d, json_t *j, const char *topic, void *priv) {
	inverter_t *inv = priv;
	const char *hex, *slash = strrchr(topic, '/');
	int ext = 0, rtr = 0, len;
	uint8_t data[8];
	char now_state[512], full[640];
	time_t now;

	if (!mq_unpackj(j, topic, "{s: s, s?: b, s?: b}", "data", &hex,
				"extended", &ext, "rtr", &rtr)) return;
	if (ext || rtr) return;
	if ((len = cluster_hex(hex, data, sizeof(data))) < 0) {
		WARNING("%s: data \"%s\" is not hex (at most 8 bytes)", topic, hex);
		return;
	}
	if (cluster_frame(&inv->cluster, strtoul(slash + 1, NULL, 16), data, len) < 0) {
		WARNING("%s: frame of %d bytes, expected 8", topic, len);
		return;
	}

	inv->cluster_heard = monotonic_s();
	if (d->cfg.battery_control) bc_ext_can(d, inv);

	// the transformer temperatures of the slaves, for the master's reading
	unsigned id = strtoul(slash + 1, NULL, 16);
	if ((id == 0x191 || id == 0x192) && inv->cluster.have_temp[id - 0x191]) {
		pthread_mutex_lock(&inv->trafo_mutex);
		inv->slave_tr[id - 0x191] = inv->cluster.temp_tr[id - 0x191]/1000.0;
		inv->slave_inv[id - 0x191] = inv->cluster.temp_inv[id - 0x191]/1000.0;
		inv->slave_tr_when[id - 0x191] = monotonic_d();
		pthread_mutex_unlock(&inv->trafo_mutex);
	}

	// state changes in the log (Inverters debug)
	const uint8_t *cmd = inv->cluster.cmd;
	if (inv->cluster.have_cmd && (!inv->cluster_have_logged ||
				inv->cluster_logged[0] != cmd[0] ||
				inv->cluster_logged[1] != (cmd[1]&0x03) ||
				inv->cluster_logged[2] != cmd[6])) {
		inv->cluster_logged[0] = cmd[0];
		inv->cluster_logged[1] = cmd[1]&0x03;
		inv->cluster_logged[2] = cmd[6];
		inv->cluster_have_logged = 1;
		if (cluster_json(&inv->cluster, 0, now_state, sizeof(now_state)) > 0)
			SUBVERBOSE(LOG_INVERTERS, "%s: cluster %s", inv->name, now_state);
	}

	if (cluster_json(&inv->cluster, 0, now_state, sizeof(now_state)) <= 0 ||
			cluster_json(&inv->cluster, 1, full, sizeof(full)) >= (int)sizeof(full))
		return;
	now = monotonic_s();
	if ((strcmp(now_state, inv->cluster_last) && now - inv->cluster_published >= 1) ||
			now - inv->cluster_published >= 60) {
		mq_publishf(d->m, inv->cluster_topic, "%s", full);
		snprintf(inv->cluster_last, sizeof(inv->cluster_last), "%s", now_state);
		inv->cluster_published = now;
	}
}

/* a whole line of the debug text into the log (CAN text debug) */
static void can_text_line(void *priv, const char *line) {
	inverter_t *inv = priv;
	char note[128];

	if (*line) SUBVERBOSE(LOG_CANTEXT, "%s: CAN text: %s%s", inv->name, line,
			cantext_event_note(line, note, sizeof(note)));
}

/* <canbus>/561: the debug text of the communication boards, a few
 * characters per frame (any length); always put together, so the lines
 * are whole when the switch goes on */
static void on_canbus_text(data_t *d, json_t *j, const char *topic, void *priv) {
	inverter_t *inv = priv;
	const char *hex;
	int ext = 0, rtr = 0, len;
	uint8_t data[8];

	if (!mq_unpackj(j, topic, "{s: s, s?: b, s?: b}", "data", &hex, "extended", &ext, "rtr", &rtr)) return;
	if (ext || rtr) return;
	if ((len = cluster_hex(hex, data, sizeof(data))) < 0) {
		WARNING("%s: data \"%s\" is not hex (at most 8 bytes)", topic, hex);
		return;
	}
	cantext_feed(&inv->can_text, data, len, can_text_line, inv);
}

/* domoctopus/<name>/modbus/<register>, payload is the value in the
 * units of the SMA documentation (13800 for 13800 W) or a tag
 * (Act, 802 or Active); several values separated by spaces or ';' go
 * to consecutive registers of the same form in one modbus request,
 * e.g. "0 100 200" on si60/modbus/41175 sets 41175, 41177 and 41179 */
void on_modbus_command(data_t *d, const struct mosquitto_message *msg, void *priv) {
	inverter_t *i = priv;
	modbus_io_t *io = &i->io;
	const char *slash = strrchr(msg->topic, '/'), *err;
	const mb_reg_t *reg;
	char payload[512], errbuf[256], *end;
	mb_values_t v;
	long addr;

	if (msg->retain) {
		// a retained command would be executed again at every
		// restart of domoctopus, that is probably not intended
		WARNING("ignoring retained message on %s, publish commands "
				"without retain flag", msg->topic);
		return;
	}

	addr = strtol(slash + 1, &end, 10);
	if (!slash[1] || *end) {
		WARNING("%s: last level of topic must be a register number", msg->topic);
		return;
	}

	if (!(reg = mb_find_reg(io->model, addr))) {
		WARNING("%s: %ld is not a register of the %s (not in its modbus list)",
				msg->topic, addr, i->name);
		return;
	}

	if (msg->payloadlen >= sizeof(payload)) {
		WARNING("%s: payload too long", msg->topic);
		return;
	}
	memcpy(payload, msg->payload, msg->payloadlen);
	payload[msg->payloadlen] = '\0';

	// "?" or "? <n>": read the register (and the n - 1 next ones of the
	// same form) and publish on .../value, to see what the inverter has
	char *p = payload;
	while (isspace((unsigned char)*p)) p++;
	if (*p == '?') {
		long n = 1;
		p++;
		while (isspace((unsigned char)*p)) p++;
		if (*p) {
			n = strtol(p, &end, 10);
			while (isspace((unsigned char)*end)) end++;
			if (*end || n < 1 || n > MB_MAX_VALUES) {
				WARNING("%s: \"%s\": read with \"?\" or \"? <n>\", n from 1 to %d",
						msg->topic, payload, MB_MAX_VALUES);
				return;
			}
		}
		// n consecutive registers of the same type, from the list
		memset(&v, 0, sizeof(v));
		for (int addr = reg->addr; v.n < n; addr += mb_type_size(reg->type)) {
			const mb_reg_t *r = mb_find_reg(io->model, addr);
			if (!r || r->type != reg->type) {
				WARNING("%s: can't read %ld registers: %d is not a register "
						"of the same type in the list", msg->topic, n, addr);
				return;
			}
			v.regs[v.n++] = r;
		}
		queue_modbus_command(i->name, io, &v, 1);
		return;
	}

	if ((err = mb_parse_values(io->model, reg, payload, &v, errbuf, sizeof(errbuf)))) {
		WARNING("%s: \"%s\" refused for %s%s%s: %s", msg->topic, payload,
				reg->name, *reg->unit ? " in " : "", reg->unit, err);
		return;
	}

	for (int j = 0; j < v.n; j++) {
		const mb_reg_t *r = v.regs[j];
		if (!(r->flags&MB_CYCLIC)) continue;
		size_t index = r - io->model->regs;
		if (!io->warned) io->warned = calloc(io->model->no_regs, 1);
		if (!io->warned || !io->warned[index]) {
			WARNING("%s: SMA warns against writing %s (register %d) "
					"cyclically, it is stored in flash memory; "
					"this warning is given once", i->name,
					r->name, r->addr);
			if (io->warned) io->warned[index] = 1;
		}
	}

	if (d->cfg.battery_control && i == d->battery) bc_ext_mqtt(d, msg->topic, payload);
	queue_modbus_command(i->name, io, &v, 0);
}

#define SBAV41 0x01
#define SIXH13 0x02
#define SBVL40 0x04
#define SMA_PV (SBAV41|SBVL40)
#define SMA_BAT (SIXH13)
#define SMA_ALL (SMA_PV|SMA_BAT)

data_t data = {
	.soc_cost_price = NAN,
	.a = {
		.fds[0] = {
			.events = POLLIN
		},
		.mutex = PTHREAD_MUTEX_INITIALIZER,
		.cond = PTHREAD_COND_INITIALIZER,
		.buffer_in_size = 0,
		.buffer_out_size = 0,
		.expect = RESET,
		.first = NULL,
		.last = &data.a.first,
		.r = 255,
		.g = 255,
		.b = 255,
		.brightness = 255,
		.state = 1

	},
	.sql = {
		.mutex = PTHREAD_MUTEX_INITIALIZER,
		.cond = PTHREAD_COND_INITIALIZER,
		.first = NULL,
		.last = &data.sql.first
	},
	.mutex = PTHREAD_MUTEX_INITIALIZER,
	.temp = M_PI, // initialize to 3.1415.. so that the system knows that it is uninitialized...
	.setpoint = M_PI,
	.max_heatingtemp_state = "domoctopus/max_heatingtemp/state",
	.max_heatingtemp_valid = false,
	.e.mutex = PTHREAD_MUTEX_INITIALIZER,
	.solar_mutex = PTHREAD_MUTEX_INITIALIZER,
	.bc_mutex = PTHREAD_MUTEX_INITIALIZER,
	.e.timestamp = { 0, 0 },
	.g = {
		.mutex = PTHREAD_MUTEX_INITIALIZER,
		.cond = PTHREAD_COND_INITIALIZER,
		.reason = 0,
	}
};

topic_t topics_list[] = {
	{
		.elt.key = "domoctopus/auto/state",
		.handler = on_auto_state,
		.oneshot = 1
	}, {
		.elt.key = "domoctopus/auto/command",
		.handler = on_auto_command,
		.init = on_auto_init
	}, {
		.elt.key = "domoctopus/max_heatingtemp/state",
		.handler = on_max_heatingtemp_state,
		.oneshot = 1
	}, {
		.elt.key = "domoctopus/max_heatingtemp/command",
		.handler = on_max_heatingtemp_command,
		.init = on_max_heatingtemp_init,
	}, {
		.elt.key = "domoctopus/arduino/lichtvandevisjes/command",
		.handler = on_lichtvandevisjes_command,
	}, {
		.elt.key = "domoctopus/arduino/ledstrip/rgb_command",
		.handler = on_ledstrip_rgb_command,
	}, {
		.elt.key = "domoctopus/arduino/geldla/command",
		.handler = on_geldla_command,
	},
};

/* <board>/out/<sub>, kept as it is for the status page */
#define BOARD_MAX_VALUES	64
#define BOARD_MAX_VALUE		256

void on_board(data_t *d, const struct mosquitto_message *msg, void *priv) {
	board_t *b = priv;
	size_t prefix = strlen(b->out_topic) - 1;	// <topic>/out/
	const char *sub;
	board_value_t *v = NULL;
	int len = msg->payloadlen < BOARD_MAX_VALUE ? msg->payloadlen : BOARD_MAX_VALUE;

	// # also matches <topic>/out itself
	if (strlen(msg->topic) <= prefix) return;
	sub = msg->topic + prefix;

	b->heard = monotonic_s();

	for (int i = 0; i < b->no_values; i++)
		if (!strcmp(b->values[i].sub, sub)) v = &b->values[i];

	if (!v) {
		if (b->no_values == BOARD_MAX_VALUES) return;
		if (!(b->values = realloc(b->values, (b->no_values + 1)*sizeof(*b->values))))
			FATAL("out of memory");
		v = &b->values[b->no_values++];
		if (!(v->sub = strdup(sub))) FATAL("out of memory");
		v->value = NULL;
	}

	free(v->value);
	if (!(v->value = malloc(len + 1))) FATAL("out of memory");
	memcpy(v->value, msg->payload, len);
	v->value[len] = '\0';
	v->when = b->heard;
}

/* state/<name> of a Faikin, the sensors on it are done by on_sensors */
void on_airco(data_t *d, json_t *j, const char *topic, void *priv) {
	airco_t *a = priv;

	keep_json(&a->state, j);
	a->heard = monotonic_s();
}

/* a door or window contact sensor; zigbee2mqtt: contact true = closed */
void on_opening(data_t *d, json_t *j, const char *topic, void *priv) {
	opening_t *o = priv;
	time_t now = monotonic_s();
	int closed;

	o->heard = now;

	if (json_path_bool(j, o->contact_path, &closed)) {
		if (!o->warned_missing) {
			WARNING("%s.openings.%s: no boolean \"%s\" in the message on %s "
					"(wrong path in the configuration?)", o->room->id,
					o->id, o->contact_path, topic);
			o->warned_missing = 1;
		}
		return;
	}

	if (!o->known || o->open != !closed) {
		VERBOSE("%s %s of %s is %s", o->type, o->id, o->room->id, closed ? "closed" : "open");
		o->open = !closed;
		o->since = now;
	}
	o->known = 1;
}

/* retained domoctopus/<zone>/last_flow: when water last flowed */
void on_zone_flow(data_t *d, json_t *j, const char *topic, void *priv) {
	zone_t *zone = priv;
	json_int_t t;

	if (!mq_unpackj(j, topic, "{s: I}", "time", &t)) return;
	if (t <= zone->last_flow || t > time(NULL) + 3600) return;

	zone->last_flow = zone->published_flow = t;
}

/* topics that come from the configuration */
/* the aircos: when airco_manage last ran (mangrid thread), a mode was
 * chosen since (under data.mutex) */
static time_t airco_last;
static int airco_changed;

/* the mode of an airco chosen in HA (a select per airco): heat, cool,
 * dry, off; retained on its state topic, restored at startup; MQTT
 * thread, under data.mutex */
static void on_airco_mode_command(data_t *d, const struct mosquitto_message *msg, void *priv) {
	airco_t *a = priv;
	char name[32];
	int m;

	if (msg->payloadlen <= 0 || msg->payloadlen >= (int)sizeof(name)) return;
	memcpy(name, msg->payload, msg->payloadlen);
	name[msg->payloadlen] = '\0';
	if ((m = am_mode_lookup(name)) < 0) {
		WARNING("%s: unknown airco mode \"%s\" (heat, cool, dry, off)", msg->topic, name);
		return;
	}
	VERBOSE("%s: mode %s -> %s", a->id, a->am_mode < 0 ? "none" : am_mode_name(a->am_mode),
			am_mode_name(m));
	a->am_mode = m;
	airco_changed = 1;
	mq_publishj(d->m, a->am_state, "{s: s}", "mode", am_mode_name(m));
}

static void on_airco_mode_state(data_t *d, json_t *j, const char *topic, void *priv) {
	airco_t *a = priv;
	const char *name;
	int m;

	if (a->am_mode >= 0 || !mq_unpackj(j, topic, "{s: s}", "mode", &name)) return;
	if ((m = am_mode_lookup(name)) < 0) return;
	a->am_mode = m;
	airco_changed = 1;
	VERBOSE("%s: restored mode %s", a->id, name);
}

#define AIRCO_CONFLICT_STATE	"domoctopus/airco/conflict"
#define AIRCO_BEHIND_STATE	"domoctopus/airco/behind"

static void on_airco_mode_init(data_t *d, void *priv) {
	airco_t *a = priv;
	char uid[128], name[128], cfg[256];
	json_t *options = json_array();

	for (int m = 0; m < AM_MODES; m++) json_array_append_new(options, json_string(am_mode_name(m)));
	snprintf(uid, sizeof(uid), "domoctopus_%s_mode", a->id);
	snprintf(name, sizeof(name), "%s mode", a->id);
	snprintf(cfg, sizeof(cfg), "homeassistant/select/%s_mode/config", a->id);
	mq_publishj(d->m, cfg, "{ s: s, s: s, s: s, s: s, s: s, s: o, s: s, s: O }",
			"unique_id", uid,
			"name", name,
			"command_topic", a->am_command,
			"state_topic", a->am_state,
			"value_template", "{{ value_json.mode }}",
			"options", options,
			"availability_topic", "domoctopus/status",
			"device", d->device);
	if (a != &d->cfg.aircos[0]) return;
	// once: the warning about an impossible combination
	mq_publishj(d->m, "homeassistant/binary_sensor/airco_conflict/config",
			"{ s: s, s: s, s: s, s: s, s: s, s: s, s: s, s: O }",
			"unique_id", "domoctopus_airco_conflict",
			"name", "Airco conflict (heat and cool at the same time)",
			"device_class", "problem",
			"state_topic", AIRCO_CONFLICT_STATE,
			"value_template", "{{ 'ON' if value_json.conflict else 'OFF' }}",
			"json_attributes_topic", AIRCO_CONFLICT_STATE,
			"availability_topic", "domoctopus/status",
			"device", d->device);
	mq_publishj(d->m, "homeassistant/binary_sensor/airco_behind/config",
			"{ s: s, s: s, s: s, s: s, s: s, s: s, s: s, s: O }",
			"unique_id", "domoctopus_airco_behind",
			"name", "Heat pump can't keep up (gas should help)",
			"device_class", "problem",
			"state_topic", AIRCO_BEHIND_STATE,
			"value_template", "{{ 'ON' if value_json.behind else 'OFF' }}",
			"json_attributes_topic", AIRCO_BEHIND_STATE,
			"availability_topic", "domoctopus/status",
			"device", d->device);
}

static void add_topic(data_t *d, const char *key, void *priv,
		void (*handler)(data_t*, json_t*, const char*, void*),
		void (*raw_handler)(data_t*, const struct mosquitto_message*, void*),
		void (*init)(data_t*, void*), int oneshot) {
	topic_t *t = calloc(1, sizeof(*t));

	if (!t) FATAL("out of memory");

	t->elt.key = (char*)key;
	t->priv = priv;
	t->handler = handler;
	t->raw_handler = raw_handler;
	t->init = init;
	t->oneshot = oneshot;

	if (shashtbl_search_elt_bykey(&d->topics, key))
		FATAL("topic %s is used twice in the configuration", key);

	shashtbl_add_elt(&d->topics, t);
}

/* topic -> sensors, see on_message() */
typedef struct sensor_topic_s {
	shashtbl_elt_t elt;
	sensor_t **sensors;
	int no_sensors;
} sensor_topic_t;

static void on_trafo_state(data_t *d, const struct mosquitto_message *msg, void *priv);
static void on_trafo_init(data_t *d, void *priv);
static int trafo_any_false_stop(const inverter_t *i);
static void on_soc_state(data_t *d, const struct mosquitto_message *msg, void *priv);
static void on_soc_init(data_t *d, void *priv);

static void on_beamer_set(data_t *d, const struct mosquitto_message *msg, void *priv);
static void on_beamer_init(data_t *d, void *priv);

static void add_config_topics(data_t *d) {
	config_t *c = &d->cfg;

	// a switch per subsystem for verbose logging
	for (int i = 0; i < LOG_N; i++) {
		logsub_info_t *l = &logsub[i];
		snprintf(l->state_topic, sizeof(l->state_topic), "domoctopus/%s_debug/state", l->id);
		snprintf(l->command_topic, sizeof(l->command_topic), "domoctopus/%s_debug/command", l->id);
		add_topic(d, l->state_topic, l, on_logsub_state, NULL, NULL, 1);
		add_topic(d, l->command_topic, l, on_logsub_command, NULL, on_logsub_init, 0);
	}

	// for the status page
	for (int i = 0; i < c->no_boards; i++)
		add_topic(d, c->boards[i].out_topic, &c->boards[i], NULL, on_board, NULL, 0);
	for (int i = 0; i < c->no_aircos; i++) {
		add_topic(d, c->aircos[i].state_topic, &c->aircos[i], on_airco, NULL, NULL, 0);
		if (!c->dayplan_heat_pump || c->dayplan_mode == PLAN_MODE_OFF) continue;
		if (asprintf(&c->aircos[i].am_command, "domoctopus/%s/mode/command", c->aircos[i].id) < 0 ||
				asprintf(&c->aircos[i].am_state, "domoctopus/%s/mode/state", c->aircos[i].id) < 0)
			FATAL("out of memory");
		add_topic(d, c->aircos[i].am_state, &c->aircos[i], on_airco_mode_state, NULL, NULL, 1);
		add_topic(d, c->aircos[i].am_command, &c->aircos[i], NULL, on_airco_mode_command,
				on_airco_mode_init, 0);
	}

	add_topic(d, c->boiler_topic, NULL, on_boiler, NULL, NULL, 0);
	add_topic(d, c->thermostat_topic, NULL, on_thermostat, NULL, NULL, 0);

	for (int i = 0; i < c->no_rooms; i++) {
		room_t *r = &c->rooms[i];
		if (!room_controlled(r)) {
			VERBOSE("room %s has no zones, radiators or aircos, it is "
					"not controlled", r->id);
			continue;
		}
		add_topic(d, r->setpoint_command, r, on_room_setpoint_command, NULL, on_room_init, 0);
		add_topic(d, r->setpoint_state, r, on_room_setpoint_state, NULL, NULL, 1);
		add_topic(d, r->mode_command, r, on_room_mode_command, NULL, NULL, 0);
		add_topic(d, r->mode_state, r, on_room_mode_state, NULL, NULL, 1);
	}

	// openings, also of rooms that are not controlled: status page
	for (int i = 0; i < c->no_rooms; i++)
		for (int k = 0; k < c->rooms[i].no_openings; k++)
			add_topic(d, c->rooms[i].openings[k].topic, &c->rooms[i].openings[k],
					on_opening, NULL, NULL, 0);

	for (int i = 0; i < c->no_radiators; i++) {
		radiator_t *r = &c->radiators[i];
		if (r->type != RADIATOR_TRV) continue;
		add_topic(d, r->topic, r, on_radiator, NULL, NULL, 0);
		add_topic(d, r->availability_topic, r, NULL, on_radiator_availability, NULL, 0);
	}

	for (int p = 0; p < c->no_pumps; p++)
		for (int z = 0; z < c->pumps[p].no_zones; z++)
			add_topic(d, c->pumps[p].zones[z].flow_topic, &c->pumps[p].zones[z],
					on_zone_flow, NULL, NULL, 1);

	for (int i = 0; i < d->no_inverters; i++) {
		inverter_t *inv = &d->inverters[i];
		if (!inv->io.host) continue;
		// one wildcard subscription per inverter, the state topics
		// have one level more and don't match
		char *key;
		if (asprintf(&key, "domoctopus/%s/modbus/+", inv->name) == -1)
			FATAL("out of memory");
		add_topic(d, key, inv, NULL, on_modbus_command, NULL, 0);
	}

	// the HA controls of the battery inverter
	if (d->cfg.battery_control && d->battery) {
		add_topic(d, BC_MODE_STATE, NULL, on_battery_mode_state, NULL, NULL, 1);
		add_topic(d, BC_SETPOINT_STATE, NULL, on_battery_setpoint_state, NULL, NULL, 1);
		add_topic(d, BC_MODE_COMMAND, NULL, NULL, on_battery_mode_command, on_battery_init, 0);
	if (c->beamer) add_topic(d, "domoctopus/beamer/+/set", NULL, NULL, on_beamer_set, on_beamer_init, 0);
		add_topic(d, BC_SETPOINT_COMMAND, NULL, on_battery_setpoint_command, NULL, NULL, 0);
	}

	// the state of charge: discovery for Home Assistant on (re)connect
	if (d->cfg.soc_mode != SOC_MODE_OFF) {
		static char topic[256];
		snprintf(topic, sizeof(topic), "%s/state", d->cfg.soc_base);
		add_topic(d, topic, NULL, NULL, on_soc_state, on_soc_init, 0);
	}

	// the plausible transformer temperatures: discovery on (re)connect
	for (int i = 0; i < d->no_inverters; i++)
		if (d->inverters[i].trafo_topic)
		{
			add_topic(d, d->inverters[i].trafo_topic, &d->inverters[i], NULL,
					on_trafo_state, on_trafo_init, 0);
			for (int k = 0; k < CLUSTER_SLAVES; k++)
				if (d->inverters[i].trafo_slave_topic[k])
					add_topic(d, d->inverters[i].trafo_slave_topic[k], &d->inverters[i],
							NULL, on_trafo_state, NULL, 0);
		}

	// what command_from_db decided, next to the battery plan

	// the CAN bus of a Sunny Island cluster
	for (int i = 0; i < d->no_inverters; i++) {
		inverter_t *inv = &d->inverters[i];
		if (!inv->cluster_topic) continue;
		add_topic(d, inv->can_cmd_topic, inv, on_canbus, NULL, on_cluster_init, 0);
		add_topic(d, inv->can_ref_topic, inv, on_canbus, NULL, NULL, 0);
		for (int n = 0; n < CLUSTER_SLAVES; n++)
			add_topic(d, inv->can_temp_topic[n], inv, on_canbus, NULL, NULL, 0);
		add_topic(d, inv->can_text_topic, inv, on_canbus_text, NULL, NULL, 0);
	}

	// sensors, grouped by topic
	shashtbl_init_simple(&d->sensor_topics, 5, 1);
	for (int i = 0; i < c->no_sensors; i++) {
		sensor_t *s = &c->sensors[i];
		sensor_topic_t *st = shashtbl_search_elt_bykey(&d->sensor_topics, s->topic);
		if (!st) {
			if (!(st = calloc(1, sizeof(*st)))) FATAL("out of memory");
			st->elt.key = (char*)s->topic;
			shashtbl_add_elt(&d->sensor_topics, st);
		}
		if (!(st->sensors = realloc(st->sensors, (st->no_sensors + 1)*sizeof(*st->sensors))))
			FATAL("out of memory");
		st->sensors[st->no_sensors++] = s;
		// its availability (two sensors on one device: the first one)
		if (s->availability_topic && !shashtbl_search_elt_bykey(&d->topics, s->availability_topic))
			add_topic(d, s->availability_topic, s, NULL, on_sensor_availability, NULL, 0);
	}
}

static void setup_inverters(data_t *d) {
	config_t *c = &d->cfg;

	d->no_inverters = c->no_inverters;
	if (!(d->inverters = calloc(d->no_inverters ? d->no_inverters : 1, sizeof(*d->inverters))))
		FATAL("out of memory");

	for (int i = 0; i < c->no_inverters; i++) {
		inverter_config_t *ic = &c->inverters[i];
		inverter_t *inv = &d->inverters[i];

		inv->name = ic->name;
		inv->url = ic->url;
		inv->right = ic->right;
		inv->password = ic->password;
		if (!strcmp(ic->model, "sb40")) {
			inv->target = SBAV41;
			inv->io.model = &mb_model_sb40;
		} else if (!strcmp(ic->model, "si60")) {
			inv->target = SIXH13;
			inv->io.model = &mb_model_si60;
		} else {
			inv->target = SBVL40;
			inv->io.model = &mb_model_sb15;
		}
		if (asprintf((char**)&inv->data_topic, "domoctopus/%s/data", ic->name) == -1 ||
				asprintf((char**)&inv->status_topic, "domoctopus/%s/status", ic->name) == -1)
			FATAL("out of memory");
		pthread_mutex_init(&inv->mutex, NULL);
		pthread_mutex_init(&inv->trafo_mutex, NULL);
		trafo_init(&inv->trafo, &d->cfg.trafo);
		if (inv->target == SIXH13 && asprintf(&inv->trafo_topic, "domoctopus/%s/transformer",
					ic->name) == -1) FATAL("out of memory");
		for (int k = 0; k < CLUSTER_SLAVES; k++) {
			trafo_init(&inv->trafo_slave[k], &d->cfg.trafo);
			if (inv->target == SIXH13 && ic->canbus && asprintf(&inv->trafo_slave_topic[k],
						"domoctopus/%s/transformer_slave%d", ic->name, k + 1) == -1)
				FATAL("out of memory");
		}

		if (ic->canbus && (asprintf(&inv->can_cmd_topic, "%s/010", ic->canbus) == -1 ||
				asprintf(&inv->can_ref_topic, "%s/070", ic->canbus) == -1 ||
				asprintf(&inv->can_temp_topic[0], "%s/191", ic->canbus) == -1 ||
				asprintf(&inv->can_temp_topic[1], "%s/192", ic->canbus) == -1 ||
				asprintf(&inv->can_text_topic, "%s/%03x", ic->canbus, CANTEXT_ID) == -1 ||
				asprintf(&inv->cluster_topic, "domoctopus/%s/cluster", ic->name) == -1))
			FATAL("out of memory");

		pthread_mutex_init(&inv->io.mutex, NULL);
		pthread_cond_init(&inv->io.cond, NULL);
		inv->io.host = ic->modbus_host;
		inv->io.unit_id = ic->unit_id;
		for (int k = 0; k < d->cfg.netwatch_modbus_n; k++)
			if (d->cfg.netwatch && !strcmp(d->cfg.netwatch_modbus[k], ic->name)) inv->io.nw_ping = 1;
		inv->io.first = NULL;
		inv->io.last = &inv->io.first;
		inv->io.down_since = monotonic_s();

		inv->phases = ic->phases;
		inv->rated_power = ic->rated_power;
		inv->solar_limit = 1;
		inv->solar_written = -1;
		if (ic->mangrid && !strcmp(ic->mangrid, "solar")) {
			if (!(d->solar = realloc(d->solar, (d->no_solar + 1)*sizeof(*d->solar))))
				FATAL("out of memory");
			d->solar[d->no_solar++] = inv;
		}
		if (ic->mangrid && !strcmp(ic->mangrid, "battery")) d->battery = inv;
	}
}

static void *match_wildcard(void *e, void *topic) {
	topic_t *t = e;
	bool result;

	if (!strpbrk(t->elt.key, "+#")) return NULL;

	if (mosquitto_topic_matches_sub(t->elt.key, topic, &result) != MOSQ_ERR_SUCCESS)
		return NULL;

	return result ? t : NULL;
}

void on_message(struct mosquitto *m, void *arg, const struct mosquitto_message *msg) {
	data_t *d = arg;
	pthread_mutex_lock(&d->mutex);
	topic_t *t = shashtbl_search_elt_bykey(&d->topics, msg->topic);
	if (!t) t = shashtbl_iterator(&d->topics, match_wildcard, msg->topic);
	// a topic can have sensors too (or only sensors)
	sensor_topic_t *st = shashtbl_search_elt_bykey(&d->sensor_topics, msg->topic);
	if (!t && !st) {
		// happens with a retained message on a oneshot topic that
		// arrives right after we unsubscribed; returning without
		// unlocking would deadlock the whole daemon
		WARNING("message received on %s while not subscribed", msg->topic);
		pthread_mutex_unlock(&d->mutex);
		return;
	}
	if (t && t->raw_handler) {
		(*t->raw_handler)(d, msg, t->priv);
	} else if ((t && t->handler) || st) {
		json_error_t error;
		json_t *j = json_loadb(msg->payload, msg->payloadlen,
				JSON_DECODE_ANY|JSON_REJECT_DUPLICATES, &error);

		/* want to know what messages are received on a certain topic?
		 * - just subcribe with mosquitto_sub */

		if (j) {
			if (t && t->handler) (*t->handler)(d, j, msg->topic, t->priv);
			if (st) on_sensors(d, j, msg->topic, st->sensors, st->no_sensors);
			json_decref(j);
		} else WARNING("unable to parse JSON on line %d and column %d "
				"of topic %s: %s (%s)", error.line, error.column,
				msg->topic, error.text, error.source);

		if (t && t->oneshot) {
			shashtbl_del_elt_bykey(&d->topics, msg->topic);
			mosquitto_call(unsubscribe, d->m, NULL, msg->topic);
		}
	} else SUBVERBOSE(LOG_MQTT, "got message in topic %s, no handler yet", msg->topic);

	pthread_mutex_unlock(&d->mutex);
}

#if 0
void on_log(struct mosquitto *m, void *arg, int level, const char *string) {
	VERBOSE("mosquitto_log: %s", string);
}
#endif

void alive_timer_cb(EV_P_ ev_timer *t, int revents) {
	//VERBOSE("call timer callback");
	if (!keep_running) ev_break(loop, EVBREAK_ALL);
}

void warmtevraag_timer_cb(EV_P_ ev_timer *t, int revents) {
	//VERBOSE("call timer callback");
	data_t *d = t->data;
	pthread_mutex_lock(&d->mutex);
	warmtevraag(d);
	pthread_mutex_unlock(&d->mutex);
}

void periodic_cb(EV_P_ ev_periodic *p, int revents) {
	//VERBOSE("call timer callback");
	data_t *d = p->data;
	pthread_mutex_lock(&d->g.mutex);
	d->g.reason |= MANGRID_INTERVAL;
	pthread_cond_signal(&d->g.cond);
	pthread_mutex_unlock(&d->g.mutex);
}

void *subscribe_and_init(void *e, void *priv) {
	topic_t *t = e;
	data_t *d = priv;

	mosquitto_call(subscribe, d->m, NULL, t->elt.key, 1);
	if (t->init) (*t->init)(d, t->priv);

	return NULL;
}

/* topics with only sensors; subscribing twice is harmless */
void *subscribe_sensor_topic(void *e, void *priv) {
	sensor_topic_t *st = e;
	data_t *d = priv;

	if (!shashtbl_search_elt_bykey(&d->topics, st->elt.key))
		mosquitto_call(subscribe, d->m, NULL, st->elt.key, 1);

	return NULL;
}

void on_connect(struct mosquitto *m, void *priv, int rc) {
	data_t *d = priv;

	pthread_mutex_lock(&d->mutex);

	d->mqtt_connected = monotonic_s();
	shashtbl_iterator(&d->topics, subscribe_and_init, d);
	shashtbl_iterator(&d->sensor_topics, subscribe_sensor_topic, d);

	mq_publishj(m, "homeassistant/binary_sensor/warmtevraag/config",
			"{ s: s, s: s, s: s, s: s, s: s, s: s, s: O }",
			"name", "Warmtevraag",
			"state_topic", "domoctopus/warmtevraag/state",
			"availability_topic", "domoctopus/status",
			"unique_id", "warmtevraag",
			"payload_off", "false",
			"payload_on", "true",
			"device", d->device);

	mq_publishj(m, "homeassistant/sensor/modbus_ups_status/config",
			"{ s: s, s: s, s: s, s: s, s: O }",
			"name", "Modbus UPS status",
			"state_topic", "domoctopus/modbus_ups/status",
			"availability_topic", "domoctopus/status",
			"unique_id", "modbus_ups_status",
			"device", d->device);

	mq_publishj(m, "homeassistant/sensor/modbus_ups_connected/config",
			"{ s: s, s: s, s: s, s: s, s: O }",
			"name", "Modbus UPS connected",
			"state_topic", "domoctopus/modbus_ups/connected",
			"availability_topic", "domoctopus/status",
			"unique_id", "modbus_ups_connected",
			"device", d->device);

	mq_publishj(m, "homeassistant/sensor/arduino_status/config",
			"{ s: s, s: s, s: s, s: s, s: O }",
			"name", "Arduino status",
			"state_topic", "domoctopus/arduino/status",
			"availability_topic", "domoctopus/status",
			"unique_id", "arduino_status",
			"device", d->device);

	mq_publishj(m, "homeassistant/sensor/mysql_status/config",
			"{ s: s, s: s, s: s, s: s, s: O }",
			"name", "MySQL status",
			"state_topic", "domoctopus/mysql/status",
			"availability_topic", "domoctopus/status",
			"unique_id", "mysql_status",
			"device", d->device);

	mq_publishj(m, "homeassistant/sensor/p1_status/config",
			"{ s: s, s: s, s: s, s: s, s: O }",
			"name", "P1 status",
			"state_topic", "domoctopus/p1/status",
			"availability_topic", "domoctopus/status",
			"unique_id", "p1_status",
			"device", d->device);

	mq_publishj(m, "homeassistant/sensor/emeter_status/config",
			"{ s: s, s: s, s: s, s: s, s: O }",
			"name", "EMETER status",
			"state_topic", "domoctopus/emeter/status",
			"availability_topic", "domoctopus/status",
			"unique_id", "emeter_status",
			"device", d->device);

	for (int i = 0; i < d->no_inverters; i++) {
		inverter_t *inv = &d->inverters[i];
		char topic[128];
		snprintf(topic, sizeof(topic), "homeassistant/sensor/%s_status/config", inv->name);
		mq_publishj(m, topic, "{ s: s+, s: s, s: s, s: s+, s: O }",
				"name", inv->name, " status",
				"state_topic", inv->status_topic,
				"availability_topic", "domoctopus/status",
				"unique_id", inv->name, "_status",
				"device", d->device);
	}

	mq_publishf(m, "domoctopus/modbus_ups/status", "offline");

	mq_publishf(m, "domoctopus/modbus_ups/connected", "no");

	mq_publishf(m, "domoctopus/arduino/status", "offline");

	mq_publishf(m, "domoctopus/p1/status", "offline");

	mq_publishf(m, "domoctopus/emeter/status", "offline");

	for (int i = 0; i < d->no_inverters; i++)
		mq_publishf(m, d->inverters[i].status_topic, "offline");

	mq_publishf(m, "domoctopus/mysql/status", "disconnected");

	mq_publishj(m, "homeassistant/sensor/domoctopus_status/config",
			"{ s: s, s: s, s: s, s: O }",
			"name", "Domoctopus status",
			"state_topic", "domoctopus/status",
			"unique_id", "domoctopus_status",
			"device", d->device);

	mq_publishf(m, "domoctopus/status", "online");

	// the pumps and the zone valves (the state of their relays)
	for (int p = 0; p < d->cfg.no_pumps; p++) {
		pump_t *pump = &d->cfg.pumps[p];
		char topic[128];

		snprintf(topic, sizeof(topic), "homeassistant/binary_sensor/%s_pump/config", pump->id);
		mq_publishj(m, topic, "{ s: s, s: s, s: s, s: s+, s: O }",
				"name", pump->name,
				"availability_topic", "domoctopus/status",
				"state_topic", pump->relay.state_topic,
				"unique_id", "pomp_", pump->id,
				"device", d->device);

		for (int z = 0; z < pump->no_zones; z++) {
			zone_t *zone = &pump->zones[z];
			if (zone->disconnected) continue;
			snprintf(topic, sizeof(topic), "homeassistant/binary_sensor/afsluiter_%s/config",
					zone->room->id);
			mq_publishj(m, topic, "{ s: s+, s: s, s: s+, s: O }",
					"name", "Afsluiter ", zone->room->name,
					"state_topic", zone->relay.state_topic,
					"unique_id", "afsluiter_", zone->room->id,
					"device", d->device);
		}
	}

	/* signal to the main thread that the connection is established */
	pthread_cond_signal(&d->cond);
	pthread_mutex_unlock(&d->mutex);
}

/* consecutive read failures before the UPS modbus link is reopened,
 * was effectively 1 (the code had 4 commented out) */
#define MODBUS_MAX_READ_FAIL 1

void *modbus_thread(void *priv) {
	data_t *d = priv;
	int backoff = 1; // exponential backoff in seconds
	int read_fail = 0;
	modbus_t *m;
	uint16_t state[10] = { };

	verbose_set_thread_name("modbus");

	mq_publishj(d->m, "homeassistant/sensor/ups_power/config",
			"{ s: s, s: s, s: s, s: [ { s: s }, { s: s } ], "
			"s: s, s: s, s: s, s: s, s: s, s: O }",
			"name", "UPS power",
			"unique_id", "ups_power",
			"availability_mode", "all",
			"availability",
				"topic", "domoctopus/status",
				"topic", "domoctopus/modbus_ups/status",
			"state_topic", "home/nerdkamer/ups",
			"state_class", "measurement",
			"device_class", "power",
			"unit_of_measurement", "W",
			"value_template", "{{ value_json.power_wattage }}",
			"device", d->device);

	mq_publishj(d->m, "homeassistant/sensor/ups_energy/config",
			"{ s: s, s: s, s: s, s: s, s: s, s: s, s: s, s: O }",
			"name", "UPS energy",
			"unique_id", "ups_energy",
			"state_topic", "home/nerdkamer/ups",
			"state_class", "total_increasing",
			"device_class", "energy",
			"unit_of_measurement", "Wh",
			"value_template", "{{ value_json.power_total }}",
			"device", d->device);

	goto start;

	while (keep_running) {
		if (interruptible_sleep(1000*backoff)) break;
		if (backoff < 64) backoff <<= 1;
start:

		if (!(m = modbus_new_rtu(d->cfg.serial_ups, 9600, 'N', 8, 1))) {
			WARNING("modbus_new_rtu %d: %s, retry in %d seconds",
					errno, modbus_strerror(errno), backoff);
			continue;
		}

	        if (modbus_set_slave(m, 1)) {
			WARNING("modbus_set_slave %d: %s, retry in %d seconds",
					errno, modbus_strerror(errno), backoff);
			modbus_free(m);
			continue;
        	}

        	if (modbus_connect(m)) {
                	WARNING("modbus_connect %d: %s, retry in %d seconds",
					errno, modbus_strerror(errno), backoff);
			modbus_free(m);
			continue;
        	}

		VERBOSE("modbus connected %s", d->cfg.serial_ups);
		read_fail = 0;
		mq_publishf(d->m, "domoctopus/modbus_ups/connected", "yes");

		while (keep_running) {
			int ret = modbus_read_input_registers(m, 0, 10, state);

			if (ret < 0) {
				read_fail++;
				if (read_fail >= MODBUS_MAX_READ_FAIL) {
					WARNING("modbus_read_input_registers(): %s, "
							"attempting reconnect in %d seconds",
							modbus_strerror(errno), backoff);
					break;
				} else WARNING("modbus_read_input_registers(): %s, reconnect after "
						"%d more consecutive read failures",
						modbus_strerror(errno), MODBUS_MAX_READ_FAIL - read_fail);
			} else {
				mq_publishf(d->m, "domoctopus/modbus_ups/status", "online");

				backoff = 1;
				read_fail = 0;
				mq_publishf(d->m, "home/nerdkamer/ups",
						"{ \"power_voltage\": %.1f, "
						"\"power_amperage\": %0.3f, "
						"\"power_wattage\": %0.1f, "
						"\"power_total\": %d, "
						"\"power_frequency\": %.1f, "
						"\"power_factor\": %.2f }",
						state[0]*0.1, (state[1]+state[2]*65536)*0.001,
						(state[3]+state[4]*65536)*0.1,
						state[5]+state[6]*65536, state[7]*.1,
						state[8]*0.01);
			}
			if (interruptible_sleep(1000)) break;
		}

		mq_publishf(d->m, "domoctopus/modbus_ups/status", "offline");
		modbus_close(m);
		mq_publishf(d->m, "domoctopus/modbus_ups/connected", "no");
		modbus_free(m);
	}

	return NULL;
}

//void send_packet(int fd, unsigned char *smallbuffer, size_t len) {
void send_packet(arduino_t *a) {
        unsigned char buf[a->buffer_out_size+3];
        unsigned char delimiter = 0;
        assert(a->buffer_out_size < 251);

#if 0
	if (a->buffer_out_size == 0) SUBVERBOSE(LOG_ARDUINO, "arduino > RESET");
	else {
		char *title;

		if (a->buffer_out[0] == 0xAA) title = "arduino (E) >";
		else if (a->buffer_out[0] == 0x55) title = "arduino (O) >";
		else BUG("impossible value of the first byte of the buffer");

		if (a->buffer_out_size == 1) SUBVERBOSE(LOG_ARDUINO, "%s PING", title);
		else verbose_buffer(title, a->buffer_out + 1, a->buffer_out_size - 1);
	}
#endif

        memcpy(buf, a->buffer_out, a->buffer_out_size);

        //verbose_buffer("only_buffer", buf, len);

        uint16_t sum = fletcher16_calc(buf, a->buffer_out_size);
        memcpy(buf + a->buffer_out_size, &sum, sizeof(sum));

        //verbose_buffer("buffer with checksum", buf, len + 2);

        inplace_COBS_encode(buf, a->buffer_out_size + 2);

        //verbose_buffer("COBS encoded buffer", buf, len + 3);

        // a short write is handled by the retransmit on timeout
        if (write(a->fds->fd, buf, a->buffer_out_size + 3) != a->buffer_out_size + 3 ||
                        write(a->fds->fd, &delimiter, 1) != 1)
                WARNING("short write to arduino: %s", strerror(errno));
}

int open_serial_port(const char *port) {
        int fd;
        struct termios termios, ttest;

        if ((fd = open(port, O_RDWR|O_NOCTTY|O_EXCL)) == -1) {
                WARNING("opening %s: %s", port, strerror(errno));
		return -1;
	}

        if (tcgetattr(fd, &termios) == -1) {
                if (close(fd) == -1) WARNING("closing %s: %s", port, strerror(errno));
                WARNING("tcgetattr: %s", strerror(errno));
		return -1;
        }

        termios.c_cflag &= ~(PARENB|CSTOPB|CSIZE|HUPCL);
        termios.c_cflag |= CS8|CREAD|CLOCAL;
        termios.c_iflag &= ~(IXON|IXOFF|ICRNL);
        termios.c_iflag |= IGNBRK;
        //termios.c_lflag &= ~(ECHO|ECHOE|ECHOK|ECHONL|ICANON|IEXTEN|ISIG|NOFLSH|TOSTOP);
        termios.c_lflag &= ~(ECHO|ECHOE|ECHONL|ICANON|IEXTEN|ISIG|NOFLSH|TOSTOP);
        /* https://importgeek.wordpress.com/2013/11/05/linux-usb-serial-sending-0x0d-receiving-0x0a-issue/ */
        termios.c_iflag |= INPCK|ECHOKE;
        termios.c_lflag &= ~(INLCR|ICRNL);
        termios.c_oflag &= ~(ONLCR);

        termios.c_cc[VMIN] = 0;

        if (cfsetspeed(&termios, B115200) == -1) {
                if (close(fd) == -1) WARNING("closing %s: %s", port, strerror(errno));
                WARNING("cfsetospeed: %s", strerror(errno));
		return -1;
        }

        if (tcsetattr(fd, TCSAFLUSH, &termios) == -1) {
                if (close(fd) == -1) WARNING("closing %s: %s", port, strerror(errno));
                WARNING("tcsetattr: %s", strerror(errno));
		return -1;
        }

        /* to see if stuff got applied right */
        if (tcgetattr(fd, &ttest) == -1) {
                if (close(fd) == -1) WARNING("closing %s: %s", port, strerror(errno));
                WARNING("tcgetattr: %s", strerror(errno));
		return -1;
        }

        if ( ttest.c_iflag != termios.c_iflag ||
                        ttest.c_oflag != termios.c_oflag ||
                        ttest.c_cflag != termios.c_cflag ||
                        ttest.c_lflag != termios.c_lflag ||
                        memcmp(&ttest.c_cc, termios.c_cc, sizeof(ttest.c_cc))) {
                if (close(fd) == -1) WARNING("closing %s: %s", port, strerror(errno));
                WARNING("not all flags are set as asked");
		return -1;
        }

        return fd;
}

int arduino_in(arduino_t *a) {
	unsigned char in;
	ssize_t octets;

	octets = read(a->fds->fd, &in, 1);
	if (octets == -1) {
		WARNING("reading from arduino: %s", strerror(errno));
		return -1;
	} else if (octets == 0) {
		WARNING("EOF while reading from arduino");
		return -1;
	}

	assert(octets == 1);

	if (in == 0) {
		//VERBOSE("got packed of length %ld", buffer_in_size);
		if (a->buffer_in_size >= 3) {
			if (!inplace_COBS_decode(a->buffer_in, a->buffer_in_size--)) {
				if (fletcher16_check(a->buffer_in, a->buffer_in_size - 2)) {
					a->buffer_in_size -= 2;
					switch (a->expect) {
						case RESET:
							if (a->buffer_in_size == 0) {
								//VERBOSE("arduino < RESET");
								return 0;
							} else WARNING("expected RESET, didn't get it");
							break;
						case EVEN:
							if (a->buffer_in_size > 0 &&
									a->buffer_in[0] == 0xAA) {
								//if (a->buffer_in_size == 1)
								//	VERBOSE("arduino (E) < PONG");
								//else verbose_buffer("arduino (E) <", a->buffer_in + 1, a->buffer_in_size - 1);
								return 0;
							} else WARNING("expected EVEN, didn't get it");
							break;
						case ODD:
							if (a->buffer_in_size > 0 &&
									a->buffer_in[0] == 0x55) {
								//if (a->buffer_in_size == 1)
								//	VERBOSE("arduino (O) < PONG");
								//else verbose_buffer("arduino (O) <", a->buffer_in + 1, a->buffer_in_size - 1);
								return 0;
							} else WARNING("expected ODD, didn't get it");
							break;
						default:
							WARNING("impossible expect");
					}
				} else WARNING("checksum failed");
			} else WARNING("invalid COBS encoding encountered in packet");
		} else WARNING("packet received with raw length < 3, impossible");
		a->buffer_in_size = 0;
	} else {
		if (a->buffer_in_size == ARDUINO_MAX_IN_PACKET_SIZE) {
                        WARNING("packet too long");
                        a->buffer_in_size = 0;
                }
                a->buffer_in[a->buffer_in_size++] = in;
        }
	return 1; // we want more
}

void arduino_loop(data_t *d) {
	arduino_t *a = &d->a;
	struct timeval now;
	struct timespec timeout;
	int ret;
	arduino_command_t ping = {
		.buffer_out_size = 0
	};

	assert(a->expect == EVEN);

	// loop until error or shutdown
	while (keep_running) {
		arduino_command_t *c;

		pthread_mutex_lock(&a->mutex);

		goto start;

		do {
			gettimeofday(&now, NULL);
			timeout.tv_sec = now.tv_sec + 5;
			timeout.tv_nsec = now.tv_usec*1000;

			ret = pthread_cond_timedwait(&a->cond, &a->mutex, &timeout);

			if (!keep_running) {
				pthread_mutex_unlock(&a->mutex);
				return;
			}

			if (ret == ETIMEDOUT) {
				//VERBOSE("timeout occured, attempt to send PING");
				c = &ping;
				break;
			}
start:
			c = a->first;
			if (c) {
				a->first = c->next;
				if (c->next == NULL) a->last = &a->first;
			}
		} while (!c);

		assert(c);
		if (a->expect == EVEN) a->buffer_out[0] = 0xAA;
		else if (a->expect == ODD) a->buffer_out[0] = 0x55;
		else BUG("impossibru!");

		memcpy(a->buffer_out + 1, c->buffer_out, c->buffer_out_size);
		a->buffer_out_size = c->buffer_out_size + 1;

		pthread_mutex_unlock(&a->mutex);

		send_packet(a);
		a->buffer_in_size = 0;

		int retransmit = 0;
		do {

			ret = poll(a->fds, 1, 1000);
			if (ret == -1) {
				WARNING("error from poll: %s", strerror(errno));
				break;
			} else if (ret == 0) {
				if (retransmit < 2) {
					WARNING("timeout, resend command");
					retransmit++;

					send_packet(a);
					a->buffer_in_size = 0;
					ret = 1;
					continue;
				} else {
					WARNING("timeout, retransmit limit reached");
					ret = -1;
					break;
				}
			}

			if (!(a->fds->revents&POLLIN)) {
				WARNING("poll returned, but not with POLLIN..");
				break;
			}

			ret = arduino_in(a);
			if (ret == -1) break;
			else if (ret == 0) {
				if (c->callback) (*c->callback)(c);
				//VERBOSE("got reply!");
			}
		} while (ret == 1);

		if (c != &ping) free(c);

		if (ret == -1) break;

		if (a->expect == EVEN) a->expect = ODD;
		else if (a->expect == ODD) a->expect = EVEN;
		else BUG("impossibru!");

	}
}

typedef struct stmt_s {
	shashtbl_elt_t elt;
	MYSQL_STMT *stmt;
	unsigned int field_count;
	char *key;			/* a copy of the query: the key of the cache */
} stmt_t;

/* the cache of prepared statements: queries with their values in the text
 * (ned, zonneplan) are each a statement of their own, so at this many it
 * is emptied (the server allows max_prepared_stmt_count, 16382) */
#define STMT_CACHE_MAX	512

/* the connection is gone (not an error of the query): reconnect */
static int mysql_lost(unsigned int err) {
	return err == CR_SERVER_GONE_ERROR || err == CR_SERVER_LOST || err == CR_CONNECTION_ERROR ||
		err == CR_CONN_HOST_ERROR || err == CR_SERVER_LOST_EXTENDED;
}

/* fail the requests in the queue (the connection is gone), with m->mutex */
static void mysql_fail_queue(mysql_t *m) {
	while (m->first) {
		mysql_command_t *c = m->first;
		m->first = c->next;
		pthread_mutex_lock(&c->mutex);
		c->ret = -1;
		c->done = 1;
		pthread_cond_signal(&c->cond);
		pthread_mutex_unlock(&c->mutex);
	}
	m->last = &m->first;
}

void mysql_loop(data_t *d) {
	mysql_t *m = &d->sql;
	struct timeval now;
        struct timespec timeout;
	mysql_command_t *c;
	int ret, lost = 0;

	pthread_mutex_lock(&m->mutex);

	// m->stop is checked with the mutex held, right before waiting,
	// so the wakeup of stop_mysql() can't get lost
	while (!m->stop) {
		int requests = 0;

		// at shutdown, the requests that are left are failed by
		// mysql_thread()
		while (m->first && !m->stop) {
			c = m->first;
			pthread_mutex_unlock(&m->mutex);
			//VERBOSE("do request: %s", c->query);
			stmt_t *stmt = shashtbl_search_elt_bykey(&m->stmts, c->query);
			if (!stmt) {
				char *key;
				SUBVERBOSE(LOG_DATABASE, "stmt not found, make new: %s", c->query);
				if (++m->nstmts > STMT_CACHE_MAX) {
					SUBVERBOSE(LOG_DATABASE, "%d prepared statements: the cache emptied", m->nstmts - 1);
					shashtbl_empty(&m->stmts);
					m->nstmts = 1;
				}
				// the key must be a copy: the caller's query may be a
				// buffer that is gone (or holds another query) later
				if (!(key = strdup(c->query))) FATAL("out of memory");
				stmt = shashtbl_alloc_and_add_elt(&m->stmts, key);
				stmt->key = key;
				stmt->stmt = NULL;

				if (!(stmt->stmt = mysql_stmt_init(m->mysql))) {
					WARNING("mysql_stmt_init(): %s", mysql_error(d->sql.mysql));
					// don't keep a cache entry without statement
					shashtbl_del_elt(&m->stmts, stmt);	/* freed by free_stmt */
					m->nstmts--;
					stmt = NULL;
					goto end;
				}

				if (mysql_stmt_prepare(stmt->stmt, c->query, strlen(c->query))) {
					WARNING("mysql_stmt_prepare(\"%s\"): %s", c->query, mysql_stmt_error(stmt->stmt));
					lost = mysql_lost(mysql_stmt_errno(stmt->stmt));
					// remove it, otherwise every later request with this
					// query would execute an unprepared statement
					shashtbl_del_elt(&m->stmts, stmt);	/* freed by free_stmt */
					m->nstmts--;
					stmt = NULL;
					goto end;
				}

				stmt->field_count = mysql_stmt_field_count(stmt->stmt);
				//VERBOSE("field count of \"%s\" is %d", c->query, stmt->field_count);
			} else {
				//VERBOSE("stmt found");
			}

			if (mysql_stmt_bind_param(stmt->stmt, c->bind_param)) {
				WARNING("mysql_stmt_bind_param: %s", mysql_stmt_error(stmt->stmt));
				goto end;
			}

			if (mysql_stmt_execute(stmt->stmt)) {
				WARNING("mysql_stmt_execute(\"%s\"): ERR%u: %s (prepared with %u columns)", c->query,
						mysql_stmt_errno(stmt->stmt), mysql_stmt_error(stmt->stmt), stmt->field_count);
				lost = mysql_lost(mysql_stmt_errno(stmt->stmt));
				// prepared again next time (a statement the server
				// changed since, or a stale one)
				shashtbl_del_elt(&m->stmts, stmt);	/* freed by free_stmt */
				m->nstmts--;
				stmt = NULL;
				goto end;
			}

			if (c->bind_result) {
				if (stmt->field_count == 0) BUG("query with bind_result returns no fields: %s", c->query);

				if (mysql_stmt_bind_result(stmt->stmt, c->bind_result)) {
					WARNING("mysql_stmt_bind_result: %s", mysql_stmt_error(stmt->stmt));
					goto end;
				}

				if (c->row) {
					while ((c->ret = mysql_stmt_fetch(stmt->stmt)) == 0)
						(*c->row)(c->row_priv);
					if (c->ret != MYSQL_NO_DATA) {
						WARNING("fetching rows of \"%s\": %s", c->query,
								c->ret == MYSQL_DATA_TRUNCATED ? "data truncated" :
								mysql_stmt_error(stmt->stmt));
						c->ret = -1;
						goto end;
					}
					c->ret = 0;
					goto end;
				}

				c->ret = mysql_stmt_fetch(stmt->stmt);
				if (c->ret == 1) {
					WARNING("error fetching row: %s", mysql_stmt_error(stmt->stmt));
					goto end;
				} else if (c->ret == MYSQL_DATA_TRUNCATED) {
					WARNING("data truncation occured");
					goto end;
				} else if (c->ret == MYSQL_NO_DATA) {
					SUBVERBOSE(LOG_DATABASE, "query \"%s\" returned no data", c->query);
				} else {
					//VERBOSE("got data, check that there is no more data");
					if (mysql_stmt_fetch(stmt->stmt) != MYSQL_NO_DATA) {
						WARNING("weird, too much data returned");
						c->ret = -1;
						goto end;
					}
				}
				c->ret = 0; // no error

			} else {
				if (stmt->field_count != 0) BUG("query without bind_result returns fields: %s", c->query);
				c->ret = mysql_stmt_insert_id(stmt->stmt);
				// FIXME: should return affected rows in case of UPDATE
                                //VERBOSE("query does not return data, return last insert id %d", c->ret);
			}



end:
			// don't leave unread rows behind, they cause
			// 'commands out of sync' on the next execute
			if (stmt && stmt->field_count) mysql_stmt_free_result(stmt->stmt);
			requests++;
			pthread_mutex_lock(&m->mutex);
			m->first = c->next;
			pthread_mutex_lock(&c->mutex);
			c->done = 1;
			pthread_cond_signal(&c->cond);
			pthread_mutex_unlock(&c->mutex);
			if (lost) {
				// before: every request in the queue failed on the
				// dead connection, and the reconnect only came when
				// the queue was empty: with the meters inserting all
				// the time, never (5 minutes of "Server has gone
				// away", then a lookup that failed was fatal)
				WARNING("the connection to the database is lost, reconnecting");
				m->down = 1;
				mysql_fail_queue(m);
				pthread_mutex_unlock(&m->mutex);
				return;
			}
		}
		m->last = &m->first;

		pthread_mutex_unlock(&m->mutex);

		if (requests == 0 && keep_running) {
			ret = mysql_ping(m->mysql);

			// this should not happen
			if (ret ==  CR_COMMANDS_OUT_OF_SYNC)
				BUG("mysql_ping:ERR%u:%s", mysql_errno(m->mysql), mysql_error(m->mysql));
			else if (ret != 0) {
				// we deal with other errors by trying to reconnect
				WARNING("mysql_ping:ERR%u:%s", mysql_errno(m->mysql), mysql_error(m->mysql));
				pthread_mutex_lock(&m->mutex);
				m->down = 1;
				mysql_fail_queue(m);
				pthread_mutex_unlock(&m->mutex);
				// loop to reconnect without calling close!
				return;
			}

			// ping went OK
		}

		pthread_mutex_lock(&m->mutex);

		// if there are more database request, handle them
		// otherwise, wait for a signal
		if (m->first || m->stop) continue;

		gettimeofday(&now, NULL);
		timeout.tv_sec = now.tv_sec + 5;
		timeout.tv_nsec = now.tv_usec*1000;

		while (pthread_cond_timedwait(&m->cond, &m->mutex, &timeout) == EINTR);
	}

	// mysql_thread() takes the mutex again, returning with it locked
	// was a deadlock at every shutdown
	pthread_mutex_unlock(&m->mutex);
}

/* called by main() at shutdown, after keep_running = 0 */
static void stop_mysql(data_t *d) {
	pthread_mutex_lock(&d->sql.mutex);
	d->sql.stop = 1;
	pthread_cond_broadcast(&d->sql.cond);
	pthread_mutex_unlock(&d->sql.mutex);
}

void free_stmt(void *s) {
	if (((stmt_t*)s)->stmt && mysql_stmt_close(((stmt_t*)s)->stmt))
		SUBVERBOSE(LOG_DATABASE, "mysql_statement_close: error (the connection is gone)");

	free(((stmt_t*)s)->key);
	free(s);
}

/* stop domoctopus: the database can't be used as it is; the message says
 * what to do (to stderr and the log, as WARNING does, then exit) */
static void schema_bail(data_t *d, const char *account, const char *pending, const char *what,
		const char *stmt, unsigned int err, const char *error) {
	char user[128] = "", host[128] = "%";
	const char *at = strrchr(account, '@');

	snprintf(user, sizeof(user), "%.*s", at ? (int)(at - account) : (int)strlen(account), account);
	if (at) snprintf(host, sizeof(host), "%s", at + 1);
	WHINE("fatal:database: the tables and views of domoctopus need an update (%s)", pending);
	WHINE("fatal:database: %s: %.200s", what, stmt);
	WHINE("fatal:database: ERR%u: %s", err, error);
	if (schema_denied(err)) {
		WHINE("fatal:database: '%s'@'%s' may not do that (it needs %s); give it the rights for "
				"the update once, as an administrator of the database:", user, host, schema_rights(stmt));
		WHINE("fatal:database:     GRANT %s ON `%s`.* TO '%s'@'%s';", SCHEMA_GRANT, d->cfg.db_name, user, host);
		WHINE("fatal:database: and start domoctopus again; afterwards it only needs %s "
				"(until a next update of the tables)", SCHEMA_RUN);
		WHINE("fatal:database: (or apply the .sql files yourself and set \"migrate\": false "
				"in \"database\" of the configuration)");
	} else WHINE("fatal:database: fix the database (or the file), then start domoctopus again");
	exit(2);
}

/* apply the schema files (schema.h) that changed since they were applied,
 * on a connection of its own: an ALTER may take longer than the timeouts
 * of the queries; it stops domoctopus when that fails */
static void schema_migrate(data_t *d) {
	MYSQL *c = mysql_init(NULL);
	unsigned int connect_timeout = 10, rw_timeout = 3600;
	char account[256] = "?", pending[512] = "", hash[17], **st;
	char done[schema_nfiles][17];
	int have_table = 1, todo = 0;
	MYSQL_RES *res;
	MYSQL_ROW row;

	if (!c) FATAL("insufficient memory for a mysql struct");
	mysql_options(c, MYSQL_OPT_CONNECT_TIMEOUT, &connect_timeout);
	mysql_options(c, MYSQL_OPT_READ_TIMEOUT, &rw_timeout);
	mysql_options(c, MYSQL_OPT_WRITE_TIMEOUT, &rw_timeout);
	if (!mysql_real_connect(c, d->cfg.db_host, d->cfg.db_user, d->cfg.db_password, d->cfg.db_name,
				d->cfg.db_port, NULL, 0)) {
		WARNING("database: the schema not checked, connecting failed: ERR%u:%s", mysql_errno(c), mysql_error(c));
		mysql_close(c);
		return;
	}
	if (!mysql_query(c, "SELECT CURRENT_USER()") && (res = mysql_store_result(c))) {
		if ((row = mysql_fetch_row(res)) && row[0]) snprintf(account, sizeof(account), "%s", row[0]);
		mysql_free_result(res);
	}
	memset(done, 0, sizeof(done));
	if (mysql_query(c, "SELECT sch_file, sch_hash FROM domoctopus_schema")) {
		if (mysql_errno(c) != 1146)	/* ER_NO_SUCH_TABLE: none applied yet */
			schema_bail(d, account, "domoctopus_schema", "reading", "SELECT sch_file, sch_hash FROM "
					"domoctopus_schema", mysql_errno(c), mysql_error(c));
		have_table = 0;
	} else if ((res = mysql_store_result(c))) {
		while ((row = mysql_fetch_row(res))) for (int i = 0; i < schema_nfiles; i++)
			if (row[0] && row[1] && !strcmp(row[0], schema_files[i].name))
				snprintf(done[i], sizeof(done[i]), "%s", row[1]);
		mysql_free_result(res);
	}
	for (int i = 0; i < schema_nfiles; i++) if (strcmp(done[i], schema_hash_hex(schema_files[i].sql, hash))) {
		snprintf(pending + strlen(pending), sizeof(pending) - strlen(pending), "%s%s",
				todo++ ? ", " : "", schema_files[i].name);
	}
	if (!todo) {
		VERBOSE("database: the tables and views are up to date (%d files)", schema_nfiles);
		mysql_close(c);
		return;
	}
	VERBOSE("database: applying %s as %s", pending, account);
	if (!have_table) {
		const char *create = "CREATE TABLE IF NOT EXISTS domoctopus_schema ( "
			"sch_file VARCHAR(64) NOT NULL PRIMARY KEY, "	/* the .sql file */
			"sch_hash CHAR(16) NOT NULL, "			/* FNV-1a of it as applied */
			"sch_applied BIGINT NOT NULL )";		/* unix time */
		if (mysql_query(c, create)) schema_bail(d, account, pending, "domoctopus_schema",
				create, mysql_errno(c), mysql_error(c));
	}
	for (int i = 0; i < schema_nfiles; i++) {
		char q[256];
		int n;

		if (!strcmp(done[i], schema_hash_hex(schema_files[i].sql, hash))) continue;
		n = schema_split(schema_files[i].sql, &st);
		for (int k = 0; k < n; k++) if (mysql_query(c, st[k]))
			schema_bail(d, account, pending, schema_files[i].name, st[k], mysql_errno(c), mysql_error(c));
		schema_free(st, n);
		snprintf(q, sizeof(q), "REPLACE INTO domoctopus_schema ( sch_file, sch_hash, sch_applied ) "
				"VALUES ( '%s', '%s', UNIX_TIMESTAMP() )", schema_files[i].name, hash);
		if (mysql_query(c, q)) schema_bail(d, account, pending, "domoctopus_schema", q,
				mysql_errno(c), mysql_error(c));
		VERBOSE("database: %s applied (%d statements)", schema_files[i].name, n);
	}
	mysql_close(c);
}

void *mysql_thread(void *priv) {
	data_t *d = priv;
	int backoff = 1, migrated = !d->cfg.db_migrate;

	verbose_set_thread_name("mysql");

	mysql_t *m = &d->sql;

	shashtbl_init_default(&m->stmts, 8, 1, sizeof(stmt_t), free_stmt);

	while (!(m->mysql = mysql_init(NULL))) {
		WARNING("insufficiant memomry while allocating mysql struct");
		if (interruptible_sleep(1000*backoff)) break;
		if (backoff < 64) backoff <<= 1;
	}

	// a database that doesn't answer may not block us (or a
	// shutdown) for minutes; the queries are small
	if (m->mysql) {
		unsigned int connect_timeout = 5, rw_timeout = 10;
		mysql_options(m->mysql, MYSQL_OPT_CONNECT_TIMEOUT, &connect_timeout);
		mysql_options(m->mysql, MYSQL_OPT_READ_TIMEOUT, &rw_timeout);
		mysql_options(m->mysql, MYSQL_OPT_WRITE_TIMEOUT, &rw_timeout);
	}

	while (keep_running) {
		backoff = 1;

		while (!mysql_real_connect(m->mysql, d->cfg.db_host, d->cfg.db_user,
					d->cfg.db_password, d->cfg.db_name, d->cfg.db_port, NULL, 0)) {
			WARNING("mysql_real_connect:ERR%u:%s", mysql_errno(m->mysql), mysql_error(m->mysql));
			if (interruptible_sleep(1000*backoff)) break;
			if (backoff < 64) backoff <<= 1;
		}

		if (!keep_running) break;

		VERBOSE("connected as %s to database %s", d->cfg.db_user, d->cfg.db_name);
		pthread_mutex_lock(&m->mutex);
		m->down = 0;
		pthread_mutex_unlock(&m->mutex);

		// once, before the queries of the others are served
		if (!migrated) {
			schema_migrate(d);
			migrated = 1;
		}

		mq_publishf(d->m, "domoctopus/mysql/status", "connected");
		VERBOSE("published connected");

		mysql_loop(d);
		VERBOSE("exiting mysql_loop");

		// prepared statements don't survive a reconnect, without
		// this every query fails after the first lost connection
		shashtbl_empty(&m->stmts);
		m->nstmts = 0;

		mq_publishf(d->m, "domoctopus/mysql/status", "disconnected");
	}

	// let do_mysql_query() fail from now on and release the threads
	// that are still waiting for an answer, otherwise they (and
	// therefore pthread_join() in main) would wait forever
	pthread_mutex_lock(&m->mutex);
	m->stopped = 1;
	while (m->first) {
		mysql_command_t *c = m->first;
		m->first = c->next;
		pthread_mutex_lock(&c->mutex);
		c->ret = -1;
		c->done = 1;
		pthread_cond_signal(&c->cond);
		pthread_mutex_unlock(&c->mutex);
	}
	m->last = &m->first;
	pthread_mutex_unlock(&m->mutex);

	shashtbl_free(&m->stmts);

	if (m->mysql) mysql_close(m->mysql);

	return NULL;
}

void *arduino_thread(void *priv) {
	data_t *d = priv;
	arduino_t *a = &d->a;
	int backoff = 1; // exponential backoff in seconds

	verbose_set_thread_name("arduino");

	mq_publishj(d->m, "homeassistant/light/lichtvandevisjes/config",
			"{ s: s, s: s, s: s, s: [ { s: s }, { s: s } ], "
			"s: s, s: s, s: i, s: i, s: O }",
			"name", "Licht van de visjes",
			"unique_id", "lichtvandevisjes",
			"availability_mode", "all",
			"availability",
				"topic", "domoctopus/status",
				"topic", "domoctopus/arduino/status",
			"state_topic", "domoctopus/arduino/lichtvandevisjes/state",
			"command_topic", "domoctopus/arduino/lichtvandevisjes/command",
			"payload_on", 1,
			"payload_off", 0,
			"device", d->device);

	mq_publishj(d->m, "homeassistant/light/ledstrip/config",
			"{ s: s, s: s, s: s, s: [ { s: s }, { s: s } ], "
			"s: s, s: s, s: s, s: b, s: b, s: [ s ], s: O }",
			"name", "LED-strip Salon",
			"unique_id", "ledstrip",
			"availability_mode", "all",
			"availability",
				"topic", "domoctopus/status",
				"topic", "domoctopus/arduino/status",
			"state_topic", "domoctopus/arduino/ledstrip/rgb_state",
			"command_topic", "domoctopus/arduino/ledstrip/rgb_command",
			"schema", "json",
			"color_mode", 1,
			"brightness", 1,
			"supported_color_modes", "rgb",
			"device", d->device);

	mq_publishj(d->m, "homeassistant/lock/geldla/config",
			"{ s: s, s: s, s: s, s: [ { s: s }, { s: s } ], "
			"s: s, s: s, s: i, s: i, s: i, s: i, s: O }",
			"name", "Geldla",
			"unique_id", "geldla",
			"availability_mode", "all",
			"availability",
				"topic", "domoctopus/status",
				"topic", "domoctopus/arduino/status",
			"state_topic", "domoctopus/arduino/geldla/state",
			"command_topic", "domoctopus/arduino/geldla/command",
			"payload_lock", 0,
			"payload_unlock", 1,
			"state_locked", 0,
			"state_unlocked", 1,
			"device", d->device);

	goto start;

	while (keep_running) {
		if (interruptible_sleep(1000*backoff)) break;
		if (backoff < 64) backoff <<= 1;
start:

		if ((d->a.fds->fd = open_serial_port(d->cfg.serial_arduino)) == -1)
			continue;

		// synchonise communication (EVEN/ODD) by sending RESET ('empty' packet)
		// after a RESET, the arduino expects an EVEN packet and disregards ODD packets
		// packets are delimited by 0x00 (zero byte), the contents of the packet
		// are encoded with COBS after a checksum of 2 bytes is added (fletcher16)

		a->buffer_out_size = 0;
		send_packet(a);
		a->buffer_in_size = 0;
		a->expect = RESET;

		int ret;
		int retransmit = 0;
		do {
			ret = poll(a->fds, 1, 1000);
			if (ret == -1) {
				WARNING("error from poll: %s", strerror(errno));
				break;
			} else if (ret == 0) {
				if (retransmit < 2) {
					WARNING("timeout, resend RESET");
					retransmit++;
					send_packet(a);
					a->buffer_in_size = 0;
					ret = 1;
					continue;
				} else {
					WARNING("timeout, retransmit limit reached");
					break;
				}
			}

			if (!(a->fds->revents&POLLIN)) {
				WARNING("poll returned, but not with POLLIN..");
				break;
			}

			ret = arduino_in(a);
			if (ret == -1) break;
			else if (ret == 0) {
				mq_publishf(d->m, "domoctopus/arduino/status", "online");
				backoff = 1;
				a->expect = EVEN; // we send and expect EVEN after succesful RESET
				arduino_loop(d);
				mq_publishf(d->m, "domoctopus/arduino/status", "offline");
				WARNING("command loop exited, resend RESET");
				a->expect = RESET;
				a->buffer_out_size = 0;
				send_packet(a);
				ret = 1;
				continue;
			}
		} while (ret == 1 && keep_running);

		if (close(a->fds->fd) == -1) WARNING("error closing %s", data.cfg.serial_arduino);

	}


	return NULL;
}

#define MAX_SIZE        65536

typedef struct parse_s {
        char *title, *search, *value, *better_value, after, before;
        int search_len, value_len, better_value_len, removedot;
	int optional; /* field may be absent (L2 and L3 on a 1-phase meter) */
	size_t offset;
	int (*parse)(void*, const char*, size_t);
} parse_t;

parse_t parse[] = {
        {
                .title = "elec_id",
                .search = "0-0:96.1.1",
		.after = ')',
		.before = '(',
		.parse = p1_parse_id,
		.offset = offsetof(p1_data_t, elec_id)
        }, {
                .title = "elec_timestamp",
                .search = "0-0:1.0.0",
		.after = ')',
		.before = '(',
		.parse = p1_parse_time,
		.offset = offsetof(p1_data_t, elec_time)
        }, {
                .title = "elec_in_1",
                .search = "1-0:1.8.1",
		.after = '*',
		.before = '(',
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, energy_in_1)
        }, {
                .title = "elec_in_2",
                .search = "1-0:1.8.2",
		.after = '*',
		.before = '(',
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, energy_in_2)
        }, {
                .title = "elec_out_1",
                .search = "1-0:2.8.1",
		.after = '*',
		.before = '(',
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, energy_out_1)
        }, {
                .title = "elec_out_2",
                .search = "1-0:2.8.2",
		.after = '*',
		.before = '(',
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, energy_out_2)
        }, {
                .title = "elec_tariff",
                .search = "0-0:96.14.0",
		.after = ')',
		.before = '('
        }, {
                .title = "elec_power_in",
                .search = "1-0:1.7.0",
		.after = '*',
		.before = '(',
		.removedot = 1,
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, power_in)
        }, {
                .title = "elec_power_out",
                .search = "1-0:2.7.0",
		.after = '*',
		.before = '(',
		.removedot = 1,
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, power_out)
        }, {
                .title = "elec_power_fails",
                .search = "0-0:96.7.21",
		.after = ')',
		.before = '('
        }, {
                .title = "elec_long_power_fails",
                .search = "0-0:96.7.9",
		.after = ')',
		.before = '('
        }, {
                .title = "elec_current_l1",
                .search = "1-0:31.7.0",
		.after = '*',
		.before = '(',
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, current_l1)
        }, {
                .title = "elec_voltage_l1",
                .search = "1-0:32.7.0",
		.after = '*',
		.before = '(',
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, voltage_l1)
        }, {
                .title = "elec_power_in_l1",
                .search = "1-0:21.7.0",
		.after = '*',
		.before = '(',
		.removedot = 1,
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, power_in_l1)
        }, {
                .title = "elec_power_out_l1",
                .search = "1-0:22.7.0",
		.after = '*',
		.before = '(',
		.removedot = 1,
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, power_out_l1)
        }, {
                .title = "elec_current_l2",
		.optional = 1,
                .search = "1-0:51.7.0",
		.after = '*',
		.before = '(',
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, current_l2)
        }, {
                .title = "elec_voltage_l2",
		.optional = 1,
                .search = "1-0:52.7.0",
		.after = '*',
		.before = '(',
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, voltage_l2)
        }, {
                .title = "elec_power_in_l2",
		.optional = 1,
                .search = "1-0:41.7.0",
		.after = '*',
		.before = '(',
		.removedot = 1,
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, power_in_l2)
        }, {
                .title = "elec_power_out_l2",
		.optional = 1,
                .search = "1-0:42.7.0",
		.after = '*',
		.before = '(',
		.removedot = 1,
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, power_out_l2)
        }, {
                .title = "elec_current_l3",
		.optional = 1,
                .search = "1-0:71.7.0",
		.after = '*',
		.before = '(',
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, current_l3)
        }, {
                .title = "elec_voltage_l3",
		.optional = 1,
                .search = "1-0:72.7.0",
		.after = '*',
		.before = '(',
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, voltage_l3)
        }, {
                .title = "elec_power_in_l3",
		.optional = 1,
                .search = "1-0:61.7.0",
		.after = '*',
		.before = '(',
		.removedot = 1,
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, power_in_l3)
        }, {
                .title = "elec_power_out_l3",
		.optional = 1,
                .search = "1-0:62.7.0",
		.after = '*',
		.before = '(',
		.removedot = 1,
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, power_out_l3)
        }, {
                .title = "gas_id",
                .search = "0-1:96.1.0",
		.after = ')',
		.before = '(',
		.parse = p1_parse_id,
		.offset = offsetof(p1_data_t, gas_id)
        }, {
                .title = "gas_time",
                .search = "0-1:24.2.1",
		.after = ')',
		.before = '(',
		.parse = p1_parse_time,
		.offset = offsetof(p1_data_t, gas_time)
        }, {
                .title = "gas",
                .search = "0-1:24.2.1",
		.after = '*',
		.before = '(',
		.parse = p1_parse_num,
		.offset = offsetof(p1_data_t, gas)
        }
};

/* was field with this title present in the last telegram? */
static int p1_present(const char *title) {
	for (int i = 0; i < ARRAY_SIZE(parse); i++)
		if (!strcmp(parse[i].title, title)) return parse[i].value != NULL;

	BUG("unknown P1 field %s", title);
}

parse_t *get_info(const char *search) {
        for (int i = 0; i < sizeof(parse)/sizeof(*parse); i++) {
                if (!strncmp(search, parse[i].search, parse[i].search_len)) return &parse[i];
        }
        return NULL;
}

int open_serial_canon(const char *dev) {
        struct termios serial_port_settings;
        int fd;

        if ((fd = open(dev, O_RDONLY)) == -1) {
                WARNING("open %s: %s", dev, strerror(errno));
		return -1;
	}

	struct serial_struct serinfo;

	// only for the closing_wait check: not every tty has it (a pty)
	if (ioctl(fd, TIOCGSERIAL, &serinfo) < 0)
		VERBOSE("cannot get serial info from %s: %s", dev, strerror(errno));
	else if (serinfo.closing_wait > 50) WARNING("closing_wait=%.2fs on %s, this wastes time on shutdown", serinfo.closing_wait/100., dev);

        if (tcgetattr(fd, &serial_port_settings) == -1) {
                WARNING("tcgetattr %s: %s", dev, strerror(errno));
		goto fail;
	}

        serial_port_settings.c_iflag &= ~(INLCR|ICRNL|IGNCR);
        serial_port_settings.c_cflag |= CRTSCTS;
        serial_port_settings.c_lflag |= ICANON;

        if (cfsetispeed(&serial_port_settings, B115200) == -1) {
                WARNING("cfsetispeed to B115200: %s", strerror(errno));
		goto fail;
	}

        if (tcsetattr(fd, TCSAFLUSH, &serial_port_settings) == -1) {
                WARNING("tcsetattr %s: %s", dev, strerror(errno));
		goto fail;
	}

        return fd;

fail:
	// was leaked on every reconnect attempt
	if (close(fd) == -1) WARNING("closing %s: %s", dev, strerror(errno));
	return -1;
}

#define EMETER_GROUP	"239.12.255.254"
#define EMETER_PORT	9522
#define EMETER_REJOIN_S 60	/* s, join the group again (snooping switches without a querier) */

static int store_number32(obis_info_t *i, void *arg) {
        obis_data_t *n = (void*)&data.e + i->offset;
        n->number = (*(uint32_t*)arg)*i->factor;

	return 0;
}

static int store_number64(obis_info_t *i, void *arg) {
        obis_data_t *n = (void*)&data.e + i->offset;
        n->number = (*(uint64_t*)arg)*i->factor;

	return 0;
}

static int store_version(obis_info_t *i, void *arg) {
        obis_data_t *vp = (void*)&data.e + i->offset;
        version_t *v = &vp->version;
        uint32_t *data = arg;

        v->major = (*data)>>24;
        v->minor = ((*data)>>16)&0xff;
        v->build = ((*data)>>8)&0xff;
        v->revision = (*data)&0xff;

        if (v->revision != 'S' && v->revision != 'A' && v->revision != 'B' &&
                        v->revision != 'R' && v->revision != 'E' && v->revision != 'N') {
                WARNING("unknown revision ASCII code %d, "
                                "revision must be S, A, B,R, E, or N", v->revision);
		return -1;
	}

	return 0;
}

int print_number(int (*print)(void*, const char*, ...), void *priv, struct obis_info_s *i) {
        obis_data_t *d = (void*)&data.e + i->offset;

        return print(priv, i->priv, d->number);
}

int print_version(int (*print)(void*, const char*, ...), void *priv, struct obis_info_s *i) {
        obis_data_t *d = (void*)&data.e + i->offset;
        version_t *v = &d->version;


        return print(priv, "\"%d.%d.%d.%c\"",
                        v->major, v->minor, v->build, v->revision);
}

int parse_packet(obis_info_t *i, unsigned char *in, uint16_t length) {
        unsigned char buf[i->info->size];

        if (length < i->info->size) {
                WARNING("packet too short for expected obis data");
		return length;
	}

        (*i->info->read)(buf, in);

        if ((*i->info->store)(i, buf) == -1) return length;

        obis_data_t *d = (void*)&data.e + i->offset;

        d->valid = 1;

        return i->info->size;
}

obis_rsp_info_t rsp_info_number32 = { 4, read_uint32, store_number32, print_number };

obis_rsp_info_t rsp_info_number64 = { 8, read_uint64, store_number64, print_number };

obis_rsp_info_t rsp_info_version = { 4, read_uint32, store_version, print_version };

typedef struct bufout_s {
        char *buf;
        int length, size;
} bufout_t;

static int bprint(void *priv, const char *fmt, ...) {
        bufout_t *b = priv;
        va_list ap;
        va_start(ap, fmt);

        int ret = vsnprintf(b->buf + b->length, b->size - b->length, fmt, ap);

        va_end(ap);

        if (ret == -1) {
		WARNING("error printing to buffer: %s", strerror(errno));
		return -1;
	}

        if (ret >= b->size - b->length) {
		WARNING("buffer too small to print to");
		return -1;
	}

        b->length += ret;

	return 0;
}

obis_t obiss[] = {
        { 0, 1, 4, 0, { "total_active_power_in", "power", "measurement",
                              "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, sum_pef.active_power_in) } },
        { 0, 1, 8, 0, { "total_active_energy_in", "energy", "total_increasing",
                              "kWh", &rsp_info_number64, "%.7lf", 25/9e7, offsetof(emeter_t, sum_pef.active_energy_in) } },
        { 0, 2, 4, 0, { "total_active_power_out", "power", "measurement",
                              "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, sum_pef.active_power_out) } },
        { 0, 2, 8, 0, { "total_active_energy_out", "energy", "total_increasing",
                              "kWh", &rsp_info_number64, "%.7lf", 25/9e7, offsetof(emeter_t, sum_pef.active_energy_out) } },
        { 0, 3, 4, 0, { "total_reactive_power_in", "reactive_power", "measurement",
                              "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, sum_pef.reactive_power_in) } },
        { 0, 3, 8, 0, { "total_reactive_energy_in", "energy", "total_increasing",
                              "kWh", &rsp_info_number64, "%.7lf", 25/9e7, offsetof(emeter_t, sum_pef.reactive_energy_in) } },
        { 0, 4, 4, 0, { "total_reactive_power_out", "reactive_power", "measurement",
                              "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, sum_pef.reactive_power_out) } },
        { 0, 4, 8, 0, { "total_reactive_energy_out", "energy", "total_increasing",
                              "kWh", &rsp_info_number64, "%.7lf", 25/9e7, offsetof(emeter_t, sum_pef.reactive_energy_out) } },
        { 0, 9, 4, 0, { "total_apparent_power_in", "apparent_power", "measurement",
                              "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, sum_pef.apparent_power_in) } },
        { 0, 9, 8, 0, { "total_apparent_energy_in", "energy", "total_increasing",
                              "kWh", &rsp_info_number64, "%.7lf", 25/9e7, offsetof(emeter_t, sum_pef.apparent_energy_in) } },
        { 0, 10, 4, 0, { "total_apparent_power_out", "apparent_power", "measurement",
                               "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, sum_pef.apparent_power_out)} },
        { 0, 10, 8, 0, { "total_apparent_energy_out", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25/9e7, offsetof(emeter_t, sum_pef.apparent_energy_out) } },
        { 0, 13, 4, 0, { "total_power_factor", "power_factor", "measurement",
                               "", &rsp_info_number32, "%.4f", .0001, offsetof(emeter_t, sum_pef.power_factor) } },
        { 0, 21, 4, 0, { "l1_active_power_in", "power", "measurement",
                               "W" , &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l1.pef.active_power_in) } },
        { 0, 21, 8, 0, { "l1_active energy_in", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l1.pef.active_energy_in) } },
        { 0, 22, 4, 0, { "l1_active_power_out", "power", "measurement",
                               "W" , &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l1.pef.active_power_out) } },
        { 0, 22, 8, 0, { "l1_active_energy_out", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l1.pef.active_energy_out) } },
        { 0, 23, 4, 0, { "l1_reactive_power_in", "reactive_power", "measurement",
                               "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l1.pef.reactive_power_in) } },
        { 0, 23, 8, 0, { "l1_reactive_energy_in", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l1.pef.reactive_energy_in) } },
        { 0, 24, 4, 0, { "l1_reactive_power_out", "reactive_power", "measurement",
                               "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l1.pef.reactive_power_out) } },
        { 0, 24, 8, 0, { "l1_reactive_energy_out", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l1.pef.reactive_energy_out) } },
        { 0, 29, 4, 0, { "l1_apparent_power_in", "power", "measurement",
                               "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l1.pef.apparent_power_in) } },
        { 0, 29, 8, 0, { "l1_apparent_energy_in", "apparent_energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l1.pef.apparent_energy_in) } },
        { 0, 30, 4, 0, { "l1_apparent_power_out", "apparent_power", "measurement",
                               "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l1.pef.apparent_power_out) } },
        { 0, 30, 8, 0, { "l1_apparent_energy_out", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l1.pef.apparent_energy_out) } },
        { 0, 31, 4, 0, { "l1_current", "current", "measurement",
                               "A", &rsp_info_number32, "%.3f", .001, offsetof(emeter_t, l1.va.current) } },
        { 0, 32, 4, 0, { "l1_voltage", "voltage", "measurement",
                               "V", &rsp_info_number32, "%.3f", .001, offsetof(emeter_t, l1.va.voltage) } },
        { 0, 33, 4, 0, { "l1_power_factor", "power_factor", "measurement",
                               "", &rsp_info_number32, "%.4f", .0001, offsetof(emeter_t, l1.pef.power_factor) } },
        { 0, 41, 4, 0, { "l2_active_power_in", "power", "measurement",
                               "W" , &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l2.pef.active_power_in) } },
        { 0, 41, 8, 0, { "l2_active energy_in", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l2.pef.active_energy_in) } },
        { 0, 42, 4, 0, { "l2_active_power_out", "power", "measurement",
                               "W" , &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l2.pef.active_power_out) } },
        { 0, 42, 8, 0, { "l2_active_energy_out", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l2.pef.active_energy_out) } },
        { 0, 43, 4, 0, { "l2_reactive_power_in", "reactive_power", "measurement",
                               "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l2.pef.reactive_power_in) } },
        { 0, 43, 8, 0, { "l2_reactive_energy_in", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l2.pef.reactive_energy_in) } },
        { 0, 44, 4, 0, { "l2_reactive_power_out", "reactive_power", "measurement",
                               "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l2.pef.reactive_power_out) } },
        { 0, 44, 8, 0, { "l2_reactive_energy_out", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l2.pef.reactive_energy_out) } },
        { 0, 49, 4, 0, { "l2_apparent_power_in", "apparent_power", "measurement",
                               "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l2.pef.apparent_power_in) } },
        { 0, 49, 8, 0, { "l2_apparent_energy_in", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l2.pef.apparent_energy_in) } },
        { 0, 50, 4, 0, { "l2_apparent_power_out", "apparent_power", "measurement",
                               "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l2.pef.apparent_power_out) } },
        { 0, 50, 8, 0, { "l2_apparent_energy_out", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l2.pef.apparent_energy_out) } },
        { 0, 51, 4, 0, { "l2_current", "current", "measurement",
                               "A", &rsp_info_number32, "%.3f", .001, offsetof(emeter_t, l2.va.current) } },
        { 0, 52, 4, 0, { "l2_voltage", "voltage", "measurement",
                               "V", &rsp_info_number32, "%.3f", .001, offsetof(emeter_t, l2.va.voltage) } },
        { 0, 53, 4, 0, { "l2_power_factor", "power_factor", "measurement",
                               "", &rsp_info_number32, "%.4f", .0001, offsetof(emeter_t, l2.pef.power_factor) } },
        { 0, 61, 4, 0, { "l3_active_power_in", "power", "measurement",
                               "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l3.pef.active_power_in) } },
        { 0, 61, 8, 0, { "l3_active energy_in", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l3.pef.active_energy_in) } },
        { 0, 62, 4, 0, { "l3_active_power_out", "power", "measurement",
                               "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l3.pef.active_power_out) } },
        { 0, 62, 8, 0, { "l3_active_energy_out", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l3.pef.active_energy_out) } },
        { 0, 63, 4, 0, { "l3_reactive_power_in", "reactive_power", "measurement",
                               "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l3.pef.reactive_power_in) } },
        { 0, 63, 8, 0, { "l3_reactive_energy_in", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l3.pef.reactive_energy_in) } },
        { 0, 64, 4, 0, { "l3_reactive_power_out", "reactive_power", "measurement",
                               "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l3.pef.reactive_power_out) } },
        { 0, 64, 8, 0, { "l3_reactive_energy_out", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l3.pef.reactive_energy_out) } },
        { 0, 69, 4, 0, { "l3_apparent_power_in", "apparent_power", "measurement",
                               "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l3.pef.apparent_power_in) } },
        { 0, 69, 8, 0, { "l3_apparent_energy_in", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l3.pef.apparent_energy_in) } },
        { 0, 70, 4, 0, { "l3_apparent_power_out", "apparent_power", "measurement",
                               "W", &rsp_info_number32, "%.1f", .1, offsetof(emeter_t, l3.pef.apparent_power_out) } },
        { 0, 70, 8, 0, { "l3_apparent_energy_out", "energy", "total_increasing",
                               "kWh", &rsp_info_number64, "%.7lf", 25./9e7, offsetof(emeter_t, l3.pef.apparent_energy_out) } },
        { 0, 71, 4, 0, { "l3_current", "current", "measurement",
                               "A", &rsp_info_number32, "%.3f", .001, offsetof(emeter_t, l3.va.current) } },
        { 0, 72, 4, 0, { "l3_voltage", "voltage", "measurement",
                               "V", &rsp_info_number32, "%.3f", .001, offsetof(emeter_t, l3.va.voltage) } },
        { 0, 73, 4, 0, { "l3_power_factor", "power_factor", "measurement",
                               "", &rsp_info_number32, "%.4f", .0001, offsetof(emeter_t, l3.pef.power_factor) } },
        { 144, 0, 0, 0, { "software_version", "none", "none",
                                "", &rsp_info_version, NULL, 0, offsetof(emeter_t, version) } },
};

obis_info_t *find_obis_info(uint8_t channel, uint8_t index, uint8_t type, uint8_t tariff) {
        for (int i = 0; i < sizeof(obiss)/sizeof(obiss[0]); i++) {
                obis_t *o = &obiss[i];
                if (o->channel == channel &&
                                o->index == index &&
                                o->type == type &&
                                o->tariff == tariff) return &o->info;
        }
        return NULL;
}

int analyze_measurement(unsigned char *measurement, uint16_t length) {
        if (length < 4) {
		WARNING("measurement header is 4 bytes long, packet short");
		return length;
	}

        uint8_t channel = measurement[0];
        uint8_t index = measurement[1];
        uint8_t type = measurement[2];
        uint8_t tariff = measurement[3];

        obis_info_t *i = find_obis_info(channel, index, type, tariff);
        if (!i) {
		WARNING("obis id not known, skipping");
		return length;
	}

        return 4 + parse_packet(i, measurement + 4, length - 4);
}

void analyze_packet_type_0010(unsigned char *body, uint16_t length) {
         int read = 2;
         uint16_t protocol_id;

         for (int i = 0; i < sizeof(obiss)/sizeof(*obiss); i++) {
                 obis_data_t *d = (void*)&data.e + obiss[i].info.offset;
                 d->valid = 0;
         }

         if (length < 2) {
		 WARNING("packet has no space for protocol id");
		 return;
	 }

         read_uint16(&protocol_id, body);

         if (protocol_id != 0x6069) {
                 WARNING("unsupported protocol %04x, expected 0x6069", protocol_id);
		 return;
	 }

         if (length - read < 10) {
                 WARNING("packet to short for protocol 0x6069 required data");
		 return;
	 }

         read_uint16(&data.e.susy_id, body + read);
         read += 2;

         read_uint32(&data.e.serial_number, body + read);
         read += 4;

         read_uint32(&data.e.ticker_measuring_time, body + read);
         read += 4;

         while (length - read)
                 read += analyze_measurement(body + read, length - read);

         data.e.valid = 1;
}

void analyze_packet_type_02a0(unsigned char *body, uint16_t length) {
        if (length != 4) {
                WARNING("invalid value for length in packet type 02a0 %d, should be 4", length);
		return;
	}

        uint32_t group;
        read_uint32(&group, body);
        if (group != 1) WARNING("invalid group number, should be one");
}

int analyze_packet(unsigned char *packet, int left) {
        int read = 4;
        if (left < 4) {
		WARNING("datagram must have room for packet header (4 bytes) "
                        "but only %d bytes available", left);
		return left;
	}

        uint16_t length, tag;
        read_uint16(&length, packet);
        read_uint16(&tag, packet+2);

        if (left - read < length) {
                WARNING("datagram must have room for data in packet %d "
                                "bytes, but only %d available", length, left - read);
		return left;
	}

        unsigned char *body = packet + 4;
        switch (tag) {
                case 0x02a0:
                        analyze_packet_type_02a0(body, length);
                        break;
                case 0x0010:
                        analyze_packet_type_0010(body, length);
                        break;
                case 0x0000:
                        if (length != 0)
                                WARNING("warning: end packet should have length=0");
                        break;
                default:
                        WARNING("unknown packet type %04x received, skipping", tag);
        }

        return read + length;
}

void analyze_buffer(unsigned char *msgbuf, int nbytes) {
        if (nbytes < 4) {
		WARNING("datagram must have room for ID string (4 bytes) "
                        	"but only %d bytes available", nbytes);
		return;
	}

        if (msgbuf[0] != 'S' || msgbuf[1] != 'M' || msgbuf[2] != 'A' || msgbuf[3] != 0) {
                WARNING("invalid ID string, expected zero terminated string \"SMA\"");
		return;
	}

        int read = 4;
        while (read < nbytes) {
                read += analyze_packet(msgbuf + read, nbytes - read);
        }
}

int print_json(bufout_t *b) {
        if (bprint(b, "{") == -1) return -1;

        if (bprint(b, "\"susy_id\":%u", data.e.susy_id) == -1) return -1;

        if (bprint(b,",\"serial_number\":%u", data.e.serial_number) == -1) return -1;

	if (bprint(b, ",\"ticker_measuring_time\":%u", data.e.ticker_measuring_time) == -1) return -1;

        for (int i = 0; i < sizeof(obiss)/sizeof(obiss[0]); i++) {
                obis_data_t *d = (void*)&data.e + obiss[i].info.offset;
                obis_t *o = &obiss[i];
                if (!d->valid) continue;
		if (bprint(b, ",\"%s\":", o->info.name) == -1) return -1;
                if ((o->info.info->print)(bprint, b, &o->info) == -1) return -1;
        }

        if (bprint(b, "}") == -1) return -1;

	return 0;
}

int mb_read(modbus_t *mb, int addr, int no_reg, uint16_t *reg) {
	if (modbus_read_registers(mb, addr, no_reg, reg) == -1) {
		WARNING("reading %d registers from %d: %s", no_reg, addr, modbus_strerror(errno));
		return -1;
	}

	return 0;
}

int mb_read_uint32(modbus_t *mb, uint32_t *out, int addr) {
	uint16_t reg[2];

	if (mb_read(mb, addr, 2, reg)) return -1;

	*out = ((uint32_t)reg[0]<<16) + reg[1];

	return 0;
}

int mb_read_int32(modbus_t *mb, int32_t *out, int addr) {
	uint16_t reg[2];

	if (mb_read(mb, addr, 2, reg)) return -1;

	*out = ((int32_t)reg[0]<<16) + reg[1];

	return 0;
}

/* the power of inverter i (lock held) on the grid phases, added to
 * per_phase[3]: a single phase inverter (its phase from the
 * configuration) has all of it on that phase, whatever it calls its own
 * output; a three phase one (or cluster) reports per phase itself; in
 * between: evenly over its phases */
static double add_per_phase(double per_phase[3], inverter_t *i) {
	int n = !!(i->phases & PHASE_L1) + !!(i->phases & PHASE_L2) + !!(i->phases & PHASE_L3);

	if (n == 3) {
		per_phase[0] += i->l1.power;
		per_phase[1] += i->l2.power;
		per_phase[2] += i->l3.power;
	} else for (int k = 0; k < 3; k++)
		if (i->phases & (PHASE_L1<<k)) per_phase[k] += i->total_power/n;

	return i->total_power;
}

/* the fuses: after a restart we don't know what flowed, so as if the
 * rated current flowed for a long time (pessimistic) */
static void setup_fuses(data_t *d) {
	for (int k = 0; k < 3; k++) {
		fuse_params_t fp;
		fuse_params_default(&fp, d->cfg.fuse_rated);
		fp.ambient = d->cfg.fuse_ambient;
		fuse_init(&d->fuse[k], &fp, d->cfg.fuse_rated);
	}
}

/* the electricity prices of the coming hours, for the solar control;
 * mangrid thread only */
#define SOLAR_PRICES_MAX	200
#define SOLAR_PRICES_REFRESH	300	/* s */
#define SOLAR_PRICES_RETRY	60	/* s */

static struct {
	int n;
	long long start[SOLAR_PRICES_MAX], buy[SOLAR_PRICES_MAX], sell[SOLAR_PRICES_MAX];
	char valid[SOLAR_PRICES_MAX];
	time_t fetched;			/* monotonic, 0: never */
	int failed;
} solar_prices;

typedef struct solar_price_row_s {
	long long start, buy, sell;
	my_bool buy_null, sell_null;
} solar_price_row_t;

static void solar_price_row(void *priv) {
	solar_price_row_t *r = priv;
	int n = solar_prices.n;

	if (n == SOLAR_PRICES_MAX) return;
	solar_prices.start[n] = r->start;
	solar_prices.buy[n] = r->buy;
	solar_prices.sell[n] = r->sell;
	solar_prices.valid[n] = !r->buy_null && !r->sell_null;
	solar_prices.n++;
}

/* the prices (millicent/kWh) of the quarter that covers t; 0 if known */
static int solar_price(data_t *d, time_t t, long long *buy, long long *sell) {
	time_t now = monotonic_s();
	int covered = 0;

	for (int i = 0; i < solar_prices.n; i++)
		if (solar_prices.start[i] <= t && t < solar_prices.start[i] + 900) covered = 1;

	if (!solar_prices.fetched || now - solar_prices.fetched >=
			(solar_prices.failed ? SOLAR_PRICES_RETRY : SOLAR_PRICES_REFRESH) ||
			(!covered && now - solar_prices.fetched >= SOLAR_PRICES_RETRY)) {
		long long from = t - 900;
		solar_price_row_t r;
		MYSQL_BIND param[1] = {
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from },
		};
		MYSQL_BIND result[3] = {
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start },
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.buy, .is_null = &r.buy_null },
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.sell, .is_null = &r.sell_null },
		};
		int old_n = solar_prices.n;

		solar_prices.n = 0;
		if (do_mysql_query_rows(d, result, "SELECT epex_start, CAST(buy AS SIGNED), "
					"CAST(sell AS SIGNED) FROM v_electricity_price "
					"WHERE epex_start >= ? ORDER BY epex_start LIMIT 200",
					param, solar_price_row, &r)) {
			// keep what we had, it may still cover now
			if (!solar_prices.failed) WARNING("solar control: unable to get the "
					"electricity prices from the database");
			solar_prices.n = old_n;
			solar_prices.failed = 1;
		} else solar_prices.failed = 0;
		solar_prices.fetched = now;
	}

	for (int i = 0; i < solar_prices.n; i++)
		if (solar_prices.start[i] <= t && t < solar_prices.start[i] + 900) {
			if (!solar_prices.valid[i]) return -1;
			*buy = solar_prices.buy[i];
			*sell = solar_prices.sell[i];
			return 0;
		}

	return -1;
}

/* write the limit of a solar inverter (41255, % FIX2); dry run: only
 * remember it as written */
static void solar_write(data_t *d, inverter_t *inv, double limit, time_t now) {
	const mb_reg_t *reg = mb_find_reg(inv->io.model, 41255);
	char payload[32], err[160];
	mb_values_t v;

	if (d->cfg.solar_mode == SOLAR_MODE_ON && !inv->io.connected) {
		// an SB sleeps at night (no modbus): write as soon as it is
		// back, without a warning every write_interval
		inv->solar_written = -1;
		return;
	}
	inv->solar_written = limit;
	inv->solar_written_when = now;
	if (d->cfg.solar_mode != SOLAR_MODE_ON) return;

	if (!reg || reg->flags&MB_RO || !inv->io.host) {
		if (!inv->solar_warned) WARNING("solar control: can't write the limit of %s "
				"(no register 41255 or no modbus_host)", inv->name);
		inv->solar_warned = 1;
		return;
	}
	snprintf(payload, sizeof(payload), "%.2f", 100*limit);
	if (mb_parse_values(inv->io.model, reg, payload, &v, err, sizeof(err))) {
		WARNING("solar control: limit %s of %s refused: %s", payload, inv->name, err);
		return;
	}
	queue_modbus_command(inv->name, &inv->io, &v, 0);
}

static int grid_read(data_t *d, double now, double grid[3], double current[3], double voltage[3]);

/* the limits of the solar inverters from the prices and the fuses; on
 * every datagram of the energy meter (or P1 without it, about once a
 * second) */
static void solar_manage(data_t *d) {
	static solar_control_t sc;
	static int sc_init;
	static double last;
	static solar_regime_t logged_regime = -1;
	static time_t published;
	static solar_regime_t published_regime = -1;
	config_t *c = &d->cfg;
	solar_input_t in = { .target = c->solar_target };
	solar_inverter_t inv[d->no_solar > 0 ? d->no_solar : 1];
	double now_d = monotonic_d(), load[3];
	time_t now = monotonic_s(), t = time(NULL);
	long long buy = 0, sell = 0;
	int have_price;
	char reason[384];

	if (!sc_init) {
		solar_control_init(&sc);
		sc_init = 1;
	}
	in.dt = last ? now_d - last : 1;
	if (in.dt > 5) in.dt = 5;
	last = now_d;

	have_price = !solar_price(d, t, &buy, &sell);
	in.regime = solar_regime(have_price, buy, sell);

	// off grid the Sunny Island regulates the solar inverters itself
	char grid_status[24] = "";
	if (d->battery) {
		pthread_mutex_lock(&d->bc_mutex);
		in.off_grid = !d->bc_grid_ok;
		if (d->bc_grid_known) snprintf(grid_status, sizeof(grid_status), "%s", bc_grid_name(d->bc_grid_tag));
		pthread_mutex_unlock(&d->bc_mutex);
		in.grid_status = *grid_status ? grid_status : NULL;
	}

	pthread_mutex_lock(&d->e.mutex);
	in.meter_valid = grid_read(d, now_d, in.grid, in.current, in.voltage) != GRID_NONE;
	for (int k = 0; k < 3; k++) {
		in.allowed[k] = fuse_max_current(&d->fuse[k], c->solar_horizon, c->solar_margin);
		load[k] = fuse_load(&d->fuse[k]);
	}
	pthread_mutex_unlock(&d->e.mutex);

	for (int i = 0; i < d->no_solar; i++) {
		inverter_t *v = d->solar[i];
		pthread_mutex_lock(&v->mutex);
		inv[i] = (solar_inverter_t){ .phases = v->phases, .rated = v->rated_power,
			.power = v->total_power > 0 ? v->total_power : 0, .limit = v->solar_limit };
		pthread_mutex_unlock(&v->mutex);
	}

	solar_control(&sc, &in, inv, d->no_solar, reason, sizeof(reason));

	if (in.regime != logged_regime) {
		VERBOSE("solar control (%s): %s", c->solar_mode == SOLAR_MODE_ON ? "on" : "dry run", reason);
		logged_regime = in.regime;
	} else SUBVERBOSE(LOG_MANGRID, "solar control: %s", reason);

	json_t *limits = json_object();
	for (int i = 0; i < d->no_solar; i++) {
		inverter_t *v = d->solar[i];
		v->solar_limit = inv[i].limit;
		if (v->solar_written < 0 || fabs(inv[i].limit - v->solar_written) >= 0.005 ||
				now - v->solar_written_when >= c->solar_write_interval)
			solar_write(d, v, inv[i].limit, now);
		json_object_set_new(limits, v->name, json_pack("{s: f, s: f, s: f}",
					"limit", round(1000*inv[i].limit)/10,
					"power", round(inv[i].power), "rated", v->rated_power));
	}

	for (int k = 0; k < 3; k++) if (!isfinite(load[k])) load[k] = 999.9;
	json_t *j = json_pack("{s: s, s: s, s: o, s: o, s: s, s: [f, f, f], s: [f, f, f], s: [f, f, f], s: b, s: o}",
			"mode", c->solar_mode == SOLAR_MODE_ON ? "on" : "dry_run",
			"regime", solar_regime_name(in.regime),
			"buy", have_price ? json_integer(buy) : json_null(),
			"sell", have_price ? json_integer(sell) : json_null(),
			"reason", reason,
			"grid", round(in.grid[0]), round(in.grid[1]), round(in.grid[2]),
			"fuse_load", round(1000*load[0])/10, round(1000*load[1])/10, round(1000*load[2])/10,
			"fuse_allowed", round(10*in.allowed[0])/10, round(10*in.allowed[1])/10,
			round(10*in.allowed[2])/10,
			"meter_valid", in.meter_valid,
			"inverters", limits);
	json_object_set_new(j, "off_grid", in.off_grid ? json_true() : json_false());
	char *text = json_dumps(j, JSON_COMPACT|JSON_REAL_PRECISION(10));
	json_decref(j);
	if (!text) return;

	// MQTT at most every 5 s (and on a change of regime), the status
	// page always has the latest
	if (now - published >= 5 || in.regime != published_regime) {
		mq_publishf(d->m, "domoctopus/mangrid/solar", "%s", text);
		published = now;
		published_regime = in.regime;
	}
	pthread_mutex_lock(&d->solar_mutex);
	free(d->solar_json);
	d->solar_json = text;
	pthread_mutex_unlock(&d->solar_mutex);
}

/* the day-ahead planner (dayplan.c): the net load of every quarter
 * (consumption minus solar: the grid plus what the battery delivers) is
 * measured here and kept in the table netload, the forecast of a quarter
 * is the net load of the same quarter yesterday (or the day before, at
 * most dayplan_days back); every quarter, and when new prices appear,
 * the commands are planned until the end of the known prices, from our
 * estimate of the energy above the reserve; the command of a quarter is
 * decided at its start and kept (new prices halfway change only the
 * quarters after it); mangrid thread only */
#define DAYPLAN_QUARTER		900	/* s */
#define DAYPLAN_MAX		400	/* quarters: until the end of tomorrow and predicted */
#define DAYPLAN_HIST		(29*96)	/* quarters of net load in memory */
#define DAYPLAN_COVER		600	/* s of a quarter measured, or it is not stored */
#define DAYPLAN_PRICES_REFRESH	300	/* s, look for new prices */
#define DAYPLAN_RETRY		60	/* s, after a failed query */
#define DAYPLAN_HIST_RETRY	300	/* s, load the net load history again */
#define DAYPLAN_EST_FRESH	120	/* s, the estimate of the state of charge */
#define DAYPLAN_GAP		10	/* s, a longer gap in the measurement counts this long */
#define DAYPLAN_BATTERY_FRESH	60	/* s, data of the battery inverter */
#define DAYPLAN_AIRCO_FRESH	120	/* s, the state of a Faikin */
#define DAYPLAN_GAS_MAX		16	/* gas days */
#define DAYPLAN_FIT_MAX		(400*96)	/* quarters to fit the prices on (fit_days) */
#define DAYPLAN_NED_MAX		192	/* quarters of the NED forecast */
#define DAYPLAN_FIT_REFRESH	3600	/* s, fit the prices again */
#define DAYPLAN_KWH_PER_M3	9.7694	/* upper calorific value, as the heat price */
#define DAYPLAN_HP_KWH		0.25	/* the heat pump at 1 kW for a quarter, to price it */
#define DAYPLAN_HEAT_LOAD	0.5	/* the load of the indoor units for the COP */

static struct {
	/* the net load per quarter, by quarter number modulo DAYPLAN_HIST */
	long long hist_start[DAYPLAN_HIST];
	double hist_kwh[DAYPLAN_HIST];
	double hist_hp[DAYPLAN_HIST];		/* of it the heat pump, < 0: unknown */
	double hist_t_out[DAYPLAN_HIST];	/* C, NAN: unknown */
	double hist_solar[DAYPLAN_HIST];	/* kWh of our panels in it, NAN: unknown */
	int hist_loaded, hist_failed;
	time_t hist_tried;		/* monotonic */
	/* the quarter being measured */
	long long acc_start;
	double acc_kwh, acc_s, acc_last;
	double acc_pv;			/* kWh of the solar panels in the quarter */
	/* for the energy table: kWh in the quarter, AC */
	double acc_grid_in, acc_grid_out, acc_bat_in, acc_bat_out, acc_solar;
	int acc_curtailed;		/* solar control limited them: pv unknown */
	/* the heat loss: s the aircos cooled, kWh of heat of the inverters */
	double acc_cool_s, acc_inv;
	double cnt_start[3];		/* the counters at its start (dayplan_counters) */
	int cnt_valid[3];
	double hp_start[16];		/* per airco */
	int hp_valid[16];
	/* the prices from the start of the quarter of fetched_t */
	int n;
	long long start[DAYPLAN_MAX];
	double buy[DAYPLAN_MAX], sell[DAYPLAN_MAX];	/* EUR/kWh */
	char valid[DAYPLAN_MAX];
	uint64_t prices_hash;		/* of the rows above (dayplan_prices_hash) */
	time_t fetched;			/* monotonic, 0: never */
	int failed;
	/* the plan */
	dp_plan_t plan;
	dp_quarter_t q[DAYPLAN_MAX];
	int fc_age[DAYPLAN_MAX];	/* days back of the forecast, 0: unknown */
	double fc_hp[DAYPLAN_MAX];	/* kWh the heat pump differs from that day:
					   the outdoor temperature forecast */
	double t_fc[DAYPLAN_MAX];	/* C, the outdoor temperature forecast, NAN */
	double pv_fc[DAYPLAN_MAX];	/* kW of our panels, from NED's forecast, NAN */
	double cop_q[DAYPLAN_MAX];	/* the COP per quarter at the forecast temperature */
	// the heat pump in the net load (dayplan_plan_heat): what the aircos
	// did then in the net load of the forecast (kWh, scaled to the
	// forecast temperature), what they would draw if the plan chooses
	// them (kWh, NAN: not known); the heat rate of the aircos learned from
	// the history (kW heat per K, NAN), over k_hp_n quarters
	double hp_net[DAYPLAN_MAX], hp_on[DAYPLAN_MAX], hp_in[DAYPLAN_MAX];	/* hp_in: in the plan's net */
	double k_hp;
	int k_hp_n;
	int heat_rounds;		/* of the last plan; heat_cycle: it went round */
	int heat_cycle;
	double pv_sky[DAYPLAN_MAX];	/* kWh of our panels, the map and the radiation at
					   home (solar_map, fetch.solar), NAN: not known */
	int sky_quarters;		/* of the plan with pv_sky */
	long long sky_fetched, sky_until;	/* the last forecast of the radiation: when, until */
	/* the map in the database (solar_map_device, solar_map_cell): 0 not
	 * read, 1 read (learning is stored), -1 no tables or no map */
	int sky_db;
	time_t sky_db_tried;		/* monotonic */
	const char *sky_source;		/* where the map came from, the status page */
	int sky_dev[SKY_DEVICES];	/* per solar inverter its device in the map, -1 */
	/* per solar inverter per minute of the quarter: W s and s measured,
	 * and whether solar control limited it (then not learned) */
	double sky_ws[SKY_DEVICES][15], sky_s[SKY_DEVICES][15];
	int sky_curt[SKY_DEVICES];
	long long plan_start;		/* unix time of quarter 0, 0: no plan */
	long long plan_until;
	/* the command of this quarter */
	long long cmd_start;		/* 0: none */
	int cmd;
	int cmd_full;			/* with its power level (dayplan.h) */
	// what the battery plan did with a CHARGE or DISCHARGE in the quarter
	// q (bp_follow: floor or cap, the seconds following the load, Wh of a
	// pulse, NAN: none), stored in dayplan when it is over (v_follow)
	struct { long long q; bp_follow_t rule; double follow_s, pulse_wh, last; int warned; } fol;
	double cmd_power;		/* W AC of CHARGE and DISCHARGE, NAN: others */
	double cmd_net;			/* kWh, the net load the plan expects then (+ import) */
	double cmd_e;
	/* the command planned for the next quarter, from the energy the plan
	 * expects then: used at its start until the planner made the real one
	 * (that takes seconds: prices, the fit of NED); without it the battery
	 * plan fell back to the table commands for those seconds */
	int cmd_next, cmd_next_valid;
	double cmd_next_power, cmd_next_net;
	/* the gas price per gas day, EUR/m3 */
	int gn;
	long long gstart[DAYPLAN_GAS_MAX];
	double gas[DAYPLAN_GAS_MAX];
	char gvalid[DAYPLAN_GAS_MAX];
	/* heat pump or gas per quarter of the plan: 1 heat pump, 0 gas, -1
	 * unknown; what a kWh of electricity costs at the margin (EUR/kWh,
	 * the battery included), a kWh of heat from gas */
	signed char heat[DAYPLAN_MAX];
	double eprice[DAYPLAN_MAX], gas_heat[DAYPLAN_MAX];
	double cop, t_out;		/* of the plan, NAN: unknown */
	/* prices after the known ones, from NED (ned_fetch.py): the fit and
	 * the forecast of the share of wind and solar in the load */
	dp_pricefit_t fit;
	time_t fit_fetched;		/* monotonic, 0: never */
	long long ned_fetched;		/* MAX(ned_fetched) at the last fit */
	time_t zp_failed, zp_gas_failed;	/* the views of Zonneplan, see zp_query */
	int ned_n;
	long long ned_start[DAYPLAN_NED_MAX];
	double ned_share[DAYPLAN_NED_MAX];
	double ned_de[DAYPLAN_NED_MAX][2];	/* German wind, solar index; NAN: none */
	/* the model chosen on quarters it has not seen (holdout): the Dutch
	 * share, plus what helps of the German weather (de_weather.py), the
	 * kind of day (Saturday, Sunday or holiday) and the gas price; fit_m
	 * with all of mask, fit_m_nde without the German weather (for the
	 * quarters that lack it) */
	dp_pricefit_t fit_m, fit_m_nde;
	int mask, de_quarters, gas_quarters, sel_quarters;
	double hold[8];			/* EUR/kWh per mask tried, NAN: not tried */
	double gas_last;		/* EUR/m3, the last of the fit: after the known gas */
	double level;			/* EUR/kWh, what the model was off on the last
					 * fit_level days (known - estimated), added */
	int level_n;			/* quarters it is from, 0: none */
	int fit_quarters;		/* quarters of prices and NED there were to fit on */
	int predicted;			/* quarters of the plan after the known prices */
	long long plan_end;		/* the end of the plan, with the predicted ones */
	int warned_ned;
	long long heat_since;		/* the start of the quarter where cmd_heat began */
	/* of this quarter */
	int cmd_heat;
	double cmd_eprice, cmd_gas_heat;
	int warned_store, warned_power, warned_cost, warned_net, warned_hist, warned_soc, warned_prices, warned_gas;
} dayplan;

typedef struct dayplan_row_s {
	long long start, buy, sell;
	double kwh, hp, t_out, solar;
	my_bool buy_null, sell_null, hp_null, t_null, solar_null;
} dayplan_row_t;

static void dayplan_hist_put(long long start, double kwh, double hp, double t_out, double solar) {
	int k = (start/DAYPLAN_QUARTER)%DAYPLAN_HIST;

	dayplan.hist_start[k] = start;
	dayplan.hist_kwh[k] = kwh;
	dayplan.hist_hp[k] = hp;
	dayplan.hist_t_out[k] = t_out;
	dayplan.hist_solar[k] = solar;
}

/* the yield of our panels in a quarter of the history, NAN: unknown */
static double dayplan_hist_solar(long long start) {
	int k = (start/DAYPLAN_QUARTER)%DAYPLAN_HIST;

	if (start < 0 || dayplan.hist_start[k] != start) return NAN;
	return dayplan.hist_solar[k];
}

/* the heat pump and the outdoor temperature of a quarter in the history */
static int dayplan_hist_heat(long long start, double *hp, double *t_out) {
	int k = (start/DAYPLAN_QUARTER)%DAYPLAN_HIST;

	if (start < 0 || dayplan.hist_start[k] != start) return -1;
	*hp = dayplan.hist_hp[k];
	*t_out = dayplan.hist_t_out[k];
	return 0;
}

static int dayplan_hist_get(long long start, double *kwh) {
	int k = (start/DAYPLAN_QUARTER)%DAYPLAN_HIST;

	if (start < 0 || dayplan.hist_start[k] != start) return -1;
	*kwh = dayplan.hist_kwh[k];
	return 0;
}

static void dayplan_hist_row(void *priv) {
	dayplan_row_t *r = priv;

	dayplan_hist_put(r->start, r->kwh, r->hp_null ? -1 : r->hp, r->t_null ? NAN : r->t_out,
			r->solar_null ? NAN : r->solar);
}

/* the net load of the last days from the table netload, once */
static void dayplan_hist_load(data_t *d, time_t now) {
	long long from = time(NULL) - (d->cfg.dayplan_days + 1)*86400LL;
	dayplan_row_t r;
	MYSQL_BIND param[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from } };
	MYSQL_BIND result[5] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.kwh },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.hp, .is_null = &r.hp_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.t_out, .is_null = &r.t_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.solar, .is_null = &r.solar_null },
	};

	if (dayplan.hist_loaded || (dayplan.hist_tried && now - dayplan.hist_tried < DAYPLAN_HIST_RETRY))
		return;
	dayplan.hist_tried = now;
	if (do_mysql_query_rows(d, result, "SELECT netload_start, netload_kwh, netload_hp_kwh, "
				"netload_t_out, netload_solar_kwh FROM netload "
				"WHERE netload_start >= ? ORDER BY netload_start", param,
				dayplan_hist_row, &r)) {
		if (!dayplan.warned_hist) WARNING("day planner: unable to read the table netload "
				"(see dayplan.sql), the forecast starts empty");
		dayplan.warned_hist = 1;
		return;
	}
	dayplan.hist_loaded = 1;
}

/* the counters of a quarter: what the heat pump used (kWh, the Wh of
 * the Faikins: every Faikin reports the consumption of the whole system,
 * the outdoor unit and all indoor units, the highest fresh one counts),
 * the energy of the boiler for heating and for hot water (kWh, EMS-ESP
 * nrgheat and dhw.nrg); -1 if not known */
#define DAYPLAN_HP		0
#define DAYPLAN_HEAT		1
#define DAYPLAN_DHW		2
#define DAYPLAN_COUNTERS	3
#define DAYPLAN_BOILER_FRESH	300	/* s, boiler_data */

#define DAYPLAN_AIRCOS		16

/* the counters; the heat pump per airco in hp (kWh, -1: unknown): "Wh",
 * or "energy" (Faikout: of the outdoor unit), each airco is compared with
 * itself, v[DAYPLAN_HP] stays -1 */
static void dayplan_counters(data_t *d, double *v, double *hp) {
	config_t *c = &d->cfg;
	time_t now = monotonic_s();

	for (int k = 0; k < DAYPLAN_COUNTERS; k++) v[k] = -1;
	pthread_mutex_lock(&d->mutex);
	for (int i = 0; i < c->no_aircos && i < DAYPLAN_AIRCOS; i++) {
		json_t *w = json_object_get(c->aircos[i].state, "Wh");
		if (!json_is_number(w)) w = json_object_get(c->aircos[i].state, "energy");
		hp[i] = -1;
		if (!c->aircos[i].state || now - c->aircos[i].heard > DAYPLAN_AIRCO_FRESH ||
				!json_is_number(w)) continue;
		hp[i] = json_number_value(w)/1000;
	}
	if (d->boiler_json && now - d->boiler_heard <= DAYPLAN_BOILER_FRESH) {
		if (json_path_number(d->boiler_json, "nrgheat", &v[DAYPLAN_HEAT])) v[DAYPLAN_HEAT] = -1;
		if (json_path_number(d->boiler_json, "dhw.nrg", &v[DAYPLAN_DHW])) v[DAYPLAN_DHW] = -1;
	}
	pthread_mutex_unlock(&d->mutex);
}

/* the outdoor temperature: the median of the fresh outdoor sensors (as
 * the heat price on the status page), else the highest fresh "outside"
 * of the Faikins; NAN if nothing is known */
static double dayplan_t_out(data_t *d) {
	config_t *c = &d->cfg;
	double t[16], out = NAN;
	int n = 0;
	time_t now = monotonic_s();

	pthread_mutex_lock(&d->mutex);
	for (int i = 0; i < c->no_outdoor && n < 16; i++)
		if (c->outdoor[i]->valid && !c->outdoor[i]->offline && now - c->outdoor[i]->when <= 3600)
			t[n++] = c->outdoor[i]->temp;
	if (!n) for (int i = 0; i < c->no_aircos; i++) {
		json_t *o = json_object_get(c->aircos[i].state, "outside");
		if (!c->aircos[i].state || now - c->aircos[i].heard > DAYPLAN_AIRCO_FRESH ||
				!json_is_number(o)) continue;
		if (isnan(out) || json_number_value(o) > out) out = json_number_value(o);
	}
	pthread_mutex_unlock(&d->mutex);
	if (!n) return out;
	for (int i = 1; i < n; i++)
		for (int k = i; k > 0 && t[k - 1] > t[k]; k--) {
			double x = t[k]; t[k] = t[k - 1]; t[k - 1] = x;
		}
	return n%2 ? t[n/2] : (t[n/2 - 1] + t[n/2])/2;
}

/* the aircos cool (or dry): one outdoor unit, so all of them; 1 when a
 * fresh one runs cooling or drying */
static int dayplan_cooling(data_t *d) {
	config_t *c = &d->cfg;
	time_t now = time(NULL);
	int cool = 0;

	pthread_mutex_lock(&d->mutex);
	for (int i = 0; i < c->no_aircos; i++) {
		airco_t *a = &c->aircos[i];
		if (!a->state || now - a->heard > DAYPLAN_AIRCO_FRESH) continue;
		json_t *p = json_object_get(a->state, "power");
		int m = am_running(json_is_boolean(p) ? json_is_true(p) : json_is_integer(p) ? json_integer_value(p) != 0 : -1,
				json_string_value(json_object_get(a->state, "mode")));
		if (m == AM_COOL || m == AM_DRY) cool = 1;
	}
	pthread_mutex_unlock(&d->mutex);
	return cool;
}

/* W of heat of the battery inverters at p_bat W AC of the cluster: the
 * loss model of battery_soc (per inverter a + b P + c P^2 at P W each;
 * in energy saving only the master runs) plus the drain of the battery */
static double dayplan_inv_heat_w(data_t *d, inverter_t *bat, double p_bat) {
	config_t *c = &d->cfg;
	int on = c->soc_inverters > 0 ? c->soc_inverters : 1;
	double drain = 0, w;

	if (bat->cluster_topic && monotonic_s() - bat->cluster_heard < 10 && cluster_energy_saving(&bat->cluster)) on = 1;
	double pp = fabs(p_bat)/on;
	w = on*(c->soc_loss[0] + c->soc_loss[1]*pp + c->soc_loss[2]*pp*pp);
	pthread_mutex_lock(&d->solar_mutex);
	if (d->soc_drain_ok && d->soc_drain_w > 0) drain = d->soc_drain_w;
	pthread_mutex_unlock(&d->solar_mutex);
	return w + drain;
}

/* the indoor temperature: the mean of the rooms that are heated (a heat
 * source, not cooling_only) with a valid temperature; NAN if none */
static double dayplan_t_in(data_t *d) {
	config_t *c = &d->cfg;
	double sum = 0;
	int n = 0;

	pthread_mutex_lock(&d->mutex);
	for (int i = 0; i < c->no_rooms; i++) {
		room_t *r = &c->rooms[i];
		if (r->cooling_only || !r->temp_valid ||
				!(r->no_zones || r->no_radiators || r->no_aircos)) continue;
		sum += r->temp;
		n++;
	}
	pthread_mutex_unlock(&d->mutex);

	return n ? sum/n : NAN;
}

static void sky_learn_quarter(data_t *d, long long q);

/* the net load of this quarter, on every round of mangrid; a finished
 * quarter goes to the table netload, with the counters (NULL if a
 * counter is not known at both ends) and the outdoor temperature */
static void dayplan_measure(data_t *d, time_t t) {
	long long q = t - t%DAYPLAN_QUARTER;
	double now = monotonic_d(), dt = dayplan.acc_last ? now - dayplan.acc_last : 0;
	double g[3], cur[3], volt[3], p_bat;
	int source, fresh;
	inverter_t *bat = d->battery;

	dayplan.acc_last = now;
	if (q != dayplan.acc_start) {
		double v[DAYPLAN_COUNTERS], diff[DAYPLAN_COUNTERS], t_out = dayplan_t_out(d);
		double hp[DAYPLAN_AIRCOS], t_in = dayplan_t_in(d);
		my_bool null[DAYPLAN_COUNTERS], t_null = isnan(t_out), tin_null = isnan(t_in);
		int na = d->cfg.no_aircos < DAYPLAN_AIRCOS ? d->cfg.no_aircos : DAYPLAN_AIRCOS;

		dayplan_counters(d, v, hp);
		for (int k = 0; k < DAYPLAN_COUNTERS; k++) {
			diff[k] = v[k] - dayplan.cnt_start[k];
			// a counter that was reset or jumps more than a quarter can do
			null[k] = !dayplan.cnt_valid[k] || v[k] < 0 || diff[k] < 0 || diff[k] > 20;
		}
		// the heat pump: every Faikin counts the whole system, the
		// largest difference of the ones known at both ends
		null[DAYPLAN_HP] = 1;
		for (int i = 0; i < na; i++) {
			double x = hp[i] - dayplan.hp_start[i];
			if (!dayplan.hp_valid[i] || hp[i] < 0 || x < 0 || x > 20) continue;
			if (null[DAYPLAN_HP] || x > diff[DAYPLAN_HP]) diff[DAYPLAN_HP] = x;
			null[DAYPLAN_HP] = 0;
		}
		if (dayplan.acc_start && dayplan.acc_s >= DAYPLAN_COVER) {
			double kwh = dayplan.acc_kwh*DAYPLAN_QUARTER/dayplan.acc_s;
			double pv = dayplan.acc_pv*DAYPLAN_QUARTER/dayplan.acc_s;
			my_bool pv_null = dayplan.acc_curtailed || !d->no_solar;
			long long start = dayplan.acc_start;
			double sc = DAYPLAN_QUARTER/dayplan.acc_s;
			double gin = dayplan.acc_grid_in*sc, gout = dayplan.acc_grid_out*sc;
			double bin = dayplan.acc_bat_in*sc, bout = dayplan.acc_bat_out*sc;
			double solar = dayplan.acc_solar*sc, stored;
			my_bool stored_null;
			// of the heat pump the part while cooling; the inverters' heat
			double cool = null[DAYPLAN_HP] ? 0 : diff[DAYPLAN_HP]*dayplan.acc_cool_s/dayplan.acc_s;
			double inv = dayplan.acc_inv*sc;
			my_bool cool_null = null[DAYPLAN_HP] || !d->cfg.no_aircos;
			pthread_mutex_lock(&d->solar_mutex);
			stored_null = !(d->soc_est_when && now - d->soc_est_when < DAYPLAN_EST_FRESH);
			stored = d->soc_e_kwh;
			pthread_mutex_unlock(&d->solar_mutex);
			MYSQL_BIND param[16] = {
				{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &start },
				{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &kwh },
				{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &diff[DAYPLAN_HP],
					.is_null = &null[DAYPLAN_HP] },
				{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &diff[DAYPLAN_HEAT],
					.is_null = &null[DAYPLAN_HEAT] },
				{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &diff[DAYPLAN_DHW],
					.is_null = &null[DAYPLAN_DHW] },
				{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &t_out, .is_null = &t_null },
				{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &t_in, .is_null = &tin_null },
				{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &pv, .is_null = &pv_null },
				{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &gin },
				{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &gout },
				{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &bin },
				{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &bout },
				{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &solar },
				{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &stored, .is_null = &stored_null },
				{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &cool, .is_null = &cool_null },
				{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &inv },
			};
			dayplan_hist_put(start, kwh, null[DAYPLAN_HP] ? -1 : diff[DAYPLAN_HP], t_out, solar);
			if (do_mysql_query(d, NULL, "INSERT INTO netload ( netload_start, netload_kwh, "
						"netload_hp_kwh, netload_heat_kwh, netload_dhw_kwh, netload_t_out, "
						"netload_t_in, netload_solar_kwh, netload_grid_in, netload_grid_out, "
						"netload_bat_in, netload_bat_out, netload_pv, netload_stored, "
						"netload_cool_kwh, netload_inv_kwh ) "
						"VALUES ( ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ? ) "
						"ON DUPLICATE KEY UPDATE netload_t_in = VALUES(netload_t_in), "
						"netload_solar_kwh = VALUES(netload_solar_kwh), "
						"netload_grid_in = VALUES(netload_grid_in), "
						"netload_grid_out = VALUES(netload_grid_out), "
						"netload_bat_in = VALUES(netload_bat_in), "
						"netload_bat_out = VALUES(netload_bat_out), "
						"netload_pv = VALUES(netload_pv), netload_stored = VALUES(netload_stored), "
						"netload_cool_kwh = VALUES(netload_cool_kwh), "
						"netload_inv_kwh = VALUES(netload_inv_kwh), "
						"netload_kwh = VALUES(netload_kwh), "
						"netload_hp_kwh = VALUES(netload_hp_kwh), "
						"netload_heat_kwh = VALUES(netload_heat_kwh), "
						"netload_dhw_kwh = VALUES(netload_dhw_kwh), "
						"netload_t_out = VALUES(netload_t_out)", param) < 0) {
				if (!dayplan.warned_net) WARNING("day planner: unable to store "
						"the net load in netload (see dayplan.sql)");
				dayplan.warned_net = 1;
			} else dayplan.warned_net = 0;
			SUBVERBOSE(LOG_BATTERY, "dayplan: net load %.3f kWh in the quarter of %lld "
					"(%.0f s measured), heat pump %.3f, boiler heating %.3f, hot "
					"water %.3f kWh", kwh, start, dayplan.acc_s,
					null[DAYPLAN_HP] ? NAN : diff[DAYPLAN_HP],
					null[DAYPLAN_HEAT] ? NAN : diff[DAYPLAN_HEAT],
					null[DAYPLAN_DHW] ? NAN : diff[DAYPLAN_DHW]);
		}
		sky_learn_quarter(d, dayplan.acc_start);
		memset(dayplan.sky_ws, 0, sizeof(dayplan.sky_ws));
		memset(dayplan.sky_s, 0, sizeof(dayplan.sky_s));
		memset(dayplan.sky_curt, 0, sizeof(dayplan.sky_curt));
		dayplan.acc_start = q;
		dayplan.acc_kwh = dayplan.acc_s = dayplan.acc_pv = 0;
		dayplan.acc_grid_in = dayplan.acc_grid_out = dayplan.acc_bat_in = dayplan.acc_bat_out = 0;
		dayplan.acc_solar = 0;
		dayplan.acc_cool_s = dayplan.acc_inv = 0;
		dayplan.acc_curtailed = 0;
		// the counters at the start of a quarter that is measured from its start
		for (int k = 0; k < DAYPLAN_COUNTERS; k++) {
			dayplan.cnt_start[k] = v[k];
			dayplan.cnt_valid[k] = v[k] >= 0 && t - q < DAYPLAN_GAP;
		}
		for (int i = 0; i < na; i++) {
			dayplan.hp_start[i] = hp[i];
			dayplan.hp_valid[i] = hp[i] >= 0 && t - q < DAYPLAN_GAP;
		}
	}
	if (dt <= 0) return;
	if (dt > DAYPLAN_GAP) dt = DAYPLAN_GAP;

	pthread_mutex_lock(&d->e.mutex);
	source = grid_read(d, now, g, cur, volt);
	pthread_mutex_unlock(&d->e.mutex);
	pthread_mutex_lock(&bat->mutex);
	fresh = bat->data_when && now - bat->data_when < DAYPLAN_BATTERY_FRESH;
	p_bat = bat->total_power;	/* + delivering */
	pthread_mutex_unlock(&bat->mutex);
	if (source == GRID_NONE || !fresh) return;
	dayplan.acc_kwh += (g[0] + g[1] + g[2] + p_bat)*dt/3600000;
	dayplan.acc_s += dt;
	{	// the energy table: grid in/out (the meter: all phases together),
		// battery in/out (+ delivering)
		double gs = g[0] + g[1] + g[2];
		if (gs > 0) dayplan.acc_grid_in += gs*dt/3600000;
		else dayplan.acc_grid_out -= gs*dt/3600000;
		if (p_bat > 0) dayplan.acc_bat_out += p_bat*dt/3600000;
		else dayplan.acc_bat_in -= p_bat*dt/3600000;
	}
	// the heat loss of the house: the aircos cooling, the heat of the inverters
	if (d->cfg.no_aircos && dayplan_cooling(d)) dayplan.acc_cool_s += dt;
	if (d->cfg.hl_battery_inside) dayplan.acc_inv += dayplan_inv_heat_w(d, bat, p_bat)*dt/3600000;
	// the solar panels, a measure of the sun (an inverter that is asleep
	// at night makes nothing); limited by solar control: not the sun
	for (int i = 0; i < d->no_solar; i++) {
		inverter_t *v = d->solar[i];
		pthread_mutex_lock(&v->mutex);
		if (v->data_when && now - v->data_when < DAYPLAN_BATTERY_FRESH && v->total_power > 0) {
			dayplan.acc_pv += v->total_power*dt/3600000;
			dayplan.acc_solar += v->total_power*dt/3600000;
			dayplan.acc_inv += d->cfg.hl_solar_loss*v->total_power*dt/3600000;
		}
		if (v->solar_written >= 0 && v->solar_written < 0.99) dayplan.acc_curtailed = 1;
		// per minute, for the map of the panels (sky_learn_quarter)
		if (i < SKY_DEVICES && v->data_when && now - v->data_when < DAYPLAN_BATTERY_FRESH) {
			int mi = (t - q)/60;
			if (mi > 14) mi = 14;
			dayplan.sky_ws[i][mi] += fmax(0, v->total_power)*dt;
			dayplan.sky_s[i][mi] += dt;
			if (v->solar_written >= 0 && v->solar_written < 0.99) dayplan.sky_curt[i] = 1;
		}
		pthread_mutex_unlock(&v->mutex);
	}
}

static void dayplan_price_row(void *priv) {
	dayplan_row_t *r = priv;
	int n = dayplan.n;

	if (n == DAYPLAN_MAX) return;
	dayplan.start[n] = r->start;
	dayplan.buy[n] = r->buy/1e5;	/* millicent/kWh */
	dayplan.sell[n] = r->sell/1e5;
	dayplan.valid[n] = !r->buy_null && !r->sell_null;
	dayplan.n++;
}

static void dayplan_gas_row(void *priv) {
	dayplan_row_t *r = priv;
	int n = dayplan.gn;

	if (n == DAYPLAN_GAS_MAX) return;
	dayplan.gstart[n] = r->start;
	dayplan.gas[n] = r->buy/1e5;	/* millicent/m3 */
	dayplan.gvalid[n] = !r->buy_null;
	dayplan.gn++;
}

/* the prices with the fallback of Zonneplan (zonneplan_fetch.py, the
 * views of zonneplan_price.sql): after the last price of our own, the
 * ones of Zonneplan, so tomorrow is there as soon as either has it; our
 * own sentinel (NULL) at the end only when Zonneplan has nothing after it.
 * Without those views (the query fails) only our own, and the views are
 * tried again after a day. The parameters: from, from, from */
#define ZP_ELECTRICITY "SELECT epex_start, CAST(buy AS SIGNED), CAST(sell AS SIGNED) " \
	"FROM v_electricity_price WHERE epex_start >= ? AND (buy IS NOT NULL OR " \
	"epex_start > (SELECT COALESCE(MAX(zp_start), 0) FROM v_zonneplan_electricity)) " \
	"UNION ALL SELECT zp_start, CAST(buy AS SIGNED), CAST(sell AS SIGNED) " \
	"FROM v_zonneplan_electricity WHERE zp_start >= ? AND zp_start > (SELECT " \
	"COALESCE(MAX(epex_start), 0) FROM v_electricity_price WHERE buy IS NOT NULL " \
	"AND epex_start >= ?) ORDER BY 1"
/* gas per gas day, from the one that covers 'from' on; the parameters:
 * since (from - a day), from, since */
#define ZP_GAS "SELECT egsi_start, CAST(gas AS SIGNED) FROM v_gas_price WHERE egsi_start >= (" \
	"SELECT COALESCE(MAX(egsi_start), ?) FROM egsi WHERE egsi_start <= ?) AND (gas IS NOT NULL OR " \
	"egsi_start > (SELECT COALESCE(MAX(zp_start), 0) FROM v_zonneplan_gas)) " \
	"UNION ALL SELECT zp_start, CAST(gas AS SIGNED) FROM v_zonneplan_gas WHERE zp_start >= ? " \
	"AND zp_start >= (SELECT COALESCE(MAX(egsi_start), 0) FROM egsi WHERE egsi_price IS NOT NULL) " \
	"+ 86400 - 3600 ORDER BY 1"
#define ZP_RETRY	86400	/* s, the views of Zonneplan again after a failure */

/* failed: of the caller (one per thread and query), when the views
 * failed; rows: a count that the row function increments, reset when
 * the query with the views failed halfway */
static int zp_query(data_t *d, MYSQL_BIND *result, const char *with, MYSQL_BIND *pwith,
		const char *own, MYSQL_BIND *pown, void (*row)(void *), void *priv,
		int *rows, time_t *failed) {
	time_t now = monotonic_s();
	int n = rows ? *rows : 0;

	if (!*failed || now - *failed >= ZP_RETRY) {
		if (!do_mysql_query_rows(d, result, with, pwith, row, priv)) {
			if (*failed) VERBOSE("prices: the fallback of Zonneplan works (again)");
			*failed = 0;
			return 0;
		}
		if (!*failed) VERBOSE("prices: no views of Zonneplan (zonneplan_price.sql), our own "
				"prices only; trying again in a day");
		*failed = now;
		if (rows) *rows = n;
	}
	return do_mysql_query_rows(d, result, own, pown, row, priv);
}

/* the gas prices from the gas day that covers q on (v_gas_price, as the
 * status page); on an error the old ones are kept */
static void dayplan_gas(data_t *d, long long q) {
	long long since = q - 86400, from = q;
	int old_n = dayplan.gn;
	dayplan_row_t r;
	MYSQL_BIND param[3] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &since },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &since },
	};
	MYSQL_BIND result[2] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.buy, .is_null = &r.buy_null },
	};

	dayplan.gn = 0;
	if (zp_query(d, result, ZP_GAS, param, "SELECT egsi_start, CAST(gas AS SIGNED) "
				"FROM v_gas_price WHERE egsi_start >= ("
				"SELECT COALESCE(MAX(egsi_start), ?) FROM egsi WHERE egsi_start <= ?) "
				"ORDER BY egsi_start", param, dayplan_gas_row, &r, &dayplan.gn, &dayplan.zp_gas_failed)) {
		if (!dayplan.warned_gas) WARNING("day planner: unable to get the gas prices");
		dayplan.warned_gas = 1;
		dayplan.gn = old_n;
		return;
	}
	dayplan.warned_gas = 0;
}

/* the gas price (EUR/m3) at s: of the gas day that covers it, after the
 * last known one the last known one (gas changes slowly); NAN if none */
static double dayplan_gas_price(long long s) {
	double g = NAN;

	for (int i = 0; i < dayplan.gn && dayplan.gstart[i] <= s; i++)
		if (dayplan.gvalid[i]) g = dayplan.gas[i];
	return g;
}

/* the indoor units for the COP (the chart of the price of heat and the
 * planner use the same): the ones that heat now; none: the ones set to
 * heat in HA (they start when the heat pump is cheaper); none: one FTXP20;
 * under data.mutex */
static void heat_units(data_t *d, int *n20, int *n25) {
	config_t *c = &d->cfg;

	*n20 = *n25 = 0;
	for (int i = 0; i < c->no_aircos; i++) {
		json_t *s = c->aircos[i].state;
		const char *mode = json_string_value(json_object_get(s, "mode"));
		if (!s || !json_is_true(json_object_get(s, "power")) || !mode ||
				(strcasecmp(mode, "heat") && strcasecmp(mode, "H"))) continue;
		if (c->aircos[i].ftxp25) (*n25)++;
		else (*n20)++;
	}
	if (*n20 + *n25) return;
	for (int i = 0; i < c->no_aircos; i++) {
		if (c->aircos[i].am_mode != AM_HEAT || !c->aircos[i].no_rooms) continue;
		if (c->aircos[i].ftxp25) (*n25)++;
		else (*n20)++;
	}
}

/* the COP of the heat pump at t_out (heat_units, cop.c); NAN if t_out is
 * unknown */
static double dayplan_cop(data_t *d, double t_out) {
	int n20, n25, n;
	double cop;

	if (isnan(t_out)) return NAN;
	pthread_mutex_lock(&d->mutex);
	heat_units(d, &n20, &n25);
	pthread_mutex_unlock(&d->mutex);
	n = n20 + n25 ? n20 + n25 : 1;
	if (n > 5) n = 5;
	cop = cop_5mxm90n(n, t_out, DAYPLAN_HEAT_LOAD, n25 > 0, NULL, NULL);
	return cop > 0 ? cop : NAN;
}

typedef struct dayplan_fit_row_s {
	long long start, buy, sell;
	double share, dew, des;
	my_bool buy_null, sell_null, share_null, dew_null, des_null;
	int n, m;			/* rows, rows with the German index */
} dayplan_fit_row_t;

/* the variables of the model of the prices */
enum { DPF_SHARE, DPF_DEW, DPF_DES, DPF_GAS, DPF_DAY, DPF_N = DPF_DAY + DP_DAY_VARS };
/* DPF_DAY..: the kind of day by the hour (dp_day_vars), from the time;
 * the others are kept per quarter (dayplan_F) */
/* groups of them that are added when they help, bits of dayplan.mask */
#define DPM_DE		1	/* the German wind and solar index */
#define DPM_DAY		2	/* Saturday, Sunday or holiday */
#define DPM_GAS		4	/* the gas price */
static const char *dpm_names[] = { "German weather", "kind of day", "gas price" };

static double dayplan_fx[DAYPLAN_FIT_MAX], dayplan_fb[DAYPLAN_FIT_MAX], dayplan_fs[DAYPLAN_FIT_MAX];
static int dayplan_fh[DAYPLAN_FIT_MAX];
static long long dayplan_ft[DAYPLAN_FIT_MAX];
static double dayplan_F[DAYPLAN_FIT_MAX][DPF_DAY];	/* NAN: not known */
static unsigned char dayplan_fk[DAYPLAN_FIT_MAX][3];	/* the kinds of the day before, the day, after */
static float dayplan_fhr[DAYPLAN_FIT_MAX];		/* the local hour (the middle of the quarter) */
static double dayplan_fw[DAYPLAN_FIT_MAX];	/* the weight of a quarter, dayplan_weights */
/* the variables of one model, its rows */
static double dayplan_kx[DPF_N*DAYPLAN_FIT_MAX], dayplan_kb[DAYPLAN_FIT_MAX], dayplan_ks[DAYPLAN_FIT_MAX];
static int dayplan_kh[DAYPLAN_FIT_MAX];
static double dayplan_kw[DAYPLAN_FIT_MAX];

/* the weight of the quarters for the fit, seen from now: the recent days
 * fully (exp(-age/30 days)), a day of an earlier year by how close it is
 * in the time of year (a Gauss of season days), a little less per year
 * back (x 0.7); the larger of both. So last December counts in December,
 * last June hardly. season 0: every quarter 1 */
#define DAYPLAN_RECENT		(30*86400.0)
#define DAYPLAN_YEAR_DECAY	0.7
static void dayplan_weights(int n, long long now, int season) {
	for (int i = 0; i < n; i++) {
		double age = now - dayplan_ft[i], dd, s;
		if (!season) {
			dayplan_fw[i] = 1;
			continue;
		}
		// the distance in the time of year, days, -182.6 .. 182.6
		dd = fmod(age/86400.0, 365.2425);
		if (dd > 365.2425/2) dd -= 365.2425;
		s = exp(-0.5*(dd/season)*(dd/season))*pow(DAYPLAN_YEAR_DECAY, age/(365.2425*86400));
		dayplan_fw[i] = fmax(s, exp(-age/DAYPLAN_RECENT));
	}
}

/* the kinds of day (dp_day_kind) of the day before, the day and the day
 * after the quarter that starts at s, and its local hour (its middle) */
static double dayplan_day_kinds(long long s, unsigned char *k) {
	time_t t = s + DAYPLAN_QUARTER/2;
	struct tm tm, d;

	localtime_r(&t, &tm);
	for (int i = -1; i <= 1; i++) {
		time_t u;
		d = tm;
		d.tm_mday += i;
		d.tm_hour = 12;
		d.tm_min = d.tm_sec = 0;
		d.tm_isdst = -1;
		u = mktime(&d);
		localtime_r(&u, &d);
		k[i + 1] = dp_day_kind(d.tm_year + 1900, d.tm_mon + 1, d.tm_mday, d.tm_wday);
	}
	return tm.tm_hour + tm.tm_min/60.0 + tm.tm_sec/3600.0;
}

/* the variables of a mask in order: the share, then the groups */
static int dayplan_vars(int mask, int *v) {
	int k = 0;

	v[k++] = DPF_SHARE;
	if (mask & DPM_DE) { v[k++] = DPF_DEW; v[k++] = DPF_DES; }
	if (mask & DPM_DAY) for (int j = 0; j < DP_DAY_VARS; j++) v[k++] = DPF_DAY + j;
	if (mask & DPM_GAS) v[k++] = DPF_GAS;	/* the last: dayplan_predict */
	return k;
}

/* the rows (of the first n) that have every variable of need (a mask),
 * as k variables of mask into dayplan_k*; returns the number of rows */
static int dayplan_rows(int n, int need, int mask, int *k) {
	int v[DPF_N], vn[DPF_N], nn = dayplan_vars(need, vn), m = 0;

	*k = dayplan_vars(mask, v);
	for (int i = 0; i < n; i++) {
		int ok = 1;
		double F[DPF_N];
		for (int j = 0; j < nn && ok; j++) ok = vn[j] >= DPF_DAY || isfinite(dayplan_F[i][vn[j]]);
		if (!ok) continue;
		memcpy(F, dayplan_F[i], sizeof(dayplan_F[i]));
		if (mask & DPM_DAY) dp_day_vars(dayplan_fk[i][0], dayplan_fk[i][1], dayplan_fk[i][2],
				dayplan_fhr[i], F + DPF_DAY);
		for (int j = 0; j < *k; j++) dayplan_kx[m*(*k) + j] = F[v[j]];
		dayplan_kb[m] = dayplan_fb[i];
		dayplan_ks[m] = dayplan_fs[i];
		dayplan_kh[m] = dayplan_fh[i];
		dayplan_kw[m] = dayplan_fw[i];
		m++;
	}
	return m;
}

static void dayplan_fit_row(void *priv) {
	dayplan_fit_row_t *r = priv;

	if (r->n == DAYPLAN_FIT_MAX || r->buy_null || r->sell_null || r->share_null) return;
	dayplan_fx[r->n] = r->share;
	dayplan_fb[r->n] = r->buy/1e5;
	dayplan_fs[r->n] = r->sell/1e5;
	dayplan_fh[r->n] = r->start/3600%24;
	dayplan_ft[r->n] = r->start;
	dayplan_fhr[r->n] = dayplan_day_kinds(r->start, dayplan_fk[r->n]);
	dayplan_F[r->n][DPF_SHARE] = r->share;
	dayplan_F[r->n][DPF_DEW] = r->dew_null ? NAN : r->dew;
	dayplan_F[r->n][DPF_DES] = r->des_null ? NAN : r->des;
	dayplan_F[r->n][DPF_GAS] = NAN;		/* dayplan_fit_gas */
	if (!r->dew_null && !r->des_null) r->m++;
	r->n++;
}

/* the gas price of every row of the fit (v_gas_price, per gas day: the
 * last one that started before the quarter); returns the rows with one */
typedef struct dayplan_gas_hist_s {
	long long start, gas;
	my_bool null;
	int n;
	long long s[1024];
	double g[1024];
} dayplan_gas_hist_t;

static void dayplan_gas_hist_row(void *priv) {
	dayplan_gas_hist_t *h = priv;

	if (h->null || h->n == 1024) return;
	h->s[h->n] = h->start;
	h->g[h->n] = h->gas/1e5;
	h->n++;
}

static int dayplan_fit_gas(data_t *d, int n, long long from) {
	static dayplan_gas_hist_t h;
	long long since = from - 2*86400;
	MYSQL_BIND param[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &since } };
	MYSQL_BIND res[2] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &h.start },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &h.gas, .is_null = &h.null },
	};
	int m = 0;

	h.n = 0;
	dayplan.gas_last = NAN;
	if (do_mysql_query_rows(d, res, "SELECT egsi_start, CAST(gas AS SIGNED) FROM v_gas_price "
				"WHERE egsi_start >= ? ORDER BY egsi_start", param, dayplan_gas_hist_row, &h))
		return 0;
	for (int i = 0, j = 0; i < n; i++) {
		while (j + 1 < h.n && h.s[j + 1] <= dayplan_ft[i]) j++;
		if (h.n && h.s[j] <= dayplan_ft[i] && dayplan_ft[i] - h.s[j] < 2*86400) {
			dayplan_F[i][DPF_GAS] = h.g[j];
			m++;
		}
	}
	if (h.n) dayplan.gas_last = h.g[h.n - 1];
	return m;
}

static void dayplan_ned_row(void *priv) {
	dayplan_fit_row_t *r = priv;

	if (dayplan.ned_n == DAYPLAN_NED_MAX || r->share_null) return;
	dayplan.ned_start[dayplan.ned_n] = r->start;
	dayplan.ned_share[dayplan.ned_n] = r->share;
	dayplan.ned_de[dayplan.ned_n][0] = r->dew_null ? NAN : r->dew;
	dayplan.ned_de[dayplan.ned_n][1] = r->des_null ? NAN : r->des;
	dayplan.ned_n++;
}

/* the estimated buy price in the quarter that starts at s, with the
 * Dutch share and the German wind and solar index (NAN: not known), with
 * the model that was chosen; the gas price: of its gas day, after the
 * last known one the last one */
static double dayplan_predict_model(long long s, double share, double dew, double des) {
	int hour = s/3600%24, v[DPF_N], k, mask = dayplan.mask;
	unsigned char kinds[3];
	double F[DPF_N], x[DPF_N], g = dayplan_gas_price(s);
	const dp_pricefit_t *f = &dayplan.fit_m;

	if (!dayplan.fit_m.n) return dp_fit_buy(&dayplan.fit, hour, share);
	if ((mask & DPM_DE) && !(isfinite(dew) && isfinite(des))) {
		if (!dayplan.fit_m_nde.n) return dp_fit_buy(&dayplan.fit, hour, share);
		mask &= ~DPM_DE;
		f = &dayplan.fit_m_nde;
	}
	F[DPF_SHARE] = share;
	F[DPF_DEW] = dew;
	F[DPF_DES] = des;
	double hr = dayplan_day_kinds(s, kinds);
	dp_day_vars(kinds[0], kinds[1], kinds[2], hr, F + DPF_DAY);
	F[DPF_GAS] = isfinite(g) ? g : dayplan.gas_last;
	k = dayplan_vars(mask, v);
	for (int j = 0; j < k; j++) x[j] = F[v[j]];
	if (!isfinite(x[k - 1])) return dp_fit_buy(&dayplan.fit, hour, share);
	return dp_fit_buyk(f, hour, x);
}

/* the estimate: the model, shifted by what it was off lately */
static double dayplan_predict(long long s, double share, double dew, double des) {
	return dayplan_predict_model(s, share, dew, des) + dayplan.level;
}

/* the level: the mean of known - estimated over the last fit_level days
 * of the quarters of the fit (n, in the order of time). The weights of
 * the fit (a year back counts) follow a change in the level of the
 * prices slowly: autumn 2026 was 40 ct where the year before was 26; on
 * the prices of 2024-2026 two days ahead: 7 ct too low on average over
 * the last four months, with the level of the last 3 days 0.5 ct (rms
 * 10.1 -> 6.7 ct, the model without the share) */
static void dayplan_level(int n, int days) {
	double sum = 0;
	int m = 0;

	dayplan.level = 0;
	dayplan.level_n = 0;
	if (!days || !n || !dayplan.fit.n) return;
	for (int i = n - 1; i >= 0 && dayplan_ft[i] >= dayplan_ft[n - 1] - days*86400LL; i--) {
		double e = dayplan_predict_model(dayplan_ft[i], dayplan_F[i][DPF_SHARE], dayplan_F[i][DPF_DEW],
				dayplan_F[i][DPF_DES]);
		if (!isfinite(e)) continue;
		sum += dayplan_fb[i] - e;
		m++;
	}
	if (m < 24) return;	/* less than 6 hours: not worth it */
	dayplan.level = sum/m;
	dayplan.level_n = m;
}

/* the share of wind (on land, at sea) and solar in the load of the
 * Netherlands, per quarter, from the table ned */
#define DAYPLAN_SHARE "SUM(IF(ned_type IN (1, 2, 51), ned_volume, 0))/" \
	"NULLIF(SUM(IF(ned_type = 59, ned_volume, 0)), 0)"
/* the German wind (201) and solar (202) index of de_weather.py */
#define DAYPLAN_DE "MAX(IF(ned_type = 201, ned_volume, NULL)), MAX(IF(ned_type = 202, ned_volume, NULL))"
/* a quarter counts when the four Dutch series are there */
#define DAYPLAN_NL4 "HAVING SUM(ned_type IN (1, 2, 51, 59)) = 4"

/* the state of the NED data (ned_fetch.py) and the coming days, for the
 * status page: per type and classification how far it goes, per day of
 * the forecast the share of wind and solar in the load and the price the
 * fit estimates from it; every hour, with the fit */
#define NED_DAYS		7
#define NED_WINDY		0.6	/* share: a lot of wind and sun */
#define NED_CALM		0.25	/* share: little: dark and calm */
#define NED_DUNKEL		0.10	/* share: hardly any: dunkelflaute */
#define NED_DUNKEL_DE		0.15	/* and the German wind index (if known) */

typedef struct ned_row_s {
	long long type, cl, start, fetched;
	double wind, solar, load, dew, des;
	my_bool null, dew_null, des_null;
} ned_row_t;

static json_t *ned_series;

static void ned_series_row(void *priv) {
	ned_row_t *r = priv;
	static const char *names[] = { [1] = "wind", [2] = "solar", [51] = "wind_offshore", [59] = "load",
		[201] = "de_wind", [202] = "de_solar", [203] = "nl_temp" };

	json_array_append_new(ned_series, json_pack("{s: s, s: s, s: I, s: I}",
				"type", r->type >= 0 && r->type <= 203 && names[r->type] ? names[r->type] : "?",
				"classification", r->cl == 1 ? "forecast" : "current",
				"until", (json_int_t)(r->start + DAYPLAN_QUARTER), "fetched", (json_int_t)r->fetched));
}

typedef struct ned_day_s {
	long long start;
	int n;
	double share, wind, solar, load, smin, smax, pmin, pmax, psum;
	long long smin_at, smax_at, pmin_at, pmax_at;
	int pn;
	double dew, des;		/* sums of the German index */
	int dn;
} ned_day_t;

static ned_day_t ned_days[NED_DAYS + 2];
static int ned_ndays;

/* the same per hour, for the chart and the table of the status page */
typedef struct ned_hour_s {
	long long start;
	int n, dn, pn;
	double wind, solar, load, share, dew, des, psum;
} ned_hour_t;

static ned_hour_t ned_hourly[(NED_DAYS + 2)*24];
static int ned_nhourly;

static void ned_hour_add(const ned_row_t *r, double share, double p) {
	long long h = r->start - r->start%3600;
	ned_hour_t *x;

	if (!ned_nhourly || ned_hourly[ned_nhourly - 1].start != h) {
		if (ned_nhourly == (NED_DAYS + 2)*24) return;
		x = &ned_hourly[ned_nhourly++];
		memset(x, 0, sizeof(*x));
		x->start = h;
	} else x = &ned_hourly[ned_nhourly - 1];
	x->n++;
	x->wind += r->wind;
	x->solar += r->solar;
	x->load += r->load;
	x->share += share;
	if (!r->dew_null && !r->des_null) {
		x->dew += r->dew;
		x->des += r->des;
		x->dn++;
	}
	if (isfinite(p)) {
		x->psum += p;
		x->pn++;
	}
}

static void ned_forecast_row(void *priv) {
	ned_row_t *r = priv;
	time_t t = r->start;
	struct tm tm;
	ned_day_t *day;
	double share;

	if (r->null || r->load <= 0) return;
	localtime_r(&t, &tm);
	tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
	tm.tm_isdst = -1;
	t = mktime(&tm);
	if (!ned_ndays || ned_days[ned_ndays - 1].start != t) {
		if (ned_ndays == NED_DAYS + 2) return;
		day = &ned_days[ned_ndays++];
		memset(day, 0, sizeof(*day));
		day->start = t;
		day->smin = day->pmin = INFINITY;
		day->smax = day->pmax = -INFINITY;
	} else day = &ned_days[ned_ndays - 1];
	share = (r->wind + r->solar)/r->load;
	day->n++;
	day->share += share;
	day->wind += r->wind;
	day->solar += r->solar;
	day->load += r->load;
	if (share < day->smin) { day->smin = share; day->smin_at = r->start; }
	if (share > day->smax) { day->smax = share; day->smax_at = r->start; }
	if (!r->dew_null && !r->des_null) {
		day->dew += r->dew;
		day->des += r->des;
		day->dn++;
	}
	double p = NAN;
	if (dayplan.fit.n) {
		p = dayplan_predict(r->start, share, r->dew_null ? NAN : r->dew,
				r->des_null ? NAN : r->des);
		day->psum += p;
		day->pn++;
		if (p < day->pmin) { day->pmin = p; day->pmin_at = r->start; }
		if (p > day->pmax) { day->pmax = p; day->pmax_at = r->start; }
	}
	ned_hour_add(r, share, p);
}

static json_t *ned_num(double x, double scale) {
	return isfinite(x) ? json_real(round(x*scale)/scale) : json_null();
}

/* the model of the prices: what it uses, how good it was on quarters it
 * had not seen, its slopes (EUR/kWh per unit) */
static json_t *dayplan_de_json(void) {
	json_t *o, *used = json_array(), *hold = json_object(), *sl = json_object();
	int v[DPF_N], k = dayplan_vars(dayplan.mask, v);
	static const char *vn[] = { "share", "de_wind", "de_solar", "gas" };
	// the kind of day by the hour: saturday_00 .. saturday_24, sunday_*
	// (or holiday), monday_00 .. _06, friday_15 .. _24 (dp_day_vars)
	static const struct { const char *name; int h0, n; } dv[] = {
		{ "saturday", 0, 9 }, { "sunday", 0, 9 }, { "monday", 0, 3 }, { "friday", 15, 4 } };

	for (int g = 0; g < 3; g++) if (dayplan.mask & 1 << g) json_array_append_new(used, json_string(dpm_names[g]));
	for (int m = 0; m < 8; m++) if (isfinite(dayplan.hold[m])) {
		char name[80] = "share";
		for (int g = 0; g < 3; g++) if (m & 1 << g) {
			strcat(name, " + ");
			strcat(name, dpm_names[g]);
		}
		json_object_set_new(hold, name, ned_num(dayplan.hold[m], 10000));
	}
	if (dayplan.fit_m.n) for (int j = 0; j < k && j < dayplan.fit_m.k; j++) {
		if (v[j] < DPF_DAY) json_object_set_new(sl, vn[v[j]], ned_num(dayplan.fit_m.slopes[j], 10000));
		else {
			int x = v[j] - DPF_DAY, g = 0;
			char name[32];
			while (x >= dv[g].n) x -= dv[g++].n;
			snprintf(name, sizeof(name), "%s_%02d", dv[g].name, dv[g].h0 + 3*x);
			json_object_set_new(sl, name, ned_num(dayplan.fit_m.slopes[j], 10000));
		}
	}
	o = json_pack("{s: i, s: i, s: i, s: o, s: o, s: o, s: o}", "quarters", dayplan.de_quarters,
			"gas_quarters", dayplan.gas_quarters, "selected_on", dayplan.sel_quarters,
			"used", used, "holdout", hold, "slopes", sl,
			"holdout_rms", ned_num(dayplan.hold[dayplan.mask], 10000));
	json_object_set_new(o, "holdout_rms_nl", ned_num(dayplan.hold[0], 10000));
	json_object_set_new(o, "level", dayplan.level_n ? ned_num(dayplan.level, 10000) : json_null());
	json_object_set_new(o, "level_quarters", json_integer(dayplan.level_n));
	return o;
}

static void dayplan_nothing(void *priv) { }

/* the outages of the French nuclear fleet (fetch.plants, the table
 * plant_outage): per unit the largest loss at a time */
#define PLANT_MAX	400
#define PLANT_LIST	8		/* units listed on the status page */
typedef struct plant_row_s {
	char name[65];
	unsigned long name_len;
	long long start, end;
	double mw, pmax;
	int n;
	struct { char name[65]; long long start, end; double mw, pmax; } o[PLANT_MAX];
} plant_row_t;

static void plant_row(void *priv) {
	plant_row_t *r = priv;

	if (r->n == PLANT_MAX) return;
	snprintf(r->o[r->n].name, sizeof(r->o[r->n].name), "%.*s", (int)r->name_len, r->name);
	r->o[r->n].start = r->start;
	r->o[r->n].end = r->end;
	r->o[r->n].mw = r->mw;
	r->o[r->n].pmax = r->pmax;
	r->n++;
}

/* MW lost at t; with list: the units (largest loss first, at most
 * PLANT_LIST) as [name, MW, of MW, until] */
static double plant_lost(const plant_row_t *r, long long t, json_t *list) {
	int k[PLANT_MAX], m = 0;
	double sum = 0;

	for (int i = 0; i < r->n; i++) {
		int j;
		if (!(r->o[i].start <= t && t < r->o[i].end)) continue;
		for (j = 0; j < m; j++) if (!strcmp(r->o[k[j]].name, r->o[i].name)) break;
		if (j == m) k[m++] = i;
		else if (r->o[i].mw > r->o[k[j]].mw) k[j] = i;
	}
	for (int j = 0; j < m; j++) sum += r->o[k[j]].mw;
	if (list) {
		// largest first (m is small: selection)
		for (int a = 0; a < m && a < PLANT_LIST; a++) {
			int b = a;
			for (int c = a + 1; c < m; c++) if (r->o[k[c]].mw > r->o[k[b]].mw) b = c;
			int t2 = k[a]; k[a] = k[b]; k[b] = t2;
			json_array_append_new(list, json_pack("{s: s, s: f, s: f, s: I}",
						"name", r->o[k[a]].name, "mw", round(r->o[k[a]].mw),
						"pmax", round(r->o[k[a]].pmax), "until", (json_int_t)r->o[k[a]].end));
		}
	}
	return sum;
}

static json_t *plants_json(data_t *d, long long now, json_t *days) {
	static plant_row_t r;
	long long from = now, to = now + NED_DAYS*86400LL, fetched = 0;
	MYSQL_BIND param[2] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &to },
	};
	MYSQL_BIND res[5] = {
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = r.name, .buffer_length = sizeof(r.name) - 1,
			.length = &r.name_len },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.end },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.mw },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.pmax },
	};
	MYSQL_BIND fres[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &fetched } };
	json_t *units, *o;

	static long long failed;	/* no table: try again after a day, not every hour */

	r.n = 0;
	if (failed && now - failed < 86400) return json_null();
	failed = 0;
	if (do_mysql_query_rows(d, fres, "SELECT COALESCE(MAX(po_fetched), 0) FROM plant_outage",
				NULL, dayplan_nothing, NULL)) {
		VERBOSE("no table plant_outage (plant_outage.sql, fetch.plants): the French "
				"nuclear fleet is not shown; trying again in a day");
		failed = now;
		return json_null();
	}
	if (!fetched) return json_null();
	if (do_mysql_query_rows(d, res, "SELECT po_name, po_start, po_end, po_pmax - po_pavail, "
				"po_pmax FROM plant_outage WHERE po_fuel LIKE 'Nucl%aire' AND po_end > ? "
				"AND po_start < ? ORDER BY po_start", param, plant_row, &r)) return json_null();
	units = json_array();
	o = json_pack("{s: I, s: f, s: i}", "fetched", (json_int_t)fetched,
			"now_mw", round(plant_lost(&r, now, units)), "fleet_mw", 63000);
	json_object_set_new(o, "units", units);
	for (size_t i = 0; i < json_array_size(days); i++) {
		json_t *dj = json_array_get(days, i);
		long long noon = json_integer_value(json_object_get(dj, "start")) + 12*3600;
		json_object_set_new(dj, "fr_nuclear_out_mw", json_real(round(plant_lost(&r, noon, NULL))));
	}
	return o;
}

static void ned_status(data_t *d, long long q) {
	ned_row_t r = { 0 };
	long long from = q, to = q + NED_DAYS*86400LL;
	MYSQL_BIND param[2] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &to },
	};
	MYSQL_BIND sres[4] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.type },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.cl },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.fetched },
	};
	MYSQL_BIND fres[6] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.wind, .is_null = &r.null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.solar },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.load },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.dew, .is_null = &r.dew_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.des, .is_null = &r.des_null },
	};
	json_t *j, *days = json_array(), *hours = json_array();
	char *text;

	ned_series = json_array();
	if (do_mysql_query_rows(d, sres, "SELECT ned_type, ned_classification, MAX(ned_start), "
				"MAX(ned_fetched) FROM ned GROUP BY ned_type, ned_classification "
				"ORDER BY ned_classification, ned_type", NULL, ned_series_row, &r)) {
		json_decref(ned_series);
		json_decref(days);
		json_decref(hours);
		return;
	}
	ned_ndays = ned_nhourly = 0;
	if (!do_mysql_query_rows(d, fres, "SELECT ned_start, "
				"SUM(IF(ned_type IN (1, 51), ned_volume, 0)), "
				"SUM(IF(ned_type = 2, ned_volume, 0)), SUM(IF(ned_type = 59, ned_volume, 0)), "
				DAYPLAN_DE " FROM ned WHERE ned_classification = 1 AND ned_start >= ? "
				"AND ned_start < ? GROUP BY ned_start " DAYPLAN_NL4 " ORDER BY ned_start", param,
				ned_forecast_row, &r))
		for (int i = 0; i < ned_ndays; i++) {
			ned_day_t *x = &ned_days[i];
			double share = x->share/x->n;
			json_array_append_new(days, json_pack("{s: I, s: i, s: o, s: o, s: I, s: o, s: I, "
						"s: o, s: o, s: o, s: s, s: o, s: o, s: o, s: o, s: o}",
					"start", (json_int_t)x->start, "quarters", x->n,
					"share", ned_num(share, 1000),
					"share_min", ned_num(x->smin, 1000), "share_min_at", (json_int_t)x->smin_at,
					"share_max", ned_num(x->smax, 1000), "share_max_at", (json_int_t)x->smax_at,
					"wind_gwh", ned_num(x->wind/1e6, 10), "solar_gwh", ned_num(x->solar/1e6, 10),
					"load_gwh", ned_num(x->load/1e6, 10),
					"kind", share >= NED_WINDY ? "much wind and sun" :
						share <= NED_DUNKEL && (!x->dn || x->dew/x->dn <= NED_DUNKEL_DE) ?
						"dunkelflaute" : share <= NED_CALM ?
						"little wind and sun" : "",
					"price", x->pn ? ned_num(x->psum/x->pn, 10000) : json_null(),
					"price_min", x->pn ? ned_num(x->pmin, 10000) : json_null(),
					"price_min_at", x->pn ? json_integer(x->pmin_at) : json_null(),
					"price_max", x->pn ? ned_num(x->pmax, 10000) : json_null(),
					"price_max_at", x->pn ? json_integer(x->pmax_at) : json_null()));
			json_t *dj = json_array_get(days, json_array_size(days) - 1);
			json_object_set_new(dj, "de_wind", x->dn ? ned_num(x->dew/x->dn, 1000) : json_null());
			json_object_set_new(dj, "de_solar", x->dn ? ned_num(x->des/x->dn, 1000) : json_null());
		}
	// per hour: [ start, wind, sun, load (GW, the mean of the quarters),
	// share of wind and sun in the load, German wind and sun index,
	// estimated price (EUR/kWh) ]
	for (int i = 0; i < ned_nhourly; i++) {
		ned_hour_t *x = &ned_hourly[i];
		double q = 4.0/x->n/1e6;	/* kWh per quarter -> GW */
		json_array_append_new(hours, json_pack("[I, o, o, o, o, o, o, o]", (json_int_t)x->start,
				ned_num(x->wind*q, 100), ned_num(x->solar*q, 100), ned_num(x->load*q, 100),
				ned_num(x->share/x->n, 1000),
				x->dn ? ned_num(x->dew/x->dn, 1000) : json_null(),
				x->dn ? ned_num(x->des/x->dn, 1000) : json_null(),
				x->pn ? ned_num(x->psum/x->pn, 10000) : json_null()));
	}
	j = json_pack("{s: I, s: o, s: o, s: o, s: i, s: i}", "time", (json_int_t)time(NULL),
			"series", ned_series, "days", days, "hours", hours,
			"fit_quarters", dayplan.fit_quarters, "fit_needed", 7*96);
	if (dayplan.fit.n) json_object_set_new(j, "fit", json_pack("{s: f, s: f, s: f}",
				"slope", round(10000*dayplan.fit.slope)/10000, "rms", round(10000*dayplan.fit.rms)/10000,
				"spread", round(10000*dayplan.fit.spread)/10000));
	json_object_set_new(j, "de", dayplan_de_json());
	json_object_set_new(j, "fr_nuclear", plants_json(d, time(NULL), days));
	text = json_dumps(j, JSON_COMPACT|JSON_REAL_PRECISION(10));
	json_decref(j);
	pthread_mutex_lock(&d->solar_mutex);
	free(d->ned_json);
	d->ned_json = text;
	pthread_mutex_unlock(&d->solar_mutex);
}

/* the model of the prices: on the quarters that have every group that is
 * there enough (a week), fitted on the first three quarters and tested
 * on the last quarter of them (holdout), the groups (German weather, kind
 * of day, gas price) are added one by one, the best first, as long as it
 * gets at least 2% better; then fitted on all quarters that have what it
 * uses */
#define DAYPLAN_DE_HOLDOUT	0.25
#define DAYPLAN_DE_BETTER	0.98	/* at least 2% lower rms */
static void dayplan_select(int n) {
	int universe = DPM_DAY, k, rows, mask = 0, old = dayplan.mask;
	double best, hf;

	for (int m = 0; m < 8; m++) dayplan.hold[m] = NAN;
	memset(&dayplan.fit_m, 0, sizeof(dayplan.fit_m));
	memset(&dayplan.fit_m_nde, 0, sizeof(dayplan.fit_m_nde));
	dayplan.mask = 0;
	dayplan.sel_quarters = 0;
	if (!dayplan.fit.n) return;
	if (dayplan.de_quarters >= 7*96) universe |= DPM_DE;
	if (dayplan.gas_quarters >= 7*96) universe |= DPM_GAS;
	// the quarters to choose on: with everything there is; too few: without
	// the German weather (it came later)
	rows = dayplan_rows(n, universe, 0, &k);
	if (rows < 7*96 && (universe & DPM_DE)) {
		universe &= ~DPM_DE;
		rows = dayplan_rows(n, universe, 0, &k);
	}
	if (rows < 7*96) return;
	dayplan.sel_quarters = rows;
	dayplan_rows(n, universe, 0, &k);
	// the holdout: the last quarter of them, at most the last two weeks
	// (seen from now: the weights fit those)
	hf = rows > 56*96 ? 14*96.0/rows : DAYPLAN_DE_HOLDOUT;
	best = dayplan.hold[0] = dp_fit_holdoutw(dayplan_kx, k, dayplan_kb, dayplan_ks, dayplan_kh,
			dayplan_kw, rows, 7*96*(1 - DAYPLAN_DE_HOLDOUT), hf);
	if (!isfinite(best)) return;
	for (;;) {
		int add = 0;
		double b = best;
		for (int g = 1; g < 8; g <<= 1) {
			if (!(universe & g) || (mask & g)) continue;
			dayplan_rows(n, universe, mask | g, &k);
			double h = dayplan.hold[mask | g] = dp_fit_holdoutw(dayplan_kx, k, dayplan_kb,
					dayplan_ks, dayplan_kh, dayplan_kw, rows, 7*96*(1 - DAYPLAN_DE_HOLDOUT), hf);
			if (h < b) { b = h; add = g; }
		}
		// at least 2% better, and at least 0.01 ct (not rounding noise)
		if (!add || !(b < DAYPLAN_DE_BETTER*best) || best - b < 1e-4) break;
		mask |= add;
		best = b;
	}
	// fitted on all quarters that have what it uses
	rows = dayplan_rows(n, mask, mask, &k);
	if (dp_fit_pricesw(dayplan_kx, k, dayplan_kb, dayplan_ks, dayplan_kh, dayplan_kw, rows, 7*96,
				&dayplan.fit_m)) {
		memset(&dayplan.fit_m, 0, sizeof(dayplan.fit_m));
		return;
	}
	if (mask & DPM_DE) {
		rows = dayplan_rows(n, mask & ~DPM_DE, mask & ~DPM_DE, &k);
		if (dp_fit_pricesw(dayplan_kx, k, dayplan_kb, dayplan_ks, dayplan_kh, dayplan_kw, rows, 7*96,
					&dayplan.fit_m_nde))
			memset(&dayplan.fit_m_nde, 0, sizeof(dayplan.fit_m_nde));
	}
	dayplan.mask = mask;
	if (mask != old || !mask) {
		char what[80] = "";
		for (int g = 0; g < 3; g++) if (mask & 1 << g) {
			strcat(what, " + ");
			strcat(what, dpm_names[g]);
		}
		VERBOSE("day planner: prices from the share%s (holdout rms %.4f EUR/kWh, the share "
				"alone %.4f; chosen on %d quarters)", what, best, dayplan.hold[0],
				dayplan.sel_quarters);
	}
}

/* fit the prices on the share of the last days (every hour, and when
 * ned_fetch.py stored something new), and the
 * forecast of the share after the known prices; 1 if the forecast changed */
static int dayplan_ned(data_t *d, long long q, long long until, time_t now) {
	config_t *c = &d->cfg;
	dayplan_fit_row_t r = { 0 };
	long long from = q - c->dayplan_fit_days*86400LL, end = until + c->dayplan_extend*3600LL;
	MYSQL_BIND param[2] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from },
	};
	MYSQL_BIND result[6] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.buy, .is_null = &r.buy_null },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.sell, .is_null = &r.sell_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.share, .is_null = &r.share_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.dew, .is_null = &r.dew_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.des, .is_null = &r.des_null },
	};
	int old_n = dayplan.ned_n;
	long long old_last = old_n ? dayplan.ned_start[old_n - 1] : 0;

	if (!c->dayplan_extend) return 0;
	{	// a fetch since the last fit: don't wait for the hour
		long long last = 0;
		MYSQL_BIND lres[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &last } };
		if (!do_mysql_query_rows(d, lres, "SELECT COALESCE(MAX(ned_fetched), 0) FROM ned",
					NULL, dayplan_nothing, NULL) && last != dayplan.ned_fetched) {
			dayplan.ned_fetched = last;
			dayplan.fit_fetched = 0;
		}
	}
	if (!dayplan.fit_fetched || now - dayplan.fit_fetched >= DAYPLAN_FIT_REFRESH) {
		dayplan.fit_fetched = now;
		if (do_mysql_query_rows(d, result, "SELECT epex_start, CAST(buy AS SIGNED), "
					"CAST(sell AS SIGNED), n.share, n.dew, n.des FROM v_electricity_price JOIN "
					"(SELECT ned_start, " DAYPLAN_SHARE " AS share, "
					"MAX(IF(ned_type = 201, ned_volume, NULL)) AS dew, "
					"MAX(IF(ned_type = 202, ned_volume, NULL)) AS des FROM ned "
					"WHERE ned_classification = 2 AND ned_start >= ? GROUP BY ned_start "
					DAYPLAN_NL4 ") AS n ON n.ned_start = epex_start "
					"WHERE epex_start >= ? ORDER BY epex_start", param, dayplan_fit_row, &r)) {
			if (!dayplan.warned_ned) WARNING("day planner: unable to read the table ned "
					"(see ned.sql, ned_fetch.py), no prices after the known ones");
			dayplan.warned_ned = 1;
			return 0;
		}
		dayplan.fit_quarters = r.n;
		dayplan_weights(r.n, time(NULL), c->dayplan_fit_season);
		if (dp_fit_pricesw(dayplan_fx, 1, dayplan_fb, dayplan_fs, dayplan_fh, dayplan_fw, r.n, 7*96,
					&dayplan.fit)) {
			if (!dayplan.warned_ned) WARNING("day planner: %d quarters of prices and NED "
					"data, too few to predict prices (a week is needed)", r.n);
			dayplan.warned_ned = 1;
		} else {
			dayplan.warned_ned = 0;
			VERBOSE("day planner: prices fitted on %d quarters of NED data: %.4f EUR/kWh "
					"per share of wind and solar in the load, rms %.4f EUR/kWh",
					r.n, dayplan.fit.slope, dayplan.fit.rms);
		}
		dayplan.de_quarters = r.m;
		dayplan.gas_quarters = dayplan_fit_gas(d, r.n, from);
		dayplan_select(r.n);
		dayplan_level(r.n, c->dayplan_fit_level);
		if (dayplan.level_n) VERBOSE("day planner: the estimate %+.4f EUR/kWh (what it was off on the "
				"last %d days, %d quarters)", dayplan.level, c->dayplan_fit_level, dayplan.level_n);
		// the status page: the data, the coming days (with the new fit)
		ned_status(d, q);
	}
	if (!dayplan.fit.n) return 0;

	// the forecast after the known prices
	param[0].buffer = &until;
	param[1].buffer = &end;
	dayplan.ned_n = 0;
	if (do_mysql_query_rows(d, result, "SELECT ned_start, NULL, NULL, " DAYPLAN_SHARE ", "
				DAYPLAN_DE " FROM ned WHERE ned_classification = 1 AND ned_start >= ? "
				"AND ned_start < ? GROUP BY ned_start " DAYPLAN_NL4 " ORDER BY ned_start", param,
				dayplan_ned_row, &r)) {
		dayplan.ned_n = 0;
		return old_n != 0;
	}
	return dayplan.ned_n != old_n || (dayplan.ned_n && dayplan.ned_start[dayplan.ned_n - 1] != old_last);
}

/* FNV-1a over the price rows of the planner (start, known, buy and sell in
 * millicent): a price that changed with the same quarters (a correction
 * of a tax, our own prices replacing the ones of Zonneplan) is a change */
static uint64_t dayplan_prices_hash(void) {
	uint64_t h = 1469598103934665603ULL;

	for (int k = 0; k < dayplan.n; k++) {
		long long v[4] = { dayplan.start[k], dayplan.valid[k],
			dayplan.valid[k] ? llround(dayplan.buy[k]*1e5) : 0,
			dayplan.valid[k] ? llround(dayplan.sell[k]*1e5) : 0 };
		const unsigned char *b = (const unsigned char *)v;
		for (size_t i = 0; i < sizeof(v); i++) {
			h ^= b[i];
			h *= 1099511628211ULL;
		}
	}
	return h;
}

/* the prices from quarter q on; 1 if they changed (a new plan is due):
 * other quarters, or the same ones with other prices */
static int dayplan_prices(data_t *d, long long q, time_t now) {
	long long from = q, old_last = dayplan.n ? dayplan.start[dayplan.n - 1] : 0;
	int old_n = dayplan.n;
	long long old_first = dayplan.n ? dayplan.start[0] : 0;
	uint64_t old_hash = dayplan.prices_hash;
	dayplan_row_t r;
	MYSQL_BIND param[3] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from },
	};
	MYSQL_BIND result[3] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.buy, .is_null = &r.buy_null },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.sell, .is_null = &r.sell_null },
	};

	if (dayplan.fetched && now - dayplan.fetched < (dayplan.failed ? DAYPLAN_RETRY :
				DAYPLAN_PRICES_REFRESH) && (!old_n || dayplan.start[0] == q))
		return 0;
	dayplan.n = 0;
	if (zp_query(d, result, ZP_ELECTRICITY " LIMIT 300", param, "SELECT epex_start, "
				"CAST(buy AS SIGNED), CAST(sell AS SIGNED) FROM v_electricity_price "
				"WHERE epex_start >= ? ORDER BY epex_start LIMIT 300",
				param, dayplan_price_row, &r, &dayplan.n, &dayplan.zp_failed)) {
		if (!dayplan.failed) WARNING("day planner: unable to get the electricity prices "
				"from the database");
		dayplan.failed = 1;
		dayplan.n = 0;
		dayplan.fetched = now;
		return old_n != 0;
	}
	dayplan.failed = 0;
	dayplan.fetched = now;
	dayplan.prices_hash = dayplan_prices_hash();
	// the gas: for the heat pump, and for the prices after the known ones
	if (d->cfg.dayplan_heat_pump || (dayplan.mask & DPM_GAS)) dayplan_gas(d, q);
	if (dayplan.n != old_n || (dayplan.n && dayplan.start[dayplan.n - 1] != old_last)) return 1;
	// the same quarters from the same one on: other prices are a change
	// too (a new quarter shifts the rows, and makes a new plan anyway)
	if (old_n && dayplan.n && old_first == q && dayplan.start[0] == q && dayplan.prices_hash != old_hash) {
		VERBOSE("day planner: prices changed (the same quarters), a new plan");
		return 1;
	}
	return 0;
}

static double dayplan_drain_w = -1;	/* W, from the soc thread, -1: none */
static double dayplan_deficit;		/* EUR per DC kWh below the reserve (keep_reserve) */
/* keeping the reserve (battery_plan), for the projection */
static int plan_keeping;

/* the energy above the reserve and between the reserve and full (DC kWh),
 * from the soc thread; -1 if not fresh */
static int dayplan_energy(data_t *d, double *e, double *emax, double *soc) {
	int ok;

	pthread_mutex_lock(&d->solar_mutex);
	ok = d->soc_est_when && monotonic_d() - d->soc_est_when < DAYPLAN_EST_FRESH &&
		d->soc_emax_kwh > 0;
	*e = d->soc_e_kwh;
	*emax = d->soc_emax_kwh;
	*soc = d->soc_est;
	dayplan_drain_w = d->soc_drain_ok ? d->soc_drain_w : -1;
	pthread_mutex_unlock(&d->solar_mutex);

	return ok ? 0 : -1;
}

/* W DC lost all the time: the drain learned by battery_soc, or standby */
static double dayplan_standby_w(const config_t *c, int *learned) {
	int l = c->dayplan_standby_learned && dayplan_drain_w >= 0;

	if (learned) *learned = l;
	return l ? dayplan_drain_w : c->dayplan_standby;
}

/* W AC to charge at when keeping the reserve: keep_power, or the power at
 * which the loss per kWh is lowest: the day planner's loss model (c0 + c1 P
 * + c2 P^2 W at P kW: sqrt(c0/c2) kW), else the one of battery_soc (per
 * inverter a + b P + c P^2: sqrt(a/c) W each) */
static double keep_power(const config_t *c) {
	double w;

	if (c->soc_keep_power > 0) return c->soc_keep_power;
	if (c->dayplan_lossmodel && c->dayplan_lc[0] > 0 && c->dayplan_lc[2] > 0)
		w = 1000*sqrt(c->dayplan_lc[0]/c->dayplan_lc[2]);
	else if (c->soc_loss[0] > 0 && c->soc_loss[2] > 0)
		w = c->soc_inverters*sqrt(c->soc_loss[0]/c->soc_loss[2]);
	else w = 2000;
	return round(fmax(500, w)/100)*100;
}

static void dayplan_params(data_t *d, double emax, dp_params_t *p) {
	config_t *c = &d->cfg;

	p->emax = emax;
	p->eta = c->dayplan_eta;
	p->pmax = c->dayplan_power/4000;
	p->loss = dayplan_standby_w(c, NULL)/4000;
	p->deficit = c->soc_keep ? dayplan_deficit : 0;
	p->margin = c->dayplan_margin;
	p->levels = c->dayplan_levels;
	p->modes = c->dayplan_modes;
	p->lossmodel = c->dayplan_lossmodel;
	memcpy(p->lc, c->dayplan_lc, sizeof(p->lc));
	memcpy(p->ld, c->dayplan_ld, sizeof(p->ld));
	p->nlev = c->dayplan_nlev;
	for (int l = 0; l < DP_LEVELS_MAX; l++) p->frac[l] = l < c->dayplan_nlev ? c->dayplan_frac[l] : 1;
	p->pulse = c->dayplan_pulse;
}

/* W AC of the most efficient power P* of CHARGE or DISCHARGE (cmd) at
 * which a slower one of the day planner is done for part of the quarter,
 * 0: no pulse */
static double dayplan_pulse_w(const config_t *c, int cmd) {
	dp_params_t p = { .pulse = c->dayplan_pulse, .lossmodel = c->dayplan_lossmodel,
		.pmax = c->dayplan_power/4000 };

	memcpy(p.lc, c->dayplan_lc, sizeof(p.lc));
	memcpy(p.ld, c->dayplan_ld, sizeof(p.ld));
	return 4000*dp_pulse_ac(&p, cmd);
}

/* " at 6.9 kW", or "" */
static const char *dayplan_power_label(double w) {
	static char buf[32];

	if (isnan(w)) return "";
	snprintf(buf, sizeof(buf), " at %.1f kW", w/1000);
	return buf;
}

/* W AC of a command with its level: CHARGE and DISCHARGE, NAN otherwise */
static double dayplan_power_of(const config_t *c, const dp_params_t *p, int cmdl) {
	if (DP_CMD(cmdl) != BP_CHARGE && DP_CMD(cmdl) != BP_DISCHARGE) return NAN;
	return dp_frac(p, cmdl)*c->dayplan_power;
}

/* heat pump or gas for every quarter of the plan: along the expected
 * path of the battery, what an extra kWh costs at the margin (the battery
 * included: from the grid, not exported, or out of the battery) divided
 * by the COP against the gas price per kWh of heat; the heat pump when it
 * is cheaper (the rooms with an airco; the others always gas) */
static void dayplan_heat_decide(data_t *d, double e, double emax, int known, const double *hp_in) {
	config_t *c = &d->cfg;
	dp_params_t p;

	dayplan_params(d, emax, &p);
	for (int k = 0; k < known; k++) {
		double g, gas = dayplan_gas_price(dayplan.plan_start + (long long)k*DAYPLAN_QUARTER);
		double e2 = dp_step(&p, dp_command_qfull(&p, &dayplan.plan, dayplan.q, k, e), e, dayplan.q[k].net, &g);
		double hp = dayplan.hp_on[k];

		// what the heat pump's own electricity costs: the plan with it
		// against without it (the net load without the heat pump that is
		// in it now), per kWh; a battery covers a little cheaply, not
		// always its whole load; not known: a kWh at the margin
		if (isfinite(hp) && hp > 0.01) {
			double saved = dayplan.q[k].net;
			dayplan.q[k].net = saved - hp_in[k];
			dayplan.eprice[k] = dp_marginal(&p, &dayplan.plan, dayplan.q, k, e, hp)/hp;
			dayplan.q[k].net = saved;
		} else dayplan.eprice[k] = dp_marginal(&p, &dayplan.plan, dayplan.q, k, e,
				DAYPLAN_HP_KWH)/DAYPLAN_HP_KWH;
		dayplan.gas_heat[k] = gas/(DAYPLAN_KWH_PER_M3*c->boiler_efficiency);
		dayplan.heat[k] = isnan(dayplan.cop_q[k]) || isnan(gas) || isnan(dayplan.eprice[k]) ? -1 :
			dayplan.eprice[k]/dayplan.cop_q[k] < dayplan.gas_heat[k];
		e = e2 < 0 ? 0 : e2 > emax ? emax : e2;
	}

	// against flipping, with lookahead: from the choice in force (this
	// quarter or the one before), every choice lasts at least
	// heat_min_run s; the cheapest such sequence over the known prices, so
	// it doesn't switch when it knows that it will soon regret it
	long long q = dayplan.plan_start;
	int cur = -1, run0 = 0, min_q = (c->dayplan_heat_min_run + DAYPLAN_QUARTER - 1)/DAYPLAN_QUARTER;
	if (dayplan.cmd_start && dayplan.cmd_heat >= 0 && (dayplan.cmd_start == q ||
				dayplan.cmd_start == q - DAYPLAN_QUARTER)) {
		cur = dayplan.cmd_heat;
		run0 = (int)((q - dayplan.heat_since)/DAYPLAN_QUARTER);
		if (run0 < 0) run0 = 0;
	}
	for (int k = 0; k < known; ) {
		if (dayplan.heat[k] < 0) {
			cur = -1;
			k++;
			continue;
		}
		// a stretch of quarters with both prices
		int m = k, sw;
		double hp[DAYPLAN_MAX], gas[DAYPLAN_MAX];
		signed char out[DAYPLAN_MAX];
		while (m < known && dayplan.heat[m] >= 0) {
			hp[m - k] = dayplan.eprice[m]/dayplan.cop_q[m];
			gas[m - k] = dayplan.gas_heat[m];
			m++;
		}
		sw = dp_heat_runs(hp, gas, NULL, m - k, min_q, cur, run0, out);
		if (sw >= 0) for (int i = k; i < m; i++) dayplan.heat[i] = out[i - k];
		cur = -1;
		k = m;
	}
}

/* what the aircos would draw per quarter if the plan chooses them
 * (dayplan.hp_on, kWh): the earlier day of the forecast where the aircos
 * heated then (scaled to the forecast temperature), else the heat rate of
 * the aircos learned from the history (kW heat per K of indoor minus
 * outdoor temperature when they heated) at the forecast temperature, by
 * the COP; with the COP per quarter (now: the measured temperature) */
#define DAYPLAN_HP_LEARN_MIN	16	/* quarters of the aircos heating, to learn */
static void dayplan_hp_model(data_t *d, int total, double t_in) {
	double heat = 0, dh = 0;
	int n = 0;

	dayplan.t_out = dayplan_t_out(d);
	dayplan.cop = dayplan_cop(d, dayplan.t_out);
	for (int k = 0; k < total; k++) {
		double t = k == 0 && isfinite(dayplan.t_out) ? dayplan.t_out :
			isfinite(dayplan.t_fc[k]) ? dayplan.t_fc[k] : dayplan.t_out;
		dayplan.cop_q[k] = dayplan_cop(d, t);
	}
	// the heat rate: the quarters in memory where the aircos heated (more
	// than 2 K colder outside: not cooling)
	for (int i = 0; i < DAYPLAN_HIST; i++) {
		double hp = dayplan.hist_hp[i], to = dayplan.hist_t_out[i], cop;
		if (!dayplan.hist_start[i] || !(hp > 0.02) || isnan(to) || t_in - to < 2) continue;
		cop = dayplan_cop(d, to);
		if (!isfinite(cop)) continue;
		heat += hp*cop;
		dh += (t_in - to)*DAYPLAN_QUARTER/3600.0;
		n++;
	}
	dayplan.k_hp_n = n;
	dayplan.k_hp = n >= DAYPLAN_HP_LEARN_MIN && dh > 0 ? heat/dh : NAN;
	for (int k = 0; k < total; k++) {
		double t = isfinite(dayplan.t_fc[k]) ? dayplan.t_fc[k] : dayplan.t_out;
		if (dayplan.hp_net[k] > 0.02) dayplan.hp_on[k] = dayplan.hp_net[k];
		else if (isfinite(dayplan.k_hp) && isfinite(t) && isfinite(dayplan.cop_q[k]) && dayplan.cop_q[k] > 0)
			dayplan.hp_on[k] = dayplan.k_hp*fmax(0, t_in - t)*DAYPLAN_QUARTER/3600.0/dayplan.cop_q[k];
		else dayplan.hp_on[k] = NAN;
	}
}

/* the plan and heat pump or gas together: the heat pump's electricity is
 * part of the net load the battery is planned for, and what it costs
 * depends on that plan (solar, the battery): a loop. In rounds: round 0
 * plans with the forecast as it is (the aircos as they were then) and
 * decides; every next round plans with the heat pump where the round
 * before chose it (hp_on) and nothing where it chose gas, and decides
 * again. The same choice twice: done. Else (it goes round, or after
 * DAYPLAN_HEAT_ROUNDS) the round whose plan and choice belong together
 * (the plan of round r is made for the choice of round r - 1) that costs
 * least: the plan's expected cost plus the gas. Returns -1 if planning
 * failed; the plan in dayplan.plan, the choice in dayplan.heat */
#define DAYPLAN_HEAT_ROUNDS	4
static int dayplan_plan_heat(data_t *d, dp_params_t *p, double e, double emax, int total, double term) {
	static signed char h[DAYPLAN_HEAT_ROUNDS][DAYPLAN_MAX];
	static double ep[DAYPLAN_HEAT_ROUNDS][DAYPLAN_MAX], net[DAYPLAN_HEAT_ROUNDS][DAYPLAN_MAX];
	static double hin[DAYPLAN_HEAT_ROUNDS][DAYPLAN_MAX], base[DAYPLAN_MAX], hp_in[DAYPLAN_MAX];
	dp_plan_t plans[DAYPLAN_HEAT_ROUNDS];
	double cost[DAYPLAN_HEAT_ROUNDS];
	int rounds = 0, chosen = -1, modelled = 0;

	memset(plans, 0, sizeof(plans));
	for (int k = 0; k < total; k++) {
		base[k] = dayplan.q[k].net - dayplan.hp_net[k];
		hp_in[k] = dayplan.hp_net[k];
		if (isfinite(dayplan.hp_on[k])) modelled = 1;
	}
	for (int r = 0; r < DAYPLAN_HEAT_ROUNDS; r++) {
		if (r) for (int k = 0; k < total; k++) {
			int hk = h[r - 1][k];
			hp_in[k] = !isfinite(dayplan.hp_on[k]) || hk < 0 ? dayplan.hp_net[k] : hk ? dayplan.hp_on[k] : 0;
			dayplan.q[k].net = base[k] + hp_in[k];
		}
		if (dp_plan(p, dayplan.q, total, term, &plans[r])) {
			for (int i = 0; i <= r; i++) dp_free(&plans[i]);
			memset(&dayplan.plan, 0, sizeof(dayplan.plan));
			return -1;
		}
		rounds = r + 1;
		dayplan.plan = plans[r];
		for (int k = 0; k < total; k++) dayplan.heat[k] = -1;
		dayplan_heat_decide(d, e, emax, total, hp_in);
		for (int k = 0; k < total; k++) {
			h[r][k] = dayplan.heat[k];
			ep[r][k] = dayplan.eprice[k];
			net[r][k] = dayplan.q[k].net;
			hin[r][k] = hp_in[k];
		}
		cost[r] = INFINITY;
		if (r) {	// this plan with the choice of the round before
			cost[r] = dp_value(&plans[r], e);
			for (int k = 0; k < total; k++)
				if (h[r - 1][k] == 0 && isfinite(dayplan.hp_on[k]) && isfinite(dayplan.cop_q[k]) &&
						isfinite(dayplan.gas_heat[k]))
					cost[r] += dayplan.hp_on[k]*dayplan.cop_q[k]*dayplan.gas_heat[k];
		}
		if (!modelled) { chosen = 0; break; }
		if (r && !memcmp(h[r], h[r - 1], total)) { chosen = r; break; }
		int cycle = 0;
		for (int j = 0; j + 1 < r; j++) if (!memcmp(h[r], h[j], total)) cycle = 1;
		if (cycle) break;
	}
	dayplan.heat_cycle = chosen < 0;
	if (chosen < 0) {	// the cheapest round whose plan and choice belong together
		chosen = 1;
		for (int r = 2; r < rounds; r++) if (cost[r] < cost[chosen]) chosen = r;
	}
	for (int r = 0; r < rounds; r++) if (r != chosen) dp_free(&plans[r]);
	dayplan.plan = plans[chosen];
	dayplan.heat_rounds = rounds;
	// the choice that belongs to the plan (converged: both the same)
	const signed char *hc = chosen && dayplan.heat_cycle ? h[chosen - 1] : h[chosen];
	for (int k = 0; k < total; k++) {
		dayplan.heat[k] = hc[k];
		dayplan.eprice[k] = ep[chosen][k];
		dayplan.q[k].net = net[chosen][k];
		dayplan.hp_in[k] = hin[chosen][k];
	}
	if (rounds > 1) VERBOSE("day planner: heat pump and plan: %d rounds, %s", rounds,
			dayplan.heat_cycle ? "it goes round: the cheapest plan with its choice" : "the same choice twice");
	return 0;
}

static const char *dayplan_heat_name(int heat) {
	return heat < 0 ? NULL : heat ? "heat_pump" : "gas";
}

static json_t *dayplan_price_json(double x) {
	return isfinite(x) ? json_real(round(10000*x)/10000) : json_null();
}

/* store the command of the quarter in the table dayplan */
/* what the battery plan did with the planner's CHARGE or DISCHARGE in the
 * quarter that is over (dayplan.fol): into its row of dayplan (v_follow) */
static void dayplan_store_follow(data_t *d) {
	long long start = dayplan.fol.q;
	const char *rule = dayplan.fol.rule == BP_FOLLOW_FLOOR ? "floor" : "cap";
	unsigned long len = strlen(rule);
	double fs = dayplan.fol.follow_s, pwh = dayplan.fol.pulse_wh;
	my_bool pwh_null = isnan(pwh);
	MYSQL_BIND param[4] = {
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = (char *)rule, .buffer_length = len, .length = &len },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &fs },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &pwh, .is_null = &pwh_null },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &start },
	};

	dayplan.fol.q = 0;
	if (do_mysql_query(d, NULL, "UPDATE dayplan SET dayplan_follow = ?, dayplan_follow_s = ?, "
				"dayplan_pulse_wh = ? WHERE dayplan_start = ?", param) < 0) {
		if (!dayplan.fol.warned) WARNING("day planner: unable to store what the battery plan "
				"did in dayplan (the columns dayplan_follow...: see dayplan.sql)");
		dayplan.fol.warned = 1;
	} else dayplan.fol.warned = 0;
}

static void dayplan_store(data_t *d, double soc) {
	long long start = dayplan.cmd_start, until = dayplan.plan_until;
	const char *name = bp_command_name(dayplan.cmd);
	unsigned long len = strlen(name);
	int k = (dayplan.cmd_start - dayplan.plan_start)/DAYPLAN_QUARTER;
	double e = dayplan.cmd_e, buy = dayplan.q[k].buy, sell = dayplan.q[k].sell;
	double fc = dayplan.q[k].net, eprice = dayplan.cmd_eprice, gas_heat = dayplan.cmd_gas_heat;
	double cop = dayplan.cop;
	const char *heat = dayplan_heat_name(dayplan.cmd_heat);
	unsigned long heat_len = heat ? strlen(heat) : 0;
	my_bool heat_null = !heat, eprice_null = !isfinite(eprice), gas_null = !isfinite(gas_heat);
	my_bool cop_null = !isfinite(cop);
	MYSQL_BIND param[12] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &start },
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = (char *)name, .buffer_length = len,
			.length = &len },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &e },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &soc },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &buy },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &sell },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &fc },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &until },
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = (char *)heat, .buffer_length = heat_len,
			.length = &heat_len, .is_null = &heat_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &eprice, .is_null = &eprice_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &gas_heat, .is_null = &gas_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &cop, .is_null = &cop_null },
	};

	if (do_mysql_query(d, NULL, "INSERT INTO dayplan ( dayplan_start, dayplan_command, "
				"dayplan_kwh, dayplan_soc, dayplan_buy, dayplan_sell, dayplan_forecast, "
				"dayplan_until, dayplan_heat, dayplan_eprice, dayplan_gas_heat, dayplan_cop ) "
				"VALUES ( ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ? ) ON DUPLICATE KEY UPDATE "
				"dayplan_heat = VALUES(dayplan_heat), dayplan_eprice = VALUES(dayplan_eprice), "
				"dayplan_gas_heat = VALUES(dayplan_gas_heat), dayplan_cop = VALUES(dayplan_cop), "
				"dayplan_command = VALUES(dayplan_command), dayplan_kwh = VALUES(dayplan_kwh), "
				"dayplan_soc = VALUES(dayplan_soc), dayplan_buy = VALUES(dayplan_buy), "
				"dayplan_sell = VALUES(dayplan_sell), dayplan_forecast = VALUES(dayplan_forecast), "
				"dayplan_until = VALUES(dayplan_until)", param) < 0) {
		if (!dayplan.warned_store) WARNING("day planner: unable to store the command in "
				"dayplan (see dayplan.sql)");
		dayplan.warned_store = 1;
	} else {
		dayplan.warned_store = 0;
		// the power apart: without the column (ALTER in dayplan.sql) the rest is stored
		double pw = dayplan.cmd_power;
		my_bool pw_null = isnan(pw);
		MYSQL_BIND pp[2] = {
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &pw, .is_null = &pw_null },
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &start },
		};
		if (do_mysql_query(d, NULL, "UPDATE dayplan SET dayplan_power = ? WHERE dayplan_start = ?", pp) < 0) {
			if (!dayplan.warned_power) WARNING("day planner: unable to store the power in dayplan "
					"(ALTER TABLE in dayplan.sql)");
			dayplan.warned_power = 1;
		} else dayplan.warned_power = 0;
		// the cost price of the battery energy now (the chart's history)
		double cost;
		pthread_mutex_lock(&d->solar_mutex);
		cost = d->soc_cost_price;
		pthread_mutex_unlock(&d->solar_mutex);
		my_bool cost_null = !isfinite(cost);
		MYSQL_BIND pc[2] = {
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &cost, .is_null = &cost_null },
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &start },
		};
		if (do_mysql_query(d, NULL, "UPDATE dayplan SET dayplan_cost = ? WHERE dayplan_start = ?", pc) < 0) {
			if (!dayplan.warned_cost) WARNING("day planner: unable to store the cost price in "
					"dayplan (ALTER TABLE in dayplan.sql)");
			dayplan.warned_cost = 1;
		} else dayplan.warned_cost = 0;
	}
}

/* the plan as JSON: what is expected from now on with the forecast */
/* a run of the plan (quarters with the same command and heat): the buy
 * price over its quarters, mean, lowest and highest (EUR/kWh) */
static void dayplan_run_close(json_t *run, double sum, int n, double lo, double hi) {
	if (!run || !n) return;
	json_object_set_new(run, "quarters", json_integer(n));
	json_object_set_new(run, "buy", json_real(round(10000*sum/n)/10000));
	json_object_set_new(run, "buy_min", json_real(round(10000*lo)/10000));
	json_object_set_new(run, "buy_max", json_real(round(10000*hi)/10000));
}

static time_t local_day_start(time_t t);

static char *dayplan_json(data_t *d, double e, double emax, double soc, int known) {
	config_t *c = &d->cfg;
	dp_params_t p;
	json_t *j, *runs = json_array();
	double with = 0, without = 0, moved = 0;
	int k0 = (dayplan.cmd_start - dayplan.plan_start)/DAYPLAN_QUARTER, last = -1, unknown = 0;
	int last_heat = -2, last_predicted = -1;
	double known_end_kwh = NAN, pmin = INFINITY, pmax = -INFINITY, psum = 0;
	long long pmin_at = 0, pmax_at = 0;
	long long unknown_first = 0;	/* the first quarter without a forecast */
	char *text;
	double e0 = e, cost_price;
	// the planned state of charge (%): from the estimate now, the energy
	// above the reserve as a straight line up to 100 %
	json_t *soc_plan = json_array();
	// the planned cost price of the battery energy (EUR per extractable
	// kWh AC), by the rule of batsoc (bs_cost): charging adds what it
	// costs more than not charging (dp_cost with and without), delivering
	// takes the average cost with it, losses leave the value; from the
	// cost price now; [time, EUR/kWh or null (empty)]
	json_t *cost_plan = json_array();
	bs_state_t cst = { .cost_init = 1 };
	json_t *run = NULL;		/* the run of the plan being filled */
	double rsum = 0, rmin = INFINITY, rmax = -INFINITY;
	int rn = 0;
	double per_kwh = emax > 0 ? (100 - c->soc_reserve)/emax : 0;
	// below the reserve the energy is negative (the estimator gives 0)
	if (per_kwh > 0 && soc < c->soc_reserve) e = e0 = (soc - c->soc_reserve)/per_kwh;
	// the energy at 0 %, and the band of keeping the reserve
	double e_floor = per_kwh > 0 ? e - soc/per_kwh : 0;
	double band = per_kwh > 0 ? c->soc_keep_band/per_kwh : 0;
	int keeping = c->soc_keep && plan_keeping;
	// with the planner in control it plans the charging itself
	int fallback = c->soc_keep && c->dayplan_mode != PLAN_MODE_ON;
#define DAYPLAN_PCT(x)	fmin(100, fmax(0, round(10*(soc + ((x) - e0)*per_kwh))/10))

	pthread_mutex_lock(&d->solar_mutex);
	cost_price = d->soc_cost_price;
	pthread_mutex_unlock(&d->solar_mutex);
	dayplan_params(d, emax, &p);
	json_array_append_new(soc_plan, json_pack("[I, f]", (json_int_t)time(NULL), DAYPLAN_PCT(e)));
	cst.cost_kwh = fmax(0, e)*p.eta;
	cst.cost_value = isfinite(cost_price) ? cost_price*cst.cost_kwh : 0;
	// not known with energy in the battery (batsoc hasn't got it yet): the
	// plan can't know it either; empty it starts from nothing
	int cost_unknown = !isfinite(cost_price) && cst.cost_kwh > BS_COST_MIN_KWH;
	json_array_append_new(cost_plan, json_pack("[I, o]", (json_int_t)time(NULL),
				isfinite(cost_price) ? json_real(round(1e5*cost_price)/1e5) : json_null()));
	for (int k = k0; k < dayplan.plan.n; k++) {
		dp_quarter_t *q = &dayplan.q[k];
		int cmd = k == k0 ? dayplan.cmd_full : dp_command_qfull(&p, &dayplan.plan, dayplan.q, k, fmax(0, e));
		int heat = k == k0 ? dayplan.cmd_heat : dayplan.heat[k];
		double g, e2 = dp_step(&p, cmd, e, q->net, &g);

		// below the reserve nothing is discharged (dp_step: no energy),
		// but the standby drain goes on (the battery idle at the reserve
		// sinks), down to 0 %
		if (e2 < e_floor) e2 = e_floor;
		if (e2 > emax) e2 = emax;
		// battery_plan keeps the reserve: below reserve - band it charges
		// at keep_power up to reserve + band (if it doesn't charge already)
		if (fallback && per_kwh > 0) {
			if (e < -band) keeping = 1;
			if (keeping && e2 <= e) {
				double a = keep_power(c)/4000, add = dp_dc_in(&p, a);
				double f = add > 0 ? fmin(1, (band - e + p.loss)/add) : 0;
				e2 = e + f*add - p.loss;
				g += f*a;
				cmd = BP_CHARGE;
			}
			if (e2 >= band) keeping = 0;
		}
		int predicted = k >= known;
		if (k == known) known_end_kwh = e;
		if (predicted) {
			long long s = dayplan.plan_start + (long long)k*DAYPLAN_QUARTER;
			psum += q->buy;
			if (q->buy < pmin) { pmin = q->buy; pmin_at = s; }
			if (q->buy > pmax) { pmax = q->buy; pmax_at = s; }
		}
		if (cmd != last || heat != last_heat || predicted != last_predicted) {
			const char *h = dayplan_heat_name(heat);
			dayplan_run_close(run, rsum, rn, rmin, rmax);
			double pw = dayplan_power_of(c, &p, cmd);
			run = json_pack("{s: I, s: s, s: f, s: o, s: b, s: o}",
					"start", dayplan.plan_start + (long long)k*DAYPLAN_QUARTER,
					"command", bp_command_name(DP_CMD(cmd)), "kwh", round(10*e)/10,
					"heat", h ? json_string(h) : json_null(), "predicted", predicted,
					"power", isnan(pw) ? json_null() : json_real(round(pw/100)/10));
			json_array_append_new(runs, run);
			rsum = rn = 0;
			rmin = INFINITY;
			rmax = -INFINITY;
			last = cmd;
			last_heat = heat;
			last_predicted = predicted;
		}
		// the buy price over the run: mean, lowest, highest
		rsum += q->buy;
		rn++;
		if (q->buy < rmin) rmin = q->buy;
		if (q->buy > rmax) rmax = q->buy;
		with += dp_cost(g, q->buy, q->sell);
		without += dp_cost(q->net, q->buy, q->sell);
		if (e - e2 - p.loss > 0) moved += (e - e2 - p.loss)*p.eta;
		if (!dayplan.fc_age[k] && !unknown++)
			unknown_first = dayplan.plan_start + (long long)k*DAYPLAN_QUARTER;
		{	// the cost price after this quarter
			double paid = g > q->net ? dp_cost(g, q->buy, q->sell) - dp_cost(q->net, q->buy, q->sell) : 0;
			double out = fmax(0, (e - e2 - p.loss)*p.eta);
			double cp = bs_cost(&cst, fmax(0, e2)*p.eta, paid, out, 0);
			if (cost_unknown) cp = NAN;
			json_array_append_new(cost_plan, json_pack("[I, o]",
						dayplan.plan_start + (long long)(k + 1)*DAYPLAN_QUARTER,
						isfinite(cp) ? json_real(round(1e5*cp)/1e5) : json_null()));
		}
		e = e2;
		json_array_append_new(soc_plan, json_pack("[I, f]",
					dayplan.plan_start + (long long)(k + 1)*DAYPLAN_QUARTER, DAYPLAN_PCT(e)));
	}
	dayplan_run_close(run, rsum, rn, rmin, rmax);
#undef DAYPLAN_PCT
	j = json_pack("{s: s, s: s, s: I, s: I, s: I, s: f, s: f, s: f, s: f, s: f, s: f, s: f, "
			"s: i, s: i, s: o}",
			"mode", c->dayplan_mode == PLAN_MODE_ON ? "on" : "dry_run",
			"command", bp_command_name(dayplan.cmd),
			"quarter", dayplan.cmd_start,
			"planned_from", dayplan.plan_start,
			"until", dayplan.plan_until,
			"kwh", round(10*dayplan.cmd_e)/10,
			"kwh_max", round(10*emax)/10,
			"soc", round(100*soc)/100,
			"margin", c->dayplan_margin,
			"expected_cost", round(100*with)/100,
			"cost_without", round(100*without)/100,
			"kwh_out", round(10*moved)/10,
			"quarters", known,
			"forecast_unknown", unknown,
			"runs", runs);
	json_object_set_new(j, "soc_plan", soc_plan);
	json_object_set_new(j, "cost_plan", cost_plan);
	{
		int learned;
		double w = dayplan_standby_w(c, &learned);
		json_object_set_new(j, "standby_w", json_real(round(10*w)/10));
		json_object_set_new(j, "standby_learned", learned ? json_true() : json_false());
		json_object_set_new(j, "keep_reserve", c->soc_keep ? json_true() : json_false());
	}
	// our panels from the map and the radiation at home, per local day
	if (c->dayplan_sky) {
		json_t *days = json_array();
		long long ds = -1;
		double sum = 0;
		int nq = 0, np = dayplan.plan_start ? (int)((dayplan.plan_end - dayplan.plan_start)/DAYPLAN_QUARTER) : 0;
		if (np > DAYPLAN_MAX) np = DAYPLAN_MAX;
		for (int k = 0; k <= np; k++) {
			long long s = dayplan.plan_start + (long long)k*DAYPLAN_QUARTER;
			long long st = k < np ? local_day_start(s) : -2;
			if (st != ds && ds >= 0 && nq) json_array_append_new(days, json_pack("{s: I, s: f, s: i}",
						"start", (json_int_t)ds, "kwh", round(10*sum)/10, "quarters", nq));
			if (st != ds) { ds = st; sum = 0; nq = 0; }
			if (k < np && isfinite(dayplan.pv_sky[k])) { sum += dayplan.pv_sky[k]; nq++; }
		}
		// per quarter: the forecast (kW) from the start of the plan, and
		// what the panels gave today (the history)
		json_t *fc = json_array(), *act = json_array(), *inv = json_array();
		for (int k = 0; k < np; k++) json_array_append_new(fc, isfinite(dayplan.pv_sky[k]) ?
				json_real(round(400*dayplan.pv_sky[k])/100) : json_null());
		for (long long s = local_day_start(dayplan.plan_start); s < dayplan.plan_start; s += DAYPLAN_QUARTER) {
			double hs = dayplan_hist_solar(s);
			json_array_append_new(act, isfinite(hs) ? json_real(round(400*hs)/100) : json_null());
		}
		for (int i = 0; i < c->dayplan_sky->n; i++) {
			sky_dev_t *v = &c->dayplan_sky->dev[i];
			json_array_append_new(inv, json_pack("{s: s, s: f, s: f, s: f, s: f}", "name", v->name,
						"pmax", v->pmax, "kwp", round(100*v->k)/100, "tilt", round(10*v->tilt)/10,
						"azimuth", round(10*v->azimuth)/10));
		}
		json_object_set_new(j, "solar", json_pack("{s: i, s: o, s: I, s: I, s: o, s: I, s: o, s: I, s: o}",
					"quarters", dayplan.sky_quarters, "days", days,
					"fetched", (json_int_t)dayplan.sky_fetched, "until", (json_int_t)dayplan.sky_until,
					"forecast", fc, "forecast_from", (json_int_t)dayplan.plan_start, "actual", act,
					"actual_from", (json_int_t)local_day_start(dayplan.plan_start), "inverters", inv));
		{	// the model: where it is kept, what it learned on clear quarters
			sky_map_t *m = c->dayplan_sky;
			long long last = 0;
			int nq = 0, moved = 0;
			for (int k = 0; k < m->n; k++) for (int b = 0; b < SKY_BINS; b++) {
				if (m->dev[k].h[b] != m->dev[k].h0[b]) moved++;
				for (int o = 0; o < SKY_OBS; o++) if (m->dev[k].obs[b][o].t) {
					nq++;
					if (m->dev[k].obs[b][o].t > last) last = m->dev[k].obs[b][o].t;
				}
			}
			json_object_set_new(json_object_get(j, "solar"), "map", json_pack("{s: s, s: b, s: i, "
						"s: i, s: I}", "source", dayplan.sky_source ? dayplan.sky_source : "file",
						"learn", c->dayplan_sky_learn, "quarters", nq, "moved", moved,
						"last", (json_int_t)last));
		}
	}
	json_object_set_new(j, "power_max", json_real(round(c->dayplan_power/100)/10));
	json_object_set_new(j, "power", isnan(dayplan.cmd_power) ? json_null() :
			json_real(round(dayplan.cmd_power/100)/10));
	json_object_set_new(j, "loss_model", c->dayplan_lossmodel ? json_true() : json_false());
	{	// the heat pump in the forecast: changed for the outdoor temperature
		double adj = 0;
		int nt = 0;
		for (int k = k0; k < dayplan.plan.n; k++) {
			adj += dayplan.fc_hp[k];
			nt += !isnan(dayplan.t_fc[k]);
		}
		json_object_set_new(j, "heat_forecast", json_pack("{s: f, s: i}",
					"hp_kwh_adjust", round(10*adj)/10, "quarters_with_temperature", nt));
	}
	// the energy the battery gives (+) or gets (-) in the plan, AC, at the
	// cost price of what is in it (without one: what is left is worth at
	// the end of the plan); the saving: without - with - that
	{
		double used = (e0 - e)*p.eta, price = isfinite(cost_price) ? cost_price :
			dp_term_price(dayplan.q, dayplan.plan.n, p.eta)/p.eta;
		json_object_set_new(j, "battery_kwh", json_real(round(10*used)/10));
		json_object_set_new(j, "battery_price", json_real(round(10000*price)/10000));
		json_object_set_new(j, "battery_price_source", json_string(isfinite(cost_price) ?
					"cost price" : "median buy price"));
		json_object_set_new(j, "expected_saving", json_real(round(100*(without - with - used*price))/100));
	}
	// the price of a kWh of heat from the heat pump per quarter, as the
	// planner sees it (the electricity at the margin / COP), for the chart
	if (c->dayplan_heat_pump && isfinite(dayplan.cop)) {
		json_t *hp = json_array();
		for (int k = k0; k < dayplan.plan.n; k++)
			json_array_append_new(hp, isfinite(dayplan.eprice[k]) && isfinite(dayplan.cop_q[k]) ?
					json_real(round(100000*dayplan.eprice[k]/dayplan.cop_q[k])/100000) : json_null());
		json_object_set_new(j, "hp_heat_from", json_integer(dayplan.plan_start + (long long)k0*DAYPLAN_QUARTER));
		json_object_set_new(j, "hp_heat", hp);
		// the heat pump's electricity in the plan's net load per quarter
		// (kWh), and how the loop of plan and choice ended
		json_t *hk = json_array();
		for (int k = k0; k < dayplan.plan.n; k++)
			json_array_append_new(hk, json_real(round(1000*dayplan.hp_in[k])/1000));
		json_object_set_new(j, "hp_kwh", hk);
		json_object_set_new(j, "heat_rounds", json_integer(dayplan.heat_rounds));
		json_object_set_new(j, "heat_cycle", dayplan.heat_cycle ? json_true() : json_false());
		json_object_set_new(j, "hp_rate", isfinite(dayplan.k_hp) ? json_real(round(1000*dayplan.k_hp)/1000) : json_null());
		json_object_set_new(j, "hp_rate_quarters", json_integer(dayplan.k_hp_n));
	}
	json_object_set_new(j, "forecast_unknown_first", unknown ? json_integer(unknown_first) : json_null());
	json_object_set_new(j, "predicted_until", dayplan.predicted ? json_integer(dayplan.plan_end) : json_null());
	if (dayplan.predicted) {
		if (isnan(known_end_kwh)) known_end_kwh = e;
		json_object_set_new(j, "known_end_kwh", json_real(round(10*known_end_kwh)/10));
		json_object_set_new(j, "predicted_price", json_pack("{s: f, s: f, s: I, s: f, s: I}",
					"mean", round(10000*psum/dayplan.predicted)/10000,
					"min", round(10000*pmin)/10000, "min_at", (json_int_t)pmin_at,
					"max", round(10000*pmax)/10000, "max_at", (json_int_t)pmax_at));
	}
	if (dayplan.fit.n) {
		json_t *pf = json_pack("{s: i, s: f, s: f, s: f}",
				"quarters", dayplan.fit.n, "slope", round(10000*dayplan.fit.slope)/10000,
				"rms", round(10000*dayplan.fit.rms)/10000,
				"spread", round(10000*dayplan.fit.spread)/10000);
		json_object_set_new(pf, "de", dayplan_de_json());
		json_object_set_new(j, "price_fit", pf);
	}
	if (c->dayplan_heat_pump) {
		const char *h = dayplan_heat_name(dayplan.cmd_heat);
		json_object_set_new(j, "heat", h ? json_string(h) : json_null());
		json_object_set_new(j, "cop", isfinite(dayplan.cop) ?
				json_real(round(100*dayplan.cop)/100) : json_null());
		json_object_set_new(j, "t_out", isfinite(dayplan.t_out) ?
				json_real(round(10*dayplan.t_out)/10) : json_null());
		json_object_set_new(j, "electricity_price", dayplan_price_json(dayplan.cmd_eprice));
		json_object_set_new(j, "hp_heat_price", dayplan_price_json(dayplan.cmd_eprice/dayplan.cop));
		json_object_set_new(j, "gas_heat_price", dayplan_price_json(dayplan.cmd_gas_heat));
	}
	text = json_dumps(j, JSON_COMPACT|JSON_REAL_PRECISION(10));
	json_decref(j);
	return text;
}

/* on every round of mangrid: measure, and plan when due */
/* the heat loss of the house (heatloss.c) from the table netload, every
 * hour, on the last fit_days days; the status page gets it as JSON */
#define HEATLOSS_REFRESH	3600	/* s */
#define HEATLOSS_RETRY		86400	/* s, after the query failed (no netload_t_in) */
#define HEATLOSS_SHOW		14	/* days on the status page */
#define HEATLOSS_DAYS		60	/* heating days: the last ones */
#define HEATLOSS_COOL_DAYS	366	/* cooling days: the last summer too */
#define HEATLOSS_MAXQ		(HEATLOSS_COOL_DAYS*96 + 96)

static struct {
	hl_fit_t fit;
	hl_day_t days[HEATLOSS_COOL_DAYS + 1];
	int nd;
	time_t fetched, failed;		/* monotonic */
	double t_in;			/* C, the mean of the last day with data */
	double k_pv;			/* kWh of our panels per kWh of NED's solar, NAN */
} heatloss;

typedef struct heatloss_row_s {
	long long start;
	double heat, hp, t_in, t_out, pv, cool, inv;
	my_bool heat_null, hp_null, in_null, out_null, pv_null, cool_null, inv_null;
	int n;
	hl_quarter_t *q;
} heatloss_row_t;

static void heatloss_row(void *priv) {
	heatloss_row_t *r = priv;

	if (r->n == HEATLOSS_MAXQ) return;
	r->q[r->n] = (hl_quarter_t){ .start = r->start, .heat_kwh = r->heat_null ? -1 : r->heat,
		.hp_kwh = r->hp_null ? -1 : r->hp, .t_in = r->in_null ? NAN : r->t_in,
		.t_out = r->out_null ? NAN : r->t_out, .pv_kwh = r->pv_null ? -1 : r->pv,
		.cool_kwh = r->cool_null ? -1 : r->cool, .inv_kwh = r->inv_null ? -1 : r->inv };
	r->n++;
}

/* the COP of the heat pump at t_out, as the status page estimates it: one
 * unit at half its output */
static double heatloss_cop(double t_out) {
	return cop_5mxm90n(1, t_out, 0.5, 0, NULL, NULL);
}

/* the EER of cooling, at half the output (as the COP) */
static double heatloss_eer(double t_out) {
	return eer_5mxm90n(t_out, 0.5);
}

static long long heatloss_day(long long t) {
	struct tm tm;
	time_t x = t;

	localtime_r(&x, &tm);
	tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
	tm.tm_isdst = -1;
	return mktime(&tm);
}

static void dayplan_t_forecast(data_t *d, long long q, int n, double *out, int type);

/* our solar panels against NED's solar of the Netherlands (type 2, measured)
 * in the same quarters: to turn NED's solar forecast into ours */
typedef struct heatloss_kpv_s {
	double pv, ned;
	my_bool pv_null, ned_null;
} heatloss_kpv_t;

static void heatloss_kpv_row(void *priv) { }

static double heatloss_kpv(data_t *d, long long from) {
	heatloss_kpv_t r = { 0 };
	MYSQL_BIND param[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from } };
	MYSQL_BIND result[2] = {
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.pv, .is_null = &r.pv_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.ned, .is_null = &r.ned_null },
	};

	if (do_mysql_query_rows(d, result, "SELECT SUM(netload_solar_kwh), SUM(ned_volume) FROM netload "
				"JOIN ned ON ned_start = netload_start AND ned_type = 2 AND ned_classification = 2 "
				"WHERE netload_start >= ? AND netload_solar_kwh IS NOT NULL", param,
				heatloss_kpv_row, &r) || r.pv_null || r.ned_null || r.ned <= 0) return NAN;
	return r.pv/r.ned;
}

/* the mean power (kW) of our panels per quarter from NED's solar forecast */
static void heatloss_pv_forecast(data_t *d, long long q, int n, double *out) {
	dayplan_t_forecast(d, q, n, out, 2);
	for (int i = 0; i < n; i++) out[i] = isnan(heatloss.k_pv) ? NAN : out[i]*heatloss.k_pv*4;
}

static void heatloss_update(data_t *d, long long t, time_t now) {
	config_t *c = &d->cfg;
	static hl_quarter_t q[HEATLOSS_MAXQ];
	heatloss_row_t r = { .q = q };
	// the heat loss changes with the season: the last 60 days at most
	// (fit_days of the prices can be 400: the array would keep the oldest)
	int hdays = c->dayplan_fit_days < HEATLOSS_DAYS ? c->dayplan_fit_days : HEATLOSS_DAYS;
	long long heat_from = heatloss_day(t - hdays*86400LL), from = heatloss_day(t - HEATLOSS_COOL_DAYS*86400LL);
	MYSQL_BIND param[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from } };
	MYSQL_BIND result[8] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.heat, .is_null = &r.heat_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.hp, .is_null = &r.hp_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.t_in, .is_null = &r.in_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.t_out, .is_null = &r.out_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.pv, .is_null = &r.pv_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.cool, .is_null = &r.cool_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.inv, .is_null = &r.inv_null },
	};
	json_t *j, *days;
	char *text;

	if (heatloss.failed && now - heatloss.failed < HEATLOSS_RETRY) return;
	if (heatloss.fetched && now - heatloss.fetched < HEATLOSS_REFRESH) return;
	heatloss.fetched = now;
	if (do_mysql_query_rows(d, result, "SELECT netload_start, netload_heat_kwh, netload_hp_kwh, "
				"netload_t_in, netload_t_out, netload_solar_kwh, netload_cool_kwh, netload_inv_kwh "
				"FROM netload WHERE "
				"netload_start >= ? ORDER BY netload_start", param, heatloss_row, &r)) {
		VERBOSE("heat loss: unable to read netload_t_in, netload_solar_kwh, netload_cool_kwh and "
				"netload_inv_kwh (see dayplan.sql: ALTER TABLE netload ...), trying again in a day");
		heatloss.failed = now;
		return;
	}
	heatloss.failed = 0;
	heatloss.nd = hl_days(q, r.n, c->boiler_efficiency, heatloss_cop, c->no_aircos ? heatloss_eer : NULL,
			c->no_aircos > 0,
			heatloss_day, heatloss.days, sizeof(heatloss.days)/sizeof(heatloss.days[0]));
	if (heatloss.nd) heatloss.t_in = heatloss.days[heatloss.nd - 1].t_in;
	heatloss.k_pv = heatloss_kpv(d, heat_from);
	int was = heatloss.fit.days;
	if (hl_fit(heatloss.days, heatloss.nd, heat_from, &heatloss.fit)) {
		if (was) VERBOSE("heat loss: no fit anymore (%d days with data)", heatloss.nd);
	} else if (!was) VERBOSE("heat loss: %.0f +- %.0f W/K, free heat %.0f +- %.0f W, inverters %.0f W, "
			"%d heating and %d cooling days, rms %.1f kWh/day", 1000*heatloss.fit.h, 1000*heatloss.fit.h_se,
			1000*heatloss.fit.gains, 1000*heatloss.fit.gains_se, 1000*heatloss.fit.inv,
			heatloss.fit.heat_days, heatloss.fit.cool_days, heatloss.fit.rms);

	days = json_array();
	for (int i = heatloss.nd > HEATLOSS_SHOW ? heatloss.nd - HEATLOSS_SHOW : 0; i < heatloss.nd; i++) {
		hl_day_t *x = &heatloss.days[i];
		json_array_append_new(days, json_pack("{s: I, s: i, s: f, s: f, s: f, s: f, s: f, s: f, s: f, s: o, s: o}",
					"start", (json_int_t)x->start, "quarters", x->quarters,
					"heat", round(10*x->heat)/10, "gas_heat", round(10*x->gas_heat)/10,
					"hp_heat", round(10*x->hp_heat)/10, "cool_heat", round(10*x->cool_heat)/10,
					"dh", round(x->dh), "t_in", round(10*x->t_in)/10, "t_out", round(10*x->t_out)/10,
					"pv", isnan(x->pv) ? json_null() : json_real(round(10*x->pv)/10),
					"inv", isnan(x->inv) ? json_null() : json_real(round(10*x->inv)/10)));
	}
	j = json_pack("{s: I, s: i, s: i, s: f, s: o}", "time", (json_int_t)t,
			"days_with_data", heatloss.nd, "days_needed", HL_MIN_DAYS,
			"boiler_efficiency", c->boiler_efficiency, "days", days);
	// the coming days: the heat at the forecast temperature (de_weather.py)
	if (heatloss.fit.days) {
		json_t *fc = json_array();
		long long day0 = heatloss_day(t);
		for (int k = 0; k < 3; k++) {
			long long ds = heatloss_day(day0 + k*86400LL + 43200), de = heatloss_day(ds + 86400 + 43200);
			int n = (de - ds)/DAYPLAN_QUARTER, m = 0, mp = 0;
			double heat = 0, cool = 0, sum = 0, pv = 0, tf[100], pf[100];
			if (n > 100) break;
			dayplan_t_forecast(d, ds, n, tf, 203);
			heatloss_pv_forecast(d, ds, n, pf);
			for (int i = 0; i < n; i++) {
				if (!isnan(pf[i])) { pv += pf[i]/4; mp++; }
			}
			// the sun of the day spread over the day (the house keeps it)
			double pv_kw = mp >= n*3/4 ? pv*n/mp/24 : NAN;
			for (int i = 0; i < n; i++) {
				if (isnan(tf[i])) continue;
				heat += hl_heat(&heatloss.fit, heatloss.t_in, tf[i], pv_kw, 0.25);
				cool += hl_cool(&heatloss.fit, heatloss.t_in, tf[i], pv_kw, 0.25);
				sum += tf[i];
				m++;
			}
			if (m < n*3/4) continue;	/* too little of the day forecast */
			json_t *x = json_pack("{s: I, s: f, s: f, s: f, s: i}", "start", (json_int_t)ds,
					"t_out", round(10*sum/m)/10, "heat", round(10*heat*n/m)/10,
					"cool", round(10*cool*n/m)/10, "quarters", m);
			if (!isnan(pv_kw)) json_object_set_new(x, "pv", json_real(round(10*pv_kw*24)/10));
			json_array_append_new(fc, x);
		}
		json_object_set_new(j, "forecast", fc);
	}
	if (heatloss.fit.days) json_object_set_new(j, "fit", json_pack("{s: f, s: f, s: f, s: i, s: f}",
				"w_per_k", round(1000*heatloss.fit.h), "gains_w", round(1000*heatloss.fit.gains),
				"rms_kwh", round(10*heatloss.fit.rms)/10, "days", heatloss.fit.days,
				"balance", round(10*hl_balance(&heatloss.fit, heatloss.t_in))/10));
	if (heatloss.fit.days) {
		json_t *ft = json_object_get(j, "fit");
		json_object_set_new(ft, "sun", json_real(round(100*heatloss.fit.sun)/100));
		json_object_set_new(ft, "sun_days", json_integer(heatloss.fit.sun_days));
		json_object_set_new(ft, "w_per_k_se", json_real(round(1000*heatloss.fit.h_se)));
		json_object_set_new(ft, "gains_w_se", json_real(round(1000*heatloss.fit.gains_se)));
		json_object_set_new(ft, "inverters_w", json_real(round(1000*heatloss.fit.inv)));
		json_object_set_new(ft, "inverter_days", json_integer(heatloss.fit.inv_days));
		json_object_set_new(ft, "heat_days", json_integer(heatloss.fit.heat_days));
		json_object_set_new(ft, "cool_days", json_integer(heatloss.fit.cool_days));
	}
	text = json_dumps(j, JSON_COMPACT|JSON_REAL_PRECISION(10));
	json_decref(j);
	pthread_mutex_lock(&d->solar_mutex);
	free(d->heatloss_json);
	d->heatloss_json = text;
	pthread_mutex_unlock(&d->solar_mutex);
}

/* a forecast of the table ned of the quarters from q on, into out (NAN
 * where there is none): type 203 the outdoor temperature (de_weather.py),
 * 2 NED's solar */
typedef struct dayplan_tfc_row_s {
	long long start, q;
	double t, *out;
	int n;
} dayplan_tfc_row_t;

static void dayplan_tfc_row(void *priv) {
	dayplan_tfc_row_t *r = priv;
	long long k = (r->start - r->q)/DAYPLAN_QUARTER;

	if (k >= 0 && k < r->n) r->out[k] = r->t;
}

static void dayplan_t_forecast(data_t *d, long long q, int n, double *out, int type) {
	static time_t failed;
	time_t now = monotonic_s();
	long long from = q, to = q + (long long)n*DAYPLAN_QUARTER, typ = type;
	dayplan_tfc_row_t r = { .q = q, .n = n, .out = out };
	MYSQL_BIND param[3] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &typ },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &to },
	};
	MYSQL_BIND result[2] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.t },
	};

	for (int k = 0; k < n; k++) out[k] = NAN;
	if (failed && now - failed < HEATLOSS_RETRY) return;
	if (do_mysql_query_rows(d, result, "SELECT ned_start, ned_volume FROM ned WHERE ned_type = ? "
				"AND ned_classification = 1 AND ned_start >= ? AND ned_start < ? "
				"ORDER BY ned_start", param, dayplan_tfc_row, &r)) failed = now;
	else failed = 0;
}

/* our panels per quarter from the map (solar_map) and the forecast of the
 * radiation at home (fetch.solar: ned 212 DNI, 213 DHI); also the power
 * for the heat loss (pv_fc, kW) where it is known */
#define SKY_GHI		211
#define SKY_DNI		212
#define SKY_DHI		213
#define SKY_TEMP	214

/* the model of our panels in the database (dayplan.sql: solar_model, one
 * row per inverter with its part of the file of tools/solar_sky.py
 * --model, and solar_skyline_obs, the clear quarters it learned from):
 * the database has the model, solar_model (the file) fills it when it is
 * empty; on a clear quarter domoctopus checks per inverter how much of
 * the sun beam got through and moves the skyline where two quarters say
 * it is wrong (sky_learn) */
#define SKY_DB_RETRY		3600	/* s, the tables again after a failure */
#define SKY_OBS_AGE		(3*365*86400LL)	/* s, older clear quarters are forgotten */
#define SKY_LEARN_MIN_W		100	/* W of all panels, less: not learned */
#define SKY_STEADY		0.05	/* the minutes go up and down at most this part of the mean */
#define SKY_STEADY_W		20	/* ... + this (W) */
#define SKY_CLEAR_BEAM		0.6	/* the sun beam of the light on a level surface, the forecast */
#define SKY_CLEAR_DNI		150	/* W/m2 at least */
#define SKY_CLIP		0.97	/* of pmax: clipped, not learned */
#define SKY_BEAM_MIN		50	/* W/m2 of the beam on the panels, less: not learned */
#define SKY_MINUTE_S		40	/* s of every minute measured */

/* the name without spaces and in lower case: the model has "SB15 Left"
 * (the database of the logger), the configuration sb15left */
static void sky_norm(char *out, size_t len, const char *in) {
	size_t n = 0;

	for (; *in && n + 1 < len; in++)
		if (isalnum((unsigned char)*in)) out[n++] = tolower((unsigned char)*in);
	out[n] = '\0';
}

/* the solar inverters to the devices of the model */
static void sky_match(data_t *d) {
	sky_map_t *m = d->cfg.dayplan_sky;
	char a[40], b[40];

	for (int i = 0; i < SKY_DEVICES; i++) dayplan.sky_dev[i] = -1;
	if (!m) return;
	for (int i = 0; i < d->no_solar && i < SKY_DEVICES; i++) {
		sky_norm(a, sizeof(a), d->solar[i]->name);
		for (int k = 0; k < m->n; k++) {
			sky_norm(b, sizeof(b), m->dev[k].name);
			if (!strcmp(a, b)) dayplan.sky_dev[i] = k;
		}
		if (dayplan.sky_dev[i] < 0) VERBOSE("solar model: no device for the inverter %s: it "
				"is not learned from", d->solar[i]->name);
	}
}

static int sky_dev_index(const sky_map_t *m, const char *name) {
	for (int k = 0; k < m->n; k++) if (!strcmp(m->dev[k].name, name)) return k;
	return -1;
}

typedef struct sky_row_s {
	char name[33], params[16384];
	unsigned long name_len, params_len;
	long long t;
	double az, el, s;
	json_t *devs;		/* the devices of the model */
	sky_map_t *m;		/* the clear quarters into it */
	int bad, n;
} sky_row_t;

static void sky_name_end(sky_row_t *r) {
	r->name[r->name_len < sizeof(r->name) ? r->name_len : sizeof(r->name) - 1] = '\0';
}

static void sky_model_row(void *priv) {
	sky_row_t *r = priv;
	json_error_t je;
	json_t *v;

	sky_name_end(r);
	if (r->params_len >= sizeof(r->params)) {
		r->bad = 1;
		return;
	}
	r->params[r->params_len] = '\0';
	if (!(v = json_loads(r->params, 0, &je))) {
		r->bad = 1;
		return;
	}
	json_object_set_new(r->devs, r->name, v);
}

static void sky_obs_row(void *priv) {
	sky_row_t *r = priv;
	int k;

	sky_name_end(r);
	if ((k = sky_dev_index(r->m, r->name)) < 0) return;
	sky_learn(&r->m->dev[k], r->az, r->el, r->s, r->t);
	r->n++;
}

/* the model of the file into the empty table; 0 on success */
static int sky_db_seed(data_t *d, json_t *model) {
	json_t *devs = json_object_get(model, "devices"), *v;
	const char *name;
	long long t = time(NULL);

	json_object_foreach(devs, name, v) {
		char *text = json_dumps(v, JSON_COMPACT);
		unsigned long nlen = strlen(name), tlen;
		int ret;
		if (!text) return -1;
		tlen = strlen(text);
		MYSQL_BIND p[3] = {
			{ .buffer_type = MYSQL_TYPE_STRING, .buffer = (char*)name, .buffer_length = nlen, .length = &nlen },
			{ .buffer_type = MYSQL_TYPE_STRING, .buffer = text, .buffer_length = tlen, .length = &tlen },
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &t },
		};
		ret = do_mysql_query(d, NULL, "INSERT INTO solar_model ( sm_device, sm_params, sm_stored ) "
				"VALUES ( ?, ?, ? )", p);
		free(text);
		if (ret < 0) return -1;
	}
	return 0;
}

/* the model from the database, or the file's into an empty database; and
 * the clear quarters it learned from; until that works the model of the
 * file (if any) is used and learns in memory only */
static void sky_db_check(data_t *d, time_t now) {
	config_t *c = &d->cfg;
	static sky_row_t r;
	static int warned;
	MYSQL_BIND mres[2] = {
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = r.name, .buffer_length = sizeof(r.name) - 1,
			.length = &r.name_len },
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = r.params, .buffer_length = sizeof(r.params),
			.length = &r.params_len },
	};
	MYSQL_BIND ores[5] = {
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = r.name, .buffer_length = sizeof(r.name) - 1,
			.length = &r.name_len },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.t },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.az },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.el },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.s },
	};
	long long since = (long long)time(NULL) - SKY_OBS_AGE;
	MYSQL_BIND psince[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &since } };
	json_t *root;
	sky_map_t *m;
	char err[160];

	if (dayplan.sky_db == 1 || isnan(c->dayplan_lat)) return;
	if (dayplan.sky_db_tried && now - dayplan.sky_db_tried < SKY_DB_RETRY) return;
	if (!dayplan.sky_db_tried) {
		dayplan.sky_source = c->dayplan_sky ? "file" : NULL;
		sky_match(d);
	}
	dayplan.sky_db_tried = now;
	dayplan.sky_db = -1;
	memset(&r, 0, sizeof(r));
	root = json_pack("{s: i, s: {}}", "version", 2, "devices");
	r.devs = json_object_get(root, "devices");
	if (do_mysql_query_rows(d, mres, "SELECT sm_device, sm_params FROM solar_model ORDER BY sm_device",
				NULL, sky_model_row, &r)) {
		if (!warned) WARNING("solar model: no table solar_model (dayplan.sql): %s",
				c->dayplan_sky ? "the model of solar_model is used, what it learns is lost "
				"at a restart" : "no model");
		warned = 1;
		json_decref(root);
		return;
	}
	warned = 0;
	if (!json_object_size(r.devs)) {
		json_decref(root);
		if (!c->dayplan_sky_json) {
			VERBOSE("solar model: none in the database and no solar_model to fill it with");
			return;
		}
		if (sky_db_seed(d, c->dayplan_sky_json)) {
			WARNING("solar model: unable to store the model of solar_model in solar_model "
					"(dayplan.sql); trying again in an hour");
			do_mysql_query(d, NULL, "DELETE FROM solar_model", NULL);
			return;
		}
		VERBOSE("solar model: the model of solar_model is now in the database, it learns from "
				"clear quarters there");
		dayplan.sky_source = "database";
		dayplan.sky_db = 1;
		return;
	}
	if (!(m = malloc(sizeof(*m)))) {
		json_decref(root);
		return;
	}
	if (r.bad || sky_map_load(m, root, err, sizeof(err))) {
		WARNING("solar model: the one in the database is broken: %s; empty solar_model "
				"(DELETE FROM solar_model) to fill it again from solar_model", r.bad ? "a row of sm_params" : err);
		free(m);
		json_decref(root);
		return;
	}
	json_decref(root);
	r.m = m;
	if (do_mysql_query_rows(d, ores, "SELECT sso_device, sso_time, sso_az, sso_el, sso_s FROM "
				"solar_skyline_obs WHERE sso_time >= ? ORDER BY sso_time", psince, sky_obs_row, &r))
		WARNING("solar model: no table solar_skyline_obs (dayplan.sql): what it learns is "
				"not stored");
	free(c->dayplan_sky);	/* all of the model is used in this thread */
	c->dayplan_sky = m;
	sky_match(d);
	{
		int moved = 0;
		for (int k = 0; k < m->n; k++) for (int b = 0; b < SKY_BINS; b++)
			if (m->dev[k].h[b] != m->dev[k].h0[b]) moved++;
		VERBOSE("solar model: from the database, %d inverters, %d clear quarters, the skyline "
				"moved in %d bins%s", m->n, r.n, moved, c->dayplan_sky_learn ? "" :
				" (solar_learn is off)");
	}
	dayplan.sky_source = "database";
	dayplan.sky_db = 1;
}

/* store a clear quarter */
static void sky_db_obs(data_t *d, int k, long long t, double az, double el, double s) {
	sky_dev_t *v = &d->cfg.dayplan_sky->dev[k];
	unsigned long nlen = strlen(v->name);
	MYSQL_BIND p[5] = {
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = v->name, .buffer_length = nlen, .length = &nlen },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &t },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &az },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &el },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &s },
	};

	if (dayplan.sky_db != 1) return;
	if (do_mysql_query(d, NULL, "INSERT IGNORE INTO solar_skyline_obs ( sso_device, sso_time, sso_az, "
				"sso_el, sso_s ) VALUES ( ?, ?, ?, ?, ? )", p) < 0)
		WARNING("solar model: unable to store a clear quarter of %s", v->name);
}

/* a finished quarter (q): when the panels gave a steady power (the
 * minutes without ups and downs) while the forecast had a clear sky,
 * every inverter that did not clip and was not limited says how much of
 * the sun beam got through (sky_through), and the skyline in the
 * direction of the sun learns from it */
static void sky_learn_quarter(data_t *d, long long q) {
	config_t *c = &d->cfg;
	sky_map_t *m = c->dayplan_sky;
	double mm[SKY_DEVICES][15], tot[15] = { 0 }, mean = 0, tv = 0, excess, az, el, dni, dhi, ghi, ta, beam;
	int ni = d->no_solar < SKY_DEVICES ? d->no_solar : SKY_DEVICES, used = 0, learned = 0;
	char msg[512];
	size_t ml = 0;

	if (!m || !c->dayplan_sky_learn || !q || isnan(c->dayplan_lat)) return;
	for (int i = 0; i < ni; i++) {
		if (dayplan.sky_dev[i] < 0) continue;
		for (int k = 0; k < 15; k++) {
			if (dayplan.sky_s[i][k] < SKY_MINUTE_S) return;	/* not measured all along */
			mm[i][k] = dayplan.sky_ws[i][k]/dayplan.sky_s[i][k];
			tot[k] += mm[i][k];
		}
		used++;
	}
	if (!used) return;
	for (int k = 0; k < 15; k++) {
		mean += tot[k]/15;
		if (k) tv += fabs(tot[k] - tot[k - 1]);
	}
	if (mean < SKY_LEARN_MIN_W) return;
	// on a clear sky the power goes one way through a quarter
	excess = tv - fabs(tot[14] - tot[0]);
	if (excess > SKY_STEADY*mean + SKY_STEADY_W) {
		SUBVERBOSE(LOG_BATTERY, "solar model: the quarter of %lld is not steady (%.0f W up and "
				"down, mean %.0f W): not learned", q, excess, mean);
		return;
	}
	sky_sun(q + DAYPLAN_QUARTER/2, c->dayplan_lat, c->dayplan_lon, &az, &el);
	if (!(el > 0)) return;
	// steady under an even grey sky too: the forecast must say clear
	dayplan_t_forecast(d, q, 1, &dni, SKY_DNI);
	dayplan_t_forecast(d, q, 1, &dhi, SKY_DHI);
	dayplan_t_forecast(d, q, 1, &ghi, SKY_GHI);
	dayplan_t_forecast(d, q, 1, &ta, SKY_TEMP);
	if (!isfinite(dni) || !isfinite(dhi)) return;
	beam = dni*sin(el*M_PI/180);
	if (dni < SKY_CLEAR_DNI || beam < SKY_CLEAR_BEAM*(beam + dhi)) {
		SUBVERBOSE(LOG_BATTERY, "solar model: the quarter of %lld is steady, but not clear in "
				"the forecast (DNI %.0f, DHI %.0f W/m2): not learned", q, dni, dhi);
		return;
	}
	for (int i = 0; i < ni; i++) {
		int k = dayplan.sky_dev[i], b;
		double p = 0, top = 0, s, pb, h0;
		sky_dev_t *v;
		if (k < 0) continue;
		v = &m->dev[k];
		for (int x = 0; x < 15; x++) {
			p += mm[i][x]/15;
			if (mm[i][x] > top) top = mm[i][x];
		}
		if (dayplan.sky_curt[i] || top >= SKY_CLIP*v->pmax) continue;
		s = sky_through(v, az, el, dni, dhi, ghi, ta, p, &pb);
		if (!isfinite(s) || pb < SKY_BEAM_MIN) continue;
		if (s < -0.5 || s > 2) {
			SUBVERBOSE(LOG_BATTERY, "solar model: %s gave %.0f W in the quarter of %lld, %.2f of "
					"the beam: too far off, not learned", v->name, p, q, s);
			continue;
		}
		b = sky_bin(az);
		h0 = v->h[b];
		sky_learn(v, az, el, s, q);
		sky_db_obs(d, k, q, az, el, s);
		if (ml < sizeof(msg)) ml += snprintf(msg + ml, sizeof(msg) - ml, "%s%s %.0f W, %.2f of the beam",
				learned ? ", " : "", v->name, p, s);
		if (v->h[b] != h0)
			VERBOSE("solar model: the skyline of %s at %.1f-%.1f degrees moved from %.1f to %.1f "
					"degrees (%.1f of the year fit)", v->name, b*SKY_STEP, (b + 1)*SKY_STEP,
					h0, v->h[b], v->h0[b]);
		learned++;
	}
	if (learned) VERBOSE("solar model: a clear quarter (%lld, the sun at %.1f/%.1f degrees, DNI %.0f, "
			"DHI %.0f W/m2): %s", q, az, el, dni, dhi, msg);
}

static void dayplan_sky_forecast(data_t *d, long long q, int n) {
	config_t *c = &d->cfg;
	static double dni[DAYPLAN_MAX], dhi[DAYPLAN_MAX], ghi[DAYPLAN_MAX], ta[DAYPLAN_MAX];

	dayplan.sky_quarters = 0;
	for (int k = 0; k < n; k++) dayplan.pv_sky[k] = NAN;
	if (!c->dayplan_sky) return;
	{
		// when the radiation was fetched, until when (the status page)
		long long typ = SKY_DNI;
		MYSQL_BIND param[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &typ } };
		MYSQL_BIND res[2] = {
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &dayplan.sky_fetched },
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &dayplan.sky_until },
		};
		if (do_mysql_query_rows(d, res, "SELECT COALESCE(MAX(ned_fetched), 0), COALESCE(MAX(ned_start), 0) "
					"FROM ned WHERE ned_type = ? AND ned_classification = 1", param,
					dayplan_nothing, NULL)) dayplan.sky_fetched = dayplan.sky_until = 0;
	}
	dayplan_t_forecast(d, q, n, dni, SKY_DNI);
	dayplan_t_forecast(d, q, n, dhi, SKY_DHI);
	dayplan_t_forecast(d, q, n, ghi, SKY_GHI);
	dayplan_t_forecast(d, q, n, ta, SKY_TEMP);
	for (int k = 0; k < n; k++) {
		if (!isfinite(dni[k]) || !isfinite(dhi[k])) continue;
		dayplan.pv_sky[k] = sky_quarter(c->dayplan_sky, q + (long long)k*DAYPLAN_QUARTER,
				c->dayplan_lat, c->dayplan_lon, dni[k], dhi[k], ghi[k], ta[k]);
		dayplan.pv_fc[k] = 4*dayplan.pv_sky[k];
		dayplan.sky_quarters++;
	}
}

/* how much the heat pump uses at t_fc compared with t_hist (the same
 * quarter of an earlier day): the heat the house needs (the heat loss
 * fit, else the degrees below the indoor temperature) divided by the COP;
 * 1 when the earlier day needed no heat (or cooled) */
#define DAYPLAN_HP_SCALE_MAX	3.0

static double dayplan_hp_scale(double t_in, double t_hist, double t_fc, double pv_hist, double pv_fc) {
	double need_h, need_f, s;

	if (isnan(t_hist) || isnan(t_fc)) return 1;
	if (isnan(t_in)) t_in = 20;
	if (isnan(pv_hist) || isnan(pv_fc)) pv_hist = pv_fc = NAN;	/* both, or none */
	if (heatloss.fit.days) {
		need_h = hl_heat(&heatloss.fit, t_in, t_hist, pv_hist, 1);
		need_f = hl_heat(&heatloss.fit, t_in, t_fc, pv_fc, 1);
	} else {
		need_h = fmax(0, t_in - t_hist);
		need_f = fmax(0, t_in - t_fc);
	}
	if (need_h < 1e-3) return 1;
	s = need_f/need_h*heatloss_cop(t_hist)/heatloss_cop(t_fc);
	return s > DAYPLAN_HP_SCALE_MAX ? DAYPLAN_HP_SCALE_MAX : s;
}

/* the sun as the mean power of our panels over the local day of t: of a
 * day in the history (the heat loss days), or of the forecast (pv_fc of
 * the plan, when it covers 3/4 of the day); NAN: unknown */
static double heatloss_pv_day(long long t) {
	long long ds = heatloss_day(t);

	for (int i = heatloss.nd - 1; i >= 0; i--)
		if (heatloss.days[i].start == ds) return heatloss.days[i].pv/24;
	return NAN;
}

static double dayplan_pv_day(long long q, int total, long long t) {
	long long ds = heatloss_day(t), de = heatloss_day(ds + 86400 + 43200);
	double sum = 0;
	int m = 0, n = (de - ds)/DAYPLAN_QUARTER;

	for (int k = 0; k < total; k++) {
		long long s = q + (long long)k*DAYPLAN_QUARTER;
		if (s < ds || s >= de || isnan(dayplan.pv_fc[k])) continue;
		sum += dayplan.pv_fc[k];
		m++;
	}
	return m >= n*3/4 ? sum/m : NAN;
}

static void dayplan_manage(data_t *d) {
	config_t *c = &d->cfg;
	time_t t = time(NULL), now = monotonic_s();
	long long q = t - t%DAYPLAN_QUARTER;
	double e, emax, soc;
	int newq = q != dayplan.cmd_start, changed, known = 0;
	dp_params_t p;

	if (dayplan.fol.q && dayplan.fol.q < q) dayplan_store_follow(d);
	sky_db_check(d, now);
	dayplan_measure(d, t);
	dayplan_hist_load(d, now);
	heatloss_update(d, t, now);
	changed = dayplan_prices(d, q, now);
	{	// the end of the known prices, for the forecast of NED after it
		long long until = q;
		for (int k = 0; k < dayplan.n && dayplan.valid[k] && dayplan.start[k] == until; k++)
			until += DAYPLAN_QUARTER;
		if (until > q && (changed || newq || !dayplan.fit_fetched ||
					now - dayplan.fit_fetched >= DAYPLAN_FIT_REFRESH))
			changed |= dayplan_ned(d, q, until, now);
	}
	if (!newq && !changed && dayplan.plan_start) return;

	if (dayplan_energy(d, &e, &emax, &soc)) {
		if (!dayplan.warned_soc) WARNING("day planner: no estimate of the state of charge, "
				"no plan%s", newq ? "" : " (the command of this quarter stays)");
		dayplan.warned_soc = 1;
		// during a quarter the command made at its start stays (the
		// database away for a moment made it Idle in the middle of a
		// charge); a new quarter without an estimate: none
		if (newq) dayplan.cmd_start = 0;
		return;
	}
	dayplan.warned_soc = 0;

	// the quarters with prices, without a hole, from this quarter on
	while (known < dayplan.n && dayplan.valid[known] &&
			dayplan.start[known] == q + (long long)known*DAYPLAN_QUARTER) known++;
	if (!known) {
		if (!dayplan.warned_prices) WARNING("day planner: no prices for this quarter, no plan");
		dayplan.warned_prices = 1;
		if (!newq) return;	/* the plan and command of this quarter stay */
		dp_free(&dayplan.plan);
		dayplan.plan_start = 0;
		dayplan.cmd_start = 0;
		return;
	}
	// after them: predicted from the share of wind and solar (NED)
	int total = known;
	for (int i = 0; i < dayplan.ned_n && total < DAYPLAN_MAX && dayplan.fit.n; i++) {
		long long s = q + (long long)total*DAYPLAN_QUARTER;
		if (dayplan.ned_start[i] < s) continue;
		if (dayplan.ned_start[i] > s) break;
		dayplan.q[total].buy = dayplan_predict(s, dayplan.ned_share[i],
				dayplan.ned_de[i][0], dayplan.ned_de[i][1]);
		dayplan.q[total].sell = dayplan.q[total].buy - dayplan.fit.spread;
		total++;
	}
	dayplan.predicted = total - known;
	dayplan_t_forecast(d, q, total, dayplan.t_fc, 203);
	{
		// the temperature at home (fetch.solar, 214) is better than De Bilt
		static double th[DAYPLAN_MAX];
		dayplan_t_forecast(d, q, total, th, SKY_TEMP);
		for (int k = 0; k < total; k++) if (isfinite(th[k])) dayplan.t_fc[k] = th[k];
	}
	heatloss_pv_forecast(d, q, total, dayplan.pv_fc);
	dayplan_sky_forecast(d, q, total);
	for (int k = 0; k < total; k++) {
		long long s = q + (long long)k*DAYPLAN_QUARTER;
		double kwh = 0, hp, t_hist;
		dayplan.fc_age[k] = 0;
		dayplan.fc_hp[k] = 0;
		for (int a = 1; a <= c->dayplan_days; a++)
			if (!dayplan_hist_get(s - a*86400LL, &kwh)) {
				dayplan.fc_age[k] = a;
				break;
			}
		// the heat pump of that day, for the outdoor temperature forecast
		dayplan.hp_net[k] = 0;
		if (dayplan.fc_age[k] && !dayplan_hist_heat(s - dayplan.fc_age[k]*86400LL, &hp, &t_hist) &&
				hp > 0) {
			if (!isnan(dayplan.t_fc[k]))
				dayplan.fc_hp[k] = hp*(dayplan_hp_scale(heatloss.nd ? heatloss.t_in : NAN, t_hist,
							dayplan.t_fc[k], heatloss_pv_day(s - dayplan.fc_age[k]*86400LL),
							dayplan_pv_day(q, total, s)) - 1);
			dayplan.hp_net[k] = hp + dayplan.fc_hp[k];
		}
		dayplan.q[k].net = dayplan.fc_age[k] ? kwh + dayplan.fc_hp[k] : 0;
		// our panels from the radiation forecast at home instead of the
		// sun of that earlier day (it is in its net load)
		if (dayplan.fc_age[k] && isfinite(dayplan.pv_sky[k])) {
			double hs = dayplan_hist_solar(s - dayplan.fc_age[k]*86400LL);
			if (isfinite(hs)) dayplan.q[k].net += hs - dayplan.pv_sky[k];
		}
		if (k >= known) continue;
		dayplan.q[k].buy = dayplan.buy[k];
		dayplan.q[k].sell = dayplan.sell[k];
	}

	dayplan.warned_prices = 0;
	dp_free(&dayplan.plan);
	// keep_reserve: the drain below the reserve costs more than charging
	// at any moment, so the plan charges ahead of it at a good time
	dayplan_deficit = dp_deficit_price(dayplan.q, total, d->cfg.dayplan_eta);
	dayplan_params(d, emax, &p);
	// (the heat decision needs plan_start for the gas prices)
	dayplan.plan_start = q;
	dayplan.plan_until = q + (long long)known*DAYPLAN_QUARTER;
	dayplan.plan_end = q + (long long)total*DAYPLAN_QUARTER;
	for (int k = 0; k < total; k++) dayplan.heat[k] = -1;
	if (c->dayplan_heat_pump) {
		dayplan_hp_model(d, total, heatloss.nd ? heatloss.t_in : 20);
		if (dayplan_plan_heat(d, &p, e, emax, total, dp_term_price(dayplan.q, total, p.eta))) {
			WARNING("day planner: planning failed (out of memory?)");
			dayplan.plan_start = 0;
			dayplan.cmd_start = 0;
			return;
		}
	} else if (dp_plan(&p, dayplan.q, total, dp_term_price(dayplan.q, total, p.eta), &dayplan.plan)) {
		WARNING("day planner: planning failed (out of memory?)");
		dayplan.plan_start = 0;
		dayplan.cmd_start = 0;
		return;
	}

	if (newq) {
		// the command of this quarter, kept until the next
		long long prev = dayplan.cmd_start;
		dayplan.cmd_start = q;
		dayplan.cmd_full = dp_command_qfull(&p, &dayplan.plan, dayplan.q, 0, e);
		dayplan.cmd = DP_CMD(dayplan.cmd_full);
		dayplan.cmd_power = dayplan_power_of(c, &p, dayplan.cmd_full);
		dayplan.cmd_net = dayplan.q[0].net;
		dayplan.cmd_e = e;
		// a new choice, or none before it: it starts now
		if (dayplan.heat[0] != dayplan.cmd_heat || prev != q - DAYPLAN_QUARTER)
			dayplan.heat_since = q;
		dayplan.cmd_heat = dayplan.heat[0];
		dayplan.cmd_eprice = c->dayplan_heat_pump ? dayplan.eprice[0] : NAN;
		dayplan.cmd_gas_heat = c->dayplan_heat_pump ? dayplan.gas_heat[0] : NAN;
		if (c->dayplan_heat_pump) VERBOSE("day planner: heating with %s this quarter "
				"(electricity %.4f EUR/kWh, COP %.2f at %.1f C: %.4f EUR/kWh heat, "
				"gas %.4f EUR/kWh heat)", dayplan.cmd_heat < 0 ? "? (unknown)" :
				dayplan_heat_name(dayplan.cmd_heat), dayplan.cmd_eprice, dayplan.cop,
				dayplan.t_out, dayplan.cmd_eprice/dayplan.cop, dayplan.cmd_gas_heat);
		VERBOSE("day planner: %s%s this quarter (%.1f of %.1f kWh above the reserve, "
				"buy %.4f sell %.4f EUR/kWh, forecast %.2f kWh, planned until %lld)",
				bp_command_name(dayplan.cmd), dayplan_power_label(dayplan.cmd_power), e, emax, dayplan.q[0].buy, dayplan.q[0].sell,
				dayplan.q[0].net, dayplan.plan_until);
		dayplan_store(d, soc);
	} else VERBOSE("day planner: new prices, planned until %lld", dayplan.plan_until);
	// the next quarter, for its first seconds (dayplan_which): from the
	// energy at the end of this one, as planned
	dayplan.cmd_next_valid = 0;
	if (dayplan.plan.n > 1 && total > 1) {
		double g, e1 = dp_step(&p, dayplan.cmd_full, newq ? e : dayplan.cmd_e, dayplan.q[0].net, &g);
		int full = dp_command_qfull(&p, &dayplan.plan, dayplan.q, 1, fmin(emax, fmax(0, e1)));
		dayplan.cmd_next = DP_CMD(full);
		dayplan.cmd_next_power = dayplan_power_of(c, &p, full);
		dayplan.cmd_next_net = dayplan.q[1].net;
		dayplan.cmd_next_valid = 1;
	}

	char *text = dayplan_json(d, e, emax, soc, known);
	if (!text) return;
	mq_publishs(d->m, "domoctopus/battery/dayplan", text);
	pthread_mutex_lock(&d->solar_mutex);
	free(d->dayplan_json);
	d->dayplan_json = text;
	pthread_mutex_unlock(&d->solar_mutex);
}

/* heat pump (1) or gas (0) for this quarter, -1: not known */
static int dayplan_heat_now(void) {
	time_t t = time(NULL);

	if (!dayplan.cmd_start || dayplan.cmd_start != t - t%DAYPLAN_QUARTER) return -1;
	return dayplan.cmd_heat;
}

/* the aircos: the impossible combinations of the modes (chosen and what
 * they do) and what would be sent to them (dry run); every 10 s and on a
 * change, from mangrid */
#define AIRCO_INTERVAL		10	/* s */
#define AIRCO_MAX		16

static void airco_manage(data_t *d) {
	static int conflict = -1;
	static char why_published[256];
	static char *wanted_published[AIRCO_MAX];
	static char *sent[AIRCO_MAX];		/* the last control message sent */
	static time_t sent_when[AIRCO_MAX];	/* monotonic */
	int cv_auto, econo, fresh_[AIRCO_MAX], heats[AIRCO_MAX], can_heat[AIRCO_MAX], is_auto[AIRCO_MAX];
	int rooms_on[AIRCO_MAX], cool_rooms[AIRCO_MAX], room_cool[AIRCO_MAX], cool_blocked[AIRCO_MAX];
	int cools[AIRCO_MAX], no_cool[AIRCO_MAX];
	char no_cool_why[96];
	static int auto_cooling[AIRCO_MAX];
	double t_out;
	const char *heat_room;
	static int behind_published = -1;
	static char behind_why[256];
	config_t *c = &d->cfg;
	time_t now = monotonic_s();
	int n = c->no_aircos < AIRCO_MAX ? c->no_aircos : AIRCO_MAX;
	int chosen[AIRCO_MAX], running[AIRCO_MAX], heat = dayplan_heat_now(), found;
	const char *names[AIRCO_MAX];
	double setpoint[AIRCO_MAX];
	double rtemp[AIRCO_MAX][8], rsp[AIRCO_MAX][8], rsp_cool[AIRCO_MAX][8];
	int nrooms[AIRCO_MAX];
	char why[256];
	json_t *all;

	pthread_mutex_lock(&d->mutex);
	if (airco_last && now - airco_last < AIRCO_INTERVAL && !airco_changed) {
		pthread_mutex_unlock(&d->mutex);
		return;
	}
	airco_last = now;
	airco_changed = 0;
	cv_auto = d->on;
	all = json_array();
	for (int i = 0; i < n; i++) {
		airco_t *a = &c->aircos[i];
		json_t *p = json_object_get(a->state, "power");
		int fresh = a->state && now - a->heard <= DAYPLAN_AIRCO_FRESH;
		heats[i] = 0;

		names[i] = a->id;
		chosen[i] = a->am_mode;
		fresh_[i] = fresh;
		running[i] = !fresh ? -1 : am_running(json_is_boolean(p) ? json_is_true(p) :
				json_is_integer(p) ? json_integer_value(p) != 0 : -1,
				json_string_value(json_object_get(a->state, "mode")));
		// the setpoint of its room (the highest of its rooms)
		setpoint[i] = NAN;
		can_heat[i] = 0;
		// a room whose climate is off in HA doesn't count: no setpoint;
		// all its rooms off: the airco is off
		rooms_on[i] = 0;
		cool_rooms[i] = 0;
		for (int r = 0; r < a->no_rooms; r++) {
			if (a->rooms[r]->mode == MODE_OFF) continue;
			rooms_on[i]++;
			if (a->rooms[r]->mode == MODE_COOL) {
				cool_rooms[i]++;
				continue;
			}
			if (!a->rooms[r]->cooling_only) can_heat[i] = 1;
			if (a->rooms[r]->setpoint_valid && !(a->rooms[r]->setpoint <= setpoint[i]))
				setpoint[i] = a->rooms[r]->setpoint;
		}
		// the temperature and setpoint of every room, for remote control
		nrooms[i] = a->no_rooms < 8 ? a->no_rooms : 8;
		for (int r = 0; r < nrooms[i]; r++) {
			rtemp[i][r] = a->rooms[r]->temp_valid ? a->rooms[r]->temp : NAN;
			// the heated rooms (cooled when auto cools), the rooms set to cool
			rsp[i][r] = a->rooms[r]->setpoint_valid && a->rooms[r]->mode == MODE_HEAT ?
				a->rooms[r]->setpoint : NAN;
			rsp_cool[i][r] = a->rooms[r]->setpoint_valid && a->rooms[r]->mode == MODE_COOL ?
				a->rooms[r]->setpoint : NAN;
		}
	}
	// heating requested somewhere (a room set to heat more than
	// AIRCO_HEAT_FIRST below its setpoint, whatever heats it): then
	// nothing cools
	heat_room = NULL;
	for (int r = 0; r < c->no_rooms && !heat_room; r++) {
		room_t *room = &c->rooms[r];
		if (room->mode == MODE_HEAT && !room->cooling_only && !room->heat_off &&
				room->temp_valid && room->setpoint_valid &&
				room->setpoint - room->temp > AIRCO_HEAT_FIRST)
			heat_room = room->id;
	}
	pthread_mutex_unlock(&d->mutex);

	// auto (and no choice): domoctopus chooses heat, cool or off; from
	// here on chosen[] is what the airco should do
	t_out = dayplan_t_out(d);
	for (int i = 0; i < n; i++) {
		is_auto[i] = chosen[i] < 0 || chosen[i] == AM_AUTO;
		if (!is_auto[i]) {
			auto_cooling[i] = 0;
			continue;
		}
		chosen[i] = am_auto(t_out, c->airco_cool_from, c->airco_cool_margin, rtemp[i], rsp[i],
				nrooms[i], can_heat[i], auto_cooling[i]);
		auto_cooling[i] = chosen[i] == AM_COOL;
	}
	for (int i = 0; i < n; i++)
		if (!rooms_on[i]) {
			chosen[i] = AM_OFF;
			auto_cooling[i] = 0;
		}
	// a room set to cool in HA: its airco (in auto) cools it (to its
	// setpoint); then the other auto aircos that would heat are off
	// (gas heats their rooms): the outdoor unit heats or cools
	int any_cool = 0;
	for (int i = 0; i < n; i++) {
		// heating requested somewhere: no cooling (auto or a room set to cool)
		// (its heated rooms may still have it heat)
		no_cool[i] = heat_room && is_auto[i] && (cool_rooms[i] || chosen[i] == AM_COOL) &&
			chosen[i] != AM_HEAT;
		if (heat_room && is_auto[i]) {
			if (chosen[i] == AM_COOL) chosen[i] = AM_OFF;
			auto_cooling[i] = 0;
			room_cool[i] = 0;
			continue;
		}
		room_cool[i] = cool_rooms[i] && is_auto[i] && rooms_on[i];
		if (room_cool[i]) {
			chosen[i] = AM_COOL;
			auto_cooling[i] = 0;
			memcpy(rsp[i], rsp_cool[i], sizeof(rsp[i]));
			setpoint[i] = NAN;
			for (int r = 0; r < nrooms[i]; r++)
				if (isfinite(rsp[i][r]) && !(rsp[i][r] >= setpoint[i])) setpoint[i] = rsp[i][r];
		}
		if (chosen[i] == AM_COOL || chosen[i] == AM_DRY) any_cool = 1;
	}
	for (int i = 0; i < n; i++) {
		cool_blocked[i] = any_cool && is_auto[i] && chosen[i] == AM_HEAT;
		if (cool_blocked[i]) chosen[i] = AM_OFF;
	}

	// economic while the battery is discharged to the grid for profit
	pthread_mutex_lock(&d->solar_mutex);
	econo = !strcmp(d->plan_command, "DISCHARGE");
	pthread_mutex_unlock(&d->solar_mutex);

	found = am_conflict(names, chosen, running, n, why, sizeof(why));
	if (found != conflict || strcmp(why, why_published)) {
		if (found) WARNING("aircos: %s", why);
		else if (conflict == 1) VERBOSE("aircos: no conflict anymore");
		mq_publishj(d->m, AIRCO_CONFLICT_STATE, "{s: b, s: s}", "conflict", found, "reason",
				found ? why : "");
		conflict = found;
		snprintf(why_published, sizeof(why_published), "%s", why);
	}

	for (int i = 0; i < n; i++) {
		am_wanted_t w;
		char topic[160];
		char *text;
		json_t *j;

		if (!c->aircos[i].am_command) continue;
		am_wanted(chosen[i], heat, setpoint[i], &w);
		if (!cv_auto) w.why = "not controlled: the CV auto switch is off";
		else if (!rooms_on[i]) w.why = c->aircos[i].no_rooms > 1 ?
			"the climate of its rooms is off" : "the climate of its room is off";
		else if (no_cool[i]) {
			snprintf(no_cool_why, sizeof(no_cool_why), "no cooling: %s asks for heat", heat_room);
			w.why = no_cool_why;
		} else if (room_cool[i]) w.why = "a room is set to cool";
		else if (cool_blocked[i]) w.why = "another airco cools: gas heats";
		else if (is_auto[i] && chosen[i] == AM_OFF) w.why = !can_heat[i] &&
			!(isfinite(t_out) && t_out >= c->airco_cool_from) ? "auto: its rooms are not heated" :
				"auto: warm outside, no room too warm";
		else if (is_auto[i] && chosen[i] == AM_COOL) w.why = "auto: warm outside, a room too warm";
		char cname[32];
		snprintf(cname, sizeof(cname), is_auto[i] ? "auto (%s)" : "%s", am_mode_name(chosen[i]));
		j = json_pack("{s: s, s: s, s: b, s: o, s: o, s: s, s: o, s: b}",
				"airco", names[i], "chosen", cname,
				"power", w.power, "mode", w.mode ? json_string(w.mode) : json_null(),
				"target", isfinite(w.target) ? json_real(w.target) : json_null(),
				"why", w.why, "running", running[i] < 0 ? json_null() :
				json_string(am_mode_name(running[i])), "sent", 0);
		{	// what would go to command/<name>/control (Faikout): remote:
			// the room temperature (env) and the band (target) every
			// control_interval s, local: the setpoint (temp)
			json_t *ctl = json_pack("{s: b}", "power", w.power);
			char ctopic[160];
			int control = cv_auto && chosen[i] >= 0;
			// it really heats its rooms: their gas heating goes off
			heats[i] = control && c->airco_send && w.power && !strcmp(w.mode, "heat") && fresh_[i];
			cools[i] = control && c->airco_send && w.power && !strcmp(w.mode, "cool") && fresh_[i];
			if (w.power) {
				json_object_set_new(ctl, "econo", econo ? json_true() : json_false());
				am_control_t rc;
				const char *letter = !strcmp(w.mode, "heat") ? "H" : !strcmp(w.mode, "cool") ? "C" : "D";
				json_object_set_new(ctl, "mode", json_string(letter));
				if (c->airco_remote) {
					am_control(chosen[i], rtemp[i], rsp[i], nrooms[i], c->airco_band, &rc);
					if (isfinite(rc.env)) json_object_set_new(ctl, "env", json_real(round(100*rc.env)/100));
					if (isfinite(rc.lo)) json_object_set_new(ctl, "target",
							json_pack("[f, f]", rc.lo, rc.hi));
					if (rc.room >= 0) json_object_set_new(j, "reference_room",
							json_string(c->aircos[i].rooms[rc.room]->id));
				} else if (isfinite(w.target)) json_object_set_new(ctl, "temp", json_real(w.target));
			}
			snprintf(ctopic, sizeof(ctopic), "command/%s/control", c->aircos[i].mqtt_name);
			json_object_set_new(j, "topic", json_string(ctopic));
			if (!control) {
				// the CV auto switch is off or no mode: leave the airco alone
				json_decref(ctl);
				json_object_set_new(j, "payload", json_null());
				free(sent[i]);
				sent[i] = NULL;
			} else {
				char *msg = json_dumps(ctl, JSON_COMPACT|JSON_REAL_PRECISION(10));
				json_object_set_new(j, "payload", ctl);
				if (w.power && c->airco_remote)
					json_object_set_new(j, "every", json_integer(c->airco_control_interval));
				// on a change, and remote again every control_interval s
				// (Faikout falls back to its own auto mode without it)
				if (msg && c->airco_send && (!sent[i] || strcmp(msg, sent[i]) ||
							now - sent_when[i] >= c->airco_control_interval)) {
					if (!sent[i] || strcmp(msg, sent[i]))
						VERBOSE("%s: %s %s", names[i], ctopic, msg);
					mq_commands(d->m, ctopic, msg);
					free(sent[i]);
					sent[i] = msg;
					sent_when[i] = now;
				} else free(msg);
				json_object_set_new(j, "sent", c->airco_send ? json_true() : json_false());
			}
		}
		json_array_append(all, j);
		text = json_dumps(j, JSON_COMPACT|JSON_REAL_PRECISION(10));
		json_decref(j);
		if (!text) continue;
		if (!wanted_published[i] || strcmp(text, wanted_published[i])) {
			snprintf(topic, sizeof(topic), "domoctopus/%s/wanted", names[i]);
			mq_publishs(d->m, topic, text);
			free(wanted_published[i]);
			wanted_published[i] = text;
		} else free(text);
	}
	// the rooms of an airco that heats: no gas; behind: it can't keep up
	int behind = 0;
	char bwhy[256] = "";
	pthread_mutex_lock(&d->mutex);
	for (int i = 0; i < n; i++) {
		airco_t *a = &c->aircos[i];
		for (int r = 0; r < a->no_rooms; r++) {
			room_t *room = a->rooms[r];
			int low = heats[i] && room->temp_valid && room->setpoint_valid &&
				room->setpoint - room->temp > AIRCO_BEHIND;
			room->airco_heats = heats[i] ? now : 0;
			room->airco_cools = cools[i] ? now : 0;
			if (!low) room->behind_since = 0;
			else if (!room->behind_since) room->behind_since = now;
			if (low && now - room->behind_since >= AIRCO_BEHIND_TIME && !behind) {
				behind = 1;
				snprintf(bwhy, sizeof(bwhy), "%s is %.1f C below its setpoint for %.0f min "
						"while %s heats it: gas should help (switch %s to off)",
						room->id, room->setpoint - room->temp,
						(now - room->behind_since)/60.0, a->id, a->id);
			}
		}
	}
	pthread_mutex_unlock(&d->mutex);
	if (behind != behind_published || strcmp(bwhy, behind_why)) {
		if (behind) WARNING("aircos: %s", bwhy);
		mq_publishj(d->m, AIRCO_BEHIND_STATE, "{s: b, s: s}", "behind", behind, "reason", bwhy);
		behind_published = behind;
		snprintf(behind_why, sizeof(behind_why), "%s", bwhy);
	}
	// on the status page: the rooms without gas heating
	for (size_t k = 0; k < json_array_size(all); k++) {
		json_t *e = json_array_get(all, k), *rooms = json_array();
		const char *id = json_string_value(json_object_get(e, "airco"));
		for (int i = 0; i < n; i++) {
			if (!heats[i] || !id || strcmp(id, names[i])) continue;
			for (int r = 0; r < c->aircos[i].no_rooms; r++)
				json_array_append_new(rooms, json_string(c->aircos[i].rooms[r]->id));
		}
		json_object_set_new(e, "gas_off", rooms);
	}

	json_t *st = json_pack("{s: b, s: s, s: b, s: s, s: o}", "conflict", found, "reason", found ? why : "",
			"behind", behind, "behind_reason", bwhy, "aircos", all);
	char *text = json_dumps(st, JSON_COMPACT|JSON_REAL_PRECISION(10));
	json_decref(st);
	pthread_mutex_lock(&d->solar_mutex);
	free(d->airco_json);
	d->airco_json = text;
	pthread_mutex_unlock(&d->solar_mutex);
}

/* the start of a quarter, the planner hasn't made its command yet: the
 * one it planned for it a quarter ago is used, for at most this long */
#define DAYPLAN_NEXT_GRACE	300	/* s */

/* 1: the command of this quarter, 2: the planned one of the next quarter
 * (it just started), 0: none */
static int dayplan_which_at(time_t t) {
	long long q = t - t%DAYPLAN_QUARTER;

	if (!dayplan.cmd_start) return 0;
	if (dayplan.cmd_start == q) return 1;
	if (dayplan.cmd_start == q - DAYPLAN_QUARTER && dayplan.cmd_next_valid && t - q < DAYPLAN_NEXT_GRACE)
		return 2;
	return 0;
}

static int dayplan_which(void) {
	return dayplan_which_at(time(NULL));
}

/* the power (W) of the command of the planner for this quarter, NAN: none
 * (full power, or not CHARGE/DISCHARGE) */
static double dayplan_command_power(void) {
	int w = dayplan_which();

	return w == 1 ? dayplan.cmd_power : w == 2 ? dayplan.cmd_next_power : NAN;
}

/* the net load (kWh, + import) the planner expects in this quarter, NAN:
 * no command */
static double dayplan_command_net(void) {
	int w = dayplan_which();

	return w == 1 ? dayplan.cmd_net : w == 2 ? dayplan.cmd_next_net : NAN;
}

/* the command of the planner for this quarter, -1: none */
static int dayplan_command(void) {
	int w = dayplan_which();

	return w == 1 ? dayplan.cmd : w == 2 ? dayplan.cmd_next : -1;
}

/* the commands of the battery from the database (table commands, each
 * row runs until the start of the row that points to it with
 * prev_command_id), for the battery plan; mangrid thread only */
#define PLAN_CMDS_MAX		50
#define PLAN_CMDS_RETRY		60	/* s */
#define PLAN_PUBLISH		5	/* s, the plan on MQTT at least this often */
#define PLAN_BATTERY_FRESH	60	/* s, data of the battery inverter */
#define PLAN_EST_FRESH		120	/* s, the estimate of the state of charge */
#define PLAN_RESERVE_HYST	0.5	/* %, above the reserve again before discharging */
#define SOC_BATTERY_FRESH	60	/* s, data of the battery inverter for a row
					   of batstats and the cost price */

static struct {
	int n;
	long long start[PLAN_CMDS_MAX], end[PLAN_CMDS_MAX];
	char command[PLAN_CMDS_MAX][32];
	time_t fetched;			/* monotonic, 0: never */
	time_t fetched_t;		/* unix time of that */
	int failed;
} plan_cmds;

#define PLAN_QUARTER		900	/* s, commands usually change on the quarter */

typedef struct plan_cmd_row_s {
	long long start, end;
	char command[64];
	unsigned long length;
	my_bool null;
} plan_cmd_row_t;

static void plan_cmd_row(void *priv) {
	plan_cmd_row_t *r = priv;
	int n = plan_cmds.n;
	size_t len = r->null ? 0 : r->length;

	if (n == PLAN_CMDS_MAX) return;
	if (len >= sizeof(plan_cmds.command[n])) len = sizeof(plan_cmds.command[n]) - 1;
	plan_cmds.start[n] = r->start;
	plan_cmds.end[n] = r->end;
	memcpy(plan_cmds.command[n], r->command, len);
	plan_cmds.command[n][len] = '\0';
	plan_cmds.n++;
}

/* read the commands again: every refresh s, at the start of every
 * quarter and when a row ends (a new row may have been added late) */
static int plan_cmds_stale(data_t *d, time_t t, time_t now) {
	if (!plan_cmds.fetched) return 1;
	if (now - plan_cmds.fetched >= (plan_cmds.failed ? PLAN_CMDS_RETRY : d->cfg.plan_refresh))
		return 1;
	if (plan_cmds.failed) return 0;
	if (t/PLAN_QUARTER != plan_cmds.fetched_t/PLAN_QUARTER) return 1;
	for (int i = 0; i < plan_cmds.n; i++)
		if (plan_cmds.end[i] > plan_cmds.fetched_t && plan_cmds.end[i] <= t) return 1;
	return 0;
}

/* the command at t, as readcommand.sh: no row: IDLE, more than one
 * row: the rows joined with a comma (which is not a command); with
 * the database unreachable the last rows are used, as long as they
 * cover t; returns -1 if nothing is known, the name in name */
static int plan_command(data_t *d, time_t t, char *name, size_t size) {
	time_t now = monotonic_s();
	int found = 0, cmd;

	// the day planner instead of the table, as long as it has a command
	if (d->cfg.dayplan_mode == PLAN_MODE_ON && (cmd = dayplan_command()) >= 0) {
		snprintf(name, size, "%s", bp_command_name(cmd));
		return cmd;
	}

	if (plan_cmds_stale(d, t, now)) {
		long long from = t;
		plan_cmd_row_t r;
		MYSQL_BIND param[1] = {
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from },
		};
		MYSQL_BIND result[3] = {
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start },
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.end },
			{ .buffer_type = MYSQL_TYPE_STRING, .buffer = r.command,
				.buffer_length = sizeof(r.command), .length = &r.length,
				.is_null = &r.null },
		};
		int old_n = plan_cmds.n;

		plan_cmds.n = 0;
		if (do_mysql_query_rows(d, result, "SELECT commands.command_start, "
					"next_commands.command_start, commands.command "
					"FROM commands AS next_commands JOIN commands "
					"ON next_commands.prev_command_id = commands.command_id "
					"WHERE next_commands.command_start > ? "
					"ORDER BY commands.command_start LIMIT 50",
					param, plan_cmd_row, &r)) {
			if (!plan_cmds.failed) WARNING("battery plan: unable to get the "
					"commands from the database");
			plan_cmds.n = old_n;
			plan_cmds.failed = 1;
		} else plan_cmds.failed = 0;
		plan_cmds.fetched = now;
		plan_cmds.fetched_t = t;
	}

	if (plan_cmds.failed) {
		// only trust old rows that are still running
		int covered = 0;
		for (int i = 0; i < plan_cmds.n; i++)
			if (plan_cmds.start[i] <= t && t < plan_cmds.end[i]) covered = 1;
		if (!covered) {
			snprintf(name, size, "(no database)");
			return -1;
		}
	}

	name[0] = '\0';
	for (int i = 0; i < plan_cmds.n; i++) {
		size_t len = strlen(name);
		if (plan_cmds.start[i] > t || t >= plan_cmds.end[i]) continue;
		snprintf(name + len, size - len, "%s%s", found++ ? "," : "", plan_cmds.command[i]);
	}
	if (!found) snprintf(name, size, "IDLE");

	return bp_command(name);
}

static json_t *age_json(time_t now, time_t when);
static json_t *netwatch_json(data_t *d);
static json_t *pricefetch_json(data_t *d);
static json_t *fetches_json(data_t *d);

static json_t *plan_limit_json(double w) {
	return isfinite(w) ? json_real(round(w)) : json_null();
}

/* the battery plan: the command from the database, the rules of
 * command_from_db and the fuses (batplan.c); on every datagram of the
 * energy meter; dry run: published, not written */
static void plan_manage(data_t *d) {
	static bp_plan_t logged;
	static int logged_valid;
	static time_t published;
	static char published_label[32];
	static bp_mode_t published_mode;
	config_t *c = &d->cfg;
	inverter_t *bat = d->battery;
	bp_params_t p = { .max_power = c->plan_max_power, .limit = c->battery_limit,
		.soc_min = c->plan_soc_min, .vbat_min = c->plan_vbat_min, .bias = c->plan_bias };
	bp_input_t in = { 0 };
	bp_plan_t o;
	double now_d = monotonic_d();
	time_t now = monotonic_s();
	char name[128], reason[512];
	int source, active;

	in.command = plan_command(d, time(NULL), name, sizeof(name));

	double cur[3];
	pthread_mutex_lock(&d->e.mutex);
	source = grid_read(d, now_d, in.grid, cur, in.voltage);
	in.meter_valid = source != GRID_NONE;
	for (int k = 0; k < 3; k++)
		in.allowed[k] = fuse_max_current(&d->fuse[k], c->plan_horizon, c->plan_margin);
	pthread_mutex_unlock(&d->e.mutex);

	// our own estimate of the state of charge decides about the reserve
	static int reserve_low = 1;
	pthread_mutex_lock(&d->solar_mutex);
	in.est_valid = d->soc_est_when && now_d - d->soc_est_when < PLAN_EST_FRESH;
	in.est_soc = d->soc_est;
	pthread_mutex_unlock(&d->solar_mutex);
	if (in.est_valid) {
		if (in.est_soc <= c->soc_reserve) reserve_low = 1;
		else if (in.est_soc >= c->soc_reserve + PLAN_RESERVE_HYST) reserve_low = 0;
	}
	in.est_low = reserve_low;

	int false_stop = 0;
	double trafo_temp = NAN;
	const char *bumpy = NULL;	// a transformer with a bumpy reading
	if (bat->trafo_topic) {
		pthread_mutex_lock(&bat->trafo_mutex);
		false_stop = trafo_any_false_stop(bat);
		// the hottest plausible transformer, for the derating
		if (bat->trafo.init) trafo_temp = bat->trafo.value;
		if (trafo_bumpy(&bat->trafo, now_d, c->plan_bumpy_hold)) bumpy = "master";
		for (int k = 0; k < CLUSTER_SLAVES; k++) {
			if (bat->trafo_slave[k].init && !(bat->trafo_slave[k].value <= trafo_temp))
				trafo_temp = bat->trafo_slave[k].value;
			if (!bumpy && trafo_bumpy(&bat->trafo_slave[k], now_d, c->plan_bumpy_hold))
				bumpy = k ? "slave 2" : "slave 1";
		}
		pthread_mutex_unlock(&bat->trafo_mutex);
	}
	p.max_power = bp_derate(c->plan_max_power, trafo_temp, c->plan_derate_from,
			c->plan_derate_to, c->plan_derate_min);
	// what limits the power (the status page): the last one that lowered it
	const char *limit = p.max_power < c->plan_max_power ? "transformer temperature" : NULL;
	// a bumpy reading: the Sunny Island acts on the raw one, a false high
	// jump at full power stops the cluster; less power until it is calm
	if (bumpy && c->plan_derate_to && p.max_power > c->plan_bumpy_power) {
		p.max_power = c->plan_bumpy_power;
		limit = "bumpy transformer reading";
	} else bumpy = NULL;
	// the day planner: CHARGE or DISCHARGE at a lower power (more efficient)
	double dp_power = NAN, max_power_dp = p.max_power;
	if (c->dayplan_mode == PLAN_MODE_ON && dayplan_command() >= 0) {
		dp_power = dayplan_command_power();
		if (dp_power < p.max_power) {
			p.max_power = dp_power;
			limit = "the day planner (a lower power is more efficient)";
		}
	}

	// below the reserve by the drain: charge a little, at the most
	// efficient power, from reserve - keep_band up to reserve + keep_band
	// (the day planner in control plans the charging itself, at a good
	// moment: then this is not needed)
	int dp_in_control = c->dayplan_mode == PLAN_MODE_ON && dayplan_command() >= 0;
	if (!c->soc_keep || !in.est_valid || dp_in_control) plan_keeping = 0;
	else if (in.est_soc < c->soc_reserve - c->soc_keep_band) plan_keeping = 1;
	else if (in.est_soc >= c->soc_reserve + c->soc_keep_band) plan_keeping = 0;
	in.keep = plan_keeping;
	in.keep_power = fmin(keep_power(c), p.max_power);

	pthread_mutex_lock(&bat->mutex);
	in.battery_valid = bat->data_when && now_d - bat->data_when < PLAN_BATTERY_FRESH;
	in.battery[0] = bat->l1.power;
	in.battery[1] = bat->l2.power;
	in.battery[2] = bat->l3.power;
	in.soc = bat->battery_soc;
	in.vbat = bat->battery_voltage;
	pthread_mutex_unlock(&bat->mutex);

	// the day planner's CHARGE or DISCHARGE, so that it doesn't import and
	// export in one quarter (the meter counts both apart, they cost buy -
	// sell): what the plan expects of the quarter (its net load against
	// the power) decides between at least the power (a bigger load or
	// surplus covered or taken: NOCHRG or NODISC while it is bigger) and at
	// most the power (a smaller one is all: NOCHRG or NODISC); bp_follow
	//
	// pulse: slower than the most efficient power P* of that direction,
	// with nothing for the inverter to follow in the forecast (DISCHARGE
	// without a load, CHARGE without a surplus: dp_dc_out_discharge,
	// dp_dc_in_charge): P* until the energy of the quarter (its power x 15
	// min, the AC power of the battery inverter in that direction) is in
	// or out, then NODISC or NOCHRG for the rest of the quarter (idle, but
	// a surplus or load that comes up is still taken or covered)
	static struct { long long q; int cmd, following; double wh, last; } pulse = { .last = NAN };
	double pulse_w = NAN, pulse_target = NAN, follow_power = NAN, est = NAN;
	int pulse_done = 0, pulse_cmd = in.command;
	bp_follow_t follow = BP_FOLLOW_NONE;
	{
		time_t t = time(NULL);
		long long q = t - t%DAYPLAN_QUARTER;
		double pw = dayplan_pulse_w(c, in.command);
		double net = dayplan_command_net()*4000;	/* W, the forecast */
		int ch = in.command == BP_CHARGE;
		// a new quarter, or the other direction: from 0
		if (q != pulse.q || in.command != pulse.cmd) {
			pulse.q = q;
			pulse.cmd = in.command;
			pulse.following = 0;
			pulse.wh = 0;
			pulse.last = NAN;
		}
		if (in.meter_valid && in.battery_valid)
			est = in.grid[0] + in.grid[1] + in.grid[2] + in.battery[0] + in.battery[1] +
				in.battery[2] + p.bias;
		if (dp_in_control && (in.command == BP_CHARGE || in.command == BP_DISCHARGE) && dp_power > 0) {
			// what the battery follows (the load or the surplus) in
			// the forecast, W; not known: at least the power
			double fw = ch ? -net : net;
			follow = isnan(fw) || fw <= dp_power ? BP_FOLLOW_FLOOR : BP_FOLLOW_CAP;
			follow_power = dp_power;
			if (in.battery_valid && !isnan(pulse.last)) {
				double dt = fmin(now_d - pulse.last, 30);
				double w = in.battery[0] + in.battery[1] + in.battery[2];	/* + delivering */
				if (ch) w = -w;
				if (dt > 0 && w > 0) pulse.wh += w*dt/3600;
			}
			pulse.last = now_d;
			if (pw > dp_power && follow == BP_FOLLOW_FLOOR && !isnan(fw) && fw <= 0) {
				pulse_w = fmin(pw, max_power_dp);
				pulse_target = dp_power*DAYPLAN_QUARTER/3600;
				if (pulse.wh >= pulse_target) {
					pulse_done = 1;
					follow = BP_FOLLOW_NONE;
					in.command = ch ? BP_NODISC : BP_NOCHRG;
				} else {
					p.max_power = follow_power = pulse_w;
					limit = ch ? "the day planner (charging at the most efficient power for part of the quarter)" :
						"the day planner (discharging at the most efficient power for part of the quarter)";
				}
			}
			if (follow != BP_FOLLOW_NONE)
				in.command = bp_follow(in.command, follow, follow_power, est, &pulse.following);
		} else {
			pulse.last = NAN;
			pulse.following = 0;
		}
	}

	// the tally of the quarter (stored by dayplan_manage when it is over)
	if (dp_in_control && (pulse_cmd == BP_CHARGE || pulse_cmd == BP_DISCHARGE) &&
			(follow != BP_FOLLOW_NONE || pulse_done)) {
		time_t t = time(NULL);
		long long q = t - t%DAYPLAN_QUARTER;
		if (dayplan.fol.q != q) {
			dayplan.fol.q = q;
			dayplan.fol.rule = BP_FOLLOW_FLOOR;
			dayplan.fol.follow_s = 0;
			dayplan.fol.pulse_wh = NAN;
			dayplan.fol.last = NAN;
		}
		if (follow != BP_FOLLOW_NONE) dayplan.fol.rule = follow;
		if (!isnan(dayplan.fol.last) && pulse.following) dayplan.fol.follow_s += fmin(now_d - dayplan.fol.last, 30);
		dayplan.fol.last = now_d;
		if (!isnan(pulse_w)) dayplan.fol.pulse_wh = round(10*pulse.wh)/10;
	}

	bp_plan(&in, &p, &o, reason, sizeof(reason));
	if (follow != BP_FOLLOW_NONE) {
		size_t len = strlen(reason);
		int ch = pulse_cmd == BP_CHARGE;
		snprintf(reason + len, sizeof(reason) - len, "; the day planner's %s at %s %.0f W (the plan "
				"expects %s this quarter)%s", bp_command_name(pulse_cmd), bp_follow_name(follow),
				follow_power, follow == BP_FOLLOW_FLOOR ? (ch ? "no export" : "no import") :
				(ch ? "export" : "import"), !pulse.following ? "" : follow == BP_FOLLOW_FLOOR ?
				(ch ? ": taking the bigger surplus" : ": covering the bigger load") :
				(ch ? ": only the smaller surplus" : ": only the smaller load"));
	}
	if (!isnan(pulse_w)) {
		size_t len = strlen(reason);
		int ch = pulse_cmd == BP_CHARGE;
		if (pulse_done) snprintf(reason + len, sizeof(reason) - len, "; the day planner's "
				"%s at %.0f W of this quarter is done (%.0f Wh %s at %.0f W): for the rest "
				"of the quarter %s", bp_command_name(pulse_cmd), dp_power, pulse.wh,
				ch ? "charged" : "discharged", pulse_w, ch ? "only a surplus is taken" :
				"only a load is covered");
		else snprintf(reason + len, sizeof(reason) - len, "; the day planner's %s at %.0f W "
				"as %.0f W for part of the quarter (%.0f of %.0f Wh %s)",
				bp_command_name(pulse_cmd), dp_power, pulse_w, pulse.wh, pulse_target,
				ch ? "in" : "out");
	}
	if (bumpy && (o.effective == BP_CHARGE || o.effective == BP_DISCHARGE)) {
		size_t len = strlen(reason);
		snprintf(reason + len, sizeof(reason) - len, "; the transformer reading of the %s "
				"is bumpy: at most %.0f W", bumpy, p.max_power);
	}
	if (false_stop) {
		size_t len = strlen(reason);
		snprintf(reason + len, sizeof(reason) - len, "; the cluster probably stopped on a "
				"false transformer temperature, it won't do this now");
	}
	if (c->plan_mode == PLAN_MODE_ON && c->battery_control) bc_auto(d, &o);
	pthread_mutex_lock(&d->bc_mutex);
	active = c->plan_mode == PLAN_MODE_ON && d->bc_mode_valid && d->bc_mode == BC_AUTO;
	pthread_mutex_unlock(&d->bc_mutex);

	if (!logged_valid || o.mode != logged.mode || strcmp(o.label, logged.label) ||
			o.fuse != logged.fuse || o.conflict != logged.conflict) {
		char ts[40];
		VERBOSE("battery plan (%s): %s, %s %.0f W: %s", active ? "Automatic" : "not used",
				o.label, bp_mode_name(o.mode), o.setpoint, reason);
		SUBVERBOSE(LOG_BATTERY, "%s plan: %s %s %.0f W", bc_timestamp(ts, sizeof(ts)),
				o.label, bp_mode_name(o.mode), o.setpoint);
		logged = o;
		logged_valid = 1;
	}

	json_t *j = json_pack("{s: s, s: s, s: o, s: s, s: f, s: s, s: s, s: b, s: b, "
			"s: o, s: o, s: s, s: b, s: s, s: b, s: o, s: f, s: b, s: b, s: f, s: b, s: f, s: o, s: o, s: o, s: f, "
			"s: f, s: f}",
			"mode", c->plan_mode == PLAN_MODE_DRY_RUN ? "dry_run" : active ? "active" : "standby",
			"command", name,
			"command_valid", in.command >= 0 ? json_true() : json_false(),
			"plan", bp_mode_name(o.mode),
			"setpoint", round(o.setpoint),
			"effective", bp_command_name(o.effective),
			"label", o.label,
			"fuse", o.fuse,
			"conflict", o.conflict,
			"lo", plan_limit_json(o.lo),
			"hi", plan_limit_json(o.hi),
			"reason", reason,
			"meter_valid", in.meter_valid,
			"grid_source", grid_source_names[source],
			"battery_valid", in.battery_valid,
			"est_soc", in.est_valid ? json_real(round(100*in.est_soc)/100) : json_null(),
			"reserve", c->soc_reserve,
			"at_reserve", in.est_valid && in.est_low,
			"keeping", o.keep,
			"keep_power", in.keep_power,
			"trafo_false_stop", false_stop,
			"max_power", p.max_power,
			"trafo_temp", isnan(trafo_temp) ? json_null() : json_real(round(10*trafo_temp)/10),
			"trafo_bumpy", bumpy ? json_string(bumpy) : json_null(),
			"max_power_by", limit ? json_string(limit) : json_null(),
			"max_power_full", c->plan_max_power,
			"soc", in.soc,
			"vbat", in.vbat);
	if (c->dayplan_mode != PLAN_MODE_OFF) {
		int cmd = dayplan_command();
		json_object_set_new(j, "dayplan", cmd >= 0 ? json_string(bp_command_name(cmd)) : json_null());
		json_object_set_new(j, "dayplan_power", isnan(dp_power) ? json_null() : json_real(dp_power));
		// follow: at least or at most the planner's power (bp_follow)
		json_object_set_new(j, "follow", follow == BP_FOLLOW_NONE ? json_null() : json_pack("{s: s, s: f, s: b}",
				"rule", follow == BP_FOLLOW_FLOOR ? "floor" : "cap", "power", follow_power,
				"following", pulse.following));
		// pulse: charging at the most efficient power for part of the quarter
		json_object_set_new(j, "pulse", isnan(pulse_w) ? json_null() : json_pack("{s: s, s: f, s: f, s: f, s: b}",
				"command", bp_command_name(pulse_cmd), "power", pulse_w, "wh", round(pulse.wh),
				"target_wh", round(pulse_target), "done", pulse_done));
		json_object_set_new(j, "command_source", c->dayplan_mode == PLAN_MODE_ON && cmd >= 0 ?
				json_string("day_planner") : json_string("commands"));
	}
	char *text = json_dumps(j, JSON_COMPACT|JSON_REAL_PRECISION(10));
	json_decref(j);
	if (!text) return;

	if (now - published >= PLAN_PUBLISH || o.mode != published_mode ||
			strcmp(o.label, published_label)) {
		mq_publishf(d->m, "domoctopus/battery/plan", "%s", text);
		published = now;
		published_mode = o.mode;
		snprintf(published_label, sizeof(published_label), "%s", o.label);
	}
	pthread_mutex_lock(&d->solar_mutex);
	free(d->plan_json);
	d->plan_json = text;
	snprintf(d->plan_command, sizeof(d->plan_command), "%s", bp_command_name(o.effective));
	d->plan_setpoint = o.setpoint;
	pthread_mutex_unlock(&d->solar_mutex);
}

/* what charging the battery costs, on every round of mangrid (about once
 * a second): the price of the quarter, buy for what is imported, sell for
 * what would otherwise have been exported (the cost of the grid with the
 * battery charging minus the cost without it); what is delivered (AC) is
 * counted too; only real charging counts (AC in and DC into the battery),
 * not the consumption of the inverters at rest */
static void soc_account(data_t *d) {
	static double last;
	static long long buy = -1, sell;
	static int warned;
	double now = monotonic_d(), dt = last ? now - last : 0, p_ac, i_dc, g[3], cur[3], volt[3];
	long long b, s;
	int fresh, source;
	inverter_t *bat = d->battery;

	last = now;
	if (dt > 10) dt = 10;	/* a gap: not longer than this */
	pthread_mutex_lock(&bat->mutex);
	fresh = bat->data_when && now - bat->data_when < SOC_BATTERY_FRESH;
	p_ac = bat->total_power;	/* + delivering */
	i_dc = bat->battery_current;	/* + discharging */
	pthread_mutex_unlock(&bat->mutex);
	if (!fresh || dt <= 0) return;

	pthread_mutex_lock(&d->e.mutex);
	source = grid_read(d, now, g, cur, volt);
	pthread_mutex_unlock(&d->e.mutex);
	if (!solar_price(d, time(NULL), &b, &s)) {
		buy = b;
		sell = s;
	}

	pthread_mutex_lock(&d->solar_mutex);
	if (p_ac > 0) d->soc_delivered += p_ac*dt/3.6e6;
	else if (p_ac < 0 && i_dc < 0) {
		double c = -p_ac, kwh = c*dt/3.6e6;
		d->soc_charged += kwh;
		if (buy < 0) {
			d->soc_unpriced += kwh;
			if (!warned) WARNING("battery soc: charging without a known price, "
					"not in the cost price");
			warned = 1;
		} else {
			double grid = g[0] + g[1] + g[2], with, without;
			if (source == GRID_NONE) grid = c;	/* unknown: as if all imported */
			with = grid > 0 ? grid*buy : grid*sell;
			without = grid - c > 0 ? (grid - c)*buy : (grid - c)*sell;
			d->soc_paid += (with - without)*dt/3.6e6/100000.0; /* millicent -> EUR */
			warned = 0;
		}
	}
	pthread_mutex_unlock(&d->solar_mutex);
}

void mangrid_manage(data_t *d, int reason) {
	//time_t now = time(NULL);
	double sb40_power = 0; // all mangrid solar inverters together
	double si60_power = 0; // the mangrid battery inverter
	double grid_power;
	double solar_phase[3] = { 0, 0, 0 }, battery_phase[3] = { 0, 0, 0 };

	for (int i = 0; i < d->no_solar; i++) {
		pthread_mutex_lock(&d->solar[i]->mutex);
		sb40_power += add_per_phase(solar_phase, d->solar[i]);
		pthread_mutex_unlock(&d->solar[i]->mutex);
	}

	if (d->battery) {
		pthread_mutex_lock(&d->battery->mutex);
		si60_power = add_per_phase(battery_phase, d->battery);
		pthread_mutex_unlock(&d->battery->mutex);
	}

	pthread_mutex_lock(&d->e.mutex);
	grid_power = d->e.sum_pef.active_power_in.number - d->e.sum_pef.active_power_out.number;
	{	// without the energy meter: P1
		double g[3], cur[3], volt[3];
		if (grid_read(d, monotonic_d(), g, cur, volt) == GRID_P1) grid_power = g[0] + g[1] + g[2];
	}
	pthread_mutex_unlock(&d->e.mutex);

	if (reason & 0x7e) SUBVERBOSE(LOG_MANGRID, "%d solar=%5.0lf si=%5.0lf grid=%5.0lf home=%5.0lf", reason, sb40_power, si60_power, grid_power, grid_power + si60_power + sb40_power);

	pthread_mutex_lock(&d->solar_mutex);
	d->mg_loads = grid_power + si60_power + sb40_power;
	d->mg_solar = sb40_power;
	d->mg_battery = si60_power;
	d->mg_grid = grid_power;
	for (int k = 0; k < 3; k++) {
		d->mg_solar_phase[k] = solar_phase[k];
		d->mg_battery_phase[k] = battery_phase[k];
	}
	d->mg_when = monotonic_s();
	pthread_mutex_unlock(&d->solar_mutex);

	if (d->battery) grid_update(d);
	if (d->cfg.solar_mode != SOLAR_MODE_OFF && (reason & MANGRID_EMETER)) solar_manage(d);
	// on new grid data (about every second), and on the interval when
	// there is none (then the plan says IDLE)
	// the day planner first: it decides the command of a new quarter
	if (d->cfg.dayplan_mode != PLAN_MODE_OFF && d->battery &&
			(reason & (MANGRID_EMETER|MANGRID_INTERVAL) || !reason)) {
		dayplan_manage(d);
		if (d->cfg.dayplan_heat_pump && d->cfg.no_aircos) airco_manage(d);
	}
	if (d->cfg.plan_mode != PLAN_MODE_OFF && d->battery &&
			(reason & (MANGRID_EMETER|MANGRID_INTERVAL) || !reason)) plan_manage(d);
	if (d->cfg.soc_mode != SOC_MODE_OFF && d->battery) soc_account(d);
	if (d->cfg.battery_control && d->battery) bc_keepalive(d);

	// the power summary as before: on the interval and on overcurrent,
	// not on every datagram of the energy meter
	if (reason && !(reason & ~MANGRID_EMETER)) return;

	mq_publishj(d->m, "domoctopus/mangrid/power", "{ s: f, s: f, s: f, s: f, "
			"s: [f, f, f], s: [f, f, f] }",
			"loads_from_hub", grid_power + si60_power + sb40_power,
			"solar_to_hub", sb40_power,
			"battery_to_hub", si60_power,
			"grid_to_hub", grid_power,
			// per phase L1, L2, L3
			"solar_per_phase", solar_phase[0], solar_phase[1], solar_phase[2],
			"battery_per_phase", battery_phase[0], battery_phase[1], battery_phase[2]);

	//VERBOSE("now=%lu", now);
	/*
	MYSQL_RES *res = do_mysql_query(d, "SELECT * FROM btw");
	if (!res) WARNING("no result from query");
	if (res) {
		SUBVERBOSE(LOG_MANGRID, "fields %u", mysql_num_fields(res));
		SUBVERBOSE(LOG_MANGRID, "rows %llu", mysql_num_rows(res));
		MYSQL_FIELD *fields = mysql_fetch_fields(res);
		for (int i = 0; i < mysql_num_fields(res); i++) {
			SUBVERBOSE(LOG_MANGRID, "name=%s", fields[i].name);
		}
		MYSQL_ROW row;
		while ((row = mysql_fetch_row(res))) {
			for (int i = 0; i < mysql_num_fields(res); i++) {
                        	SUBVERBOSE(LOG_MANGRID, "%s", row[i]);
			}
		}

	}

	mysql_free_result(res);
	*/
}

void mangrid_loop(data_t *d) {
	mangrid_t *g = &d->g;
	struct timeval now;
        struct timespec timeout;

	pthread_mutex_lock(&g->mutex);

	goto start;

	while (keep_running) {
		//VERBOSE("re entering mangrid loop");
		//while (g->triggered) {
		//	pthread_mutex_unlock(&m->mutex);
		//	VERBOSE("do request: %s", c->query);
		//	requests++;
		//	c->res = NULL;
		//	pthread_mutex_lock(&m->mutex);
		//	m->first = c->next;
		//	c->callback(c);
		//}
		//m->last = &m->first;
		int reason = g->reason;
		g->reason = 0;
		pthread_mutex_unlock(&g->mutex);

		mangrid_manage(d, reason);

//		uint32_t solar_power;
//		if (mb_read_uint32(g->mb_front, &solar_power, 30777)) return;
//		VERBOSE("solar power %d W", solar_power);

//		VERBOSE("relocking mutex");
		pthread_mutex_lock(&g->mutex);
//		VERBOSE("locked!");
		if (g->reason) continue;
start:
		if (gettimeofday(&now, NULL)) WARNING("gettimeofday: %s", strerror(errno));
      		timeout.tv_sec = now.tv_sec + 10;
              	timeout.tv_nsec = now.tv_usec*1000;
//		VERBOSE("now     %ld.%06ld000", now.tv_sec, now.tv_usec);
//		VERBOSE("timeout %ld.%09ld", timeout.tv_sec, timeout.tv_nsec);
//		VERBOSE("waiting with timeout");

		//pthread_cond_wait(&g->cond, &g->mutex);

		// timeout or signal, both are fine: we recheck everything
		pthread_cond_timedwait(&g->cond, &g->mutex, &timeout);
		//VERBOSE("OK!");

	}
	pthread_mutex_unlock(&g->mutex);
	VERBOSE("exiting mangrid loop");
}

/* the mangrid thread used to open its own modbus TCP connections to the
 * si60 and sb40 here, only to read the serial numbers; the inverters
 * are now reached through the persistent connections of the modbus_io
 * threads (one per inverter, see below) and mangrid doesn't depend on
 * modbus being available anymore */
/* ---- the state of charge of the battery (batsoc.c) ----------------
 *
 * What batstat_program.php did, in its own thread: every interval s the
 * rows of batstats after the last one seen (batstate ts) go through the
 * estimator, state and constants are kept in batstate and batconsts (the
 * same tables and names as batsoc.php), the values go to Home Assistant
 * (batsoc_mqtt.php). With "log" the row is added first, as command_from_db
 * did. */
#define SOC_BATCH		5000	/* rows per query */
#define SOC_TEMP_AGE		300	/* s, rows this recent get the temperature of now */

typedef struct soc_kv_s {
	char name[40];
	unsigned long length;
	double value;
	my_bool null[2];
	void *target;			/* bs_consts_t or bs_state_t */
	int consts;
} soc_kv_t;

static void soc_kv_row(void *priv) {
	soc_kv_t *r = priv;
	size_t len = r->length < sizeof(r->name) ? r->length : sizeof(r->name) - 1;

	if (r->null[0] || r->null[1]) return;
	r->name[len] = '\0';
	if (r->consts) bs_consts_set(r->target, r->name, r->value);
	else bs_state_set(r->target, r->name, r->value);
}

/* the stored values override the defaults, as in batsoc_replay() */
static int soc_load(data_t *d, const char *query, void *target, int consts) {
	soc_kv_t r = { .target = target, .consts = consts };
	MYSQL_BIND result[2] = {
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = r.name, .buffer_length = sizeof(r.name),
			.length = &r.length, .is_null = &r.null[0] },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.value, .is_null = &r.null[1] },
	};

	MYSQL_BIND none[1] = { { .buffer_type = MYSQL_TYPE_LONG } };	// no parameters

	return do_mysql_query_rows(d, result, query, none, soc_kv_row, &r);
}

typedef struct soc_save_s {
	int n;
	char names[96][16];
	double values[96];
} soc_save_t;

static void soc_save_add(const char *name, double value, void *priv) {
	soc_save_t *s = priv;
	if (s->n == 96) return;
	snprintf(s->names[s->n], sizeof(s->names[s->n]), "%s", name);
	s->values[s->n++] = value;
}

/* REPLACE INTO table (prefix_name, prefix_value) VALUES (?,?),... */
static int soc_save(data_t *d, const char *table, const char *prefix, soc_save_t *s) {
	char query[2048];
	MYSQL_BIND param[2*96];
	unsigned long len[96];
	int n;

	n = snprintf(query, sizeof(query), "REPLACE INTO %s (%s_name, %s_value) VALUES ",
			table, prefix, prefix);
	for (int k = 0; k < s->n && n < (int)sizeof(query); k++)
		n += snprintf(query + n, sizeof(query) - n, "%s(?,?)", k ? "," : "");
	if (n >= (int)sizeof(query)) return -1;
	memset(param, 0, sizeof(param));
	for (int k = 0; k < s->n; k++) {
		len[k] = strlen(s->names[k]);
		param[2*k] = (MYSQL_BIND){ .buffer_type = MYSQL_TYPE_STRING, .buffer = s->names[k],
			.buffer_length = len[k], .length = &len[k] };
		param[2*k + 1] = (MYSQL_BIND){ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &s->values[k] };
	}
	return do_mysql_query(d, NULL, query, param) < 0 ? -1 : 0;
}

typedef struct soc_rows_s {
	bs_state_t *st;
	bs_consts_t *c;
	double kelvin;			/* the battery temperature now, 0: unknown */
	time_t now;
	double v[5];
	my_bool null[5];
	int n, flags;
	bs_output_t out;
} soc_rows_t;

static void soc_row(void *priv) {
	soc_rows_t *r = priv;
	bs_row_t row = { .ts = r->v[0], .v = r->v[1], .i = r->v[2], .ahin = r->v[3], .ahout = r->v[4] };

	// batstats has no temperature: the one of now, for the rows of now
	if (fabs(row.ts - r->now) < SOC_TEMP_AGE) row.kelvin = r->kelvin;

	r->n++;
	for (int k = 0; k < 5; k++) if (r->null[k]) return;
	bs_step(r->st, r->c, &row, &r->out);
	r->flags |= r->out.flags;
}

/* the row command_from_db added to batstats; 0: added, 1: no fresh data
 * of the battery inverter, -1: database */
static int soc_log_row(data_t *d) {
	inverter_t *b = d->battery;
	long long ts = time(NULL), parameter;
	int operstat, fresh;
	double v, i, ahin, ahout;
	char command[16];
	unsigned long command_len;

	pthread_mutex_lock(&b->mutex);
	fresh = b->data_when && monotonic_d() - b->data_when < SOC_BATTERY_FRESH;
	operstat = b->operation_opstt;
	v = b->battery_voltage;
	i = b->battery_current;
	ahin = b->battery_chrg_in;
	ahout = b->battery_chrg_out;
	pthread_mutex_unlock(&b->mutex);
	if (!fresh) return 1;

	pthread_mutex_lock(&d->solar_mutex);
	snprintf(command, sizeof(command), "%s", d->plan_command[0] ? d->plan_command : "IDLE");
	parameter = d->plan_command[0] ? llround(d->plan_setpoint) : 0;
	pthread_mutex_unlock(&d->solar_mutex);
	command_len = strlen(command);

	MYSQL_BIND param[8] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &ts },
		{ .buffer_type = MYSQL_TYPE_LONG, .buffer = &operstat },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &v },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &i },
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = command, .buffer_length = command_len,
			.length = &command_len },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &parameter },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &ahin },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &ahout },
	};
	return do_mysql_query(d, NULL, "INSERT INTO batstats ( batstat_timestamp, batstat_operstat, "
			"batstat_voltage, batstat_current, batstat_command, batstat_parameter, "
			"batstat_ahin, batstat_ahout ) VALUES ( ?, ?, ?, ?, ?, ?, ?, ? )", param) < 0 ? -1 : 0;
}

static json_t *soc_time_json(double t) {
	char buf[32];
	time_t tt = t;
	struct tm tm;

	if (t <= 0) return json_null();
	gmtime_r(&tt, &tm);
	strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
	return json_string(buf);
}

/* the sensors: key in the state message, name, unit, device class, state
 * class, display precision (-1: none), icon, diagnostic (as batsoc_mqtt.php) */
static const struct {
	const char *key, *name, *unit, *class, *sc;
	int prec;
	const char *icon;
	int diag;
} soc_sensors[] = {
	{ "soc", "State of charge", "%", "battery", "measurement", 1, NULL, 0 },
	{ "soc_sd", "State of charge uncertainty", "%", NULL, "measurement", 1, "mdi:plus-minus-variant", 0 },
	{ "kwh_left", "Stored energy", "kWh", "energy_storage", "measurement", 2, NULL, 0 },
	{ "kwh_to_full", "Energy to full", "kWh", "energy_storage", "measurement", 2, NULL, 0 },
	{ "ah_left", "Stored charge", "Ah", NULL, "measurement", 0, "mdi:battery-charging", 0 },
	{ "voltage", "Voltage", "V", "voltage", "measurement", 2, NULL, 0 },
	{ "current", "Current", "A", "current", "measurement", 1, NULL, 0 },
	{ "power", "Power", "W", "power", "measurement", 0, NULL, 0 },
	{ "last_full", "Last full charge", NULL, "timestamp", NULL, -1, "mdi:battery-check", 0 },
	{ "cap_kwh", "Usable capacity", "kWh", "energy_storage", "measurement", 1, NULL, 1 },
	{ "cap_ah", "Usable capacity (Ah)", "Ah", NULL, "measurement", 0, "mdi:battery-high", 1 },
	{ "soh", "State of health", "%", NULL, "measurement", 1, "mdi:heart-pulse", 1 },
	{ "r0", "Internal resistance", "m\u03a9", NULL, "measurement", 3, "mdi:omega", 1 },
	{ "eta_chg", "Charge counter factor", NULL, NULL, "measurement", 4, "mdi:counter", 1 },
	{ "i_drain", "Standing drain", "A", "current", "measurement", 2, NULL, 1 },
	{ "hysteresis", "Hysteresis state", NULL, NULL, "measurement", 2, "mdi:swap-vertical", 1 },
	{ "polarisation", "Polarisation voltage", "V", "voltage", "measurement", 3, NULL, 1 },
	{ "rest_min", "Resting for", "min", "duration", "measurement", 0, NULL, 1 },
	{ "n_learn", "Calibrations", NULL, NULL, "total_increasing", -1, "mdi:tune", 1 },
	{ "updated", "Last data", NULL, "timestamp", NULL, -1, NULL, 1 },
	{ "kwh_extractable", "Extractable energy above the reserve (worst case)", "kWh", "energy_storage", "measurement", 1,
		NULL, 0 },
	{ "cost_price", "Cost price of the stored energy", "EUR/kWh", NULL, "measurement", 3, "mdi:cash", 0 },
	{ "cost_value", "Value of the stored energy", "EUR", "monetary", "total", 2, NULL, 0 },
	{ "extract_hours", "Extractable for (worst case)", "h", "duration", "measurement", 1, NULL, 1 },
};

/* Home Assistant discovery, the same unique_ids as batsoc_mqtt.php (the
 * entities stay), availability now from domoctopus itself */
static void on_soc_init(data_t *d, void *priv) {
	config_t *c = &d->cfg;
	char topic[256], uid[128], eid[160], state[192], tmpl[96];
	json_t *device = json_pack("{s: [s], s: s, s: s, s: s}", "identifiers", c->soc_node,
			"name", c->soc_device_name, "manufacturer", "domoctopus (batsoc)",
			"model", "LiFePO4 16s state of charge estimator");

	if (!device) return;
	snprintf(state, sizeof(state), "%s/state", c->soc_base);
	for (size_t k = 0; k < sizeof(soc_sensors)/sizeof(soc_sensors[0]); k++) {
		json_t *conf;

		snprintf(uid, sizeof(uid), "%s_%s", c->soc_node, soc_sensors[k].key);
		snprintf(eid, sizeof(eid), "sensor.%s_%s", c->soc_node, soc_sensors[k].key);
		snprintf(tmpl, sizeof(tmpl), "{{ value_json.%s }}", soc_sensors[k].key);
		conf = json_pack("{s: s, s: s, s: s, s: s, s: s, s: s, s: i, s: O}",
				"name", soc_sensors[k].name, "unique_id", uid, "default_entity_id", eid,
				"state_topic", state, "value_template", tmpl,
				"availability_topic", "domoctopus/status",
				"expire_after", c->soc_expire, "device", device);
		if (!conf) continue;
		if (soc_sensors[k].unit) json_object_set_new(conf, "unit_of_measurement",
				json_string(soc_sensors[k].unit));
		if (soc_sensors[k].class) json_object_set_new(conf, "device_class",
				json_string(soc_sensors[k].class));
		if (soc_sensors[k].sc) json_object_set_new(conf, "state_class",
				json_string(soc_sensors[k].sc));
		if (soc_sensors[k].prec >= 0) json_object_set_new(conf, "suggested_display_precision",
				json_integer(soc_sensors[k].prec));
		if (soc_sensors[k].icon) json_object_set_new(conf, "icon", json_string(soc_sensors[k].icon));
		if (soc_sensors[k].diag) json_object_set_new(conf, "entity_category", json_string("diagnostic"));
		snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/%s/config", c->soc_node,
				soc_sensors[k].key);
		mq_publishj(d->m, topic, "o", conf);
	}
	json_decref(device);
}

/* our own retained state comes back: nothing to do */
static void on_soc_state(data_t *d, const struct mosquitto_message *msg, void *priv) {
}

static json_t *soc_values_json(const bs_values_t *v) {
	return json_pack("{s: f, s: f, s: f, s: f, s: f, s: f, s: f, s: f, s: o, s: f, s: f, s: f, "
			"s: f, s: f, s: f, s: f, s: f, s: f, s: I, s: o}",
			"soc", v->soc, "soc_sd", v->soc_sd, "kwh_left", v->kwh_left,
			"kwh_to_full", v->kwh_to_full, "ah_left", v->ah_left, "voltage", v->voltage,
			"current", v->current, "power", v->power, "last_full", soc_time_json(v->last_full),
			"cap_kwh", v->cap_kwh, "cap_ah", v->cap_ah, "soh", v->soh, "r0", v->r0,
			"eta_chg", v->eta_chg, "i_drain", v->i_drain, "hysteresis", v->hysteresis,
			"polarisation", v->polarisation, "rest_min", v->rest_min,
			"n_learn", (json_int_t)v->n_learn, "updated", soc_time_json(v->updated));
}

/* one round: add a row (log), feed the new rows, store, publish */
static void soc_tick(data_t *d) {
	config_t *c = &d->cfg;
	static bs_consts_t consts;
	static bs_state_t st;
	static int warned_log, warned_db;
	soc_rows_t r = { .st = &st, .c = &consts };
	MYSQL_BIND result[5];
	double from;
	MYSQL_BIND param[1] = { { .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &from } };
	soc_save_t save;
	bs_values_t v;
	int total = 0, ret;
	char flags[96], topic[256];

	if (c->soc_mode == SOC_MODE_LOG) {
		ret = soc_log_row(d);
		if (ret == 1 && !warned_log) WARNING("battery soc: no fresh data of the battery "
				"inverter, no row for batstats");
		warned_log = ret == 1;
	}

	// as batsoc_replay(): stored values override the defaults, read every
	// time, so the PHP version can share the tables
	bs_consts_default(&consts);
	bs_state_new(&st);
	if (soc_load(d, "SELECT batconst_name, batconst_value FROM batconsts", &consts, 1) ||
			soc_load(d, "SELECT batstate_name, batstate_value FROM batstate", &st, 0)) {
		if (!warned_db) WARNING("battery soc: unable to read batconsts/batstate");
		warned_db = 1;
		return;
	}
	consts.t_coef = c->soc_t_coef;	// the configuration decides
	r.now = time(NULL);
	if (d->battery) {
		inverter_t *b = d->battery;
		pthread_mutex_lock(&b->mutex);
		if (b->data_when && monotonic_d() - b->data_when < SOC_BATTERY_FRESH &&
				b->battery_temp > -40 && b->battery_temp < 80 && b->battery_temp != 0)
			r.kelvin = b->battery_temp + 273.15;	// 0.0: a glitch of the logger
		pthread_mutex_unlock(&b->mutex);
	}

	for (int k = 0; k < 5; k++) result[k] = (MYSQL_BIND){ .buffer_type = MYSQL_TYPE_DOUBLE,
		.buffer = &r.v[k], .is_null = &r.null[k] };
	do {
		r.n = 0;
		from = st.ts;
		if (do_mysql_query_rows(d, result, "SELECT batstat_timestamp, batstat_voltage, "
					"batstat_current, batstat_ahin, batstat_ahout FROM batstats "
					"WHERE batstat_timestamp > ? ORDER BY batstat_id LIMIT 5000",
					param, soc_row, &r)) {
			if (!warned_db) WARNING("battery soc: unable to read batstats");
			warned_db = 1;
			break;
		}
		total += r.n;
	} while (r.n == SOC_BATCH && st.ts > from && keep_running);

	if (total) {
		save.n = 0;
		bs_consts_foreach(&consts, soc_save_add, &save);
		if (soc_save(d, "batconsts", "batconst", &save)) {
			if (!warned_db) WARNING("battery soc: unable to store batconsts");
			warned_db = 1;
			return;
		}
		bs_flags(r.flags, flags, sizeof(flags));
		SUBVERBOSE(LOG_BATTERY, "soc: %d rows, %.2f %% (sd %.2f %%), %.1f Ah%s%s", total,
				r.out.soc, r.out.soc_sd, r.out.ah, flags[0] ? ", " : "", flags);
		if (r.flags & (BS_FULL|BS_LEARN|BS_COUNTER))
			VERBOSE("battery soc: %s, %.2f %%, capacity %.1f Ah", flags, r.out.soc, r.out.cap_ah);
	}

	// the extractable energy and its cost price, also without new rows
	if (!st.init) return;
	pthread_mutex_lock(&d->solar_mutex);
	d->soc_est = 100*st.soc;
	d->soc_est_sd = 100*sqrt(st.var);
	d->soc_est_when = monotonic_d();
	d->soc_e_kwh = fmax(0, bs_energy_kwh(&consts, c->soc_reserve/100, st.soc));
	d->soc_emax_kwh = bs_energy_kwh(&consts, c->soc_reserve/100, 1);
	d->soc_drain_w = consts.i_drain*(st.v > 0 ? st.v : 3.25*consts.ncells);
	d->soc_drain_ok = st.n_learn > 0;
	pthread_mutex_unlock(&d->solar_mutex);
	bs_extract_params_t xp = { .power = c->soc_worst_power, .soc_floor = c->soc_reserve/100,
		.v_min = c->soc_vbat_cutoff, .i_max = c->soc_i_max, .units = c->soc_inverters,
		.loss = { c->soc_loss[0], c->soc_loss[1], c->soc_loss[2] }, .step = 30 };
	bs_extract_t x;
	double paid, delivered, charged, unpriced, price;
	bs_extractable(&st, &consts, &xp, &x);
	pthread_mutex_lock(&d->solar_mutex);
	paid = d->soc_paid; delivered = d->soc_delivered;
	charged = d->soc_charged; unpriced = d->soc_unpriced;
	d->soc_paid = d->soc_delivered = d->soc_charged = d->soc_unpriced = 0;
	pthread_mutex_unlock(&d->solar_mutex);
	price = bs_cost(&st, x.kwh_ac, paid, delivered, c->soc_initial_price);
	SUBVERBOSE(LOG_BATTERY, "soc: extractable %.2f kWh (%s), charged %.3f kWh for %.4f EUR%s, "
			"delivered %.3f kWh, cost price %.4f EUR/kWh", x.kwh_ac,
			x.limit == BS_LIMIT_VOLTAGE ? "voltage" : x.limit == BS_LIMIT_RESERVE ? "reserve" : "none",
			charged, paid, unpriced > 0 ? " (some without a price)" : "", delivered, price);
	// the state with the cost, every round
	save.n = 0;
	bs_state_foreach(&st, soc_save_add, &save);
	if (soc_save(d, "batstate", "batstate", &save)) {
		if (!warned_db) WARNING("battery soc: unable to store batstate");
		warned_db = 1;
		// what was taken is lost for the cost price; better than counting it twice
	} else warned_db = 0;

	// batsoc_mqtt_publish(): the state, also without new rows
	bs_values(&st, &consts, c->soc_nominal_ah, &v);
	json_t *j = soc_values_json(&v);
	if (!j) return;
	json_object_set_new(j, "kwh_extractable", json_real(round(1000*x.kwh_ac)/1000));
	json_object_set_new(j, "extract_hours", json_real(round(100*x.hours)/100));
	json_object_set_new(j, "reserve", json_real(c->soc_reserve));
	json_object_set_new(j, "extract_limit", json_string(x.limit == BS_LIMIT_VOLTAGE ? "voltage" :
				x.limit == BS_LIMIT_RESERVE ? "reserve" : "none"));
	json_object_set_new(j, "cost_price", isnan(price) ? json_null() :
			json_real(round(10000*price)/10000));
	json_object_set_new(j, "cost_value", json_real(round(100*st.cost_value)/100));
	char *text = json_dumps(j, JSON_COMPACT|JSON_REAL_PRECISION(12));
	snprintf(topic, sizeof(topic), "%s/state", c->soc_base);
	mq_publishj(d->m, topic, "o", j);
	pthread_mutex_lock(&d->solar_mutex);
	free(d->soc_json);
	d->soc_json = text;
	d->soc_cost_price = price;
	pthread_mutex_unlock(&d->solar_mutex);
}

void *soc_thread(void *priv) {
	data_t *d = priv;

	verbose_set_thread_name("batsoc");
	while (keep_running) {
		soc_tick(d);
		if (interruptible_sleep(1000*d->cfg.soc_interval)) break;
	}
	return NULL;
}

/* the solar accounting: solar_account after netload, quarter by quarter
 * from the last one accounted (the first time: all of netload, the
 * replay), in its own thread so the battery control never waits for it
 * (SOLAR_ACCOUNTING.md) */
#define SA_CHUNK	2000	/* quarters per query (the LIMIT below) */
#define SA_INTERVAL	300	/* s between the looks for new quarters */

typedef struct sa_rows_s {
	long long start;
	double v[6];		/* pv, grid_in, grid_out, bat_in, bat_out, stored */
	my_bool null[6];
	long long *starts;
	sa_quarter_t *q;
	int n, max;
} sa_rows_t;

static void sa_row(void *priv) {
	sa_rows_t *r = priv;

	if (r->n >= r->max) return;
	r->starts[r->n] = r->start;
	r->q[r->n] = (sa_quarter_t){
		.pv = r->null[0] ? 0 : r->v[0], .grid_in = r->null[1] ? 0 : r->v[1],
		.grid_out = r->null[2] ? 0 : r->v[2], .bat_in = r->null[3] ? 0 : r->v[3],
		.bat_out = r->null[4] ? 0 : r->v[4], .stored = r->null[5] ? NAN : r->v[5] };
	r->n++;
}

static void sa_warn(data_t *d, const char *what) {
	pthread_mutex_lock(&d->solar_mutex);
	int warned = d->sa_warned;
	d->sa_warned = 1;
	pthread_mutex_unlock(&d->solar_mutex);
	if (!warned) WARNING("solar accounting: unable to %s (solar_account, see dayplan.sql)", what);
}

/* one chunk: the number of quarters accounted, -1 on trouble */
static int sa_catch_up(data_t *d) {
	long long last = 0;
	double pool[2] = { 0, 0 };
	my_bool pool_null[2] = { 1, 1 }, last_null = 1;
	MYSQL_BIND res_last[3] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &last, .is_null = &last_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &pool[0], .is_null = &pool_null[0] },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &pool[1], .is_null = &pool_null[1] },
	};
	sa_rows_t r = { .max = SA_CHUNK };
	sa_pool_t p = { 0 };
	int n;

	if (do_mysql_query(d, res_last, "SELECT sa_start, sa_pool_solar, sa_pool_grid "
				"FROM solar_account ORDER BY sa_start DESC LIMIT 1", NULL) < 0) {
		sa_warn(d, "read");
		return -1;
	}
	if (last_null) last = 0;
	else if (!pool_null[0] && !pool_null[1]) p = (sa_pool_t){ .solar = pool[0], .grid = pool[1], .known = 1 };

	r.starts = malloc(SA_CHUNK*sizeof(*r.starts));
	r.q = malloc(SA_CHUNK*sizeof(*r.q));
	if (!r.starts || !r.q) {
		free(r.starts);
		free(r.q);
		return -1;
	}
	MYSQL_BIND param[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &last } };
	MYSQL_BIND result[7] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start } };
	for (int k = 0; k < 6; k++) result[1 + k] = (MYSQL_BIND){ .buffer_type = MYSQL_TYPE_DOUBLE,
		.buffer = &r.v[k], .is_null = &r.null[k] };
	if (do_mysql_query_rows(d, result, "SELECT netload_start, netload_pv, netload_grid_in, "
				"netload_grid_out, netload_bat_in, netload_bat_out, netload_stored "
				"FROM netload WHERE netload_start > ? AND netload_grid_in IS NOT NULL "
				"ORDER BY netload_start LIMIT 2000", param, sa_row, &r)) {
		free(r.starts);
		free(r.q);
		sa_warn(d, "read netload");
		return -1;
	}
	for (n = 0; n < r.n && keep_running; n++) {
		sa_flows_t f;
		long long start = r.starts[n];
		double ps, pg;
		my_bool pn;

		sa_step(&p, &r.q[n], &f);
		ps = p.solar;
		pg = p.grid;
		pn = !p.known;
		MYSQL_BIND ins[15] = {
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &start },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &f.usage },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &f.pv_house },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &f.pv_bat },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &f.pv_grid },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &f.grid_house },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &f.grid_bat },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &f.bat_house_solar },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &f.bat_house_grid },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &f.bat_grid_solar },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &f.bat_grid_grid },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &f.loss_solar },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &f.loss_grid },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &ps, .is_null = &pn },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &pg, .is_null = &pn },
		};
		if (do_mysql_query(d, NULL, "INSERT INTO solar_account ( sa_start, sa_usage, "
					"sa_pv_house, sa_pv_bat, sa_pv_grid, sa_grid_house, sa_grid_bat, "
					"sa_bat_house_solar, sa_bat_house_grid, sa_bat_grid_solar, "
					"sa_bat_grid_grid, sa_loss_solar, sa_loss_grid, sa_pool_solar, "
					"sa_pool_grid ) VALUES ( ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ? )",
					ins) < 0) {
			sa_warn(d, "store");
			break;
		}
		pthread_mutex_lock(&d->solar_mutex);
		d->sa_last = start;
		d->sa_done++;
		d->sa_warned = 0;
		pthread_mutex_unlock(&d->solar_mutex);
	}
	if (n) SUBVERBOSE(LOG_BATTERY, "solar accounting: %d quarters, up to %lld", n, r.starts[n - 1]);
	free(r.starts);
	free(r.q);
	return n < r.n ? -1 : n;
}

void *sa_thread(void *priv) {
	data_t *d = priv;

	verbose_set_thread_name("solaracct");
	if (interruptible_sleep(30000)) return NULL;	/* the database first */
	while (keep_running) {
		int n = sa_catch_up(d);
		// a full chunk: there is more (the replay), the next right away
		if (interruptible_sleep(n == SA_CHUNK ? 100 : 1000*SA_INTERVAL)) break;
	}
	return NULL;
}

void *mangrid_thread(void *priv) {
	data_t *d = priv;

	verbose_set_thread_name("mangrid");

	mangrid_loop(d);

	return NULL;
}

#define MODBUS_TCP_PORT		"502"
#define MODBUS_KEEPALIVE_S	60	/* read the serial number when idle */
#define MODBUS_SMA_SERIAL	30057
#define MODBUS_MAX_TRIES	2	/* a write fails twice: give up */
#define MODBUS_BACKOFF_MAX	8	/* s between connection attempts, at most */

/* returns 0 on success, 1 if the inverter rejected the value (no use
 * trying again), -1 on a connection problem */
/* payload "?": read and publish on .../value, logged (not only with
 * Inverters debug), because somebody asked for it */
static int modbus_io_read(inverter_t *i, modbus_cmd_t *c) {
	modbus_io_t *io = &i->io;
	uint16_t regs[4*MB_MAX_VALUES];
	char topic[96], canon[MB_CANON_SIZE];
	int n = c->v.n*mb_type_size(c->reg->type), off = 0;
	int64_t raw;

	// 3xxxx are input registers (measured values, nameplate), 4xxxx
	// holding registers
	int got = c->reg->addr < 40000 ?
		modbus_read_input_registers(io->mb, c->reg->addr, n, regs) :
		modbus_read_registers(io->mb, c->reg->addr, n, regs);
	if (got != n) {
		if (errno >= EMBXILFUN && errno <= EMBXGTAR) {
			WARNING("%s: inverter refused to read register %d (%s)%s: %s%s",
					i->name, c->reg->addr, c->reg->name,
					c->v.n > 1 ? " and following" : "", modbus_strerror(errno),
					c->reg->flags&MB_WO ? " (write only)" : "");
			return 1;
		}
		WARNING("%s: reading register %d: %s", i->name, c->reg->addr, modbus_strerror(errno));
		return -1;
	}

	for (int j = 0; j < c->v.n; j++) {
		const mb_reg_t *r = c->v.regs[j];
		mb_decode(r, regs + off, &raw, canon, sizeof(canon));
		off += mb_type_size(r->type);
		VERBOSE("%s: register %d (%s) = %s%s%s", i->name, r->addr, r->name,
				canon, *r->unit ? " " : "", r->unit);
		snprintf(topic, sizeof(topic), MODBUS_VALUE_FMT, i->name, r->addr);
		mq_publishf(data.m, topic, "%s", canon);
	}

	return 0;
}

static int modbus_io_write(inverter_t *i, modbus_cmd_t *c) {
	modbus_io_t *io = &i->io;
	const mb_reg_t *reg = c->reg;
	uint16_t regs[4*MB_MAX_VALUES];
	char topic[96], values[256];
	int n, gridguard = 0;

	if (c->read) return modbus_io_read(i, c);

	n = mb_encode_values(&c->v, regs);

	modbus_values_str(&c->v, values, sizeof(values));

	if (modbus_write_registers(io->mb, reg->addr, n, regs) == n) {
		for (int j = 0; j < c->v.n; j++) {
			const mb_reg_t *r = c->v.regs[j];
			SUBVERBOSE(LOG_INVERTERS, "%s: register %d (%s) := %s%s%s", i->name, r->addr,
					r->name, c->v.canon[j], *r->unit ? " " : "", r->unit);
			snprintf(topic, sizeof(topic), MODBUS_STATE_FMT, i->name, r->addr);
			mq_publishf(data.m, topic, "%s", c->v.canon[j]);
		}
		return 0;
	}

	for (int j = 0; j < c->v.n; j++)
		if (c->v.regs[j]->flags&MB_GRIDGUARD) gridguard = 1;

	if (errno >= EMBXILFUN && errno <= EMBXGTAR) {
		WARNING("%s: inverter refused %s for register %d (%s)%s: %s%s",
				i->name, values, reg->addr, reg->name,
				c->v.n > 1 ? " and following" : "",
				modbus_strerror(errno), gridguard ?
				" (requires the SMA Grid Guard code)" : "");
		return 1;
	}

	WARNING("%s: writing register %d: %s", i->name, reg->addr, modbus_strerror(errno));

	return -1;
}

/* handles commands until the connection fails or shutdown, returns the
 * number of successful operations */
/* netwatch: the time of a modbus read (ms, NW_LOST) */
static void nw_modbus(const char *name, double ms) {
	if (!data.nw_on) return;
	struct timespec rt;

	clock_gettime(CLOCK_REALTIME, &rt);
	pthread_mutex_lock(&data.nw_mutex);
	nw_modbus_result(&data.nw, name, ms, rt.tv_sec + rt.tv_nsec/1e9);
	pthread_mutex_unlock(&data.nw_mutex);
}

static int modbus_io_loop(inverter_t *i) {
	modbus_io_t *io = &i->io;
	struct timeval now;
	struct timespec timeout;
	int ok = 0;

	pthread_mutex_lock(&io->mutex);

	while (keep_running) {
		modbus_cmd_t *c = io->first;

		if (!c) {
			gettimeofday(&now, NULL);
			// netwatch: the keepalive every second, as a ping, at .3 s
			// into the second (netwatch takes the results at .9)
			if (io->nw_ping) {
				timeout.tv_sec = now.tv_sec + 1;
				timeout.tv_nsec = 300000000;
			} else {
				timeout.tv_sec = now.tv_sec + MODBUS_KEEPALIVE_S;
				timeout.tv_nsec = now.tv_usec*1000;
			}

			int ret = pthread_cond_timedwait(&io->cond, &io->mutex, &timeout);

			if (ret == ETIMEDOUT && keep_running && !io->first) {
				uint32_t serial;
				double t0 = monotonic_d();

				// detect a dead connection before we need it
				pthread_mutex_unlock(&io->mutex);
				if (mb_read_uint32(io->mb, &serial, MODBUS_SMA_SERIAL)) {
					WARNING("%s: modbus keepalive failed", i->name);
					if (io->nw_ping) nw_modbus(i->name, NW_LOST);
					return ok;
				}
				if (io->nw_ping) nw_modbus(i->name, 1000*(monotonic_d() - t0));
				ok++;
				pthread_mutex_lock(&io->mutex);
			}
			continue;
		}

		io->first = c->next;
		if (!io->first) io->last = &io->first;
		c->next = NULL;
		pthread_mutex_unlock(&io->mutex);

		int ret = modbus_io_write(i, c);

		if (ret == -1) {
			pthread_mutex_lock(&io->mutex);
			if (++c->tries < MODBUS_MAX_TRIES && !find_modbus_cmd(io, c->reg, c->v.n, c->read)) {
				// put it back in front, it is sent after reconnect
				if (!(c->next = io->first)) io->last = &c->next;
				io->first = c;
			} else {
				char values[256];
				WARNING("%s: giving up on writing %s to register %d",
						i->name, modbus_values_str(&c->v, values, sizeof(values)),
						c->reg->addr);
				free(c);
			}
			pthread_mutex_unlock(&io->mutex);
			return ok;
		}

		if (ret == 0) ok++;
		free(c);

		pthread_mutex_lock(&io->mutex);
	}

	pthread_mutex_unlock(&io->mutex);

	return ok;
}

void *modbus_io_thread(void *priv) {
	inverter_t *i = priv;
	modbus_io_t *io = &i->io;
	// exponential backoff in seconds, at most MODBUS_BACKOFF_MAX: the
	// inverters are on the LAN, after a network hiccup they should be
	// back quickly (a try every 64 s kept them away for a minute)
	int backoff = 1;
	char status_topic[64], unique_id[64];
	uint32_t serial;

	snprintf(io->thread_name, sizeof(io->thread_name), "modbus_%s", i->name);
	verbose_set_thread_name(io->thread_name);

	snprintf(status_topic, sizeof(status_topic), MODBUS_STATUS_FMT, i->name);
	snprintf(unique_id, sizeof(unique_id), "%s_modbus_status", i->name);

	char config[128];
	snprintf(config, sizeof(config), "homeassistant/sensor/%s/config", unique_id);
	mq_publishj(data.m, config, "{ s: s+, s: s, s: s, s: s, s: O }",
			"name", i->name, " modbus status",
			"state_topic", status_topic,
			"availability_topic", "domoctopus/status",
			"unique_id", unique_id,
			"device", data.device);

	mq_publishf(data.m, status_topic, "offline");

	goto start;

	while (keep_running) {
		if (interruptible_sleep(1000*backoff)) break;
		if (backoff < MODBUS_BACKOFF_MAX) backoff <<= 1;
start:
		if (!(io->mb = modbus_new_tcp_pi(io->host, MODBUS_TCP_PORT))) {
			WARNING("modbus_new_tcp_pi(%s): %s, retry in %d seconds",
					io->host, modbus_strerror(errno), backoff);
			continue;
		}

		if (modbus_set_slave(io->mb, io->unit_id) == -1 ||
				modbus_set_response_timeout(io->mb, 3, 0) == -1 ||
				modbus_connect(io->mb) == -1) {
			WARNING("connecting to %s: %s, retry in %d seconds",
					io->host, modbus_strerror(errno), backoff);
			modbus_free(io->mb);
			io->mb = NULL;
			continue;
		}

		if (mb_read_uint32(io->mb, &serial, MODBUS_SMA_SERIAL)) {
			WARNING("reading serial number of %s failed, retry in %d seconds",
					io->host, backoff);
		} else {
			VERBOSE("connected to %s, serial number %u", io->host, serial);
			mq_publishf(data.m, status_topic, "online");
			pthread_mutex_lock(&io->mutex);
			io->connected = 1;
			pthread_mutex_unlock(&io->mutex);

			// only reset the backoff if the connection was usable,
			// otherwise an inverter that accepts and then drops
			// connections would be hammered with new ones
			if (modbus_io_loop(i) > 0) backoff = 1;

			pthread_mutex_lock(&io->mutex);
			io->connected = 0;
			io->down_since = monotonic_s();
			pthread_mutex_unlock(&io->mutex);
			mq_publishf(data.m, status_topic, "offline");
		}

		modbus_close(io->mb);
		modbus_free(io->mb);
		io->mb = NULL;
	}

	// drop what was not sent
	pthread_mutex_lock(&io->mutex);
	while (io->first) {
		modbus_cmd_t *c = io->first;
		char values[256];
		io->first = c->next;
		WARNING("%s: not sent because of shutdown: register %d := %s",
				i->name, c->reg->addr,
				modbus_values_str(&c->v, values, sizeof(values)));
		free(c);
	}
	io->last = &io->first;
	pthread_mutex_unlock(&io->mutex);

	return NULL;
}

/* a lookup the program can't do without: when the database is away it is
 * tried again (every 5 s) instead of taking "not found" for an answer;
 * only a real "not found" is fatal (in the caller) */
static void db_lookup(data_t *d, MYSQL_BIND *res, const char *query, MYSQL_BIND *param,
		const char *what, const char *name) {
	int warned = 0;

	while (do_mysql_query(d, res, query, param) < 0 && keep_running) {
		if (!warned++) WARNING("looking up %s %s in the database failed, trying again every 5 s", what, name);
		if (interruptible_sleep(5000)) break;
	}
	if (warned) VERBOSE("looking up %s %s in the database: done", what, name);
}

int get_source_id(data_t *d, char *source) {
	int source_id = 0;
	unsigned long length = strlen(source);

	my_bool is_null = 1;
	MYSQL_BIND bind_param = {
		.buffer_type = MYSQL_TYPE_STRING,
		.buffer = source,
		.buffer_length = length,
		.is_null = NULL,
		.length = &length
	};
	MYSQL_BIND bind_result = {
		.buffer_type = MYSQL_TYPE_LONG,
		.buffer = &source_id,
		.is_unsigned = 0
	};

	db_lookup(d, &bind_result, "SELECT source_id FROM sources WHERE source_uid = ?", &bind_param, "source", source);

	SUBVERBOSE(LOG_DATABASE, "source_id query done %d %d", source_id, is_null);

	if (source_id != 0) return source_id;

	FATAL("source %s not found in database", source);
}

int get_unit_id(data_t *d, const char *unit) {
	int unit_id = 0;
	unsigned long length = strlen(unit);

	MYSQL_BIND bind_param = {
		.buffer_type = MYSQL_TYPE_STRING,
		.buffer = (char*)unit,
		.buffer_length = length,
		.is_null = NULL,
		.length = &length
	};
	MYSQL_BIND bind_result = {
		.buffer_type = MYSQL_TYPE_LONG,
		.buffer = &unit_id,
		.is_unsigned = 0
	};

	db_lookup(d, &bind_result, "SELECT unit_id FROM units WHERE unit = ?", &bind_param, "unit", unit);

	SUBVERBOSE(LOG_DATABASE, "unit_id query done %d", unit_id);

	if (unit_id != 0) {
		SUBVERBOSE(LOG_DATABASE, "unit_id of %s is %d", unit, unit_id);
		return unit_id;
	}

	FATAL("unit %s not found in database", unit);
}

int get_quantity_id(data_t *d, const char *quantity, int unit_id) {
	int quantity_id = 0;
	unsigned long length = strlen(quantity);

	MYSQL_BIND bind_param[2] = {
		{
			.buffer_type = MYSQL_TYPE_STRING,
			.buffer = (char*)quantity,
			.buffer_length = length,
			.length = &length
		}, {
			.buffer_type = MYSQL_TYPE_LONG,
			.buffer = &unit_id,
		}
	};
	MYSQL_BIND bind_result = {
		.buffer_type = MYSQL_TYPE_LONG,
		.buffer = &quantity_id,
	};

	db_lookup(d, &bind_result, "SELECT quantity_id FROM quantities WHERE quantity = ? AND unit_id = ?", bind_param,
			"quantity", quantity);

	SUBVERBOSE(LOG_DATABASE, "quantity_id query done %d", quantity_id);

	if (quantity_id != 0) {
		SUBVERBOSE(LOG_DATABASE, "quantity_id of %s and unit_id %d is %d", quantity, unit_id, quantity_id);
		return quantity_id;
	}

	FATAL("quantity %s with unit_id %d not found in database", quantity, unit_id);
}

int update_value(data_t *d, int prev_value_id, uint64_t value_lastseen_ms) {
	MYSQL_BIND bind_params[2] = {
		{
			.buffer_type = MYSQL_TYPE_LONGLONG,
			.buffer = &value_lastseen_ms,
		}, {
			.buffer_type = MYSQL_TYPE_LONG,
			.buffer = &prev_value_id
		}
	};

	do_mysql_query(d, NULL, "UPDATE `values` SET value_lastseen_ms = ? WHERE value_id = ?", bind_params);

	return 0;
}

int insert_value(data_t *d, int prev_value_id, int aspect_id, uint64_t value_firstseen_ms, int value) {
	my_bool is_null = prev_value_id == 0;
	MYSQL_BIND bind_params[5] = {
		{
			.buffer_type = MYSQL_TYPE_LONG,
			.buffer = &prev_value_id,
			.is_null = &is_null
		}, {
			.buffer_type = MYSQL_TYPE_LONG,
			.buffer = &aspect_id,
		}, {
			.buffer_type = MYSQL_TYPE_LONGLONG,
			.buffer = &value_firstseen_ms,
		}, {
			.buffer_type = MYSQL_TYPE_LONGLONG,
			.buffer = &value_firstseen_ms,
		}, {
			.buffer_type = MYSQL_TYPE_LONG,
			.buffer = &value,
		}
	};

	int ret = do_mysql_query(d, NULL, "INSERT INTO `values` ( prev_value_id, aspect_id, value_firstseen_ms, value_lastseen_ms, value ) VALUES ( ?, ?, ?, ?, ? )", bind_params);

	if (ret <= 0) {
		WARNING("error inserting value");
		return 0;
	//} else {
		//VERBOSE("OK, inserted!, last insert id=%d", ret);
	}

	return ret; // last insert id
}


int get_aspect_id(data_t *d, int device_id, int source_id, int quantity_id, signed char exponent, long long int expiry_ms) {
	int aspect_id = 0;
	signed char check_exponent;
	long long int check_expiry_ms;

	MYSQL_BIND bind_param[5] = {
		{
			.buffer_type = MYSQL_TYPE_LONG,
			.buffer = &device_id,
		}, {
			.buffer_type = MYSQL_TYPE_LONG,
			.buffer = &source_id,
		}, {
			.buffer_type = MYSQL_TYPE_LONG,
			.buffer = &quantity_id,
		}, {
			.buffer_type = MYSQL_TYPE_TINY,
			.buffer = &exponent,
		}, {
			.buffer_type = MYSQL_TYPE_LONGLONG,
			.buffer = &expiry_ms,
		}
	};
	MYSQL_BIND bind_result[3] = {
		{
			.buffer_type = MYSQL_TYPE_LONG,
			.buffer = &aspect_id,
		}, {
			.buffer_type = MYSQL_TYPE_TINY,
			.buffer = &check_exponent,
		}, {
			.buffer_type = MYSQL_TYPE_LONGLONG,
			.buffer = &check_expiry_ms,
		}
	};

	int ret = do_mysql_query(d, bind_result, "SELECT aspect_id, aspect_exponent, aspect_expiry_ms FROM aspects WHERE device_id = ? AND source_id = ? AND quantity_id = ?", bind_param);
	if (ret != 0) return 0;

	SUBVERBOSE(LOG_DATABASE, "aspect_id query done %d", aspect_id);

	if (check_expiry_ms != expiry_ms) WARNING("value of expiry_ms in database %lld differs from value in this program %lld", check_expiry_ms, expiry_ms);

	if (check_exponent != exponent) WARNING("value of exponent in database %d differs from value in this program %d", check_exponent, exponent);

	if (aspect_id != 0) return aspect_id;

	aspect_id = do_mysql_query(d, NULL, "INSERT INTO aspects ( device_id, source_id, quantity_id, aspect_exponent, aspect_expiry_ms) VALUES ( ?, ?, ?, ?, ? )", bind_param);

	if (aspect_id < 0) return 0;

	SUBVERBOSE(LOG_DATABASE, "inserted new aspect, aspect_id = %d", aspect_id);

	return aspect_id;
}

int get_prev_value_id(data_t *d, int aspect_id) {
	int prev_value_id = 0;

	MYSQL_BIND bind_param[1] = {
		{
			.buffer_type = MYSQL_TYPE_LONG,
			.buffer = &aspect_id,
		}
	};
	MYSQL_BIND bind_result = {
		.buffer_type = MYSQL_TYPE_LONG,
		.buffer = &prev_value_id,
	};

	int ret = do_mysql_query(d, &bind_result, "SELECT MAX(value_id) FROM `values` WHERE aspect_id = ?", bind_param);
	if (ret != 0) return 0;

	return prev_value_id;
}

int get_last_value_info(data_t *d, last_value_info_t *l, int aspect_id) {
	MYSQL_BIND bind_param[1] = {
		{
			.buffer_type = MYSQL_TYPE_LONG,
			.buffer = &aspect_id,
		}
	};
	MYSQL_BIND bind_result[3] = {
		{
			.buffer_type = MYSQL_TYPE_LONG,
			.buffer = &l->prev_value_id
		}, {
			.buffer_type = MYSQL_TYPE_LONGLONG,
			.buffer = &l->value_lastseen_ms
		}, {
			.buffer_type = MYSQL_TYPE_LONG,
			.buffer = &l->value
		}
	};

	int ret = do_mysql_query(d, bind_result, "SELECT value_id, value_lastseen_ms, value FROM `values` WHERE aspect_id = ? ORDER BY value_lastseen_ms DESC LIMIT 1", bind_param);

	if (ret != 0) return 0;
	else return 1;

}

void update_last_insert_id(data_t *d, int aspect_id, int value_id) {
	MYSQL_BIND bind_param[2] = {
		{
                	.buffer_type = MYSQL_TYPE_LONG,
                	.buffer = &value_id,
        	}, {
                	.buffer_type = MYSQL_TYPE_LONG,
                	.buffer = &aspect_id,
		}
	};

	do_mysql_query(d, NULL, "UPDATE aspects SET value_id = ? WHERE aspect_id = ?", bind_param);
}

int get_device_id(data_t *d, char *uid) {
	int device_id = 0;
	unsigned long length = strlen(uid); 

	MYSQL_BIND bind_param = {
		.buffer_type = MYSQL_TYPE_STRING,
		.buffer = uid,
		.buffer_length = length,
		.is_null = NULL,
		.length = &length
	};
	my_bool is_null = 1;
	MYSQL_BIND bind_result = {
		.buffer_type = MYSQL_TYPE_LONG,
		.buffer = &device_id,
		.is_unsigned = 0,
		.is_null = &is_null
	};

	int ret = do_mysql_query(d, &bind_result, "SELECT device_id FROM devices WHERE device_uid = ?", &bind_param);
	if (ret != 0) return 0;

	SUBVERBOSE(LOG_DATABASE, "device_id query done %d %d", device_id, is_null);

	if (device_id != 0) return device_id;

	device_id = do_mysql_query(d, NULL, "INSERT INTO devices ( device_uid ) VALUES ( ? )", &bind_param);

	if (device_id < 0) return 0;

	SUBVERBOSE(LOG_DATABASE, "inserted new meter, device_id = %d", device_id);
	return device_id;
}

void store_value(data_t *d, value_info_t *v, uint64_t time_ms, int value) {
	if (v->c->device_id == 0 || v->c->source_id == 0) BUG("impossible");

	if (!v->unit_id)
		if (!(v->unit_id = get_unit_id(d, v->unit))) return;

	if (!v->quantity_id)
		if (!(v->quantity_id = get_quantity_id(d, v->quantity, v->unit_id))) return;

	if (!v->aspect_id)
		if (!(v->aspect_id = get_aspect_id(d, v->c->device_id, v->c->source_id, v->quantity_id, v->exponent, v->c->expiry_ms))) return;

	if (v->info_ok == 0) {
		SUBVERBOSE(LOG_DATABASE, "requesting last value info of %s", v->quantity);
		v->info_ok = get_last_value_info(d, &v->info, v->aspect_id);

		// get info about last measurement
		if (v->info_ok == 1) SUBVERBOSE(LOG_DATABASE, "last value of %s, prev_value_id=%d, value_lastseen_ms=%ld value=%d %s", v->quantity, v->info.prev_value_id, v->info.value_lastseen_ms, v->info.value, v->unit);
		else {
			SUBVERBOSE(LOG_DATABASE, "failed to get info on last value of %s", v->quantity);
			return;
		}
	}

	if (time_ms < v->info.value_lastseen_ms + v->c->expiry_ms && v->info.value == value && v->info.prev_value_id != 0) {
		//VERBOSE("same and on time, UPDATE %s %d %s", v->quantity, value, v->unit);
		update_value(d, v->info.prev_value_id, time_ms);

	} else {
		//VERBOSE("different and/or too late INSERT %s %d %s", v->quantity, value, v->unit);
		int ret = insert_value(d, v->info.prev_value_id, v->aspect_id, time_ms, value);
		if (ret) {
			v->info.prev_value_id = ret;
			v->info.value = value;
			v->info.value_lastseen_ms = time_ms;
			update_last_insert_id(d, v->aspect_id, ret);
		} else {
			WARNING("error inserting value %s", v->quantity);
		}
	}
	v->info.value_lastseen_ms = time_ms;
}

/* signal the mangrid thread if the current on one of the three
 * phases is too high, flag_l1 is the MANGRID_*_OVERCURRENT_L1 flag,
 * the flags for L2 and L3 are flag_l1<<1 and flag_l1<<2 */
void check_overcurrent(data_t *d, const double current[3], int flag_l1, const char *source) {
	int reason = 0;

	for (int i = 0; i < 3; i++) {
		if (current[i] > OVERCURRENT_A) {
			WARNING("%s: current high on l%d %.03lf A", source, i + 1, current[i]);
			reason |= flag_l1<<i;
		}
	}

	if (!reason) return;

	pthread_mutex_lock(&d->g.mutex);
	d->g.reason |= reason;
	pthread_cond_signal(&d->g.cond);
	pthread_mutex_unlock(&d->g.mutex);
}

/* the fuses heat with the currents of the phases, then solar control
 * and the battery plan get new grid data; with e.mutex held */
static void grid_fuse_step(data_t *d, const double cur[3], double now) {
	double dt = d->fuse_heard ? now - d->fuse_heard : 0;

	if (dt > 5) dt = 5;	/* a gap: hold the last current, not longer */
	for (int k = 0; k < 3; k++) if (fuse_step(&d->fuse[k], cur[k], dt)) {
		// the model trips earlier than the real breaker, which
		// obviously held: carry on from just below the trip
		WARNING("fuse model of L%d says it trips (%.1f A), the real "
				"breaker trips later; continuing as nearly tripped",
				k + 1, cur[k]);
		fuse_init(&d->fuse[k], &d->fuse[k].p,
				0.95*d->fuse[k].p.k_trip*d->fuse[k].p.in);
	}
	d->fuse_heard = now;
	if (d->cfg.solar_mode != SOLAR_MODE_OFF || d->cfg.plan_mode != PLAN_MODE_OFF) {
		pthread_mutex_lock(&d->g.mutex);
		d->g.reason |= MANGRID_EMETER;
		pthread_cond_signal(&d->g.cond);
		pthread_mutex_unlock(&d->g.mutex);
	}
}

/* a complete P1 telegram: kept as fallback, and it heats the fuses when
 * the energy meter is gone; P1 has the current in whole A (and no
 * reactive power), so the fuse sees the larger of that and P/U */
static void grid_p1(data_t *d, const p1_data_t *p) {
	const double in[3] = { p->power_in_l1, p->power_in_l2, p->power_in_l3 };
	const double out[3] = { p->power_out_l1, p->power_out_l2, p->power_out_l3 };
	const double cur[3] = { p->current_l1, p->current_l2, p->current_l3 };
	const double volt[3] = { p->voltage_l1, p->voltage_l2, p->voltage_l3 };
	double now = monotonic_d();
	static int warned;

	pthread_mutex_lock(&d->e.mutex);
	for (int k = 0; k < 3; k++) {
		double i = volt[k] > 0 ? fabs(in[k] - out[k])/volt[k] : 0;
		d->p1g.power[k] = in[k] - out[k];
		d->p1g.current[k] = cur[k] > i ? cur[k] : i;
		d->p1g.voltage[k] = volt[k];
	}
	d->p1g.when = now;
	if (!d->emeter_heard || now - d->emeter_heard >= GRID_EMETER_FRESH) {
		if (!warned) WARNING("no energy meter, the grid data and the fuses come from P1");
		warned = 1;
		grid_fuse_step(d, d->p1g.current, now);
	} else if (warned) {
		VERBOSE("energy meter back, the grid data and the fuses come from it again");
		warned = 0;
	}
	pthread_mutex_unlock(&d->e.mutex);
}

/* the grid per phase for solar control and the battery plan, from the
 * energy meter or else from P1; with e.mutex held */
static int grid_read(data_t *d, double now, double grid[3], double current[3], double voltage[3]) {
	if (d->emeter_heard && now - d->emeter_heard < GRID_EMETER_FRESH) {
		const obis_phase_t *ph[3] = { &d->e.l1, &d->e.l2, &d->e.l3 };
		for (int k = 0; k < 3; k++) {
			grid[k] = ph[k]->pef.active_power_in.number - ph[k]->pef.active_power_out.number;
			current[k] = ph[k]->va.current.number;
			voltage[k] = ph[k]->va.voltage.number;
		}
		return GRID_EMETER;
	}
	if (d->p1g.when && now - d->p1g.when < GRID_P1_FRESH) {
		for (int k = 0; k < 3; k++) {
			grid[k] = d->p1g.power[k];
			current[k] = d->p1g.current[k];
			voltage[k] = d->p1g.voltage[k];
		}
		return GRID_P1;
	}
	for (int k = 0; k < 3; k++) grid[k] = current[k] = voltage[k] = 0;
	return GRID_NONE;
}

void *emeter_thread(void *priv) {
	struct timespec clock_realtime_coarse;
	uint64_t time_ms;
	data_t *d = priv;
	int backoff = 100; // exponential backoff in milliseconds
	common_value_info_t cvi = {
		.expiry_ms = 300
	};
	value_info_t current_l1 = { .c = &cvi, .exponent = 3, .quantity = "current L1", .unit = "A" };
	value_info_t current_l2 = { .c = &cvi, .exponent = 3, .quantity = "current L2", .unit = "A" };
	value_info_t current_l3 = { .c = &cvi, .exponent = 3, .quantity = "current L3", .unit = "A" };

	verbose_set_thread_name("emeter");

	goto start;

	while (keep_running) {
		if (interruptible_sleep(backoff)) break;

		if (backoff < 51200) backoff <<= 1;
start:
		int fd = socket(AF_INET, SOCK_DGRAM, 0);
        	if (fd < 0) {
			WARNING("socket: %s, retry in %d milliseconds", strerror(errno), backoff);
			continue;
		}
		VERBOSE("socket created");

	        int yes = 1;
        	if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (char*) &yes, sizeof(yes)) < 0) {
               		WARNING("reusing ADDR failed: %s, retry in %d milliseconds", strerror(errno), backoff);
			close(fd); // was leaked on every retry
			continue;
		}

	        // set up destination address
	        struct sockaddr_in addr;
	        memset(&addr, 0, sizeof(addr));
	        addr.sin_family = AF_INET;
	        addr.sin_addr.s_addr = inet_addr(EMETER_GROUP);
	        addr.sin_port = htons(EMETER_PORT);

		// bind to receive address
        	if (bind(fd, (struct sockaddr*) &addr, sizeof(addr)) < 0) {
                	WARNING("bind: %s, retry in %d milliseconds", strerror(errno), backoff);
			close(fd); // was leaked on every retry
			continue;
		}

	        // use setsockopt() to request that the kernel join a multicast group
		struct ip_mreq mreq;
		mreq.imr_multiaddr.s_addr = inet_addr(EMETER_GROUP);
		mreq.imr_interface.s_addr = inet_addr(d->cfg.emeter_local_ip);
		if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, (char*) &mreq, sizeof(mreq)) < 0) {
                	WARNING("set membership to multicast group: %s, retry in %d milliseconds", strerror(errno), backoff);
			close(fd); // was leaked on every retry
			continue;
		}

	        struct timeval tv;
        	tv.tv_sec = 1;
        	tv.tv_usec = 100000;
        	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof tv) < 0) {
                	WARNING("set timeout on socket: %s, retry in %d milliseconds", strerror(errno), backoff);
			close(fd); // was leaked on every retry
			continue;
		}

		time_t joined = monotonic_s();
		while (keep_running) {
	                char output[2048];
			bufout_t b = {
                        	.buf = output,
                        	.length = 0,
                        	.size = sizeof(output)
                	};

			// join again every EMETER_REJOIN_S: the IGMP report renews
			// our membership in the snooping switches on the way; without
			// a querier in the network they forget it after 260 s and the
			// datagrams stop until the socket is created again
			if (monotonic_s() - joined >= EMETER_REJOIN_S) {
				joined = monotonic_s();
				if (setsockopt(fd, IPPROTO_IP, IP_DROP_MEMBERSHIP, (char*) &mreq, sizeof(mreq)) < 0 ||
						setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, (char*) &mreq, sizeof(mreq)) < 0) {
					WARNING("joining the multicast group again: %s", strerror(errno));
					break;
				}
				SUBVERBOSE(LOG_INVERTERS, "joined %s again (IGMP report)", EMETER_GROUP);
			}

	                unsigned int addrlen = sizeof(addr);
			unsigned char buf[MAX_SIZE];
			int buf_len = recvfrom(fd, buf, MAX_SIZE, 0,
					(struct sockaddr*)&addr, &addrlen);

			if (buf_len < 0) {
				WARNING("recvfrom: %s, retry in %d milliseconds", strerror(errno), backoff);
				break;
			}

			if (buf_len >= MAX_SIZE) {
				WARNING("recvfrom, datagram too large for buffer");
				break;
			}

			clock_gettime(CLOCK_REALTIME_COARSE, &clock_realtime_coarse);
			time_ms = clock_realtime_coarse.tv_sec*1000 + clock_realtime_coarse.tv_nsec/1000000;

			pthread_mutex_lock(&data.e.mutex);
			data.e.valid = 0;

			analyze_buffer(buf, buf_len);

			// the fuses heat with the currents of the phases
			// netwatch: the datagrams of the energy meter (not the
			// other SMA multicast)
			if (d->nw_on && data.e.valid == 1) {
				struct timespec rt;
				char from[48];
				clock_gettime(CLOCK_REALTIME, &rt);
				inet_ntop(AF_INET, &addr.sin_addr, from, sizeof(from));
				pthread_mutex_lock(&d->nw_mutex);
				nw_emeter(&d->nw, rt.tv_sec + rt.tv_nsec/1e9, from);
				pthread_mutex_unlock(&d->nw_mutex);
			}
			if (data.e.valid == 1) {
				const double cur[3] = { data.e.l1.va.current.number,
					data.e.l2.va.current.number, data.e.l3.va.current.number };
				d->emeter_heard = monotonic_d();
				grid_fuse_step(d, cur, d->emeter_heard);
			}

			check_overcurrent(d, (double[]){ data.e.l1.va.current.number,
					data.e.l2.va.current.number,
					data.e.l3.va.current.number },
					MANGRID_EMETER_OVERCURRENT_L1, "emeter");
			if (data.e.valid == 1) {

				if (cvi.device_id == 0) {
					char buffer[32];
					snprintf(buffer, 32, "SMA%d", data.e.serial_number);
					cvi.device_id = get_device_id(d, buffer);
				}
				if (cvi.source_id == 0) {
					cvi.source_id = get_source_id(d, "Multicast");
				}
				store_value(d, &current_l1, time_ms, 1000*data.e.l1.va.current.number);
				store_value(d, &current_l2, time_ms, 1000*data.e.l2.va.current.number);
				store_value(d, &current_l3, time_ms, 1000*data.e.l3.va.current.number);
				backoff = 100;
				mq_publishf(d->m, "domoctopus/emeter/status", "online");
				if (!print_json(&b))
					mq_publishf(d->m, "domoctopus/emeter/data", "%s", output);
			}

			pthread_mutex_unlock(&data.e.mutex);
		}
		mq_publishf(d->m, "domoctopus/emeter/status", "offline");

		if (close(fd) < 0)
			WARNING("error closing socket: %s", strerror(errno));
	}

	return NULL;
}

void *p1_thread(void *priv) {
	struct timespec clock_realtime_coarse;
	uint64_t time_ms;
	data_t *d = priv;
	struct pollfd fds[1] = {
		{ .events = POLLIN }
	};
	int ret, backoff = 1; // exponential backoff in seconds
	unsigned int crc;
	char buf[MAX_SIZE];
	int buf_len = 0;
	int err_cnt;
	common_value_info_t cvi = {
		.expiry_ms = 1500
	};
	common_value_info_t cvigas = {
		.expiry_ms = 300000
	};
	value_info_t energy_buy_n = { .c = &cvi, .exponent = 3, .quantity = "energy buy N", .unit = "kWh" };
	value_info_t energy_sell_n = { .c = &cvi, .exponent = 3, .quantity = "energy sell N", .unit = "kWh" };
	value_info_t energy_buy_d = { .c = &cvi, .exponent = 3, .quantity = "energy buy D", .unit = "kWh" };
	value_info_t energy_sell_d = { .c = &cvi, .exponent = 3, .quantity = "energy sell D", .unit = "kWh" };
	value_info_t power_buy_total = { .c = &cvi, .exponent = 0, .quantity = "power buy total", .unit = "W" };
	value_info_t power_sell_total = { .c = &cvi, .exponent = 0, .quantity = "power sell total", .unit = "W" };
	value_info_t power_buy_l1 = { .c = &cvi, .exponent = 0, .quantity = "power buy L1", .unit = "W" };
	value_info_t power_sell_l1 = { .c = &cvi, .exponent = 0, .quantity = "power sell L1", .unit = "W" };
	value_info_t current_l1 = { .c = &cvi, .exponent = 0, .quantity = "current L1", .unit = "A" };
	value_info_t gas_buy = { .c = &cvigas, .exponent = 3, .quantity = "gas buy", .unit = "㎥" };
	value_info_t power_buy_l2 = { .c = &cvi, .exponent = 0, .quantity = "power buy L2", .unit = "W" };
	value_info_t power_sell_l2 = { .c = &cvi, .exponent = 0, .quantity = "power sell L2", .unit = "W" };
	value_info_t current_l2 = { .c = &cvi, .exponent = 0, .quantity = "current L2", .unit = "A" };
	value_info_t power_buy_l3 = { .c = &cvi, .exponent = 0, .quantity = "power buy L3", .unit = "W" };
	value_info_t power_sell_l3 = { .c = &cvi, .exponent = 0, .quantity = "power sell L3", .unit = "W" };
	value_info_t current_l3 = { .c = &cvi, .exponent = 0, .quantity = "current L3", .unit = "A" };


	verbose_set_thread_name("p1");

	mq_publishj(d->m, "homeassistant/sensor/p1_tariff/config",
			"{ s: s, s: s, s: s, s: [ { s: s }, { s: s } ], "
			"s: s, s: s, s: O }",
			"name", "P1 tariff",
			"unique_id", "p1_tariff",
			"availability_mode", "all",
			"availability",
				"topic", "domoctopus/status",
				"topic", "domoctopus/p1/status",
			"state_topic", "home/meterkast/P1HA",
			"value_template", "{{ value_json.elec_tariff }}",
			"device", d->device);

	mq_publishj(d->m, "homeassistant/sensor/p1_voltage_l1/config",
			"{ s: s, s: s, s: s, s: [ { s: s }, { s: s } ], "
			"s: s, s: s, s: s, s: s, s: s, s: O }",
			"name", "P1 voltage L1",
			"unique_id", "p1_voltage_l1",
			"availability_mode", "all",
			"availability",
				"topic", "domoctopus/status",
				"topic", "domoctopus/p1/status",
			"state_topic", "home/meterkast/P1HA",
			"state_class", "measurement",
			"device_class", "voltage",
			"unit_of_measurement", "V",
			"value_template", "{{ value_json.elec_voltage_l1 }}",
			"device", d->device);

	mq_publishj(d->m, "homeassistant/sensor/p1_current_l1/config",
			"{ s: s, s: s, s: s, s: s, s: s, s: s, s: [ { s: s }, { s: s } ], "
			"s: s, s: s, s: O }",
			"name", "P1 current L1",
			"unique_id", "p1_current_l1",
			"device_class", "current",
			"state_class", "measurement",
			"unit_of_measurement", "A",
			"availability_mode", "all",
			"availability",
				"topic", "domoctopus/status",
				"topic", "domoctopus/p1/status",
			"state_topic", "home/meterkast/P1HA",
			"value_template", "{{ value_json.elec_current_l1 }}",
			"device", d->device);

	mq_publishj(d->m, "homeassistant/sensor/p1_current_l2/config",
			"{ s: s, s: s, s: s, s: s, s: s, s: s, s: [ { s: s }, { s: s } ], "
			"s: s, s: s, s: O }",
			"name", "P1 current L2",
			"unique_id", "p1_current_l2",
			"device_class", "current",
			"state_class", "measurement",
			"unit_of_measurement", "A",
			"availability_mode", "all",
			"availability",
				"topic", "domoctopus/status",
				"topic", "domoctopus/p1/status",
			"state_topic", "home/meterkast/P1HA",
			"value_template", "{{ value_json.elec_current_l2 }}",
			"device", d->device);

	mq_publishj(d->m, "homeassistant/sensor/p1_current_l3/config",
			"{ s: s, s: s, s: s, s: s, s: s, s: s, s: [ { s: s }, { s: s } ], "
			"s: s, s: s, s: O }",
			"name", "P1 current L3",
			"unique_id", "p1_current_l3",
			"device_class", "current",
			"state_class", "measurement",
			"unit_of_measurement", "A",
			"availability_mode", "all",
			"availability",
				"topic", "domoctopus/status",
				"topic", "domoctopus/p1/status",
			"state_topic", "home/meterkast/P1HA",
			"value_template", "{{ value_json.elec_current_l3 }}",
			"device", d->device);

	for (int i = 0; i < sizeof(parse)/sizeof(*parse); i++) {
                parse[i].search_len = strlen(parse[i].search);
        }

	int first = 1;
	goto start;

	while (keep_running) {
		first = 1;
		if (interruptible_sleep(1000*backoff)) break;
		//sleep(backoff);
		if (backoff < 64) backoff <<= 1;
start:

		VERBOSE("opening connection");
		if ((fds->fd = open_serial_canon(d->cfg.serial_p1)) == -1)
			continue;
		VERBOSE("connection open");
		err_cnt = 0;	/* telegrams with a wrong checksum in a row */

		while (keep_running) {
			if (sizeof(buf) - buf_len == 0) {
				WARNING("buffer full, this should not happen");
				break;
			}

			ret = poll(fds, 1, 2000);
			if (ret == -1) {
				WARNING("error from poll: %s", strerror(errno));
				break;
			} else if (ret == 0) {
				WARNING("no data received from P1 port for 2 seconds");
				break;
			}

			if (!(fds->revents&POLLIN)) {
				WARNING("poll returned, but not with POLLIN..");
				break;
			}

			if ((ret = read(fds->fd, buf + buf_len, sizeof(buf) - buf_len)) == -1) {
				WARNING("read: %s", strerror(errno));
				break;
			}

			if (buf[buf_len] == '!' && buf_len == 0) {
				// the end of a telegram whose start we didn't see (or
				// threw away because it was broken): nothing to check
				SUBVERBOSE(LOG_P1, "end of a telegram without its start, ignored");
				first = 0;
			} else if (buf[buf_len] == '!') {

				clock_gettime(CLOCK_REALTIME_COARSE, &clock_realtime_coarse);
				time_ms = clock_realtime_coarse.tv_sec*1000 + clock_realtime_coarse.tv_nsec/1000000;
				if (buf_len + ret < sizeof(buf) - 1) {
	                                buf[buf_len+ret] = '\0';
					ret = sscanf(&buf[buf_len + 1], "%04X", &crc);
                                	if (ret == 1 && calc_crc16(buf, buf_len + 1) == crc) {
						SUBVERBOSE(LOG_P1, "%.*s", buf_len, buf);
						buf_len = 0;
						err_cnt = 0;
						json_t *out2 = json_object();
						if (!out2) {
							WARNING("unable to allocate empty json object");
							break;
						}
						int i;
						d->p1.valid = 1;
                                        	for (i = 0; i < sizeof(parse)/sizeof(parse[0]); i++) {
                                                	parse_t *p = &parse[i];
							char *ptr = p->value;
							char rmz[5]; // rmz is remove leading zeroes (used to multiply by thousand for power in and out; as specified by removedot member)
							if (!ptr) {
								if (p->optional) continue;
								WARNING("%s missing, incomplete telegram with valid CRC?", p->title);
								break;
							}
							//VERBOSE("%.*s", p->value_len, p->value);
							while (*ptr != p->after) {
								ptr++;
								if (ptr == p->value + p->value_len) {
									WARNING("character '%c' not found in %.*s", p->after, p->value_len, p->value);
									break;
								}
							}
							if (ptr == p->value + p->value_len) break;
							p->better_value_len = ptr - p->value;

							while (*(--ptr) != p->before) {
								if (ptr == p->value) {
									WARNING("character '%c' not found in %.*s", p->before, p->better_value_len, p->value);
									break;
								}
							}
							if (*ptr != p->before) break;

							p->better_value = (ptr++) + 1;
							p->better_value_len -= ptr - p->value;

							while(p->better_value_len >= 2) {
								if (p->better_value[0] == '0' && p->better_value[1] != '.') {
									p->better_value++;
									p->better_value_len--;
								} else break;
							}

							json_t *val;
							if (p->removedot) {
								assert(p->better_value_len <= 6);
								ptr = rmz;
								for (int j = 0; j < p->better_value_len; j++) {
									if (p->better_value[j] != '.') {
										assert(ptr - rmz < sizeof(rmz));
										*(ptr++) = p->better_value[j];
									}
								}
								ptr = rmz;
								while (*ptr == '0') {
									if (p->better_value_len - 1 > 1) {
										ptr++;
										p->better_value_len--;
									} else break;
								}
								val = json_stringn(ptr, p->better_value_len-1);
							} else {
								val = json_stringn(p->better_value, p->better_value_len);
							}

							if (!val) {
								WARNING("unable to allocate json string");
								break;
							}

							// we've got a NUL terminated string in as JSON
							// object, now parse it if a parser is available
							if (p->parse) {
								if ((p->parse)((void*)&d->p1 + p->offset, json_string_value(val), json_string_length(val))) d->p1.valid = 0;
							}

							if (json_object_set_new(out2, p->title, val) == -1) {
								WARNING("unable to add key to output json object");
								break;
							}


                                        	}
						//VERBOSE("energy_in_1=%lf", d->p1.energy_in_1);
						if (i != sizeof(parse)/sizeof(parse[0])) {
							json_decref(out2); // was leaked
							break; // break because of previous errors
						}
						mq_publishf(d->m, "domoctopus/p1/status", "online");
						mq_publishj(d->m, "home/meterkast/P1HA", "o", out2);

						// don't put values of a telegram that we
						// couldn't parse completely in the database
						if (!d->p1.valid) {
							WARNING("P1 telegram not parsed completely, not stored");
						} else {

						check_overcurrent(d, (double[]){ d->p1.current_l1,
								d->p1.current_l2, d->p1.current_l3 },
								MANGRID_P1_OVERCURRENT_L1, "P1");
						grid_p1(d, &d->p1);
						if (cvigas.device_id == 0) {
							cvigas.device_id = get_device_id(d, d->p1.gas_id);
						}
						if (cvi.device_id == 0) {
							cvi.device_id = get_device_id(d, d->p1.elec_id);
						}
						if (cvi.source_id == 0) {
							cvigas.source_id = cvi.source_id = get_source_id(d, "P1");
						}

						store_value(d, &energy_buy_n, time_ms, 1000*d->p1.energy_in_1);
						store_value(d, &energy_sell_n, time_ms, 1000*d->p1.energy_out_1);
						store_value(d, &energy_buy_d, time_ms, 1000*d->p1.energy_in_2);
						store_value(d, &energy_sell_d, time_ms, 1000*d->p1.energy_out_2);
						store_value(d, &power_buy_total, time_ms, d->p1.power_in);
						store_value(d, &power_sell_total, time_ms, d->p1.power_out);
						store_value(d, &power_buy_l1, time_ms, d->p1.power_in_l1);
						store_value(d, &power_sell_l1, time_ms, d->p1.power_out_l1);
						store_value(d, &current_l1, time_ms, d->p1.current_l1);
						store_value(d, &gas_buy, time_ms, 1000*d->p1.gas);
						if (p1_present("elec_current_l2")) {
							store_value(d, &power_buy_l2, time_ms, d->p1.power_in_l2);
							store_value(d, &power_sell_l2, time_ms, d->p1.power_out_l2);
							store_value(d, &current_l2, time_ms, d->p1.current_l2);
						}
						if (p1_present("elec_current_l3")) {
							store_value(d, &power_buy_l3, time_ms, d->p1.power_in_l3);
							store_value(d, &power_sell_l3, time_ms, d->p1.power_out_l3);
							store_value(d, &current_l3, time_ms, d->p1.current_l3);
						}

						} // d->p1.valid

						backoff = 1;
                                	} else {
						// first received buffer is often empty, silence this warning the first time
						if (first == 0) {
							WARNING("telegram received, checksum wrong %04x, expected checksum %04x on buffer of len %d", crc, calc_crc16(buf, buf_len + 1), buf_len);
                        				buf_len = 0;
							if (++err_cnt > 4) break; // reconnect
						}
					}
                        	} else {
					WARNING("telegram received, but not enough space for NUL terminator");
					buf_len = 0;
					break; // reconnect
				}
				first = 0;
                	} else if (buf[buf_len] == '/') {
				// the start of a telegram; if one was still busy, its
				// end ("!" + checksum) was lost: start over with this
				// one instead of mixing the two ("double entry?")
				if (buf_len > 0) {
					WARNING("new telegram before the end of the previous one, previous one discarded");
					memmove(buf, buf + buf_len, ret);
					buf_len = 0;
				}
                        	for (int i = 0; i < sizeof(parse)/sizeof(*parse); i++) {
                               		parse[i].value = NULL;
                                	parse[i].value_len = 0;
                        	}
                        	buf_len += ret;
			} else if (buf_len > 0) {
                        	parse_t *p;
                        	//printf("%d->%.*s<-\n", ret, ret, buf + buf_len);
                        	//printf("last char: %02x\n", (unsigned int)(*(buf + buf_len - 1)));
                        	//if (ret > 1) printf("last-1 char: %02x\n", (unsigned int)(*(buf + buf_len - 2)));
                        	char *base = buf + buf_len, *ptr;
				int matches = 0;
                        	buf_len += ret;
                        	ptr = strchr(base, '(');
				if (!ptr) continue;

        			for (int i = 0; i < sizeof(parse)/sizeof(*parse); i++) {
                			if (!strncmp(base, parse[i].search, parse[i].search_len)) {
						p = &parse[i];
						matches++;
                                		if (!p->value && !p->value_len) {
                                       			p->value = ptr;
                                       			p->value_len = buf + buf_len - ptr - 2;
                                		} else {
							WARNING("double entry? setting buf_len to zero");
                                        		buf_len = 0;
                                		}
					}
        			}

				/*
                        	if (ptr && (p = get_info(base))) {
                                	//printf("watching p=%p, at %.*s\n", p, ret, base);
                                	if (!p->value && !p->value_len) {
                                       		p->value = ptr;
                                       		p->value_len = buf + buf_len - ptr - 2;
                                	} else {
						WARNING("double entry? setting buf_len to zero");
                                        	buf_len = 0;
                                	}
                        	}
				*/
                	}
        	}

		mq_publishf(d->m, "domoctopus/p1/status", "offline");
		buf_len = 0;
		VERBOSE("closing connection");
		if (close(fds->fd) == -1)
			WARNING("closing serial port: %s", strerror(errno));
		VERBOSE("connection closed");
	}

	return NULL;
}

void *mqtt_thread(void *priv) {
	data_t *d = priv;

	verbose_set_thread_name("mqtt");

	//mosquitto_loop_forever(d->m, -1, 1);

	while (keep_running) mosquitto_loop(d->m, -1, 1);

	return NULL;
}

int parsetag(void *out, json_t *j, double factor) {
        json_error_t error;
        int ret = json_unpack_ex(j, &error, 0, "{s: [{s: i}]}", "val", "tag", out);

        if (ret) WARNING("unable to unpack JSON data on line %d and column %d "
                        "of format string: %s (%s)",
                        error.line, error.column, error.text, error.source);

        return ret;
}

static int printtag(int (*print)(void*, const char*, ...), void *priv, void *in, char *format) {
        int *t = in;
        return print(priv, "\"%d/%s\"", *t, sma_tag(*t));
}

static int parsedouble(void *out, json_t *j, double factor) {
        double in, *o = out;
        json_error_t error;
        json_t *val;
        int ret = json_unpack_ex(j, &error, 0, "{s: o}", "val", &val);

        if (ret) {
                WARNING("unable to unpack JSON data on line %d and column %d "
                        "of format string: %s (%s)",
                        error.line, error.column, error.text, error.source);
                return ret; // val is not initialized
        }

        if (json_is_number(val)) {
                in = json_number_value(val);
        } else if (json_is_null(val)) {
                in = 0;
        } else {
                WARNING("expected number or null as json value");
                return -1; // in is not initialized
        }

        *o = factor*in;

        return ret;
}

static int printdouble(int (*print)(void*, const char*, ...), void *priv, void *in, char *format) {
        double *d = in;
        return print(priv, format, *d);
}

static int parseint(void *out, json_t *j, double factor) {
        json_int_t *o = out;
        json_error_t error;
        json_t *val;
        int ret = json_unpack_ex(j, &error, 0, "{s: o}", "val", &val);

        if (ret) {
                WARNING("unable to unpack JSON data on line %d and column %d "
                        "of format string: %s (%s)",
                        error.line, error.column, error.text, error.source);
                return ret; // val is not initialized
        }

        if (json_is_integer(val)) {
                *o = json_integer_value(val);
        } else if (json_is_null(val)) {
                *o = 0;
        } else {
                ret = -1;
                WARNING("expected number or null as json value");
        }

        return ret;
}

static int printint(int (*print)(void*, const char*, ...), void *priv, void *in, char *format) {
        json_int_t *d = in;
        return print(priv, format, *d);
}

sma_io_t tag_io = {
        parsetag, printtag
};

sma_io_t double_io = {
        parsedouble, printdouble
};

sma_io_t int_io = {
        parseint, printint
};

#define INFO(a, b, c, ...) \
        { a, #b, #c, offsetof(inverter_t, c), ##__VA_ARGS__ }

#define NO_INFOS (sizeof(infos)/sizeof(infos[0]))
inverter_info_t infos[] = {
        INFO(SMA_ALL,       6800_08822000, device_type, 0, NULL, NULL, 0, &tag_io),
        INFO(SMA_ALL,       6800_00A21E00, serial_number, 0, NULL, "%" JSON_INTEGER_FORMAT, 1, &int_io),
        INFO(SMA_ALL,       6180_08214800, operation_health, 0, NULL, NULL, 0, &tag_io),
        INFO(SBAV41|SIXH13, 6180_08412800, operation_opstt, 0, NULL, NULL, 0, &tag_io),
        INFO(SBAV41|SIXH13, 6182_08412B00, operation_runstt, 0, NULL, NULL, 0, &tag_io),
        INFO(SBAV41|SIXH13, 6180_08416900, operation_rstrlokstt, 0, NULL, NULL, 0, &tag_io),
        INFO(SMA_PV,        6180_08416400, operation_griswstt, 0, NULL, NULL, 0, &tag_io),
        INFO(SMA_PV,        6180_08416500, operation_drtstt, 0, NULL, NULL, 0, &tag_io),
        INFO(SBAV41,        6180_08414C00, operation_inverter_health, 0, NULL, NULL, 0, &tag_io),
        INFO(SBAV41,        6182_08412A00, operation_standbystt, 0, NULL, NULL, 0, &tag_io),
        INFO(SMA_ALL,       6180_08414900, operation_evtmsg, 0, NULL, NULL, 0, &tag_io),
        INFO(SMA_ALL,       6180_08414A00, operation_evtprio, 0, NULL, NULL, 0, &tag_io),
        INFO(SMA_ALL,       6180_08414B00, operation_evtdsc, 0, NULL, NULL, 0, &tag_io),
        INFO(SMA_ALL,       6100_00418000, operation_evtno, 0, NULL, "%" JSON_INTEGER_FORMAT, 1, &int_io),
        INFO(SMA_PV,        6102_40254E00, isolation_flta, 0, "A", "%.3lf", 0.001, &double_io),
        INFO(SMA_PV,        6102_00254F00, isolation_leakris, 0, "kΩ", "%.2lf", 0.01, &double_io),
        INFO(SMA_ALL,       6400_00260100, total_energy_out, 0, "kWh", "%.3lf", 0.001, &double_io),
        INFO(SIXH13,        6400_00461F00, total_energy_in, 0, "kWh", "%.3lf", 0.001, &double_io),
        INFO(SBAV41|SBVL40, 6100_0046C200, total_power, 0, "W", "%.0lf", 1, &double_io),
        INFO(SIXH13,        6100_40263F00, total_power, 0, "W", "%.0lf", 1, &double_io),
        INFO(SBAV41|SIXH13, 6100_40265F00, total_reactive, 0, "VAr", "%.0lf", 1, &double_io),
        INFO(SMA_ALL,       6100_00465700, grid_freq, 0, "Hz", "%.2lf", 0.01, &double_io),
        INFO(SBAV41,        6180_08465A00, grid_pfext, 0, NULL, NULL, 0, &tag_io),
        INFO(SMA_PV,        6380_40251E00, solar_A.power, 0, "W", "%.0lf", 1, &double_io),
        INFO(SMA_PV,        6380_40451F00, solar_A.voltage, 0, "V", "%.2lf", 0.01, &double_io),
        INFO(SMA_PV,        6380_40452100, solar_A.current, 0, "A", "%.3lf", 0.001, &double_io),
        INFO(SBAV41,        6380_40251E00, solar_B.power, 1, "W", "%.0lf", 1,  &double_io),
        INFO(SBAV41,        6380_40451F00, solar_B.voltage, 1, "V", "%.2lf", 0.01, &double_io),
        INFO(SBAV41,        6380_40452100, solar_B.current, 1, "A", "%.3lf", 0.001, &double_io),
        INFO(SMA_ALL,       6100_40465300, l1.current, 0, "A", "%.3lf", 0.001, &double_io),
        INFO(SMA_ALL,       6100_00464800, l1.voltage, 0, "V", "%.2lf", 0.01, &double_io),
        INFO(SMA_ALL,       6100_40464000, l1.power, 0, "W", "%.0lf", 1, &double_io),
        INFO(SMA_ALL,       6100_40465400, l2.current, 0, "A", "%.3lf", 0.001, &double_io),
        INFO(SMA_ALL,       6100_00464900, l2.voltage, 0, "V", "%.2lf", 0.01, &double_io),
        INFO(SMA_ALL,       6100_40464100, l2.power, 0, "W", "%.0lf", 1, &double_io),
        INFO(SMA_ALL,       6100_40465500, l3.current, 0, "A", "%.3lf", 0.001, &double_io),
        INFO(SMA_ALL,       6100_00464A00, l3.voltage, 0, "V", "%.2lf", 0.01, &double_io),
        INFO(SMA_ALL,       6100_40464200, l3.power, 0, "W", "%.0lf", 1, &double_io),
        INFO(SIXH13,        6102_40633E00, inverter_temp, 0, "°C", "%.1lf", 0.1, &double_io),
        INFO(SIXH13,        6102_40633400, transformer_temp, 0, "°C", "%.1lf", 0.1, &double_io),
        INFO(SIXH13,        6100_40495B00, battery_temp, 0, "°C", "%.1lf", 0.1, &double_io),
        INFO(SIXH13,        6100_00295A00, battery_soc, 0, "%", "%.0lf", 1, &double_io),
        INFO(SIXH13,        6100_00495C00, battery_voltage, 0, "V", "%.2lf", .01, &double_io),
        INFO(SIXH13,        6100_40495D00, battery_current, 0, "A", "%.3lf", .001, &double_io),
        INFO(SIXH13,        6100_00493300, battery_rcv, 0, "V", "%.2lf", .01, &double_io),
        INFO(SIXH13,        6180_08495E00, battery_opstt, 0, NULL, NULL, 0, &tag_io),
        INFO(SIXH13,        6182_08434C00, digital_input, 0, NULL, NULL, 0, &tag_io),
        INFO(SMA_ALL,       6180_0846A600, grid_connection, 0, NULL, NULL, 0, &tag_io),
        INFO(SIXH13,        6180_0846A700, grid_status, 0, NULL, NULL, 0, &tag_io),
	INFO(SIXH13,        6400_00492600, battery_chrg_in, 0, "Ah", "%.0lf", 1, &double_io),
	INFO(SIXH13,        6400_00492700, battery_chrg_out, 0, "Ah", "%.0lf", 1, &double_io),
};

void build_request(inverter_t *i) {
        i->request = json_array();
        if (!i->request) FATAL("out of memory error");

        for (int j = 0; j < NO_INFOS; j++) {
                inverter_info_t *n = &infos[j];
                if (!(n->flags&i->target) || n->index != 0) continue;
                json_t *s = json_string(n->id);
                if (!s) FATAL("out of memory error");

                if (json_array_append(i->request, s) == -1)
                        FATAL("out of memory error");
        }
}

int print_smajson(bufout_t *b, inverter_t *i) {
        const char *sep = "";

        if (bprint(b, "{") == -1) return -1;

        for (int j = 0; j < NO_INFOS; j++) {
                inverter_info_t *n = &infos[j];
                if (!(n->flags&i->target)) continue;
                if (bprint(b, "%s\"%s\": ", sep, n->name) == -1) return -1;
                sep = ",";
                if ((n->io->print)(bprint, b, (void*)i + n->offset, n->format) == -1) return -1;
        }

        if (bprint(b, "}") == -1) return -1;

        return 0;
}

/* the transformer temperature of a Sunny Island after new data: a
 * plausible value (trafo.c), a warning when the reading becomes suspect,
 * domoctopus/<name>/transformer when something changes and once a minute */
#define TRAFO_SLAVES_FRESH	60	/* s: the slaves send every 2.5 s */
#define TRAFO_STOPPED_W		200	/* W: the cluster does nothing */
#define TRAFO_AMBIENT_FRESH	1800	/* s, an older ambient sensor doesn't count */
#define TRAFO_MODEL_SAVE	1800	/* s between storing the thermal models */

/* the state of one transformer filter as published */
/* the thermal model of a transformer, for MQTT and the status page */
static json_t *trafo_model_json(const trafo_t *f) {
	const trafo_heat_t *h = &f->heat;

	return json_pack("{s: b, s: I, s: f, s: f, s: f, s: f, s: f, s: f, s: o, s: o, s: f, s: f}",
			"ready", trafo_heat_ready(f), "windows", (json_int_t)h->n,
			"capacity", round(h->C), "loss_idle", round(10*h->th[0])/10,
			"loss_per_kva2", round(1e7*h->th[1])/10, "conductance", round(100*h->th[2])/100,
			"conductance_fan", round(100*h->th[3])/100,
			"tau_min", round(h->C/(h->th[2] + h->th[3]*h->fan)/60),
			"temperature", isfinite(h->T) && trafo_heat_ready(f) ? json_real(round(10*h->T)/10) : json_null(),
			"steady", isfinite(trafo_heat_steady(f)) ? json_real(round(10*trafo_heat_steady(f))/10) : json_null(),
			"va", round(h->va), "fan", round(100*h->fan));
}

static void trafo_publish(data_t *d, const char *topic, const trafo_t *f, double raw, double ref,
		int stop) {
	json_t *j = json_pack("{s: f, s: f, s: b, s: o, s: I, s: o, s: o, s: b, s: o}",
			"raw", round(10*raw)/10, "value", round(10*f->value)/10,
			"suspect", f->suspect, "reason", f->suspect ? json_string(f->reason) : json_null(),
			"jumps", (json_int_t)f->jumps,
			"slaves", isnan(ref) ? json_null() : json_real(round(10*ref)/10),
			"offset", f->offset_n >= TRAFO_OFFSET_N ? json_real(round(10*f->offset)/10) : json_null(),
			"false_stop", stop, "model", trafo_model_json(f));
	if (j) mq_publishj(d->m, topic, "o", j);
}

/* the last day of the transformer temperatures for the status page
 * (transformer.json): per unit (0 the master, 1.. the slaves) per minute
 * the lowest and highest reading, the plausible value at its end and
 * whether the reading was suspect; and the jumps; under trafo_mutex of
 * the battery inverter */
#define TRAFO_HIST_STEP		60	/* s */
#define TRAFO_HIST_N		1440	/* a day */
#define TRAFO_JUMPS_MAX		512

static struct {
	long long t[1 + CLUSTER_SLAVES][TRAFO_HIST_N];	/* unix time of the minute, 0: empty */
	float rmin[1 + CLUSTER_SLAVES][TRAFO_HIST_N], rmax[1 + CLUSTER_SLAVES][TRAFO_HIST_N];
	float value[1 + CLUSTER_SLAVES][TRAFO_HIST_N];
	float inv[1 + CLUSTER_SLAVES][TRAFO_HIST_N];	/* the inverter (heat sink), NAN: none */
	float model[1 + CLUSTER_SLAVES][TRAFO_HIST_N];	/* the thermal model, NAN: none */
	float fan[1 + CLUSTER_SLAVES][TRAFO_HIST_N];	/* the blower, the most in the minute (%) */
	char suspect[1 + CLUSTER_SLAVES][TRAFO_HIST_N];
	struct {
		double t;	/* unix time */
		int unit;
		float from, to;
	} jumps[TRAFO_JUMPS_MAX];
	int jn, jnext;		/* jumps kept, the next one to overwrite */
	long long since;	/* unix time of the first reading */
	/* for the database (transformer.sql): the minute in progress per
	 * unit; finished minutes and jumps waiting to be stored */
	long long cur[1 + CLUSTER_SLAVES];
	struct {
		long long m;
		int unit, suspect;
		float rmin, rmax, value, inv, model, fan;
	} qmin[2*(1 + CLUSTER_SLAVES)];
	int nqmin;
	struct {
		double t;
		int unit;
		float from, to;
	} qjump[16];
	int nqjump;
} trafo_hist;

/* unix time with fractions */
static double wall_d(void) {
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return tv.tv_sec + tv.tv_usec/1e6;
}

/* a reading raw of unit u at wall time now (a filter f after it, the
 * reading before it prev, jumps before it) */
static void trafo_hist_add(int u, double now, double raw, double prev, long prev_jumps, const trafo_t *f,
		double inv) {
	long long m = (long long)now - (long long)now%TRAFO_HIST_STEP;
	int k = (m/TRAFO_HIST_STEP)%TRAFO_HIST_N;

	if (raw == 0) return;	/* a dropout, ignored by the filter too */
	if (!trafo_hist.since) trafo_hist.since = m;
	// a new minute: the last one is finished, for the database
	if (trafo_hist.cur[u] && trafo_hist.cur[u] != m) {
		int pk = (trafo_hist.cur[u]/TRAFO_HIST_STEP)%TRAFO_HIST_N;
		if (trafo_hist.t[u][pk] == trafo_hist.cur[u] && trafo_hist.nqmin < (int)(sizeof(trafo_hist.qmin)/
					sizeof(trafo_hist.qmin[0]))) {
			int q = trafo_hist.nqmin++;
			trafo_hist.qmin[q].m = trafo_hist.cur[u];
			trafo_hist.qmin[q].unit = u;
			trafo_hist.qmin[q].rmin = trafo_hist.rmin[u][pk];
			trafo_hist.qmin[q].rmax = trafo_hist.rmax[u][pk];
			trafo_hist.qmin[q].value = trafo_hist.value[u][pk];
			trafo_hist.qmin[q].suspect = trafo_hist.suspect[u][pk];
			trafo_hist.qmin[q].inv = trafo_hist.inv[u][pk];
			trafo_hist.qmin[q].model = trafo_hist.model[u][pk];
			trafo_hist.qmin[q].fan = trafo_hist.fan[u][pk];
		}
	}
	trafo_hist.cur[u] = m;
	if (trafo_hist.t[u][k] != m) {
		trafo_hist.t[u][k] = m;
		trafo_hist.rmin[u][k] = trafo_hist.rmax[u][k] = raw;
		trafo_hist.suspect[u][k] = 0;
		trafo_hist.inv[u][k] = NAN;
		trafo_hist.model[u][k] = NAN;
		trafo_hist.fan[u][k] = 0;
	}
	if (isfinite(inv) && inv != 0) trafo_hist.inv[u][k] = inv;
	trafo_hist.model[u][k] = trafo_heat_ready(f) ? f->heat.T : NAN;
	if (100*f->heat.fan > trafo_hist.fan[u][k]) trafo_hist.fan[u][k] = round(100*f->heat.fan);
	if (raw < trafo_hist.rmin[u][k]) trafo_hist.rmin[u][k] = raw;
	if (raw > trafo_hist.rmax[u][k]) trafo_hist.rmax[u][k] = raw;
	trafo_hist.value[u][k] = f->value;
	trafo_hist.suspect[u][k] |= f->suspect;
	if (f->jumps > prev_jumps) {
		trafo_hist.jumps[trafo_hist.jnext].t = now;
		trafo_hist.jumps[trafo_hist.jnext].unit = u;
		trafo_hist.jumps[trafo_hist.jnext].from = prev;
		trafo_hist.jumps[trafo_hist.jnext].to = raw;
		trafo_hist.jnext = (trafo_hist.jnext + 1)%TRAFO_JUMPS_MAX;
		if (trafo_hist.jn < TRAFO_JUMPS_MAX) trafo_hist.jn++;
		if (trafo_hist.nqjump < (int)(sizeof(trafo_hist.qjump)/sizeof(trafo_hist.qjump[0]))) {
			int q = trafo_hist.nqjump++;
			trafo_hist.qjump[q].t = now;
			trafo_hist.qjump[q].unit = u;
			trafo_hist.qjump[q].from = prev;
			trafo_hist.qjump[q].to = raw;
		}
	}
}

/* the finished minutes and the jumps into the database (transformer.sql);
 * not under trafo_mutex; a minute twice (a restart): lowest of the lowest,
 * highest of the highest */
static void trafo_hist_store(data_t *d, inverter_t *b) {
	static int failed;
	typeof(trafo_hist.qmin) qmin;
	typeof(trafo_hist.qjump) qjump;
	int nqmin, nqjump, bad = 0;

	pthread_mutex_lock(&b->trafo_mutex);
	nqmin = trafo_hist.nqmin;
	nqjump = trafo_hist.nqjump;
	memcpy(qmin, trafo_hist.qmin, sizeof(qmin));
	memcpy(qjump, trafo_hist.qjump, sizeof(qjump));
	trafo_hist.nqmin = trafo_hist.nqjump = 0;
	pthread_mutex_unlock(&b->trafo_mutex);
	if (!nqmin && !nqjump) return;

	for (int q = 0; q < nqmin; q++) {
		long long unit = qmin[q].unit, sus = qmin[q].suspect;
		double lo = qmin[q].rmin, hi = qmin[q].rmax, val = qmin[q].value, inv = qmin[q].inv;
		double model = qmin[q].model, fan = qmin[q].fan;
		my_bool inv_null = isnan(inv), model_null = isnan(model);
		MYSQL_BIND p[9] = {
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &qmin[q].m },
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &unit },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &lo },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &hi },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &val },
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &sus },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &inv, .is_null = &inv_null },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &model, .is_null = &model_null },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &fan },
		};
		if (do_mysql_query(d, NULL, "INSERT INTO transformer_minute ( tm_minute, tm_unit, "
					"tm_raw_min, tm_raw_max, tm_value, tm_suspect, tm_inv, tm_model, tm_fan ) "
					"VALUES ( ?, ?, ?, ?, ?, ?, ?, ?, ? ) ON DUPLICATE KEY UPDATE tm_raw_min = LEAST(tm_raw_min, "
					"VALUES(tm_raw_min)), tm_raw_max = GREATEST(tm_raw_max, VALUES(tm_raw_max)), "
					"tm_value = VALUES(tm_value), tm_suspect = GREATEST(tm_suspect, "
					"VALUES(tm_suspect)), tm_inv = COALESCE(VALUES(tm_inv), tm_inv), "
					"tm_model = COALESCE(VALUES(tm_model), tm_model), "
					"tm_fan = GREATEST(COALESCE(tm_fan, 0), VALUES(tm_fan))", p) < 0) bad = 1;
	}
	for (int q = 0; q < nqjump; q++) {
		long long unit = qjump[q].unit;
		double from = qjump[q].from, to = qjump[q].to;
		MYSQL_BIND p[4] = {
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &qjump[q].t },
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &unit },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &from },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &to },
		};
		if (do_mysql_query(d, NULL, "INSERT IGNORE INTO transformer_jump ( tj_time, tj_unit, "
					"tj_from, tj_to ) VALUES ( ?, ?, ?, ? )", p) < 0) bad = 1;
	}
	if (bad && !failed) WARNING("transformer: unable to store the temperatures per minute "
			"(transformer.sql, the columns tm_inv, tm_model and tm_fan too): the history of the status "
			"page starts at "
			"a restart");
	else if (!bad && failed) VERBOSE("transformer: the temperatures per minute are stored again");
	failed = bad;
}

/* the history from the database, for the minutes not in memory (before a
 * restart) */
typedef struct trafo_row_s {
	long long m, unit, suspect;
	double t, rmin, rmax, value, from, to, inv, model, fan;
	my_bool inv_null, model_null, fan_null;
	json_t *rows;
} trafo_row_t;

static void trafo_min_row(void *priv) {
	trafo_row_t *r = priv;

	json_array_append_new(r->rows, json_pack("[I, I, f, f, f, I, o, o, o]", (json_int_t)r->m,
				(json_int_t)r->unit, r->rmin, r->rmax, r->value, (json_int_t)r->suspect,
				r->inv_null ? json_null() : json_real(r->inv),
				r->model_null ? json_null() : json_real(r->model),
				r->fan_null ? json_null() : json_real(r->fan)));
}

static void trafo_jump_row(void *priv) {
	trafo_row_t *r = priv;

	json_array_append_new(r->rows, json_pack("[f, I, f, f]", r->t, (json_int_t)r->unit,
				r->from, r->to));
}

/* transformer.json: the last day per minute, oldest first: from the
 * database (transformer.sql), what is in memory goes before it (the
 * minute in progress, or no database) */
#define TRAFO_UNITS	(1 + CLUSTER_SLAVES)
static const char *trafo_unit_name(int u) {
	return u ? (u == 1 ? "slave 1" : "slave 2") : "master";
}

static json_t *trafo_hist_json(data_t *d) {
	inverter_t *b = d->battery;
	long long now = time(NULL), last = now - now%TRAFO_HIST_STEP;
	long long first = last - (TRAFO_HIST_N - 1)*(long long)TRAFO_HIST_STEP, since = 0;
	json_t *units = json_array(), *jumps = json_array(), *j, *row;
	static double rmin[TRAFO_UNITS][TRAFO_HIST_N], rmax[TRAFO_UNITS][TRAFO_HIST_N], val[TRAFO_UNITS][TRAFO_HIST_N];
	static double inv[TRAFO_UNITS][TRAFO_HIST_N], model[TRAFO_UNITS][TRAFO_HIST_N], fan[TRAFO_UNITS][TRAFO_HIST_N];
	static trafo_t tf[TRAFO_UNITS];	/* copies, under the mutex below */
	static int sus[TRAFO_UNITS][TRAFO_HIST_N];
	static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;	/* the arrays above */
	trafo_row_t r = { 0 };
	MYSQL_BIND pfirst[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &first } };
	MYSQL_BIND mres[9] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.m },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.unit },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.rmin },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.rmax },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.value },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.suspect },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.inv, .is_null = &r.inv_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.model, .is_null = &r.model_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.fan, .is_null = &r.fan_null },
	};
	MYSQL_BIND jres[4] = {
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.t },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.unit },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.from },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.to },
	};
	json_t *dbmin = json_array(), *dbjump = json_array();
	int min_ok, jump_ok;
	double db_last_jump = 0;
	size_t x;

	if (!b || !b->trafo_topic) {
		json_decref(units); json_decref(jumps); json_decref(dbmin); json_decref(dbjump);
		return json_pack("{s: s}", "error", "no transformer temperatures "
				"(a Sunny Island 6.0H/8.0H as the battery inverter)");
	}
	r.rows = dbmin;
	min_ok = !do_mysql_query_rows(d, mres, "SELECT tm_minute, tm_unit, tm_raw_min, tm_raw_max, "
			"tm_value, tm_suspect, tm_inv, tm_model, tm_fan FROM transformer_minute WHERE tm_minute >= ?", pfirst,
			trafo_min_row, &r);
	r.rows = dbjump;
	jump_ok = !do_mysql_query_rows(d, jres, "SELECT tj_time, tj_unit, tj_from, tj_to FROM "
			"transformer_jump WHERE tj_time >= ? ORDER BY tj_time", pfirst, trafo_jump_row, &r);

	pthread_mutex_lock(&mutex);
	for (int u = 0; u < TRAFO_UNITS; u++) for (int k = 0; k < TRAFO_HIST_N; k++) {
		rmin[u][k] = rmax[u][k] = val[u][k] = inv[u][k] = model[u][k] = fan[u][k] = NAN;
		sus[u][k] = 0;
	}
	if (min_ok) json_array_foreach(dbmin, x, row) {
		long long m = json_integer_value(json_array_get(row, 0)), u = json_integer_value(json_array_get(row, 1));
		long long k = (m - first)/TRAFO_HIST_STEP;
		if (u < 0 || u >= TRAFO_UNITS || k < 0 || k >= TRAFO_HIST_N) continue;
		rmin[u][k] = json_number_value(json_array_get(row, 2));
		rmax[u][k] = json_number_value(json_array_get(row, 3));
		val[u][k] = json_number_value(json_array_get(row, 4));
		inv[u][k] = json_is_number(json_array_get(row, 6)) ? json_number_value(json_array_get(row, 6)) : NAN;
		model[u][k] = json_is_number(json_array_get(row, 7)) ? json_number_value(json_array_get(row, 7)) : NAN;
		fan[u][k] = json_is_number(json_array_get(row, 8)) ? json_number_value(json_array_get(row, 8)) : NAN;
		sus[u][k] = json_integer_value(json_array_get(row, 5));
	}
	pthread_mutex_lock(&b->trafo_mutex);
	tf[0] = b->trafo;
	for (int k = 0; k < CLUSTER_SLAVES; k++) tf[1 + k] = b->trafo_slave[k];
	for (int u = 0; u < TRAFO_UNITS; u++) for (long long m = first; m <= last; m += TRAFO_HIST_STEP) {
		int k = (m/TRAFO_HIST_STEP)%TRAFO_HIST_N, i = (m - first)/TRAFO_HIST_STEP;
		if (trafo_hist.t[u][k] != m) continue;
		rmin[u][i] = trafo_hist.rmin[u][k];
		rmax[u][i] = trafo_hist.rmax[u][k];
		val[u][i] = trafo_hist.value[u][k];
		inv[u][i] = trafo_hist.inv[u][k];
		model[u][i] = trafo_hist.model[u][k];
		fan[u][i] = trafo_hist.fan[u][k];
		sus[u][i] = trafo_hist.suspect[u][k];
	}
	// the jumps: the database's, then those in memory after its last one
	if (jump_ok) json_array_foreach(dbjump, x, row) {
		double t = json_number_value(json_array_get(row, 0));
		long long u = json_integer_value(json_array_get(row, 1));
		if (u < 0 || u >= TRAFO_UNITS) continue;
		if (t > db_last_jump) db_last_jump = t;
		json_array_append_new(jumps, json_pack("{s: f, s: s, s: f, s: f}", "t", round(t),
					"unit", trafo_unit_name(u),
					"from", round(10*json_number_value(json_array_get(row, 2)))/10,
					"to", round(10*json_number_value(json_array_get(row, 3)))/10));
	}
	for (int n = 0; n < trafo_hist.jn; n++) {
		int k = (trafo_hist.jnext - trafo_hist.jn + n + TRAFO_JUMPS_MAX)%TRAFO_JUMPS_MAX;
		if (trafo_hist.jumps[k].t < first || (jump_ok && trafo_hist.jumps[k].t <= db_last_jump + 1e-3))
			continue;
		json_array_append_new(jumps, json_pack("{s: f, s: s, s: f, s: f}",
					"t", round(trafo_hist.jumps[k].t),
					"unit", trafo_unit_name(trafo_hist.jumps[k].unit),
					"from", round(10*trafo_hist.jumps[k].from)/10,
					"to", round(10*trafo_hist.jumps[k].to)/10));
	}
	pthread_mutex_unlock(&b->trafo_mutex);
	json_decref(dbmin);
	json_decref(dbjump);

	for (int u = 0; u < TRAFO_UNITS; u++) {
		json_t *jmin = json_array(), *jmax = json_array(), *jval = json_array(), *jsus = json_array();
		json_t *jinv = json_array(), *jmod = json_array(), *jfan = json_array();
		int any = 0;
		if (u && !b->trafo_slave_topic[u - 1]) continue;
		for (int i = 0; i < TRAFO_HIST_N; i++) {
			if (isnan(val[u][i])) {
				json_array_append_new(jmin, json_null());
				json_array_append_new(jmax, json_null());
				json_array_append_new(jval, json_null());
				json_array_append_new(jinv, json_null());
				json_array_append_new(jmod, json_null());
				json_array_append_new(jfan, json_null());
				json_array_append_new(jsus, json_integer(0));
				continue;
			}
			if (!since || first + i*TRAFO_HIST_STEP < since) since = first + i*TRAFO_HIST_STEP;
			any = 1;
			json_array_append_new(jmin, json_real(round(10*rmin[u][i])/10));
			json_array_append_new(jmax, json_real(round(10*rmax[u][i])/10));
			json_array_append_new(jval, json_real(round(10*val[u][i])/10));
			json_array_append_new(jinv, isnan(inv[u][i]) ? json_null() : json_real(round(10*inv[u][i])/10));
			json_array_append_new(jmod, isnan(model[u][i]) ? json_null() : json_real(round(10*model[u][i])/10));
			json_array_append_new(jfan, isnan(fan[u][i]) ? json_null() : json_integer(lround(fan[u][i])));
			json_array_append_new(jsus, json_integer(sus[u][i]));
		}
		if (!any && u) {
			json_decref(jmin); json_decref(jmax); json_decref(jval); json_decref(jsus); json_decref(jinv);
			json_decref(jmod); json_decref(jfan);
			continue;
		}
		json_array_append_new(units, json_pack("{s: s, s: o, s: o, s: o, s: o, s: o, s: o, s: o, s: o}",
					"name", trafo_unit_name(u),
					"raw_min", jmin, "raw_max", jmax, "value", jval, "suspect", jsus, "inverter", jinv,
					"model", jmod, "fan", jfan, "params", trafo_model_json(&tf[u])));
	}
	pthread_mutex_unlock(&mutex);
	j = json_pack("{s: s, s: I, s: I, s: i, s: I, s: b, s: o, s: o, s: f, s: f}", "inverter", b->name,
			"now", (json_int_t)now, "from", (json_int_t)first, "step", TRAFO_HIST_STEP,
			"since", (json_int_t)since, "stored", min_ok && jump_ok, "units", units, "jumps", jumps,
			"jump", d->cfg.trafo.jump, "jump_seconds", d->cfg.trafo.jump_dt);
	return j;
}

/* a reading of a slave is usable as a reference: fresh and plausible */
static int trafo_slave_ref(inverter_t *i, int k, double now, double *v) {
	if (!i->slave_tr_when[k] || now - i->slave_tr_when[k] >= TRAFO_SLAVES_FRESH) return 0;
	// its own filter not (yet) running: the raw reading, as before
	if (!i->trafo_slave[k].init) {
		*v = i->slave_tr[k];
		return 1;
	}
	if (i->trafo_slave[k].suspect) return 0;
	*v = i->trafo_slave[k].value;
	return 1;
}

/* the air around the inverters (transformer "ambient"), NAN: not known */
static double trafo_ambient(data_t *d) {
	sensor_t *s = d->cfg.trafo_ambient;
	double t = NAN;

	if (!s) return NAN;
	pthread_mutex_lock(&d->mutex);
	if (s->valid && !s->offline && monotonic_s() - s->when <= TRAFO_AMBIENT_FRESH) t = s->temp;
	pthread_mutex_unlock(&d->mutex);
	return t;
}

/* the learned thermal models in the database (transformer.sql:
 * transformer_model), so a restart doesn't learn from the prior again */
typedef struct trafo_model_row_s {
	long long unit, n;
	double cap, a, b, g, gf;
	char p[512];
	unsigned long p_len;
	inverter_t *i;
	int got;
} trafo_model_row_t;

static void trafo_model_row(void *priv) {
	trafo_model_row_t *r = priv;
	trafo_t *f;
	double P[16], scale;
	char *s, *e;
	int k = 0;

	if (r->unit < 0 || r->unit > CLUSTER_SLAVES || !(r->cap > 0)) return;
	f = r->unit ? &r->i->trafo_slave[r->unit - 1] : &r->i->trafo;
	r->p[r->p_len < sizeof(r->p) ? r->p_len : sizeof(r->p) - 1] = '\0';
	for (s = r->p; k < 16; s = *e == ',' ? e + 1 : e) {
		P[k] = strtod(s, &e);
		if (e == s) break;
		k++;
	}
	// another mass in the configuration: the same temperatures, other watts
	scale = f->heat.C/r->cap;
	for (int x = 0; x < k; x++) P[x] *= scale*scale;
	// 9 numbers: stored before the blower was in the model (gf < 0)
	trafo_heat_set(f, scale*r->a, scale*r->b, scale*r->g, r->gf >= 0 ? scale*r->gf : NAN,
			k == 16 || k == 9 ? P : NULL, k, r->n);
	r->got++;
}

static void trafo_model_load(data_t *d, inverter_t *i) {
	static trafo_model_row_t r;
	MYSQL_BIND res[8] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.unit },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.cap },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.a },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.b },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.g },
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = r.p, .buffer_length = sizeof(r.p) - 1,
			.length = &r.p_len },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.n },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.gf },
	};

	memset(&r, 0, sizeof(r));
	r.i = i;
	pthread_mutex_lock(&i->trafo_mutex);
	if (do_mysql_query_rows(d, res, "SELECT tmo_unit, tmo_capacity, tmo_a, tmo_b, tmo_g, tmo_p, tmo_n, "
				"COALESCE(tmo_gf, -1) FROM transformer_model", NULL, trafo_model_row, &r))
		WARNING("transformer: no table transformer_model (transformer.sql): the thermal model "
				"learns again from the start after every restart");
	pthread_mutex_unlock(&i->trafo_mutex);
	if (r.got) VERBOSE("transformer: the thermal model of %d transformers from the database", r.got);
}

static void trafo_model_save(data_t *d, inverter_t *i) {
	trafo_heat_t h[1 + CLUSTER_SLAVES];
	long long stored = time(NULL);

	pthread_mutex_lock(&i->trafo_mutex);
	h[0] = i->trafo.heat;
	for (int k = 0; k < CLUSTER_SLAVES; k++) h[1 + k] = i->trafo_slave[k].heat;
	pthread_mutex_unlock(&i->trafo_mutex);
	for (int u = 0; u <= CLUSTER_SLAVES; u++) {
		char p[512];
		unsigned long plen;
		long long unit = u, n = h[u].n;
		size_t l = 0;
		if (!h[u].n || (u && !i->trafo_slave_topic[u - 1])) continue;
		for (int x = 0; x < 16; x++)
			l += snprintf(p + l, sizeof(p) - l, "%s%.6g", x ? "," : "", h[u].P[x/4][x%4]);
		plen = strlen(p);
		MYSQL_BIND b[9] = {
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &unit },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &h[u].C },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &h[u].th[0] },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &h[u].th[1] },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &h[u].th[2] },
			{ .buffer_type = MYSQL_TYPE_STRING, .buffer = p, .buffer_length = plen, .length = &plen },
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &n },
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &stored },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &h[u].th[3] },
		};
		if (do_mysql_query(d, NULL, "REPLACE INTO transformer_model ( tmo_unit, tmo_capacity, tmo_a, "
					"tmo_b, tmo_g, tmo_p, tmo_n, tmo_stored, tmo_gf ) VALUES ( ?, ?, ?, ?, ?, ?, "
					"?, ?, ? )", b) < 0)
			return;	/* the load said so already */
	}
}

static void trafo_check(data_t *d, inverter_t *i) {
	double raw, power, now = monotonic_d(), sum = 0, slaves, v, inv, va[1 + CLUSTER_SLAVES], amb;
	int n = 0, r, stop, changed;
	trafo_t f;
	static double saved;

	if (!saved && i == d->battery) {
		trafo_model_load(d, i);
		saved = now;
	}
	pthread_mutex_lock(&i->mutex);
	raw = i->transformer_temp;
	power = i->total_power;
	inv = i->inverter_temp;
	// the apparent power per unit: the master on L1, slave 1 on L2,
	// slave 2 on L3 (a three phase cluster)
	va[0] = i->l1.voltage*i->l1.current;
	va[1] = i->l2.voltage*i->l2.current;
	va[2] = i->l3.voltage*i->l3.current;
	pthread_mutex_unlock(&i->mutex);
	amb = trafo_ambient(d);

	pthread_mutex_lock(&i->trafo_mutex);
	trafo_load(&i->trafo, now, va[0], amb);
	for (int k = 0; k < CLUSTER_SLAVES; k++)
		if (trafo_slave_ref(i, k, now, &v)) {
			sum += v;
			n++;
		}
	slaves = n ? sum/n : NAN;
	{
		double prev = i->trafo.raw;
		long pj = i->trafo.jumps;
		r = trafo_update(&i->trafo, now, raw, slaves);
		trafo_fan(&i->trafo, raw, inv);	/* the unit's own reading */
		if (i == d->battery) trafo_hist_add(0, wall_d(), raw, prev, pj, &i->trafo, inv);
	}
	// a suspect high reading with the cluster doing nothing: the Sunny
	// Island (which uses the raw reading) has probably stopped on it
	stop = i->trafo.suspect && raw >= i->trafo.p.stop && fabs(power) < TRAFO_STOPPED_W;
	changed = r || stop != i->trafo_false_stop;
	i->trafo_false_stop = stop;
	f = i->trafo;
	pthread_mutex_unlock(&i->trafo_mutex);

	if (r == 1) WARNING("%s: transformer temperature %.1f degrees C is not plausible (%s), "
			"%s %.1f", i->name, raw, f.reason, isnan(slaves) ? "holding" : "from the slaves:",
			f.value);
	else if (r == -1) VERBOSE("%s: transformer temperature plausible again: %.1f degrees C "
			"(%ld jumps so far)", i->name, raw, f.jumps);
	if (changed && stop) WARNING("%s: the cluster probably stopped on a false transformer "
			"temperature (reading %.1f, plausible %.1f degrees C)", i->name, raw, f.value);

	// the first one at once (the monotonic clock may still be below 60)
	if (changed || !i->trafo_published || now - i->trafo_published >= 60) {
		i->trafo_published = now;
		trafo_publish(d, i->trafo_topic, &f, raw, slaves, stop);
	}

	// the slaves: a new reading from the CAN bus, against the master
	// (its plausible value) and the other slave
	for (int k = 0; k < CLUSTER_SLAVES; k++) {
		double sraw, ref;
		int sr, sstop, schanged;
		trafo_t sf;

		if (!i->trafo_slave_topic[k]) continue;
		pthread_mutex_lock(&i->trafo_mutex);
		if (!i->slave_tr_when[k] || i->slave_tr_when[k] == i->slave_tr_used[k] ||
				now - i->slave_tr_when[k] >= TRAFO_SLAVES_FRESH) {
			pthread_mutex_unlock(&i->trafo_mutex);
			continue;
		}
		i->slave_tr_used[k] = i->slave_tr_when[k];
		sraw = i->slave_tr[k];
		sum = 0;
		n = 0;
		if (i->trafo.init && !i->trafo.suspect) {
			sum += i->trafo.value;
			n++;
		}
		if (trafo_slave_ref(i, 1 - k, now, &v)) {
			sum += v;
			n++;
		}
		ref = n ? sum/n : NAN;
		trafo_load(&i->trafo_slave[k], now, va[1 + k], amb);
		{
			double prev = i->trafo_slave[k].raw;
			long pj = i->trafo_slave[k].jumps;
			sr = trafo_update(&i->trafo_slave[k], now, sraw, ref);
			trafo_fan(&i->trafo_slave[k], sraw, i->slave_inv[k]);
			if (i == d->battery) trafo_hist_add(1 + k, wall_d(), sraw, prev, pj, &i->trafo_slave[k],
					i->slave_inv[k]);
		}
		sstop = i->trafo_slave[k].suspect && sraw >= i->trafo_slave[k].p.stop && fabs(power) < TRAFO_STOPPED_W;
		schanged = sr || sstop != i->trafo_slave_false_stop[k];
		i->trafo_slave_false_stop[k] = sstop;
		sf = i->trafo_slave[k];
		pthread_mutex_unlock(&i->trafo_mutex);

		if (sr == 1) WARNING("%s slave %d: transformer temperature %.1f degrees C is not "
				"plausible (%s), %s %.1f", i->name, k + 1, sraw, sf.reason,
				isnan(ref) ? "holding" : "from the others:", sf.value);
		else if (sr == -1) VERBOSE("%s slave %d: transformer temperature plausible again: "
				"%.1f degrees C (%ld jumps so far)", i->name, k + 1, sraw, sf.jumps);
		if (schanged && sstop) WARNING("%s: the cluster probably stopped on a false "
				"transformer temperature of slave %d (reading %.1f, plausible %.1f "
				"degrees C)", i->name, k + 1, sraw, sf.value);
		if (schanged || !i->trafo_slave_published[k] || now - i->trafo_slave_published[k] >= 60) {
			i->trafo_slave_published[k] = now;
			trafo_publish(d, i->trafo_slave_topic[k], &sf, sraw, ref, sstop);
		}
	}
	if (i == d->battery) trafo_hist_store(d, i);
	if (i == d->battery && now - saved >= TRAFO_MODEL_SAVE) {
		trafo_model_save(d, i);
		saved = now;
	}
}

/* any of the units stopped on a false reading (the master or a slave);
 * under trafo_mutex */
static int trafo_any_false_stop(const inverter_t *i) {
	int stop = i->trafo_false_stop;
	for (int k = 0; k < CLUSTER_SLAVES; k++) stop |= i->trafo_slave_false_stop[k];
	return stop;
}

/* Home Assistant: the plausible transformer temperature and the state of
 * the sensor */
static void trafo_discovery(data_t *d, const char *topic, const char *unit, const char *label) {
	char config[160], uid[96], name[128];

	snprintf(uid, sizeof(uid), "%s_transformer_plausible", unit);
	snprintf(name, sizeof(name), "%s transformer temperature (plausible)", label);
	snprintf(config, sizeof(config), "homeassistant/sensor/%s/config", uid);
	mq_publishj(d->m, config, "{ s: s, s: s, s: s, s: s, s: s, s: s, s: s, s: s, s: i, s: O }",
			"name", name, "state_topic", topic,
			"availability_topic", "domoctopus/status", "unique_id", uid,
			"device_class", "temperature", "state_class", "measurement",
			"unit_of_measurement", "°C", "value_template", "{{ value_json.value }}",
			"expire_after", 180, "device", d->device);
	snprintf(uid, sizeof(uid), "%s_transformer_sensor", unit);
	snprintf(name, sizeof(name), "%s transformer sensor", label);
	snprintf(config, sizeof(config), "homeassistant/sensor/%s/config", uid);
	mq_publishj(d->m, config, "{ s: s, s: s, s: s, s: s, s: s, s: s, s: i, s: O }",
			"name", name, "state_topic", topic,
			"availability_topic", "domoctopus/status", "unique_id", uid,
			"icon", "mdi:thermometer-alert",
			"value_template", "{{ ('suspect: ' ~ value_json.reason) if value_json.suspect "
				"else ('ok (' ~ value_json.jumps ~ ' jumps)') }}",
			"expire_after", 180, "device", d->device);
	snprintf(uid, sizeof(uid), "%s_transformer_false_stop", unit);
	snprintf(name, sizeof(name), "%s stopped on a false transformer temperature", label);
	snprintf(config, sizeof(config), "homeassistant/binary_sensor/%s/config", uid);
	mq_publishj(d->m, config, "{ s: s, s: s, s: s, s: s, s: s, s: s, s: i, s: O }",
			"name", name, "state_topic", topic,
			"availability_topic", "domoctopus/status", "unique_id", uid,
			"device_class", "problem",
			"value_template", "{{ 'ON' if value_json.false_stop else 'OFF' }}",
			"expire_after", 180, "device", d->device);
}

/* Home Assistant: the plausible transformer temperature and the state of
 * the sensor, of the master and the slaves */
static void on_trafo_init(data_t *d, void *priv) {
	inverter_t *inv = priv;
	char unit[64], label[96];

	trafo_discovery(d, inv->trafo_topic, inv->name, inv->name);
	for (int k = 0; k < CLUSTER_SLAVES; k++) {
		if (!inv->trafo_slave_topic[k]) continue;
		snprintf(unit, sizeof(unit), "%s_slave%d", inv->name, k + 1);
		snprintf(label, sizeof(label), "%s slave %d", inv->name, k + 1);
		trafo_discovery(d, inv->trafo_slave_topic[k], unit, label);
	}
}

/* our own retained state comes back: nothing to do */
static void on_trafo_state(data_t *d, const struct mosquitto_message *msg, void *priv) {
}

void smajson_loop(curl_t *c, inverter_t *i, data_t *d, int *backoff) {
	char output[2048];
	common_value_info_t cvi = {
		.expiry_ms = 3000
	};
	value_info_t solar_energy = { .c = &cvi, .exponent = 3, .quantity = "solar energy", .unit = "kWh" };
	value_info_t discharge_energy = { .c = &cvi, .exponent = 3, .quantity = "discharge energy", .unit = "kWh" };
	value_info_t charge_in = { .c = &cvi, .exponent = 0, .quantity = "battery charge in", .unit = "Ah" };
	value_info_t charge_out = { .c = &cvi, .exponent = 0, .quantity = "battery charge out", .unit = "Ah" };
	value_info_t charge_energy = { .c = &cvi, .exponent = 3, .quantity = "charge energy", .unit = "kWh" };
	value_info_t battery_voltage = { .c = &cvi, .exponent = 2, .quantity = "battery voltage", .unit = "V" };
	value_info_t battery_rcv = { .c = &cvi, .exponent = 2, .quantity = "battery rcv", .unit = "V" };
	value_info_t battery_current = { .c = &cvi, .exponent = 3, .quantity = "battery current", .unit = "A" };
	value_info_t battery_temperature = { .c = &cvi, .exponent = 1, .quantity = "battery temperature", .unit = "℃" };
	value_info_t inverter_temperature = { .c = &cvi, .exponent = 1, .quantity = "inverter temperature", .unit = "℃" };
	value_info_t transformer_temperature = { .c = &cvi, .exponent = 1, .quantity = "transformer temperature", .unit = "℃" };
	value_info_t solar_power_l1 = { .c = &cvi, .exponent = 0, .quantity = "solar power L1", .unit = "W" };
	value_info_t solar_power_l2 = { .c = &cvi, .exponent = 0, .quantity = "solar power L2", .unit = "W" };
	value_info_t solar_power_l3 = { .c = &cvi, .exponent = 0, .quantity = "solar power L3", .unit = "W" };
	value_info_t solar_power_total = { .c = &cvi, .exponent = 0, .quantity = "solar power total", .unit = "W" };
	value_info_t battery_power_l1 = { .c = &cvi, .exponent = 0, .quantity = "battery power L1", .unit = "W" };
	value_info_t battery_power_l2 = { .c = &cvi, .exponent = 0, .quantity = "battery power L2", .unit = "W" };
	value_info_t battery_power_l3 = { .c = &cvi, .exponent = 0, .quantity = "battery power L3", .unit = "W" };
	value_info_t battery_power_total = { .c = &cvi, .exponent = 0, .quantity = "battery power total", .unit = "W" };
	value_info_t grid_connection = { .c = &cvi, .exponent = 0, .quantity = "grid connection", .unit = "SMATAG" };
	value_info_t operation_health = { .c  = &cvi, .exponent = 0, .quantity = "operation health", .unit = "SMATAG" };
	value_info_t grid_frequency = { .c = &cvi, .exponent = 2, .quantity = "frequency", .unit = "Hz" };
	uint64_t time_ms;
	json_t *j;

	goto start;

	while (keep_running) {
		if (interruptible_sleep(2000)) return;
start:

		bufout_t b = {
                        .buf = output,
                        .length = 0,
                        .size = sizeof(output)
                };

		if (!(j = jcurl(c, "/dyn/getValues.json", "{ s: [], s: O }", "destDev", "keys", i->request))) return;

		json_t *result;

		if (!mq_unpackj(j, "/dyn/getValues.json",
					"{ s: o }", "result", &result)) {
			json_decref(j);
			return;
		}

		if (!(result = json_vofe(result))) {
			WARNING("unexpected structure of data from /dyn/getValues.json");
			json_decref(j);
			return;
		}

		pthread_mutex_lock(&i->mutex);

		clock_gettime(CLOCK_REALTIME_COARSE, &i->clock_realtime_coarse);
		time_ms = i->clock_realtime_coarse.tv_sec*1000 + i->clock_realtime_coarse.tv_nsec/1000000;

                for (int k = 0; k < NO_INFOS; k++) {
                        inverter_info_t *n = &infos[k];
                        if (!(n->flags&i->target)) continue;
                        json_t *data = json_object_get(result, n->id);
                        if (!data) {
                                WARNING("unable to find %s (%s) in json from inverter", n->name, n->id);
				pthread_mutex_unlock(&i->mutex);
				json_decref(j);
                                return;
                        }
			// this used to unlock and decref here and then again in
			// the next if, a double unlock and a double free
			if (!(data = json_vofe(data))) {
                                WARNING("expected enclosing dummy object not found in %s (%s)", n->name, n->id);
				pthread_mutex_unlock(&i->mutex);
				json_decref(j);
                                return;
                        }
                        data = json_array_get(data, n->index);
                        if (!data) {
                                WARNING("expected element %lu of expected enclosing array not found in %s (%s)", n->index, n->name, n->id);
				pthread_mutex_unlock(&i->mutex);
				json_decref(j);
                                return;
                        }

                        //json_dumpf(data, stdout, JSON_REAL_PRECISION(10));
                        //printf("\n");

                        if ((n->io->parse)((void*)i + n->offset, data, n->factor)) {
                                WARNING("unable to parse %s (%s)", n->name, n->id);
				pthread_mutex_unlock(&i->mutex);
				json_decref(j);
                                return;
                        }
                }

		json_decref(j);

		if (cvi.device_id == 0) {
			char buffer[32];
			snprintf(buffer, 32, "SMA%lld", i->serial_number);
			cvi.device_id = get_device_id(d, buffer);
		}

		if (cvi.source_id == 0) {
			cvi.source_id = get_source_id(d, "AJAX");
		}

		if (i->target&SMA_PV) {
			store_value(d, &solar_energy, time_ms, lround(1000*i->total_energy_out));
			store_value(d, &solar_power_l1, time_ms, i->l1.power);
			store_value(d, &solar_power_l2, time_ms, i->l2.power);
			store_value(d, &solar_power_l3, time_ms, i->l3.power);
			store_value(d, &solar_power_total, time_ms, i->total_power);
		} else if (i->target&SMA_BAT) {
			store_value(d, &discharge_energy, time_ms, lround(1000*i->total_energy_out));
			store_value(d, &charge_energy, time_ms, lround(1000*i->total_energy_in));
			store_value(d, &charge_in, time_ms, i->battery_chrg_in);
			store_value(d, &charge_out, time_ms, i->battery_chrg_out);
			store_value(d, &battery_rcv, time_ms, 100*i->battery_rcv);
			store_value(d, &battery_voltage, time_ms, 100*i->battery_voltage);
			store_value(d, &battery_current, time_ms, 1000*i->battery_current);
			store_value(d, &battery_temperature, time_ms, 10*i->battery_temp);
			store_value(d, &transformer_temperature, time_ms, 10*i->transformer_temp);
			store_value(d, &inverter_temperature, time_ms, 10*i->inverter_temp);
			store_value(d, &battery_power_l1, time_ms, i->l1.power);
			store_value(d, &battery_power_l2, time_ms, i->l2.power);
			store_value(d, &battery_power_l3, time_ms, i->l3.power);
			store_value(d, &battery_power_total, time_ms, i->total_power);
			store_value(d, &grid_frequency, time_ms, 100*i->grid_freq);
		}
		store_value(d, &grid_connection, time_ms, i->grid_connection);
		store_value(d, &operation_health, time_ms, i->operation_health);

		if (print_smajson(&b, i)) {
			pthread_mutex_unlock(&i->mutex);
			return;
		}
		i->data_when = monotonic_d();
		pthread_mutex_unlock(&i->mutex);
		if (i->trafo_topic) trafo_check(d, i);

		*backoff = 1;

		mq_publishf(d->m, i->status_topic, "online");
		mq_publishf(d->m, i->data_topic, "%s", output);

	}
}

void smajson_common(curl_t *c, inverter_t *i, data_t *d) {
	int backoff = 1;
	json_t *j;

	// emit warnings until success or the user gives up
	while (curl_init(c, i->url)) {
		if (interruptible_sleep(1000*backoff)) return;
		if (backoff < 64) backoff <<= 1;
	}

	backoff = 1;

	build_request(i);

	goto start;
	while (keep_running) {
		int ret;
		if (interruptible_sleep(1000*backoff)) break;

		if (backoff < 64) backoff <<= 1;


		if ((ret = curl_url_set(c->url, CURLUPART_QUERY, "", 0))
				!= CURLUE_OK) {
			WARNING("curl_url_set(CURLUPART_QUERY, \"\", 0): %s",
                                curl_url_strerror(ret));
			continue;
		}

start:

		int available;
		if (!(j = jcurl(c, "/dyn/sessionCheck.json", "{}"))) continue;

		if (!mq_unpackj(j, "/dyn/sessionCheck.json",
					"{ s: { s: i } }", "result",
					"cntFreeSess", &available)) {
			json_decref(j);
			continue;
		}

        	json_decref(j);

		if (available == 0) {
			WARNING("no session available to login to, retry in %d seconds", backoff);
			continue;
		}

		// try to log in
		if (!(j = jcurl(c, "/dyn/login.json", "{ s: s, s: s }", "right", i->right, "pass", i->password))) continue;

		char *sid;
		if (!mq_unpackj(j,  "/dyn/login.json", "{s: { s: s } }", "result", "sid", &sid)) {
			WARNING("unable to get session id, login failed");
			json_decref(j);
			continue;
		}
		VERBOSE("got session id %s", sid);

		char query[64];
		ret = snprintf(query, sizeof(query), "sid=%s", sid);

		if (ret >= sizeof(query)) {
			WARNING("buffer too small for session id");
			json_decref(j);
			continue;
		}

		if ((ret = curl_url_set(c->url, CURLUPART_QUERY, query, 0)) != CURLUE_OK) {
			WARNING("curl_url_set(CURLUPART_QUERY, \"%s\"): %s", query, curl_url_strerror(ret));
			json_decref(j);
			continue;
		}

		json_decref(j);

		smajson_loop(c, i, d, &backoff);
		mq_publishf(d->m, i->status_topic, "offline");

		VERBOSE("and logout");

		if (!(j = jcurl(c, "/dyn/logout.json", "{}"))) continue;
		json_decref(j);

		VERBOSE("sucessfully logged out");
	}

	curl_cleanup(c);
}

void *inverter_thread(void *priv) {
	inverter_t *i = priv;
	curl_t c;

	verbose_set_thread_name(i->name);

	smajson_common(&c, i, &data);

	return NULL;
}

/* the beamer (beamer.h): a Hitachi projector on a serial port, its mains on
 * a relay. Its own thread talks to it: the commands from MQTT (a queue),
 * the power sequence (mains on, settle, Power on, warming up; Power off,
 * cooling down, mains off: never the mains off while the lamp is lit or
 * cooling down), and the polling (the power state and the error while it
 * has mains, every setting while it is on). domoctopus/beamer/state (JSON,
 * retained) has everything; domoctopus/beamer/<id>/set the commands */
#define BEAMER_TOPIC		"domoctopus/beamer"
#define BEAMER_STATE		BEAMER_TOPIC "/state"
#define BEAMER_SET		BEAMER_TOPIC "/+/set"
#define BEAMER_RAW_RESULT	BEAMER_TOPIC "/raw/result"
#define BEAMER_QUEUE		32
#define BEAMER_MAXCTL		128
#define BEAMER_REPLY_S		0.8	/* the projector answers in tens of ms */
#define BEAMER_GAP_MS		40	/* the manual: at least 40 ms after a reply */
#define BEAMER_TRIES		3	/* 15h: not understood, send it again */
#define BEAMER_SENT_FRESH	15	/* s: what was sent to the relay counts before the board reports it */
#define BEAMER_RECENT		24	/* the exchanges on the status page (the same ones counted) */

/* a command and its reply (or what the beamer said by itself) */
typedef struct beamer_recent_s {
	time_t t;			/* unix, the last one */
	int count;
	char cmd[64], sent[40], reply[100], result[32];
} beamer_recent_t;

enum { BQ_POWER, BQ_SELECT, BQ_VALUE, BQ_BUTTON, BQ_RAW };
enum { BSEQ_NONE, BSEQ_ON_MAINS, BSEQ_ON_COOL, BSEQ_ON_WARM, BSEQ_OFF, BSEQ_OFF_COOL };

typedef struct beamer_cmd_s {
	int what;			/* BQ_* */
	int ctl;			/* index in bm_controls */
	int arg;			/* power 0/1, the option's code, the value wanted */
	uint8_t raw[5];			/* BQ_RAW: action, type (2), setting code (2, low first) */
} beamer_cmd_t;

static struct {
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	beamer_cmd_t q[BEAMER_QUEUE];
	int qn;
	/* what the thread knows (under mutex) */
	int port_ok;			/* the serial port is open */
	char port_error[160];
	int mains;			/* -1 unknown */
	int answering;
	int power;			/* -1 unknown, BM_POWER_* */
	int seq;			/* BSEQ_* */
	char problem[200];
	int have[BEAMER_MAXCTL];	/* a value of its last Get */
	int failed[BEAMER_MAXCTL];	/* its last Get: can't (1Ch) */
	unsigned raw[BEAMER_MAXCTL];
	long sent, naks, timeouts, fails;
	int port_failed;		/* a read or write failed: reopen */
	time_t last_answer;		/* monotonic */
	char *published;		/* the last state JSON */
	beamer_recent_t recent[BEAMER_RECENT];	/* the newest first */
	int nrecent;
} bmr = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, .mains = -1, .power = -1 };

static int beamer_open(const config_t *c, char *err, size_t size) {
	struct termios t;
	int fd = open(c->beamer_device, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);

	if (fd < 0) {
		snprintf(err, size, "%s: %s", c->beamer_device, strerror(errno));
		return -1;
	}
	if (tcgetattr(fd, &t)) {
		snprintf(err, size, "%s: tcgetattr: %s", c->beamer_device, strerror(errno));
		close(fd);
		return -1;
	}
	cfmakeraw(&t);
	t.c_cflag &= ~(CSTOPB | PARENB | CRTSCTS | HUPCL);
	t.c_cflag |= CLOCAL | CREAD | (c->beamer_rtscts ? CRTSCTS : 0);
	t.c_cc[VMIN] = 0;
	t.c_cc[VTIME] = 0;
	if (cfsetspeed(&t, B19200) || tcsetattr(fd, TCSANOW, &t)) {
		snprintf(err, size, "%s: 19200 8N1: %s", c->beamer_device, strerror(errno));
		close(fd);
		return -1;
	}
	tcflush(fd, TCIOFLUSH);
	return fd;
}

/* bytes as hex ("1D 01 00"), with the text when there is any */
static void beamer_hex(char *out, size_t size, const uint8_t *b, int n) {
	size_t o = 0;
	int text = 0;

	out[0] = '\0';
	for (int i = 0; i < n && o + 4 < size; i++) {
		o += snprintf(out + o, size - o, "%s%02X", i ? " " : "", b[i]);
		if (isalpha(b[i])) text = 1;
	}
	if (text && o + 6 < size) {
		o += snprintf(out + o, size - o, " (\"");
		for (int i = 0; i < n && o + 3 < size; i++) out[o++] = isprint(b[i]) ? b[i] : '.';
		snprintf(out + o, size - o, "\")");
	}
}

/* into the log (Beamer debug) and the recent ones: the same command with
 * the same reply counted, moved to the front */
static void beamer_record(const char *cmd, const char *sent, const char *reply, const char *result) {
	beamer_recent_t r = { .t = time(NULL), .count = 1 };
	int k;

	SUBVERBOSE(LOG_BEAMER, "beamer: %s%s%s -> %s (%s)", cmd, *sent ? ": " : "", sent, *reply ? reply : "nothing", result);
	snprintf(r.cmd, sizeof(r.cmd), "%s", cmd);
	snprintf(r.sent, sizeof(r.sent), "%s", sent);
	snprintf(r.reply, sizeof(r.reply), "%s", reply);
	snprintf(r.result, sizeof(r.result), "%s", result);
	pthread_mutex_lock(&bmr.mutex);
	for (k = 0; k < bmr.nrecent; k++)
		if (!strcmp(bmr.recent[k].cmd, r.cmd) && !strcmp(bmr.recent[k].reply, r.reply) &&
				!strcmp(bmr.recent[k].result, r.result)) break;
	if (k < bmr.nrecent) r.count = bmr.recent[k].count + 1;
	else if (bmr.nrecent < BEAMER_RECENT) k = bmr.nrecent++;
	else k = BEAMER_RECENT - 1;
	memmove(bmr.recent + 1, bmr.recent, k*sizeof(*bmr.recent));
	bmr.recent[0] = r;
	pthread_mutex_unlock(&bmr.mutex);
}

/* what the beamer said by itself (the test output at power on, ...) */
static void beamer_drain(int fd) {
	uint8_t b[64];
	int n = 0;
	ssize_t r;
	char hex[100];

	while (n < (int)sizeof(b) && (r = read(fd, b + n, sizeof(b) - n)) > 0) n += r;
	if (!n) return;
	beamer_hex(hex, sizeof(hex), b, n);
	beamer_record("(by itself)", "", hex, "ignored");
	tcflush(fd, TCIFLUSH);		/* more than that: gone */
}

/* one command: its reply (BM_ACK, BM_DATA, BM_FAIL: *value), BM_NAK (not
 * understood BEAMER_TRIES times), -1 no answer, -2 the port failed */
static int beamer_io(int fd, int action, const uint8_t type[2], uint16_t code, unsigned *value) {
	uint8_t p[BM_PACKET], buf[64];

	char cmd[64], sent[40], hex[100], result[32];

	bm_packet(p, action, type, code);
	bm_describe(cmd, sizeof(cmd), action, type, code);
	beamer_hex(sent, sizeof(sent), p, BM_PACKET);
	for (int attempt = 0; attempt < BEAMER_TRIES; attempt++) {
		int n = 0, used, r = BM_MORE;
		size_t off = 0;
		double until = monotonic_d() + 0.3;

		beamer_drain(fd);		/* the test output of the projector */
		bmr.sent++;
		while (off < BM_PACKET) {	/* with RTS/CTS and no power: it doesn't go */
			ssize_t w = write(fd, p + off, BM_PACKET - off);
			if (w > 0) {
				off += w;
				continue;
			}
			if (w < 0 && errno != EAGAIN && errno != EINTR) return bmr.port_failed = 1, -2;
			if (monotonic_d() > until) {
				tcflush(fd, TCOFLUSH);
				bmr.timeouts++;
				beamer_record(cmd, sent, "", "can't send (no CTS)");
				return -1;
			}
			poll(&(struct pollfd){ .fd = fd, .events = POLLOUT }, 1, 50);
		}
		until = monotonic_d() + BEAMER_REPLY_S;
		while ((r = bm_reply(buf, n, &used, value)) == BM_MORE) {
			double left = until - monotonic_d();
			struct pollfd pf = { .fd = fd, .events = POLLIN };
			if (left <= 0) break;
			int pr = poll(&pf, 1, (int)(left*1000) + 1);
			if (pr < 0 && errno != EINTR) return bmr.port_failed = 1, -2;
			if (pr <= 0) continue;
			if (!(pf.revents & POLLIN) && (pf.revents & (POLLERR | POLLHUP | POLLNVAL)))
				return bmr.port_failed = 1, -2;
			ssize_t rd = read(fd, buf + n, sizeof(buf) - n);
			if (rd < 0 && errno != EAGAIN && errno != EINTR) return bmr.port_failed = 1, -2;
			if (rd > 0) n += rd;
			if (n == (int)sizeof(buf)) {	/* test output: keep the end */
				memmove(buf, buf + n - 2, 2);
				n = 2;
			}
		}
		beamer_hex(hex, sizeof(hex), buf, n);
		switch (r) {
		case BM_MORE: snprintf(result, sizeof(result), "no answer"); break;
		case BM_ACK: snprintf(result, sizeof(result), "done"); break;
		case BM_NAK: snprintf(result, sizeof(result), "not understood"); break;
		case BM_FAIL: snprintf(result, sizeof(result), "refused (%04X)", *value); break;
		case BM_DATA: snprintf(result, sizeof(result), "data %u", *value); break;
		}
		beamer_record(cmd, sent, hex, result);
		usleep(BEAMER_GAP_MS*1000);
		if (r == BM_MORE) {
			bmr.timeouts++;
			return -1;
		}
		if (r == BM_NAK) {
			bmr.naks++;
			continue;
		}
		if (r == BM_FAIL) bmr.fails++;
		return r;
	}
	return BM_NAK;
}

/* the mains: what the board reports (what was just sent first), 1 without
 * a relay, -1 unknown */
static board_value_t *board_value(board_t *b, const char *sub);
static int beamer_mains(data_t *d) {
	config_t *c = &d->cfg;
	relay_t *r = &c->beamer_relay;
	int on = -1;
	char sub[16];

	if (!c->beamer_has_relay) return 1;
	pthread_mutex_lock(&d->mutex);
	if (r->sent && monotonic_s() - r->sent_when < BEAMER_SENT_FRESH) on = r->sent == r->active;
	else if (r->board) {
		snprintf(sub, sizeof(sub), "r%d", r->channel);
		board_value_t *v = board_value(r->board, sub);
		if (v && v->value) on = !strcasecmp(v->value, r->active) ? 1 : !strcasecmp(v->value, r->inactive) ? 0 : -1;
	}
	if (on < 0 && r->sent) on = r->sent == r->active;
	pthread_mutex_unlock(&d->mutex);
	return on;
}

static void beamer_relay(data_t *d, int on) {
	if (!d->cfg.beamer_has_relay) return;
	pthread_mutex_lock(&d->mutex);
	set_relay(d, &d->cfg.beamer_relay, on);
	pthread_mutex_unlock(&d->mutex);
	VERBOSE("beamer: mains %s", on ? "on" : "off");
}

/* a Get of control k into bmr; the reply */
static int beamer_get(int fd, int k) {
	unsigned v = 0;
	int r = beamer_io(fd, BM_GET, bm_controls[k].type, 0, &v);

	pthread_mutex_lock(&bmr.mutex);
	if (r == BM_DATA) {
		bmr.have[k] = 1;
		bmr.failed[k] = 0;
		bmr.raw[k] = v;
	} else if (r == BM_FAIL) {
		bmr.have[k] = 0;
		bmr.failed[k] = 1;
	}
	if (r == BM_DATA || r == BM_FAIL || r == BM_ACK) {
		bmr.answering = 1;
		bmr.last_answer = monotonic_s();
	} else if (r == -1) bmr.answering = 0;
	if (bm_controls[k].kind == BM_POWER && r == BM_DATA) bmr.power = v;
	pthread_mutex_unlock(&bmr.mutex);
	return r;
}

/* the power state: BM_POWER_*, -1 no answer */
static int beamer_power(int fd) {
	return beamer_get(fd, 0) == BM_DATA ? (int)bmr.raw[0] : -1;
}

static void beamer_problem(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void beamer_problem(const char *fmt, ...) {
	va_list ap;
	char p[200] = "";

	if (fmt) {
		va_start(ap, fmt);
		vsnprintf(p, sizeof(p), fmt, ap);
		va_end(ap);
	}
	pthread_mutex_lock(&bmr.mutex);
	int changed = strcmp(p, bmr.problem);
	snprintf(bmr.problem, sizeof(bmr.problem), "%s", p);
	pthread_mutex_unlock(&bmr.mutex);
	if (changed && *p) WARNING("beamer: %s", p);
}

static const char *beamer_state_name(int mains, int port_ok, int answering, int power, int seq) {
	switch (seq) {
	case BSEQ_ON_MAINS: return "switching on";
	case BSEQ_ON_COOL: return "cooling down (then on)";
	case BSEQ_ON_WARM: return "warming up";
	case BSEQ_OFF: return "switching off";
	case BSEQ_OFF_COOL: return "cooling down";
	}
	if (mains == 0) return "no mains";
	if (!port_ok) return "no serial port";
	if (!answering) return mains < 0 ? "not answering (mains unknown)" : "not answering";
	switch (power) {
	case BM_POWER_OFF: return "standby";
	case BM_POWER_ON: return "on";
	case BM_POWER_COOL: return "cooling down";
	}
	return "unknown";
}

/* the state JSON: everything (under bmr.mutex) */
static json_t *beamer_json_locked(void) {
	const char *pw[] = { "standby", "on", "cooling down" };
	json_t *j = json_pack("{s: s, s: o, s: b, s: b, s: o, s: o, s: s?, s: {s: I, s: I, s: I, s: I}}",
			"state", beamer_state_name(bmr.mains, bmr.port_ok, bmr.answering, bmr.power, bmr.seq),
			"mains", bmr.mains < 0 ? json_null() : bmr.mains ? json_true() : json_false(),
			"port", bmr.port_ok, "answering", bmr.answering,
			"power", bmr.power >= 0 && bmr.power <= 2 && bmr.answering ? json_string(pw[bmr.power]) : json_null(),
			"port_error", bmr.port_ok || !bmr.port_error[0] ? json_null() : json_string(bmr.port_error),
			"problem", bmr.problem[0] ? bmr.problem : NULL,
			"counts", "sent", (json_int_t)bmr.sent, "not understood", (json_int_t)bmr.naks,
			"no answer", (json_int_t)bmr.timeouts, "refused", (json_int_t)bmr.fails);
	for (int k = 1; k < bm_ncontrols; k++) {
		const bm_control_t *c = &bm_controls[k];
		json_t *v = json_null();
		if (c->kind == BM_BUTTON) continue;
		if (bmr.have[k] && bmr.answering) {
			if (c->options) {
				const bm_option_t *o = bm_option_by_code(c, bmr.raw[k]);
				char unknown[16];
				snprintf(unknown, sizeof(unknown), "0x%02X", bmr.raw[k]);
				v = json_string(o ? o->name : unknown);
			} else v = json_integer(bm_value(c, bmr.raw[k]));
		}
		json_object_set_new(j, c->id, v);
	}
	return j;
}

static void beamer_publish(data_t *d, int force) {
	pthread_mutex_lock(&bmr.mutex);
	json_t *j = beamer_json_locked();
	char *s = json_dumps(j, JSON_COMPACT | JSON_SORT_KEYS);
	int same = s && bmr.published && !strcmp(s, bmr.published);
	if (s && !same) {
		free(bmr.published);
		bmr.published = strdup(s);
	}
	pthread_mutex_unlock(&bmr.mutex);
	json_decref(j);
	if (s && (!same || force)) mq_publishs(d->m, BEAMER_STATE, s);
	free(s);
}

static json_t *beamer_status_json(void) {
	pthread_mutex_lock(&bmr.mutex);
	json_t *j = beamer_json_locked(), *recent = json_array();
	for (int k = 0; k < bmr.nrecent; k++) {
		beamer_recent_t *r = &bmr.recent[k];
		json_array_append_new(recent, json_pack("{s: I, s: i, s: s, s: s, s: s, s: s}", "t", (json_int_t)r->t,
					"count", r->count, "command", r->cmd, "sent", r->sent, "reply", r->reply,
					"result", r->result));
	}
	json_object_set_new(j, "recent", recent);
	pthread_mutex_unlock(&bmr.mutex);
	return j;
}

/* a value: step with Increment/Decrement until it is there (or doesn't
 * change: its limit) */
static void beamer_value(int fd, int k, int want) {
	const bm_control_t *c = &bm_controls[k];
	int cur, steps = 0;

	if (beamer_get(fd, k) != BM_DATA) {
		beamer_problem("%s: no value to start from", c->name);
		return;
	}
	cur = bm_value(c, bmr.raw[k]);
	while (cur != want && steps++ < 512 && keep_running) {
		int r = beamer_io(fd, cur < want ? BM_INC : BM_DEC, c->type, 0, &(unsigned){ 0 });
		if (r != BM_ACK || beamer_get(fd, k) != BM_DATA) {
			beamer_problem("%s: %s at %d", c->name, r == BM_FAIL ? "refused" : "no answer", cur);
			return;
		}
		int now = bm_value(c, bmr.raw[k]);
		if (now == cur) {
			VERBOSE("beamer: %s stops at %d (wanted %d)", c->name, cur, want);
			return;
		}
		cur = now;
	}
	VERBOSE("beamer: %s %d", c->name, cur);
}

/* a command from the queue (not the power, that is the sequence) */
static void beamer_command(data_t *d, int fd, const beamer_cmd_t *q) {
	const bm_control_t *c = &bm_controls[q->ctl];
	unsigned v = 0;
	int r;

	switch (q->what) {
	case BQ_SELECT:
		r = beamer_io(fd, BM_SET, c->type, q->arg, &v);
		if (r != BM_ACK) beamer_problem("%s %s: %s", c->name, bm_option_by_code(c, q->arg)->name,
				r == BM_FAIL ? "refused" : "no answer");
		else VERBOSE("beamer: %s %s", c->name, bm_option_by_code(c, q->arg)->name);
		beamer_get(fd, q->ctl);
		break;
	case BQ_VALUE:
		beamer_value(fd, q->ctl, q->arg);
		break;
	case BQ_BUTTON:
		r = beamer_io(fd, c->action, c->type, c->code, &v);
		if (r != BM_ACK) beamer_problem("%s: %s", c->name, r == BM_FAIL ? "refused" : "no answer");
		else VERBOSE("beamer: %s", c->name);
		break;
	case BQ_RAW: {
		uint8_t t[2] = { q->raw[1], q->raw[2] };
		const char *names[] = { "no answer", "", "done", "not understood", "refused", "data" };
		r = beamer_io(fd, q->raw[0], t, q->raw[3] | q->raw[4] << 8, &v);
		char cmd[32];
		snprintf(cmd, sizeof(cmd), "%02X %02X %02X %02X %02X", q->raw[0], q->raw[1], q->raw[2], q->raw[3], q->raw[4]);
		json_t *j = json_pack("{s: s, s: s, s: o}", "command", cmd,
				"reply", r == -2 ? "port failed" : names[r + 1],
				"value", r == BM_DATA || r == BM_FAIL ? json_integer(v) : json_null());
		char *s = json_dumps(j, JSON_COMPACT);
		json_decref(j);
		if (s) mq_commands(d->m, BEAMER_RAW_RESULT, s);
		VERBOSE("beamer: raw %s: %s", cmd, s ? s : "?");
		free(s);
		break;
	}
	}
}

/* every Get: while on all of them, in standby only what it answers then */
static void beamer_poll_all(int fd, int on) {
	for (int k = 0; k < bm_ncontrols && keep_running; k++) {
		const bm_control_t *c = &bm_controls[k];
		if (c->kind == BM_BUTTON) continue;
		if (!on && c->kind != BM_SENSOR && c->kind != BM_POWER) continue;
		if (beamer_get(fd, k) == -1) return;	/* gone */
		pthread_mutex_lock(&bmr.mutex);
		int queued = bmr.qn;
		pthread_mutex_unlock(&bmr.mutex);
		if (queued) return;			/* the commands first, the rest next time */
	}
}

void *beamer_thread(void *priv) {
	data_t *d = priv;
	config_t *c = &d->cfg;
	int fd = -1, seq = BSEQ_NONE, last_mains = -2;
	double next_open = 0, next_poll = 0, next_all = 0, seq_at = 0, next_publish = 0;
	char err[160];

	verbose_set_thread_name("beamer");
	while (keep_running) {
		double now = monotonic_d();
		beamer_cmd_t cmd;
		int have = 0, want = -1;

		if (fd < 0 && now >= next_open) {
			if ((fd = beamer_open(c, err, sizeof(err))) < 0) {
				next_open = now + 30;
				pthread_mutex_lock(&bmr.mutex);
				if (strcmp(bmr.port_error, err)) WARNING("beamer: %s", err);
				snprintf(bmr.port_error, sizeof(bmr.port_error), "%s", err);
				pthread_mutex_unlock(&bmr.mutex);
			} else VERBOSE("beamer: %s open", c->beamer_device);
			pthread_mutex_lock(&bmr.mutex);
			bmr.port_ok = fd >= 0;
			if (fd >= 0) bmr.port_error[0] = '\0';
			pthread_mutex_unlock(&bmr.mutex);
		}
		int mains = beamer_mains(d);
		pthread_mutex_lock(&bmr.mutex);
		bmr.mains = mains;
		if (mains == 0) {		/* nothing to know */
			bmr.answering = 0;
			bmr.power = -1;
			memset(bmr.have, 0, sizeof(bmr.have));
			memset(bmr.failed, 0, sizeof(bmr.failed));
		}
		if (bmr.qn) {
			cmd = bmr.q[0];
			memmove(bmr.q, bmr.q + 1, --bmr.qn*sizeof(*bmr.q));
			have = 1;
		}
		pthread_mutex_unlock(&bmr.mutex);
		if (mains != last_mains && mains == 1) next_poll = now + c->beamer_settle;	/* it starts */
		last_mains = mains;

		// the power: the sequence
		if (have && cmd.what == BQ_POWER) {
			want = cmd.arg;
			have = 0;
			beamer_problem("%s", "");
			VERBOSE("beamer: power %s", want ? "on" : "off");
			if (want) {
				if (mains != 1) beamer_relay(d, 1);
				seq = BSEQ_ON_MAINS;
				seq_at = mains == 1 ? now - c->beamer_settle : now;
			} else {
				seq = BSEQ_OFF;
				seq_at = now;
			}
		}
		if (seq != BSEQ_NONE && fd >= 0) {
			int p;
			switch (seq) {
			case BSEQ_ON_MAINS:
				if (now - seq_at < c->beamer_settle) break;
				p = beamer_power(fd);
				if (p == BM_POWER_ON) seq = BSEQ_NONE;
				else if (p == BM_POWER_COOL) seq = BSEQ_ON_COOL;
				else if (p == BM_POWER_OFF) {
					int r = beamer_io(fd, BM_SET, bm_controls[0].type, BM_POWER_ON, &(unsigned){ 0 });
					if (r == BM_ACK) {
						seq = BSEQ_ON_WARM;
						seq_at = now;
					} else if (r == BM_FAIL) {
						beamer_problem("Power on refused");
						seq = BSEQ_NONE;
					}
				} else if (now - seq_at > c->beamer_settle + 15) {
					beamer_problem("not answering %d s after the mains went on", (int)(now - seq_at));
					seq = BSEQ_NONE;
				}
				break;
			case BSEQ_ON_COOL:		/* switched off just before: cool down first */
				p = beamer_power(fd);
				if (p == BM_POWER_OFF) {
					seq = BSEQ_ON_MAINS;
					seq_at = now - c->beamer_settle;
				} else if (p == BM_POWER_ON) seq = BSEQ_NONE;
				break;
			case BSEQ_ON_WARM:
				p = beamer_power(fd);
				if (p == BM_POWER_ON) {
					seq = BSEQ_NONE;
					next_all = now + 5;
					VERBOSE("beamer: on after %.0f s", now - seq_at);
				} else if (now - seq_at > c->beamer_warm_up) {
					beamer_problem("not on %d s after Power on", (int)(now - seq_at));
					seq = BSEQ_NONE;
				}
				break;
			case BSEQ_OFF:
				p = beamer_power(fd);
				if (p == BM_POWER_ON) {
					int r = beamer_io(fd, BM_SET, bm_controls[0].type, BM_POWER_OFF, &(unsigned){ 0 });
					if (r == BM_ACK) {
						seq = BSEQ_OFF_COOL;
						seq_at = now;
					} else if (now - seq_at > c->beamer_warm_up + 10) {	/* refused: warming up */
						beamer_problem("Power off refused for %d s", (int)(now - seq_at));
						seq = BSEQ_NONE;
					}
				} else if (p == BM_POWER_COOL) {
					seq = BSEQ_OFF_COOL;
					seq_at = now;
				} else if (p == BM_POWER_OFF) {
					beamer_relay(d, 0);
					seq = BSEQ_NONE;
				} else if (mains == 0) seq = BSEQ_NONE;
				else {
					beamer_problem("not answering: the mains stay on (it may be lit; switch them off by hand "
							"when it really is off)");
					seq = BSEQ_NONE;
				}
				break;
			case BSEQ_OFF_COOL:
				p = beamer_power(fd);
				if (p == BM_POWER_OFF) {
					VERBOSE("beamer: cooled down after %.0f s", now - seq_at);
					beamer_relay(d, 0);
					seq = BSEQ_NONE;
				} else if (now - seq_at > c->beamer_cool_down) {
					beamer_problem("still not cooled down after %d s: the mains stay on", (int)(now - seq_at));
					seq = BSEQ_NONE;
				}
				break;
			}
		} else if (seq != BSEQ_NONE && fd < 0) {
			beamer_problem("no serial port: %s", err);
			seq = BSEQ_NONE;
		}
		pthread_mutex_lock(&bmr.mutex);
		bmr.seq = seq;
		pthread_mutex_unlock(&bmr.mutex);

		// a command (the projector on and the mains on)
		if (have && fd >= 0) beamer_command(d, fd, &cmd);
		else if (have) beamer_problem("%s: no serial port", bm_controls[cmd.ctl].name);

		if (fd >= 0) beamer_drain(fd);

		// the polling
		if (fd >= 0 && mains != 0 && seq == BSEQ_NONE && now >= next_poll) {
			int p = beamer_power(fd);
			if (p >= 0) beamer_get(fd, bm_control("error") - bm_controls);
			next_poll = now + c->beamer_poll;
			if (p >= 0 && now >= next_all) {
				beamer_poll_all(fd, p == BM_POWER_ON);
				next_all = now + c->beamer_poll_all;
			}
		}
		if (fd >= 0 && bmr.port_failed) {	/* unplugged: open it again */
			WARNING("beamer: %s failed, opening it again", c->beamer_device);
			close(fd);
			fd = -1;
			bmr.port_failed = 0;
			next_open = now + 5;
			pthread_mutex_lock(&bmr.mutex);
			bmr.port_ok = 0;
			snprintf(bmr.port_error, sizeof(bmr.port_error), "%s: failed", c->beamer_device);
			pthread_mutex_unlock(&bmr.mutex);
		}
		beamer_publish(d, now >= next_publish);
		if (now >= next_publish) next_publish = now + 300;

		// wait: a command, or the next step
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_nsec += seq != BSEQ_NONE ? 1000000000L : 500000000L;
		if (seq == BSEQ_NONE) ts.tv_sec++;
		while (ts.tv_nsec >= 1000000000L) {
			ts.tv_sec++;
			ts.tv_nsec -= 1000000000L;
		}
		pthread_mutex_lock(&bmr.mutex);
		if (!bmr.qn && keep_running) pthread_cond_timedwait(&bmr.cond, &bmr.mutex, &ts);
		pthread_mutex_unlock(&bmr.mutex);
	}
	if (fd >= 0) close(fd);
	return NULL;
}

/* domoctopus/beamer/<id>/set: power ON/OFF, a select its option, a value
 * a number, a button anything, raw "AA TT TT SS SS" (hex) */
static void beamer_queue(const beamer_cmd_t *q) {
	pthread_mutex_lock(&bmr.mutex);
	if (bmr.qn < BEAMER_QUEUE) bmr.q[bmr.qn++] = *q;
	else WARNING("beamer: too many commands, %s dropped", bm_controls[q->ctl].id);
	pthread_cond_signal(&bmr.cond);
	pthread_mutex_unlock(&bmr.mutex);
}

static void on_beamer_set(data_t *d, const struct mosquitto_message *msg, void *priv) {
	char id[64], payload[64];
	const char *p = msg->topic + strlen(BEAMER_TOPIC "/"), *e = strchr(p, '/');
	beamer_cmd_t q = { 0 };
	(void)d; (void)priv;

	if (!e || e - p >= (int)sizeof(id) || msg->payloadlen < 0 || msg->payloadlen >= (int)sizeof(payload)) return;
	snprintf(id, sizeof(id), "%.*s", (int)(e - p), p);
	snprintf(payload, sizeof(payload), "%.*s", msg->payloadlen, (const char*)msg->payload);
	if (!strcmp(id, "raw")) {
		unsigned b[5];
		if (sscanf(payload, "%x %x %x %x %x", &b[0], &b[1], &b[2], &b[3], &b[4]) != 5) {
			WARNING("%s: \"%s\": 5 bytes in hex: action, type (2), setting code (2, low first)", msg->topic, payload);
			return;
		}
		q.what = BQ_RAW;
		for (int i = 0; i < 5; i++) q.raw[i] = b[i];
		beamer_queue(&q);
		return;
	}
	const bm_control_t *c = bm_control(id);
	if (!c) {
		WARNING("%s: unknown beamer control \"%s\"", msg->topic, id);
		return;
	}
	q.ctl = c - bm_controls;
	switch (c->kind) {
	case BM_POWER:
		q.what = BQ_POWER;
		if (!strcasecmp(payload, "ON") || !strcmp(payload, "1")) q.arg = 1;
		else if (!strcasecmp(payload, "OFF") || !strcmp(payload, "0")) q.arg = 0;
		else {
			WARNING("%s: \"%s\": ON or OFF", msg->topic, payload);
			return;
		}
		break;
	case BM_SELECT: {
		const bm_option_t *o = bm_option_by_name(c, payload);
		if (!o || o->get_only) {
			WARNING("%s: \"%s\" is not an option of %s%s", msg->topic, payload, c->name, o ? " that can be set" : "");
			return;
		}
		q.what = BQ_SELECT;
		q.arg = o->code;
		break;
	}
	case BM_VALUE: {
		char *end;
		long v = strtol(payload, &end, 10);
		if (end == payload || (*end && *end != '.') || v < -32768 || v > 65535) {
			WARNING("%s: \"%s\" is not a number", msg->topic, payload);
			return;
		}
		q.what = BQ_VALUE;
		q.arg = v;
		break;
	}
	case BM_BUTTON:
		q.what = BQ_BUTTON;
		break;
	default:
		WARNING("%s: %s can't be set", msg->topic, c->name);
		return;
	}
	beamer_queue(&q);
}

/* Home Assistant: the device "Beamer" with every control */
static void beamer_discovery_one(data_t *d, const char *component, const bm_control_t *c, json_t *dev,
		const char *avail_template, json_t *extra) {
	char topic[160], uid[96], cmd[96], tmpl[128];

	snprintf(uid, sizeof(uid), "domoctopus_beamer_%s", c->id);
	snprintf(topic, sizeof(topic), "homeassistant/%s/%s/config", component, uid);
	snprintf(cmd, sizeof(cmd), BEAMER_TOPIC "/%s/set", c->id);
	snprintf(tmpl, sizeof(tmpl), "{{ value_json['%s'] }}", c->id);
	json_t *j = json_pack("{s: s, s: s, s: s, s: O, s: s, s: [{s: s}, {s: s, s: s}]}",
			"unique_id", uid, "name", c->name, "state_topic", BEAMER_STATE, "device", dev,
			"availability_mode", "all", "availability", "topic", "domoctopus/status",
			"topic", BEAMER_STATE, "value_template", avail_template);
	if (strcmp(component, "sensor")) json_object_set_new(j, "command_topic", json_string(cmd));
	if (strcmp(component, "button")) json_object_set_new(j, "value_template", json_string(tmpl));
	else json_object_del(j, "state_topic");
	if (c->config) json_object_set_new(j, "entity_category", json_string("config"));
	if (extra) json_object_update(j, extra);
	char *s = json_dumps(j, JSON_COMPACT);
	if (s) mq_publishs(d->m, topic, s);
	free(s);
	json_decref(j);
	json_decref(extra);
}

static void on_beamer_init(data_t *d, void *priv) {
	config_t *c = &d->cfg;
	char tmpl[160];
	(void)priv;
	json_t *dev = json_pack("{s: [s], s: s, s: s, s: s, s: s}", "identifiers", "domoctopus_beamer",
			"name", c->beamer_name, "manufacturer", "Hitachi", "model", "PJ-TX100", "via_device", "0");
	const char *on = "{{ 'online' if value_json.power == 'on' else 'offline' }}";

	// the power: the sequence; the state
	json_t *j = json_pack("{s: s, s: s, s: s, s: s, s: s, s: O, s: s}", "unique_id", "domoctopus_beamer_power",
			"name", "Power", "command_topic", BEAMER_TOPIC "/power/set", "state_topic", BEAMER_STATE,
			"value_template", "{{ 'ON' if value_json.state in ['on', 'warming up', 'switching on', "
			"'cooling down (then on)'] else 'OFF' }}", "device", dev,
			"availability_topic", "domoctopus/status");
	char *s = json_dumps(j, JSON_COMPACT);
	if (s) mq_publishs(d->m, "homeassistant/switch/domoctopus_beamer_power/config", s);
	free(s);
	json_decref(j);
	j = json_pack("{s: s, s: s, s: s, s: s, s: s, s: O, s: s}", "unique_id", "domoctopus_beamer_state",
			"name", "State", "state_topic", BEAMER_STATE, "value_template", "{{ value_json.state }}",
			"json_attributes_topic", BEAMER_STATE, "device", dev, "availability_topic", "domoctopus/status");
	s = json_dumps(j, JSON_COMPACT);
	if (s) mq_publishs(d->m, "homeassistant/sensor/domoctopus_beamer_state/config", s);
	free(s);
	json_decref(j);

	for (int k = 1; k < bm_ncontrols; k++) {
		const bm_control_t *b = &bm_controls[k];
		snprintf(tmpl, sizeof(tmpl), "{{ 'online' if value_json['%s'] is not none else 'offline' }}", b->id);
		switch (b->kind) {
		case BM_SELECT: {
			json_t *o = json_array();
			for (const bm_option_t *x = b->options; x->name; x++) json_array_append_new(o, json_string(x->name));
			beamer_discovery_one(d, "select", b, dev, tmpl, json_pack("{s: o}", "options", o));
			break;
		}
		case BM_VALUE:
			beamer_discovery_one(d, "number", b, dev, tmpl, json_pack("{s: i, s: i, s: i, s: s, s: s?}",
					"min", b->is_unsigned ? 0 : -255, "max", 255, "step", 1, "mode", "box",
					"unit_of_measurement", b->unit));
			break;
		case BM_SENSOR:
			beamer_discovery_one(d, "sensor", b, dev, tmpl, b->unit ? json_pack("{s: s, s: s, s: s}",
					"unit_of_measurement", b->unit, "state_class", "total_increasing",
					"entity_category", "diagnostic") : NULL);
			break;
		case BM_BUTTON:
			beamer_discovery_one(d, "button", b, dev, on, NULL);
			break;
		}
	}
	json_decref(dev);
	beamer_publish(d, 1);
}

/* status page: GET / is the page, GET /status.json what it shows */
extern const char status_html[];
extern const size_t status_html_len;

/* seconds since when (monotonic), null if never */
static json_t *age_json(time_t now, time_t when) {
	return when ? json_integer(now - when) : json_null();
}

static json_t *number_or_null(int valid, double v) {
	return valid ? json_real(round(100*v)/100) : json_null();
}

static board_value_t *board_value(board_t *b, const char *sub) {
	for (int i = 0; i < b->no_values; i++)
		if (!strcmp(b->values[i].sub, sub)) return &b->values[i];
	return NULL;
}

/* true if payload means active, false if inactive, null otherwise */
static json_t *relay_meaning(const relay_t *r, const char *payload) {
	if (!payload) return json_null();
	if (!strcasecmp(payload, r->active)) return json_true();
	if (!strcasecmp(payload, r->inactive)) return json_false();
	return json_null();
}

/* what we sent and what the board reports */
static json_t *relay_json(relay_t *r, time_t now) {
	board_value_t *v = NULL;
	char sub[16];

	if (r->board) {
		snprintf(sub, sizeof(sub), "r%d", r->channel);
		v = board_value(r->board, sub);
	}

	return json_pack("{s: s?, s: i, s: s, s: s, s: s?, s: o, s: o, s: s?, s: o, s: o}",
			"board", r->board ? r->board->id : NULL, "channel", r->channel,
			"active", r->active, "inactive", r->inactive,
			"sent", r->sent, "sent_active", relay_meaning(r, r->sent),
			"sent_age", age_json(now, r->sent_when),
			"reported", v ? v->value : NULL,
			"reported_active", relay_meaning(r, v ? v->value : NULL),
			"reported_age", age_json(now, v ? v->when : 0));
}

/* the board of r gets a line: channel n is used for ... */
static void board_use(json_t *uses, relay_t *r, const char *kind, const char *id,
		const char *label) {
	if (!r->board) return;
	json_array_append_new(uses, json_pack("{s: s, s: i, s: s, s: s, s: s?}",
				"board", r->board->id, "channel", r->channel,
				"kind", kind, "id", id, "label", label));
}

static json_t *ids_json(void **elts, int n, size_t id_offset) {
	json_t *a = json_array();

	for (int i = 0; i < n; i++)
		json_array_append_new(a, json_string(*(const char**)((char*)elts[i] + id_offset)));

	return a;
}

static json_t *status_json(data_t *d) {
	config_t *c = &d->cfg;
	time_t now = monotonic_s();
	json_t *s, *a, *uses = json_array();

	s = json_pack("{s: I, s: I}", "time", (json_int_t)time(NULL),
			"uptime", (json_int_t)(now - d->started));

	json_object_set_new(s, "heating", json_pack("{s: s, s: s?, s: f, s: b, s: b, s: o, s: f, s: o, s: b, s: b, s: o}",
				"control", c->supply_control == SUPPLY_DEFICIT ? "deficit" : "onoff",
				"steering", d->steering, "deficit", d->deficit,
				"demand", d->demand, "hot", d->hot,
				"requested_supply", number_or_null(d->warmtevraag_when, d->requested_heatingtemp),
				"min_supply", d->min_heatingtemp,
				"max_supply", number_or_null(1, d->max_heatingtemp),
				"max_supply_from_ha", d->max_heatingtemp_valid,
				"pump_active_for_heating", d->pump_active_for_heating,
				"age", age_json(now, d->warmtevraag_when)));

	json_object_set_new(s, "boiler", json_pack("{s: s, s: b, s: o, s: o, s: O?}",
				"topic", c->boiler_topic, "valid", d->boiler_valid,
				"heatingtemp", number_or_null(d->boiler_valid, d->heatingtemp),
				"age", age_json(now, d->boiler_heard),
				"data", d->boiler_json));

	json_object_set_new(s, "thermostat", json_pack("{s: s, s: b, s: b, s: o, s: o, s: f, s: o, s: O?}",
				"topic", c->thermostat_topic, "valid", d->valid, "auto", d->on,
				"temperature", number_or_null(d->valid, d->temp),
				"setpoint", number_or_null(d->valid, d->setpoint),
				"nudge", c->nudge, "age", age_json(now, d->thermostat_heard),
				"data", d->thermostat_json));

	a = json_array();
	for (int p = 0; p < c->no_pumps; p++) {
		pump_t *pump = &c->pumps[p];
		json_t *zones = json_array();

		board_use(uses, &pump->relay, "pump", pump->id, pump->name);
		for (int z = 0; z < pump->no_zones; z++) {
			zone_t *zone = &pump->zones[z];
			board_use(uses, &zone->relay, "zone", zone->id,
					zone->room ? zone->room->name : "disconnected");
			json_array_append_new(zones, json_pack("{s: s, s: s?, s: s?, s: b, s: b, s: o, "
						"s: o, s: b}",
						"id", zone->id,
						"room", zone->room ? zone->room->id : NULL,
						"room_name", zone->room ? zone->room->name : NULL,
						"disconnected", zone->disconnected,
						"room_open", zone->room && zone->room->open,
						"relay", relay_json(&zone->relay, now),
						"last_flow", zone->last_flow ? json_integer(zone->last_flow) : json_null(),
						"flowing", zone->flowing));
		}
		json_array_append_new(a, json_pack("{s: s, s: s?, s: b, s: b, s: o, s: o, s: o}",
					"id", pump->id, "name", pump->name,
					"idle_open", pump->idle_open, "mixing_valve", pump->mixing_valve,
					"relay", relay_json(&pump->relay, now), "zones", zones,
					"maintenance_left", pump->maintenance_until ?
						json_integer(pump->maintenance_until - now) : json_null()));
	}
	json_object_set_new(s, "pumps", a);
	json_object_set_new(s, "floor_maintenance", json_pack("{s: b, s: i, s: i, s: [i, i]}",
				"enabled", c->maint_enabled, "interval", c->maint_interval,
				"duration", c->maint_duration, "hours", c->maint_from, c->maint_to));

	a = json_array();
	for (int i = 0; i < c->no_radiators; i++) {
		radiator_t *r = &c->radiators[i];
		json_t *o = json_pack("{s: s, s: s, s: s?}", "id", r->id,
				"type", r->type == RADIATOR_TRV ? "trv" : "valve",
				"room", r->room ? r->room->id : NULL);

		if (r->type == RADIATOR_VALVE) {
			board_use(uses, &r->relay, "radiator", r->id, r->room ? r->room->name : NULL);
			json_object_set_new(o, "relay", relay_json(&r->relay, now));
		} else {
			json_t *trv = json_pack("{s: s, s: b, s: o, s: o, s: o, s: s, s: s, "
					"s: b, s: i, s: o, s: o, s: O?}",
					"topic", r->topic, "valid", r->valid,
					"position", r->valid ? json_integer(r->position) : json_null(),
					"setpoint", number_or_null(r->valid, r->setpoint),
					"temperature", number_or_null(r->valid, r->temp),
					"preset", preset_str(r->preset),
					"preset_sent", preset_str(r->preset_sent),
					"offline", r->offline, "backoff", r->backoff,
					"age", age_json(now, r->heard),
					"sent_age", age_json(now, r->last_send),
					"data", r->state);
			json_object_update(o, trv);
			json_decref(trv);
		}
		json_array_append_new(a, o);
	}
	json_object_set_new(s, "radiators", a);

	a = json_array();
	for (int i = 0; i < c->no_rooms; i++) {
		room_t *r = &c->rooms[i];
		json_t *sensors = json_array();
		double temp;
		int temp_valid = room_temperature(r, now, &temp);

		for (int k = 0; k < r->no_sensors; k++)
			json_array_append_new(sensors, json_pack("{s: s, s: f}",
						"id", r->sensors[k].sensor->id,
						"offset", r->sensors[k].offset));

		json_t *openings = json_array();
		for (int k = 0; k < r->no_openings; k++) {
			opening_t *o = &r->openings[k];
			json_array_append_new(openings, json_pack("{s: s, s: s, s: s, s: b, s: o, s: o, s: o}",
						"id", o->id, "type", o->type, "topic", o->topic,
						"heat_off", o->heat_off,
						"open", !o->known ? json_null() : o->open ? json_true() : json_false(),
						"for", o->known ? json_integer(now - o->since) : json_null(),
						"age", age_json(now, o->heard)));
		}

		json_array_append_new(a, json_pack("{s: s, s: s?, s: b, s: o, s: o, s: s, s: b, s: b, s: b, s: b, s: i, s: o, "
					"s: s, s: o, s: o, s: o, s: o}",
					"id", r->id, "name", r->name,
					"controlled", room_controlled(r),
					"temperature", number_or_null(temp_valid, temp),
					"setpoint", number_or_null(r->setpoint_valid, r->setpoint),
					"mode", strenum_to_string(&hvacmode, r->mode),
					"open", r->open, "heat_off", r->heat_off,
					"by_airco", r->by_airco, "floor_only", r->floor_only,
					"open_delay", r->open_delay, "openings", openings,
					"combine", r->combine == COMBINE_PRIORITY ? "priority" :
						r->combine == COMBINE_MEDIAN ? "median" : "mean",
					"sensors", sensors,
					"zones", ids_json((void**)r->zones, r->no_zones, offsetof(zone_t, id)),
					"radiators", ids_json((void**)r->radiators, r->no_radiators, offsetof(radiator_t, id)),
					"aircos", ids_json((void**)r->aircos, r->no_aircos, offsetof(airco_t, id))));
	}
	json_object_set_new(s, "rooms", a);

	a = json_array();
	for (int i = 0; i < c->no_sensors; i++) {
		sensor_t *se = &c->sensors[i];
		json_t *o = json_pack("{s: s, s: s, s: b, s: o, s: o}", "id", se->id,
				"topic", se->topic, "valid", se->valid,
				"temperature", number_or_null(se->valid, se->temp),
				"age", age_json(now, se->valid ? se->when : 0));
		if (se->humidity_path) json_object_set_new(o, "humidity",
				number_or_null(se->valid, se->humidity));
		if (se->battery_path) json_object_set_new(o, "battery",
				se->valid ? json_integer(se->battery_percent) : json_null());
		if (se->linkquality) json_object_set_new(o, "linkquality",
				json_integer(se->linkquality));
		if (se->channel) json_object_set_new(o, "channel", json_integer(se->channel));
		if (se->availability_topic) json_object_set_new(o, "offline", se->offline ? json_true() : json_false());
		json_array_append_new(a, o);
	}
	json_object_set_new(s, "sensors", a);

	a = json_array();
	for (int i = 0; i < c->no_aircos; i++) {
		airco_t *ac = &c->aircos[i];
		json_t *rooms = json_array();

		for (int k = 0; k < ac->no_rooms; k++)
			json_array_append_new(rooms, json_string(ac->rooms[k]->id));

		json_array_append_new(a, json_pack("{s: s, s: s, s: s?, s: s, s: o, s: o, s: O?}",
					"id", ac->id, "type", ac->type, "host", ac->host,
					"topic", ac->state_topic, "age", age_json(now, ac->heard),
					"rooms", rooms, "data", ac->state));
	}
	json_object_set_new(s, "aircos", a);

	// Sunny Island clusters seen on their CAN bus
	a = json_array();
	for (int i = 0; i < d->no_inverters; i++) {
		inverter_t *inv = &d->inverters[i];
		char buf[320];
		json_t *state = NULL;

		if (!inv->cluster_topic) continue;
		if (cluster_json(&inv->cluster, 1, buf, sizeof(buf)) > 0)
			state = json_loads(buf, 0, NULL);
		json_array_append_new(a, json_pack("{s: s, s: s, s: s, s: o, s: o}",
					"inverter", inv->name, "can_topic", inv->can_cmd_topic,
					"topic", inv->cluster_topic,
					"age", age_json(now, inv->cluster_heard),
					"state", state ? state : json_null()));
	}
	json_object_set_new(s, "clusters", a);

	// the grid per phase (energy meter) and the main fuses (model)
	a = json_array();
	json_t *grid = json_array();
	pthread_mutex_lock(&d->e.mutex);
	double fresh_e = d->fuse_heard ? monotonic_d() - d->fuse_heard : -1;
	double gp[3], gc[3], gv[3];
	int source = grid_read(d, monotonic_d(), gp, gc, gv);
	for (int k = 0; k < 3; k++) {
		double load = fuse_load(&d->fuse[k]), cur = gc[k];
		double ttt = fuse_time_to_trip(&d->fuse[k], cur);
		json_array_append_new(a, json_pack("{s: o, s: f, s: f, s: f, s: f, s: o}",
					"load", number_or_null(isfinite(load), round(1000*load)/10),
					"allowed_5min", round(10*fuse_max_current(&d->fuse[k], 300, 0.8))/10,
					"allowed_1h", round(10*fuse_max_current(&d->fuse[k], 3600, 0.8))/10,
					"rated", d->fuse[k].p.in,
					"current", round(100*cur)/100,
					"trips_in", ttt < 0 ? json_null() : json_integer((json_int_t)round(ttt))));
		json_array_append_new(grid, json_pack("{s: f, s: f, s: f}",
					"power", round(gp[k]),
					"current", round(100*cur)/100,
					"voltage", round(10*gv[k])/10));
	}
	pthread_mutex_unlock(&d->e.mutex);
	json_object_set_new(s, "fuses", a);

	// the power summary of mangrid
	pthread_mutex_lock(&d->solar_mutex);
	json_object_set_new(s, "mangrid", json_pack("{s: o, s: o, s: f, s: f, s: f, s: f, "
				"s: [f, f, f], s: [f, f, f], s: o, s: s}",
				"age", age_json(now, d->mg_when),
				"meter_age", fresh_e < 0 ? json_null() : json_integer((json_int_t)fresh_e),
				"loads", round(d->mg_loads), "solar", round(d->mg_solar),
				"battery", round(d->mg_battery), "grid", round(d->mg_grid),
				"solar_per_phase", round(d->mg_solar_phase[0]), round(d->mg_solar_phase[1]),
				round(d->mg_solar_phase[2]),
				"battery_per_phase", round(d->mg_battery_phase[0]), round(d->mg_battery_phase[1]),
				round(d->mg_battery_phase[2]),
				"grid_per_phase", grid,
				"grid_source", grid_source_names[source]));
	pthread_mutex_unlock(&d->solar_mutex);
	pthread_mutex_lock(&d->solar_mutex);
	json_object_set_new(s, "solar_control", d->solar_json ? json_loads(d->solar_json, 0, NULL) :
			json_pack("{s: s}", "mode", d->cfg.solar_mode == SOLAR_MODE_OFF ? "off" :
				d->cfg.solar_mode == SOLAR_MODE_ON ? "on" : "dry_run"));
	pthread_mutex_unlock(&d->solar_mutex);
	{	// the solar inverters: is there a modbus connection (an SB sleeps
		// at night: no connection then is normal)
		json_t *a = json_array();
		time_t mono = monotonic_s();
		for (int i = 0; i < d->no_solar; i++) {
			inverter_t *v = d->solar[i];
			pthread_mutex_lock(&v->io.mutex);
			int conn = v->io.connected;
			time_t since = v->io.down_since;
			pthread_mutex_unlock(&v->io.mutex);
			json_array_append_new(a, json_pack("{s: s, s: s, s: b, s: o}", "name", v->name,
					"host", v->io.host, "connected", conn,
					"down_for", conn || !since ? json_null() : json_integer(mono - since)));
		}
		json_object_set_new(s, "solar_inverters", a);
		if (c->pricefetch) json_object_set_new(s, "price_fetch", pricefetch_json(d));
		json_object_set_new(s, "fetches", fetches_json(d));
		if (c->beamer) json_object_set_new(s, "beamer", beamer_status_json());
	}

	if (c->plan_mode != PLAN_MODE_OFF) {
		pthread_mutex_lock(&d->solar_mutex);
		json_object_set_new(s, "battery_plan", d->plan_json ? json_loads(d->plan_json, 0, NULL) :
				json_pack("{s: s}", "mode", "dry_run"));
		pthread_mutex_unlock(&d->solar_mutex);
	}

	if (c->dayplan_mode != PLAN_MODE_OFF && c->dayplan_extend) {
		pthread_mutex_lock(&d->solar_mutex);
		json_object_set_new(s, "ned", d->ned_json ? json_loads(d->ned_json, 0, NULL) : json_null());
		pthread_mutex_unlock(&d->solar_mutex);
	}
	if (c->dayplan_mode != PLAN_MODE_OFF) {
		pthread_mutex_lock(&d->solar_mutex);
		json_object_set_new(s, "heatloss", d->heatloss_json ?
				json_loads(d->heatloss_json, 0, NULL) : json_null());
		pthread_mutex_unlock(&d->solar_mutex);
	}
	if (c->dayplan_mode != PLAN_MODE_OFF && c->dayplan_heat_pump && c->no_aircos) {
		pthread_mutex_lock(&d->solar_mutex);
		if (d->airco_json) json_object_set_new(s, "airco_modes", json_loads(d->airco_json, 0, NULL));
		pthread_mutex_unlock(&d->solar_mutex);
	}
	if (c->dayplan_mode != PLAN_MODE_OFF) {
		pthread_mutex_lock(&d->solar_mutex);
		json_object_set_new(s, "day_planner", d->dayplan_json ? json_loads(d->dayplan_json, 0, NULL) :
				json_pack("{s: s}", "mode", c->dayplan_mode == PLAN_MODE_ON ? "on" : "dry_run"));
		pthread_mutex_unlock(&d->solar_mutex);
	}

	if (d->battery && d->battery->trafo_topic && d->battery->trafo.init) {
		inverter_t *b = d->battery;
		pthread_mutex_lock(&b->trafo_mutex);
		json_object_set_new(s, "transformer", json_pack("{s: s, s: f, s: f, s: b, s: o, s: I, s: b}",
				"inverter", b->name, "raw", round(10*b->trafo.raw)/10,
				"value", round(10*b->trafo.value)/10, "suspect", b->trafo.suspect,
				"reason", b->trafo.suspect ? json_string(b->trafo.reason) : json_null(),
				"jumps", (json_int_t)b->trafo.jumps, "false_stop", b->trafo_false_stop));
		json_t *sl = json_array();
		for (int k = 0; k < CLUSTER_SLAVES; k++) {
			trafo_t *t = &b->trafo_slave[k];
			if (!b->trafo_slave_topic[k] || !t->init) continue;
			json_array_append_new(sl, json_pack("{s: i, s: f, s: f, s: b, s: o, s: I, s: b}",
					"slave", k + 1, "raw", round(10*t->raw)/10,
					"value", round(10*t->value)/10, "suspect", t->suspect,
					"reason", t->suspect ? json_string(t->reason) : json_null(),
					"jumps", (json_int_t)t->jumps, "false_stop", b->trafo_slave_false_stop[k]));
		}
		json_object_set_new(json_object_get(s, "transformer"), "slaves", sl);
		pthread_mutex_unlock(&b->trafo_mutex);
	}

	if (c->soc_mode != SOC_MODE_OFF) {
		pthread_mutex_lock(&d->solar_mutex);
		json_t *soc = d->soc_json ? json_loads(d->soc_json, 0, NULL) : json_object();
		pthread_mutex_unlock(&d->solar_mutex);
		if (soc) {
			json_object_set_new(soc, "mode", json_string(c->soc_mode == SOC_MODE_LOG ?
						"log" : "follow"));
			json_object_set_new(s, "battery_soc", soc);
		}
	}

	if (c->battery_control && d->battery) {
		int eff_mode;
		double eff_sp;
		pthread_mutex_lock(&d->bc_mutex);
		json_object_set_new(s, "battery_control", json_pack("{s: s, s: o, s: o, s: o, s: s, s: i, s: i}",
				"mode", d->bc_mode_valid ? bc_mode_name[d->bc_mode] : "unknown",
				"effective", !d->bc_mode_valid ? json_null() : !bc_effective(d, &eff_mode, &eff_sp) ?
					json_string("nothing") : json_string(bc_mode_name[eff_mode]),
				"effective_setpoint", d->bc_mode_valid && bc_effective(d, &eff_mode, &eff_sp) &&
					eff_mode == BC_SETPOINT ? json_real(round(eff_sp)) : json_null(),
				"setpoint", d->bc_setpoint_valid ? json_real(round(d->bc_setpoint)) : json_null(),
				"inverter", d->battery->name,
				"written_ago", d->bc_written ? (int)(monotonic_s() - d->bc_written) : -1,
				"keepalive", c->battery_keepalive));
		json_object_set_new(json_object_get(s, "battery_control"), "interference",
				json_pack("{s: s, s: s}", "state", bc_ext_name[d->bc_ext],
					"detail", d->bc_ext_detail));
		json_object_set_new(s, "grid", json_pack("{s: b, s: b, s: o, s: o, s: o}",
				"known", d->bc_grid_known, "ok", d->bc_grid_ok,
				"status", d->bc_grid_known ? json_string(bc_grid_name(d->bc_grid_tag)) : json_null(),
				"code", d->bc_grid_known ? json_integer(d->bc_grid_tag) : json_null(),
				"since", d->bc_grid_known ? json_integer(monotonic_s() - d->bc_grid_since) : json_null()));
		pthread_mutex_unlock(&d->bc_mutex);
	}

	a = json_array();
	for (int i = 0; i < c->no_boards; i++) {
		board_t *b = &c->boards[i];
		json_t *values = json_array(), *buses = json_array();
		size_t k;
		json_t *u;

		for (int v = 0; v < b->no_values; v++)
			json_array_append_new(values, json_pack("{s: s, s: s, s: o}",
						"sub", b->values[v].sub, "value", b->values[v].value,
						"age", age_json(now, b->values[v].when)));

		json_array_foreach(uses, k, u)
			if (!strcmp(json_string_value(json_object_get(u, "board")), b->id))
				json_array_append(buses, u);

		{	// what the channels domoctopus doesn't use are for (notes)
			json_t *notes = json_array();
			for (int n = 0; n < b->no_notes; n++)
				json_array_append_new(notes, json_pack("{s: i, s: s}", "channel",
							b->notes[n].channel, "text", b->notes[n].text));
			json_array_append_new(a, json_pack("{s: s, s: s, s: o, s: o, s: o, s: o}",
						"id", b->id, "topic", b->topic,
						"age", age_json(now, b->heard), "values", values,
						"relays", buses, "notes", notes));
		}
	}
	json_object_set_new(s, "boards", a);
	json_decref(uses);

	return s;
}

/* electricity prices for the status page: from the start of today (local
 * time) until the last known one, from v_electricity_price (see
 * price_views.sql); only used by the http thread, cached */
#define KWH_PER_M3	9.7694	/* m3 (n; 35.17 MJ) of gas */
#define PRICES_REFRESH	300	/* s, new day-ahead prices show up within this */
#define PRICES_RETRY	60	/* s, after an error */

static struct {
	json_t *json;		/* last answer, NULL = none yet */
	time_t fetched;		/* monotonic */
	time_t day_start;	/* of the answer */
	int failed;
} prices;

typedef struct price_row_s {
	long long start, buy, sell;
	my_bool buy_null, sell_null;
	json_t *rows;
} price_row_t;

static void price_row(void *priv) {
	price_row_t *p = priv;

	json_array_append_new(p->rows, json_pack("[I, o, o]", (json_int_t)p->start,
				p->buy_null ? json_null() : json_integer(p->buy),
				p->sell_null ? json_null() : json_integer(p->sell)));
}

typedef struct gas_row_s {
	long long start, gas;
	my_bool gas_null;
	json_t *rows;
} gas_row_t;

static void gas_row(void *priv) {
	gas_row_t *g = priv;

	json_array_append_new(g->rows, json_pack("[I, o]", (json_int_t)g->start,
				g->gas_null ? json_null() : json_integer(g->gas)));
}

/* gas price per gas day (06:00-06:00) from v_gas_price, all-in like the
 * buy price of electricity, millicent/m3; from the gas day that covers
 * the start of today; the last row is the sentinel (NULL) of egsi */
static json_t *get_gas_prices(data_t *d, long long from) {
	static time_t zp_failed;
	gas_row_t g = { .rows = json_array() };
	long long since = from - 86400;
	MYSQL_BIND param[3] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &since },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &since },
	};
	MYSQL_BIND result[2] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &g.start },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &g.gas, .is_null = &g.gas_null },
	};

	// the last gas day that started before 'from' and everything after
	if (zp_query(d, result, ZP_GAS, param, "SELECT egsi_start, CAST(gas AS SIGNED) "
				"FROM v_gas_price WHERE egsi_start >= ("
				"SELECT COALESCE(MAX(egsi_start), ?) FROM egsi WHERE egsi_start <= ?) "
				"ORDER BY egsi_start", param, gas_row, &g, NULL, &zp_failed)) {
		json_decref(g.rows);
		return NULL;
	}

	return g.rows;
}

static time_t local_day_start(time_t t) {
	struct tm tm;

	localtime_r(&t, &tm);
	tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
	tm.tm_isdst = -1;

	return mktime(&tm);
}

/* our state of charge since the start of today: the value at the start
 * of each quarter (the table dayplan), and now (the estimate) */
typedef struct soc_hist_row_s {
	long long start;
	double soc, cost;
	my_bool cost_null;
	json_t *rows, *cost_rows;
} soc_hist_row_t;

static void soc_hist_row(void *priv) {
	soc_hist_row_t *r = priv;

	json_array_append_new(r->rows, json_pack("[I, f]", (json_int_t)r->start, round(10*r->soc)/10));
	if (r->cost_rows) json_array_append_new(r->cost_rows, json_pack("[I, o]", (json_int_t)r->start,
				r->cost_null ? json_null() : json_real(round(1e5*r->cost)/1e5)));
}

/* the cost price of the battery energy since from: at the start of each
 * quarter (dayplan_cost), and now; [time, EUR/kWh or null] */
static json_t *cost_history(data_t *d, long long from) {
	soc_hist_row_t r = { .rows = json_array(), .cost_rows = json_array() };
	MYSQL_BIND param[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from } };
	MYSQL_BIND result[3] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.soc },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.cost, .is_null = &r.cost_null },
	};
	double now;

	if (do_mysql_query_rows(d, result, "SELECT dayplan_start, 0, dayplan_cost FROM dayplan "
				"WHERE dayplan_start >= ? ORDER BY dayplan_start", param, soc_hist_row, &r)) {
		json_decref(r.cost_rows);
		r.cost_rows = json_array();
	}
	json_decref(r.rows);
	pthread_mutex_lock(&d->solar_mutex);
	now = d->soc_cost_price;
	pthread_mutex_unlock(&d->solar_mutex);
	json_array_append_new(r.cost_rows, json_pack("[I, o]", (json_int_t)time(NULL),
				isfinite(now) ? json_real(round(1e5*now)/1e5) : json_null()));
	return r.cost_rows;
}

static json_t *soc_history(data_t *d, long long from) {
	soc_hist_row_t r = { .rows = json_array() };
	MYSQL_BIND param[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from } };
	MYSQL_BIND result[2] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.soc },
	};
	double est;
	int fresh;

	if (do_mysql_query_rows(d, result, "SELECT dayplan_start, dayplan_soc FROM dayplan "
				"WHERE dayplan_start >= ? AND dayplan_soc IS NOT NULL ORDER BY dayplan_start",
				param, soc_hist_row, &r)) {
		json_decref(r.rows);
		r.rows = json_array();
	}
	pthread_mutex_lock(&d->solar_mutex);
	fresh = d->soc_est_when && monotonic_d() - d->soc_est_when < DAYPLAN_EST_FRESH;
	est = d->soc_est;
	pthread_mutex_unlock(&d->solar_mutex);
	if (fresh) json_array_append_new(r.rows, json_pack("[I, f]", (json_int_t)time(NULL),
				round(10*est)/10));

	return r.rows;
}

/* the price of a kWh of heat from the aircos in the past quarters since
 * from, as it really was: the electricity of an extra kWh by what the
 * quarter did (anything imported: the grid, buy; else exported: solar,
 * sell; else the battery delivered: its cost price at the start of the
 * quarter, dayplan_cost; else buy) by the COP at the measured outdoor
 * temperature; [start, EUR/kWh heat or null, EUR/kWh electricity or
 * null, "grid" | "solar" | "battery"] */
#define HP_HIST_KWH	0.01	/* kWh in a quarter that counts as flowing */
typedef struct hp_hist_row_s {
	long long start;
	double v[6];		/* grid_in, grid_out, bat_out, t_out, buy, sell (millicent) */
	double cost;		/* EUR/kWh */
	my_bool null[6], cost_null;
	data_t *d;
	json_t *rows;
} hp_hist_row_t;

static void hp_hist_row(void *priv) {
	hp_hist_row_t *r = priv;
	double in = r->null[0] ? 0 : r->v[0], out = r->null[1] ? 0 : r->v[1], bat = r->null[2] ? 0 : r->v[2];
	double buy = r->null[4] ? NAN : r->v[4]/1e5, sell = r->null[5] ? NAN : r->v[5]/1e5, price;
	double cop = r->null[3] ? NAN : dayplan_cop(r->d, r->v[3]);
	const char *src;

	if (in > HP_HIST_KWH || (out <= HP_HIST_KWH && bat <= HP_HIST_KWH)) { price = buy; src = "grid"; }
	else if (out > HP_HIST_KWH) { price = sell; src = "solar"; }
	else if (!r->cost_null && isfinite(r->cost)) { price = r->cost; src = "battery"; }
	else { price = buy; src = "grid"; }
	json_array_append_new(r->rows, json_pack("[I, o, o, s]", (json_int_t)r->start,
				isfinite(price) && isfinite(cop) && cop > 0 ? json_real(round(1e5*price/cop)/1e5) : json_null(),
				isfinite(price) ? json_real(round(1e5*price)/1e5) : json_null(), src));
}

static json_t *hp_heat_history(data_t *d, long long from) {
	hp_hist_row_t r = { .d = d, .rows = json_array() };
	MYSQL_BIND param[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from } };
	MYSQL_BIND result[8] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start } };

	for (int k = 0; k < 6; k++) result[1 + k] = (MYSQL_BIND){ .buffer_type = MYSQL_TYPE_DOUBLE,
		.buffer = &r.v[k], .is_null = &r.null[k] };
	result[7] = (MYSQL_BIND){ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.cost, .is_null = &r.cost_null };
	if (do_mysql_query_rows(d, result, "SELECT n.netload_start, n.netload_grid_in, n.netload_grid_out, "
				"n.netload_bat_out, n.netload_t_out, p.buy, p.sell, dp.dayplan_cost FROM netload n "
				"LEFT JOIN v_electricity_price p ON p.epex_start = n.netload_start "
				"LEFT JOIN dayplan dp ON dp.dayplan_start = n.netload_start "
				"WHERE n.netload_start >= ? ORDER BY n.netload_start", param, hp_hist_row, &r)) {
		json_decref(r.rows);
		return json_null();
	}
	return r.rows;
}

/* what the planner decided in the past quarters (the table dayplan), from
 * from until the current quarter, for the strips of the charts:
 * [start, command, heat (null), kW AC of CHARGE/DISCHARGE (null)]; without
 * the column dayplan_power (ALTER in dayplan.sql) without the power */
typedef struct plan_hist_row_s {
	long long start;
	char cmd[17], heat[11];
	unsigned long cmd_len, heat_len;
	double power;
	my_bool heat_null, power_null;
	json_t *rows;
} plan_hist_row_t;

static void plan_hist_row(void *priv) {
	plan_hist_row_t *r = priv;

	r->cmd[r->cmd_len < 16 ? r->cmd_len : 16] = '\0';
	r->heat[r->heat_len < 10 ? r->heat_len : 10] = '\0';
	json_array_append_new(r->rows, json_pack("[I, s, o, o]", (json_int_t)r->start, r->cmd,
				r->heat_null ? json_null() : json_string(r->heat),
				r->power_null ? json_null() : json_real(round(r->power/100)/10)));
}

static json_t *plan_history(data_t *d, long long from) {
	static plan_hist_row_t r;
	time_t t = time(NULL);
	long long until = t - t%DAYPLAN_QUARTER;
	MYSQL_BIND param[2] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &until },
	};
	MYSQL_BIND result[4] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start },
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = r.cmd, .buffer_length = 16, .length = &r.cmd_len },
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = r.heat, .buffer_length = 10, .length = &r.heat_len,
			.is_null = &r.heat_null },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.power, .is_null = &r.power_null },
	};
	// the query with dayplan_power failed (no column, see dayplan.sql, or
	// the database had a problem): without it for an hour, then again (a
	// failure for good would leave the history without power, no gradient
	// in the strip, until a restart)
	static time_t no_power;
	time_t mono = monotonic_s();

	r.rows = json_array();
	if (no_power && mono - no_power >= 3600) no_power = 0;
	if (!no_power) {
		r.power_null = 0;
		if (!do_mysql_query_rows(d, result, "SELECT dayplan_start, dayplan_command, "
					"dayplan_heat, dayplan_power FROM dayplan WHERE dayplan_start >= ? AND "
					"dayplan_start < ? ORDER BY dayplan_start", param, plan_hist_row, &r))
			return r.rows;
		VERBOSE("day planner: the history of the plan without dayplan_power (ALTER TABLE in "
				"dayplan.sql?), trying again in an hour");
		no_power = mono ? mono : 1;
	}
	json_decref(r.rows);
	r.rows = json_array();
	r.power_null = 1;
	if (do_mysql_query_rows(d, result, "SELECT dayplan_start, dayplan_command, dayplan_heat "
				"FROM dayplan WHERE dayplan_start >= ? AND dayplan_start < ? ORDER BY "
				"dayplan_start", param, plan_hist_row, &r)) {
		json_decref(r.rows);
		r.rows = json_array();
	}
	return r.rows;
}

static json_t *get_prices(data_t *d) {
	time_t t = time(NULL), now = monotonic_s(), day_start = local_day_start(t);
	long long from = day_start;
	static time_t zp_failed;
	price_row_t p = { .rows = json_array() };
	MYSQL_BIND param[3] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from },
	};
	MYSQL_BIND result[3] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &p.start },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &p.buy, .is_null = &p.buy_null },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &p.sell, .is_null = &p.sell_null },
	};

	if (prices.json && prices.day_start == day_start &&
			now - prices.fetched < (prices.failed ? PRICES_RETRY : PRICES_REFRESH)) {
		json_decref(p.rows);
		return json_incref(prices.json);
	}

	// the http thread waits for the mysql thread, never with d->mutex
	if (zp_query(d, result, ZP_ELECTRICITY, param, "SELECT epex_start, CAST(buy AS SIGNED), "
				"CAST(sell AS SIGNED) FROM v_electricity_price "
				"WHERE epex_start >= ? ORDER BY epex_start",
				param, price_row, &p, NULL, &zp_failed)) {
		json_decref(p.rows);
		// keep showing the old prices of today, if there are any
		if (prices.json && prices.day_start == day_start) {
			prices.failed = 1;
			prices.fetched = now;
			return json_incref(prices.json);
		}
		return json_pack("{s: s}", "error", "unable to get the prices from the database");
	}

	json_decref(prices.json);
	prices.json = json_pack("{s: I, s: s, s: o}", "day_start", (json_int_t)day_start,
			"unit", "millicent/kWh", "prices", p.rows);

	// the gas price is extra: without it the chart still shows electricity
	{
		json_t *gas = get_gas_prices(d, from);
		if (gas) json_object_set_new(prices.json, "gas", gas);
		else json_object_set_new(prices.json, "gas_error",
				json_string("unable to get the gas prices from the database"));
		json_object_set_new(prices.json, "gas_unit", json_string("millicent/m3"));
		json_object_set_new(prices.json, "kwh_per_m3", json_real(KWH_PER_M3));
	}
	prices.fetched = now;
	prices.day_start = day_start;
	prices.failed = 0;

	return json_incref(prices.json);
}

/* what turns the gas and electricity prices into prices of heat, now:
 * the boiler efficiency and the COP of the aircos, for the units of
 * heat_units() (as the planner), each at HEAT_LOAD of its output, at the
 * median of the fresh outdoor temperatures; the same COP for the whole
 * chart, there is no weather forecast */
#define HEAT_LOAD		0.5	/* maintaining the temperature */
#define OUTDOOR_MAX_AGE		3600	/* s */

static int cmp_double(const void *a, const void *b) {
	double x = *(const double*)a, y = *(const double*)b;
	return x < y ? -1 : x > y;
}

static json_t *heat_json(data_t *d) {
	config_t *c = &d->cfg;
	double t[16], t_out = 0, cop = 0;
	int n = 0, n20 = 0, n25 = 0;
	time_t now = monotonic_s();

	pthread_mutex_lock(&d->mutex);
	for (int i = 0; i < c->no_outdoor && n < 16; i++)
		if (c->outdoor[i]->valid && !c->outdoor[i]->offline && now - c->outdoor[i]->when <= OUTDOOR_MAX_AGE)
			t[n++] = c->outdoor[i]->temp;
	heat_units(d, &n20, &n25);
	pthread_mutex_unlock(&d->mutex);

	if (n) {
		qsort(t, n, sizeof(*t), cmp_double);
		t_out = n%2 ? t[n/2] : (t[n/2 - 1] + t[n/2])/2;
		// nothing heats now: what one FTXP20 would do
		cop = cop_5mxm90n(n20 + n25 ? n20 + n25 : 1, t_out, HEAT_LOAD, n25 > 0, NULL, NULL);
	}

	return json_pack("{s: f, s: o, s: o, s: i, s: i, s: f}",
			"gas_efficiency", c->boiler_efficiency,
			"cop", n ? json_real(round(1000*cop)/1000) : json_null(),
			"t_out", n ? json_real(round(10*t_out)/10) : json_null(),
			"heating_ftxp20", n20, "heating_ftxp25", n25,
			"load", HEAT_LOAD);
}

/* the energy table: kWh and EUR per quarter (today), hour (48 h), day (31),
 * month (24) and year, from the view v_energy_quarter (dayplan.sql) */
#define ENERGY_COLS	13
static const char *energy_cols[ENERGY_COLS] = { "pv", "bat_in", "loss", "bat_out", "grid_in",
	"grid_out", "usage", "solar_eur", "grid_eur", "battery_eur", "savings_eur", "benefit_eur", "priced" };

/* the solar accounting per period (v_solar_account, SOLAR_ACCOUNTING.md) */
#define SOLAR_COLS	11
static const char *solar_cols[SOLAR_COLS] = { "pv", "pv_house", "pv_bat", "pv_grid", "bat_house_solar",
	"bat_grid_solar", "loss_solar", "grid_bat", "bat_grid_grid", "pv_grid_eur", "bat_grid_solar_eur" };

typedef struct energy_row_s {
	long long start, quarters;
	double v[ENERGY_COLS > SOLAR_COLS ? ENERGY_COLS : SOLAR_COLS];
	my_bool null[ENERGY_COLS > SOLAR_COLS ? ENERGY_COLS : SOLAR_COLS];
	const char **cols;	/* NULL: energy_cols */
	int ncols;
	json_t *rows;
} energy_row_t;

static void energy_row(void *priv) {
	energy_row_t *r = priv;
	json_t *o = json_pack("{s: I, s: I}", "start", (json_int_t)r->start, "quarters", (json_int_t)r->quarters);
	const char **cols = r->cols ? r->cols : energy_cols;
	int ncols = r->cols ? r->ncols : ENERGY_COLS;

	for (int k = 0; k < ncols; k++)
		json_object_set_new(o, cols[k], r->null[k] ? json_null() :
				json_real(round(1000*r->v[k])/1000));
	json_array_append_new(r->rows, o);
}

/* the planner's CHARGE and DISCHARGE and the rules of the battery plan
 * (v_follow, dayplan.sql) since from: per command and rule */
typedef struct follow_row_s {
	char command[17], rule[9];
	unsigned long command_len, rule_len;
	my_bool rule_null;
	long long quarters, pulses;
	double v[5];
	my_bool null[5];
	json_t *rows;
} follow_row_t;

static void follow_row(void *priv) {
	follow_row_t *r = priv;
	static const char *names[5] = { "follow_h", "wrong_kwh", "wrong_eur", "both_kwh", "both_eur" };
	json_t *o = json_pack("{s: s#, s: o, s: I, s: I}", "command", r->command, (int)r->command_len,
			"rule", r->rule_null ? json_null() : json_stringn(r->rule, r->rule_len),
			"quarters", (json_int_t)r->quarters, "pulses", (json_int_t)r->pulses);

	for (int k = 0; k < 5; k++) json_object_set_new(o, names[k], r->null[k] ? json_null() :
			json_real(round(1000*r->v[k])/1000));
	json_array_append_new(r->rows, o);
}

static json_t *follow_json(data_t *d, long long from) {
	follow_row_t r = { .rows = json_array() };
	MYSQL_BIND param[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from } };
	MYSQL_BIND result[9] = {
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = r.command, .buffer_length = sizeof(r.command) - 1,
			.length = &r.command_len },
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = r.rule, .buffer_length = sizeof(r.rule) - 1,
			.length = &r.rule_len, .is_null = &r.rule_null },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.quarters },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.pulses },
	};

	for (int k = 0; k < 5; k++) result[4 + k] = (MYSQL_BIND){ .buffer_type = MYSQL_TYPE_DOUBLE,
		.buffer = &r.v[k], .is_null = &r.null[k] };
	if (do_mysql_query_rows(d, result, "SELECT command, follow, COUNT(*), SUM(pulse_wh IS NOT NULL), "
				"SUM(follow_s)/3600, SUM(wrong_kwh), SUM(wrong_eur), SUM(both_kwh), SUM(both_eur) "
				"FROM v_follow WHERE start >= ? GROUP BY command, follow ORDER BY 1, 2",
				param, follow_row, &r)) {
		json_decref(r.rows);
		return json_null();
	}
	return r.rows;
}

static json_t *energy_json(data_t *d) {
	static const struct { const char *name, *group; long long back; } per[] = {
		{ "quarter", "start", 0 },
		{ "hour", "FLOOR(start/3600)", 2*86400LL },
		{ "day", "DATE(FROM_UNIXTIME(start))", 31*86400LL },
		{ "month", "DATE_FORMAT(FROM_UNIXTIME(start), '%Y-%m')", 731*86400LL },
		{ "year", "YEAR(FROM_UNIXTIME(start))", 50*366*86400LL },
	};
	json_t *j = json_object();
	time_t now = time(NULL);
	struct tm tm;

	localtime_r(&now, &tm);
	tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
	tm.tm_isdst = -1;
	long long today = mktime(&tm);
	for (size_t i = 0; i < sizeof(per)/sizeof(per[0]); i++) {
		char q[1200];
		long long from = per[i].back ? today - per[i].back : today;
		energy_row_t r = { .rows = json_array() };
		MYSQL_BIND param[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from } };
		MYSQL_BIND result[2 + ENERGY_COLS];
		memset(result, 0, sizeof(result));
		result[0] = (MYSQL_BIND){ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start };
		result[1] = (MYSQL_BIND){ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.quarters };
		for (int k = 0; k < ENERGY_COLS; k++)
			result[2 + k] = (MYSQL_BIND){ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.v[k],
				.is_null = &r.null[k] };
		snprintf(q, sizeof(q), "SELECT MIN(start), COUNT(*), SUM(pv), SUM(bat_in), SUM(loss), "
				"SUM(bat_out), SUM(grid_in), SUM(grid_out), SUM(e_usage), SUM(solar_eur), "
				"SUM(grid_eur), SUM(battery_eur), SUM(savings_eur), SUM(benefit_eur), "
				"SUM(buy IS NOT NULL) FROM v_energy_quarter WHERE start >= ? GROUP BY %s "
				"ORDER BY 1", per[i].group);
		if (do_mysql_query_rows(d, result, q, param, energy_row, &r)) {
			json_decref(r.rows);
			json_decref(j);
			return NULL;
		}
		json_object_set_new(j, per[i].name, r.rows);
	}
	// where the solar went, per period (null: not there, or not yet
	// accounted)
	json_t *sj = json_object();
	for (size_t i = 0; i < sizeof(per)/sizeof(per[0]); i++) {
		char q[1200];
		long long from = per[i].back ? today - per[i].back : today;
		energy_row_t r = { .rows = json_array(), .cols = solar_cols, .ncols = SOLAR_COLS };
		MYSQL_BIND param[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from } };
		MYSQL_BIND result[2 + SOLAR_COLS];
		memset(result, 0, sizeof(result));
		result[0] = (MYSQL_BIND){ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start };
		result[1] = (MYSQL_BIND){ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.quarters };
		for (int k = 0; k < SOLAR_COLS; k++)
			result[2 + k] = (MYSQL_BIND){ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.v[k],
				.is_null = &r.null[k] };
		snprintf(q, sizeof(q), "SELECT MIN(start), COUNT(*), SUM(pv), SUM(pv_house), SUM(pv_bat), "
				"SUM(pv_grid), SUM(bat_house_solar), SUM(bat_grid_solar), SUM(loss_solar), "
				"SUM(grid_bat), SUM(bat_grid_grid), SUM(pv_grid_eur), SUM(bat_grid_solar_eur) "
				"FROM v_solar_account WHERE start >= ? GROUP BY %s ORDER BY 1", per[i].group);
		if (do_mysql_query_rows(d, result, q, param, energy_row, &r)) {
			json_decref(r.rows);
			json_decref(sj);
			sj = NULL;
			break;
		}
		json_object_set_new(sj, per[i].name, r.rows);
	}
	if (sj) {
		// what the battery holds now, by origin (the last quarter)
		long long last = 0;
		double pool[2];
		my_bool pn[2] = { 1, 1 }, ln = 1;
		MYSQL_BIND res[3] = {
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &last, .is_null = &ln },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &pool[0], .is_null = &pn[0] },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &pool[1], .is_null = &pn[1] },
		};
		if (do_mysql_query(d, res, "SELECT sa_start, sa_pool_solar, sa_pool_grid "
					"FROM solar_account ORDER BY sa_start DESC LIMIT 1", NULL) < 0) ln = 1;
		json_object_set_new(sj, "pool", ln || pn[0] || pn[1] ? json_null() :
				json_pack("{s: I, s: f, s: f}", "start", (json_int_t)last,
					"solar", round(1000*pool[0])/1000, "grid", round(1000*pool[1])/1000));
		pthread_mutex_lock(&d->solar_mutex);
		json_object_set_new(sj, "accounted", json_integer(d->sa_done));
		pthread_mutex_unlock(&d->solar_mutex);
	}
	json_object_set_new(j, "solar", sj ? sj : json_null());
	// the rules of the battery plan with the planner's CHARGE and
	// DISCHARGE (v_follow; null: not there, see dayplan.sql)
	json_object_set_new(j, "follow", json_pack("{s: o, s: o}", "today", follow_json(d, today),
				"week", follow_json(d, today - 6*86400LL)));
	json_object_set_new(j, "now", json_integer(now));
	return j;
}

static void http_handler(const char *path, http_response_t *r, void *priv) {
	data_t *d = priv;

	if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
		r->status = 200;
		r->type = "text/html; charset=utf-8";
		r->body = status_html;
		r->len = status_html_len;
	} else if (!strcmp(path, "/prices.json")) {
		json_t *p = get_prices(d);
		char *text;

		// now: the clock of domoctopus, for the marker (the cached
		// object is only used by this thread, so it may be changed)
		json_object_set_new(p, "now", json_integer(time(NULL)));
		json_object_set_new(p, "heat", heat_json(d));
		json_object_set_new(p, "soc", soc_history(d,
					json_integer_value(json_object_get(p, "day_start"))));
		json_object_set_new(p, "cost", cost_history(d,
					json_integer_value(json_object_get(p, "day_start"))));
		json_object_set_new(p, "hp_heat_hist", hp_heat_history(d,
					json_integer_value(json_object_get(p, "day_start"))));
		json_object_set_new(p, "plan_hist", plan_history(d,
					json_integer_value(json_object_get(p, "day_start"))));
		text = json_dumps(p, JSON_COMPACT);
		json_decref(p);

		if (!text) {
			r->status = 500;
			r->body = "unable to make prices.json\n";
			return;
		}
		r->status = 200;
		r->type = "application/json";
		r->body = r->to_free = text;
		r->len = strlen(text);
	} else if (!strcmp(path, "/netwatch.json")) {
		json_t *t = netwatch_json(d);
		char *text = json_dumps(t, JSON_COMPACT|JSON_REAL_PRECISION(13));

		json_decref(t);
		if (!text) {
			r->status = 500;
			r->body = "unable to make netwatch.json\n";
			return;
		}
		r->status = 200;
		r->type = "application/json";
		r->body = r->to_free = text;
		r->len = strlen(text);
	} else if (!strcmp(path, "/transformer.json")) {
		json_t *t = trafo_hist_json(d);
		char *text = json_dumps(t, JSON_COMPACT);

		json_decref(t);
		if (!text) {
			r->status = 500;
			r->body = "unable to make transformer.json\n";
			return;
		}
		r->status = 200;
		r->type = "application/json";
		r->body = r->to_free = text;
		r->len = strlen(text);
	} else if (!strcmp(path, "/energy.json")) {
		json_t *e = energy_json(d);
		char *text = e ? json_dumps(e, JSON_COMPACT|JSON_REAL_PRECISION(10)) : NULL;

		json_decref(e);
		if (!text) {
			r->status = 500;
			r->body = "unable to read the energy table (v_energy_quarter, dayplan.sql)\n";
			return;
		}
		r->status = 200;
		r->type = "application/json";
		r->body = r->to_free = text;
		r->len = strlen(text);
	} else if (!strcmp(path, "/status.json")) {
		json_t *s;
		char *text;

		pthread_mutex_lock(&d->mutex);
		s = status_json(d);
		text = json_dumps(s, JSON_INDENT(1)|JSON_REAL_PRECISION(10));
		json_decref(s);
		pthread_mutex_unlock(&d->mutex);

		if (!text) {
			r->status = 500;
			r->body = "unable to make status.json\n";
			return;
		}
		r->status = 200;
		r->type = "application/json";
		r->body = r->to_free = text;
		r->len = strlen(text);
	}
}

static void usage(const char *argv0) {
	fprintf(stderr, "usage: %s [-c config] [-t] [-q] [-v] [-h]\n"
			"  -c  configuration file (default " CONFIG_DEFAULT_PATH ")\n"
			"  -t  check the configuration file and exit\n"
			"  -q  quiet, only print warnings and errors\n"
			"  -v  verbose logging of all subsystems (heating, trv, sensors,\n"
			"      boiler, mqtt, inverters, mangrid, database, p1, arduino),\n"
			"      without it each has a switch \"<name> debug\" in HA; not the\n"
			"      debug text of CAN 0x561 and the details of netwatch: only their\n"
			"      switches \"CAN text debug\" and \"Netwatch debug\"\n"
			"  -h  show this help\n", argv0);
}

/* the price fetch (pricefetch.h): the database side of pf_store, through
 * the mysql thread; the row with no successor is the end of the chain */
typedef struct pf_end_row_s {
	long long id, start, known;
	int n;
} pf_end_row_t;

static void pf_end_row(void *priv) {
	((pf_end_row_t*)priv)->n++;
}

static int pf_db_end(void *priv, long long *id, time_t *start, int *known) {
	pf_end_row_t r = { 0 };
	MYSQL_BIND res[3] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.id },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.known },
	};

	if (do_mysql_query_rows(priv, res, "SELECT e.epex_id, e.epex_start, e.epex_price IS NOT NULL "
				"FROM epex e LEFT JOIN epex n ON n.prev_epex_id = e.epex_id "
				"WHERE n.epex_id IS NULL ORDER BY e.epex_start DESC LIMIT 1",
				NULL, pf_end_row, &r)) return -1;
	if (!r.n) return 1;
	*id = r.id;
	*start = r.start;
	*known = r.known;
	return 0;
}

static int pf_db_price(void *priv, long long id, const char *price) {
	unsigned long len = strlen(price);
	MYSQL_BIND par[2] = {
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = (char*)price, .buffer_length = len, .length = &len },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &id },
	};

	return do_mysql_query(priv, NULL, "UPDATE epex SET epex_price = ? WHERE epex_id = ?", par) < 0 ? -1 : 0;
}

static int pf_db_add(void *priv, long long prev, time_t start, long long *id) {
	long long st = start;
	my_bool prev_null = !prev;
	MYSQL_BIND par[2] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &prev, .is_null = &prev_null },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &st },
	};
	// (without a result: the id of the new row, the statement's own
	// insert id, so the shared connection is no problem)
	int r = do_mysql_query(priv, NULL, "INSERT INTO epex (prev_epex_id, epex_start) VALUES (?, ?)", par);

	if (r <= 0) return -1;
	*id = r;
	return 0;
}

typedef struct fetch_buf_s {
	char *p;
	size_t len, size, max;
} fetch_buf_t;

static size_t fetch_write(char *data, size_t size, size_t n, void *priv) {
	fetch_buf_t *b = priv;
	size_t len = size*n;

	if (b->len + len + 1 > b->size) {
		if (b->len + len + 1 > b->max) return 0;
		size_t ns = (b->len + len + 1)*2;
		char *np = realloc(b->p, ns);
		if (!np) return 0;
		b->p = np;
		b->size = ns;
	}
	memcpy(b->p + b->len, data, len);
	b->len += len;
	b->p[b->len] = '\0';
	return len;
}

/* a GET (post NULL) or a POST of url with the headers (NULL ended, may be
 * NULL), at most max bytes; the answer ("" when empty) with its HTTP code
 * in *code, NULL when there is none (err); fetch.user_agent if set */
static char *fetch_http(const config_t *c, const char *url, const char *const *headers, const char *post,
		size_t max, long timeout, long *code, char *err, size_t errsize) {
	fetch_buf_t b = { .max = max };
	struct curl_slist *h = NULL;
	CURL *ch;
	CURLcode ret;

	*code = 0;
	if (!(ch = curl_easy_init())) {
		snprintf(err, errsize, "curl_easy_init failed");
		return NULL;
	}
	for (int i = 0; headers && headers[i]; i++) h = curl_slist_append(h, headers[i]);
	curl_easy_setopt(ch, CURLOPT_URL, url);
	curl_easy_setopt(ch, CURLOPT_WRITEFUNCTION, fetch_write);
	curl_easy_setopt(ch, CURLOPT_WRITEDATA, &b);
	curl_easy_setopt(ch, CURLOPT_TIMEOUT, timeout);
	curl_easy_setopt(ch, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(ch, CURLOPT_HTTPHEADER, h);
	curl_easy_setopt(ch, CURLOPT_NOSIGNAL, 1L);
	if (c->fetch_user_agent) curl_easy_setopt(ch, CURLOPT_USERAGENT, c->fetch_user_agent);
	if (post) {
		curl_easy_setopt(ch, CURLOPT_POST, 1L);
		curl_easy_setopt(ch, CURLOPT_POSTFIELDS, post);
	}
	ret = curl_easy_perform(ch);
	curl_easy_getinfo(ch, CURLINFO_RESPONSE_CODE, code);
	curl_easy_cleanup(ch);
	curl_slist_free_all(h);
	if (ret != CURLE_OK) {
		if (b.len + 1 >= b.max) snprintf(err, errsize, "the answer is too long");
		else snprintf(err, errsize, "%s (curl %d)", curl_easy_strerror(ret), (int)ret);
		free(b.p);
		return NULL;
	}
	if (!b.p) b.p = strdup("");
	return b.p;
}

/* a GET that must answer 200, NULL otherwise (err) */
static char *fetch_get(const config_t *c, const char *url, const char *const *headers, size_t max,
		char *err, size_t errsize) {
	long code;
	char *text = fetch_http(c, url, headers, NULL, max, 60, &code, err, errsize);

	if (text && code != 200) {
		snprintf(err, errsize, "HTTP %ld%s%.120s", code, *text ? ": " : "", text);
		free(text);
		return NULL;
	}
	if (text && !*text) {
		snprintf(err, errsize, "an empty answer");
		free(text);
		return NULL;
	}
	return text;
}

/* the answer for the day that starts at day, NULL on an error (err) */
static char *pf_get(const config_t *c, time_t day, char *err, size_t errsize) {
	char url[512], d0[16], d1[16];

	pf_date(day, d0, sizeof(d0));
	pf_date(pf_midnight(day, 1), d1, sizeof(d1));
	snprintf(url, sizeof(url), "%s?start=%s&end=%s&type=electricity&granularity=quarter",
			c->pricefetch_url, d0, d1);
	return fetch_get(c, url, NULL, 1 << 20, err, errsize);
}

/* the end of a round of fetcher k: downloaded (something was asked),
 * stored (rows), the next round; a warning when a problem starts or
 * changes, a line when it is over */
static void fetch_done(data_t *d, int k, int problem, int downloaded, int stored, time_t next, const char *result) {
	struct fetch_s *f = &d->fetch[k];
	time_t now = time(NULL);

	pthread_mutex_lock(&d->pf_mutex);
	if (problem && (!f->problem || strcmp(f->result, result)))
		WARNING("%s: %s", fetch_info[k].name, result);
	else if (!problem && f->problem) VERBOSE("%s: fine again (%s)", fetch_info[k].name, result);
	if (downloaded) f->tried = now;
	if (!problem) f->ok = now;
	if (stored) f->stored = now;
	f->next = next;
	f->problem = problem;
	snprintf(f->result, sizeof(f->result), "%s", result);
	pthread_mutex_unlock(&d->pf_mutex);
}

/* price_fetch.after o'clock on the day that starts at day */
static time_t pf_after(const config_t *c, time_t day) {
	struct tm tm;

	localtime_r(&day, &tm);
	tm.tm_hour = c->pricefetch_after;
	tm.tm_min = tm.tm_sec = 0;
	tm.tm_isdst = -1;
	return mktime(&tm);
}

/* one round: from the day the chain ends in up to today, and tomorrow
 * from price_fetch.after; a day that isn't complete (yet) stops it; the
 * next round: up to date (the prices until the end of tomorrow): at
 * 'after' o'clock the day before the first day without prices, not there
 * yet: after interval s, a problem: after 5 minutes */
static void pf_round(data_t *d) {
	const config_t *c = &d->cfg;
	pf_db_t db = { pf_db_end, pf_db_price, pf_db_add, d };
	time_t now = time(NULL), day, last, start;
	long long id;
	int known, r, problem = 0, total = 0, downloaded = 0, waiting = 0;
	char result[256] = "", err[200] = "", stored_day[16] = "";
	struct tm tm;

	localtime_r(&now, &tm);
	last = pf_midnight(now, tm.tm_hour >= c->pricefetch_after ? 1 : 0);
	if ((r = pf_db_end(d, &id, &start, &known)) < 0) {
		snprintf(result, sizeof(result), "the database didn't answer");
		problem = 1;
		start = 0;
	} else {
		day = r ? pf_midnight(now, 0) : pf_midnight(start, 0);
		if (day > last) snprintf(result, sizeof(result), "up to date, nothing to fetch");
		for (int k = 0; day <= last && k < 62; k++, day = pf_midnight(day, 1)) {
			char *text, date[16];
			pf_day_t pd;
			int added;

			pf_date(day, date, sizeof(date));
			downloaded = 1;
			if (!(text = pf_get(c, day, err, sizeof(err)))) {
				snprintf(result, sizeof(result), "fetching %s failed: %s", date, err);
				problem = 1;
				break;
			}
			r = pf_parse(text, day, &pd, err, sizeof(err));
			free(text);
			if (r == 1 && day == last && last > pf_midnight(now, 0)) {
				snprintf(result, sizeof(result), "the prices of %s are not there yet (%s)", date, err);
				waiting = 1;
				break;
			}
			if (r) {
				snprintf(result, sizeof(result), "the prices of %s %s: %s", date,
						r == 1 ? "are not complete" : "are not usable", err);
				problem = 1;
				break;
			}
			r = pf_store(&db, &pd, &added, err, sizeof(err));
			if (added) {
				total += added;
				snprintf(stored_day, sizeof(stored_day), "%s", date);
				VERBOSE("prices: %d quarters of %s stored", added, date);
			}
			if (r) {
				snprintf(result, sizeof(result), "storing %s: %s", date, err);
				problem = 1;
				break;
			}
			snprintf(result, sizeof(result), "%d quarters stored, up to date", total);
		}
		if (pf_db_end(d, &id, &start, &known) < 0) start = 0;
	}

	time_t next;
	if (problem) next = now + (c->pricefetch_interval < 300 ? c->pricefetch_interval : 300);
	else if (waiting || !start) next = now + c->pricefetch_interval;
	else {
		next = pf_after(c, pf_midnight(pf_midnight(start, 0), -1));
		if (next <= now) next = now + c->pricefetch_interval;
	}
	fetch_done(d, FETCH_PRICES, problem, downloaded, total, next, result);
	pthread_mutex_lock(&d->pf_mutex);
	if (total) snprintf(d->fetch[FETCH_PRICES].day, sizeof(d->fetch[FETCH_PRICES].day), "%s", stored_day);
	if (start) d->fetch[FETCH_PRICES].until = start;
	pthread_mutex_unlock(&d->pf_mutex);
}

/* the next time it is minute past the hour, after now */
static time_t fetch_hourly(time_t now, int minute) {
	struct tm tm;
	time_t t;

	localtime_r(&now, &tm);
	tm.tm_min = minute;
	tm.tm_sec = 0;
	tm.tm_isdst = -1;
	t = mktime(&tm);
	return t > now ? t : t + 3600;
}

/* the rows into the table ned (REPLACE, 500 at a time, as the Python
 * scripts), fetched now; volume with vdec decimals; a lastupdate of 0 is
 * now when upd_now (Open-Meteo has none), else it stays 0 (NED: none
 * given); the number stored, -1 on an error */
static int ned_store(data_t *d, const fx_rows_t *rows, time_t now, int vdec, int upd_now) {
	size_t size = 200 + 500*120;
	char *q = malloc(size);
	int stored = 0;

	if (!q) return -1;
	for (int k = 0; k < rows->n; k += 500) {
		size_t len = snprintf(q, size, "REPLACE INTO ned (ned_start, ned_type, ned_classification, ned_capacity, "
				"ned_volume, ned_lastupdate, ned_fetched) VALUES ");
		for (int i = k; i < rows->n && i < k + 500; i++) {
			const fx_row_t *r = &rows->r[i];
			len += snprintf(q + len, size - len, "%s(%lld, %d, %d, %.3f, %.*f, %lld, %lld)", i > k ? ", " : "",
					r->start, r->type, r->cls, r->cap, vdec, r->vol, r->upd || !upd_now ? r->upd : (long long)now,
					(long long)now);
		}
		if (do_mysql_query(d, NULL, q, NULL) < 0) {
			free(q);
			return -1;
		}
		stored += rows->n - k < 500 ? rows->n - k : 500;
	}
	free(q);
	return stored;
}

/* the sun at home (as attic/solar_fetch.py did): every hour, the forecast of the
 * coming days_ahead days and the last day */
static void fetch_solar(data_t *d) {
	const config_t *c = &d->cfg;
	char url[600], query[512], err[200] = "", result[256];
	time_t now = time(NULL);
	fx_rows_t rows = { 0 };
	char *text;
	int n = 0, problem = 1;

	if (!c->dayplan_lat && !c->dayplan_lon) {
		snprintf(result, sizeof(result), "no location: day_planner.latitude and longitude");
		fetch_done(d, FETCH_SOLAR, 1, 0, 0, now + 3600, result);
		return;
	}
	om_solar_query(query, sizeof(query), c->dayplan_lat, c->dayplan_lon, c->fetch_solar_days);
	snprintf(url, sizeof(url), "%s?%s", OM_FORECAST, query);
	if (!(text = fetch_get(c, url, NULL, 8 << 20, err, sizeof(err))))
		snprintf(result, sizeof(result), "Open-Meteo: %s", err);
	else if (om_solar_parse(text, &rows, err, sizeof(err)))
		snprintf(result, sizeof(result), "Open-Meteo: %s", err);
	else if ((n = ned_store(d, &rows, now, 3, 1)) < 0)
		snprintf(result, sizeof(result), "storing failed");
	else {
		snprintf(result, sizeof(result), "%d values stored", n);
		problem = 0;
	}
	free(text);
	fx_rows_free(&rows);
	fetch_done(d, FETCH_SOLAR, problem, 1, problem ? 0 : n,
			problem ? now + 300 : fetch_hourly(now, c->fetch_solar_minute), result);
}

/* the German wind and solar index and the temperature of De Bilt (as
 * de_weather.py; the archive of the past stays de_weather.py --archive) */
static void fetch_de_weather(data_t *d) {
	const config_t *c = &d->cfg;
	char url[1024], query[900], err[200] = "", result[256];
	time_t now = time(NULL);
	fx_rows_t rows = { 0 };
	char *text;
	int n = 0, problem = 1;

	om_de_query(query, sizeof(query), c->fetch_de_back, c->fetch_de_ahead);
	snprintf(url, sizeof(url), "%s?%s", OM_FORECAST, query);
	if (!(text = fetch_get(c, url, NULL, 32 << 20, err, sizeof(err))))
		snprintf(result, sizeof(result), "Open-Meteo: %s", err);
	else if (om_de_parse(text, now, &rows, err, sizeof(err)))
		snprintf(result, sizeof(result), "Open-Meteo: %s", err);
	else if (!rows.n)
		snprintf(result, sizeof(result), "Open-Meteo: no quarters");
	else if ((n = ned_store(d, &rows, now, 4, 1)) < 0)
		snprintf(result, sizeof(result), "storing failed");
	else {
		snprintf(result, sizeof(result), "%d values stored", n);
		problem = 0;
	}
	free(text);
	fx_rows_free(&rows);
	fetch_done(d, FETCH_DE_WEATHER, problem, 1, problem ? 0 : n,
			problem ? now + 300 : fetch_hourly(now, c->fetch_de_minute), result);
}

/* a string parameter */
#define PO_STR(s, l) { .buffer_type = MYSQL_TYPE_STRING, .buffer = (s), .buffer_length = (l), .length = &(l) }

/* the outages of EDF's power stations (as attic/plants_fetch.py did): every hour
 * the CSV of all publications, the current ones into plant_outage, what
 * has gone out of it deleted */
static void fetch_plants(data_t *d) {
	const config_t *c = &d->cfg;
	char err[200] = "", result[256];
	time_t now = time(NULL);
	long long fetched = now;
	plant_outage_t *o = NULL;
	int n = 0, stored = 0, problem = 1;
	long code = 0;
	size_t len = 0;
	char *text = fetch_http(c, PLANTS_URL, NULL, NULL, 64 << 20, 120, &code, err, sizeof(err));

	if (text) len = strlen(text);	/* cp1252 has no zero bytes */
	if (!text) snprintf(result, sizeof(result), "EDF: %s", err);
	else if (code != 200) snprintf(result, sizeof(result), "EDF: HTTP %ld", code);
	else if (plants_parse(text, len, &o, &n, err, sizeof(err))) snprintf(result, sizeof(result), "EDF: %s", err);
	else {
		for (stored = 0; stored < n; stored++) {
			plant_outage_t *p = &o[stored];
			unsigned long l[5] = { strlen(p->id), strlen(p->name), strlen(p->fuel), strlen(p->type),
				strlen(p->cause) };
			int version = p->version;
			/* as the script's %.1f */
			double pmax = round(p->pmax*10)/10, pavail = round(p->pavail*10)/10;
			MYSQL_BIND b[12] = {
				PO_STR(p->id, l[0]),
				{ .buffer_type = MYSQL_TYPE_LONG, .buffer = &version },
				PO_STR(p->name, l[1]),
				PO_STR(p->fuel, l[2]),
				{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &p->start },
				{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &p->end },
				PO_STR(p->type, l[3]),
				PO_STR(p->cause, l[4]),
				{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &pmax },
				{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &pavail },
				{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &p->published },
				{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &fetched },
			};
			if (do_mysql_query(d, NULL, "REPLACE INTO plant_outage (po_id, po_version, po_name, po_fuel, "
					"po_start, po_end, po_type, po_cause, po_pmax, po_pavail, po_published, po_fetched) "
					"VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)", b) < 0) break;
		}
		MYSQL_BIND del = { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &fetched };
		/* what is no longer active (or no longer in the CSV) goes, but
		 * only when all are in */
		if (stored < n || do_mysql_query(d, NULL, "DELETE FROM plant_outage WHERE po_fetched < ?", &del) < 0)
			snprintf(result, sizeof(result), "storing failed (%d of %d outages stored)", stored, n);
		else {
			snprintf(result, sizeof(result), "%d current outages stored", n);
			problem = 0;
		}
	}
	free(text);
	plants_free(o, n);
	fetch_done(d, FETCH_PLANTS, problem, code == 200, stored,
			problem ? now + 300 : fetch_hourly(now, c->fetch_plants_minute), result);
}

/* the API key of NED: $NED_KEY, else the first line of fetch.ned.key_file
 * (~ is $HOME), as ned_fetch.py; 0, or -1 (err) */
static int ned_key(const config_t *c, char *key, size_t size, char *err, size_t errsize) {
	const char *env = getenv("NED_KEY"), *file = c->fetch_ned_key_file ? c->fetch_ned_key_file : "~/.ned.key";
	char path[1024], *s, *e;
	FILE *f;

	if (env && *env) snprintf(key, size, "%s", env);
	else {
		if (file[0] == '~' && file[1] == '/') snprintf(path, sizeof(path), "%s%s", getenv("HOME") ? getenv("HOME") : "", file + 1);
		else snprintf(path, sizeof(path), "%s", file);
		if (!(f = fopen(path, "r"))) {
			snprintf(err, errsize, "no API key: %s: %s", path, strerror(errno));
			return -1;
		}
		size_t n = fread(key, 1, size - 1, f);
		key[n] = '\0';
		fclose(f);
	}
	for (s = key; isspace((unsigned char)*s); s++);
	for (e = s + strlen(s); e > s && isspace((unsigned char)e[-1]); e--);
	memmove(key, s, e - s);
	key[e - s] = '\0';
	if (!*key || strpbrk(key, "\r\n")) {
		snprintf(err, errsize, "no API key (or more than one line) in %s", env && *env ? "$NED_KEY" : file);
		return -1;
	}
	return 0;
}

/* the times of the last requests to NED: at most NED_RATE_N per
 * NED_RATE_S seconds; waits when needed; -1 when stopping */
static int ned_throttle(void) {
	static time_t t[NED_RATE_N];
	static int first, n;
	time_t now = time(NULL);

	while (n && t[first] <= now - NED_RATE_S) first = (first + 1)%NED_RATE_N, n--;
	if (n == NED_RATE_N) {
		time_t wait = t[first] + NED_RATE_S - now + 1;
		VERBOSE("ned: the rate limit of NED, waiting %ld s", (long)wait);
		if (interruptible_sleep(wait*1000)) return -1;
		now = time(NULL);
		while (n && t[first] <= now - NED_RATE_S) first = (first + 1)%NED_RATE_N, n--;
	}
	t[(first + n++)%NED_RATE_N] = now;
	return 0;
}

/* one GET of NED, the answer (200), NULL with err; HTTP 429 and 5xx are
 * tried again after a while (as ned_fetch.py) */
static char *ned_get(const config_t *c, const char *url, const char *const *headers, char *err, size_t errsize) {
	for (int attempt = 0; attempt < 5; attempt++) {
		long code;
		char *text;
		if (ned_throttle() || !keep_running) {
			snprintf(err, errsize, "stopping");
			return NULL;
		}
		if (!(text = fetch_http(c, url, headers, NULL, 16 << 20, 60, &code, err, errsize))) return NULL;
		if (code == 200) return text;
		if ((code == 429 || code >= 500) && attempt + 1 < 5) {
			free(text);
			VERBOSE("ned: HTTP %ld, waiting %d s", code, 30*(attempt + 1));
			if (interruptible_sleep(30000*(attempt + 1))) {
				snprintf(err, errsize, "stopping");
				return NULL;
			}
			continue;
		}
		const char *hint = code == 401 ? " (the API key?)" : code == 403 ?
			" (the API key, or refused: Cloudflare error 1010: another fetch.user_agent)" :
			code == 429 ? " (too many requests: 200 per 5 minutes)" : "";
		char body[120];
		snprintf(body, sizeof(body), "%s", text);
		for (char *p = body; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
		snprintf(err, errsize, "HTTP %ld%s: %s", code, hint, body);
		free(text);
		return NULL;
	}
	snprintf(err, errsize, "no answer");
	return NULL;
}

/* every page of a path (following hydra:next) as rows of type and cls;
 * the number of records, -1 on an error (err) */
static int ned_get_all(const config_t *c, const char *path, const char *const *headers, int type, int cls,
		fx_rows_t *rows, char *err, size_t errsize) {
	char url[2100], next[2048], *seen[200];
	int nseen = 0, records = 0, ret = 0;

	snprintf(next, sizeof(next), "%s", path);
	while (next[0]) {
		int dup = 0, n, skipped;	/* the page of NED: records, unusable ones */
		for (int i = 0; i < nseen; i++) if (!strcmp(seen[i], next)) dup = 1;
		if (dup) break;
		if (nseen == (int)(sizeof(seen)/sizeof(*seen))) {
			snprintf(err, errsize, "more than %d pages", nseen);
			ret = -1;
			break;
		}
		seen[nseen++] = strdup(next);
		if (!strncmp(next, "http", 4)) snprintf(url, sizeof(url), "%s", next);
		else snprintf(url, sizeof(url), "%s%s", NED_BASE, next);
		char *text = ned_get(c, url, headers, err, errsize);
		if (!text) {
			ret = -1;
			break;
		}
		n = 0;
		if (ned_page(text, type, cls, rows, &n, &skipped, next, sizeof(next), err, errsize)) ret = -1;
		free(text);
		if (ret < 0) break;
		records += n;
	}
	for (int i = 0; i < nseen; i++) free(seen[i]);
	return ret < 0 ? -1 : records;
}

/* wind, solar and load of the Netherlands (as ned_fetch.py --sql): the
 * measurements of the last days and the forecasts per type, every part
 * stored as it comes; a part that fails is reported, the others still
 * come */
static void fetch_ned(data_t *d) {
	const config_t *c = &d->cfg;
	char key[256], hdr[300], err[300] = "", first[200] = "", result[256], path[512];
	const char *headers[] = { "Accept: application/ld+json", hdr, NULL };
	time_t now = time(NULL);
	ned_span_t s[64];
	int n, stored = 0, failed = 0, parts = 0, dberr = 0, downloaded = 0;

	if (ned_key(c, key, sizeof(key), err, sizeof(err))) {
		fetch_done(d, FETCH_NED, 1, 0, 0, now + 300, err);
		return;
	}
	snprintf(hdr, sizeof(hdr), "X-AUTH-TOKEN: %s", key);
	n = ned_spans(now/86400, c->fetch_ned_back, c->fetch_ned_ahead, s, 64);
	for (int k = 0; k < NED_NTYPES && !dberr && keep_running; k++) {
		int type = ned_types[k], acts[2], na = ned_activities(type, acts);
		for (int i = 0; i < n && !dberr && keep_running; i++) {
			fx_rows_t rows = { 0 };
			int records = 0;
			char what[80], da[16], db[16];
			ned_date(da, sizeof(da), s[i].a);
			ned_date(db, sizeof(db), s[i].b - 1);
			snprintf(what, sizeof(what), "%s %s %s..%s", ned_type_name(type),
					s[i].cls == NED_FORECAST ? "forecast" : "current", da, db);
			parts++;
			for (int j = 0; j < na; j++) {
				ned_path(path, sizeof(path), type, s[i].cls, acts[j], s[i].a, s[i].b);
				downloaded = 1;
				if ((records = ned_get_all(c, path, headers, type, s[i].cls, &rows, err, sizeof(err))) < 0) break;
				if (records) {
					/* this activity first from now on */
					int a = acts[j];
					memmove(acts + 1, acts, j*sizeof(*acts));
					acts[0] = a;
					break;
				}
			}
			if (records <= 0) {
				if (!failed++) {
					if (records < 0) snprintf(first, sizeof(first), "%s: %.110s", what, err);
					else snprintf(first, sizeof(first), "%s: no data (activity %d%s)", what, acts[0],
							na > 1 ? " and the other" : "");
				}
				if (records < 0) WARNING("ned: %s: %s", what, err);
			} else {
				int m = ned_store(d, &rows, now, 3, 0);
				if (m < 0) dberr = 1;
				else stored += m;
				SUBVERBOSE(LOG_DATABASE, "ned: %s: %d quarters", what, records);
			}
			fx_rows_free(&rows);
		}
	}
	if (dberr) snprintf(result, sizeof(result), "storing failed (%d quarters stored)", stored);
	else if (failed) snprintf(result, sizeof(result), "%d quarters stored, %d of %d parts failed: %s", stored, failed,
			parts, first);
	else snprintf(result, sizeof(result), "%d quarters stored", stored);
	memset(key, 0, sizeof(key));
	memset(hdr, 0, sizeof(hdr));
	fetch_done(d, FETCH_NED, dberr || failed, downloaded, stored,
			(dberr || failed) && !stored ? now + 300 : fetch_hourly(now, c->fetch_ned_minute), result);
}

/* the login of Zonneplan (the table zonneplan_token): read every round,
 * unless a refreshed one couldn't be saved yet (dirty: then this one is
 * the only one left); refused: the refresh token Zonneplan refused (not
 * tried again: a new login is needed) */
static struct {
	char access[ZP_TOKEN_MAX], refresh[ZP_TOKEN_MAX], refused[ZP_TOKEN_MAX];
	unsigned long access_len, refresh_len;
	long long expires;
	int dirty, found;
} zp_tok;

static void zp_token_row(void *priv) {
	(void)priv;
	zp_tok.access[zp_tok.access_len < ZP_TOKEN_MAX ? zp_tok.access_len : ZP_TOKEN_MAX - 1] = '\0';
	zp_tok.refresh[zp_tok.refresh_len < ZP_TOKEN_MAX ? zp_tok.refresh_len : ZP_TOKEN_MAX - 1] = '\0';
	zp_tok.found = 1;
}

/* 1 read, 0 no row, -1 an error */
static int zp_token_load(data_t *d) {
	MYSQL_BIND result[3] = {
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = zp_tok.access, .buffer_length = ZP_TOKEN_MAX - 1,
			.length = &zp_tok.access_len },
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = zp_tok.refresh, .buffer_length = ZP_TOKEN_MAX - 1,
			.length = &zp_tok.refresh_len },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &zp_tok.expires },
	};

	zp_tok.found = 0;
	if (do_mysql_query_rows(d, result, "SELECT zt_access, zt_refresh, zt_expires FROM zonneplan_token WHERE zt_id = 1",
				NULL, zp_token_row, NULL)) return -1;
	return zp_tok.found;
}

static int zp_token_save(data_t *d, long long now) {
	unsigned long la = strlen(zp_tok.access), lr = strlen(zp_tok.refresh);
	MYSQL_BIND b[4] = {
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = zp_tok.access, .buffer_length = la, .length = &la },
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = zp_tok.refresh, .buffer_length = lr, .length = &lr },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &zp_tok.expires },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &now },
	};

	return do_mysql_query(d, NULL, "REPLACE INTO zonneplan_token (zt_id, zt_access, zt_refresh, zt_expires, zt_saved) "
			"VALUES (1, ?, ?, ?, ?)", b) < 0 ? -1 : 0;
}

/* a GET (post NULL) or POST of the API of the Zonneplan app, as its app
 * does (the headers of zonneplan_fetch.py); the answer, NULL with err when
 * it isn't 200 */
static char *zp_call(const config_t *c, const char *url, const char *post, int bearer, long *code, char *err, size_t errsize) {
	static char auth[ZP_TOKEN_MAX + 32];
	const char *headers[] = { "Content-Type: application/json;charset=utf-8", "Accept: application/json",
		"x-app-version: " ZP_APP_VERSION, "x-app-environment: production", bearer ? auth : NULL, NULL };
	char *text;

	snprintf(auth, sizeof(auth), "Authorization: Bearer %s", zp_tok.access);
	text = fetch_http(c, url, headers, post, 8 << 20, 30, code, err, errsize);
	memset(auth, 0, sizeof(auth));
	if (text && *code != 200) {
		char body[160];
		snprintf(body, sizeof(body), "%s", text);
		for (char *p = body; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
		if (*code == 429) snprintf(err, errsize, "rate limited (HTTP 429)");
		else snprintf(err, errsize, "HTTP %ld: %s", *code, body);
		free(text);
		return NULL;
	}
	return text;
}

#define ZP_LOGIN "log in: zonneplan_fetch.py --login <e-mail address> --token-sql | mariadb stroom"

/* the prices of the Zonneplan contract (as zonneplan_fetch.py --sql):
 * electricity per quarter and gas per gas day, with the login in the
 * database */
static void fetch_zonneplan(data_t *d) {
	const config_t *c = &d->cfg;
	char err[300] = "", result[256];
	time_t now = time(NULL);
	zp_rows_t rows = { 0 };
	int problem = 1, downloaded = 0, stored = 0, ne = 0;
	time_t next = fetch_hourly(now, c->fetch_zp_minute);
	long code;

	if (!zp_tok.dirty) {
		int r = zp_token_load(d);
		if (r < 0) {
			snprintf(result, sizeof(result), "reading zonneplan_token failed");
			next = now + 300;
			goto out;
		}
		if (!r) {
			snprintf(result, sizeof(result), "no login in zonneplan_token: " ZP_LOGIN);
			next = now + 300;
			goto out;
		}
	}
	if (zp_tok.expires - 120 <= now) {
		char *post, *text;
		json_t *j;
		if (!strcmp(zp_tok.refresh, zp_tok.refused)) {
			snprintf(result, sizeof(result), "the login was refused, " ZP_LOGIN);
			next = now + 300;
			goto out;
		}
		j = json_pack("{s: s, s: s}", "grant_type", "refresh_token", "refresh_token", zp_tok.refresh);
		post = json_dumps(j, JSON_COMPACT);
		json_decref(j);
		downloaded = 1;
		text = zp_call(c, ZP_TOKEN, post, 0, &code, err, sizeof(err));
		if (post) memset(post, 0, strlen(post));
		free(post);
		if (!text) {
			if (code == 400 || code == 401) {
				snprintf(zp_tok.refused, sizeof(zp_tok.refused), "%s", zp_tok.refresh);
				snprintf(result, sizeof(result), "the refresh was refused (%.80s), " ZP_LOGIN, err);
			} else snprintf(result, sizeof(result), "refreshing the login: %.200s", err);
			next = now + 300;
			goto out;
		}
		if (zp_token(text, now, zp_tok.access, zp_tok.refresh, &zp_tok.expires, err, sizeof(err))) {
			memset(text, 0, strlen(text));
			free(text);
			snprintf(result, sizeof(result), "refreshing the login: %.200s", err);
			next = now + 300;
			goto out;
		}
		memset(text, 0, strlen(text));
		free(text);
		zp_tok.dirty = 1;
		VERBOSE("zonneplan: the login refreshed");
	}
	if (zp_tok.dirty) {
		if (zp_token_save(d, now)) {
			/* the old refresh token may not work anymore: keep this one */
			snprintf(result, sizeof(result), "saving the refreshed login failed (kept, tried again)");
			next = now + 300;
			goto out;
		}
		zp_tok.dirty = 0;
	}
	for (int k = 0; k < 2; k++) {
		const char *kind = k ? "gas" : "electricity";
		char *text = zp_call(c, k ? ZP_CHART_GAS : ZP_CHART_ELECTRICITY, NULL, 1, &code, err, sizeof(err));
		downloaded = 1;
		if (!text || zp_prices(text, kind, &rows, err, sizeof(err))) {
			snprintf(result, sizeof(result), "%s: %.200s", kind, err);
			free(text);
			next = now + 300;
			goto out;
		}
		free(text);
		if (!k) ne = rows.n;
	}
	if (!rows.n) {
		snprintf(result, sizeof(result), "no prices in the answer");
		next = now + 300;
		goto out;
	}
	char *q = zp_sql(&rows, now);
	if (!q || do_mysql_query(d, NULL, q, NULL) < 0) {
		snprintf(result, sizeof(result), "storing failed");
		next = now + 300;
	} else {
		snprintf(result, sizeof(result), "%d electricity and %d gas prices stored", ne, rows.n - ne);
		stored = rows.n;
		problem = 0;
	}
	free(q);
out:
	zp_rows_free(&rows);
	fetch_done(d, FETCH_ZONNEPLAN, problem, downloaded, stored, next, result);
}

/* the tables egsi and gas_quote for gas.c */
typedef struct gas_rows_s {
	/* a row of an answer */
	long long id, start, end, first, has_price;
	double price;
	my_bool price_null;
	char source[17];
	unsigned long source_len;
	/* what was found */
	int n;
	gas_quote_t *q;
	int nq, size;
} gas_rows_t;

static void gas_count_row(void *priv) {
	((gas_rows_t*)priv)->n++;
}

static int gas_db_quote_get(void *priv, long long start, const char *source, double *price) {
	gas_rows_t r = { 0 };
	unsigned long len = strlen(source);
	MYSQL_BIND par[2] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &start },
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = (char*)source, .buffer_length = len, .length = &len },
	};
	MYSQL_BIND res[1] = { { .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.price } };

	if (do_mysql_query_rows(priv, res, "SELECT gas_quote_price FROM gas_quote WHERE gas_quote_start = ? "
				"AND gas_quote_source = ?", par, gas_count_row, &r)) return -1;
	if (r.n) *price = r.price;
	return r.n > 0;
}

static int gas_db_quote_add(void *priv, long long start, const char *source, long long end, double price, long long now) {
	unsigned long len = strlen(source);
	MYSQL_BIND par[6] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &start },
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = (char*)source, .buffer_length = len, .length = &len },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &end },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &price },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &now },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &now },
	};

	return do_mysql_query(priv, NULL, "INSERT INTO gas_quote (gas_quote_start, gas_quote_source, gas_quote_end, "
			"gas_quote_price, gas_quote_first, gas_quote_last) VALUES (?, ?, ?, ?, ?, ?)", par) < 0 ? -1 : 0;
}

static int gas_db_quote_set(void *priv, long long start, const char *source, double price, long long now) {
	unsigned long len = strlen(source);
	MYSQL_BIND par[4] = {
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &price },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &now },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &start },
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = (char*)source, .buffer_length = len, .length = &len },
	};

	return do_mysql_query(priv, NULL, "UPDATE gas_quote SET gas_quote_price = ?, gas_quote_last = ? "
			"WHERE gas_quote_start = ? AND gas_quote_source = ?", par) < 0 ? -1 : 0;
}

static void gas_quote_row(void *priv) {
	gas_rows_t *r = priv;

	if (r->nq == r->size) {
		int ns = r->size ? 2*r->size : 64;
		gas_quote_t *nq = realloc(r->q, ns*sizeof(*nq));
		if (!nq) return;
		r->q = nq;
		r->size = ns;
	}
	gas_quote_t *q = &r->q[r->nq++];
	memset(q, 0, sizeof(*q));
	q->start = r->start;
	q->end = r->end;
	q->price = r->price;
	q->first = r->first;
	snprintf(q->source, sizeof(q->source), "%.*s", (int)(r->source_len < 16 ? r->source_len : 16), r->source);
}

static int gas_db_quotes(void *priv, long long from, gas_quote_t **q, int *n) {
	gas_rows_t r = { 0 };
	MYSQL_BIND par[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from } };
	MYSQL_BIND res[5] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start },
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = r.source, .buffer_length = sizeof(r.source) - 1, .length = &r.source_len },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.end },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.price },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.first },
	};

	if (do_mysql_query_rows(priv, res, "SELECT gas_quote_start, gas_quote_source, gas_quote_end, gas_quote_price, "
				"gas_quote_first FROM gas_quote WHERE gas_quote_start >= ? ORDER BY gas_quote_start", par,
				gas_quote_row, &r)) {
		free(r.q);
		return -1;
	}
	*q = r.q;
	*n = r.nq;
	return 0;
}

static void gas_tail_row(void *priv) {
	gas_rows_t *r = priv;

	if (!r->n++) {
		r->q = NULL;
		r->first = r->id;	/* the first end */
		r->end = r->start;
		r->size = r->has_price;
	}
}

static int gas_db_tail(void *priv, long long *id, long long *start, int *has_price) {
	gas_rows_t r = { 0 };
	MYSQL_BIND res[3] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.id },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.start },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.has_price },
	};

	if (do_mysql_query_rows(priv, res, "SELECT e.egsi_id, e.egsi_start, e.egsi_price IS NOT NULL FROM egsi AS e "
				"LEFT JOIN egsi AS n ON n.prev_egsi_id = e.egsi_id WHERE n.egsi_id IS NULL", NULL,
				gas_tail_row, &r)) return -1;
	if (r.n == 1) {
		*id = r.first;
		*start = r.end;
		*has_price = r.size;
	}
	return r.n;
}

static int gas_db_find(void *priv, long long start, long long *id, int *has_price, double *price) {
	gas_rows_t r = { 0 };
	MYSQL_BIND par[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &start } };
	MYSQL_BIND res[2] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.id },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.price, .is_null = &r.price_null },
	};

	if (do_mysql_query_rows(priv, res, "SELECT egsi_id, egsi_price FROM egsi WHERE egsi_start = ? LIMIT 1", par,
				gas_count_row, &r)) return -1;
	if (!r.n) return 0;
	*id = r.id;
	*has_price = !r.price_null;
	*price = r.price;
	return 1;
}

static int gas_db_fill(void *priv, long long id, const char *price) {
	unsigned long len = strlen(price);
	MYSQL_BIND par[2] = {
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = (char*)price, .buffer_length = len, .length = &len },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &id },
	};

	return do_mysql_query(priv, NULL, "UPDATE egsi SET egsi_price = ? WHERE egsi_id = ?", par) < 0 ? -1 : 0;
}

static int gas_db_add(void *priv, long long prev, long long start, const char *price, long long *id) {
	unsigned long len = price ? strlen(price) : 0;
	my_bool prev_null = !prev, price_null = !price;
	MYSQL_BIND par[3] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &prev, .is_null = &prev_null },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &start },
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = (char*)(price ? price : ""), .buffer_length = len, .length = &len,
			.is_null = &price_null },
	};
	// (the id of the new row: the statement's own insert id)
	int r = do_mysql_query(priv, NULL, "INSERT INTO egsi (prev_egsi_id, egsi_start, egsi_price) VALUES (?, ?, ?)", par);

	if (r <= 0) return -1;
	*id = r;
	return 0;
}

/* the sources of the gas price: EnergyZero (GET) and Frank (GraphQL) */
typedef struct gas_ctx_s {
	data_t *d;
	char first[200];	/* the first error of a source */
	int warnings;
} gas_ctx_t;

static char *gas_get(void *priv, const char *source, const char *date, char *err, size_t errsize) {
	gas_ctx_t *g = priv;
	const char *headers[] = { "Accept: application/json", "Content-Type: application/json", NULL };
	char url[300], *post = NULL, *text;
	long code;

	if (!strcmp(source, "frank")) {
		char query[200];
		snprintf(query, sizeof(query), "query MarketPrices { marketPrices(date: \"%s\") { gasPrices { from till "
				"marketPrice perUnit } } }", date);
		json_t *j = json_pack("{s: s}", "query", query);
		post = json_dumps(j, JSON_COMPACT);
		json_decref(j);
		snprintf(url, sizeof(url), "%s", GAS_FRANK);
	} else snprintf(url, sizeof(url), "%s?energyType=ENERGY_TYPE_GAS&date=%.2s-%.2s-%.4s&interval=INTERVAL_DAY",
			GAS_ENERGYZERO, date + 8, date + 5, date);
	text = fetch_http(&g->d->cfg, url, headers, post, 4 << 20, 30, &code, err, errsize);
	free(post);
	if (!text) return NULL;
	if (code == 404) {
		free(text);
		return strdup("");
	}
	if (code != 200) {
		free(text);
		snprintf(err, errsize, "HTTP %ld", code);
		return NULL;
	}
	return text;
}

static void gas_say(void *priv, int level, const char *msg) {
	gas_ctx_t *g = priv;

	if (!level) VERBOSE("gas: %s", msg);
	else {
		WARNING("gas: %s", msg);
		g->warnings++;
	}
	if (level == 2 && !g->first[0]) snprintf(g->first, sizeof(g->first), "%s", msg);
}

/* the next time of the cron line of egsi_fetch.php (every every minutes
 * from from_hour until midnight) after now, plus a random wait of at most
 * 4 minutes (as egsi_fetch.php: not everyone at the same second) */
static time_t gas_next(time_t now, int from, int every) {
	time_t t = (now/60 + 1)*60;
	struct tm tm;
	int wait = every*60 - 60 < 240 ? every*60 - 60 : 240;

	for (int i = 0; i < 2*1440; i++, t += 60) {
		localtime_r(&t, &tm);
		if (tm.tm_hour >= from && tm.tm_min%every == 0) break;
	}
	return t + (wait > 0 ? random()%(wait + 1) : 0);
}

/* the gas price per gas day (as egsi_fetch.php -n from cron): the sources
 * asked for what egsi doesn't have yet, every quote kept in gas_quote,
 * the best one into egsi */
static void fetch_gas_at(data_t *d, time_t now) {
	const config_t *c = &d->cfg;
	const gas_db_t db = { d, gas_db_quote_get, gas_db_quote_add, gas_db_quote_set, gas_db_quotes, gas_db_tail,
		gas_db_find, gas_db_fill, gas_db_add };
	gas_ctx_t g = { .d = d };
	gas_run_t run = { 0 };
	char err[300] = "", result[256], until[40] = "?";
	int problem = 1, lock = open("/tmp/egsi_fetch.lock", O_RDWR | O_CREAT, 0644);

	/* the lock of egsi_fetch.php: never both at the same time */
	if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) {
		snprintf(result, sizeof(result), "egsi_fetch.php is running (from cron?): remove its cron line");
		if (lock >= 0) close(lock);
		fetch_done(d, FETCH_GAS, 1, 0, 0, gas_next(now, c->fetch_gas_from, c->fetch_gas_every), result);
		return;
	}
	int r = gas_run(&db, gas_get, gas_say, &g, now, &run, err, sizeof(err));
	close(lock);
	if (run.until) {
		struct tm tm;
		time_t u = run.until;
		localtime_r(&u, &tm);
		strftime(until, sizeof(until), "%a %d %b %H:%M", &tm);
	}
	if (r) snprintf(result, sizeof(result), "%.250s", err);
	else if (run.nothing) {
		snprintf(result, sizeof(result), "known until %s and quoted by every source: nothing asked", until);
		problem = 0;
	} else if (run.errors) snprintf(result, sizeof(result), "%d gas days stored; %.200s", run.stored, g.first);
	else if (run.missing) snprintf(result, sizeof(result), "the gas price of tomorrow is still not known "
			"(egsi_fetch.php -i: type it in)");
	else {
		snprintf(result, sizeof(result), "%d gas days stored, known until %s%s", run.stored, until,
				run.mismatches ? " (the sources disagree: see the log)" : "");
		problem = 0;
	}
	fetch_done(d, FETCH_GAS, problem, run.asked > 0, run.stored, gas_next(now, c->fetch_gas_from, c->fetch_gas_every),
			result);
}

static void fetch_gas(data_t *d) {
	fetch_gas_at(d, time(NULL));
}

/* which fetchers are on, and their round */
static int fetch_on(const config_t *c, int k) {
	switch (k) {
	case FETCH_PRICES: return c->pricefetch;
	case FETCH_SOLAR: return c->fetch_solar;
	case FETCH_DE_WEATHER: return c->fetch_de;
	case FETCH_PLANTS: return c->fetch_plants;
	case FETCH_NED: return c->fetch_ned;
	case FETCH_ZONNEPLAN: return c->fetch_zp;
	case FETCH_GAS: return c->fetch_gas;
	default: return 0;
	}
}

static void fetch_round(data_t *d, int k) {
	switch (k) {
	case FETCH_PRICES: pf_round(d); break;
	case FETCH_SOLAR: fetch_solar(d); break;
	case FETCH_DE_WEATHER: fetch_de_weather(d); break;
	case FETCH_PLANTS: fetch_plants(d); break;
	case FETCH_NED: fetch_ned(d); break;
	case FETCH_ZONNEPLAN: fetch_zonneplan(d); break;
	case FETCH_GAS: fetch_gas(d); break;
	}
}

/* every fetcher that is on at the time its round chose (fetch[].next; 0:
 * at once); one at a time */
void *fetch_thread(void *priv) {
	data_t *d = priv;

	verbose_set_thread_name("fetch");
	if (interruptible_sleep(20000)) return NULL;	/* the database first */
	while (keep_running) {
		time_t now = time(NULL), wait = 3600;
		int due = -1;

		pthread_mutex_lock(&d->pf_mutex);
		for (int k = 0; k < FETCH_N; k++) {
			if (!fetch_on(&d->cfg, k)) continue;
			if (d->fetch[k].next <= now) {
				due = k;
				break;
			}
			if (d->fetch[k].next - now < wait) wait = d->fetch[k].next - now;
		}
		pthread_mutex_unlock(&d->pf_mutex);
		if (due >= 0) {
			fetch_round(d, due);
			continue;
		}
		// (at most an hour at a time: a clock that jumps is noticed)
		if (interruptible_sleep(1000*wait)) break;
	}
	return NULL;
}

/* status.json price_fetch */
static json_t *pricefetch_json(data_t *d) {
	json_t *j;
	struct fetch_s *f = &d->fetch[FETCH_PRICES];

	pthread_mutex_lock(&d->pf_mutex);
	j = json_pack("{s: s, s: s, s: o, s: o, s: o, s: o, s: o, s: b, s: s, s: s, s: i}",
			"source", "easyEnergy", "url", d->cfg.pricefetch_url,
			"next", f->next ? json_integer(f->next) : json_null(),
			"tried", f->tried ? json_integer(f->tried) : json_null(),
			"ok", f->ok ? json_integer(f->ok) : json_null(),
			"stored", f->stored ? json_integer(f->stored) : json_null(),
			"until", f->until ? json_integer(f->until) : json_null(),
			"problem", f->problem, "result", f->result, "day", f->day,
			"interval", d->cfg.pricefetch_interval);
	pthread_mutex_unlock(&d->pf_mutex);
	return j;
}

/* status.json fetches: every fetcher, on or not (then the script or
 * nothing does it) */
static json_t *fetches_json(data_t *d) {
	json_t *a = json_array();

	pthread_mutex_lock(&d->pf_mutex);
	for (int k = 0; k < FETCH_N; k++) {
		struct fetch_s *f = &d->fetch[k];
		json_array_append_new(a, json_pack("{s: s, s: s, s: s, s: b, s: o, s: o, s: o, s: o, s: b, s: s}",
				"name", fetch_info[k].name, "what", fetch_info[k].what, "script", fetch_info[k].script,
				"on", fetch_on(&d->cfg, k),
				"next", f->next ? json_integer(f->next) : json_null(),
				"tried", f->tried ? json_integer(f->tried) : json_null(),
				"ok", f->ok ? json_integer(f->ok) : json_null(),
				"stored", f->stored ? json_integer(f->stored) : json_null(),
				"problem", f->problem, "result", f->result));
	}
	pthread_mutex_unlock(&d->pf_mutex);
	return a;
}

/* netwatch.json: the state, the last day per minute (letters, see
 * nw_minutes), the last warnings (newest first) */
static json_t *netwatch_json(data_t *d) {
	static char buf[NW_MINUTES + 1];
	nw_t *w = &d->nw;
	json_t *j, *ts = json_array(), *ev = json_array();
	struct timespec rt;
	double now;

	if (!d->nw_on) return json_pack("{s: b}", "on", 0);
	clock_gettime(CLOCK_REALTIME, &rt);
	now = rt.tv_sec + rt.tv_nsec/1e9;
	pthread_mutex_lock(&d->nw_mutex);
	for (int i = 0; i < w->n; i++) {
		nw_target_t *t = &w->t[i];
		long sent = 0, lost = 0, slow = 0;
		double mx = 0;
		long m1 = (long)(now/60);
		for (int k = 0; k < NW_MINUTES; k++) {
			int mk = (m1 - k)%NW_MINUTES;
			if (w->m_of[mk] != m1 - k) continue;
			sent += t->m_sent[mk];
			lost += t->m_lost[mk];
			slow += t->m_slow[mk];
			if (t->m_max[mk] > mx) mx = t->m_max[mk];
		}
		nw_minutes(w, i, now, buf);
		json_array_append_new(ts, json_pack("{s: s, s: s, s: s, s: s, s: s, s: s, s: o, s: o, s: I, s: I, s: I, s: f, s: s}",
				"name", t->name, "host", t->ptr[0] ? t->ptr : t->host, "addr", t->addr, "ptr", t->ptr, "via", t->via_modbus ? "modbus" : "ICMP",
				"state", nw_state(t),
				"down_since", t->down_since ? json_real(t->down_since) : json_null(),
				"rtt", isnan(t->last_rtt) ? json_null() : json_real(round(10*t->last_rtt)/10),
				"sent", (json_int_t)sent, "lost", (json_int_t)lost, "slow", (json_int_t)slow,
				"max", round(10*mx)/10, "minutes", buf));
	}
	for (long k = w->n_ev - 1; k >= 0 && k >= w->n_ev - NW_EVENTS; k--)
		json_array_append_new(ev, json_pack("[f, s]", w->ev[k%NW_EVENTS].t, w->ev[k%NW_EVENTS].line));
	nw_minutes(w, -1, now, buf);
	const char *em_name = "";
	for (int i = 0; i < w->n; i++) if (!strcmp(w->t[i].name, "emeter")) em_name = w->t[i].ptr;
	j = json_pack("{s: b, s: f, s: f, s: s, s: f, s: {s: s, s: s, s: o, s: o, s: I, s: f, s: s}, s: o, s: o}",
			"on", 1, "now", now, "started", w->started, "pings", w->how, "rtt_warn", w->rtt_warn,
			"emeter", "from", w->em_from, "name", em_name, "age", w->em_last ? json_real(round(10*(now - w->em_last))/10) : json_null(),
			"gap_since", w->em_gap_since ? json_real(w->em_gap_since) : json_null(),
			"gaps", (json_int_t)w->em_gaps, "longest", round(10*w->em_gap_max)/10, "minutes", buf,
			"targets", ts, "events", ev);
	pthread_mutex_unlock(&d->nw_mutex);
	return j;
}

/* netwatch (netwatch.h): every second an ICMP echo to the devices we talk
 * to (the inverters, the aircos, the broker, the database, the energy
 * meter as soon as a datagram told its address, the "targets" of
 * "netwatch"), the log around every outage and every gap in the
 * datagrams of the energy meter, and a summary every netwatch_summary s */
/* the lines of netwatch: its warnings always (also the events of the
 * status page), the details with the switch "Netwatch debug"; without
 * them the start of an incident without the promise of its table */
static void nw_log(void *priv, int warn, const char *line) {
	(void)priv;
	if (!warn) SUBVERBOSE(LOG_NETWATCH, "%s", line);
	else if (!logsub[LOG_NETWATCH].on && !strncmp(line, "net: incident ", 14) && strchr(line, ';'))
		WARNING("%.*s", (int)(strchr(line, ';') - line), line);
	else WARNING("%s", line);
}

static int nw_local(const char *h) {
	return !h || !*h || !strcmp(h, "localhost") || !strncmp(h, "127.", 4) || !strcmp(h, "::1");
}

static void nw_resolve(nw_target_t *t) {
	struct addrinfo hints = { .ai_family = AF_INET }, *ai;

	if (t->addr[0] || t->history) return;
	if (getaddrinfo(t->host, NULL, &hints, &ai)) return;
	inet_ntop(AF_INET, &((struct sockaddr_in*)ai->ai_addr)->sin_addr, t->addr, sizeof(t->addr));
	freeaddrinfo(ai);
}

/* a host given as an address (the energy meter, a target in the config)
 * gets its name from a reverse lookup, for the status page */
static void nw_reverse(nw_target_t *t) {
	struct sockaddr_in sa = { .sin_family = AF_INET };
	char name[sizeof(t->ptr)];

	if (t->ptr[0] || !t->addr[0] || strcmp(t->host, t->addr)) return;
	if (inet_pton(AF_INET, t->addr, &sa.sin_addr) != 1) return;
	if (getnameinfo((struct sockaddr*)&sa, sizeof(sa), name, sizeof(name), NULL, 0, NI_NAMEREQD)) return;
	memcpy(t->ptr, name, sizeof(t->ptr));
	VERBOSE("netwatch: %s (%s) is %s", t->name, t->addr, t->ptr);
}

static uint16_t nw_cksum(const void *p, int len) {
	const uint16_t *w = p;
	uint32_t sum = 0;

	for (; len > 1; len -= 2) sum += *w++;
	if (len) sum += *(const uint8_t*)w;
	sum = (sum >> 16) + (sum & 0xffff);
	sum += sum >> 16;
	return ~sum;
}

#define NW_MAGIC 0x6e77	/* "nw": our id (raw sockets) */

/* the database (netwatch.sql): the minutes of the last day and the last
 * events at the start; every finished minute and every event stored */
typedef struct nw_row_s {
	long long minute;
	char target[64];
	unsigned long tlen;
	long long sent, lost, slow;
	double max, t;
	char line[256];
	unsigned long llen;
	nw_t *w;
	int n;
	double et[NW_EVENTS];
	char el[NW_EVENTS][200];
} nw_row_t;

static void nw_minute_row(void *priv) {
	nw_row_t *r = priv;
	r->target[r->tlen < sizeof(r->target) ? r->tlen : sizeof(r->target) - 1] = '\0';
	nw_load_minute(r->w, r->target, r->minute, r->sent, r->lost, r->slow, r->max);
	r->n++;
}

static void nw_event_row(void *priv) {
	nw_row_t *r = priv;
	if (r->n == NW_EVENTS) return;
	r->line[r->llen < sizeof(r->line) ? r->llen : sizeof(r->line) - 1] = '\0';
	r->et[r->n] = r->t;
	snprintf(r->el[r->n++], sizeof(r->el[0]), "%.199s", r->line);
}

static void nw_db_load(data_t *d, double now) {
	static nw_row_t r;
	long long from = ((long long)now/60 - NW_MINUTES + 1)*60, to = (long long)now/60*60;
	MYSQL_BIND p[2] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &from },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &to },
	};
	MYSQL_BIND res[6] = {
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.minute },
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = r.target, .buffer_length = sizeof(r.target), .length = &r.tlen },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.sent },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.lost },
		{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &r.slow },
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.max },
	};
	MYSQL_BIND eres[2] = {
		{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &r.t },
		{ .buffer_type = MYSQL_TYPE_STRING, .buffer = r.line, .buffer_length = sizeof(r.line), .length = &r.llen },
	};
	int minutes;

	memset(&r, 0, sizeof(r));
	r.w = &d->nw;
	// the current minute not: its pings of before the restart are added
	// to the ones from now on when it is stored
	pthread_mutex_lock(&d->nw_mutex);
	if (do_mysql_query_rows(d, res, "SELECT nm_minute, nm_target, nm_sent, nm_lost, nm_slow, nm_max FROM "
				"netwatch_minute WHERE nm_minute >= ? AND nm_minute < ? ORDER BY nm_minute", p,
				nw_minute_row, &r)) {
		pthread_mutex_unlock(&d->nw_mutex);
		WARNING("netwatch: unable to read netwatch_minute (netwatch.sql), the history starts now");
		return;
	}
	minutes = r.n;
	r.n = 0;
	if (!do_mysql_query_rows(d, eres, "SELECT ne_time, ne_line FROM netwatch_event ORDER BY ne_time DESC "
				"LIMIT 50", NULL, nw_event_row, &r))
		for (int k = r.n - 1; k >= 0; k--) nw_load_event(&d->nw, r.et[k], r.el[k]);
	pthread_mutex_unlock(&d->nw_mutex);
	VERBOSE("netwatch: the last day from the database: %d minutes of targets, %d events", minutes, r.n);
}

/* store minute m (unix minutes) of every target and of the energy meter */
static void nw_db_minute(data_t *d, long m) {
	nw_t *w = &d->nw;
	int mk = m%NW_MINUTES, n = 0;
	struct { char name[64]; long long sent, lost, slow; double max; } rows[NW_TARGETS + 1];
	long long minute = (long long)m*60;

	pthread_mutex_lock(&d->nw_mutex);
	if (w->m_of[mk] == m) {
		for (int i = 0; i < w->n; i++) if (w->t[i].m_sent[mk]) {
			snprintf(rows[n].name, sizeof(rows[n].name), "%s", w->t[i].name);
			rows[n].sent = w->t[i].m_sent[mk];
			rows[n].lost = w->t[i].m_lost[mk];
			rows[n].slow = w->t[i].m_slow[mk];
			rows[n++].max = w->t[i].m_max[mk];
		}
		if (w->em_has[mk]) {
			snprintf(rows[n].name, sizeof(rows[n].name), "@emeter");
			rows[n].sent = 60;
			rows[n].lost = w->em_gap_s[mk];
			rows[n].slow = 0;
			rows[n++].max = 0;
		}
	}
	pthread_mutex_unlock(&d->nw_mutex);
	for (int i = 0; i < n; i++) {
		unsigned long len = strlen(rows[i].name);
		MYSQL_BIND p[6] = {
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &minute },
			{ .buffer_type = MYSQL_TYPE_STRING, .buffer = rows[i].name, .buffer_length = len, .length = &len },
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &rows[i].sent },
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &rows[i].lost },
			{ .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &rows[i].slow },
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &rows[i].max },
		};
		// a minute of before and after a restart: added up
		if (do_mysql_query(d, NULL, "INSERT INTO netwatch_minute ( nm_minute, nm_target, nm_sent, nm_lost, "
					"nm_slow, nm_max ) VALUES ( ?, ?, ?, ?, ?, ? ) ON DUPLICATE KEY UPDATE "
					"nm_sent = nm_sent + VALUES(nm_sent), nm_lost = nm_lost + VALUES(nm_lost), "
					"nm_slow = nm_slow + VALUES(nm_slow), nm_max = GREATEST(nm_max, VALUES(nm_max))", p) < 0)
			break;
	}
}

/* store the events since the last time; *done: how many are stored */
static void nw_db_events(data_t *d, long *done) {
	nw_t *w = &d->nw;
	double t[NW_EVENTS];
	char line[NW_EVENTS][200];
	int n = 0;

	pthread_mutex_lock(&d->nw_mutex);
	if (w->n_ev - *done > NW_EVENTS) *done = w->n_ev - NW_EVENTS;
	for (; *done < w->n_ev; (*done)++, n++) {
		t[n] = w->ev[*done%NW_EVENTS].t;
		snprintf(line[n], sizeof(line[n]), "%s", w->ev[*done%NW_EVENTS].line);
	}
	pthread_mutex_unlock(&d->nw_mutex);
	for (int i = 0; i < n; i++) {
		unsigned long len = strlen(line[i]);
		MYSQL_BIND p[2] = {
			{ .buffer_type = MYSQL_TYPE_DOUBLE, .buffer = &t[i] },
			{ .buffer_type = MYSQL_TYPE_STRING, .buffer = line[i], .buffer_length = len, .length = &len },
		};
		do_mysql_query(d, NULL, "INSERT INTO netwatch_event ( ne_time, ne_line ) VALUES ( ?, ? )", p);
	}
}

void *netwatch_thread(void *priv) {
	data_t *d = priv;
	config_t *c = &d->cfg;
	nw_t *w = &d->nw;
	int fd, raw = 0, emeter_added = 0;
	char host[128];
	double next_summary, sent[NW_TARGETS], rtt[NW_TARGETS];
	struct timespec rt;

	verbose_set_thread_name("netwatch");
	pthread_mutex_lock(&d->nw_mutex);
	for (int i = 0; i < c->no_inverters; i++) {
		const char *h = c->inverters[i].modbus_host;
		if (!h && c->inverters[i].url) h = nw_url_host(c->inverters[i].url, host, sizeof(host));
		if (!nw_local(h)) nw_add(w, c->inverters[i].name, h);
	}
	for (int i = 0; i < c->no_aircos; i++) if (c->aircos[i].host && !nw_local(c->aircos[i].host))
		nw_add(w, c->aircos[i].id, nw_url_host(c->aircos[i].host, host, sizeof(host)));
	for (int i = 0; i < c->no_boards; i++)
		if (c->boards[i].host) nw_add(w, c->boards[i].id, c->boards[i].host);
	if (c->boiler_host) nw_add(w, "ems-esp", c->boiler_host);
	if (!nw_local(c->mqtt_host)) nw_add(w, "mqtt", c->mqtt_host);
	if (!nw_local(c->db_host)) nw_add(w, "database", c->db_host);
	for (int i = 0; i < c->netwatch_n; i++) nw_add(w, c->netwatch_names[i], c->netwatch_hosts[i]);
	for (int i = 0; i < w->n; i++) {
		nw_resolve(&w->t[i]);
		nw_reverse(&w->t[i]);
	}
	for (int i = 0; i < c->netwatch_modbus_n; i++) nw_set_modbus(w, c->netwatch_modbus[i]);
	for (int i = 0; i < c->netwatch_slow_n; i++) if (nw_set_rtt_warn(w, c->netwatch_slow_names[i], c->netwatch_slow_ms[i]))
		WARNING("netwatch: rtt_warn_for: no target %s (the names are those of the inverters, the aircos, "
				"mqtt, database, emeter and the targets)", c->netwatch_slow_names[i]);
	pthread_mutex_unlock(&d->nw_mutex);

	// an ICMP socket without privileges (net.ipv4.ping_group_range), else raw
	if ((fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP)) < 0) {
		if ((fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP)) >= 0) raw = 1;
		else WARNING("netwatch: no ICMP socket (%s): no pings, only the gaps of the energy meter; "
				"allow it with: sysctl net.ipv4.ping_group_range=\"0 2147483647\" (in "
				"/etc/sysctl.d to keep it), or setcap cap_net_raw+ep on domoctopus", strerror(errno));
	}
	pthread_mutex_lock(&d->nw_mutex);
	snprintf(w->how, sizeof(w->how), "%s", fd < 0 ? "none (no ICMP socket)" : raw ? "raw socket" : "ICMP socket");
	pthread_mutex_unlock(&d->nw_mutex);
	{
		char list[1024] = "";
		for (int i = 0; i < w->n; i++) snprintf(list + strlen(list), sizeof(list) - strlen(list), "%s%s %s (%s)",
				i ? ", " : "", w->t[i].name, w->t[i].host, w->t[i].addr[0] ? w->t[i].addr : "not resolved");
		VERBOSE("netwatch: %s, every second: %s; the energy meter once it sends", fd < 0 ? "no pings" :
				raw ? "pings (raw socket)" : "pings", list);
	}
	clock_gettime(CLOCK_REALTIME, &rt);
	next_summary = rt.tv_sec + c->netwatch_summary;
	nw_db_load(d, rt.tv_sec + rt.tv_nsec/1e9);
	long ev_done = w->n_ev, last_min = rt.tv_sec/60;
	time_t pruned = 0;

	for (long tick = 0; keep_running; tick++) {
		double t0, now;
		struct timespec ts;

		// the start of the second
		clock_gettime(CLOCK_REALTIME, &rt);
		ts.tv_sec = 0;
		ts.tv_nsec = 1000000000L - rt.tv_nsec;
		while (nanosleep(&ts, &ts) && errno == EINTR && keep_running);
		if (!keep_running) break;
		clock_gettime(CLOCK_REALTIME, &rt);
		t0 = rt.tv_sec + rt.tv_nsec/1e9;

		pthread_mutex_lock(&d->nw_mutex);
		if (!emeter_added && w->em_from[0]) {
			int i;
			// (its history from the database: there without an address)
			for (i = 0; i < w->n && strcmp(w->t[i].name, "emeter"); i++);
			if (i < w->n || !nw_add(w, "emeter", w->em_from)) {
				snprintf(w->t[i].host, sizeof(w->t[i].host), "%s", w->em_from);
				snprintf(w->t[i].addr, sizeof(w->t[i].addr), "%s", w->em_from);
				w->t[i].history = 0;
				for (int k = 0; k < c->netwatch_slow_n; k++)
					if (!strcasecmp(c->netwatch_slow_names[k], "emeter")) w->t[i].rtt_warn = c->netwatch_slow_ms[k];
				VERBOSE("netwatch: the energy meter sends from %s, pinged from now on", w->em_from);
				nw_reverse(&w->t[i]);
			}
			emeter_added = 1;
		}
		if (tick%600 == 599) for (int i = 0; i < w->n; i++) {
			nw_resolve(&w->t[i]);
			nw_reverse(&w->t[i]);	/* (no name yet: the DNS may have been down) */
		}
		pthread_mutex_unlock(&d->nw_mutex);

		for (int i = 0; i < w->n; i++) {
			rtt[i] = NW_NONE;
			sent[i] = 0;
			if (w->t[i].via_modbus) continue;	/* its modbus thread reports */
			if (fd < 0 || !w->t[i].addr[0]) continue;
			struct sockaddr_in to = { .sin_family = AF_INET };
			struct icmphdr h = { .type = ICMP_ECHO };
			inet_pton(AF_INET, w->t[i].addr, &to.sin_addr);
			h.un.echo.id = htons(NW_MAGIC);
			h.un.echo.sequence = htons(nw_seq(tick, i));
			h.checksum = nw_cksum(&h, sizeof(h));
			clock_gettime(CLOCK_REALTIME, &rt);
			if (sendto(fd, &h, sizeof(h), 0, (struct sockaddr*)&to, sizeof(to)) == sizeof(h)) {
				sent[i] = rt.tv_sec + rt.tv_nsec/1e9;
				rtt[i] = NW_LOST;
			}
		}
		// the answers until 0.9 s into the second
		while (fd >= 0 && keep_running) {
			unsigned char buf[512];
			struct pollfd pfd = { .fd = fd, .events = POLLIN };
			clock_gettime(CLOCK_REALTIME, &rt);
			now = rt.tv_sec + rt.tv_nsec/1e9;
			int left = (int)((t0 + 0.9 - now)*1000);
			if (left <= 0 || poll(&pfd, 1, left) <= 0) break;
			struct sockaddr_in from;
			socklen_t fl = sizeof(from);
			ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr*)&from, &fl);
			clock_gettime(CLOCK_REALTIME, &rt);
			now = rt.tv_sec + rt.tv_nsec/1e9;
			if (n <= 0) continue;
			unsigned char *p = buf;
			if (raw) {	/* the IP header first */
				int hl = (buf[0] & 0x0f)*4;
				if (n < hl + (ssize_t)sizeof(struct icmphdr)) continue;
				p += hl;
				n -= hl;
			}
			if (n < (ssize_t)sizeof(struct icmphdr)) continue;
			struct icmphdr *h = (struct icmphdr*)p;
			if (h->type != ICMP_ECHOREPLY || (raw && ntohs(h->un.echo.id) != NW_MAGIC)) continue;
			unsigned short seq = ntohs(h->un.echo.sequence);
			int i = nw_seq_target(seq);
			if (seq != nw_seq(tick, i) || i >= w->n || !sent[i]) continue;
			char a[48];
			inet_ntop(AF_INET, &from.sin_addr, a, sizeof(a));
			if (strcmp(a, w->t[i].addr)) continue;
			rtt[i] = 1000*(now - sent[i]);
		}
		clock_gettime(CLOCK_REALTIME, &rt);
		now = rt.tv_sec + rt.tv_nsec/1e9;
		pthread_mutex_lock(&d->nw_mutex);
		for (int i = 0; i < w->n; i++) if (w->t[i].via_modbus) rtt[i] = nw_modbus_take(&w->t[i], now);
		nw_tick(w, now, rtt);
		if (now >= next_summary) {
			nw_summary(w, now);
			next_summary += c->netwatch_summary;
		}
		pthread_mutex_unlock(&d->nw_mutex);

		// the database: a finished minute, the new events, the old minutes away
		if ((long)(now/60) != last_min) {
			nw_db_minute(d, last_min);
			last_min = (long)(now/60);
		}
		nw_db_events(d, &ev_done);
		if (now - pruned >= 3600) {
			long long before = (long long)now - c->netwatch_keep_days*86400LL;
			MYSQL_BIND p[1] = { { .buffer_type = MYSQL_TYPE_LONGLONG, .buffer = &before } };
			if (do_mysql_query(d, NULL, "DELETE FROM netwatch_minute WHERE nm_minute < ?", p) >= 0)
				pruned = now;
		}
	}
	// (the minute of the shutdown isn't stored: the database is gone by
	// now; the next start stores its part of the minute it starts in)
	if (fd >= 0) close(fd);
	return NULL;
}

int main(int argc, char *argv[]) {
	pthread_t modbus;
	pthread_t arduino;
	pthread_t p1;
	pthread_t mqtt;
	http_t *http = NULL;
	pthread_t mysql;
	pthread_t emeter, netwatch;
	pthread_t mangrid, beamer;
	pthread_t soc;
	pthread_t *inverter_threads, *modbus_io;
	const char *config_path = CONFIG_DEFAULT_PATH;
	int check_only = 0;
	struct ev_loop *loop = EV_DEFAULT;
	struct ev_timer warmtevraag_timer = { .data = &data };
	struct ev_timer alive_timer = { .data = &data };
	struct ev_periodic periodic = { .data = &data };

	verbose_init(argv[0]);

	int opt;
	while ((opt = getopt(argc, argv, "c:tqvh")) != -1) {
		switch (opt) {
			case 'c':
				config_path = optarg;
				break;
			case 't':
				check_only = 1;
				break;
			case 'q':
				verbose = 0;
				debug = 0;
				break;
			case 'v':
				logsub_forced = 1;
				for (int i = 0; i < LOG_N; i++) if (!logsub[i].own) logsub[i].on = 1;
				break;
			case 'h':
				usage(argv[0]);
				exit(EXIT_SUCCESS);
			default:
				usage(argv[0]);
				exit(EXIT_FAILURE);
		}
	}

	if (optind != argc) {
		usage(argv[0]);
		exit(EXIT_FAILURE);
	}

	if (config_load(&data.cfg, config_path))
		FATAL("configuration %s: %s", config_path, data.cfg.error);

	if (data.cfg.insecure)
		WARNING("%s contains passwords, but is accessible by others "
				"than its owner (chmod 600)", config_path);

	if (check_only) {
		printf("%s: ok, %d rooms, %d pumps, %d radiators, %d sensors, "
				"%d inverters\n", config_path, data.cfg.no_rooms,
				data.cfg.no_pumps, data.cfg.no_radiators,
				data.cfg.no_sensors, data.cfg.no_inverters);
		exit(EXIT_SUCCESS);
	}

	data.min_heatingtemp = data.cfg.min_supply_temp;
	data.max_heatingtemp = data.cfg.max_supply_temp; // until HA tells us

	setup_inverters(&data);

	setup_fuses(&data);
	if (!(inverter_threads = calloc(data.no_inverters + 1, sizeof(pthread_t))) ||
			!(modbus_io = calloc(data.no_inverters + 1, sizeof(pthread_t))))
		FATAL("out of memory");

	// set timezone for P1 time
	char tz[256];
	snprintf(tz, sizeof(tz), "/usr/share/zoneinfo/%s", data.cfg.timezone);
	if (setenv("TZ", tz, 1)) {
		WARNING("unable to set timezone");
	}

#if 0
	struct timespec res;
	if (clock_getres(CLOCK_BOOTTIME, &res)) {
		WARNING("clock_getres: %s", strerror(errno));
	} else {
		VERBOSE("resolution: %10jd.%09ld", res.tv_sec, res.tv_nsec);
	}
#endif

	data.device = mq_packj_fatal("{ s: s, s: s, s: s, s: s, s: s }",
					"name", "Domoctopus",
					"identifiers", "0",
					"model", "HVAC etc manager",
					"manufacturer", "snel.it",
					"sw_version", "0.0.1");

	mosquitto_call(lib_init);

	strenum_init(&boolean, boolean_elts, 2, 0, boolean_lookup, 1);
	strenum_init(&hvacmode, hvacmode_elts, 6, 58, hvacmode_lookup, 3);
	strenum_init(&offon, offon_elts, 2, 2, offon_lookup, 1);

	shashtbl_init_simple(&data.topics, 5, 1);

	if (!(data.m = mosquitto_new(NULL, true, &data)))
		FATAL("mosquitto_new: %s", strerror(errno));

	mosquitto_call(threaded_set, data.m, true);

	//mosquitto_log_callback_set(data.m, on_log);

        signal(SIGINT, sig_handler);
        signal(SIGTERM, sig_handler);

	if (curl_global_init(CURL_GLOBAL_DEFAULT))
		FATAL("error calling curl_global_init()");

	ev_timer_init(&alive_timer, alive_timer_cb, 1, 2);
	ev_timer_start(loop, &alive_timer);

	ev_timer_init(&warmtevraag_timer, warmtevraag_timer_cb, 1, 6);
	ev_timer_start(loop, &warmtevraag_timer);

	ev_periodic_init(&periodic, periodic_cb, 0, 1, 0);
	ev_periodic_start(loop, &periodic);

	mosquitto_message_callback_set(data.m, on_message);

	mosquitto_connect_callback_set(data.m, on_connect);

	mq_will_setf(data.m, "domoctopus/status", "offline");

	for (int i = 0; i < sizeof(topics_list)/sizeof(*topics_list); i++)
		shashtbl_add_elt(&data.topics, &topics_list[i]);
	data.started = monotonic_s();
	add_config_topics(&data);

	mosquitto_call(connect, data.m, data.cfg.mqtt_host, data.cfg.mqtt_port,
			data.cfg.mqtt_keepalive);

	VERBOSE("connecting to mqtt broker");
	struct timeval now;
        struct timespec timeout;
	int ret_timedwait;

	int ret = pthread_mutex_lock(&data.mutex);
	if (ret) FATAL("pthread_mutex_lock: %s", strerror(errno));

	ret = gettimeofday(&now, NULL);
	if (ret) FATAL("gettimeofday: %s", strerror(errno));

	timeout.tv_nsec = now.tv_usec*1000;
	timeout.tv_sec = now.tv_sec + 10;

	pthread_create(&mqtt, NULL, &mqtt_thread, &data);

	do ret_timedwait = pthread_cond_timedwait(&data.cond, &data.mutex, &timeout);
	while (ret_timedwait == EINTR);

	ret = pthread_mutex_unlock(&data.mutex);
	if (ret) FATAL("pthread_mutex_unlock: %s", strerror(errno));

	if (ret_timedwait == ETIMEDOUT) {
		FATAL("unable to connect to mqtt broker within 10 seconds");
	} else if (ret_timedwait != 0) {
		FATAL("unknown error from pthread_cond_timedwait: %s", strerror(ret_timedwait));
	}

	pthread_create(&mangrid, NULL, &mangrid_thread, &data);

	pthread_create(&modbus, NULL, &modbus_thread, &data);

	pthread_create(&arduino, NULL, &arduino_thread, &data);

	pthread_create(&p1, NULL, &p1_thread, &data);

	pthread_create(&emeter, NULL, &emeter_thread, &data);

	if (data.cfg.netwatch) {
		struct timespec rt;
		clock_gettime(CLOCK_REALTIME, &rt);
		pthread_mutex_init(&data.nw_mutex, NULL);
		nw_init(&data.nw, data.cfg.netwatch_rtt_warn, nw_log, &data, rt.tv_sec + rt.tv_nsec/1e9);
		data.nw_on = 1;
		pthread_create(&netwatch, NULL, &netwatch_thread, &data);
	}

	pthread_create(&mysql, NULL, &mysql_thread, &data);

	pthread_t pricefetch;
	pthread_mutex_init(&data.pf_mutex, NULL);
	int fetching = 0;
	for (int k = 0; k < FETCH_N; k++) if (fetch_on(&data.cfg, k)) fetching = 1;
	if (fetching) pthread_create(&pricefetch, NULL, &fetch_thread, &data);
	if (data.cfg.beamer) pthread_create(&beamer, NULL, &beamer_thread, &data);

	if (data.cfg.soc_mode != SOC_MODE_OFF)
		pthread_create(&soc, NULL, &soc_thread, &data);
	// the solar accounting follows netload, which the day planner fills
	pthread_t solaracct;
	int sa_on = data.cfg.dayplan_mode != PLAN_MODE_OFF;
	if (sa_on) pthread_create(&solaracct, NULL, &sa_thread, &data);

	for (int i = 0; i < data.no_inverters; i++) {
		pthread_create(&inverter_threads[i], NULL, inverter_thread, &data.inverters[i]);
		if (data.inverters[i].io.host)
			pthread_create(&modbus_io[i], NULL, modbus_io_thread, &data.inverters[i]);
	}

	// without the status page domoctopus still does its work
	if (data.cfg.http_port)
		http = http_start(data.cfg.http_listen, data.cfg.http_port, http_handler, &data);

	ev_run(loop, 0);

	// the signal handler for SIGINT en SIGTERM set keep_running to zero,
	// most threads will end by themselves, so we just join them without cancelling
	// them first
	VERBOSE("main loop exited");

	pthread_mutex_lock(&interruptible_sleep_mutex);
	pthread_cond_broadcast(&interruptible_sleep_cond);
	pthread_mutex_unlock(&interruptible_sleep_mutex);

	// wake up the threads that wait for work
	stop_mysql(&data);

	pthread_mutex_lock(&data.a.mutex);
	pthread_cond_signal(&data.a.cond);
	pthread_mutex_unlock(&data.a.mutex);

	for (int i = 0; i < data.no_inverters; i++) {
		pthread_mutex_lock(&data.inverters[i].io.mutex);
		pthread_cond_signal(&data.inverters[i].io.cond);
		pthread_mutex_unlock(&data.inverters[i].io.mutex);
	}

	VERBOSE("waiting on http thread");
	http_stop(http);

	VERBOSE("waiting on mqtt thread");
	pthread_join(mqtt, NULL);
	VERBOSE("mqtt thread exited");

	VERBOSE("waiting on modbus thread");
	pthread_join(modbus, NULL);
	VERBOSE("modbus thread exited");

	VERBOSE("waiting on arduino thread");
	pthread_cancel(arduino);
	pthread_join(arduino, NULL);
	VERBOSE("arduino thread exited");

	VERBOSE("waiting on mysql thread");
	if (data.cfg.soc_mode != SOC_MODE_OFF) {
		VERBOSE("waiting on batsoc thread");
		pthread_join(soc, NULL);
	}
	if (sa_on) {
		VERBOSE("waiting on solaracct thread");
		pthread_join(solaracct, NULL);
	}
	pthread_join(mysql, NULL);
	VERBOSE("mysql thread exited");

	VERBOSE("waiting on P1 thread");
	pthread_cancel(p1);
	pthread_join(p1, NULL);
	VERBOSE("P1 thread exited");

	VERBOSE("waiting on emeter thread");
	pthread_join(emeter, NULL);
	VERBOSE("emeter thread exited");

	if (data.nw_on) {
		pthread_join(netwatch, NULL);
		VERBOSE("netwatch thread exited");
	}

	if (fetching) {
		pthread_join(pricefetch, NULL);
		VERBOSE("fetch thread exited");
	}
	if (data.cfg.beamer) {
		pthread_mutex_lock(&bmr.mutex);
		pthread_cond_signal(&bmr.cond);
		pthread_mutex_unlock(&bmr.mutex);
		pthread_join(beamer, NULL);
		VERBOSE("beamer thread exited");
	}

	VERBOSE("waiting on mangrid thread");
	pthread_mutex_lock(&data.g.mutex);
	pthread_cond_signal(&data.g.cond);
	pthread_mutex_unlock(&data.g.mutex);
	pthread_join(mangrid, NULL);
	VERBOSE("mangrid thread exited");

	for (int i = 0; i < data.no_inverters; i++) {
		inverter_t *inv = &data.inverters[i];
		VERBOSE("waiting on %s threads", inv->name);
		pthread_join(inverter_threads[i], NULL);
		if (inv->io.host) pthread_join(modbus_io[i], NULL);
		free(inv->io.warned);
	}
	VERBOSE("inverter threads exited");

	json_decref(data.device);

	exit(0);
}

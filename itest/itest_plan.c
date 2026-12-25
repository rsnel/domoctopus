/* battery plan in domoctopus: commands from the database, energy meter,
 * battery inverter, fuses -> domoctopus/battery/plan (dry run) */
#define main new_main
#include "domoctopus.c"
#undef main
#include "fakes.h"
static int count(const char *s) { int n = 0; for (int i = 0; i < fake_n; i++) if (strstr(fake_log[i], s)) n++; return n; }
static const char *last(const char *s) { for (int i = fake_n - 1; i >= 0; i--) if (strstr(fake_log[i], s)) return fake_log[i]; return ""; }
int fails;
#define CHECK(c, m) do { if (c) printf("ok:   %s\n", m); else { printf("FAIL: %s\n", m); fails++; } } while (0)

static void command(const char *cmd, int rows) {
	time_t t = time(NULL);
	plan_cmds.n = 0;
	for (int i = 0; i < rows; i++) {
		plan_cmds.start[i] = t - 600;
		plan_cmds.end[i] = t + 600;
		snprintf(plan_cmds.command[i], sizeof(plan_cmds.command[i]), "%s", cmd);
		plan_cmds.n++;
	}
	// one that is over and one that is to come
	plan_cmds.start[plan_cmds.n] = t - 1200; plan_cmds.end[plan_cmds.n] = t - 600;
	snprintf(plan_cmds.command[plan_cmds.n++], 32, "DISCHARGE");
	plan_cmds.start[plan_cmds.n] = t + 600; plan_cmds.end[plan_cmds.n] = t + 1200;
	snprintf(plan_cmds.command[plan_cmds.n++], 32, "DISCHARGE");
	plan_cmds.fetched = monotonic_s();
	plan_cmds.failed = 0;
}

static void meter(double g1, double g2, double g3) {
	obis_phase_t *ph[3] = { &data.e.l1, &data.e.l2, &data.e.l3 };
	double g[3] = { g1, g2, g3 };
	for (int k = 0; k < 3; k++) {
		ph[k]->pef.active_power_in.number = g[k] > 0 ? g[k] : 0;
		ph[k]->pef.active_power_out.number = g[k] < 0 ? -g[k] : 0;
		ph[k]->va.current.number = fabs(g[k])/230;
		ph[k]->va.voltage.number = 230;
	}
	double sum = g1 + g2 + g3;
	data.e.sum_pef.active_power_in.number = sum > 0 ? sum : 0;
	data.e.sum_pef.active_power_out.number = sum < 0 ? -sum : 0;
	data.fuse_heard = data.emeter_heard = monotonic_d();
}

static void battery(double p, double soc) {
	inverter_t *b = data.battery;
	b->l1.power = b->l2.power = b->l3.power = p/3;
	b->total_power = p;
	b->battery_soc = soc;
	b->battery_voltage = 52.1;
	b->data_when = monotonic_d();
	// our own estimate of the state of charge (else nothing discharges)
	data.soc_est = soc;
	data.soc_est_when = monotonic_d();
}

static void cool_fuses(void) {
	for (int k = 0; k < 3; k++) fuse_init(&data.fuse[k], &data.fuse[k].p, 0);
}

/* a number of the plan, NAN if not there */
static double plan_num(const char *key) {
	json_t *j = data.plan_json ? json_loads(data.plan_json, 0, NULL) : NULL;
	json_t *x = j ? json_object_get(j, key) : NULL;
	double v = json_is_number(x) ? json_number_value(x) : NAN;
	json_decref(j);
	return v;
}

static int plan_has(const char *s) {
	return data.plan_json && strstr(data.plan_json, s) != NULL;
}

int main(int argc, char *argv[]) {
	verbose_init(argv[0]); verbose = 0;
	setvbuf(stdout, NULL, _IONBF, 0);
	strenum_init(&hvacmode, hvacmode_elts, 6, 58, hvacmode_lookup, 3);
	if (config_load(&data.cfg, argv[1])) { fprintf(stderr, "%s\n", data.cfg.error); return 1; }
	setup_inverters(&data); data.m = (void*)1; data.device = json_object();
	setup_fuses(&data);
	cool_fuses();
	pthread_mutex_init(&data.mutex, NULL);

	CHECK(data.cfg.plan_mode == PLAN_MODE_DRY_RUN && data.battery, "dry run, a battery inverter");

	data.sql.down = 1;	/* no database: its requests fail at once */

	// CHARGE, the fuses far away
	command("CHARGE", 1); meter(300, 300, 300); battery(0, 60);
	fake_n = 0;
	mangrid_manage(&data, MANGRID_EMETER);
	CHECK(count("domoctopus/battery/plan") == 1, "plan published");
	CHECK(plan_has("\"plan\":\"Setpoint\"") && plan_has("\"setpoint\":-9000") &&
			plan_has("\"label\":\"CHARGE\"") && plan_has("\"fuse\":false"), "CHARGE: setpoint -9000");
	CHECK(data.battery->io.first == NULL, "dry run: nothing written to the battery inverter");

	// unchanged: not logged again, not published within 5 s
	fake_n = 0;
	mangrid_manage(&data, MANGRID_EMETER);
	CHECK(count("domoctopus/battery/plan") == 0, "unchanged: not published again within 5 s");

	// 7 kW on L1: the fuse limits charging (the cluster spreads its power
	// over the phases, so L1 carries a third of it): at the lower end of
	// the range of the fuses
	meter(7000, 300, 300);
	fake_n = 0;
	mangrid_manage(&data, MANGRID_EMETER);
	double lo = plan_num("lo");
	printf("      7 kW on L1: setpoint %.0f W, range %.0f .. %.0f W\n", plan_num("setpoint"), lo, plan_num("hi"));
	CHECK(lo > -9000 && lo < 0 && plan_num("setpoint") == lo && plan_has("\"fuse\":true"),
			"the fuse limits charging");
	char why[64];
	snprintf(why, sizeof(why), "fuses: at least %.0f W", lo);
	CHECK(plan_has(why), "the reason says why");
	meter(300, 300, 300);
	mangrid_manage(&data, MANGRID_EMETER);

	// NODISC with export: zero export, the label as the script's
	command("NODISC", 1); meter(-1500, -1500, -1500);
	fake_n = 0;
	mangrid_manage(&data, MANGRID_EMETER);
	CHECK(plan_has("\"label\":\"NODISC (ZERO)\"") && plan_has("\"plan\":\"Zero Export\""), "NODISC with export: ZERO");
	CHECK(count("domoctopus/battery/plan") == 1, "a change is published at once");

	// two rows at once: not a command, IDLE
	command("ZERO", 2);
	mangrid_manage(&data, MANGRID_EMETER);
	CHECK(plan_has("\"command\":\"ZERO,ZERO\"") && plan_has("\"command_valid\":false") &&
			plan_has("\"plan\":\"Idle\""), "two commands at once: IDLE");

	// no row: IDLE
	plan_cmds.n = 0;
	mangrid_manage(&data, MANGRID_EMETER);
	CHECK(plan_has("\"command\":\"IDLE\"") && plan_has("\"command_valid\":true"), "no row: IDLE");

	// database gone, the old rows cover now: still used; not: unknown
	command("DISCHARGE", 1); plan_cmds.failed = 1;
	mangrid_manage(&data, MANGRID_EMETER);
	CHECK(plan_has("\"label\":\"DISCHARGE\""), "database gone, old row still running");
	plan_cmds.end[0] = time(NULL) - 1;
	mangrid_manage(&data, MANGRID_EMETER);
	CHECK(plan_has("(no database)") && plan_has("\"plan\":\"Idle\""), "database gone, nothing covers now: IDLE");

	// low battery: no discharge
	command("DISCHARGE", 1); battery(0, 10);
	data.soc_est = 60;	/* the BMS says 10 %, our own estimate is fine */
	mangrid_manage(&data, MANGRID_EMETER);
	CHECK(plan_has("battery low") && plan_has("\"plan\":\"Idle\""), "empty battery: IDLE");

	// stale battery data
	battery(0, 60); data.battery->data_when = monotonic_d() - 120;
	mangrid_manage(&data, MANGRID_EMETER);
	CHECK(plan_has("no data of the battery") && plan_has("\"battery_valid\":false"), "old battery data: IDLE");

	// no meter
	battery(0, 60); data.fuse_heard = monotonic_d() - 10; data.emeter_heard = monotonic_d() - 10;
	mangrid_manage(&data, MANGRID_EMETER);
	CHECK(plan_has("no energy meter") && plan_has("\"lo\":null"), "no meter: IDLE, no range");

	// IDLE with a big load on L2: the fuse makes it discharge, the least
	// the fuse allows
	command("IDLE", 1); meter(300, 10000, 300); battery(0, 60);
	mangrid_manage(&data, MANGRID_EMETER);
	printf("      IDLE, 10 kW on L2: setpoint %.0f W, range %.0f .. %.0f W\n", plan_num("setpoint"),
			plan_num("lo"), plan_num("hi"));
	CHECK(plan_has("\"plan\":\"Setpoint\"") && plan_num("setpoint") > 0 && plan_num("setpoint") == plan_num("lo") &&
			plan_has("\"label\":\"IDLE\""), "IDLE, 10 kW on L2: the fuse makes it discharge");

	// a row from the database
	plan_cmd_row_t r = { .start = 1, .end = 2, .command = "NOCHRG", .length = 6 };
	plan_cmds.n = 0;
	plan_cmd_row(&r);
	r.null = 1;
	plan_cmd_row(&r);
	CHECK(plan_cmds.n == 2 && !strcmp(plan_cmds.command[0], "NOCHRG") && plan_cmds.command[1][0] == '\0',
			"rows from the database, NULL is empty");

	// on the status page
	json_t *s = json_object();
	if (data.plan_json) json_object_set_new(s, "battery_plan", json_loads(data.plan_json, 0, NULL));
	CHECK(json_object_get(json_object_get(s, "battery_plan"), "setpoint") != NULL, "status json");
	json_decref(s);
	(void)last;

	fflush(stderr);
	if (!freopen("/dev/null", "w", stderr)) return 1;
	printf("%s\n", fails ? "SOME FAILED" : "ALL OK");
	fflush(stdout);
	_exit(fails != 0);
}

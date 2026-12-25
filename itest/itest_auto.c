/* battery mode Automatic: the battery plan steers the cluster through
 * battery control (battery_plan "on") */
#define main new_main
#include "domoctopus.c"
#undef main
#include "fakes.h"
static int count(const char *s) { int n = 0; for (int i = 0; i < fake_n; i++) if (strstr(fake_log[i], s)) n++; return n; }
int fails;
#define CHECK(c, m) do { if (c) printf("ok:   %s\n", m); else { printf("FAIL: %s (%s)\n", m, pend); fails++; } } while (0)
static char pend[512];
static const char *pending(void) {
	inverter_t *v = data.battery;
	size_t n = 0;
	pend[0] = '\0';
	pthread_mutex_lock(&v->io.mutex);
	for (modbus_cmd_t *c = v->io.first; c; c = c->next) if (!c->read)
		n += snprintf(pend + n, sizeof(pend) - n, "%s%d=%lld", n ? " " : "", c->reg->addr, (long long)c->v.raw[0]);
	while (v->io.first) { modbus_cmd_t *c = v->io.first; v->io.first = c->next; free(c); }
	v->io.last = &v->io.first;
	pthread_mutex_unlock(&v->io.mutex);
	return pend;
}
static void select_mode(const char *m) {
	struct mosquitto_message msg = { .topic = BC_MODE_COMMAND, .payload = (void*)m, .payloadlen = strlen(m) };
	on_battery_mode_command(&data, &msg, NULL);
}
static void command(const char *cmd) {
	time_t t = time(NULL);
	plan_cmds.n = 1;
	plan_cmds.start[0] = t - 600; plan_cmds.end[0] = t + 3600;
	snprintf(plan_cmds.command[0], 32, "%s", cmd);
	plan_cmds.fetched = monotonic_s(); plan_cmds.fetched_t = t; plan_cmds.failed = 0;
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
	data.fuse_heard = data.emeter_heard = monotonic_d();
}
static void battery(double p, double soc) {
	inverter_t *b = data.battery;
	b->l1.power = b->l2.power = b->l3.power = p/3;
	b->total_power = p; b->battery_soc = soc; b->battery_voltage = 52.1;
	b->grid_status = SMA_GriConn;	/* on the grid: controlled */
	// our own estimate of the state of charge (else nothing discharges)
	data.soc_est = soc;
	data.soc_est_when = monotonic_d();
	b->data_when = monotonic_d();
}
static void plan(void) { mangrid_manage(&data, MANGRID_EMETER); }

int main(int argc, char *argv[]) {
	verbose_init(argv[0]); verbose = 0;
	strenum_init(&hvacmode, hvacmode_elts, 6, 58, hvacmode_lookup, 3);
	setvbuf(stdout, NULL, _IONBF, 0);
	if (config_load(&data.cfg, argv[1])) { fprintf(stderr, "%s\n", data.cfg.error); return 1; }
	data.cfg.plan_mode = PLAN_MODE_ON;
	data.cfg.solar_mode = SOLAR_MODE_OFF;
	setup_inverters(&data); data.m = (void*)1; data.device = json_object();
	setup_fuses(&data);
	pthread_mutex_init(&data.mutex, NULL);
	shashtbl_init_simple(&data.topics, 5, 1);
	add_config_topics(&data);
	data.battery->io.connected = 1;
	data.sql.down = 1;	/* no database: its requests fail at once */

	fake_n = 0;
	on_battery_init(&data, NULL);
	CHECK(count("\"Idle\", \"Automatic\"]") == 1, "the select has Automatic");

	// the plan runs, but in another mode it writes nothing
	command("CHARGE"); meter(300, 300, 300); battery(0, 60);
	plan();
	CHECK(!*pending(), "Not controlled: the plan writes nothing");
	CHECK(data.plan_json && strstr(data.plan_json, "\"mode\":\"standby\""), "plan: standby");

	// Automatic: the plan of now at once
	select_mode("Automatic");
	CHECK(!strcmp(pending(), "40805=303 40149=-9000 40151=802"), "Automatic: CHARGE written at once");
	plan();
	CHECK(!*pending(), "the same plan: nothing");
	CHECK(strstr(data.plan_json, "\"mode\":\"active\""), "plan: active");

	// the fuse limits charging: a new setpoint, small moves are left
	meter(6500, 300, 300);
	plan();
	CHECK(strstr(pend, "40149=") || *pending(), "fuse: a new setpoint");
	char *p = strstr(pend, "40149=");
	long first = p ? strtol(p + 6, NULL, 10) : 0;
	CHECK(first > -9000 && first < 0, "charging less");
	// (a move towards the fuse is written at once: the setpoint of the
	// fuse is at the edge of what it allows; away from it there is room)
	meter(6470, 300, 300); // 30 W less load: 90 W more charging allowed
	plan();
	CHECK(!*pending(), "a move below 100 W: not written");
	meter(6600, 300, 300); // 300 W less charging
	plan();
	CHECK(!strncmp(pending(), "40149=", 6) && strstr(pend, "40151=802") && !strstr(pend, "40805"),
			"a move of 300 W: setpoint written, no 40805");

	// ZERO
	command("ZERO"); meter(300, 300, 300);
	data.bc_auto_fuse = 0;
	plan();
	CHECK(!strcmp(pending(), "40805=303 40151=803"), "ZERO: Zero Export");
	plan();
	CHECK(!*pending(), "ZERO again: nothing");

	// unbalanced: the fuses force a setpoint, and it is held for 30 s
	meter(9000, -3000, -3000);
	plan();
	CHECK(!strncmp(pending(), "40805=303 40149=", 16) && strstr(pend, "40151=802"), "fuse in ZERO: Setpoint");
	meter(300, 300, 300);
	plan();
	CHECK(!strncmp(pending(), "40149=", 6) && !strstr(pend, "40151=803"),
			"fuse over: still a setpoint (the estimate) for 30 s");
	data.bc_auto_fuse -= 31;
	plan();
	CHECK(!strcmp(pending(), "40805=303 40151=803"), "after 30 s: Zero Export again");

	// IDLE
	command("IDLE");
	plan();
	CHECK(!strcmp(pending(), "40149=0 40151=802 40805=308"), "IDLE: Idle");

	// keepalive in Automatic: what the plan says
	data.bc_written -= 61;
	bc_keepalive(&data);
	CHECK(!strcmp(pending(), "40149=0 40151=802"), "keepalive: the plan's mode");

	// the status
	json_t *s = json_object();
	{
		config_t *c = &data.cfg; data_t *d = &data;
		int eff_mode; double eff_sp;
		pthread_mutex_lock(&d->bc_mutex);
		CHECK(bc_effective(d, &eff_mode, &eff_sp) && eff_mode == BC_IDLE, "effective: Idle");
		pthread_mutex_unlock(&d->bc_mutex);
		(void)c;
	}
	json_decref(s);

	// by hand again: the plan stops writing
	select_mode("Setpoint");
	pending();
	command("DISCHARGE");
	plan();
	CHECK(!*pending(), "Setpoint by hand: the plan writes nothing");
	CHECK(strstr(data.plan_json, "\"mode\":\"standby\""), "plan: standby again");

	// an old plan is not written
	select_mode("Automatic");
	pending();
	data.bc_auto_when -= 31;
	data.bc_written -= 61;
	bc_keepalive(&data);
	CHECK(!*pending(), "a plan older than 30 s: nothing written");

	// restored after a restart, only when the plan is on
	data.bc_mode_valid = 0;
	json_t *j = json_pack("{s: s}", "mode", "Automatic");
	data.cfg.plan_mode = PLAN_MODE_DRY_RUN;
	on_battery_mode_state(&data, j, BC_MODE_STATE, NULL);
	CHECK(!data.bc_mode_valid, "Automatic not restored without battery_plan on");
	data.cfg.plan_mode = PLAN_MODE_ON;
	on_battery_mode_state(&data, j, BC_MODE_STATE, NULL);
	CHECK(data.bc_mode_valid && data.bc_mode == BC_AUTO, "Automatic restored");
	json_decref(j);
	// Automatic can't be chosen without it
	data.cfg.plan_mode = PLAN_MODE_DRY_RUN;
	select_mode("Idle"); pending();
	select_mode("Automatic");
	CHECK(data.bc_mode == BC_IDLE, "Automatic refused in dry_run");

	printf("%s\n", fails ? "SOME FAILED" : "ALL OK");
	return fails != 0;
}

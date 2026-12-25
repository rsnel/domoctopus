/* itest_pulse: the battery plan with a day planner CHARGE or DISCHARGE
 * below the most efficient power P* of that direction: P* until the energy
 * of the quarter is in (or out), then IDLE for the rest of the quarter (a
 * tiny one, so it is done after seconds) */
#define main new_main
#include "domoctopus.c"
#undef main
#include "fakes.h"
int fails;
static char failed[2048];
#define CHECK(c, m, ...) do { char m_[256]; snprintf(m_, sizeof(m_), m, ##__VA_ARGS__); \
	if (c) printf("ok:   %s\n", m_); else { printf("FAIL: %s\n", m_); fails++; \
	snprintf(failed + strlen(failed), sizeof(failed) - strlen(failed), " [%s]", m_); } } while (0)

static json_t *plan(double battery_w) {
	inverter_t *bat = data.battery;
	double now = monotonic_d();

	data.p1g.when = now;
	for (int k = 0; k < 3; k++) {
		data.p1g.power[k] = 200;
		data.p1g.current[k] = 1;
		data.p1g.voltage[k] = 230;
	}
	pthread_mutex_lock(&data.solar_mutex);
	data.soc_est_when = now;
	data.soc_est = 50;
	pthread_mutex_unlock(&data.solar_mutex);
	pthread_mutex_lock(&bat->mutex);
	bat->data_when = now;
	bat->l1.power = bat->l2.power = bat->l3.power = battery_w/3;
	bat->battery_soc = 50;
	bat->battery_voltage = 52;
	pthread_mutex_unlock(&bat->mutex);
	plan_manage(&data);
	pthread_mutex_lock(&data.solar_mutex);
	json_t *j = data.plan_json ? json_loads(data.plan_json, 0, NULL) : NULL;
	pthread_mutex_unlock(&data.solar_mutex);
	return j;
}

static double num(json_t *j, const char *k) {
	json_t *x = json_object_get(j, k);
	return json_is_number(x) ? json_number_value(x) : NAN;
}

/* the day planner's cmd at 20 W this quarter (5 Wh) with pulse: P* until
 * 5 Wh are in (or out), the battery inverter doing what is asked, then IDLE */
static void run(int cmd, double pstar) {
	const char *name = bp_command_name(cmd);
	double sign = cmd == BP_CHARGE ? -1 : 1;	/* battery power: + delivering */
	time_t t = time(NULL);

	dayplan.cmd_start = t - t%DAYPLAN_QUARTER;
	dayplan.cmd = dayplan.cmd_full = cmd;
	dayplan.cmd_power = 20;
	json_t *j = plan(0);
	json_t *pu = j ? json_object_get(j, "pulse") : NULL;
	CHECK(json_is_object(pu) && fabs(num(pu, "power") - pstar) < 1e-6 && num(pu, "target_wh") == 5 &&
			json_is_false(json_object_get(pu, "done")) &&
			!strcmp(json_string_value(json_object_get(pu, "command")), name),
			"%s at 20 W: pulsed at P* (%.0f W), 5 Wh", name, pstar);
	CHECK(fabs(num(j, "max_power") - pstar) < 1e-6 && !strcmp(json_string_value(json_object_get(j, "effective")), name),
			"%s at P* (max_power %.0f, %s)", name, num(j, "max_power"),
			json_string_value(json_object_get(j, "effective")));
	json_decref(j);

	double t0 = monotonic_d(), done_at = NAN, wh = NAN;
	int idle_after = 0, busy_before = 1;
	while (monotonic_d() - t0 < 20) {
		usleep(200000);
		j = plan(sign*pstar);
		pu = json_object_get(j, "pulse");
		const char *eff = json_string_value(json_object_get(j, "effective"));
		if (json_is_true(json_object_get(pu, "done"))) {
			if (isnan(done_at)) { done_at = monotonic_d() - t0; wh = num(pu, "wh"); }
			if (eff && !strcmp(eff, "IDLE")) idle_after++;
		} else if (!eff || strcmp(eff, name)) busy_before = 0;
		json_decref(j);
	}
	CHECK(busy_before, "%s until the energy is done", name);
	CHECK(done_at > 5 && done_at < 11, "%s: done after %.1f s (5 Wh at %.0f W: %.1f s)", name, done_at,
			pstar, 5*3600/pstar);
	CHECK(wh >= 5 && wh < 5.5, "%s: %.1f Wh", name, wh);
	CHECK(idle_after > 30, "%s: then IDLE (%d times)", name, idle_after);
	j = plan(0);
	CHECK(json_is_true(json_object_get(json_object_get(j, "pulse"), "done")) &&
			!strcmp(json_string_value(json_object_get(j, "effective")), "IDLE"), "%s: stays IDLE", name);
	json_decref(j);
}

int main(int argc, char *argv[]) {
	verbose_init(argv[0]); verbose = 0;
	setvbuf(stdout, NULL, _IONBF, 0);
	strenum_init(&hvacmode, hvacmode_elts, 6, 58, hvacmode_lookup, 3);
	if (config_load(&data.cfg, argv[1])) { printf("%s\n", data.cfg.error); return 1; }
	config_t *c = &data.cfg;
	setup_inverters(&data); data.m = (void*)1; data.device = json_object();
	pthread_mutex_init(&data.mutex, NULL);
	data.sql.down = 1;
	if (!data.battery) { printf("no battery inverter in the example config\n"); return 1; }

	c->plan_mode = PLAN_MODE_DRY_RUN;
	c->dayplan_mode = PLAN_MODE_ON;
	c->dayplan_lossmodel = 1;
	c->dayplan_lc[0] = 29; c->dayplan_lc[1] = 0; c->dayplan_lc[2] = 6.68;
	c->dayplan_power = 13800;
	c->dayplan_pulse = 1;
	c->plan_max_power = 9000;
	c->soc_keep = 0;
	c->dayplan_ld[0] = 43; c->dayplan_ld[1] = 1.5; c->dayplan_ld[2] = 6.84;
	CHECK(fabs(dayplan_pulse_w(c, BP_CHARGE) - 1000*sqrt(29/6.68)) < 1e-6, "CHARGE: P* = %.0f W",
			dayplan_pulse_w(c, BP_CHARGE));
	CHECK(fabs(dayplan_pulse_w(c, BP_DISCHARGE) - 1000*sqrt(43/6.84)) < 1e-6, "DISCHARGE: P* = %.0f W",
			dayplan_pulse_w(c, BP_DISCHARGE));
	CHECK(dayplan_pulse_w(c, BP_ZERO) == 0, "ZERO: no pulse");
	c->dayplan_pulse = 0;
	CHECK(dayplan_pulse_w(c, BP_CHARGE) == 0, "pulse off: no P*");
	c->dayplan_pulse = 1;

	// not within 45 s of the end of a quarter (two runs of about 20 s)
	time_t t = time(NULL);
	if (t%DAYPLAN_QUARTER > DAYPLAN_QUARTER - 45) sleep(DAYPLAN_QUARTER - t%DAYPLAN_QUARTER + 1);

	// above P*: as before, no pulse
	t = time(NULL);
	dayplan.cmd_start = t - t%DAYPLAN_QUARTER;
	dayplan.cmd = dayplan.cmd_full = BP_CHARGE;
	dayplan.cmd_power = 6900;
	json_t *j = plan(0);
	CHECK(j && json_is_null(json_object_get(j, "pulse")) && num(j, "max_power") == 6900,
			"CHARGE at 6.9 kW: no pulse, max_power %.0f", num(j, "max_power"));
	json_decref(j);

	run(BP_CHARGE, dayplan_pulse_w(c, BP_CHARGE));
	run(BP_DISCHARGE, dayplan_pulse_w(c, BP_DISCHARGE));

	// pulse off: the planner's power for the whole quarter
	c->dayplan_pulse = 0;
	dayplan.cmd = dayplan.cmd_full = BP_CHARGE;
	j = plan(0);
	CHECK(json_is_null(json_object_get(j, "pulse")) && num(j, "max_power") == 20 &&
			!strcmp(json_string_value(json_object_get(j, "effective")), "CHARGE"),
			"pulse off: CHARGE at 20 W (max_power %.0f)", num(j, "max_power"));
	json_decref(j);

	fflush(stderr);
	if (!freopen("/dev/null", "w", stderr)) return 1;
	if (fails) printf("== itest_pulse: %d failures:%s\n", fails, failed);
	else printf("== itest_pulse: 0 failures, ALL OK\n");
	fflush(stdout);
	_exit(fails != 0);
}

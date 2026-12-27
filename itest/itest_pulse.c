/* itest_pulse: the battery plan with a CHARGE or DISCHARGE of the day
 * planner: it doesn't import and export in one quarter (at least or at
 * most the planned power, by what the plan expects), and below the most
 * efficient power P* with nothing to follow it pulses: P* until the energy
 * of the quarter is in (or out), then only a surplus or load (a tiny
 * CHARGE or DISCHARGE, so it is done after seconds); a house model: the
 * grid is the load minus what the battery does as the plan says */
#define main new_main
#include "domoctopus.c"
#undef main
#include "fakes.h"
int fails;
static char failed[2048];
#define CHECK(c, m, ...) do { char m_[256]; snprintf(m_, sizeof(m_), m, ##__VA_ARGS__); \
	if (c) printf("ok:   %s\n", m_); else { printf("FAIL: %s\n", m_); fails++; \
	snprintf(failed + strlen(failed), sizeof(failed) - strlen(failed), " [%s]", m_); } } while (0)

/* the house: its load (W, + consumption, - a solar surplus) and what the
 * battery does (W, + delivering), the grid is the difference */
static double load, battery_out;

static double num(json_t *j, const char *k) {
	json_t *x = json_object_get(j, k);
	return json_is_number(x) ? json_number_value(x) : NAN;
}

static const char *str(json_t *j, const char *k) {
	const char *v = json_string_value(json_object_get(j, k));
	return v ? v : "";
}

/* one meter reading: the plan, then the battery does what it says (the
 * cluster in Zero Export keeps the grid at 0) */
static json_t *plan(void) {
	inverter_t *bat = data.battery;
	double now = monotonic_d();

	data.p1g.when = now;
	for (int k = 0; k < 3; k++) {
		data.p1g.power[k] = (load - battery_out)/3;
		data.p1g.current[k] = fabs(data.p1g.power[k])/230;
		data.p1g.voltage[k] = 230;
	}
	pthread_mutex_lock(&data.solar_mutex);
	data.soc_est_when = now;
	data.soc_est = 50;
	pthread_mutex_unlock(&data.solar_mutex);
	pthread_mutex_lock(&bat->mutex);
	bat->data_when = now;
	bat->l1.power = bat->l2.power = bat->l3.power = battery_out/3;
	bat->battery_soc = 50;
	bat->battery_voltage = 52;
	pthread_mutex_unlock(&bat->mutex);
	plan_manage(&data);
	pthread_mutex_lock(&data.solar_mutex);
	json_t *j = data.plan_json ? json_loads(data.plan_json, 0, NULL) : NULL;
	pthread_mutex_unlock(&data.solar_mutex);
	const char *m = str(j, "plan");
	battery_out = !strcmp(m, "Setpoint") ? num(j, "setpoint") : !strcmp(m, "Zero Export") ? load : 0;
	return j;
}

/* a few readings: the battery settles */
static json_t *settle(void) {
	json_t *j = NULL;
	for (int k = 0; k < 4; k++) {
		json_decref(j);
		j = plan();
	}
	return j;
}

/* the day planner's command this quarter at power W, the plan expecting the
 * net load net_w (W, + import) */
static void command(int cmd, double power, double net_w) {
	time_t t = time(NULL);

	dayplan.cmd_start = t - t%DAYPLAN_QUARTER;
	dayplan.cmd = dayplan.cmd_full = cmd;
	dayplan.cmd_power = power;
	dayplan.cmd_net = net_w/4000;
}

/* never import and export in one quarter: at least or at most the power */
static void follow(void) {
	// DISCHARGE 1 kW, the plan expects 400 W load: export, so at least 1 kW
	command(BP_DISCHARGE, 1000, 400);
	load = 400; battery_out = 0;
	json_t *j = settle();
	json_t *f = json_object_get(j, "follow");
	CHECK(!strcmp(str(f, "rule"), "floor") && !strcmp(str(j, "plan"), "Setpoint") && num(j, "setpoint") == 1000,
			"DISCHARGE expecting export: at least 1 kW (%s %.0f W)", str(j, "plan"), num(j, "setpoint"));
	json_decref(j);
	load = 3000;	/* more than forecast: covered, not imported */
	j = settle();
	CHECK(!strcmp(str(j, "plan"), "Zero Export") && fabs(battery_out - 3000) < 1 &&
			json_is_true(json_object_get(json_object_get(j, "follow"), "following")),
			"DISCHARGE expecting export, a load of 3 kW: covered, grid %.0f W", load - battery_out);
	json_decref(j);
	load = 600;	/* back below: 1 kW again, 400 W exported */
	j = settle();
	CHECK(!strcmp(str(j, "plan"), "Setpoint") && num(j, "setpoint") == 1000, "back at 1 kW");
	json_decref(j);

	// DISCHARGE 1 kW, the plan expects 3 kW load: import, so at most 1 kW
	command(BP_DISCHARGE, 1000, 3000);
	load = 3000; battery_out = 0;
	j = settle();
	f = json_object_get(j, "follow");
	CHECK(!strcmp(str(f, "rule"), "cap") && !strcmp(str(j, "plan"), "Setpoint") && num(j, "setpoint") == 1000,
			"DISCHARGE expecting import: 1 kW, the rest imported");
	json_decref(j);
	load = 400;	/* less than the power: only the load, not exported */
	j = settle();
	CHECK(!strcmp(str(j, "plan"), "Zero Export") && fabs(battery_out - 400) < 1,
			"DISCHARGE expecting import, a load of 400 W: only that (grid %.0f W)", load - battery_out);
	json_decref(j);
	load = -500;	/* a surplus: nothing, not charged */
	j = settle();
	CHECK(battery_out == 0, "DISCHARGE expecting import, a surplus: idle (%s)", str(j, "plan"));
	json_decref(j);

	// CHARGE 3 kW (above P*: no pulse), the plan expects a 300 W load:
	// import, so at least 3 kW; a surplus of 5 kW taken (not exported while
	// charging from the grid)
	command(BP_CHARGE, 3000, 300);
	load = 300; battery_out = 0;
	j = settle();
	CHECK(!strcmp(str(json_object_get(j, "follow"), "rule"), "floor") && num(j, "setpoint") == -3000,
			"CHARGE expecting import: at least 3 kW (%.0f W)", num(j, "setpoint"));
	json_decref(j);
	load = -5000;
	j = settle();
	CHECK(!strcmp(str(j, "plan"), "Zero Export") && fabs(battery_out + 5000) < 1,
			"CHARGE, a surplus of 5 kW: taken (grid %.0f W)", load - battery_out);
	json_decref(j);
	// CHARGE 3 kW expecting a 5 kW surplus: at most 3 kW, a smaller surplus
	// only that (no import)
	command(BP_CHARGE, 3000, -5000);
	load = -400; battery_out = 0;
	j = settle();
	CHECK(!strcmp(str(json_object_get(j, "follow"), "rule"), "cap") && !strcmp(str(j, "plan"), "Zero Export") &&
			fabs(battery_out + 400) < 1, "CHARGE expecting export, a surplus of 400 W: only that (grid %.0f W)",
			load - battery_out);
	json_decref(j);

	// the tally of the quarter (stored in dayplan when it is over): the
	// last rule, the seconds following the load
	CHECK(dayplan.fol.q == dayplan.cmd_start && dayplan.fol.rule == BP_FOLLOW_CAP && dayplan.fol.follow_s > 0,
			"the tally of the quarter: %s, %.2f s following", bp_follow_name(dayplan.fol.rule), dayplan.fol.follow_s);

	// slow, but a load in the forecast: steady, no pulse (the inverter
	// runs anyway); the plan expects import: at most 20 W
	command(BP_DISCHARGE, 20, 400);
	load = 400; battery_out = 0;
	j = settle();
	CHECK(json_is_null(json_object_get(j, "pulse")) && !strcmp(str(json_object_get(j, "follow"), "rule"), "cap") &&
			!strcmp(str(j, "plan"), "Setpoint") && num(j, "setpoint") == 20,
			"DISCHARGE at 20 W with a load of 400 W in the forecast: steady 20 W, no pulse");
	json_decref(j);
	// but a slow CHARGE with only a load pulses (the load goes through the
	// grid, the battery inverter can idle)
	command(BP_CHARGE, 1000, 300);
	load = 300; battery_out = 0;
	j = settle();
	CHECK(json_is_object(json_object_get(j, "pulse")) && num(j, "setpoint") < -2000,
			"CHARGE at 1 kW with a load: pulsed at P* (%.0f W)", num(j, "setpoint"));
	json_decref(j);
}

/* the day planner's cmd at 20 W this quarter (5 Wh) with pulse, nothing in
 * the house: P* until 5 Wh are in (or out), then idle */
static void run(int cmd, double pstar) {
	const char *name = bp_command_name(cmd);

	command(cmd, 20, 0);
	load = 0; battery_out = 0;
	json_t *j = plan();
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
		j = plan();
		pu = json_object_get(j, "pulse");
		const char *eff = json_string_value(json_object_get(j, "effective"));
		if (json_is_true(json_object_get(pu, "done"))) {
			if (isnan(done_at)) { done_at = monotonic_d() - t0; wh = num(pu, "wh"); }
			if (battery_out == 0) idle_after++;
		} else if (!eff || strcmp(eff, name)) busy_before = 0;
		json_decref(j);
	}
	CHECK(busy_before, "%s until the energy is done", name);
	CHECK(done_at > 5 && done_at < 11, "%s: done after %.1f s (5 Wh at %.0f W: %.1f s)", name, done_at,
			pstar, 5*3600/pstar);
	CHECK(wh >= 5 && wh < 5.5, "%s: %.1f Wh", name, wh);
	CHECK(idle_after > 30, "%s: then IDLE (%d times)", name, idle_after);
	CHECK(dayplan.fol.pulse_wh >= 5 && dayplan.fol.pulse_wh < 5.5, "%s: the pulse in the tally (%.1f Wh)", name,
			dayplan.fol.pulse_wh);
	j = plan();
	CHECK(json_is_true(json_object_get(json_object_get(j, "pulse"), "done")) && battery_out == 0,
			"%s: stays idle (%s)", name, str(j, "label"));
	json_decref(j);
}

int main(int argc, char *argv[]) {
	verbose_init(argv[0]); verbose = 0;
	setvbuf(stdout, NULL, _IONBF, 0);
	strenum_init(&hvacmode, hvacmode_elts, 6, 58, hvacmode_lookup, 3);
	if (config_load(&data.cfg, argv[1])) { printf("%s\n", data.cfg.error); return 1; }
	config_t *c = &data.cfg;
	setup_inverters(&data); data.m = (void*)1; data.device = json_object();
	setup_fuses(&data);	/* cool fuses: room for all of this */
	for (int k = 0; k < 3; k++) fuse_init(&data.fuse[k], &data.fuse[k].p, 0);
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

	// not within 50 s of the end of a quarter (two runs of about 20 s)
	time_t t = time(NULL);
	if (t%DAYPLAN_QUARTER > DAYPLAN_QUARTER - 50) sleep(DAYPLAN_QUARTER - t%DAYPLAN_QUARTER + 1);

	// above P*: as before, no pulse
	command(BP_CHARGE, 6900, 0);
	load = battery_out = 0;
	json_t *j = plan();
	CHECK(j && json_is_null(json_object_get(j, "pulse")) && num(j, "max_power") == 6900,
			"CHARGE at 6.9 kW: no pulse, max_power %.0f", num(j, "max_power"));
	json_decref(j);

	run(BP_CHARGE, dayplan_pulse_w(c, BP_CHARGE));
	run(BP_DISCHARGE, dayplan_pulse_w(c, BP_DISCHARGE));
	follow();

	// pulse off: the planner's power for the whole quarter
	c->dayplan_pulse = 0;
	command(BP_CHARGE, 20, 0);
	load = battery_out = 0;
	j = plan();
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

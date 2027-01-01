/* the day planner in domoctopus: prices (fake v_electricity_price), the
 * net load of yesterday, our estimate -> domoctopus/battery/dayplan, the
 * command of the quarter, battery_plan with mode on */
#define main new_main
#include "domoctopus.c"
#undef main
#include "fakes.h"

/* a fake mysql thread: prices from the parameter for price_days days (a
 * cheap night, a dear evening), the inserts are counted */
static int price_days = 2, price_queries, netload_inserts, dayplan_inserts, sql_fail;
static double netload_t_in = NAN, t_forecast = NAN;
static int follow_updates;		/* UPDATE dayplan SET dayplan_follow */
static char *follow_rule;
static long long follow_start;
static double netload_kwh, netload_e[5];	/* grid in, out, battery in, out, solar */
static int sun;		/* the fake has sun in its heat loss data and NED solar */
static int zp_missing, zp_queries;	/* no views of Zonneplan; queries that used them */
static char dayplan_cmd[16];
static double netload_hp = -2, netload_heat = -2, netload_dhw = -2;
static long long gas_millicent = 120000;	/* 1.20 EUR/m3 */
static long long sell_minus;	/* millicent less for sell (a tax correction) */
static int cost_updates;	/* UPDATE dayplan SET dayplan_cost */
static double cost_stored = -1;	/* its value, NAN: NULL */
static char dayplan_heat[16];
static int ned_fit_queries, ned_hours = 48;
static long long ned_until, ned_last_fetched = 1000;
/* the German weather in the fake: 0 none, 1 the price follows its wind
 * index too, 2 there but unrelated to the price */
static int de_mode;
static double de_wind(long long t) { return ((t/900*104729)%97)/96.0; }
static void de_fill(MYSQL_BIND *r, long long t) {
	*r[4].is_null = *r[5].is_null = !de_mode;
	*(double*)r[4].buffer = de_wind(t);
	*(double*)r[5].buffer = ((t/900*7)%11)/10.0;
}
static void answer(mysql_command_t *c) {
	const char *q = c->query;
	MYSQL_BIND *r = c->bind_result, *p = c->bind_param;
	c->ret = sql_fail ? -1 : 0;
	if (sql_fail) return;
	if (strstr(q, "v_zonneplan")) {
		zp_queries++;
		if (zp_missing) { c->ret = -1; return; }
	}
	if (strstr(q, "COALESCE(MAX(po_fetched)")) {
		*(long long*)r[0].buffer = time(NULL) - 600;
		c->row(c->row_priv);
	} else if (strstr(q, "FROM plant_outage")) {
		/* A out for two days; B a reduction of 400 and, overlapping, 900 */
		long long now = time(NULL);
		struct { const char *n; long long s, e; double mw; } o[3] = {
			{ "FLAMANVILLE 1", now - 86400, now + 2*86400, 1330 },
			{ "PALUEL 2", now - 3600, now + 5*3600, 400 },
			{ "PALUEL 2", now - 1800, now + 3600, 900 },
		};
		for (int k = 0; k < 3; k++) {
			*r[0].length = strlen(o[k].n);
			memcpy(r[0].buffer, o[k].n, strlen(o[k].n));
			*(long long*)r[1].buffer = o[k].s;
			*(long long*)r[2].buffer = o[k].e;
			*(double*)r[3].buffer = o[k].mw;
			*(double*)r[4].buffer = 1330;
			c->row(c->row_priv);
		}
	} else if (strstr(q, "COALESCE(MAX(ned_fetched)")) {
		*(long long*)r[0].buffer = ned_last_fetched;
		c->row(c->row_priv);
	} else if (strstr(q, "MAX(ned_fetched)")) {
		/* how far each series goes */
		long long types[4] = { 1, 2, 51, 59 };
		for (int cl = 1; cl <= 2; cl++)
			for (int k = 0; k < 4; k++) {
				*(long long*)r[0].buffer = types[k];
				*(long long*)r[1].buffer = cl;
				*(long long*)r[2].buffer = time(NULL) - time(NULL)%900 + (cl == 1 ? 6*86400 : -900);
				*(long long*)r[3].buffer = time(NULL) - 600;
				c->row(c->row_priv);
			}
	} else if (strstr(q, "SUM(IF(ned_type IN (1, 51)")) {
		/* the forecast per quarter: wind, solar, load (kWh) */
		long long from = *(long long*)p[0].buffer, to = *(long long*)p[1].buffer;
		for (long long t = from; t < to && t < from + 5*86400LL; t += 900) {
			int day = (t - from)/86400;
			*(long long*)r[0].buffer = t;
			/* a little today, then two windy days, then dunkelflaute */
			*(double*)r[1].buffer = day == 1 || day == 2 ? 3.0e6 : day >= 3 ? 0.2e6 : 0.5e6; *r[1].is_null = 0;
			*(double*)r[2].buffer = 0.1e6;
			*(double*)r[3].buffer = 4.0e6;
			de_fill(r, t);
			c->row(c->row_priv);
		}
	} else if (strstr(q, "FROM v_electricity_price JOIN")) {
		/* 14 days of prices and NED: buy = 0.30 - 0.20 x share */
		long long from = *(long long*)p[1].buffer;
		ned_fit_queries++;
		for (long long t = from; t < from + 14*86400LL; t += 900) {
			double share = 0.2 + 0.6*((t/900*7919)%100)/100.0;
			*(long long*)r[0].buffer = t;
			double buy = 0.30 - 0.20*share - (de_mode == 1 ? 0.10*de_wind(t) : 0);
			*(long long*)r[1].buffer = llround(1e5*buy); *r[1].is_null = 0;
			*(long long*)r[2].buffer = llround(1e5*buy); *r[2].is_null = 0;
			*(double*)r[3].buffer = share; *r[3].is_null = 0;
			de_fill(r, t);
			c->row(c->row_priv);
		}
	} else if (strstr(q, "FROM ned WHERE ned_classification = 1")) {
		long long from = *(long long*)p[0].buffer, to = *(long long*)p[1].buffer;
		ned_until = from;
		for (long long t = from; t < to && t < from + ned_hours*3600LL; t += 900) {
			*(long long*)r[0].buffer = t;
			*(double*)r[3].buffer = 0.8; *r[3].is_null = 0;	/* a lot of wind */
			de_fill(r, t);
			c->row(c->row_priv);
		}
	} else if (strstr(q, "FROM v_electricity_price")) {
		long long from = *(long long*)p[0].buffer;
		price_queries++;
		for (long long t = from; t < from + price_days*86400LL; t += 900) {
			int h = t/3600%24;
			long long v = h < 5 ? 20000 : h >= 16 && h < 20 ? 45000 : 30000;
			*(long long*)r[0].buffer = t;
			*(long long*)r[1].buffer = v; *r[1].is_null = 0;
			*(long long*)r[2].buffer = v - sell_minus; *r[2].is_null = 0;
			c->row(c->row_priv);
		}
	} else if (strstr(q, "FROM v_gas_price")) {
		long long from = *(long long*)p[1].buffer;
		for (int k = -1; k < 2; k++) {
			*(long long*)r[0].buffer = from + k*86400LL;
			*(long long*)r[1].buffer = gas_millicent; *r[1].is_null = 0;
			c->row(c->row_priv);
		}
		*(long long*)r[0].buffer = from + 2*86400LL; *r[1].is_null = 1;	/* the sentinel */
		c->row(c->row_priv);
	} else if (strstr(q, "FROM ned WHERE ned_type = ?")) {
		/* the outdoor temperature forecast (203), NED's solar (2: 1 MWh
		 * a quarter from 10:00 to 14:00 UTC when there is sun); nothing of
		 * the other types (the temperature at home, 214, and the sky of
		 * fetch.solar: without them De Bilt's 203 is used) */
		long long typ = *(long long*)p[0].buffer, from = *(long long*)p[1].buffer, to = *(long long*)p[2].buffer;
		for (long long t = from; (typ == 203 || typ == 2) && t < to; t += 900) {
			int h = t/3600%24;
			if (typ == 203 && isnan(t_forecast)) break;
			if (typ == 2 && !sun) break;
			*(long long*)r[0].buffer = t;
			*(double*)r[1].buffer = typ == 203 ? t_forecast : h >= 10 && h < 14 ? 1000 : 0;
			c->row(c->row_priv);
		}
	} else if (strstr(q, "FROM v_energy_quarter")) {
		/* one group per period: 4 quarters, kWh and EUR 1..12, priced 4 */
		*(long long*)r[0].buffer = *(long long*)p[0].buffer;
		*(long long*)r[1].buffer = 4;
		for (int k = 0; k < 13; k++) {
			*(double*)r[2 + k].buffer = k == 12 ? 4 : k + 1;
			*r[2 + k].is_null = k == 2;	/* the loss unknown */
		}
		c->row(c->row_priv);
	} else if (strstr(q, "SUM(netload_solar_kwh)")) {
		/* our panels make 1 % of NED's solar */
		*(double*)r[0].buffer = 10; *r[0].is_null = !sun;
		*(double*)r[1].buffer = 1000; *r[1].is_null = !sun;
		c->row(c->row_priv);
	} else if (strstr(q, "netload_inv_kwh FROM netload WHERE")) {
		/* 20 days of a house of 300 W/K and 500 W free heat, half of the
		 * heat by the heat pump; with sun: 0.4 kWh of heat per kWh of the
		 * panels, which make 0..4 kW from 10:00 to 14:00, per day differently */
		// (the query reaches back HEATLOSS_COOL_DAYS for the cooling days;
		// the heating fit uses the last days: the 20 days end now)
		long long from = heatloss_day(time(NULL) - 20*86400LL);
		if (from < *(long long*)p[0].buffer) from = *(long long*)p[0].buffer;
		for (int k = 0; k < 20*96; k++) {
			long long t = from + k*900LL;
			int h = (k%96)/4;
			double out = (k/96)%10 + 2*sin(k*2*M_PI/96), pv = sun && h >= 10 && h < 14 ? ((k/96*7)%5) : 0;
			double pw = 0.3*(20 - out) - 0.5 - 0.4*pv;
			if (pw < 0) pw = 0;
			*(long long*)r[0].buffer = t;
			*(double*)r[1].buffer = 0.5*pw/4/data.cfg.boiler_efficiency; *r[1].is_null = 0;
			*(double*)r[2].buffer = 0.5*pw/4/heatloss_cop(out); *r[2].is_null = 0;
			*(double*)r[3].buffer = 20; *r[3].is_null = 0;
			*(double*)r[4].buffer = out; *r[4].is_null = 0;
			*(double*)r[5].buffer = pv/4; *r[5].is_null = 0;
			*r[6].is_null = 1;	/* no cooling */
			*r[7].is_null = 1;	/* the heat of the inverters unknown */
			c->row(c->row_priv);
		}
	} else if (strstr(q, "FROM netload n LEFT JOIN v_electricity_price")) {
		/* the past for the heat chart: imported, exported, the battery
		 * alone, nothing (buy 30000, sell 10000 millicent, cost 0.18) */
		long long from = *(long long*)p[0].buffer;
		double rows[4][3] = { { 0.5, 0, 0 }, { 0, 0.4, 0 }, { 0, 0, 0.6 }, { 0, 0, 0 } };
		for (int k = 0; k < 4; k++) {
			*(long long*)r[0].buffer = from + k*900;
			for (int j = 0; j < 3; j++) { *(double*)r[1 + j].buffer = rows[k][j]; *r[1 + j].is_null = 0; }
			*(double*)r[4].buffer = 7; *r[4].is_null = 0;
			*(double*)r[5].buffer = 30000; *r[5].is_null = 0;
			*(double*)r[6].buffer = 10000; *r[6].is_null = 0;
			*(double*)r[7].buffer = 0.18; *r[7].is_null = 0;
			c->row(c->row_priv);
		}
	} else if (strstr(q, "FROM v_follow")) {
		/* the rules of the battery plan: one group, DISCHARGE at most */
		strcpy((char *)r[0].buffer, "DISCHARGE"); *r[0].length = 9;
		strcpy((char *)r[1].buffer, "cap"); *r[1].length = 3; *r[1].is_null = 0;
		*(long long*)r[2].buffer = 5;
		*(long long*)r[3].buffer = 0;
		for (int k = 0; k < 5; k++) { *(double*)r[4 + k].buffer = k + 0.5; *r[4 + k].is_null = 0; }
		c->row(c->row_priv);
	} else if (!strncmp(q, "UPDATE dayplan SET dayplan_cost", 31)) {
		cost_updates++;
		cost_stored = p[0].is_null && *p[0].is_null ? NAN : *(double*)p[0].buffer;
	} else if (!strncmp(q, "SELECT dayplan_start, 0, dayplan_cost", 37)) {
		/* the history of the cost price: two quarters */
		long long from = *(long long*)p[0].buffer;
		for (int k = 0; k < 2; k++) {
			*(long long*)r[0].buffer = from + k*900;
			*(double*)r[1].buffer = 0;
			*(double*)r[2].buffer = 0.2 + k*0.01; *r[2].is_null = 0;
			c->row(c->row_priv);
		}
	} else if (!strncmp(q, "UPDATE dayplan SET dayplan_follow", 33)) {
		follow_updates++;
		follow_rule = strndup((char *)p[0].buffer, *p[0].length);
		follow_start = *(long long*)p[3].buffer;
	} else if (!strncmp(q, "SELECT netload_start", 20) || strstr(q, "FROM commands") ||
			!strncmp(q, "UPDATE dayplan SET dayplan_power", 32)) {
	} else if (!strncmp(q, "INSERT INTO netload", 19)) {
		netload_inserts++;
		netload_hp = *p[2].is_null ? -1 : *(double*)p[2].buffer;
		netload_heat = *p[3].is_null ? -1 : *(double*)p[3].buffer;
		netload_dhw = *p[4].is_null ? -1 : *(double*)p[4].buffer;
		netload_t_in = *p[6].is_null ? NAN : *(double*)p[6].buffer;
		netload_kwh = *(double*)p[1].buffer;
		for (int k = 0; k < 5; k++) netload_e[k] = *(double*)p[8 + k].buffer;
	}
	else if (!strncmp(q, "INSERT INTO dayplan", 19)) {
		dayplan_inserts++;
		snprintf(dayplan_cmd, sizeof(dayplan_cmd), "%.*s", (int)*p[1].length, (char*)p[1].buffer);
		snprintf(dayplan_heat, sizeof(dayplan_heat), "%.*s", *p[8].is_null ? 4 : (int)*p[8].length,
				*p[8].is_null ? "NULL" : (char*)p[8].buffer);
	} else {
		printf("unexpected query %s\n", q);
		c->ret = -1;
	}
}

static void *fake_mysql(void *priv) {
	pthread_mutex_lock(&data.sql.mutex);
	for (;;) {
		while (!data.sql.first) pthread_cond_wait(&data.sql.cond, &data.sql.mutex);
		mysql_command_t *c = data.sql.first;
		data.sql.first = c->next;
		if (!data.sql.first) data.sql.last = &data.sql.first;
		pthread_mutex_unlock(&data.sql.mutex);
		answer(c);
		pthread_mutex_lock(&c->mutex); c->done = 1; pthread_cond_signal(&c->cond); pthread_mutex_unlock(&c->mutex);
		pthread_mutex_lock(&data.sql.mutex);
	}
	return NULL;
}
static int count(const char *s) { int n = 0; for (int i = 0; i < fake_n; i++) if (strstr(fake_log[i], s)) n++; return n; }
int fails;
#define CHECK(c, m) do { if (c) printf("ok:   %s\n", m); else { printf("FAIL: %s\n", m); fails++; } } while (0)

static void meter(double g) {
	obis_phase_t *ph[3] = { &data.e.l1, &data.e.l2, &data.e.l3 };
	for (int k = 0; k < 3; k++) {
		ph[k]->pef.active_power_in.number = g > 0 ? g/3 : 0;
		ph[k]->pef.active_power_out.number = g < 0 ? -g/3 : 0;
		ph[k]->va.current.number = fabs(g/3)/230;
		ph[k]->va.voltage.number = 230;
	}
	data.e.sum_pef.active_power_in.number = g > 0 ? g : 0;
	data.e.sum_pef.active_power_out.number = g < 0 ? -g : 0;
	data.fuse_heard = data.emeter_heard = monotonic_d();
}

static void battery(double p, double soc, double e, double emax) {
	inverter_t *b = data.battery;
	b->l1.power = b->l2.power = b->l3.power = p/3;
	b->total_power = p;
	b->battery_soc = soc;
	b->battery_voltage = 52.1;
	b->data_when = monotonic_d();
	data.soc_est = soc; data.soc_est_when = monotonic_d();
	data.soc_e_kwh = e; data.soc_emax_kwh = emax;
}

static int has(const char *s) { return data.dayplan_json && strstr(data.dayplan_json, s) != NULL; }
static int plan_has(const char *s) { return data.plan_json && strstr(data.plan_json, s) != NULL; }

int main(int argc, char *argv[]) {
	verbose_init(argv[0]); verbose = 0;
	strenum_init(&hvacmode, hvacmode_elts, 6, 58, hvacmode_lookup, 3);
	if (config_load(&data.cfg, argv[1])) { fprintf(stderr, "%s\n", data.cfg.error); return 1; }
	setup_inverters(&data); data.m = (void*)1; data.device = json_object();
	setup_fuses(&data);
	for (int k = 0; k < 3; k++) fuse_init(&data.fuse[k], &data.fuse[k].p, 0);
	pthread_mutex_init(&data.mutex, NULL);
	pthread_mutex_init(&data.solar_mutex, NULL);
	pthread_mutex_init(&data.sql.mutex, NULL); pthread_cond_init(&data.sql.cond, NULL);
	data.sql.last = &data.sql.first;
	pthread_t th; pthread_create(&th, NULL, fake_mysql, NULL);
	solar_prices.n = 0; solar_prices.fetched = monotonic_s(); solar_prices.failed = 0;
	// the table commands says IDLE
	plan_cmds.n = 0; plan_cmds.fetched = monotonic_s(); plan_cmds.fetched_t = time(NULL);

	CHECK(data.cfg.dayplan_mode == PLAN_MODE_DRY_RUN && data.cfg.dayplan_power == 9000,
			"dry run, the power of battery_plan");

	// the net load of yesterday: 0.3 kWh every quarter
	time_t t = time(NULL);
	long long q = t - t%900;
	for (long long s = q - 2*86400; s < q; s += 900) dayplan_hist_put(s, 0.3, -1, NAN, NAN);
	dayplan.hist_loaded = 1;

	// without an estimate: no plan, the table
	meter(1200); battery(0, 60, 0, 0);
	data.soc_est_when = 0;
	fake_n = 0;
	mangrid_manage(&data, MANGRID_EMETER);
	CHECK(dayplan_command() == -1 && count("domoctopus/battery/dayplan") == 0, "no estimate: no plan");

	// 7 degrees outside
	for (int i = 0; i < data.cfg.no_outdoor; i++) {
		data.cfg.outdoor[i]->valid = 1; data.cfg.outdoor[i]->temp = 7; data.cfg.outdoor[i]->when = monotonic_s();
	}

	// 40 of 120 kWh above the reserve, prices until the end of tomorrow
	battery(0, 60, 40, 120);
	fake_n = 0;
	int pq = price_queries;
	mangrid_manage(&data, MANGRID_EMETER);
	char want[64];
	CHECK(dayplan_command() >= 0, "a command for this quarter");
	CHECK(count("domoctopus/battery/dayplan") == 1, "the plan published");
	CHECK(price_queries == pq, "the prices of the first try are still fresh");
	snprintf(want, sizeof(want), "%s", bp_command_name(dayplan_command()));
	CHECK(dayplan_inserts == 1 && !strcmp(dayplan_cmd, want), "the command stored in dayplan");
	snprintf(want, sizeof(want), "\"until\":%lld", q + 2*86400LL);
	CHECK(has(want) && has("\"quarters\":192"), "planned until the end of the prices (2 days)");
	CHECK(has("\"forecast_unknown\":0"), "yesterday gives the whole forecast");
	{	// the planned state of charge: from now, one point per quarter, 0..100 %
		json_t *j = json_loads(data.dayplan_json, 0, NULL), *sp = json_object_get(j, "soc_plan");
		int k0 = (dayplan.cmd_start - dayplan.plan_start)/DAYPLAN_QUARTER;
		int ok = json_is_array(sp) && (int)json_array_size(sp) == dayplan.plan.n - k0 + 1;
		for (size_t i = 0; ok && i < json_array_size(sp); i++) {
			double v = json_number_value(json_array_get(json_array_get(sp, i), 1));
			ok = v >= 0 && v <= 100;
		}
		{	// the runs: the mean buy price of their quarters, lowest, highest
			json_t *runs = json_object_get(j, "runs");
			int good = json_array_size(runs) > 0, total = 0;
			for (size_t i = 0; good && i < json_array_size(runs); i++) {
				json_t *x = json_array_get(runs, i);
				long long st = json_integer_value(json_object_get(x, "start"));
				int n = json_integer_value(json_object_get(x, "quarters")), k = (st - dayplan.plan_start)/900;
				double sum = 0, lo = 1e9, hi = -1e9;
				for (int m = k; m < k + n; m++) {
					sum += dayplan.q[m].buy;
					lo = fmin(lo, dayplan.q[m].buy);
					hi = fmax(hi, dayplan.q[m].buy);
				}
				good = n > 0 && fabs(json_number_value(json_object_get(x, "buy")) - sum/n) < 1e-4 &&
					fabs(json_number_value(json_object_get(x, "buy_min")) - lo) < 1e-4 &&
					fabs(json_number_value(json_object_get(x, "buy_max")) - hi) < 1e-4;
				total += n;
			}
			CHECK(good && total == dayplan.plan.n - k0, "the runs: mean, lowest and highest buy price of their quarters");
		}
		CHECK(ok && fabs(json_number_value(json_array_get(json_array_get(sp, 0), 1)) -
					json_number_value(json_object_get(j, "soc"))) < 0.11,
				"soc_plan: from the estimate now, a point per quarter, within 0..100 %");
		json_decref(j);
	}
	{	// no cost price yet with 40 kWh in the battery: the plan can't know it
		json_t *j = json_loads(data.dayplan_json, 0, NULL), *cp = json_object_get(j, "cost_plan");
		int nulls = json_is_array(cp) && json_array_size(cp) == json_array_size(json_object_get(j, "soc_plan"));
		for (size_t i = 0; nulls && i < json_array_size(cp); i++) nulls = json_is_null(json_array_get(json_array_get(cp, i), 1));
		CHECK(nulls, "cost_plan: a point per quarter, all unknown without a cost price now");
		CHECK(cost_updates == 1 && isnan(cost_stored), "the cost price (unknown: NULL) stored with the command");
		json_decref(j);
	}
	CHECK(has("\"expected_saving\":") && has("\"battery_kwh\":") && has("\"battery_price_source\":\"median buy price\""),
			"the expected saving, the battery valued (no cost price yet: the median buy price)");
	CHECK(has("\"command\":\"CHARGE\"") && has("\"command\":\"DISCHARGE\""),
			"the fake prices: a cheap night, a dear evening: CHARGE and DISCHARGE planned");
	CHECK(plan_has("\"dayplan\":\"") && plan_has("\"command_source\":\"commands\""),
			"dry run: the plan shows the planner, the table decides");
	CHECK(plan_has("\"command\":\"IDLE\""), "and the table says IDLE");
	int cmd = dayplan_command();

	// after the known prices: 24 h predicted from NED
	CHECK(ned_fit_queries == 1 && dayplan.fit.n == 14*96 && fabs(dayplan.fit.slope + 0.20) < 1e-3,
			"the prices fitted on 14 days of NED data");
	snprintf(want, sizeof(want), "\"until\":%lld", q + 2*86400LL);
	CHECK(ned_until == q + 2*86400LL && dayplan.predicted == 96 && dayplan.plan.n == 192 + 96,
			"the forecast from the end of the known prices, 24 h");
	CHECK(fabs(dayplan.q[192].buy - (0.30 - 0.20*0.8)) < 1e-3 && fabs(dayplan.q[192].sell - dayplan.q[192].buy) < 1e-3,
			"predicted: 0.30 - 0.20 x 0.8, sell = buy - the spread");
	CHECK(has(want) && has("\"predicted_until\":") && has("\"price_fit\":{") && has("\"predicted\":true"),
			"in the plan: until the known prices, predicted after it");
	CHECK(has("\"known_end_kwh\":") && has("\"predicted_price\":{\"mean\":"),
			"the plan: the energy at the end of the known prices, the estimated extremes");
	{
		json_t *n = json_loads(data.ned_json ? data.ned_json : "null", 0, NULL), *days = json_object_get(n, "days");
		json_t *d1 = NULL, *x;
		size_t i;
		json_array_foreach(days, i, x)
			if (!strcmp(json_string_value(json_object_get(x, "kind")), "much wind and sun") &&
					(!d1 || json_real_value(json_object_get(x, "share")) > json_real_value(json_object_get(d1, "share")))) d1 = x;
		CHECK(json_array_size(json_object_get(n, "series")) == 8 && json_array_size(days) >= 3,
				"NED status: 8 series, the coming days");
		CHECK(d1 && json_real_value(json_object_get(d1, "share")) > 0.7 &&
				!strcmp(json_string_value(json_object_get(d1, "kind")), "much wind and sun") &&
				json_is_real(json_object_get(d1, "price")),
				"the windy day (in the fake): much wind and sun, an estimated price");
		CHECK(json_object_get(n, "fit") && json_integer_value(json_object_get(n, "fit_quarters")) == 14*96,
				"the fit in the NED status");
		json_decref(n);
	}

	{	// ned_fetch.py stored something: fit again now, not after the hour
		int nf = ned_fit_queries;
		dayplan_ned(&data, q, q + 2*86400LL, monotonic_s());
		CHECK(ned_fit_queries == nf, "nothing new in ned: no new fit");
		ned_last_fetched += 900;
		dayplan_ned(&data, q, q + 2*86400LL, monotonic_s());
		CHECK(ned_fit_queries == nf + 1 && data.ned_json, "a new fetch in ned: fitted again, the status too");
	}
	CHECK(!(dayplan.mask & DPM_DE) && dayplan.de_quarters == 0, "no German weather: the Dutch share alone");
	{	// the energy table: five periods, every column, the loss unknown
		json_t *e = energy_json(&data);
		char *txt = e ? json_dumps(e, JSON_COMPACT) : NULL;
		CHECK(txt && json_array_size(json_object_get(e, "quarter")) == 1 &&
				json_array_size(json_object_get(e, "year")) == 1 &&
				strstr(txt, "\"pv\":1.0,") && strstr(txt, "\"loss\":null") &&
				strstr(txt, "\"benefit_eur\":12.0") && strstr(txt, "\"priced\":4.0"),
				"energy.json: per quarter, hour, day, month, year");
		CHECK(txt && strstr(txt, "\"follow\":{\"today\":[{\"command\":\"DISCHARGE\",\"rule\":\"cap\",\"quarters\":5,") &&
				json_array_size(json_object_get(json_object_get(e, "follow"), "week")) == 1,
				"energy.json: the rules of the battery plan (v_follow), today and 7 days");
		free(txt);
		json_decref(e);
	}
	{	// with a cost price: the plan from it by average cost; a quarter that
		// only delivers keeps it, charging moves it towards what it costs
		pthread_mutex_lock(&data.solar_mutex);
		data.soc_cost_price = 0.25;
		pthread_mutex_unlock(&data.solar_mutex);
		dayplan.cmd_start = 0;	/* a new plan */
		mangrid_manage(&data, MANGRID_EMETER);
		json_t *j = json_loads(data.dayplan_json, 0, NULL), *cp = json_object_get(j, "cost_plan");
		int k0 = (dayplan.cmd_start - dayplan.plan_start)/DAYPLAN_QUARTER, kept = 1, bounded = 1, moved = 0, n = 0, checked = 0;
		double maxbuy = 0;
		for (int k = k0; k < dayplan.plan.n; k++) maxbuy = fmax(maxbuy, dayplan.q[k].buy);
		double first = json_number_value(json_array_get(json_array_get(cp, 0), 1));
		for (size_t i = 1; i < json_array_size(cp); i++) {
			json_t *a = json_array_get(json_array_get(cp, i - 1), 1), *b = json_array_get(json_array_get(cp, i), 1);
			if (!json_is_number(a) || !json_is_number(b)) continue;
			double va = json_number_value(a), vb = json_number_value(b);
			n++;
			if (vb < 0 || vb > fmax(0.25, maxbuy/0.6)) bounded = 0;
			if (fabs(vb - va) > 1e-4) moved++;
		}
		// a quarter that only delivers: the same, or a little higher (the
		// standby loss takes energy but no value), never lower (checked
		// through the planned energy going down)
		{	// (the energy after a quarter from the planned state of charge:
			// the battery of this test has a state of charge that doesn't
			// match its energy, so from the plan's own kWh and scale)
			json_t *sp = json_object_get(j, "soc_plan");
			double kmax = json_number_value(json_object_get(j, "kwh_max"));
			double per = kmax > 0 ? (100 - data.cfg.soc_reserve)/kmax : 1;
			double sfirst = json_number_value(json_array_get(json_array_get(sp, 0), 1));
			double efirst = fmax(0, dayplan.cmd_e);
			for (size_t i = 1; i < json_array_size(cp) && i < json_array_size(sp); i++) {
				double s0 = json_number_value(json_array_get(json_array_get(sp, i - 1), 1));
				double s1 = json_number_value(json_array_get(json_array_get(sp, i), 1));
				double e1 = efirst + (s1 - sfirst)/per;
				json_t *a = json_array_get(json_array_get(cp, i - 1), 1), *b = json_array_get(json_array_get(cp, i), 1);
				// (near empty the fixed standby loss is a big share of what
				// is left, 0.025 kWh of 0.9 is 2.5 %: only where at least
				// 10 kWh is left, a fraction of a percent)
				if (json_is_number(a) && json_is_number(b) && s1 < s0 - 0.2 && e1 >= 10) {
					double va = json_number_value(a), vb = json_number_value(b);
					checked++;
					if (vb < va - 1e-5 || vb > va*1.01) kept = 0;
				}
			}
		}
		printf("      cost plan: from %.4f, %d quarters, %d changed, %d delivering checked\n", first, n, moved, checked);
		CHECK(fabs(first - 0.25) < 1e-9 && n > 100 && bounded, "cost_plan: from the cost price now, within bounds");
		CHECK(kept && checked > 0, "cost_plan: a quarter that delivers keeps the cost price (average cost; the standby loss a little up)");
		CHECK(moved > 0, "cost_plan: charging moves it");
		CHECK(fabs(cost_stored - 0.25) < 1e-9, "the cost price stored with the command");
		json_decref(j);
		pthread_mutex_lock(&data.solar_mutex);
		data.soc_cost_price = NAN;
		pthread_mutex_unlock(&data.solar_mutex);
	}
	{	// the history of the cost price in prices.json: the stored quarters and now
		json_t *h = cost_history(&data, 1000);
		CHECK(json_array_size(h) == 3 && fabs(json_number_value(json_array_get(json_array_get(h, 1), 1)) - 0.21) < 1e-9 &&
				json_is_null(json_array_get(json_array_get(h, 2), 1)), "the history of the cost price: stored, and now");
		json_decref(h);
	}
	{	// the same quarters with other prices (a correction of a tax): a
		// new plan within DAYPLAN_PRICES_REFRESH, not at the next quarter
		time_t t = time(NULL);
		long long q = t - t%DAYPLAN_QUARTER;
		dayplan.fetched = 0;
		dayplan_prices(&data, q, monotonic_s());
		dayplan.fetched = 0;
		CHECK(dayplan_prices(&data, q, monotonic_s()) == 0, "the same prices again: no change");
		sell_minus = 10650;
		dayplan.fetched = 0;
		CHECK(dayplan_prices(&data, q, monotonic_s()) == 1 && fabs(dayplan.sell[0] - (dayplan.buy[0] - 0.1065)) < 1e-9,
				"other prices for the same quarters: a change (a new plan)");
		dayplan.fetched = 0;
		CHECK(dayplan_prices(&data, q, monotonic_s()) == 0, "and then not again");
		sell_minus = 0;
		dayplan.fetched = 0;
		dayplan_prices(&data, q, monotonic_s());
	}
	{	// the tally of a quarter that is over goes into its row of dayplan
		time_t t = time(NULL);
		long long q = t - t%DAYPLAN_QUARTER;
		dayplan.fol.q = q - DAYPLAN_QUARTER;
		dayplan.fol.rule = BP_FOLLOW_CAP;
		dayplan.fol.follow_s = 120;
		dayplan.fol.pulse_wh = NAN;
		int n = follow_updates;
		dayplan_manage(&data);
		CHECK(follow_updates == n + 1 && follow_rule && !strcmp(follow_rule, "cap") &&
				follow_start == q - DAYPLAN_QUARTER && dayplan.fol.q == 0,
				"the rule of a quarter that is over: stored in dayplan");
		dayplan.fol.q = q;	/* this quarter: not yet */
		dayplan_manage(&data);
		CHECK(follow_updates == n + 1 && dayplan.fol.q == q, "this quarter's: not yet");
		dayplan.fol.q = 0;
	}
	heatloss.fetched = 0;
	heatloss_update(&data, time(NULL), monotonic_s());
	CHECK(heatloss.fit.days >= 18 && fabs(heatloss.fit.h - 0.3) < 0.01 && fabs(heatloss.fit.gains - 0.5) < 0.05 &&
			data.heatloss_json && strstr(data.heatloss_json, "\"w_per_k\":300"),
			"the heat loss of the house: 300 W/K, 500 W free heat");
	printf("      heat loss %.4f kW/K, gains %.3f kW, %d days\n", heatloss.fit.h, heatloss.fit.gains, heatloss.fit.days);
	{	// yesterday 10 C and the heat pump 0.2 kWh a quarter, the forecast 0 C:
		// the heat pump uses more (more heat, lower COP), the net load with it
		for (long long s = q - 2*86400; s < q; s += 900) dayplan_hist_put(s, 0.3, 0.2, 10, NAN);
		t_forecast = 0;
		dayplan.plan_start = 0; dayplan.cmd_start = 0;
		dayplan_manage(&data);
		double sc = dayplan_hp_scale(heatloss.t_in, 10, 0, NAN, NAN);
		CHECK(sc > 1.5 && fabs(dayplan.fc_hp[0] - 0.2*(sc - 1)) < 1e-9 &&
				fabs(dayplan.q[0].net - (0.3 + 0.2*(sc - 1))) < 1e-9,
				"colder tomorrow: the heat pump in the forecast scaled up");
		printf("      scale %.3f (heat %.2f -> %.2f kW, COP %.2f -> %.2f), net %.3f kWh\n", sc,
				hl_heat(&heatloss.fit, heatloss.t_in, 10, NAN, 1), hl_heat(&heatloss.fit, heatloss.t_in, 0, NAN, 1),
				heatloss_cop(10), heatloss_cop(0), dayplan.q[0].net);
		CHECK(has("\"heat_forecast\":{\"hp_kwh_adjust\":"), "in the plan JSON");
		heatloss.fetched = 0;
		heatloss_update(&data, time(NULL), monotonic_s());
		CHECK(data.heatloss_json && strstr(data.heatloss_json, "\"t_out\":0.0,\"heat\":132.0"),
				"the heat of the coming days: (300 W/K x 20 K - 500 W) x 24 h = 132 kWh");
		// warmer than the balance temperature: no heat needed -> 0
		CHECK(dayplan_hp_scale(heatloss.t_in, 10, 25, NAN, NAN) == 0 && dayplan_hp_scale(heatloss.t_in, 25, 0, NAN, NAN) == 1 &&
				dayplan_hp_scale(20, NAN, 0, NAN, NAN) == 1, "no heat then: none; none known before: unchanged");
		// the sun, measured by the panels: 0.4 kWh of heat per kWh
		sun = 1;
		heatloss.fetched = 0;
		heatloss_update(&data, time(NULL), monotonic_s());
		CHECK(fabs(heatloss.fit.sun - 0.4) < 0.02 && heatloss.fit.sun_days >= 18 &&
				fabs(heatloss.fit.h - 0.3) < 0.01 && fabs(heatloss.k_pv - 0.01) < 1e-12,
				"the sun: 0.4 kWh of heat per kWh of the panels; ours are 1 % of NED's");
		printf("      sun %.3f, %d days, H %.4f, G %.3f\n", heatloss.fit.sun, heatloss.fit.sun_days,
				heatloss.fit.h, heatloss.fit.gains);
		// the forecast: NED 1000 kWh a quarter for 4 h, ours 1 % of it:
		// 10 kWh a quarter, 160 kWh a day
		CHECK(data.heatloss_json && strstr(data.heatloss_json, "\"pv\":160.0") &&
				strstr(data.heatloss_json, "\"sun\":0.4"), "the coming days with the sun of NED's forecast");
		// a sunny day before, a dark one coming: more heat than the degrees alone say
		CHECK(dayplan_hp_scale(20, 5, 5, 1.0, 0) > 1.05 && dayplan_hp_scale(20, 5, 5, 1.0, NAN) == 1,
				"less sun coming: the heat pump more; the sun unknown: as the degrees");
		sun = 0;
		heatloss.fetched = 0;
		heatloss_update(&data, time(NULL), monotonic_s());
		for (long long s = q - 2*86400; s < q; s += 900) dayplan_hist_put(s, 0.3, -1, NAN, NAN);
		t_forecast = NAN;
		dayplan.plan_start = 0; dayplan.cmd_start = 0;
		dayplan_manage(&data);
		CHECK(dayplan.fc_hp[0] == 0 && fabs(dayplan.q[0].net - 0.3) < 1e-12, "without them: yesterday");
	}
	CHECK(data.ned_json && strstr(data.ned_json, "\"now_mw\":2230") &&
			strstr(data.ned_json, "{\"name\":\"FLAMANVILLE 1\",\"mw\":1330") &&
			strstr(data.ned_json, "{\"name\":\"PALUEL 2\",\"mw\":900") &&
			strstr(data.ned_json, "\"fr_nuclear_out_mw\":"),
			"the French nuclear fleet: per unit the largest loss, the units, per day");
	CHECK(data.ned_json && strstr(data.ned_json, "\"kind\":\"little wind and sun\"") &&
			strstr(data.ned_json, "\"kind\":\"much wind and sun\"") &&
			strstr(data.ned_json, "\"kind\":\"dunkelflaute\""),
			"the days: little wind and sun, much, dunkelflaute (share 7.5 %)");

	{	// the German weather: the price follows its wind index too
		de_mode = 1;
		ned_last_fetched += 900;
		dayplan_ned(&data, q, q + 2*86400LL, monotonic_s());
		// (the holdout selection: hold[mask] per combination tried, hold[0] the
		// Dutch share alone; fit_m the model chosen, its slopes share, then
		// the German wind and sun)
		CHECK((dayplan.mask & DPM_DE) && dayplan.de_quarters == 14*96 && dayplan.hold[DPM_DE] < 0.5*dayplan.hold[0] &&
				fabs(dayplan.fit_m.slopes[0] + 0.20) < 0.002 && fabs(dayplan.fit_m.slopes[1] + 0.10) < 0.002 &&
				fabs(dayplan.fit_m.slopes[2]) < 0.002,
				"the German weather helps: used");
		printf("      mask %d, holdout %.4f against %.4f; %.3f %.3f %.3f\n", dayplan.mask, dayplan.hold[DPM_DE],
				dayplan.hold[0], dayplan.fit_m.slopes[0], dayplan.fit_m.slopes[1], dayplan.fit_m.slopes[2]);
		CHECK(dayplan.ned_n > 0 && fabs(dayplan.ned_de[0][0] - de_wind(dayplan.ned_start[0])) < 1e-12,
				"the forecast has the German index");
		double want = 0.30 - 0.20*0.8 - 0.10*de_wind(dayplan.ned_start[0]);
		double with = dayplan_predict_model(dayplan.ned_start[0], 0.8, dayplan.ned_de[0][0], dayplan.ned_de[0][1]);
		double without = dayplan_predict_model(dayplan.ned_start[0], 0.8, NAN, NAN);
		printf("      predicted %.4f (want %.4f), without the index %.4f\n", with, want, without);
		CHECK(fabs(with - want) < 0.002 && isfinite(without) && fabs(without - with) > 0.005,
				"predicted with it; without the index of a quarter: the model without it");
		CHECK(data.ned_json && strstr(data.ned_json, "\"used\":[\"German weather\"") && strstr(data.ned_json, "\"de_wind\":"),
				"the NED status: the German model, the index per day");
		// there, but it doesn't explain the price
		de_mode = 2;
		ned_last_fetched += 900;
		dayplan_ned(&data, q, q + 2*86400LL, monotonic_s());
		CHECK(!(dayplan.mask & DPM_DE) && dayplan.de_quarters == 14*96 && isfinite(dayplan.hold[DPM_DE]),
				"unrelated German weather: not used");
		printf("      holdout %.4f against %.4f\n", dayplan.hold[DPM_DE], dayplan.hold[0]);
		de_mode = 0;
		ned_last_fetched += 900;
		dayplan_ned(&data, q, q + 2*86400LL, monotonic_s());
	}

	// heat pump or gas: consistent with the prices, stored
	CHECK(data.cfg.no_outdoor > 0 && isfinite(dayplan.cop) && dayplan.cop > 2 && dayplan.cop < 6,
			"a COP at 7 degrees");
	CHECK(fabs(dayplan.cmd_gas_heat - 1.2/(9.7694*data.cfg.boiler_efficiency)) < 1e-9,
			"gas: 1.20 EUR/m3 / (9.7694 kWh/m3 x efficiency)");
	CHECK(dayplan.cmd_heat == (dayplan.cmd_eprice/dayplan.cop < dayplan.cmd_gas_heat),
			"the heat pump when it is cheaper");
	CHECK(!strcmp(dayplan_heat, dayplan.cmd_heat ? "heat_pump" : "gas"), "stored in dayplan");
	CHECK(has("\"heat\":\"") && has("\"gas_heat_price\":"), "in the plan");
	// decided for every quarter with a gas price, an electricity price
	// (known or estimated) and a COP; the rest unknown (-1)
	int hp = 0, gas = 0, undecided_ok = 1, known;
	for (int k = 0; k < dayplan.plan.n; k++) {
		hp += dayplan.heat[k] == 1;
		gas += dayplan.heat[k] == 0;
		if (dayplan.heat[k] < 0 && !isnan(dayplan_gas_price(dayplan.plan_start + (long long)k*DAYPLAN_QUARTER)) &&
				!isnan(dayplan.eprice[k]) && !isnan(dayplan.cop_q[k])) undecided_ok = 0;
	}
	printf("      %d quarters, heat pump %d, gas %d\n", dayplan.plan.n, hp, gas);
	CHECK(hp + gas > 0 && undecided_ok, "decided for every quarter with a gas price");
	// very expensive gas: always the heat pump; nearly free gas: always gas
	gas_millicent = 1000000; dayplan.fetched = 0; dayplan.cmd_start = 0;
	mangrid_manage(&data, MANGRID_EMETER);
	hp = gas = 0;
	for (int k = 0; k < dayplan.plan.n; k++) { hp += dayplan.heat[k] == 1; gas += dayplan.heat[k] == 0; }
	CHECK(hp > 0 && gas == 0 && dayplan.cmd_heat == 1, "gas at 10 EUR/m3: the heat pump");
	gas_millicent = 1000; dayplan.fetched = 0; dayplan.cmd_start = 0;
	mangrid_manage(&data, MANGRID_EMETER);
	hp = gas = 0;
	for (int k = 0; k < dayplan.plan.n; k++) { hp += dayplan.heat[k] == 1; gas += dayplan.heat[k] == 0; }
	CHECK(gas > 0 && hp == 0 && dayplan.cmd_heat == 0, "gas at 1 ct/m3: gas");
	// against flipping: every run of heat pump / gas lasts at least
	// heat_min_run (an hour), except the last one (cut off by the end of
	// the plan)
	int switches[1] = { 0 };
	for (int m = 0; m < 1; m++) {
		for (long long g = 30000; g <= 200000; g += 10000) {	/* gas prices around the crossing */
			gas_millicent = g; dayplan.fetched = 0; dayplan.cmd_start = 0;
			mangrid_manage(&data, MANGRID_EMETER);
			int run = 1, shortest = 1000;
			known = (int)((dayplan.plan_until - dayplan.plan_start)/DAYPLAN_QUARTER);
			for (int k = 1; k < known; k++) {
				if (dayplan.heat[k] == dayplan.heat[k - 1]) { run++; continue; }
				if (run < shortest) shortest = run;
				run = 1;
				switches[m]++;
			}
			if (shortest < 4) { printf("  gas %lld: a run of %d quarters\n", g, shortest); fails++; }
		}
	}
	printf("  switches over the gas prices 0.30-2.00 EUR/m3: %d\n", switches[0]);
	CHECK(switches[0] > 0, "every run of heat pump or gas at least an hour (and it does switch)");

	{	// the heat pump in the plan: a history where the aircos heated
		// (0.25 kWh a quarter at 5 C, gas at night), the heat rate learned
		// from it; the plan's net load has the heat pump where it is
		// chosen and not where gas is; plan and choice in rounds
		time_t t = time(NULL);
		long long q = t - t%DAYPLAN_QUARTER;
		for (long long s = q - 2*86400; s < q; s += 900) {
			int hr = (int)(s/3600%24);
			dayplan_hist_put(s, 0.3 + (hr >= 6 ? 0.25 : 0), hr >= 6 ? 0.25 : 0, 5, NAN);
		}
		gas_millicent = 120000; dayplan.fetched = 0; dayplan.cmd_start = 0;
		mangrid_manage(&data, MANGRID_EMETER);
		double t_in = heatloss.nd ? heatloss.t_in : 20, cop5 = dayplan_cop(&data, 5);
		double want = 0.25*cop5/((t_in - 5)*0.25);
		printf("      heat rate %.3f kW/K (want %.3f) over %d quarters, %d rounds%s\n", dayplan.k_hp, want,
				dayplan.k_hp_n, dayplan.heat_rounds, dayplan.heat_cycle ? " (it went round)" : "");
		CHECK(fabs(dayplan.k_hp - want) < 1e-6 && dayplan.k_hp_n > 100, "the heat rate of the aircos learned from the history");
		int from_hist = 0, from_model = 0, in_ok = 1, hpq = 0, gasq = 0;
		for (int k = 0; k < dayplan.plan.n; k++) {
			if (dayplan.hp_net[k] > 0.02) from_hist += fabs(dayplan.hp_on[k] - dayplan.hp_net[k]) < 1e-12;
			else if (isfinite(dayplan.hp_on[k])) from_model++;
			if (!isfinite(dayplan.hp_on[k]) || dayplan.heat[k] < 0) continue;
			if (dayplan.heat[k] == 1) { hpq++; if (fabs(dayplan.hp_in[k] - dayplan.hp_on[k]) > 1e-9) in_ok = 0; }
			else { gasq++; if (dayplan.hp_in[k] != 0) in_ok = 0; }
		}
		printf("      heat pump load: %d quarters from the history, %d from the heat rate; heat pump %d, gas %d\n",
				from_hist, from_model, hpq, gasq);
		CHECK(from_hist > 0 && from_model > 0, "what the heat pump would draw: from the history where it heated, else the heat rate");
		CHECK(in_ok && hpq + gasq > 0, "the plan's net load: the heat pump where chosen, nothing where gas");
		CHECK(dayplan.heat_rounds >= 2 && dayplan.heat_rounds <= DAYPLAN_HEAT_ROUNDS, "plan and choice in rounds");
		CHECK(has("\"hp_kwh\":[") && has("\"heat_rounds\":") && has("\"hp_rate\":"), "in the plan: the heat pump load, the rounds");
		// the choice that ended it belongs to the plan: deciding again with
		// this plan gives the same (converged), or it was the cheapest
		if (!dayplan.heat_cycle) {
			signed char keep[DAYPLAN_MAX];
			double e0 = dayplan.cmd_e;
			memcpy(keep, dayplan.heat, dayplan.plan.n);
			for (int k = 0; k < dayplan.plan.n; k++) dayplan.heat[k] = -1;
			dayplan_heat_decide(&data, e0, dayplan.plan.emax, dayplan.plan.n, dayplan.hp_in);
			CHECK(!memcmp(keep, dayplan.heat, dayplan.plan.n), "converged: this plan gives the same choice again");
			memcpy(dayplan.heat, keep, dayplan.plan.n);
		}
		// the past for the chart: the electricity by what the quarter did
		json_t *hh = hp_heat_history(&data, 1000);
		double cop7 = dayplan_cop(&data, 7);
		const char *src[4] = { "grid", "solar", "battery", "grid" };
		double el[4] = { 0.30, 0.10, 0.18, 0.30 };
		int ok = json_array_size(hh) == 4;
		for (int k = 0; ok && k < 4; k++) {
			json_t *r = json_array_get(hh, k);
			ok = !strcmp(json_string_value(json_array_get(r, 3)), src[k]) &&
				fabs(json_number_value(json_array_get(r, 2)) - el[k]) < 1e-9 &&
				fabs(json_number_value(json_array_get(r, 1)) - round(1e5*el[k]/cop7)/1e5) < 1e-9;
		}
		CHECK(ok, "the past: imported the grid (buy), exported solar (sell), else the battery (cost price), by the COP then");
		json_decref(hh);
		// around the crossing: both choices; the load still as chosen, and the
		// rounds end (converged or the cheapest)
		int both = 0, maxr = 0, cycles = 0, all_ok = 1;
		for (long long g = 20000; g <= 80000; g += 5000) {
			gas_millicent = g; dayplan.fetched = 0; dayplan.cmd_start = 0;
			mangrid_manage(&data, MANGRID_EMETER);
			int h1 = 0, h0 = 0;
			for (int k = 0; k < dayplan.plan.n; k++) {
				if (!isfinite(dayplan.hp_on[k]) || dayplan.heat[k] < 0) continue;
				if (dayplan.heat[k] == 1) { h1++; if (fabs(dayplan.hp_in[k] - dayplan.hp_on[k]) > 1e-9) all_ok = 0; }
				else { h0++; if (dayplan.hp_in[k] != 0) all_ok = 0; }
			}
			both += h1 > 0 && h0 > 0;
			if (dayplan.heat_rounds > maxr) maxr = dayplan.heat_rounds;
			cycles += dayplan.heat_cycle;
		}
		printf("      gas 0.20-0.80 EUR/m3: %d prices with both, up to %d rounds, %d went round\n", both, maxr, cycles);
		CHECK(all_ok && both > 0 && maxr <= DAYPLAN_HEAT_ROUNDS,
				"around the crossing: both choices, the net load as chosen, the rounds end");
		for (long long s = q - 2*86400; s < q; s += 900) dayplan_hist_put(s, 0.3, -1, NAN, NAN);
	}

	gas_millicent = 120000; dayplan.fetched = 0; dayplan.cmd_start = 0;
	mangrid_manage(&data, MANGRID_EMETER);
	cmd = dayplan_command();

	// the same quarter: nothing new
	fake_n = 0;
	mangrid_manage(&data, MANGRID_EMETER);
	CHECK(count("domoctopus/battery/dayplan") == 0 && dayplan_command() == cmd, "the same quarter: kept");

	// mode on: battery_plan takes the command of the planner
	data.cfg.dayplan_mode = PLAN_MODE_ON;
	fake_n = 0;
	mangrid_manage(&data, MANGRID_EMETER);
	snprintf(want, sizeof(want), "\"command\":\"%s\"", bp_command_name(cmd));
	CHECK(plan_has(want) && plan_has("\"command_source\":\"day_planner\""), "on: the planner decides");

	// the quarter of the measurement is stored when it is over
	// the heat pump: 500 Wh in the quarter (the highest Faikin counts)
	// the Faikout reports "energy" instead of "Wh"; the largest difference counts
	data.cfg.aircos[0].state = json_pack("{s: f}", "Wh", 1000500.0);
	data.cfg.aircos[0].heard = monotonic_s();
	data.cfg.aircos[1].state = json_pack("{s: f}", "energy", 2000300.0);
	data.cfg.aircos[1].heard = monotonic_s();
	dayplan.hp_start[0] = 1000; dayplan.hp_valid[0] = 1;
	dayplan.hp_start[1] = 2000; dayplan.hp_valid[1] = 1;
	data.boiler_json = json_loads("{\"nrgtotal\":669.42,\"nrgheat\":368.52,\"dhw\":{\"nrg\":300.9}}", 0, NULL);
	data.boiler_heard = monotonic_s();
	dayplan.cnt_start[DAYPLAN_HEAT] = 368.22; dayplan.cnt_valid[DAYPLAN_HEAT] = 1;
	dayplan.cnt_start[DAYPLAN_DHW] = 300.7; dayplan.cnt_valid[DAYPLAN_DHW] = 0;
	dayplan.acc_start = q - 900; dayplan.acc_kwh = 0.2; dayplan.acc_s = 700;
	dayplan.acc_grid_in = 0.15; dayplan.acc_grid_out = 0.05;
	dayplan.acc_bat_in = 0.1; dayplan.acc_bat_out = 0.2;
	dayplan.acc_solar = 0.4;
	// two heated rooms at 20 and 21, a cooling_only room at 35 (not counted)
	for (int i = 0, n = 0; i < data.cfg.no_rooms; i++) {
		room_t *r = &data.cfg.rooms[i];
		if (r->cooling_only) { r->temp = 35; r->temp_valid = 1; }
		else if (n < 2 && (r->no_zones || r->no_radiators)) { r->temp = 20 + n++; r->temp_valid = 1; }
	}
	dayplan_measure(&data, t);
	CHECK(fabs(netload_hp - 0.5) < 1e-9, "the heat pump used 0.5 kWh of it");
	CHECK(fabs(netload_heat - 0.3) < 1e-9, "the boiler 0.3 kWh for heating (nrgheat)");
	CHECK(netload_dhw == -1, "hot water: not known at the start, NULL");
	CHECK(dayplan.hp_start[0] == 1000.5 && dayplan.hp_start[1] == 2000.3 &&
			dayplan.hp_valid[0] == (t - q < DAYPLAN_GAP) &&
			dayplan.cnt_start[DAYPLAN_DHW] == 300.9, "the counters at the start of the next quarter");
	double kwh = 0;
	CHECK(!dayplan_hist_get(q - 900, &kwh) && fabs(kwh - 0.2*900/700) < 1e-9,
			"a finished quarter: scaled to 900 s, in the history");
	CHECK(netload_inserts == 1, "and in the table netload");
	CHECK(fabs(netload_e[0] - netload_e[1] + netload_e[3] - netload_e[2] - netload_kwh) < 1e-9 &&
			netload_e[0] >= 0 && netload_e[1] >= 0 && netload_e[2] >= 0 && netload_e[3] >= 0 && netload_e[4] >= 0,
			"the energy table: grid in - out + battery out - in = the net load");
	printf("      grid in %.3f out %.3f, battery in %.3f out %.3f, solar %.3f, net %.3f\n", netload_e[0],
			netload_e[1], netload_e[2], netload_e[3], netload_e[4], netload_kwh);
	{	// the indoor temperature: the mean of the heated rooms
		double sum = 0;
		int n = 0;
		for (int i = 0; i < data.cfg.no_rooms; i++) {
			room_t *r = &data.cfg.rooms[i];
			if (r->cooling_only || !r->temp_valid || !(r->no_zones || r->no_radiators || r->no_aircos)) continue;
			sum += r->temp; n++;
		}
		CHECK(n ? fabs(netload_t_in - sum/n) < 1e-9 : isnan(netload_t_in), "netload_t_in: the mean of the heated rooms");
		printf("      %d heated rooms with a temperature, t_in %.2f\n", n, netload_t_in);
	}
	CHECK(dayplan.acc_start == q && dayplan.acc_s < 5, "a new quarter is measured");
	data.cfg.aircos[0].heard = data.cfg.aircos[1].heard = monotonic_s() - 1000;
	dayplan.hp_valid[0] = dayplan.hp_valid[1] = 1;
	dayplan.acc_start = q - 900; dayplan.acc_kwh = 0.2; dayplan.acc_s = 700;
	netload_hp = -2;
	dayplan_measure(&data, t);
	CHECK(netload_hp == -1, "no fresh Faikin: the heat pump NULL");
	dayplan.acc_start = q - 900; dayplan.acc_kwh = 0.2; dayplan.acc_s = 500;
	dayplan_hist_put(q - 900, 9, -1, NAN, NAN);
	dayplan_measure(&data, t);
	CHECK(!dayplan_hist_get(q - 900, &kwh) && kwh == 9, "less than 600 s measured: not stored");
	// measuring: 1200 W grid + 600 W battery = 1800 W net load
	meter(1200); battery(600, 60, 40, 120);
	dayplan.acc_last = monotonic_d() - 2; dayplan.acc_s = dayplan.acc_kwh = 0;
	dayplan_measure(&data, t);
	CHECK(fabs(dayplan.acc_s - 2) < 0.1 && fabs(dayplan.acc_kwh - 1800*dayplan.acc_s/3600000) < 1e-9,
			"grid + battery = the net load");

	{	// the fallback of Zonneplan: used when its views are there; without
		// them our own prices, and the views not tried again for a day
		int before = zp_queries, k = data.cfg.dayplan_heat_pump ? 2 : 1;	/* and gas */
		CHECK(before > 0 && dayplan.zp_failed == 0, "the prices with the fallback of Zonneplan");
		zp_missing = 1;
		dayplan.fetched = 0; dayplan.cmd_start = 0;
		dayplan_prices(&data, q, monotonic_s());
		CHECK(dayplan.n > 0 && dayplan.zp_failed != 0 && zp_queries == before + k,
				"no views of Zonneplan: our own prices");
		before = zp_queries;
		dayplan.fetched = 0;
		dayplan_prices(&data, q, monotonic_s());
		CHECK(dayplan.n > 0 && zp_queries == before, "and not tried again for a day");
		zp_missing = 0;
		dayplan.zp_failed -= 86400;
		dayplan.zp_gas_failed -= 86400;
		dayplan.fetched = 0;
		dayplan_prices(&data, q, monotonic_s());
		CHECK(dayplan.n > 0 && dayplan.zp_failed == 0 && zp_queries == before + k,
				"a day later: the views again");
	}

	// no prices: no plan, battery_plan falls back on the table
	price_days = 0;
	dayplan.fetched = 0; dayplan.cmd_start = 0;
	fake_n = 0;
	mangrid_manage(&data, MANGRID_EMETER);
	CHECK(dayplan_command() == -1 && plan_has("\"command_source\":\"commands\""),
			"no prices: the table again");

	// the status page
	pthread_mutex_lock(&data.mutex);
	json_t *s = status_json(&data);
	pthread_mutex_unlock(&data.mutex);
	CHECK(json_object_get(s, "day_planner") != NULL, "on the status page");
	json_decref(s);

	printf(fails ? "%d FAILURES\n" : "ALL OK\n", fails);
	return fails != 0;
}

/* battery soc in domoctopus: a fake mysql thread with batstats, batstate
 * and batconsts in memory; soc_tick() must give the same state as
 * batsoc.c directly (so as batsoc.php), also over several ticks (the
 * state goes through the tables by name), publish the values and the
 * discovery for Home Assistant, and add rows itself in "log" */
#define main new_main
#include "domoctopus.c"
#undef main
#include "fakes.h"
static int count(const char *s) { int n = 0; for (int i = 0; i < fake_n; i++) if (strstr(fake_log[i], s)) n++; return n; }
static const char *last(const char *s) { for (int i = fake_n - 1; i >= 0; i--) if (strstr(fake_log[i], s)) return fake_log[i]; return ""; }
int fails;
#define CHECK(c, m) do { if (c) printf("ok:   %s\n", m); else { printf("FAIL: %s\n", m); fails++; } } while (0)

/* the tables */
static struct { char name[40]; double value; } kv[2][128]; static int kv_n[2];
static struct { double ts, v, i, ahin, ahout; char command[16]; long long parameter; int operstat; } rows[8000];
static int n_rows, queries, replaces, inserts;

static void kv_put(int t, const char *name, double value) {
	for (int k = 0; k < kv_n[t]; k++) if (!strcmp(kv[t][k].name, name)) { kv[t][k].value = value; return; }
	snprintf(kv[t][kv_n[t]].name, 40, "%s", name);
	kv[t][kv_n[t]++].value = value;
}

static void answer(mysql_command_t *c) {
	const char *q = c->query;
	MYSQL_BIND *r = c->bind_result, *p = c->bind_param;
	queries++;
	c->ret = 0;
	if (!strncmp(q, "SELECT batconst_name", 20) || !strncmp(q, "SELECT batstate_name", 20)) {
		int t = q[7] == 'b' && q[10] == 's' ? 1 : 0; // batstate: 1
		t = strstr(q, "FROM batstate") ? 1 : 0;
		for (int k = 0; k < kv_n[t]; k++) {
			size_t len = strlen(kv[t][k].name);
			memcpy(r[0].buffer, kv[t][k].name, len + 1 <= r[0].buffer_length ? len + 1 : len);
			*r[0].length = len; *r[0].is_null = 0;
			*(double*)r[1].buffer = kv[t][k].value; *r[1].is_null = 0;
			c->row(c->row_priv);
		}
	} else if (!strncmp(q, "SELECT batstat_timestamp", 24)) {
		double from = *(double*)p[0].buffer;
		int n = 0;
		for (int k = 0; k < n_rows && n < 5000; k++) if (rows[k].ts > from) {
			double v[5] = { rows[k].ts, rows[k].v, rows[k].i, rows[k].ahin, rows[k].ahout };
			for (int j = 0; j < 5; j++) { *(double*)r[j].buffer = v[j]; *r[j].is_null = 0; }
			c->row(c->row_priv);
			n++;
		}
	} else if (!strncmp(q, "REPLACE INTO batconsts", 22) || !strncmp(q, "REPLACE INTO batstate", 21)) {
		int t = !strncmp(q, "REPLACE INTO batstate", 21), n = 0;
		for (const char *s = q; (s = strstr(s, "(?,?)")); s++) n++;
		for (int k = 0; k < n; k++) {
			char name[40];
			snprintf(name, sizeof(name), "%.*s", (int)*p[2*k].length, (char*)p[2*k].buffer);
			kv_put(t, name, *(double*)p[2*k + 1].buffer);
		}
		replaces++;
	} else if (!strncmp(q, "INSERT INTO batstats", 20)) {
		rows[n_rows].ts = *(long long*)p[0].buffer;
		rows[n_rows].operstat = *(int*)p[1].buffer;
		rows[n_rows].v = *(double*)p[2].buffer;
		rows[n_rows].i = *(double*)p[3].buffer;
		snprintf(rows[n_rows].command, 16, "%.*s", (int)*p[4].length, (char*)p[4].buffer);
		rows[n_rows].parameter = *(long long*)p[5].buffer;
		rows[n_rows].ahin = *(double*)p[6].buffer;
		rows[n_rows].ahout = *(double*)p[7].buffer;
		n_rows++; inserts++;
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

/* the rows of test_batsoc.ref */
static bs_row_t ref[8000]; static int n_ref;
static void load_ref(const char *file) {
	char line[512]; FILE *f = fopen(file, "r");
	while (f && fgets(line, sizeof(line), f)) {
		if (line[0] == '#') continue;
		bs_row_t *r = &ref[n_ref];
		if (sscanf(line, "%lf,%lf,%lf,%lf,%lf", &r->ts, &r->v, &r->i, &r->ahin, &r->ahout) == 5) n_ref++;
	}
	if (f) fclose(f);
}
static void add_rows(int from, int to) {
	for (int k = from; k < to; k++) {
		rows[n_rows].ts = ref[k].ts; rows[n_rows].v = ref[k].v; rows[n_rows].i = ref[k].i;
		rows[n_rows].ahin = ref[k].ahin; rows[n_rows].ahout = ref[k].ahout; n_rows++;
	}
}
static double stored(int t, const char *name) {
	for (int k = 0; k < kv_n[t]; k++) if (!strcmp(kv[t][k].name, name)) return kv[t][k].value;
	return NAN;
}

int main(int argc, char *argv[]) {
	verbose_init(argv[0]); verbose = 0;
	strenum_init(&hvacmode, hvacmode_elts, 6, 58, hvacmode_lookup, 3);
	if (config_load(&data.cfg, argv[1])) { fprintf(stderr, "%s\n", data.cfg.error); return 1; }
	setup_inverters(&data); data.m = (void*)1; data.device = json_object();
	pthread_mutex_init(&data.mutex, NULL);
	pthread_mutex_init(&data.sql.mutex, NULL); pthread_cond_init(&data.sql.cond, NULL);
	data.sql.last = &data.sql.first;
	pthread_t t; pthread_create(&t, NULL, fake_mysql, NULL);
	load_ref(argc > 2 ? argv[2] : "/home/claude/domoctopus/test_batsoc.ref");
	CHECK(n_ref > 3000, "reference rows");
	CHECK(data.cfg.soc_mode == SOC_MODE_FOLLOW && data.cfg.soc_interval == 10, "follow, every 10 s");

	// discovery: the same unique_ids as batsoc_mqtt.php
	shashtbl_init_simple(&data.topics, 5, 1);
	add_config_topics(&data);
	CHECK(shashtbl_search_elt_bykey(&data.topics, "batsoc/state") != NULL, "subscribed to batsoc/state");
	fake_n = 0;
	on_soc_init(&data, NULL);
	int nsens = (int)(sizeof(soc_sensors)/sizeof(soc_sensors[0]));
	CHECK(count("PUB homeassistant/sensor/batsoc/") == nsens, "a sensor for every key of the state");
	printf("      %.250s\n", last("batsoc/r0/config"));
	CHECK(count("\"unique_id\": \"batsoc_soc\"") == 1, "unique id as batsoc_mqtt.php");
	CHECK(count("\"default_entity_id\": \"sensor.batsoc_r0\"") == 1, "entity id");
	CHECK(count("\"state_topic\": \"batsoc/state\"") == nsens, "state topic");
	{	// the whole config of r0, beyond the 256 characters of the log
		on_soc_init(&data, NULL);
		json_t *j = NULL;
		// rebuild as on_soc_init does is not possible from outside, check the table
		CHECK(!strcmp(soc_sensors[12].key, "r0") && soc_sensors[12].diag &&
				!strcmp(soc_sensors[12].unit, "mΩ"), "r0: diagnostic, in mOhm");
		CHECK(!strcmp(soc_sensors[8].class, "timestamp") && !soc_sensors[8].sc, "last_full: a timestamp");
		(void)j;
	}

	// nothing yet: nothing published
	fake_n = 0;
	soc_tick(&data);
	CHECK(count("PUB batsoc/state") == 0 && replaces == 0, "empty: nothing");

	// all at once (batches of 5000) against batsoc.c directly
	bs_consts_t c; bs_state_t st; bs_output_t o;
	bs_consts_default(&c); bs_state_new(&st);
	for (int k = 0; k < n_ref; k++) bs_step(&st, &c, &ref[k], &o);
	add_rows(0, n_ref / 3);
	soc_tick(&data);
	add_rows(n_ref / 3, n_ref / 3 + 1); // one row
	soc_tick(&data);
	soc_tick(&data); // no new rows
	add_rows(n_ref / 3 + 1, n_ref);
	fake_n = 0;
	soc_tick(&data);
	CHECK(stored(1, "soc") == st.soc && stored(1, "var") == st.var && stored(1, "h") == st.h &&
			stored(1, "ts") == st.ts && stored(1, "p22") == st.p22 && stored(1, "last_full") == st.last_full,
			"state in batstate as batsoc.c, over four ticks");
	// batconsts: 21 constants and the OCV table up to 1.000 (29 points);
	// batstate: 36 values (with the cost price and the temperature)
	CHECK(stored(0, "cap_ah") == c.cap_ah && stored(0, "r0") == c.r0 && stored(0, "eta_chg") == c.eta_chg &&
			stored(0, "ocv_0995") == 3.3986 && kv_n[0] == 21 + 29 && kv_n[1] == 36, "batconsts");
	bs_values_t v; bs_values(&st, &c, 3140, &v);
	char want[64]; snprintf(want, sizeof(want), "\"soc\": %.2f", v.soc);
	CHECK(strstr(last("PUB batsoc/state"), want) && strstr(last("PUB batsoc/state"), "\"last_full\": \"20"), "published batsoc/state");
	printf("      %.200s\n", last("PUB batsoc/state"));
	snprintf(want, sizeof(want), "\"soc\":%.2f", v.soc);
	CHECK(data.soc_json && strstr(data.soc_json, want) && strstr(data.soc_json, "\"updated\":\"20") &&
			strstr(data.soc_json, "\"n_learn\":"), "for the status page, all values");

	// a constant stored by hand wins (as in PHP), a stored unknown one stays
	kv_put(0, "i_drain", 2.0); kv_put(0, "something_else", 7);
	rows[n_rows] = rows[n_rows - 1]; rows[n_rows].ts += 60; n_rows++;
	soc_tick(&data);
	CHECK(stored(0, "i_drain") != 1.055 && fabs(stored(0, "i_drain") - 2.0) < 0.01 &&
			stored(0, "something_else") == 7, "stored constants win, unknown ones are left");

	// log: domoctopus adds the row itself, from the battery inverter and the plan
	data.cfg.soc_mode = SOC_MODE_LOG;
	inverter_t *b = data.battery;
	b->battery_voltage = 52.3; b->battery_current = -40.5; b->battery_chrg_in = 123456;
	b->battery_chrg_out = 120000; b->operation_opstt = 295; b->data_when = monotonic_d();
	snprintf(data.plan_command, sizeof(data.plan_command), "CHARGE"); data.plan_setpoint = -9000;
	int before = n_rows;
	soc_tick(&data);
	CHECK(n_rows == before + 1 && rows[before].v == 52.3 && rows[before].i == -40.5 &&
			!strcmp(rows[before].command, "CHARGE") && rows[before].parameter == -9000 &&
			rows[before].operstat == 295 && rows[before].ahin == 123456, "log: the row as command_from_db");
	CHECK(stored(1, "ahin") == 123456 && stored(1, "v") == 52.3, "and it went through the estimator");
	b->data_when = monotonic_d() - 120;
	soc_tick(&data);
	CHECK(n_rows == before + 1, "log: no row without fresh data of the battery inverter");
	(void)count;

	printf("%s\n", fails ? "SOME FAILED" : "ALL OK");
	return fails != 0;
}

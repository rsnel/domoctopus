/* the fetchers that replace cron jobs: solar and de_weather against a
 * fake Open-Meteo (the curl fake of fakes.c) and a database
 * that keeps the statements */
#define main new_main
#include "domoctopus.c"
#undef main
#include "fakes.h"

int fails;
#define CHECK(c, m) do { if (c) printf("ok:   %s\n", m); else { printf("FAIL: %s\n", m); fails++; } } while (0)

/* the statements, joined */
static char sqls[1 << 22];
static int nsql, db_down;

static void answer(mysql_command_t *c) {
	c->ret = db_down ? -1 : 0;
	if (db_down) return;
	nsql++;
	size_t len = strlen(sqls);
	snprintf(sqls + len, sizeof(sqls) - len, "%s;\n", c->query);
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

static char asked[8192], body[200000];
static const char *web(const char *url) {
	snprintf(asked, sizeof(asked), "%s", url);
	return body[0] ? body : NULL;
}

/* how often s occurs in sqls */
static int count(const char *s) {
	int n = 0;
	for (const char *p = sqls; (p = strstr(p, s)); p++) n++;
	return n;
}

int main(int argc, char *argv[]) {
	time_t now = time(NULL);

	verbose_init(argv[0]); verbose = 0;
	setenv("TZ", "Europe/Amsterdam", 1); tzset();
	if (config_load(&data.cfg, argv[1])) { fprintf(stderr, "%s\n", data.cfg.error); return 1; }
	CHECK(data.cfg.fetch_solar && data.cfg.fetch_solar_minute == 7 && data.cfg.fetch_de && data.cfg.fetch_de_minute == 23 &&
			data.cfg.fetch_de_back == 30 && data.cfg.fetch_de_ahead == 8, "the example: solar and de_weather on, the cron minutes");
	pthread_mutex_init(&data.sql.mutex, NULL); pthread_cond_init(&data.sql.cond, NULL);
	data.sql.last = &data.sql.first;
	pthread_t fm; pthread_create(&fm, NULL, fake_mysql, NULL);
	pthread_mutex_init(&data.pf_mutex, NULL);
	keep_running = 1;
	fake_curl_answer = web;

	// the next hour at the minute
	struct tm tm;
	time_t h = fetch_hourly(now, 7);
	localtime_r(&h, &tm);
	CHECK(h > now && h <= now + 3600 && tm.tm_min == 7 && tm.tm_sec == 0, "fetch_hourly: the next :07");

	// solar: the location of the day planner
	data.cfg.dayplan_lat = 52.0; data.cfg.dayplan_lon = 5.0;
	snprintf(body, sizeof(body), "{\"minutely_15\": {\"time\": [1796083200, 1796084100], \"shortwave_radiation\": [0, 10.25], "
			"\"direct_normal_irradiance\": [0, null], \"diffuse_radiation\": [0, 10], \"temperature_2m\": [3.5, 3.4]}}");
	fetch_solar(&data);
	struct fetch_s *f = &data.fetch[FETCH_SOLAR];
	CHECK(strstr(asked, "https://api.open-meteo.com/v1/forecast?latitude=52.0000&longitude=5.0000&minutely_15=") &&
			strstr(asked, "forecast_days=7&past_days=1"), "solar: the url");
	CHECK(!f->problem && !strcmp(f->result, "7 values stored") && f->tried && f->stored, "solar: 7 values stored");
	printf("      %s\n", f->result);
	char row[128];
	snprintf(row, sizeof(row), "(1796083200, 211, 1, 0.000, 10.250, %lld, %lld)", (long long)now, (long long)now);
	CHECK(count("REPLACE INTO ned (ned_start, ned_type, ned_classification, ned_capacity, ned_volume, ned_lastupdate, ned_fetched) VALUES ") == 1 &&
			count(row) == 1 && !count("212, 1, 0.000, 0.000, ") == 0, "solar: the REPLACE as solar_fetch.py --sql");
	CHECK(f->next == fetch_hourly(now, 7), "solar: next at :07");

	// Open-Meteo down: a problem, again in 5 minutes
	body[0] = 0;
	fetch_solar(&data);
	CHECK(f->problem && strstr(f->result, "Open-Meteo:") && f->next >= now + 295 && f->next <= time(NULL) + 300,
			"solar: Open-Meteo down: a problem, again after 5 minutes");
	printf("      %s\n", f->result);
	fake_curl_code = 429;
	snprintf(body, sizeof(body), "{\"error\": true, \"reason\": \"too many\"}");
	fetch_solar(&data);
	CHECK(f->problem && strstr(f->result, "HTTP 429"), "solar: HTTP 429: a problem");
	printf("      %s\n", f->result);
	fake_curl_code = 200;

	// without a location
	data.cfg.dayplan_lat = data.cfg.dayplan_lon = 0;
	fetch_solar(&data);
	CHECK(f->problem && strstr(f->result, "no location"), "solar: no location: a problem");
	data.cfg.dayplan_lat = 52.0; data.cfg.dayplan_lon = 5.0;

	// de_weather: 14 locations, 3 hours
	size_t len = snprintf(body, sizeof(body), "[");
	for (int p = 0; p < 14; p++)
		len += snprintf(body + len, sizeof(body) - len, "%s{\"hourly\": {\"time\": [1796083200, 1796086800, 1796090400], "
				"\"wind_speed_100m\": [6, 6, 6], \"shortwave_radiation\": [0, 100, 200], \"temperature_2m\": [1, 2, 3]}}",
				p ? "," : "");
	snprintf(body + len, sizeof(body) - len, "]");
	sqls[0] = 0;
	fetch_de_weather(&data);
	f = &data.fetch[FETCH_DE_WEATHER];
	CHECK(strstr(asked, "latitude=54.5%2C") && strstr(asked, "past_days=30&forecast_days=8"), "de_weather: the url");
	CHECK(!f->problem && !strcmp(f->result, "24 values stored"), "de_weather: 8 quarters x 3 values");
	printf("      %s\n", f->result);
	snprintf(row, sizeof(row), "(1796083200, 201, 2, 0.000, %.4f, %lld, %lld)", om_power_curve(6), (long long)now, (long long)now);
	CHECK(count(row) == 1 && count(", 202, 2, 0.000, 0.1000, ") == 4, "de_weather: measured (the past), 4 decimals");
	CHECK(f->next == fetch_hourly(now, 23), "de_weather: next at :23");
	snprintf(body, sizeof(body), "[{\"hourly\": {\"time\": [1796083200]}}]");
	fetch_de_weather(&data);
	CHECK(f->problem && strstr(f->result, "1 locations in the answer, 14 asked"), "de_weather: one location: a problem");

	// the database away
	db_down = 1;
	snprintf(body, sizeof(body), "{\"minutely_15\": {\"time\": [1796083200], \"temperature_2m\": [3.5]}}");
	fetch_solar(&data);
	CHECK(data.fetch[FETCH_SOLAR].problem && strstr(data.fetch[FETCH_SOLAR].result, "storing failed"), "the database away: a problem");
	db_down = 0;

	// many rows: REPLACE in parts of 500
	len = snprintf(body, sizeof(body), "{\"minutely_15\": {\"time\": [");
	for (int k = 0; k < 300; k++) len += snprintf(body + len, sizeof(body) - len, "%s%d", k ? "," : "", 1796083200 + 900*k);
	len += snprintf(body + len, sizeof(body) - len, "], \"temperature_2m\": [");
	for (int k = 0; k < 300; k++) len += snprintf(body + len, sizeof(body) - len, "%s1", k ? "," : "");
	len += snprintf(body + len, sizeof(body) - len, "], \"shortwave_radiation\": [");
	for (int k = 0; k < 300; k++) len += snprintf(body + len, sizeof(body) - len, "%s2", k ? "," : "");
	snprintf(body + len, sizeof(body) - len, "]}}");
	sqls[0] = 0; nsql = 0;
	fetch_solar(&data);
	CHECK(!data.fetch[FETCH_SOLAR].problem && nsql == 2 && !strcmp(data.fetch[FETCH_SOLAR].result, "600 values stored"),
			"600 values: 2 statements");

	// the status: every fetcher, on or not
	json_t *a = fetches_json(&data);
	CHECK(json_array_size(a) == FETCH_N && !strcmp(json_string_value(json_object_get(json_array_get(a, 1), "name")), "solar") &&
			json_is_true(json_object_get(json_array_get(a, 1), "on")) &&
			json_is_false(json_object_get(json_array_get(a, FETCH_ZONNEPLAN), "on")) &&
			!strcmp(json_string_value(json_object_get(json_array_get(a, FETCH_ZONNEPLAN), "script")), "zonneplan_fetch.py"),
			"status json: fetches");
	json_decref(a);

	keep_running = 0;
	printf(fails ? "== itest_fetch: %d FAILURES\n" : "== itest_fetch: ALL OK\n", fails);
	return fails != 0;
}

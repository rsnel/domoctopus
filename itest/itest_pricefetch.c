/* the price fetch: pf_round against a table epex in memory and a fake
 * easyEnergy (the curl fake of fakes.c) */
#define main new_main
#include "domoctopus.c"
#undef main
#include "fakes.h"

int fails;
#define CHECK(c, m) do { if (c) printf("ok:   %s\n", m); else { printf("FAIL: %s\n", m); fails++; } } while (0)

/* the table epex: id, prev (0: NULL), start, price ("": NULL) */
static struct { long long id, prev, start; char price[16]; } ep[3000];
static int nep, db_down;

static void answer(mysql_command_t *c) {
	const char *q = c->query;
	MYSQL_BIND *r = c->bind_result, *p = c->bind_param;
	c->ret = 0;
	if (db_down) { c->ret = -1; return; }
	if (strstr(q, "FROM epex e LEFT JOIN epex n")) {
		int best = -1;
		for (int i = 0; i < nep; i++) {
			int has_next = 0;
			for (int k = 0; k < nep; k++) if (ep[k].prev == ep[i].id) has_next = 1;
			if (!has_next && (best < 0 || ep[i].start > ep[best].start)) best = i;
		}
		if (best >= 0) {
			*(long long*)r[0].buffer = ep[best].id;
			*(long long*)r[1].buffer = ep[best].start;
			*(long long*)r[2].buffer = ep[best].price[0] != 0;
			c->row(c->row_priv);
		}
	} else if (!strncmp(q, "UPDATE epex", 11)) {
		long long id = *(long long*)p[1].buffer;
		for (int i = 0; i < nep; i++) if (ep[i].id == id)
			snprintf(ep[i].price, sizeof ep[i].price, "%.*s", (int)*p[0].length, (char*)p[0].buffer);
	} else if (!strncmp(q, "INSERT INTO epex", 16)) {
		long long start = *(long long*)p[1].buffer;
		for (int i = 0; i < nep; i++) if (ep[i].start == start) { c->ret = -1; return; }	/* unique */
		ep[nep].id = nep + 1;
		ep[nep].prev = *p[0].is_null ? 0 : *(long long*)p[0].buffer;
		ep[nep].start = start;
		ep[nep].price[0] = 0;
		c->ret = ++nep;		/* the insert id, as do_mysql_query without a result */
	} else c->ret = -1;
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

/* easyEnergy: a complete day for every date, except: missing (no prices),
 * down (no answer) */
static char missing[16], urls[64][512];
static int down, nurls;
static const char *easy(const char *url) {
	static char buf[64000];
	char date[16];
	const char *s = strstr(url, "start=");
	if (nurls < 64) snprintf(urls[nurls++], sizeof urls[0], "%s", url);
	if (down || !s) return NULL;
	snprintf(date, sizeof(date), "%.10s", s + 6);
	if (!strcmp(date, missing)) return "{\"providedAt\":\"2026-12-16T06:05:07Z\",\"prices\":[]}";
	struct tm tm = { 0 };
	strptime(date, "%Y-%m-%d", &tm);
	tm.tm_isdst = -1;
	time_t day = mktime(&tm), next = pf_midnight(day, 1);
	size_t len = snprintf(buf, sizeof(buf), "{\"providedAt\":\"2026-12-16T06:05:07.3805201Z\",\"prices\":[");
	for (time_t t = day; t < next; t += 900) {
		char fa[24], fb[24];
		time_t u = t + 900;
		struct tm a, b;
		localtime_r(&t, &a); localtime_r(&u, &b);
		strftime(fa, sizeof fa, "%Y-%m-%dT%H:%M:%S", &a);
		strftime(fb, sizeof fb, "%Y-%m-%dT%H:%M:%S", &b);
		len += snprintf(buf + len, sizeof(buf) - len, "%s{\"from\":\"%s.0000000\",\"until\":\"%s.0000000\","
				"\"price\":%.5f,\"unit\":\"kWh\",\"granularity\":\"quarter\"}", t == day ? "" : ",", fa, fb,
				0.1 + (t - day)/900/10000.0);
	}
	snprintf(buf + len, sizeof(buf) - len, "]}");
	return buf;
}

/* the chain: whole, one end without price, its start */
static int chain_whole(time_t *end) {
	int nulls = 0;
	for (int i = 0; i < nep; i++) {
		if (!ep[i].price[0]) nulls++;
		if (i && (ep[i].prev != ep[i - 1].id || ep[i].start != ep[i - 1].start + 900)) return 0;
	}
	*end = nep ? ep[nep - 1].start : 0;
	return nulls == 1 && !ep[nep - 1].price[0];
}

int main(int argc, char *argv[]) {
	time_t now = time(NULL), today, end;
	char date[16];

	verbose_init(argv[0]); verbose = 0;
	setenv("TZ", "Europe/Amsterdam", 1); tzset();
	if (config_load(&data.cfg, argv[1])) { fprintf(stderr, "%s\n", data.cfg.error); return 1; }
	CHECK(data.cfg.pricefetch == 1 && data.cfg.pricefetch_after == 13, "price_fetch: on in the example");
	pthread_mutex_init(&data.sql.mutex, NULL); pthread_cond_init(&data.sql.cond, NULL);
	data.sql.last = &data.sql.first;
	pthread_t fm; pthread_create(&fm, NULL, fake_mysql, NULL);
	pthread_mutex_init(&data.pf_mutex, NULL);
	keep_running = 1;
	fake_curl_answer = easy;
	today = pf_midnight(now, 0);

	// the chain ends 3 days ago (as after a missed day): fetched up to
	// tomorrow (after = 0: tomorrow is always tried)
	data.cfg.pricefetch_after = 0;
	nep = 0;
	ep[0].id = 1; ep[0].prev = 0; ep[0].start = pf_midnight(today, -3); ep[0].price[0] = 0; nep = 1;
	pf_round(&data);
	CHECK(chain_whole(&end) && end == pf_midnight(today, 2), "3 days ago to tomorrow: the chain ends after tomorrow");
	CHECK(nurls == 5 && strstr(urls[0], "type=electricity&granularity=quarter") &&
			!strncmp(urls[0], "https://price-graph.mijn.easyenergy.com/api/prices?start=", 57), "5 days asked, the url");
	pf_date(pf_midnight(today, -3), date, sizeof(date));
	CHECK(strstr(urls[0], date) != NULL, "the first: the day the chain ended in");
	CHECK(!data.fetch[FETCH_PRICES].problem && data.fetch[FETCH_PRICES].until == end && data.fetch[FETCH_PRICES].stored && strstr(data.fetch[FETCH_PRICES].result, "stored, up to date"),
			"no problem, known until after tomorrow");
	printf("      %s\n", data.fetch[FETCH_PRICES].result);
	CHECK(!strcmp(ep[0].price, "0.10000") && !strcmp(ep[1].price, "0.10010"), "the prices without VAT, 5 decimals");

	// again: nothing to fetch
	nurls = 0;
	pf_round(&data);
	CHECK(nurls == 0 && !data.fetch[FETCH_PRICES].problem && strstr(data.fetch[FETCH_PRICES].result, "nothing to fetch"), "again: nothing fetched");

	// tomorrow not there yet (before it is published): no problem
	nep = 0;
	ep[0].id = 1; ep[0].prev = 0; ep[0].start = today; ep[0].price[0] = 0; nep = 1;
	pf_date(pf_midnight(today, 1), missing, sizeof(missing));
	nurls = 0;
	pf_round(&data);
	CHECK(chain_whole(&end) && end == pf_midnight(today, 1) && nurls == 2, "today stored, tomorrow asked");
	CHECK(!data.fetch[FETCH_PRICES].problem && strstr(data.fetch[FETCH_PRICES].result, "not there yet"), "tomorrow not there yet: no problem");
	printf("      %s\n", data.fetch[FETCH_PRICES].result);

	// a day in the past that isn't there: a problem, the chain stops
	nep = 0;
	ep[0].id = 1; ep[0].prev = 0; ep[0].start = pf_midnight(today, -2); ep[0].price[0] = 0; nep = 1;
	pf_date(pf_midnight(today, -1), missing, sizeof(missing));
	pf_round(&data);
	CHECK(chain_whole(&end) && end == pf_midnight(today, -1), "the day before: stored up to the missing day");
	CHECK(data.fetch[FETCH_PRICES].problem && strstr(data.fetch[FETCH_PRICES].result, "not complete"), "a missing day in the past: a problem");
	printf("      %s\n", data.fetch[FETCH_PRICES].result);
	missing[0] = 0;

	// easyEnergy down, then back
	down = 1;
	pf_round(&data);
	CHECK(data.fetch[FETCH_PRICES].problem && strstr(data.fetch[FETCH_PRICES].result, "fetching") && strstr(data.fetch[FETCH_PRICES].result, "failed"), "easyEnergy down: a problem");
	printf("      %s\n", data.fetch[FETCH_PRICES].result);
	down = 0;
	pf_round(&data);
	CHECK(!data.fetch[FETCH_PRICES].problem && chain_whole(&end) && end == pf_midnight(today, 2), "back: everything up to after tomorrow");

	// tomorrow only after 'after' o'clock
	nep = 0;
	ep[0].id = 1; ep[0].prev = 0; ep[0].start = today; ep[0].price[0] = 0; nep = 1;
	data.cfg.pricefetch_after = 24;		/* (never) */
	nurls = 0;
	pf_round(&data);
	CHECK(nurls == 1 && chain_whole(&end) && end == pf_midnight(today, 1), "before 'after': only today");

	// an empty table: starts today
	nep = 0;
	data.cfg.pricefetch_after = 0;
	pf_round(&data);
	CHECK(chain_whole(&end) && ep[0].start == today && ep[0].prev == 0 && end == pf_midnight(today, 2),
			"an empty table: from today on");

	// the database away
	db_down = 1;
	pf_round(&data);
	CHECK(data.fetch[FETCH_PRICES].problem && strstr(data.fetch[FETCH_PRICES].result, "database"), "the database away: a problem");
	db_down = 0;

	// the status page
	data.cfg.no_inverters = 0; data.cfg.no_aircos = 0;
	json_t *j = pricefetch_json(&data);
	CHECK(j && !strcmp(json_string_value(json_object_get(j, "source")), "easyEnergy") &&
			json_integer_value(json_object_get(j, "until")) == pf_midnight(today, 2) &&
			json_is_true(json_object_get(j, "problem")) && json_integer_value(json_object_get(j, "interval")) == 900,
			"status json: price_fetch");
	json_decref(j);

	keep_running = 0;
	printf(fails ? "== itest_pricefetch: %d FAILURES\n" : "== itest_pricefetch: ALL OK\n", fails);
	return fails != 0;
}

/* the solar accounting in domoctopus: a fake mysql thread with netload
 * and solar_account in memory; sa_catch_up() must account every quarter
 * of netload in chunks (the replay), go on from the pool of the last row
 * after new quarters, give what solaracct.c gives directly, and the same
 * again after solar_account is emptied (SOLAR_ACCOUNTING.md) */
#define main new_main
#include "domoctopus.c"
#undef main
#include "fakes.h"
int fails;
#define CHECK(c, m) do { if (c) printf("ok:   %s\n", m); else { printf("FAIL: %s\n", m); fails++; } } while (0)

#define NQ	5500
static struct { long long start; double v[6]; int null[6]; } nl[NQ]; static int n_nl;
static struct { long long start; double v[14]; int pool_null; } sa[NQ]; static int n_sa;
static int queries, inserts, fail_insert_at = -1;

static void answer(mysql_command_t *c) {
	const char *q = c->query;
	MYSQL_BIND *r = c->bind_result, *p = c->bind_param;
	queries++;
	c->ret = 0;
	if (!strncmp(q, "SELECT sa_start, sa_pool_solar, sa_pool_grid FROM solar_account ORDER BY sa_start DESC LIMIT 1", 90)) {
		if (!n_sa) { *r[0].is_null = 1; c->ret = 0; return; }
		*(long long*)r[0].buffer = sa[n_sa - 1].start; *r[0].is_null = 0;
		*(double*)r[1].buffer = sa[n_sa - 1].v[12]; *r[1].is_null = sa[n_sa - 1].pool_null;
		*(double*)r[2].buffer = sa[n_sa - 1].v[13]; *r[2].is_null = sa[n_sa - 1].pool_null;
		c->ret = 1;
	} else if (!strncmp(q, "SELECT netload_start, netload_pv, netload_grid_in, netload_grid_out, "
				"netload_bat_in, netload_bat_out, netload_stored FROM netload WHERE netload_start > ?", 150)) {
		long long from = *(long long*)p[0].buffer;
		int limit = strstr(q, "LIMIT 2000") ? 2000 : -1, n = 0;
		for (int k = 0; k < n_nl && n != limit; k++) {
			if (nl[k].start <= from) continue;
			*(long long*)r[0].buffer = nl[k].start;
			for (int j = 0; j < 6; j++) { *(double*)r[1 + j].buffer = nl[k].v[j]; *r[1 + j].is_null = nl[k].null[j]; }
			c->row(c->row_priv);
			n++;
		}
	} else if (!strncmp(q, "INSERT INTO solar_account", 25)) {
		if (inserts == fail_insert_at) { c->ret = -1; inserts++; return; }
		inserts++;
		sa[n_sa].start = *(long long*)p[0].buffer;
		for (int j = 0; j < 14; j++) sa[n_sa].v[j] = *(double*)p[1 + j].buffer;
		sa[n_sa].pool_null = *p[13].is_null;
		n_sa++;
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

/* a house with solar and a battery, days of quarters from start; the
 * estimate unknown for a while now and then, a gap of a day */
static double st = 4;
static void make_quarters(int from, int to) {
	for (int k = from; k < to; k++) {
		int h = (k % 96)/4;
		double pv = h >= 8 && h < 17 ? 1.1*sin(M_PI*(h - 8)/9.0)*(1 + 0.3*sin(k/211.0)) : 0;
		double load = 0.12 + (h >= 17 && h < 22 ? 0.35 : 0) + 0.05*sin(k/7.0);
		double bin = 0, bout = 0, gin = 0, gout = 0;
		if (h >= 2 && h < 4) { bin = 0.6; gin = load + 0.6; }	/* cheap at night */
		else if (pv > load) {
			bin = fmin(pv - load, 0.8);
			if (st + 0.95*bin > 25) bin = fmax(0, (25 - st)/0.95);
			gout = pv - load - bin;
		} else {
			bout = fmin(load - pv + (h >= 18 && h < 20 ? 1.5 : 0), st);
			gout = fmax(0, bout - (load - pv));
			gin = fmax(0, load - pv - bout);
		}
		st = fmax(0, st + 0.95*bin - bout - 0.003);
		nl[n_nl].start = 1790000000LL + 900LL*k + (k >= 3000 ? 86400 : 0);
		double v[6] = { pv, gin, gout, bin, bout, st };
		for (int j = 0; j < 6; j++) { nl[n_nl].v[j] = v[j]; nl[n_nl].null[j] = 0; }
		if (k % 700 >= 690) nl[n_nl].null[5] = 1;	/* the estimate not fresh */
		n_nl++;
	}
}

/* what solaracct.c gives directly over all of netload */
static int same_as_direct(void) {
	sa_pool_t pool = { 0 };
	int bad = 0;
	if (n_sa != n_nl) return 0;
	for (int k = 0; k < n_nl; k++) {
		sa_quarter_t q = { nl[k].v[0], nl[k].v[1], nl[k].v[2], nl[k].v[3], nl[k].v[4],
			nl[k].null[5] ? NAN : nl[k].v[5] };
		sa_flows_t f;
		sa_step(&pool, &q, &f);
		double w[12] = { f.usage, f.pv_house, f.pv_bat, f.pv_grid, f.grid_house, f.grid_bat, f.bat_house_solar,
			f.bat_house_grid, f.bat_grid_solar, f.bat_grid_grid, f.loss_solar, f.loss_grid };
		if (sa[k].start != nl[k].start) bad++;
		for (int j = 0; j < 12; j++) if (fabs(sa[k].v[j] - w[j]) > 1e-9) bad++;
		if (fabs(sa[k].v[12] - pool.solar) > 1e-9 || fabs(sa[k].v[13] - pool.grid) > 1e-9) bad++;
	}
	return !bad;
}

int main(int argc, char *argv[]) {
	verbose_init(argv[0]); verbose = 0;
	pthread_mutex_init(&data.mutex, NULL);
	pthread_mutex_init(&data.solar_mutex, NULL);
	pthread_mutex_init(&data.sql.mutex, NULL); pthread_cond_init(&data.sql.cond, NULL);
	data.sql.last = &data.sql.first;
	keep_running = 1;
	pthread_t t; pthread_create(&t, NULL, fake_mysql, NULL);

	make_quarters(0, 5000);
	int n1 = sa_catch_up(&data), n2 = sa_catch_up(&data), n3 = sa_catch_up(&data), n4 = sa_catch_up(&data);
	printf("      chunks %d %d %d %d\n", n1, n2, n3, n4);
	CHECK(n1 == SA_CHUNK && n2 == SA_CHUNK && n3 == 1000 && n4 == 0, "the replay in chunks of 2000, then nothing");
	CHECK(n_sa == 5000 && same_as_direct(), "every quarter, as solaracct.c directly (pools carried over the chunks)");
	CHECK(data.sa_last == nl[4999].start && data.sa_done == 5000, "the progress");

	// new quarters: on from the pool of the last row
	make_quarters(5000, 5096);
	CHECK(sa_catch_up(&data) == 96 && same_as_direct(), "a new day, from the stored pool");

	// the sums: the solar is all somewhere
	double pv = 0, house = 0, pv_grid = 0, via = 0, loss = 0, bh = 0;
	for (int k = 0; k < n_sa; k++) { pv += nl[k].v[0]; house += sa[k].v[1]; pv_grid += sa[k].v[3];
		bh += sa[k].v[6]; via += sa[k].v[8]; loss += sa[k].v[10]; }
	double left = sa[n_sa - 1].v[12];
	printf("      solar %.0f kWh: house %.0f, battery to the house %.0f, exported directly %.0f, via the battery %.0f, "
			"loss %.0f, in it %.1f\n", pv, house, bh, pv_grid, via, loss, left);
	CHECK(fabs(house + bh + pv_grid + via + loss + left - pv) < 1e-6, "the solar: used, exported, lost or still in it");
	CHECK(via > 0 && pv_grid > 0, "exported both ways");

	// a failed insert: stops, the next round goes on from there
	make_quarters(5096, 5200);
	fail_insert_at = inserts + 10;
	CHECK(sa_catch_up(&data) == -1 && n_sa == 5096 + 10, "a failed insert stops the chunk");
	CHECK(sa_catch_up(&data) == 94 && same_as_direct(), "the next round: the rest, as directly");

	// emptied: all over again, the same
	n_sa = 0;
	while (sa_catch_up(&data) > 0) ;
	CHECK(same_as_direct(), "DELETE FROM solar_account: the same again");
	printf("      %d queries\n", queries);

	printf("== itest_solaracct: %s\n", fails ? "FAILED" : "ALL OK");
	return fails != 0;
}

/* solar control in domoctopus: prices, energy meter, fuses -> 41255 */
#define main new_main
#include "domoctopus.c"
#undef main
#include "fakes.h"
static int count(const char *s) { int n = 0; for (int i = 0; i < fake_n; i++) if (strstr(fake_log[i], s)) n++; return n; }
int fails;
#define CHECK(c, m) do { if (c) printf("ok:   %s\n", m); else { printf("FAIL: %s\n", m); fails++; } } while (0)

static inverter_t *inv(const char *name) {
	for (int i = 0; i < data.no_inverters; i++) if (!strcmp(data.inverters[i].name, name)) return &data.inverters[i];
	return NULL;
}

static void price(long long buy, long long sell, int valid) {
	time_t t = time(NULL);
	solar_prices.n = 1;
	solar_prices.start[0] = t - t%900;
	solar_prices.buy[0] = buy;
	solar_prices.sell[0] = sell;
	solar_prices.valid[0] = valid;
	solar_prices.fetched = monotonic_s();
	solar_prices.failed = 0;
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

/* the pending write of 41255 of an inverter, -1 if none; clears it */
static double pending(inverter_t *v) {
	double val = -1;
	pthread_mutex_lock(&v->io.mutex);
	for (modbus_cmd_t *c = v->io.first; c; c = c->next)
		if (c->reg->addr == 41255 && !c->read) val = c->v.raw[0]/100.0;
	while (v->io.first) { modbus_cmd_t *c = v->io.first; v->io.first = c->next; free(c); }
	v->io.last = &v->io.first;
	pthread_mutex_unlock(&v->io.mutex);
	return val;
}

static void solar_power(double p15l, double p40, double p15r) {
	inv("sb15left")->total_power = p15l;
	inv("sb40")->total_power = p40;
	inv("sb15right")->total_power = p15r;
}

int main(int argc, char *argv[]) {
	verbose_init(argv[0]); verbose = 0;
	strenum_init(&hvacmode, hvacmode_elts, 6, 58, hvacmode_lookup, 3);
	setvbuf(stdout, NULL, _IONBF, 0);
	if (config_load(&data.cfg, argv[1])) { fprintf(stderr, "%s\n", data.cfg.error); return 1; }
	setup_inverters(&data); data.m = (void*)1; data.device = json_object();
	setup_fuses(&data);
	pthread_mutex_init(&data.mutex, NULL);
	inverter_t *sb40 = inv("sb40"), *l = inv("sb15left"), *r = inv("sb15right");
	// on the grid (else the Sunny Island regulates them), the inverters
	// awake (a sleeping one gets its limit when it is back)
	data.bc_grid_ok = 1;
	for (int i = 0; i < data.no_solar; i++) data.solar[i]->io.connected = 1;

	CHECK(data.cfg.solar_mode == SOLAR_MODE_DRY_RUN && data.no_solar == 3, "dry run, three solar inverters");
	CHECK(sb40->rated_power == 4000 && l->rated_power == 1500, "rated power by model");
	CHECK(fabs(fuse_load(&data.fuse[0]) - 0.64) < 0.01, "fuses start hot (as after 25 A long)");

	// dry run: decides, publishes, writes nothing
	price(25000, 5000, 1); meter(300, 300, 300); solar_power(1000, 3000, 1000);
	fake_n = 0;
	solar_manage(&data);
	CHECK(count("PUB domoctopus/mangrid/solar={\"mode\":\"dry_run\",\"regime\":\"free\"") == 1, "dry run: published, free");
	CHECK(pending(sb40) < 0 && pending(l) < 0, "dry run: no writes");
	CHECK(sb40->solar_limit == 1, "free: 100 %");

	// on: free writes 100 %
	data.cfg.solar_mode = SOLAR_MODE_ON;
	for (int i = 0; i < 3; i++) data.solar[i]->solar_written = -1;
	solar_manage(&data);
	CHECK(pending(sb40) == 100 && pending(l) == 100 && pending(r) == 100, "on, free: 41255 := 100 % on all three");
	solar_manage(&data);
	CHECK(pending(sb40) < 0, "unchanged: not written again within write_interval");
	sb40->solar_written_when -= 20;
	solar_manage(&data);
	CHECK(pending(sb40) == 100 && pending(l) < 0, "after write_interval: written again");

	// no export: exporting 2 kW, the common limit goes down
	price(18000, -300, 1);
	meter(-500, -1000, -500); solar_power(1000, 3000, 1000);
	fake_n = 0;
	sleep(1);	/* the control integrates over the time since the last call */
	meter(-500, -1000, -500);
	solar_manage(&data);
	double lim = pending(sb40);
	printf("      no export: limit %.2f %% (production 5 of 7 kW: %.2f %%)\n", lim, 5000.0/7000*100);
	CHECK(lim > 0 && lim < 5000.0/7000*100, "no export: below the production");
	CHECK(fabs(pending(l) - lim) < 0.011, "no export: one common limit");
	CHECK(count("\"regime\":\"no export\"") == 1, "published at once on a regime change");

	// off: everything 0
	price(-500, -9000, 1);
	meter(300, 300, 300); solar_power(0, 0, 0);
	solar_manage(&data);
	CHECK(pending(sb40) == 0 && pending(l) == 0 && pending(r) == 0, "off: 0 % on all three");
	// 32 A on L2: the hot fuse allows ~29.5 A for 5 min at 0.8: the sb40 shaves
	meter(300, 32*230, 300);
	solar_manage(&data);
	lim = pending(sb40);
	CHECK(lim > 5 && lim < 20 && pending(l) < 0, "off, 32 A on L2: sb40 shaves (%.2f %%), sb15s stay 0");

	// no fresh meter data: 100 %
	data.fuse_heard -= 10;
	data.emeter_heard -= 10;
	solar_manage(&data);
	CHECK(pending(sb40) == 100 && pending(l) == 100, "stale meter: 100 %");

	// no price: 100 %
	price(0, 0, 0); meter(300, 300, 300);
	sb40->solar_written = -1;
	solar_manage(&data);
	CHECK(pending(sb40) == 100, "no price for the quarter: 100 %");
	solar_prices.n = 0;
	solar_prices.fetched = monotonic_s();	/* not refetched: the mysql thread isn't there */
	solar_manage(&data);
	CHECK(sb40->solar_limit == 1, "no row at all: 100 %");

	// the status page
	json_t *st = status_json(&data);
	json_t *fu = json_object_get(st, "fuses"), *sc = json_object_get(st, "solar_control");
	CHECK(json_array_size(fu) == 3 && json_number_value(json_object_get(json_array_get(fu, 0), "rated")) == 25 &&
		json_number_value(json_object_get(json_array_get(fu, 1), "load")) > 0, "status: three fuses");
	CHECK(sc && !strcmp(json_string_value(json_object_get(sc, "regime")), "unknown") &&
		json_object_get(json_object_get(sc, "inverters"), "sb40"), "status: solar control with the inverters");
	json_decref(st);

	// the emeter thread's part: a model trip is caught
	fuse_step(&data.fuse[0], 200, 0.1);
	CHECK(data.fuse[0].tripped == 2, "model tripped (magnetic)");

	printf(fails ? "SOLAR TEST FAILED\n" : "solar test passed\n");
	return fails != 0;
}

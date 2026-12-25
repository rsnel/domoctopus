/* the CAN bus of the si60 cluster: domoctopus/si60/cluster */
#define main new_main
#include "domoctopus.c"
#undef main
#include "fakes.h"
static void msg(const char *topic, const char *payload) {
	struct mosquitto_message m = { .topic = (char*)topic, .payload = (void*)payload, .payloadlen = strlen(payload) };
	on_message(NULL, &data, &m);
}
static int count(const char *s) { int n = 0; for (int i = 0; i < fake_n; i++) if (strstr(fake_log[i], s)) n++; return n; }
static void frame(const char *id, const char *hex) {
	char topic[32], payload[128];
	snprintf(topic, sizeof(topic), "canbus/%s", id);
	snprintf(payload, sizeof(payload), "{\"data\":\"%s\",\"dlc\":8,\"extended\":false,\"rtr\":false}", hex);
	msg(topic, payload);
}
int fails;
#define CHECK(c, m) do { if (c) printf("ok:   %s\n", m); else { printf("FAIL: %s\n", m); fails++; } } while (0)
int main(int argc, char *argv[]) {
	verbose_init(argv[0]); verbose = 0;
	strenum_init(&hvacmode, hvacmode_elts, 6, 58, hvacmode_lookup, 3);
	if (config_load(&data.cfg, argv[1])) { fprintf(stderr, "%s\n", data.cfg.error); return 1; }
	setup_inverters(&data); data.m = (void*)1; data.device = json_object();
	pthread_mutex_init(&data.mutex, NULL);
	shashtbl_init_simple(&data.topics, 5, 1);
	for (size_t i = 0; i < sizeof(topics_list)/sizeof(*topics_list); i++) shashtbl_add_elt(&data.topics, &topics_list[i]);
	add_config_topics(&data);

	inverter_t *si = NULL;
	for (int i = 0; i < data.no_inverters; i++) if (!strcmp(data.inverters[i].name, "si60")) si = &data.inverters[i];
	CHECK(si && si->cluster_topic && !strcmp(si->cluster_topic, "domoctopus/si60/cluster"), "si60 has a cluster topic");
	CHECK(shashtbl_search_elt_bykey(&data.topics, "canbus/010") && shashtbl_search_elt_bykey(&data.topics, "canbus/070"),
		"subscribed to canbus/010 and canbus/070");

	// HA entities on connect
	fake_n = 0;
	topic_t *t = shashtbl_search_elt_bykey(&data.topics, "canbus/010");
	t->init(&data, t->priv);
	CHECK(count("PUB homeassistant/sensor/si60_cluster_power/config=") == 1 &&
		count("PUB homeassistant/sensor/si60_cluster_phase/config=") == 1 &&
		count("PUB homeassistant/binary_sensor/si60_cluster_power_valid/config=") == 1,
		"HA: power, phase, power valid");
	// and the temperatures of the slaves, transformer and inverter
	CHECK(count("PUB homeassistant/sensor/si60_slave1_transformer_temp/config=") == 1 &&
		count("PUB homeassistant/sensor/si60_slave2_inverter_temp/config=") == 1, "HA: the temperatures of the slaves");
	CHECK(count("\"expire_after\": 180") + count("\"expire_after\":180") == 3 + 2*CLUSTER_SLAVES,
		"HA: expire_after 180");

	// only 0x070: nothing yet
	fake_n = 0;
	frame("070", "000000001400C503");
	CHECK(count("PUB domoctopus/si60/cluster=") == 0, "only a power reference: nothing published");

	// on the grid, 1930 W
	frame("010", "0303D731425E000A");
	CHECK(count("PUB domoctopus/si60/cluster={\"state\": \"active\", \"phase\": \"on the grid\", "
		"\"energy_saving\": false, \"power\": 1930, \"power_valid\": true, "
		"\"frequency_setpoint\": 49.840, \"voltage_setpoint\": 241.30}") == 1, "published: on the grid, 1930 W");

	// 100 Hz of the same: not published again
	for (int i = 0; i < 300; i++) { frame("010", i & 1 ? "0303D831425E000A" : "0313D731425E000A"); frame("070", "000000001400C503"); }
	CHECK(count("PUB domoctopus/si60/cluster=") == 1, "same state (frequency moving): not published again");

	// a change within the second waits, then goes out
	frame("070", "0000000014006A02");
	CHECK(count("PUB domoctopus/si60/cluster=") == 1, "new power within a second: not yet");
	si->cluster_published -= 1;
	frame("070", "0000000014006A02");
	CHECK(count("\"power\": 1236, \"power_valid\": true") == 1, "a second later: power 1236 published");

	// energy saving: power not valid
	si->cluster_published -= 1;
	frame("010", "0303D731425E0F0A");
	CHECK(count("\"energy_saving\": true, \"power\": 1236, \"power_valid\": false") == 1, "energy saving: power not valid");

	// once a minute even without change
	int before = count("PUB domoctopus/si60/cluster=");
	si->cluster_published -= 60;
	frame("010", "0303D731425E0F0A");
	CHECK(count("PUB domoctopus/si60/cluster=") == before + 1, "republished after a minute");

	// bad frames
	fake_n = 0;
	frame("010", "0303D7");
	CHECK(count("PUB domoctopus/si60/cluster=") == 0, "short frame ignored");
	msg("canbus/010", "{\"data\":\"zz\",\"dlc\":1}");
	msg("canbus/010", "{\"dlc\":8}");
	CHECK(count("PUB domoctopus/si60/cluster=") == 0, "not hex, no data: ignored");
	msg("canbus/070", "{\"data\":\"0000000014006A02\",\"dlc\":8,\"extended\":true,\"rtr\":false}");
	CHECK(count("PUB domoctopus/si60/cluster=") == 0, "extended id ignored");

	printf(fails ? "CLUSTER TEST FAILED\n" : "cluster test passed\n");
	return fails != 0;
}

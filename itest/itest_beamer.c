/* itest_beamer: the beamer thread against a simulated Hitachi PJ-TX100 on
 * a pseudo terminal: it checks every packet (header, CRC), answers as the
 * manual says, and has a lamp that warms up and cools down */
#define main new_main
#include "domoctopus.c"
#undef main
#include <pty.h>
#include "fakes.h"
static void msg(const char *topic, const char *payload) {
	struct mosquitto_message m = { .topic = (char*)topic, .payload = (void*)payload, .payloadlen = strlen(payload) };
	on_message(NULL, &data, &m);
}
static int count(const char *s) { int n = 0, k = fake_n; for (int i = 0; i < k; i++) if (strstr(fake_log[i], s)) n++; return n; }
int fails;
#define CHECK(c, m) do { if (c) printf("ok:   %s\n", m); else { printf("FAIL: %s\n", m); fails++; } } while (0)

/* the simulated projector */
static struct {
	int master;
	int power;		/* 0 standby, 1 on, 2 cooling down */
	double until;		/* warming up (power 1) or cooling down (power 2) until */
	int values[0x10000];	/* by type (t0 | t1 << 8): the setting */
	int set[0x10000];
	int packets, bad_crc, bad_header, nak_next, mute;	/* mute: no mains, no answer */
	int sets_on, sets_off, gets, incs, decs, execs, test_output;
	double booted;		/* the mains went on: test output once */
} pj;

static double now_d(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec/1e9; }

static int key(int t0, int t1) { return t0 | t1 << 8; }

static void reply(const uint8_t *b, int n) { if (write(pj.master, b, n) != n) perror("pty write"); }

static void answer_packet(const uint8_t *p) {
	uint8_t data6[6], ack = 0x06;
	memcpy(data6, p + 7, 6);
	uint16_t crc = bm_crc(data6);
	pj.packets++;
	if (p[5] != crc >> 8 || p[6] != (crc & 0xff)) { pj.bad_crc++; reply((uint8_t[]){ 0x15 }, 1); return; }
	if (pj.nak_next) { pj.nak_next--; reply((uint8_t[]){ 0x15 }, 1); return; }
	int action = p[7], k = key(p[9], p[10]), code = p[11] | p[12] << 8;
	double now = now_d();
	if (pj.power == 1 && pj.until > now && k != key(0x00, 0x60)) {	/* warming up: not accepted */
		reply((uint8_t[]){ 0x1C, 0x00, 0x00 }, 3);
		return;
	}
	if (k == key(0x00, 0x60)) {	/* power */
		if (action == BM_GET) { reply((uint8_t[]){ 0x1D, pj.power, 0 }, 3); pj.gets++; return; }
		if (action == BM_SET && code == 1 && pj.power == 0) { pj.power = 1; pj.until = now + 2; pj.sets_on++; reply(&ack, 1); return; }
		if (action == BM_SET && code == 0 && pj.power == 1) { pj.power = 2; pj.until = now + 3; pj.sets_off++; reply(&ack, 1); return; }
		reply((uint8_t[]){ 0x1C, 0x00, 0x00 }, 3);
		return;
	}
	/* in standby only the error and the times */
	int standby_ok = k == key(0x20, 0x60) || k == key(0x90, 0x10) || k == key(0xA0, 0x10);
	if (pj.power != 1 && !standby_ok) { reply((uint8_t[]){ 0x1C, 0x00, 0x00 }, 3); return; }
	switch (action) {
	case BM_GET: {
		pj.gets++;
		int v = k == key(0x90, 0x10) ? 1234 : k == key(0xA0, 0x10) ? 321 : pj.values[k];
		reply((uint8_t[]){ 0x1D, v & 0xff, (v >> 8) & 0xff }, 3);
		return;
	}
	case BM_SET: pj.values[k] = code; pj.set[k]++; break;
	case BM_INC: pj.incs++; if (pj.values[k] < 10) pj.values[k]++; break;	/* range -10..10 */
	case BM_DEC: pj.decs++; if (pj.values[k] > -10) pj.values[k]--; break;
	case BM_EXEC:
		pj.execs++;
		if (k == key(0x00, 0x70)) pj.values[key(0x03, 0x20)] = 0;	/* BRIGHT Reset */
		break;
	}
	reply(&ack, 1);
}

static void *projector(void *priv) {
	uint8_t buf[256];
	int n = 0;
	(void)priv;
	for (;;) {
		struct pollfd pf = { .fd = pj.master, .events = POLLIN };
		double now = now_d();
		if (pj.power == 1 && pj.until && now > pj.until) pj.until = 0;
		if (pj.power == 2 && now > pj.until) pj.power = 0;
		if (pj.booted && now > pj.booted && !pj.mute) {	/* the test output at power on */
			reply((const uint8_t*)"\r\nTEST 0123\r\n", 13);
			pj.test_output++;
			pj.booted = 0;
		}
		if (poll(&pf, 1, 50) <= 0) continue;
		ssize_t r = read(pj.master, buf + n, sizeof(buf) - n);
		if (r <= 0) { if (r < 0 && errno == EIO) usleep(50000); continue; }
		n += r;
		if (pj.mute) { n = 0; continue; }	/* no mains: nobody listens */
		while (n >= BM_PACKET) {
			if (buf[0] != 0xBE || buf[1] != 0xEF || buf[2] != 0x03 || buf[3] != 0x06 || buf[4] != 0x00) {
				pj.bad_header++;
				memmove(buf, buf + 1, --n);
				continue;
			}
			answer_packet(buf);
			memmove(buf, buf + BM_PACKET, n -= BM_PACKET);
		}
	}
	return NULL;
}

/* the mains of the simulation follow the relay domoctopus sets */
static void *mains(void *priv) {
	(void)priv;
	int was = 0;
	for (;;) {
		relay_t *r = &data.cfg.beamer_relay;
		int on = r->sent && r->sent == r->active;
		if (on && !was) { pj.booted = now_d() + 0.5; pj.mute = 0; }
		if (!on && was) { pj.mute = 1; pj.power = 0; }
		was = on;
		usleep(20000);
	}
	return NULL;
}

static int wait_for(const char *s, double timeout) {
	double end = now_d() + timeout;
	while (now_d() < end) {
		pthread_mutex_lock(&bmr.mutex);
		int found = bmr.published && strstr(bmr.published, s);
		pthread_mutex_unlock(&bmr.mutex);
		if (found) return 1;
		usleep(50000);
	}
	return 0;
}

int main(int argc, char *argv[]) {
	char slave[64];
	verbose_init(argv[0]); verbose = 0;
	strenum_init(&hvacmode, hvacmode_elts, 6, 58, hvacmode_lookup, 3);
	if (config_load(&data.cfg, argv[1])) { fprintf(stderr, "%s\n", data.cfg.error); return 1; }
	data.cfg.dayplan_mode = PLAN_MODE_OFF;
	setup_inverters(&data); data.m = (void*)1; data.device = json_object();
	pthread_mutex_init(&data.mutex, NULL);
	shashtbl_init_simple(&data.topics, 5, 1);
	for (size_t i = 0; i < sizeof(topics_list)/sizeof(*topics_list); i++) shashtbl_add_elt(&data.topics, &topics_list[i]);

	CHECK(data.cfg.beamer && data.cfg.beamer_has_relay && data.cfg.beamer_relay.channel == 6, "the beamer configured, relay channel 6");
	int sfd;
	if (openpty(&pj.master, &sfd, slave, NULL, NULL)) { perror("openpty"); return 1; }
	close(sfd);	/* domoctopus opens it by name */
	data.cfg.beamer_device = slave;
	data.cfg.beamer_rtscts = 0;	/* a pty has no CTS */
	data.cfg.beamer_settle = 1;
	data.cfg.beamer_warm_up = 10;
	data.cfg.beamer_cool_down = 10;
	data.cfg.beamer_poll = 1;
	data.cfg.beamer_poll_all = 2;
	pj.mute = 1;
	add_config_topics(&data);
	topic_t *t = shashtbl_search_elt_bykey(&data.topics, "domoctopus/beamer/+/set");
	CHECK(t != NULL, "subscribed to domoctopus/beamer/+/set");

	// Home Assistant: the device with every control
	fake_n = 0;
	if (t) t->init(&data, t->priv);
	int selects = 0, values = 0, buttons = 0, sensors = 0;
	for (int k = 0; k < bm_ncontrols; k++) switch (bm_controls[k].kind) {
	case BM_SELECT: selects++; break;
	case BM_VALUE: values++; break;
	case BM_BUTTON: buttons++; break;
	case BM_SENSOR: sensors++; break;
	}
	CHECK(count("PUB homeassistant/switch/domoctopus_beamer_power/config=") == 1 &&
		count("PUB homeassistant/sensor/domoctopus_beamer_state/config=") == 1 &&
		count("PUB homeassistant/select/domoctopus_beamer_") == selects &&
		count("PUB homeassistant/number/domoctopus_beamer_") == values &&
		count("PUB homeassistant/button/domoctopus_beamer_") == buttons &&
		count("PUB homeassistant/sensor/domoctopus_beamer_") == sensors + 1 &&
		count("\"identifiers\":[\"domoctopus_beamer\"]") == 2 + selects + values + buttons + sensors,
		"HA: the power switch, the state, a select, number, button or sensor for every control, one device");
	CHECK(selects >= 19 && values >= 25 && buttons >= 20, "HA: 19+ selects, 25+ numbers, 20+ buttons");
	CHECK(count("homeassistant/select/domoctopus_beamer_input/config={") == 1 &&
		count("\"options\":[\"COMPUTER\",\"VIDEO\",\"S-VIDEO\",\"DVI\",\"COMPONENT\"]") == 1, "HA: the input select with its options");

	pthread_t th[3];
	pthread_create(&th[0], NULL, projector, NULL);
	pthread_create(&th[1], NULL, mains, NULL);
	pthread_create(&th[2], NULL, beamer_thread, &data);

	// the mains unknown, no answer
	CHECK(wait_for("\"state\":\"not answering (mains unknown)\"", 5), "start: the mains unknown, no answer");

	// on: the mains, settle, Power on, warming up, on
	fake_n = 0;
	msg("domoctopus/beamer/power/set", "ON");
	CHECK(wait_for("\"state\":\"warming up\"", 5), "on: warming up");
	CHECK(count("/in/r6=ON") == 1, "on: the mains on (relay 6)");
	CHECK(wait_for("\"state\":\"on\"", 8), "on: on");
	CHECK(pj.sets_on == 1 && pj.bad_crc == 0 && pj.bad_header == 0 && pj.test_output == 1,
		"on: Power on once, every CRC right, the test output ignored");
	CHECK(wait_for("\"input\":\"COMPUTER\"", 15) && wait_for("\"brightness\":0", 1) && wait_for("\"lamp_time\":1234", 1) &&
		wait_for("\"error\":\"normal\"", 1), "on: every setting read (input, brightness, lamp time, error)");

	// a select, a value stepped, its limit, a reset button
	pj.incs = pj.decs = 0;
	msg("domoctopus/beamer/input/set", "S-VIDEO");
	CHECK(wait_for("\"input\":\"S-VIDEO\"", 4) && pj.values[key(0x00, 0x20)] == 2, "input S-VIDEO");
	msg("domoctopus/beamer/brightness/set", "3");
	CHECK(wait_for("\"brightness\":3", 4) && pj.incs == 3 && !pj.decs, "brightness 3: three times Increment");
	msg("domoctopus/beamer/brightness/set", "-25");
	CHECK(wait_for("\"brightness\":-10", 6) && pj.decs == 14, "brightness -25: down to its limit -10, then it stops");
	msg("domoctopus/beamer/brightness_reset/set", "PRESS");
	CHECK(wait_for("\"brightness\":0", 6) && pj.execs == 1, "the reset button: BRIGHT Reset");
	msg("domoctopus/beamer/mode/set", "CUSTOM");
	msg("domoctopus/beamer/input/set", "HDMI");
	usleep(300000);
	CHECK(!pj.set[key(0xBA, 0x30)] && pj.values[key(0x00, 0x20)] == 2, "CUSTOM (only reported) and HDMI (not this model): refused");

	// not understood: sent again; a raw command
	pj.nak_next = 1;
	fake_n = 0;
	msg("domoctopus/beamer/raw/set", "02 00 60 00 00");
	usleep(800000);
	CHECK(count("PUB domoctopus/beamer/raw/result={\"command\":\"02 00 60 00 00\",\"reply\":\"data\",\"value\":1}") == 1,
		"raw: Power Get after a 15h: data 1");
	msg("domoctopus/beamer/my_memory_save_2/set", "PRESS");
	usleep(500000);
	CHECK(pj.set[key(0x15, 0x20)] == 1 && pj.values[key(0x15, 0x20)] == 1, "My memory save 2: Set 15 20 01 00");

	// off: Power off, cooling down, then the mains off
	fake_n = 0;
	msg("domoctopus/beamer/power/set", "OFF");
	CHECK(wait_for("\"state\":\"cooling down\"", 4), "off: cooling down");
	CHECK(!count("/in/r6=OFF"), "off: the mains stay on while it cools down");
	CHECK(wait_for("\"state\":\"no mains\"", 8) && count("/in/r6=OFF") == 1 && pj.sets_off == 1, "off: cooled down, then the mains off");
	CHECK(wait_for("\"input\":null", 2) && wait_for("\"power\":null", 1), "no mains: nothing known");

	// on while it can't answer: a problem, the mains stay as they are
	pj.mute = 2;	/* stays mute after the mains go on */
	fake_n = 0;
	msg("domoctopus/beamer/power/set", "ON");
	usleep(300000);
	pthread_mutex_lock(&bmr.mutex);
	pj.mute = 1;
	pthread_mutex_unlock(&bmr.mutex);
	CHECK(wait_for("not answering 1", 25) || wait_for("not answering", 1), "on, no answer: a problem");
	fake_n = 0;
	msg("domoctopus/beamer/power/set", "OFF");
	CHECK(wait_for("the mains stay on", 6) && !count("/in/r6=OFF"), "off, no answer: the mains stay on (it may be lit)");

	CHECK(pj.bad_crc == 0 && pj.bad_header == 0, "every packet with a right header and CRC");
	printf("      %d packets, %d gets, %d not understood (retried)\n", pj.packets, pj.gets, (int)bmr.naks);
	printf(fails ? "%d FAILURES\n" : "ALL OK\n", fails);
	keep_running = 0;
	return fails != 0;
}

/* itest_p1: the P1 thread against a simulated smart meter on a pty: a
 * telegram whose end ("!" + checksum) is lost must cost only that telegram,
 * not the next one too ("double entry?") */
#define main new_main
#include "domoctopus.c"
#undef main
#include <pty.h>
#include "fakes.h"
static int count(const char *s) { int n = 0, k = fake_n; for (int i = 0; i < k; i++) if (strstr(fake_log[i], s)) n++; return n; }
int fails;
static char failed[2048];
#define CHECK(c, m) do { if (c) printf("ok:   %s\n", m); else { printf("FAIL: %s\n", m); fails++; \
	snprintf(failed + strlen(failed), sizeof(failed) - strlen(failed), " [%s]", m); } } while (0)

static int master;

static uint16_t crc16(const char *p, size_t n) {
	uint16_t c = 0;
	while (n--) { c ^= (uint8_t)*p++; for (int i = 0; i < 8; i++) c = c & 1 ? (c >> 1) ^ 0xA001 : c >> 1; }
	return c;
}

static void line(const char *s) {
	if (write(master, s, strlen(s)) != (ssize_t)strlen(s)) perror("pty write");
	usleep(2000);
}

/* a telegram; the DST flag X makes it "not parsed completely": published on
 * MQTT, but not stored (there is no database here) */
static void telegram(int with_end, int good_crc) {
	static const char *body[] = {
		"/ISK5\\2M550T-1012\r\n", "\r\n",
		"1-3:0.2.8(50)\r\n", "0-0:1.0.0(241221173003X)\r\n",
		"0-0:96.1.1(4530303000000000000000000000000000)\r\n",
		"1-0:1.8.1(001000.000*kWh)\r\n", "1-0:1.8.2(002000.000*kWh)\r\n",
		"1-0:2.8.1(000300.000*kWh)\r\n", "1-0:2.8.2(000400.000*kWh)\r\n",
		"0-0:96.14.0(0002)\r\n", "1-0:1.7.0(00.500*kW)\r\n", "1-0:2.7.0(00.000*kW)\r\n",
		"0-0:96.7.21(00005)\r\n", "0-0:96.7.9(00002)\r\n",
		"1-0:31.7.0(002*A)\r\n", "1-0:32.7.0(230.0*V)\r\n",
		"1-0:21.7.0(00.500*kW)\r\n", "1-0:22.7.0(00.000*kW)\r\n",
		"0-1:96.1.0(4730303000000000000000000000000000)\r\n",
		"0-1:24.2.1(241221173000X)(01000.000*m3)\r\n",
	};
	char all[4096] = "", end[16];
	for (size_t i = 0; i < sizeof(body)/sizeof(*body); i++) { strcat(all, body[i]); line(body[i]); }
	strcat(all, "!");
	snprintf(end, sizeof(end), "!%04X\r\n", crc16(all, strlen(all)) ^ (good_crc ? 0 : 0x1111));
	if (with_end) line(end);
}

static int published(void) { return count("PUB home/meterkast/P1HA="); }

static int wait_published(int n) {
	for (int i = 0; i < 200 && published() < n; i++) usleep(10000);
	return published();
}

int main(int argc, char *argv[]) {
	char slave[64];
	verbose_init(argv[0]); verbose = 0;
	strenum_init(&hvacmode, hvacmode_elts, 6, 58, hvacmode_lookup, 3);
	if (config_load(&data.cfg, argv[1])) { fprintf(stderr, "%s\n", data.cfg.error); return 1; }
	data.m = (void*)1; data.device = json_object();
	pthread_mutex_init(&data.mutex, NULL);
	data.sql.down = 1;

	int sfd;
	if (openpty(&master, &sfd, slave, NULL, NULL)) { perror("openpty"); return 1; }
	data.cfg.serial_p1 = slave;
	pthread_t t;
	pthread_create(&t, NULL, p1_thread, &data);
	usleep(300000);	/* the thread opens the port */
	close(sfd);

	telegram(1, 1);
	CHECK(wait_published(1) == 1, "a good telegram published");

	telegram(0, 1);	/* its end lost */
	telegram(1, 1);
	CHECK(wait_published(2) == 2, "after a telegram without end, the next one is published");

	line("!1234\r\n");	/* an end without a start */
	telegram(1, 1);
	CHECK(wait_published(3) == 3, "an end without a start ignored, the next one published");

	telegram(1, 0);	/* wrong checksum */
	usleep(100000);
	CHECK(published() == 3, "a telegram with a wrong checksum not published");
	telegram(1, 1);
	CHECK(wait_published(4) == 4, "after a wrong checksum, the next one published");

	telegram(1, 1);
	telegram(1, 1);
	CHECK(wait_published(6) == 6, "telegrams in a row published");

	// the threads still running write to stderr: not after the result
	fflush(stderr);
	if (!freopen("/dev/null", "w", stderr)) return 1;
	if (fails) printf("== itest_p1: %d failures:%s\n", fails, failed);
	else printf("== itest_p1: 0 failures, ALL OK\n");
	fflush(stdout);
	_exit(fails != 0);
}

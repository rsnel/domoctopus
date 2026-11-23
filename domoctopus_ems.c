#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <stdint.h>
#include <fcntl.h>
#include <time.h>
#include <mosquitto.h>
#include <math.h>
#include <ev.h>

#include "verbose.h"

#define NEFIT_PORT "/dev/ttyS0"

#define mosquitto_call(a,...) do { \
	int mosquitto_ret; \
	switch (mosquitto_ret = mosquitto_##a(__VA_ARGS__)) { \
		case MOSQ_ERR_SUCCESS: \
			break; \
		case MOSQ_ERR_ERRNO: \
			FATAL("mosquitto_" #a ": %s", strerror(errno)); \
		default: \
			FATAL("mosquitto_" #a ": %s", mosquitto_strerror(mosquitto_ret)); \
	} \
} while (0)

uint8_t nefit_ems_crc(unsigned char *buf, int len) {
	uint8_t i, crc = 0;
	uint8_t d;
	for (i = 0; i < len; i++) {
		d = 0;
		if (crc & 0x80) {
			crc ^= 12;
			d = 1;
		}
		crc = (crc << 1)&0xfe;
		crc |= d;
		crc ^= buf[i];
	}
	return crc;
}

int open_serial_port(const char *name) {
	int fd;
	struct termios termios;
	if ((fd = open(name, O_RDWR|O_NOCTTY|O_EXCL)) == -1)
                FATAL("opening %s: %s", name, strerror(errno));


        if (tcgetattr(fd, &termios) == -1)
                FATAL("tcgetattr: %s", strerror(errno));

        cfmakeraw(&termios);

	//termios.c_cflag &= ~(PARENB|CSTOPB|CSIZE|HUPCL);
        //termios.c_cflag |= CS8|CREAD|CLOCAL;

        //termios.c_iflag &= ~(CRTSCTS|IXON|IXOFF|ICRNL);
        //termios.c_iflag &= ~IGNBRK;
	termios.c_iflag |= INPCK|ECHOKE|PARMRK;

//	termios.c_lflag &= ~(ECHO|ECHOE|ECHONL|ICANON|IEXTEN|ISIG|NOFLSH|TOSTOP);
 //       termios.c_lflag &= ~(INLCR|ICRNL);

  //      termios.c_oflag &= ~(ONLCR);

        if (cfsetspeed(&termios, B9600) == -1)
                FATAL("cfsetospeed: %s", strerror(errno));

        if (tcsetattr(fd, TCSAFLUSH, &termios) == -1)
                FATAL("tcsetattr: %s", strerror(errno));

	return fd;
}

void on_message(struct mosquitto *m, void *arg, const struct mosquitto_message *msg) {
	VERBOSE("got message in topic %s", msg->topic);
}

void on_log(struct mosquitto *m, void *arg, int level, const char *string) {
	VERBOSE("mosquitto_log: %s", string);
}

typedef enum nefit_packet_state_e {
	NEFIT_PACKET_STATE_UNSYNCED,
	NEFIT_PACKET_STATE_UNSYNCED_ESCAPE,
	NEFIT_PACKET_STATE_BREAK,
	NEFIT_PACKET_STATE_SYNCED,
	NEFIT_PACKET_STATE_SYNCED_ESCAPE
} nefit_packet_state_t;

int main(int argc, char *argv[]) {
	struct ev_loop *loop = EV_DEFAULT;
	struct ev_io mosquitto_read, mosquitto_write, nefit_read;
	struct ev_timer mosquitto_misc;
	int socket, nefit;
	struct timespec start;

	unsigned char nefit_packet[256];
	ssize_t nefit_packet_len = 0;
	nefit_packet_state_t nefit_packet_state = NEFIT_PACKET_STATE_UNSYNCED;

	nefit = open_serial_port(NEFIT_PORT);

	struct mosquitto *m;
	verbose_init(argv[0]);

	void nefit_read_cb(EV_P_ ev_io *io, int revents) {
		unsigned char buf[256];
		ssize_t res;

		res = read(nefit, buf, sizeof(buf));
		if (res == -1) FATAL("reading from %s: %s", NEFIT_PORT, strerror(errno));

		//printf("bytes:");
		for (ssize_t i = 0; i < res; i++) {
			switch (nefit_packet_state) {
				case NEFIT_PACKET_STATE_UNSYNCED:
					// wat for BREAK
					if (buf[i] == 0xff)
						nefit_packet_state = NEFIT_PACKET_STATE_UNSYNCED_ESCAPE;
					break;
				case NEFIT_PACKET_STATE_UNSYNCED_ESCAPE:
					if (buf[i] == 0xff)
						nefit_packet_state = NEFIT_PACKET_STATE_UNSYNCED;
					else if (buf[i] == 0x00)
						nefit_packet_state = NEFIT_PACKET_STATE_BREAK;
					else {
						WARNING("impossible byte following 0xff in data from nefit");
						nefit_packet_state = NEFIT_PACKET_STATE_UNSYNCED;
					}
					break;
				case NEFIT_PACKET_STATE_BREAK:
					if (buf[i] == 0x00) {
						struct timespec now, diff;
						clock_gettime(CLOCK_MONOTONIC_RAW, &now);
						diff.tv_sec = now.tv_sec - start.tv_sec;
						diff.tv_nsec = now.tv_nsec - start.tv_nsec;
						if (diff.tv_nsec < 0) {
							diff.tv_nsec += 1000000000;
							diff.tv_sec -= 1;
						}
						//printf("%d ", (int)round(9600*((double)diff.tv_sec+ (double)diff.tv_nsec/1000000000.)));
						if (nefit_packet_len > 1) {
							if (nefit_ems_crc(nefit_packet, nefit_packet_len-1) != nefit_packet[nefit_packet_len-1]) {

						//	WARNING("CRC error");
							printf("CRC error");
							for (ssize_t j = 0; j < nefit_packet_len - 1; j++) {
								printf(" %02x", nefit_packet[j]);
							}
							printf("\n");
							}
							else if (nefit_packet_len >= 3) { printf("packet:");
							for (ssize_t j = 0; j < nefit_packet_len - 1; j++) {
								printf(" %02x", nefit_packet[j]);
							}
							printf("\n");
							/*if (nefit_packet[2] == 0x18) {
								printf("pressure is %f hPa\n", nefit_packet[21]/10.);
							}*/
							//printf("found nefit packet of length %ld\n", nefit_packet_len);

							}
						} else if (nefit_packet_len == 1) {
							if (nefit_packet[0] == 0x8b) {
								//printf("polling %02x\n", nefit_packet[0]);
							//else
								printf("polling %02x (ATTN!)\n", nefit_packet[0]);
								char data[] = { 0x01, 0x02, 0x03, 0x04, 0x05 };
								//char data[] = { 0x0b, 0x17, 0x91, 0x02, 0x20 };
								if (write(nefit, &data, 5) == 5) {
									printf("hello\n");
									tcsendbreak(nefit, 1);
								}

							} else if (nefit_packet[0] == 0x0b) printf("polling %02x\n", nefit_packet[0]);
						}
						nefit_packet_state = NEFIT_PACKET_STATE_SYNCED;
					} else {
						WARNING("framing error in data from nefit");
						nefit_packet_state = NEFIT_PACKET_STATE_UNSYNCED;
					}
					nefit_packet_len = 0;
					break;
				case NEFIT_PACKET_STATE_SYNCED:
					if (buf[i] == 0xff) {
						nefit_packet_state = NEFIT_PACKET_STATE_SYNCED_ESCAPE;
					} else {
						if (nefit_packet_len == sizeof(nefit_packet) -1) FATAL("nefit packet too large");
						nefit_packet[nefit_packet_len++] = buf[i];
					}
					break;
				case NEFIT_PACKET_STATE_SYNCED_ESCAPE:
					if (buf[i] == 0xff) {
						if (nefit_packet_len == sizeof(nefit_packet) -1) FATAL("nefit packet too large");
                                                nefit_packet[nefit_packet_len++] = buf[i];
						nefit_packet_state = NEFIT_PACKET_STATE_SYNCED;
					} else if (buf[i] == 0x00) {
						nefit_packet_state = NEFIT_PACKET_STATE_BREAK;
					} else {
						WARNING("impossible byte following 0xff in data from nefit");
						nefit_packet_state = NEFIT_PACKET_STATE_UNSYNCED;
					}
					break;
				default:
					FATAL("unimplemented");
			}
		}
	}

	void mosquitto_read_cb(EV_P_ ev_io *io, int revents) {
		//VERBOSE("mosquitto_read called");
		mosquitto_call(loop_read, m, 1);
		if (mosquitto_want_write(m)) ev_io_start(loop, &mosquitto_write);
	}
	void mosquitto_write_cb(EV_P_ ev_io *io, int revents) {
		//VERBOSE("mosquitto_write called");
		mosquitto_call(loop_write, m, 1);
		if (!mosquitto_want_write(m)) ev_io_stop(loop, io);
	}
	void mosquitto_misc_cb(EV_P_ ev_timer *t, int revents) {
		//VERBOSE("mosquitto_misc called");
		mosquitto_call(loop_misc, m);
		if (mosquitto_want_write(m)) ev_io_start(loop, &mosquitto_write);
	}

	mosquitto_call(lib_init);

	if (!(m = mosquitto_new(NULL, true, NULL)))
		FATAL("mosquitto_new: %s", strerror(errno));

	mosquitto_log_callback_set(m, on_log);
	mosquitto_message_callback_set(m, on_message);

	mosquitto_call(connect, m, "localhost", 1883, 300);

	mosquitto_call(subscribe, m, NULL, "home/salon/ledstrip/switch", 1);
	socket = mosquitto_socket(m);

	ev_io_init(&mosquitto_read, mosquitto_read_cb, socket, EV_READ);
	ev_io_init(&mosquitto_write, mosquitto_write_cb, socket, EV_WRITE);
	ev_io_init(&nefit_read, nefit_read_cb, nefit, EV_READ);
	ev_timer_init(&mosquitto_misc, mosquitto_misc_cb, 1, 1);

	ev_io_start(loop, &mosquitto_read);
	ev_io_start(loop, &nefit_read);
	ev_timer_start(loop, &mosquitto_misc);

	clock_gettime(CLOCK_MONOTONIC_RAW, &start);
	ev_run(loop, 0);

	exit(0);
}

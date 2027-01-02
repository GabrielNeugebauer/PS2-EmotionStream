/* The PS2 client's network code, built for the PC. Pairs, streams for a few
   seconds with artificial packet loss, writes the received video to a file
   and prints one line of statistics as key=value pairs.
   usage: testclient ip key-hex seconds loss-percent out.m2v [kbps fps hold-buttons-hex] */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "session.h"

static double s_loss;
static int s_armed; /* loss only starts once streaming */
static unsigned s_dropped, s_audio_bytes;

uint32_t plat_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

uint32_t plat_ticks(void)
{
	return plat_ms() * 1000 * TICKS_PER_US;
}

void plat_random(uint8_t *out, int len)
{
	if (getrandom(out, len, 0) != len)
		abort();
}

void plat_audio(const uint8_t *pcm, uint32_t len)
{
	(void)pcm;
	s_audio_bytes += len;
}

void plat_ready(void)
{
}

uint32_t plat_looked(void)
{
	return plat_ms();
}

void plat_look(void)
{
}

/* linked with -Wl,--wrap=recvfrom */
ssize_t __real_recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *a, socklen_t *l);
ssize_t __wrap_recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *a, socklen_t *l)
{
	ssize_t r = __real_recvfrom(fd, buf, n, flags, a, l);
	if (r > 0 && s_armed && drand48() * 100 < s_loss) {
		s_dropped++;
		((char *)buf)[0] = 0; /* session.c ignores it, as if it never came */
	}
	return r;
}

int main(int argc, char **argv)
{
	static struct session s;
	static uint8_t mem[RX_SLOTS * RX_SLOT_BYTES] __attribute__((aligned(64)));
	struct stream_config cfg = {640, 448, 8000, 60, 0, 1, 0, PM_START_FIT};
	struct pm_challenge ch;
	struct pm_pad pad[2];
	uint8_t key[16];
	uint32_t ip, start, input = 0, frames = 0, keys = 0, prev = 0, first = 0, gaps = 0, worst = 0, last = 0, rumble = 0;
	int i, r, sock;
	unsigned buttons = 0;
	FILE *out;

	if (argc < 6)
		return 2;
	ip = inet_addr(argv[1]);
	for (i = 0; i < 16; i++)
		sscanf(argv[2] + i * 2, "%2hhx", &key[i]);
	s_loss = atof(argv[4]);
	out = fopen(argv[5], "wb");
	if (argc > 7) {
		cfg.kbps = atoi(argv[6]);
		cfg.fps = atoi(argv[7]);
	}
	if (argc > 8)
		buttons = strtoul(argv[8], NULL, 16);
	if (getenv("SIZE"))
		sscanf(getenv("SIZE"), "%hux%hu", &cfg.width, &cfg.height);
	if (getenv("FLAGS"))
		cfg.flags = atoi(getenv("FLAGS"));
	srand48(1);

	sock = session_socket();
	r = session_hello(sock, ip, key, &ch, NULL, NULL);
	if (r == SESSION_NOT_PAIRED) {
		printf("pin=%06u\n", session_pin(key));
		fflush(stdout);
		r = session_pair(sock, ip, key, "test client", NULL, NULL);
		if (r != SESSION_OK) {
			printf("pair_failed=%d\n", r);
			return 1;
		}
		r = session_hello(sock, ip, key, &ch, NULL, NULL);
	}
	if (r != SESSION_OK) {
		printf("hello_failed=%d\n", r);
		return 1;
	}
	r = session_start(&s, sock, ip, key, &ch, &cfg, mem, NULL, NULL);
	if (r != SESSION_OK) {
		printf("start_failed=%d\n", r);
		return 1;
	}
	s_armed = 1;
	start = plat_ms();
	while (plat_ms() - start < atof(argv[3]) * 1000 && !s.ended) {
		struct rx_slot *slot;

		session_pump(&s, 5);
		while ((slot = rx_take(&s.rx))) {
			uint32_t now = plat_ms();
			if (frames && slot->frame != prev + 1) {
				gaps++;
				if (!slot->key) {
					printf("BROKEN: frame %u after %u without a keyframe\n", slot->frame, prev);
					return 1;
				}
			}
			if (last && now - last > worst)
				worst = now - last;
			last = now;
			if (!first)
				first = now;
			prev = slot->frame;
			keys += slot->key;
			frames++;
			fwrite(slot->data, 1, slot->size, out);
			rx_release(slot);
		}
		if (plat_ms() - input >= 16) {
			input = plat_ms();
			memset(pad, 0, sizeof(pad));
			pad[0].flags = buttons ? PM_PAD_CONNECTED | PM_PAD_ANALOG : 0;
			pad[0].buttons = buttons;
			pad[0].lx = 255;
			pad[0].ly = pad[0].rx = pad[0].ry = 128;
			pad[0].l2 = 77;
			session_input(&s, pad, 1234);
			rumble |= s.rumble[0] | s.rumble[1] << 8;
		}
	}
	session_report(&s, "test report");
	session_stop(&s);
	fclose(out);
	printf("frames=%u keys=%u gaps=%u lost=%u packets=%u dropped=%u nacks=%u audio=%u worst_gap_ms=%u fps=%u kbps=%u rumble=%x aspect=%u got=%x status=%u rtt_ms=%u\n",
	       frames, keys, gaps, s.rx.lost, s.packets, s_dropped, s.nack_seq, s_audio_bytes, worst,
	       last > first ? (frames - 1) * 1000 / (last - first) : 0,
	       (unsigned)(s.bytes * 8 / (plat_ms() - start)), rumble, s.aspect,
	       s.status.buttons[0], s.status.flags, s.rtt_ms);
	return 0;
}

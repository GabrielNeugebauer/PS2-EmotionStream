#include "save.h"

#include <fcntl.h>
#include <libmc.h>
#include <loadfile.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DIR "PS2MOON" /* the project's first name; changing it would lose pairings */

static int s_ok, s_port;

static int card_present(int port)
{
	int type = 0, free_kb = 0, format = 0, result = 0;

	/* The first call after a card change reports the change as an error. */
	mcGetInfo(port, 0, &type, &free_kb, &format);
	mcSync(0, NULL, &result);
	mcGetInfo(port, 0, &type, &free_kb, &format);
	mcSync(0, NULL, &result);
	return type == sceMcTypePS2 && format;
}

int save_init(void)
{
	/* rom0:SIO2MAN is already there, see pad.c */
	if (SifLoadModule("rom0:MCMAN", 0, NULL) < 0 || SifLoadModule("rom0:MCSERV", 0, NULL) < 0)
		return -1;
	if (mcInit(MC_TYPE_MC) < 0)
		return -1;
	s_ok = 1;
	return 0;
}

static void defaults(struct config *c)
{
	memset(c, 0, sizeof(*c));
	c->slow = 1;
	c->audio = 1;
	c->fit.w = c->fit.h = 100;
	c->dhcp = 1;
	c->ip = 10 << 0 | 0 << 8 | 0 << 16 | 20u << 24; /* 10.0.0.20 */
	c->netmask = 0x00ffffff;                        /* 255.255.255.0 */
}

static const struct {
	const char *name;
	int offset, min, max;
} s_ints[] = {
#define G(name, field, min, max) {name, __builtin_offsetof(struct config, field), min, max}
#define F(field, min, max) G(#field, field, min, max)
	F(screen, 0, 2), F(size, 0, 6), F(slow, 0, 1), G("rate", kbps, 0, 20000),
	F(best_fast, 0, 6), F(best_slow, 0, 6), F(audio, 0, 1), F(dpad_keys, 0, 1), F(dhcp, 0, 1),
	G("tv43", fit.tv43, 0, 1), G("fill", fit.fill, 0, 1),
	G("size_x", fit.w, FIT_MIN, 100), G("size_y", fit.h, FIT_MIN, 100),
	G("shift_x", fit.x, -FIT_SHIFT, FIT_SHIFT), G("shift_y", fit.y, -FIT_SHIFT, FIT_SHIFT),
#undef F
#undef G
};
#define NINTS (int)(sizeof(s_ints) / sizeof(s_ints[0]))

static void parse(struct config *c, char *text)
{
	char *line, *save = NULL, *value;
	int i;

	for (line = strtok_r(text, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
		unsigned a, b, d, e;
		u32 ip = 0;

		value = strchr(line, '=');
		if (!value)
			continue;
		*value++ = 0;
		if (sscanf(value, "%u.%u.%u.%u", &a, &b, &d, &e) == 4)
			ip = (a & 255) | (b & 255) << 8 | (d & 255) << 16 | (e & 255) << 24;
		if (!strcmp(line, "host"))
			c->host = ip;
		else if (!strcmp(line, "ip") && ip)
			c->ip = ip;
		else if (!strcmp(line, "netmask") && ip)
			c->netmask = ip;
		else if (!strcmp(line, "key") && strlen(value) == 32) {
			for (i = 0; i < 16; i++) {
				char hex[3] = {value[i * 2], value[i * 2 + 1], 0};
				c->key[i] = strtoul(hex, NULL, 16);
			}
			c->have_key = 1;
		}
		for (i = 0; i < NINTS; i++) {
			int v = atoi(value);
			if (!strcmp(line, s_ints[i].name) && v >= s_ints[i].min && v <= s_ints[i].max)
				*(int *)((u8 *)c + s_ints[i].offset) = v;
		}
	}
}

void save_load(struct config *c)
{
	char path[40], text[1024];
	int fd, n, i;

	defaults(c);
	for (i = 0; s_ok && i < 2; i++) {
		if (!card_present(i))
			continue;
		s_port = i;
		snprintf(path, sizeof(path), "mc%d:/" DIR "/config.txt", i);
		fd = open(path, O_RDONLY);
		if (fd < 0)
			continue;
		n = read(fd, text, sizeof(text) - 1);
		close(fd);
		if (n > 0) {
			text[n] = 0;
			parse(c, text);
			return;
		}
	}
}

int save_store(const struct config *c)
{
	char path[40], text[1024];
	int fd, i, n, result;
	const u8 *h = (const u8 *)&c->host, *a = (const u8 *)&c->ip, *m = (const u8 *)&c->netmask;

	if (!s_ok || !card_present(s_port))
		return -1;
	n = snprintf(text, sizeof(text), "host=%d.%d.%d.%d\nip=%d.%d.%d.%d\nnetmask=%d.%d.%d.%d\n",
		     h[0], h[1], h[2], h[3], a[0], a[1], a[2], a[3], m[0], m[1], m[2], m[3]);
	for (i = 0; i < NINTS; i++)
		n += snprintf(text + n, sizeof(text) - n, "%s=%d\n", s_ints[i].name,
			      *(const int *)((const u8 *)c + s_ints[i].offset));
	if (c->have_key) {
		n += snprintf(text + n, sizeof(text) - n, "key=");
		for (i = 0; i < 16; i++)
			n += snprintf(text + n, sizeof(text) - n, "%02x", c->key[i]);
		n += snprintf(text + n, sizeof(text) - n, "\n");
	}

	mcMkDir(s_port, 0, "/" DIR); /* fails harmlessly if it exists */
	mcSync(0, NULL, &result);
	snprintf(path, sizeof(path), "mc%d:/" DIR "/config.txt", s_port);
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return -1;
	i = write(fd, text, n);
	close(fd);
	return i == n ? 0 : -1;
}

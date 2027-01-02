/* Settings, on a memory card as mc0:/PS2MOON/config.txt. */
#ifndef PM_SAVE_H
#define PM_SAVE_H

#include <tamtypes.h>

#include "video.h"

struct config {
	u8 key[16]; /* identifies this console to hosts */
	int have_key;
	u32 host; /* last host, network byte order */
	int screen;    /* enum video_mode, or 0 until it is known what the TV can show */
	int size;      /* 0: automatic, otherwise 1 + index into main.c's list */
	int slow;      /* half the refresh rate */
	int kbps;      /* 0: automatic */
	int best_fast, best_slow; /* sizes the speed test found, numbered like `size`; 0 if it has not run */
	int audio;
	struct video_fit fit;
	int dpad_keys; /* the D-pad works as arrow keys */
	int dhcp;
	u32 ip, netmask;
};

int save_init(void);
void save_load(struct config *c);
int save_store(const struct config *c); /* returns 0 on success */

#endif

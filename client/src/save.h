/* Settings, on a memory card as mc0:/PS2MOON/config.txt. */
#ifndef PM_SAVE_H
#define PM_SAVE_H

#include <tamtypes.h>

#include "video.h"

struct config {
	u8 key[16]; /* identifies this console to hosts */
	int have_key;
	u32 host; /* last host, network byte order */
	int width;  /* 0: 640, 1: 512, 2: 320, 3: 704 */
	int height; /* 0: 448, 1: 224, 2: 480 */
	int fps;
	int kbps;
	int audio;
	struct video_fit fit;
	int dhcp;
	u32 ip, netmask;
};

int save_init(void);
void save_load(struct config *c);
int save_store(const struct config *c); /* returns 0 on success */

#endif

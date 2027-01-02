/* Both controller ports. */
#ifndef PM_PAD_H
#define PM_PAD_H

#include <libpad.h>
#include <tamtypes.h>

#include "proto.h"

int pad_init(void);

/* Read both controllers. Call once per vertical blank. */
void pad_read(struct pm_pad out[2]);

/* Whether there may be something new to read; costs next to nothing. */
int pad_changed(void);

/* Which reading of the controller pad_read() got: another number for each. */
u32 pad_reading(int port);
void pad_rumble(int port, u8 small, u8 large);

/* For menus: buttons newly pressed on either controller since the last call,
   with auto-repeat, and the left stick doubling as the D-pad. */
u32 pad_pressed(void);

/* The same for a reading that was already taken. */
u32 pad_edges(const struct pm_pad p[2]);

/* "Cross L1" and so on. Returns out. */
char *pad_names(char *out, int size, u16 buttons);

#endif

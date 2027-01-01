/* Brings up the Ethernet adapter and TCP/IP. */
#ifndef PM_NET_H
#define PM_NET_H

#include <stdint.h>
#include <tamtypes.h>

#include "save.h"

/* Load the drivers. Returns 0 if there is a network adapter. */
int net_init(const struct config *c);

/* Apply DHCP or static settings; also after they were changed. */
void net_configure(const struct config *c);

int net_link_up(void);
u32 net_address(void); /* 0 until there is one */
void net_mac(u8 mac[6]);

/* From now on everything that arrives at `sock` is taken out of it at once.
   The packets of a socket occupy the buffers of the network driver until they
   are read. There are only 64 to spare, 50 ms of video, and once they are gone
   the driver waits for one in an endless loop that lets no other thread of this
   program run: the console freezes. So nothing may ever be left unread, not
   even while a menu is open or the memory card is being written. */
int net_listen(int sock);

/* The next packet, or waits up to `wait_ms` for one. Returns its length, or -1.
   `data` is good until the next call. Packets that nobody takes are dropped once
   there are too many. */
int net_receive(const u8 **data, uint32_t *ip, uint16_t *port, int wait_ms);

/* Takes an Ethernet frame if it is for the socket. Returns whether it was. */
int net_frame(const u8 *frame, u32 size);

/* Forgets everything that has arrived so far. */
void net_flush(void);

#endif

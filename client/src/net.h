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

/* Takes an Ethernet frame if it is for the socket. Returns whether it was. Called by
   the thread of the driver (see vendor/netman) before lwIP gets to see the frame: it
   saves a good part of the work for each of the 2000 packets a second. */
int net_frame(const u8 *frame, u32 size);

/* While a picture is being decoded, the next one is of no use. But receiving it
   takes time from the decoder, and its instructions and data out of the caches. So
   during a stream the driver only gets to run while the decoder (priority 0x60) has
   nothing to do, or takes a break. The driver has room for 64 packets; 45 Mbps, as
   fast as the PC sends, fill that in 16 ms. Other threads are not affected. */
void net_hold(int hold);
#define NET_BREAK_US 5000 /* never decode for longer without one */
void net_break(void);

/* What receiving has cost since the beginning. The driver's own work, before it
   passes on a packet, is not in there. */
struct net_times {
	u32 cycles, packets;
};
void net_times(struct net_times *t);

/* Forgets everything that has arrived so far. */
void net_flush(void);

#endif

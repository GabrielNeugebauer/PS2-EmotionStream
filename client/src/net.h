/* Brings up the Ethernet adapter and TCP/IP. */
#ifndef PM_NET_H
#define PM_NET_H

#include <tamtypes.h>

#include "save.h"

/* Load the drivers. Returns 0 if there is a network adapter. */
int net_init(const struct config *c);

/* Apply DHCP or static settings; also after they were changed. */
void net_configure(const struct config *c);

int net_link_up(void);
u32 net_address(void); /* 0 until there is one */
void net_mac(u8 mac[6]);

#endif

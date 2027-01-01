#include "net.h"

#include <kernel.h>
#include <loadfile.h>
#include <netman.h>
#include <ps2ip.h>
#include <stdio.h>
#include <string.h>

#define IRX(name)                          \
	extern unsigned char name##_irx[]; \
	extern unsigned int size_##name##_irx
IRX(ps2dev9);
IRX(netman);
IRX(smap);

static int s_up;

static int load(void *irx, unsigned int size)
{
	int ret = 0;
	int id = SifExecModuleBuffer(irx, size, 0, NULL, &ret);

	/* 1 is "do not stay resident": the module found no hardware. */
	return id < 0 || (ret & 3) == 1 ? -1 : 0;
}

int net_init(const struct config *c)
{
	struct ip4_addr ip, mask, gw;

	if (load(ps2dev9_irx, size_ps2dev9_irx) < 0 || load(netman_irx, size_netman_irx) < 0 ||
	    load(smap_irx, size_smap_irx) < 0)
		return -1;
	if (NetManInit() < 0)
		return -1;
	ip4_addr_set_zero(&ip);
	ip4_addr_set_zero(&mask);
	ip4_addr_set_zero(&gw);
	if (ps2ipInit(&ip, &mask, &gw) < 0)
		return -1;
	s_up = 1;
	net_configure(c);
	return 0;
}

void net_configure(const struct config *c)
{
	t_ip_info info;

	if (!s_up || ps2ip_getconfig("sm0", &info) < 0)
		return;
	info.dhcp_enabled = c->dhcp;
	if (!c->dhcp) {
		info.ipaddr.s_addr = c->ip;
		info.netmask.s_addr = c->netmask;
		info.gw.s_addr = 0; /* only the local network is ever used */
	}
	ps2ip_setconfig(&info);
}

int net_link_up(void)
{
	return s_up && NetManIoctl(NETMAN_NETIF_IOCTL_GET_LINK_STATUS, NULL, 0, NULL, 0) == NETMAN_NETIF_ETH_LINK_STATE_UP;
}

u32 net_address(void)
{
	t_ip_info info;

	if (!s_up || ps2ip_getconfig("sm0", &info) < 0)
		return 0;
	if (info.dhcp_enabled && info.dhcp_status != DHCP_STATE_BOUND)
		return 0;
	return info.ipaddr.s_addr;
}

void net_mac(u8 mac[6])
{
	t_ip_info info;

	memset(mac, 0, 6);
	if (s_up && ps2ip_getconfig("sm0", &info) >= 0)
		memcpy(mac, info.hw_addr, 6);
}

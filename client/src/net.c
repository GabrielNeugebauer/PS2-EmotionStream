#include "net.h"

#include <kernel.h>
#include <delaythread.h>
#include <loadfile.h>
#include <netman.h>
#include <ps2ip.h>
#include <stdio.h>
#include <string.h>
#include <timer.h>
#include <timer_alarm.h>

#include "session.h"

#define IRX(name)                          \
	extern unsigned char name##_irx[]; \
	extern unsigned int size_##name##_irx
IRX(ps2dev9);
IRX(netman);
IRX(smap);

/* Ahead of the driver's receiving thread (0x59), see net_listen(). */
#define PRIO_LISTEN 0x58
#define QUEUE 256 /* packets */

extern void *_gp;

static int s_up;
static int s_sock;
static struct {
	u32 ip;
	u16 port, len;
	u8 data[PM_MAX_PACKET] __attribute__((aligned(16)));
} s_queue[QUEUE];
static volatile u32 s_head, s_tail;
static int s_arrived; /* a semaphore: look at the queue again */
static u8 s_stack[8192] __attribute__((aligned(16)));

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

	/* Zero until there is a lease. The state of DHCP says less: the address stays
	   valid while the lease is being renewed. */
	if (!s_up || ps2ip_getconfig("sm0", &info) < 0)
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

static void listen_thread(void *arg)
{
	static u8 excess[PM_MAX_PACKET] __attribute__((aligned(16)));

	(void)arg;
	for (;;) {
		u32 i = s_head % QUEUE;
		int full = s_head - s_tail >= QUEUE;
		struct sockaddr_in from;
		socklen_t fromlen = sizeof(from);
		int n = recvfrom(s_sock, full ? excess : s_queue[i].data, PM_MAX_PACKET, 0, (struct sockaddr *)&from, &fromlen);

		if (n < 0)
			DelayThread(1000); /* not in a tight loop, whatever it is */
		if (n <= 0 || full)
			continue;
		s_queue[i].ip = from.sin_addr.s_addr;
		s_queue[i].port = from.sin_port;
		s_queue[i].len = n;
		s_head++;
		SignalSema(s_arrived);
	}
}

int net_listen(int sock)
{
	ee_sema_t sema;
	ee_thread_t th;
	int id;

	s_sock = sock;
	memset(&sema, 0, sizeof(sema));
	sema.max_count = 1;
	s_arrived = CreateSema(&sema);
	memset(&th, 0, sizeof(th));
	th.func = listen_thread;
	th.stack = s_stack;
	th.stack_size = sizeof(s_stack);
	th.gp_reg = &_gp;
	th.initial_priority = PRIO_LISTEN;
	id = CreateThread(&th);
	return s_arrived >= 0 && id >= 0 && StartThread(id, NULL) >= 0 ? 0 : -1;
}

static u64 wake_up(s32 id, u64 scheduled, u64 actual, void *arg, void *pc)
{
	(void)id, (void)scheduled, (void)actual, (void)arg, (void)pc;
	iSignalSema(s_arrived);
	ExitHandler();
	return 0;
}

int net_receive(void *buf, int size, uint32_t *ip, uint16_t *port, int wait_ms)
{
	u32 i, start = plat_ms();
	int n;

	while (s_tail == s_head) {
		int left = wait_ms - (int)(plat_ms() - start), alarm;

		if (wait_ms <= 0 || left <= 0)
			return -1;
		alarm = SetTimerAlarm(TimerUSec2BusClock(0, left * 1000), wake_up, NULL);
		if (alarm < 0) { /* never wait without a way out */
			DelayThread(1000);
			continue;
		}
		WaitSema(s_arrived); /* or a leftover signal, so look again */
		ReleaseTimerAlarm(alarm);
	}
	i = s_tail % QUEUE;
	n = s_queue[i].len < size ? s_queue[i].len : size;
	memcpy(buf, s_queue[i].data, n);
	*ip = s_queue[i].ip;
	*port = s_queue[i].port;
	s_tail++;
	return n;
}

void net_flush(void)
{
	s_tail = s_head;
}

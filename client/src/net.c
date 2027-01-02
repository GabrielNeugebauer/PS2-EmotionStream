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
#define PRIO_DRIVER 0x59
/* Behind the decoder while it is streaming, see net_hold(). */
#define PRIO_HELD 0x61
#define PRIO_LAST 0x62
#define QUEUE 256 /* packets */
#define BATCH 8   /* as many may wait for the end of a picture */
#define UDP_DATA (14 + 20 + 8) /* where it starts in an Ethernet frame */

#define barrier() __asm__ __volatile__("" ::: "memory")

extern void *_gp;

static int s_up;
static int s_sock;
static struct {
	u32 ip;
	u16 port, len;
	volatile u32 ready;
	u8 data[PM_MAX_PACKET] __attribute__((aligned(16)));
} s_queue[QUEUE];
static volatile u32 s_head, s_tail;
static int s_held;             /* the packet at s_tail is being read */
static volatile int s_waiting; /* for s_arrived */
static int s_arrived;          /* a semaphore: look at the queue again */
static u16 s_port;             /* of our socket, in network order */
static u8 s_stack[8192] __attribute__((aligned(16)));
static int s_driver;           /* the thread of the driver that passes on what arrives */
static int s_pause, s_resume;  /* semaphores, see net_break() */
static u8 s_last_stack[2048] __attribute__((aligned(16)));
static struct net_times s_times;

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

/* Whether the reader should look at this now. A picture is of no use before its
   last fragment, so the ones before that do not need to interrupt the decoder.
   What comes out of order is a repetition that something may be waiting for. */
static int urgent(const u8 *data, u32 len)
{
	static u32 frame, frag;
	const struct pm_video *v = (const void *)data;
	int in_order;

	if (len < sizeof(*v) || v->h.type != PM_VIDEO)
		return 1;
	in_order = v->frame == frame ? v->frag > frag : (s32)(v->frame - frame) > 0;
	frame = v->frame;
	frag = v->frag;
	return !in_order || v->frag + 1 >= v->nfrags;
}

/* Lets the reader see to something, if it is waiting. */
static void look(void)
{
	if (s_waiting) {
		s_waiting = 0;
		SignalSema(s_arrived);
	}
}

/* Called by both threads that receive, and one may interrupt the other. */
static void push(const u8 *data, u32 len, u32 ip, u16 port)
{
	int enabled = DIntr(), full = s_head - s_tail >= QUEUE;
	u32 i = s_head % QUEUE;

	if (!full)
		s_head++;
	if (enabled)
		EIntr();
	if (full)
		return;
	copy_packet(s_queue[i].data, data, len);
	s_queue[i].ip = ip;
	s_queue[i].port = port;
	s_queue[i].len = len;
	barrier();
	s_queue[i].ready = 1;
	barrier();
	if (urgent(s_queue[i].data, len) || s_head - s_tail >= BATCH)
		look();
}

int net_frame(const u8 *e, u32 size)
{
	u32 len, ip, start;
	u16 port;

	if (!s_driver)
		s_driver = GetThreadId();
	/* IPv4 without options, not a part of something larger, UDP, for us */
	if (!s_port || size < UDP_DATA || e[12] != 8 || e[13] != 0 || e[14] != 0x45 ||
	    (e[20] & 0x3f) || e[21] || e[23] != 17 || memcmp(e + 36, &s_port, 2))
		return 0;
	len = (e[38] << 8 | e[39]) - 8;
	if (!len || len > PM_MAX_PACKET || len > size - UDP_DATA)
		return 0;
	memcpy(&ip, e + 26, 4);
	memcpy(&port, e + 34, 2);
	start = cpu_ticks();
	switch (session_direct(e + UDP_DATA, len, ip, port)) {
	case SESSION_NOT_DIRECT:
		push(e + UDP_DATA, len, ip, port);
		break;
	case SESSION_INCOMPLETE:
		look();
		break;
	}
	s_times.cycles += cpu_ticks() - start;
	s_times.packets++;
	return 1;
}

void net_hold(int hold)
{
	if (s_driver)
		ChangeThreadPriority(s_driver, hold ? PRIO_HELD : PRIO_DRIVER);
}

/* Runs when nothing else wants to, which is how net_break() knows. */
static void last_thread(void *arg)
{
	(void)arg;
	for (;;) {
		WaitSema(s_pause);
		SignalSema(s_resume);
	}
}

void net_break(void)
{
	if (!s_driver)
		return;
	SignalSema(s_pause);
	WaitSema(s_resume);
}

void net_times(struct net_times *t)
{
	*t = s_times;
}

/* The driver's thread passes each packet to lwIP here. What belongs to the
   stream is taken out before that: it saves a good part of the work, and two
   changes of thread, for each of the 1500 packets a second. */
static err_t (*s_lwip_input)(struct pbuf *p, struct netif *interface);

static err_t input(struct pbuf *p, struct netif *interface)
{
	if (p->len != p->tot_len || !net_frame(p->payload, p->len))
		return s_lwip_input(p, interface);
	pbuf_free(p);
	return 0; /* ERR_OK */
}

/* For whatever lwIP gets nevertheless, such as fragmented packets. */
static void listen_thread(void *arg)
{
	static u8 data[PM_MAX_PACKET] __attribute__((aligned(16)));

	(void)arg;
	for (;;) {
		struct sockaddr_in from;
		socklen_t fromlen = sizeof(from);
		int n = recvfrom(s_sock, data, sizeof(data), 0, (struct sockaddr *)&from, &fromlen);

		if (n < 0)
			DelayThread(1000); /* not in a tight loop, whatever it is */
		if (n > 0)
			push(data, n, from.sin_addr.s_addr, from.sin_port);
	}
}

int net_listen(int sock)
{
	ee_sema_t sema;
	ee_thread_t th;
	struct sockaddr_in a;
	socklen_t len = sizeof(a);
	int id;

	s_sock = sock;
	memset(&sema, 0, sizeof(sema));
	sema.max_count = 1;
	s_arrived = CreateSema(&sema);
	s_pause = CreateSema(&sema);
	s_resume = CreateSema(&sema);
	memset(&th, 0, sizeof(th));
	th.func = last_thread;
	th.stack = s_last_stack;
	th.stack_size = sizeof(s_last_stack);
	th.gp_reg = &_gp;
	th.initial_priority = PRIO_LAST;
	id = CreateThread(&th);
	if (s_pause < 0 || s_resume < 0 || id < 0 || StartThread(id, NULL) < 0)
		return -1;
	memset(&th, 0, sizeof(th));
	th.func = listen_thread;
	th.stack = s_stack;
	th.stack_size = sizeof(s_stack);
	th.gp_reg = &_gp;
	th.initial_priority = PRIO_LISTEN;
	id = CreateThread(&th);
	if (s_arrived < 0 || id < 0 || StartThread(id, NULL) < 0)
		return -1;

	/* Choose the port now, to recognise our packets. */
	memset(&a, 0, sizeof(a));
	a.sin_len = sizeof(a);
	a.sin_family = AF_INET;
	if (bind(sock, (struct sockaddr *)&a, sizeof(a)) >= 0 && getsockname(sock, (struct sockaddr *)&a, &len) >= 0)
		s_port = a.sin_port;
	if (netif_default) {
		s_lwip_input = netif_default->input;
		barrier();
		netif_default->input = input;
	}
	return 0;
}

static u64 wake_up(s32 id, u64 scheduled, u64 actual, void *arg, void *pc)
{
	(void)id, (void)scheduled, (void)actual, (void)arg, (void)pc;
	iSignalSema(s_arrived);
	ExitHandler();
	return 0;
}

static void release(void)
{
	s_queue[s_tail % QUEUE].ready = 0;
	barrier();
	s_tail++;
}

int net_receive(const u8 **data, uint32_t *ip, uint16_t *port, int wait_ms)
{
	u32 i, start;

	if (s_held)
		release();
	s_held = 0;
	i = s_tail % QUEUE;
	if (!s_queue[i].ready && wait_ms <= 0)
		return -1;
	start = plat_ms();
	while (!s_queue[i].ready) {
		int left = wait_ms - (int)(plat_ms() - start), alarm;

		if (left <= 0)
			return -1;
		alarm = SetTimerAlarm(TimerUSec2BusClock(0, left * 1000), wake_up, NULL);
		if (alarm < 0) { /* never wait without a way out */
			DelayThread(1000);
			continue;
		}
		s_waiting = 1;
		barrier();
		if (!s_queue[i].ready)
			WaitSema(s_arrived);
		s_waiting = 0;
		ReleaseTimerAlarm(alarm);
		if (!s_queue[i].ready) /* time is up, or look() */
			return -1;
	}
	barrier();
	*data = s_queue[i].data;
	*ip = s_queue[i].ip;
	*port = s_queue[i].port;
	s_held = 1;
	return s_queue[i].len;
}

void net_flush(void)
{
	s_held = 0;
	while (s_queue[s_tail % QUEUE].ready)
		release();
}

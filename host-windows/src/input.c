/* Turns the PS2's controllers into Xbox 360 controllers, or into a mouse while
   "mouse mode" is on. The behaviour matches host/emotionstream/gamepad.py. All
   functions are called with the stream's lock held, except for the callback. */
#include "host.h"

#include <math.h>
#include <stdio.h>
#include <xinput.h>

#include "ViGEmClient.h"
#include "arrows.h"

enum { SELECT, L3, R3, START, UP, RIGHT, DOWN, LEFT, L2, R2, L1, R1, TRIANGLE, CIRCLE, CROSS, SQUARE }; /* libpad's order */
#define BIT(b) (1u << (b))
#define DEADZONE 14 /* worn DualShock 2 sticks rarely rest at exactly 128 */
#define MOUSE_HOLD 1.0 /* seconds to hold Start */
#define REPEAT_FIRST 0.4 /* of arrow keys, like a keyboard */
#define REPEAT_NEXT 0.035
#define OWN_KEY 0x50533245 /* marks the keys that this program presses */

static const struct {
	int ps2;
	USHORT xbox;
} s_map[] = {
	{CROSS, XUSB_GAMEPAD_A}, {CIRCLE, XUSB_GAMEPAD_B}, {SQUARE, XUSB_GAMEPAD_X}, {TRIANGLE, XUSB_GAMEPAD_Y},
	{L1, XUSB_GAMEPAD_LEFT_SHOULDER}, {R1, XUSB_GAMEPAD_RIGHT_SHOULDER}, {SELECT, XUSB_GAMEPAD_BACK},
	{START, XUSB_GAMEPAD_START}, {L3, XUSB_GAMEPAD_LEFT_THUMB}, {R3, XUSB_GAMEPAD_RIGHT_THUMB},
	{UP, XUSB_GAMEPAD_DPAD_UP}, {DOWN, XUSB_GAMEPAD_DPAD_DOWN}, {LEFT, XUSB_GAMEPAD_DPAD_LEFT},
	{RIGHT, XUSB_GAMEPAD_DPAD_RIGHT},
};

volatile uint8_t input_tag;

static PVIGEM_CLIENT s_bus;
static int s_connected, s_failed;
static struct {
	PVIGEM_TARGET target;
	XUSB_REPORT sent;
	volatile uint8_t small, large;
	int present, mouse;
	double start_since; /* 0: not held, -1: already handled */
} s_port[2];
static unsigned s_mouse_buttons;
static volatile LONG s_dpad; /* what Windows was told last: XUSB_GAMEPAD_DPAD_* of both */
static volatile LONG s_pointing; /* the same with the left sticks */
static volatile LONG s_blocked; /* arrow keys of other programs */
static unsigned s_arrows[2], s_arrows_down; /* D-pads that work as arrow keys */
static double s_arrows_repeat;
static HANDLE s_watch, s_watch_stop;
static float s_rest[3];

const char *button_names(char *out, int size, unsigned buttons)
{
	static const char *const names[16] = {"Select", "L3", "R3", "Start", "Up", "Right", "Down", "Left",
					      "L2", "R2", "L1", "R1", "Triangle", "Circle", "Cross", "Square"};
	int i, n = 0;

	out[0] = 0;
	for (i = 0; i < 16 && n < size; i++)
		if (buttons >> i & 1)
			n += snprintf(out + n, size - n, "%s%s", n ? " " : "", names[i]);
	return out;
}

int input_driver(void)
{
	PVIGEM_CLIENT bus;
	VIGEM_ERROR e;

	if (s_connected)
		return 1;
	bus = vigem_alloc();
	e = bus ? vigem_connect(bus) : VIGEM_ERROR_BUS_NOT_FOUND;
	if (VIGEM_SUCCESS(e))
		vigem_disconnect(bus);
	if (bus)
		vigem_free(bus);
	return VIGEM_SUCCESS(e);
}

static VOID CALLBACK on_rumble(PVIGEM_CLIENT client, PVIGEM_TARGET target, UCHAR large, UCHAR small_motor, UCHAR led)
{
	int i;

	(void)client, (void)led;
	for (i = 0; i < 2; i++)
		if (s_port[i].target == target) {
			s_port[i].large = large;
			s_port[i].small = small_motor > 32;
		}
}

static void connect_bus(void)
{
	VIGEM_ERROR e;

	s_bus = vigem_alloc();
	e = s_bus ? vigem_connect(s_bus) : VIGEM_ERROR_BUS_NOT_FOUND;
	s_connected = VIGEM_SUCCESS(e);
	if (s_connected)
		return;
	if (s_bus)
		vigem_free(s_bus);
	s_bus = NULL;
	if (e == VIGEM_ERROR_BUS_NOT_FOUND)
		log_line("Controllers will not work in games: the ViGEmBus driver is not installed. "
			 "Mouse mode works (hold Start on the PS2 controller for a second).");
	else
		log_line("Controllers will not work in games: ViGEmBus error %08x", (unsigned)e);
}

/* Other programs, such as Steam, can turn controllers into arrow keys or into another
   controller. A game that takes both sees every press of the D-pad twice, and that
   looks like a fault of this program. So look for that, only at the four arrow keys and
   only while the D-pad is in use, and block such keys from then on. */
static struct arrows s_filter; /* only for watch_thread() and block_keys(), which is called from there */

static LRESULT CALLBACK block_keys(int code, WPARAM wp, LPARAM lp)
{
	const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)lp;
	int key = k->vkCode == VK_UP ? 0 : k->vkCode == VK_DOWN ? 1 : k->vkCode == VK_LEFT ? 2 : k->vkCode == VK_RIGHT ? 3 : -1;

	if (code == HC_ACTION && key >= 0 && k->dwExtraInfo != OWN_KEY) {
		int block;

		arrows_pointing(&s_filter, (unsigned)s_pointing, now());
		block = arrows_block(&s_filter, key, !(k->flags & LLKHF_UP), !!(k->flags & LLKHF_INJECTED), now());
		if (block == 2 && InterlockedIncrement(&s_blocked) == 1)
			log_line("Another program on this PC, probably Steam, also turns the D-pad into arrow keys. They are blocked "
				 "while streaming. For arrow keys instead of the controller's D-pad, press Select+L1+R1+Circle.");
		if (block)
			return 1;
	}
	return CallNextHookEx(NULL, code, wp, lp);
}

static DWORD WINAPI watch_thread(void *arg)
{
	static const int keys[4] = {VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT}; /* in the order of the bits */
	DWORD (WINAPI *get_state)(DWORD, XINPUT_STATE *) = NULL;
	HMODULE dll = LoadLibraryExW(L"xinput1_4.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	HHOOK hook = NULL;
	unsigned held = 0, pressed = 0, before = 0, slots = 0;
	int i, presses = 0, as_keys = 0, as_pads = 0, key_seen = 0, pad_seen = 0;
	int want_hook = config_int(L"dpad_doubled", 0); /* so that not even the first press arrives twice */
	double until = 0;

	(void)arg;
	memset(&s_filter, 0, sizeof(s_filter));
	if (dll)
		get_state = (DWORD (WINAPI *)(DWORD, XINPUT_STATE *))(void *)GetProcAddress(dll, "XInputGetState");
	/* Windows calls block_keys() while this thread waits for messages. */
	while (MsgWaitForMultipleObjects(1, &s_watch_stop, FALSE, 4, QS_ALLINPUT) != WAIT_OBJECT_0) {
		unsigned dpad = (unsigned)s_dpad, down = 0;
		int pads = 0;
		MSG msg;

		while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
			;
		arrows_pointing(&s_filter, (unsigned)s_pointing, now());
		if (want_hook && !hook) {
			want_hook = 0;
			hook = SetWindowsHookExW(WH_KEYBOARD_LL, block_keys, GetModuleHandleW(NULL), 0);
			if (!hook)
				log_line("Cannot block the arrow keys of other programs (error %lu)", GetLastError());
		}
		if (!(dpad & ~held) && now() > until) {
			held = dpad;
			for (before = i = 0; i < 4; i++) /* not because of the D-pad */
				before |= GetAsyncKeyState(keys[i]) & 0x8000 ? 1u << i : 0;
			continue;
		}
		for (i = 0; i < 4; i++)
			down |= GetAsyncKeyState(keys[i]) & 0x8000 ? 1u << i : 0;
		if (dpad & ~held) {
			pressed = dpad & ~held;
			presses++;
			key_seen = pad_seen = 0;
			slots = 15; /* asking for those that are not there is slow, so only once */
			until = now() + 0.15;
		}
		held = dpad;
		for (i = 0; i < 4 && get_state; i++) {
			XINPUT_STATE st;

			if (!(slots >> i & 1))
				continue;
			if (get_state(i, &st) != ERROR_SUCCESS)
				slots &= ~(1u << i);
			else if (st.Gamepad.wButtons & pressed)
				pads++;
		}
		if (down & pressed & ~before && !key_seen) {
			key_seen = 1;
			as_keys++;
			want_hook = 1;
			config_set_int(L"dpad_doubled", 1);
		}
		if (pads > 1 && !pad_seen) {
			pad_seen = 1;
			if (++as_pads == 2)
				log_line("The D-pad also arrives from a second controller: another program on this PC does that, and "
					 "games may see each press twice.");
		}
	}
	if (hook)
		UnhookWindowsHookEx(hook);
	if (presses)
		log_line("D-pad: %d presses passed on to Windows; arrow keys of another program: %ld blocked, %d not; %d also on a second "
			 "controller", presses, (long)s_blocked, as_keys, as_pads);
	if (dll)
		FreeLibrary(dll);
	return 0;
}

static void arrow_key(int i, int down)
{
	static const WORD scan[4] = {0x48, 0x50, 0x4b, 0x4d}; /* what games with their own keyboard handling look at */
	INPUT in = {.type = INPUT_KEYBOARD};

	in.ki.wScan = scan[i];
	in.ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_EXTENDEDKEY | (down ? 0 : KEYEVENTF_KEYUP);
	in.ki.dwExtraInfo = OWN_KEY;
	SendInput(1, &in, sizeof(in));
}

/* Called about 60 times a second. */
static void arrow_keys(void)
{
	unsigned want = s_arrows[0] | s_arrows[1];
	int i, repeat = want && want == s_arrows_down && now() > s_arrows_repeat;

	for (i = 0; i < 4; i++) {
		if ((want ^ s_arrows_down) >> i & 1)
			arrow_key(i, want >> i & 1);
		else if (repeat && want >> i & 1)
			arrow_key(i, 1);
	}
	if (repeat)
		s_arrows_repeat = now() + REPEAT_NEXT;
	else if (want != s_arrows_down)
		s_arrows_repeat = now() + REPEAT_FIRST;
	s_arrows_down = want;
}

void input_open(void)
{
	memset(s_port, 0, sizeof(s_port));
	memset(s_rest, 0, sizeof(s_rest));
	s_mouse_buttons = 0;
	s_failed = 0;
	input_tag = 0;
	connect_bus();
	s_dpad = s_pointing = s_blocked = 0;
	s_arrows[0] = s_arrows[1] = s_arrows_down = 0;
	s_watch_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
	s_watch = s_watch_stop ? CreateThread(NULL, 0, watch_thread, NULL, 0, NULL) : NULL;
}

static void plug_in(int port)
{
	PVIGEM_TARGET t = vigem_target_x360_alloc();
	VIGEM_ERROR e = vigem_target_add(s_bus, t);

	if (!VIGEM_SUCCESS(e)) {
		log_line("Cannot create a virtual controller (ViGEmBus error %08x)", (unsigned)e);
		vigem_target_free(t);
		s_failed = 1;
		return;
	}
	s_port[port].target = t;
	vigem_target_x360_register_notification(s_bus, t, on_rumble);
	log_line("Controller %d: virtual Xbox 360 controller plugged in", port + 1);
}

static float axis(uint8_t value)
{
	int offset = value - 128;
	float scaled;

	if (abs(offset) <= DEADZONE)
		return 0;
	scaled = (float)(abs(offset) - DEADZONE) / (127 - DEADZONE);
	return (scaled > 1 ? 1 : scaled) * (offset > 0 ? 1 : -1);
}

static void mouse_event_(DWORD flags, int dx, int dy, int wheel)
{
	INPUT in = {.type = INPUT_MOUSE};

	in.mi.dx = dx;
	in.mi.dy = dy;
	in.mi.mouseData = wheel;
	in.mi.dwFlags = flags;
	SendInput(1, &in, sizeof(in));
}

static void mouse_buttons(unsigned pressed)
{
	static const struct {
		unsigned bit;
		DWORD down, up;
	} map[] = {
		{BIT(CROSS), MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP},
		{BIT(CIRCLE), MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP},
		{BIT(SQUARE), MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_MIDDLEUP},
	};
	int i;

	for (i = 0; i < 3; i++)
		if ((pressed ^ s_mouse_buttons) & map[i].bit)
			mouse_event_(pressed & map[i].bit ? map[i].down : map[i].up, 0, 0, 0);
	s_mouse_buttons = pressed & (map[0].bit | map[1].bit | map[2].bit);
}

static void mouse(unsigned buttons, const float stick[4])
{
	/* Called about 60 times a second. Cubic, for precision near the centre. */
	const float speed[3] = {stick[0] * stick[0] * stick[0] * 18, stick[1] * stick[1] * stick[1] * 18,
				-stick[3] * stick[3] * stick[3] * 0.4f * WHEEL_DELTA};
	int i, whole[3];

	mouse_buttons(buttons);
	for (i = 0; i < 3; i++) {
		s_rest[i] += speed[i];
		whole[i] = (int)s_rest[i];
		s_rest[i] -= whole[i];
	}
	if (whole[0] || whole[1])
		mouse_event_(MOUSEEVENTF_MOVE, whole[0], whole[1], 0);
	if (whole[2])
		mouse_event_(MOUSEEVENTF_WHEEL, 0, 0, whole[2]);
}

static LONG pointing(const XUSB_REPORT *r)
{
	const int limit = 10000;

	return (r->wButtons & 15) | (r->sThumbLY > limit ? 1 : 0) | (r->sThumbLY < -limit ? 2 : 0) | (r->sThumbLX < -limit ? 4 : 0) |
	       (r->sThumbLX > limit ? 8 : 0);
}

void input_update(int port, const struct pm_pad *pad)
{
	int i, present = pad->flags & PM_PAD_CONNECTED, analog = pad->flags & PM_PAD_ANALOG;
	unsigned buttons = present ? pad->buttons : 0;
	float stick[4] = {0};
	XUSB_REPORT r;

	if (present != s_port[port].present) {
		s_port[port].present = present;
		log_line("Controller %d: %s", port + 1,
			 !present ? "unplugged from the PS2" : analog ? "receiving input (analog)" : "receiving input (digital)");
	}
	if (present && analog) {
		stick[0] = axis(pad->lx);
		stick[1] = axis(pad->ly);
		stick[2] = axis(pad->rx);
		stick[3] = axis(pad->ry);
	}

	if (buttons != BIT(START)) {
		s_port[port].start_since = 0;
	} else if (!s_port[port].start_since) {
		s_port[port].start_since = now();
	} else if (s_port[port].start_since > 0 && now() - s_port[port].start_since > MOUSE_HOLD) {
		s_port[port].start_since = -1;
		s_port[port].mouse ^= 1;
		mouse_buttons(0);
		log_line("Controller %d: mouse mode %s", port + 1, s_port[port].mouse ? "on" : "off");
	}

	XUSB_REPORT_INIT(&r);
	if (s_port[port].mouse) {
		mouse(buttons, stick);
	} else {
		for (i = 0; i < (int)(sizeof(s_map) / sizeof(s_map[0])); i++)
			if (buttons & BIT(s_map[i].ps2))
				r.wButtons |= s_map[i].xbox;
		r.sThumbLX = (SHORT)(stick[0] * 32767);
		r.sThumbLY = (SHORT)(-stick[1] * 32767);
		r.sThumbRX = (SHORT)(stick[2] * 32767);
		r.sThumbRY = (SHORT)(-stick[3] * 32767);
		/* A digital controller reports no pressure. */
		r.bLeftTrigger = buttons & BIT(L2) ? (pad->l2 ? pad->l2 : 255) : 0;
		r.bRightTrigger = buttons & BIT(R2) ? (pad->r2 ? pad->r2 : 255) : 0;
	}
	s_arrows[port] = 0;
	if (pad->flags & PM_PAD_ARROWS) {
		s_arrows[port] = (buttons & BIT(UP) ? 1 : 0) | (buttons & BIT(DOWN) ? 2 : 0) | (buttons & BIT(LEFT) ? 4 : 0) |
				 (buttons & BIT(RIGHT) ? 8 : 0);
		r.wButtons &= ~15; /* XUSB_GAMEPAD_DPAD_*, in the same order */
	}
	arrow_keys();
	if (!s_connected || s_failed)
		return;
	if (present && !s_port[port].target)
		plug_in(port);
	if (s_port[port].target && memcmp(&r, &s_port[port].sent, sizeof(r))) {
		s_port[port].sent = r;
		InterlockedExchange(&s_dpad, (s_port[0].sent.wButtons | s_port[1].sent.wButtons) & 15);
		InterlockedExchange(&s_pointing, pointing(&s_port[0].sent) | pointing(&s_port[1].sent));
		vigem_target_x360_update(s_bus, s_port[port].target, r);
	}
}

void input_rumble(uint8_t out[4])
{
	int i;

	for (i = 0; i < 2; i++) {
		out[i * 2] = s_port[i].small;
		out[i * 2 + 1] = s_port[i].large;
	}
}

int input_flags(void)
{
	int i, flags = !s_connected ? PM_STATUS_BROKEN | PM_STATUS_NO_DRIVER : s_failed ? PM_STATUS_BROKEN : 0;

	flags |= s_blocked ? PM_STATUS_DOUBLED : 0;
	for (i = 0; i < 2; i++) {
		flags |= s_port[i].target ? PM_STATUS_PAD(i) : 0;
		flags |= s_port[i].mouse ? PM_STATUS_MOUSE(i) : 0;
	}
	return flags;
}

void input_close(void)
{
	int i;

	if (s_watch) {
		SetEvent(s_watch_stop);
		WaitForSingleObject(s_watch, INFINITE);
		CloseHandle(s_watch);
	}
	if (s_watch_stop)
		CloseHandle(s_watch_stop);
	s_watch = s_watch_stop = NULL;
	s_arrows[0] = s_arrows[1] = 0;
	arrow_keys();
	mouse_buttons(0);
	for (i = 0; i < 2; i++)
		if (s_port[i].target) {
			vigem_target_x360_unregister_notification(s_port[i].target);
			vigem_target_remove(s_bus, s_port[i].target);
			vigem_target_free(s_port[i].target);
			s_port[i].target = NULL;
		}
	if (s_bus) {
		vigem_disconnect(s_bus);
		vigem_free(s_bus);
	}
	s_bus = NULL;
	s_connected = 0;
}

/* The window. Shows what is going on, takes the PIN, and shows live what the
   PS2's controllers send and what became of it. */
#include "host.h"
#include "version.h"

#include <commctrl.h>
#include <iphlpapi.h>
#include <shellapi.h>
#include <stdio.h>
#include <timeapi.h>
#include <windowsx.h>
#include <ws2tcpip.h>

#define DRIVER_URL L"https://github.com/nefarius/ViGEmBus/releases/latest"

enum { ID_PIN = 100, ID_PAIR, ID_MONITOR, ID_GAMES, ID_DRIVER, ID_COPY, ID_LOG };
#define WM_LOG (WM_APP + 1)

static HWND s_window, s_status, s_pin_label, s_pin, s_pair, s_pads[2], s_driver_text, s_driver, s_monitor, s_log;
static HFONT s_font, s_big_font;
static int s_headless;
static CRITICAL_SECTION s_log_lock;
static HANDLE s_stdout;

/* ---- time ---- */

double now(void)
{
	static LARGE_INTEGER freq;
	LARGE_INTEGER t;

	if (!freq.QuadPart)
		QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&t);
	return (double)t.QuadPart / freq.QuadPart;
}

void sleep_until(double when)
{
	static __thread HANDLE timer;
	double left = when - now();
	LARGE_INTEGER due;

	if (left <= 0)
		return;
	if (!timer) { /* precise timers exist since Windows 10 1803 */
		timer = CreateWaitableTimerExW(NULL, NULL, 0x2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
		if (!timer)
			timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
	}
	due.QuadPart = -(LONGLONG)(left * 1e7);
	SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
	WaitForSingleObject(timer, INFINITE);
}

/* ---- log ---- */

void log_line(const char *fmt, ...)
{
	char text[512];
	SYSTEMTIME t;
	DWORD written;
	va_list ap;
	int n;

	GetLocalTime(&t);
	n = snprintf(text, sizeof(text), "%02d:%02d:%02d ", t.wHour, t.wMinute, t.wSecond);
	va_start(ap, fmt);
	vsnprintf(text + n, sizeof(text) - n - 2, fmt, ap);
	va_end(ap);
	strcat(text, "\r\n");
	if (s_headless) {
		EnterCriticalSection(&s_log_lock);
		WriteFile(s_stdout, text, (DWORD)strlen(text), &written, NULL);
		LeaveCriticalSection(&s_log_lock);
	} else if (s_window) { /* never wait for the window here, it may be waiting for us */
		PostMessageW(s_window, WM_LOG, 0, (LPARAM)_strdup(text));
	}
}

static void append_log(char *text)
{
	WCHAR wide[512];
	int len = GetWindowTextLengthW(s_log);

	MultiByteToWideChar(CP_ACP, 0, text, -1, wide, 512);
	free(text);
	if (len > 200000) { /* drop the oldest half */
		SendMessageW(s_log, EM_SETSEL, 0, len / 2);
		SendMessageW(s_log, EM_REPLACESEL, FALSE, (LPARAM)L"");
		len = GetWindowTextLengthW(s_log);
	}
	SendMessageW(s_log, EM_SETSEL, len, len);
	SendMessageW(s_log, EM_REPLACESEL, FALSE, (LPARAM)wide);
}

static void copy_log(void)
{
	int len = GetWindowTextLengthW(s_log);
	HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (len + 1) * sizeof(WCHAR));

	GetWindowTextW(s_log, GlobalLock(mem), len + 1);
	GlobalUnlock(mem);
	if (OpenClipboard(s_window)) {
		EmptyClipboard();
		SetClipboardData(CF_UNICODETEXT, mem);
		CloseClipboard();
	} else {
		GlobalFree(mem);
	}
}

/* ---- window ---- */

/* The address the PS2 would use: that of the adapter with a gateway. */
static void own_address(WCHAR *out, int size)
{
	ULONG len = 32768;
	IP_ADAPTER_ADDRESSES *list = malloc(len), *a;

	out[0] = 0;
	if (!GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS, NULL, list, &len))
		for (a = list; a && !out[0]; a = a->Next)
			if (a->OperStatus == IfOperStatusUp && a->FirstGatewayAddress && a->FirstUnicastAddress)
				InetNtopW(AF_INET, &((struct sockaddr_in *)a->FirstUnicastAddress->Address.lpSockaddr)->sin_addr, out, size);
	free(list);
}

static void set_text(HWND w, const WCHAR *text) /* without flicker when nothing changed */
{
	WCHAR old[512];

	GetWindowTextW(w, old, 512);
	if (wcscmp(old, text))
		SetWindowTextW(w, text);
}

static void describe_pad(const struct server_state *st, int port)
{
	const struct pm_pad *p = &st->pad[port];
	WCHAR text[256];
	char names[160];

	if (!st->streaming)
		swprintf(text, 256, L"Controller %d:", port + 1);
	else if (!(p->flags & PM_PAD_CONNECTED))
		swprintf(text, 256, L"Controller %d: not connected to the PS2", port + 1);
	else
		swprintf(text, 256, L"Controller %d: %ls\nLeft %d,%d  Right %d,%d   %hs", port + 1,
			 st->input_flags & PM_STATUS_MOUSE(port) ? L"moves the mouse"
			 : st->input_flags & PM_STATUS_PAD(port) ? L"works as an Xbox 360 controller"
								 : L"received, but games cannot see it",
			 p->lx, p->ly, p->rx, p->ry, button_names(names, sizeof(names), p->buttons));
	set_text(s_pads[port], text);
}

static void refresh(void)
{
	static int was_pairing, ticks;
	struct server_state st;
	WCHAR text[256], address[64];
	int i;

	server_state(&st);
	if (st.streaming) {
		swprintf(text, 256, L"Streaming to %hs: %dx%d, %d fps, %.1f Mbps\nPS2 decode time %.1f ms, %u frames lost", st.client,
			 st.width, st.height, st.fps, st.sent_mbps, st.decode_us / 1000.0, st.lost);
		set_text(s_status, text);
	} else if (ticks % 50 == 0) {
		own_address(address, 64);
		swprintf(text, 256, L"Ready. Start PS2-EmotionStream on the console and choose this PC.\nAddress of this PC: %ls", address);
		set_text(s_status, text);
	}
	for (i = 0; i < 2; i++)
		describe_pad(&st, i);
	if (ticks % 50 == 0 && !st.streaming) {
		int show = input_driver() ? SW_HIDE : SW_SHOW;
		ShowWindow(s_driver, show);
		ShowWindow(s_driver_text, show);
	}
	ticks = st.streaming ? 0 : ticks + 1; /* look again right after a stream */

	if (st.pairing != was_pairing) {
		was_pairing = st.pairing;
		swprintf(text, 256, L"%hs wants to connect. PIN shown on the TV:", st.pairing_name);
		SetWindowTextW(s_pin_label, text);
		SetWindowTextW(s_pin, L"");
		for (i = 0; i < 3; i++)
			ShowWindow((HWND[]){s_pin_label, s_pin, s_pair}[i], st.pairing ? SW_SHOW : SW_HIDE);
		if (st.pairing) {
			FLASHWINFO flash = {sizeof(flash), s_window, FLASHW_ALL | FLASHW_TIMERNOFG, 0, 0};
			ShowWindow(s_window, SW_RESTORE);
			SetForegroundWindow(s_window);
			SetFocus(s_pin);
			FlashWindowEx(&flash);
		}
	}
}

static int s_dpi = 96;

static int px(int v)
{
	return MulDiv(v, s_dpi, 96);
}

static HWND child(const WCHAR *class, const WCHAR *text, DWORD style, int id, int x, int y, int w, int h)
{
	HWND c = CreateWindowExW(wcscmp(class, L"EDIT") ? 0 : WS_EX_CLIENTEDGE, class, text, WS_CHILD | style, px(x), px(y), px(w), px(h),
				 s_window, (HMENU)(INT_PTR)id, GetModuleHandleW(NULL), NULL);
	SendMessageW(c, WM_SETFONT, (WPARAM)s_font, TRUE);
	return c;
}

static void fill_monitors(void)
{
	struct monitor m[16];
	int i, n = list_monitors(m, 16), chosen = config_int(L"monitor", 0);

	SendMessageW(s_monitor, CB_RESETCONTENT, 0, 0);
	for (i = 0; i < n; i++)
		SendMessageW(s_monitor, CB_ADDSTRING, 0, (LPARAM)m[i].label);
	SendMessageW(s_monitor, CB_SETCURSEL, chosen < n ? chosen : 0, 0);
}

static void create_controls(void)
{
	NONCLIENTMETRICSW metrics = {.cbSize = sizeof(metrics)};
	int i;

	SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, s_dpi);
	s_font = CreateFontIndirectW(&metrics.lfMessageFont);
	metrics.lfMessageFont.lfHeight = metrics.lfMessageFont.lfHeight * 5 / 4;
	s_big_font = CreateFontIndirectW(&metrics.lfMessageFont);

	s_status = child(L"STATIC", L"", WS_VISIBLE, 0, 16, 12, 568, 48);
	SendMessageW(s_status, WM_SETFONT, (WPARAM)s_big_font, TRUE);
	s_pin_label = child(L"STATIC", L"", 0, 0, 16, 71, 330, 20);
	s_pin = child(L"EDIT", L"", ES_CENTER | WS_TABSTOP, ID_PIN, 350, 66, 110, 26);
	SendMessageW(s_pin, EM_SETLIMITTEXT, 7, 0);
	s_pair = child(L"BUTTON", L"Connect", BS_DEFPUSHBUTTON | WS_TABSTOP, ID_PAIR, 470, 66, 114, 26);
	for (i = 0; i < 2; i++)
		s_pads[i] = child(L"STATIC", L"", WS_VISIBLE | SS_NOPREFIX, 0, 16, 104 + i * 42, 568, 36);
	s_driver_text = child(L"STATIC", L"Games cannot see the controllers yet: the free ViGEmBus driver is missing.", 0, 0, 16, 194, 430, 20);
	s_driver = child(L"BUTTON", L"Get the driver...", WS_TABSTOP, ID_DRIVER, 450, 189, 134, 26);
	child(L"STATIC", L"Show:", WS_VISIBLE, 0, 16, 228, 44, 20);
	s_monitor = child(L"COMBOBOX", L"", WS_VISIBLE | CBS_DROPDOWNLIST | WS_TABSTOP, ID_MONITOR, 62, 224, 250, 200);
	child(L"BUTTON", L"Edit list of games...", WS_VISIBLE | WS_TABSTOP, ID_GAMES, 322, 223, 150, 26);
	child(L"BUTTON", L"Copy log", WS_VISIBLE | WS_TABSTOP, ID_COPY, 482, 223, 102, 26);
	s_log = child(L"EDIT", L"", WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL, ID_LOG, 16, 260, 568, 184);
	SendMessageW(s_log, EM_SETLIMITTEXT, 0, 0);
	child(L"STATIC", L"Developed by @GabrielNeugebauer", WS_VISIBLE | SS_NOPREFIX, 0, 16, 452, 568, 20);
	fill_monitors();
}

static LRESULT CALLBACK window_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
	char pin[16];

	switch (msg) {
	case WM_TIMER:
		refresh();
		return 0;
	case WM_LOG:
		append_log((char *)lp);
		return 0;
	case WM_DISPLAYCHANGE:
		fill_monitors();
		break;
	case WM_CTLCOLORSTATIC:
		SetBkMode((HDC)wp, OPAQUE);
		SetBkColor((HDC)wp, GetSysColor(COLOR_WINDOW));
		return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
	case WM_COMMAND:
		switch (LOWORD(wp)) {
		case IDOK: /* Enter */
		case ID_PAIR:
			GetWindowTextA(s_pin, pin, sizeof(pin));
			server_enter_pin(pin);
			break;
		case ID_MONITOR:
			if (HIWORD(wp) == CBN_SELCHANGE) {
				config_set_int(L"monitor", (int)SendMessageW(s_monitor, CB_GETCURSEL, 0, 0));
				log_line("The next stream will show this monitor");
			}
			break;
		case ID_GAMES:
			ShellExecuteW(w, L"open", L"notepad.exe", config_path(), NULL, SW_SHOWNORMAL);
			break;
		case ID_DRIVER:
			ShellExecuteW(w, L"open", DRIVER_URL, NULL, NULL, SW_SHOWNORMAL);
			break;
		case ID_COPY:
			copy_log();
			break;
		}
		return 0;
	case WM_CLOSE:
		DestroyWindow(w);
		return 0;
	case WM_DESTROY:
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(w, msg, wp, lp);
}

static int run_window(enum source source, int audio, const char *bind_to)
{
	WNDCLASSW class = {.lpfnWndProc = window_proc, .hInstance = GetModuleHandleW(NULL), .lpszClassName = L"PS2EmotionStream",
			   .hbrBackground = GetSysColorBrush(COLOR_WINDOW), .hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW),
			   .hIcon = LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1))};
	const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
	const char *error;
	RECT r;
	MSG msg;

	s_dpi = GetDpiForSystem();
	r = (RECT){0, 0, px(600), px(480)};
	AdjustWindowRectExForDpi(&r, style, FALSE, 0, s_dpi);
	RegisterClassW(&class);
	s_window = CreateWindowExW(0, class.lpszClassName, L"PS2-EmotionStream " PM_APP_VERSION, style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left,
				   r.bottom - r.top, NULL, NULL, class.hInstance, NULL);
	create_controls();
	error = server_start(source, audio, bind_to);
	if (error) {
		MessageBoxA(NULL, error, "PS2-EmotionStream", MB_ICONERROR);
		return 1;
	}
	log_line("PS2-EmotionStream " PM_APP_VERSION);
	log_line("Listening on UDP port %d. If Windows Firewall asks, allow access on private networks.", PM_PORT);
	refresh();
	SetTimer(s_window, 1, 100, NULL);
	ShowWindow(s_window, SW_SHOWNORMAL);
	while (GetMessageW(&msg, NULL, 0, 0) > 0) {
		if (IsDialogMessageW(s_window, &msg))
			continue;
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
	s_window = NULL;
	server_stop();
	return 0;
}

/* For tests: the log goes to standard output and PINs come from standard input. */
static int run_headless(enum source source, int audio, const char *bind_to)
{
	const char *error;
	char line[64];

	error = server_start(source, audio, bind_to);
	if (error) {
		log_line("%s", error);
		return 1;
	}
	log_line("PS2-EmotionStream " PM_APP_VERSION);
	log_line("ready on UDP port %d", PM_PORT);
	while (fgets(line, sizeof(line), stdin))
		if (line[0] >= '0' && line[0] <= '9')
			server_enter_pin(line);
	Sleep(INFINITE);
	return 0;
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous, LPWSTR command, int show)
{
	enum source source = SOURCE_SCREEN;
	const WCHAR *config = NULL;
	char bind_to[32] = "";
	int i, argc, audio = 1;
	WCHAR **argv = CommandLineToArgvW(GetCommandLineW(), &argc);

	(void)instance, (void)previous, (void)command, (void)show;
	for (i = 1; i < argc; i++) {
		const WCHAR *next = i + 1 < argc ? argv[i + 1] : L"";
		if (!wcscmp(argv[i], L"--headless")) {
			s_headless = 1;
		} else if (!wcscmp(argv[i], L"--no-audio")) {
			audio = 0;
		} else if (!wcscmp(argv[i], L"--source")) {
			source = !wcscmp(next, L"test") ? SOURCE_TEST : !wcscmp(next, L"gdi") ? SOURCE_GDI : SOURCE_SCREEN;
			i++;
		} else if (!wcscmp(argv[i], L"--config")) {
			config = next;
			i++;
		} else if (!wcscmp(argv[i], L"--bind")) {
			snprintf(bind_to, sizeof(bind_to), "%ls", next);
			i++;
		}
	}
	timeBeginPeriod(1); /* otherwise every wait takes up to 16 ms longer */
	InitializeCriticalSection(&s_log_lock);
	s_stdout = GetStdHandle(STD_OUTPUT_HANDLE);
	config_init(config);
	return s_headless ? run_headless(source, audio, bind_to[0] ? bind_to : NULL)
			  : run_window(source, audio, bind_to[0] ? bind_to : NULL);
}

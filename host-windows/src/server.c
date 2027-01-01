/* The protocol, see docs/PROTOCOL.md. Behaves like host/emotionstream/server.py.

   The network thread handles every incoming message and starts and ends
   streams. Video and audio threads only add to what is sent. */
#include "host.h"

#include <ws2tcpip.h>
#include <mswsock.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <stdio.h>

#include "sha256.h"

#define CLIENT_TIMEOUT 5.0
#define PAIR_TIMEOUT 60.0
#define PACE_MBPS 45 /* the PS2's network chip only buffers 16 KB, so no bursts */
#define PACE_BURST 6
#define HISTORY 24 /* frames kept for retransmission */
#define NONCES 32
#define STATUS_EVERY 6 /* input messages */

static enum source s_source;
static int s_audio_on;
static SOCKET s_sock = INVALID_SOCKET;
static HANDLE s_thread;
static volatile int s_running;
static char s_name[PM_NAME_LEN];

/* Guards everything below that other threads look at. */
static CRITICAL_SECTION s_lock;

static struct {
	int active, status;
	uint8_t key[16];
	char name[PM_NAME_LEN];
	double until;
} s_pairing;

static struct {
	uint8_t client[8], nonce[16], host_nonce[16];
} s_nonces[NONCES];
static int s_next_nonce;

static uint8_t s_failed_nonce[16]; /* answer repeats of a failed start the same way */

struct history {
	uint32_t frame;
	int count, sent;
	uint8_t *data; /* `count` packets, PM_MAX_PACKET bytes apart */
	int size[PM_MAX_FRAGS];
};

static struct stream {
	int active;
	uint32_t id;
	struct sockaddr_in addr;
	uint8_t key[32], nonce[16];
	struct pm_start cfg;
	struct video *video;
	struct audio *audio;
	HANDLE sender;
	volatile int running;
	double last_heard, last_key;
	uint32_t input_seq, nack_seq, report_seq;
	uint32_t audio_seq;
	uint32_t next_frame, next_send;
	struct history history[HISTORY];
	struct pm_pad pad[2];
	uint32_t decode_us, lost;
	uint64_t bytes;
	uint32_t packets, resent, keys;
	double rate_since, mbps;
	uint64_t rate_bytes;
} s_stream;
static CONDITION_VARIABLE s_frame_ready = CONDITION_VARIABLE_INIT;

/* ---- helpers ---- */

static void head(void *msg, int type)
{
	struct pm_header *h = msg;

	h->magic[0] = 'P';
	h->magic[1] = 'M';
	h->version = PM_VERSION;
	h->type = (uint8_t)type;
}

static void send_to(const void *msg, int len, const struct sockaddr_in *to)
{
	sendto(s_sock, msg, len, 0, (const struct sockaddr *)to, sizeof(*to));
}

static uint32_t adler32(uint32_t sum, const uint8_t *p, int len)
{
	uint32_t a = sum & 0xffff, b = sum >> 16;
	int i;

	while (len > 0) {
		int n = min(len, 5552); /* no overflow before the modulo */
		for (i = 0; i < n; i++) {
			a += p[i];
			b += a;
		}
		a %= 65521;
		b %= 65521;
		p += n;
		len -= n;
	}
	return b << 16 | a;
}

static int same(const uint8_t *a, const uint8_t *b, int n) /* in constant time */
{
	int i, d = 0;

	for (i = 0; i < n; i++)
		d |= a[i] ^ b[i];
	return !d;
}

static void random_bytes(void *out, int n)
{
	if (BCryptGenRandom(NULL, out, n, BCRYPT_USE_SYSTEM_PREFERRED_RNG))
		abort();
}

static void hash(const void *a, int alen, const void *b, int blen, uint8_t out[32])
{
	struct sha256 s;

	sha256_init(&s);
	sha256_add(&s, a, alen);
	sha256_add(&s, b, blen);
	sha256_end(&s, out);
}

static void printable(char *s)
{
	for (; *s; s++)
		if (*s < 32 || *s > 126)
			*s = '?';
}

/* ---- sending ---- */

static void on_frame(void *arg, const uint8_t *data, int size, int key, int aspect)
{
	struct stream *s = arg;
	int i, count = (size + PM_VIDEO_PAYLOAD - 1) / PM_VIDEO_PAYLOAD;
	struct pm_video v;
	struct history *h;

	if (size <= 0 || count > PM_MAX_FRAGS) {
		log_line("Dropped a %d byte frame, too large to send", size);
		video_force_key(s->video);
		s->next_frame++;
		return;
	}
	memset(&v, 0, sizeof(v));
	head(&v, PM_VIDEO);
	v.session = s->id;
	v.frame = s->next_frame;
	v.nfrags = (uint16_t)count;
	v.size = size;
	v.flags = key ? PM_VIDEO_KEY : 0;
	v.aspect = (uint16_t)min(aspect, 65535);
	input_rumble(v.rumble);

	EnterCriticalSection(&s_lock);
	h = &s->history[s->next_frame % HISTORY];
	h->frame = s->next_frame;
	h->count = count;
	h->sent = 0;
	for (i = 0; i < count; i++) {
		uint8_t *p = h->data + i * PM_MAX_PACKET;
		int len = min(size - i * PM_VIDEO_PAYLOAD, PM_VIDEO_PAYLOAD);

		v.frag = (uint16_t)i;
		v.sum = adler32(adler32(1, (const uint8_t *)&v, sizeof(v) - 4), data + i * PM_VIDEO_PAYLOAD, len);
		memcpy(p, &v, sizeof(v));
		memcpy(p + sizeof(v), data + i * PM_VIDEO_PAYLOAD, len);
		h->size[i] = sizeof(v) + len;
	}
	s->next_frame++;
	LeaveCriticalSection(&s_lock);
	WakeConditionVariable(&s_frame_ready);
}

static DWORD WINAPI send_thread(void *arg)
{
	const double gap = PACE_BURST * (PM_VIDEO_PAYLOAD + 60) * 8 / (PACE_MBPS * 1e6);
	struct stream *s = arg;

	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
	for (;;) {
		double due;
		int i = 0, more = 1;
		struct history *h;

		EnterCriticalSection(&s_lock);
		while (s->running && s->next_send == s->next_frame)
			SleepConditionVariableCS(&s_frame_ready, &s_lock, INFINITE);
		h = &s->history[s->next_send % HISTORY];
		LeaveCriticalSection(&s_lock);
		if (!s->running)
			return 0;
		due = now();
		while (more) {
			int end;

			EnterCriticalSection(&s_lock);
			if (h->frame != s->next_send) { /* dropped, or hopelessly late */
				more = 0;
			} else {
				end = min(i + PACE_BURST, h->count);
				for (; i < end; i++) {
					send_to(h->data + i * PM_MAX_PACKET, h->size[i], &s->addr);
					s->bytes += h->size[i];
					s->packets++;
				}
				h->sent = i;
				more = i < h->count;
			}
			LeaveCriticalSection(&s_lock);
			if (more)
				sleep_until(due += gap);
		}
		s->next_send++;
	}
}

static void on_audio(void *arg, const int16_t *pcm, int bytes)
{
	struct stream *s = arg;
	struct {
		struct pm_audio a;
		uint8_t pcm[1024];
	} msg;

	head(&msg, PM_AUDIO);
	msg.a.session = s->id;
	msg.a.seq = s->audio_seq++;
	memcpy(msg.pcm, pcm, bytes);
	msg.a.sum = adler32(adler32(1, (const uint8_t *)&msg, sizeof(msg.a) - 4), msg.pcm, bytes);
	send_to(&msg, sizeof(msg.a) + bytes, &s->addr);
}

/* ---- starting and ending ---- */

/* Stops all threads of the stream. Network thread only. */
static void close_stream(void)
{
	struct stream *s = &s_stream;
	int i;

	video_stop(s->video);
	audio_stop(s->audio);
	EnterCriticalSection(&s_lock);
	s->running = 0;
	LeaveCriticalSection(&s_lock);
	WakeAllConditionVariable(&s_frame_ready);
	if (s->sender) {
		WaitForSingleObject(s->sender, INFINITE);
		CloseHandle(s->sender);
	}
	EnterCriticalSection(&s_lock);
	input_close();
	for (i = 0; i < HISTORY; i++)
		free(s->history[i].data);
	memset(s, 0, sizeof(*s));
	LeaveCriticalSection(&s_lock);
	SetThreadExecutionState(ES_CONTINUOUS);
	SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
}

static void end_stream(const char *reason)
{
	struct stream *s = &s_stream;
	struct pm_end msg;

	if (!s->active)
		return;
	head(&msg, PM_END);
	msg.session = s->id;
	send_to(&msg, sizeof(msg), &s->addr);
	log_line("%s. %u frames, %u packets, %u sent again, %u extra keyframes, %u frames lost, PS2 decode time %.1f ms", reason,
		 s->next_frame, s->packets, s->resent, s->keys, s->lost, s->decode_us / 1000.0);
	close_stream();
}

static void launch(const struct app *app)
{
	STARTUPINFOW si = {.cb = sizeof(si)};
	PROCESS_INFORMATION pi;
	WCHAR command[512], dir[512], *slash;

	log_line("Starting %s", app->name);
	wcscpy(command, app->command);
	wcscpy(dir, command);
	slash = wcsrchr(dir, L'\\');
	if (slash)
		*slash = 0;
	/* A path or a link; otherwise a command line with arguments. */
	if ((INT_PTR)ShellExecuteW(NULL, NULL, command, NULL, slash ? dir : NULL, SW_SHOWNORMAL) > 32)
		return;
	if (CreateProcessW(NULL, command, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	} else {
		log_line("Could not start \"%ls\" (error %lu)", app->command, GetLastError());
	}
}

static int valid(const struct pm_start *m)
{
	static const uint16_t w[] = {320, 512, 640, 704}, h[] = {224, 448, 480};
	int i, j, size_ok = (m->width == 1024 && m->height == 576) || (m->width == 1280 && m->height == 720);

	for (i = 0; i < 4; i++)
		for (j = 0; j < 3; j++)
			size_ok |= m->width == w[i] && m->height == h[j];
	return size_ok && (m->fps == 25 || m->fps == 30 || m->fps == 50 || m->fps == 60) && m->kbps >= 500 && m->kbps <= 20000;
}

static void answer_start(int status, const uint8_t nonce[16], uint32_t session, const struct sockaddr_in *to)
{
	struct pm_started msg;

	memset(&msg, 0, sizeof(msg));
	head(&msg, PM_STARTED);
	msg.status = (uint8_t)status;
	memcpy(msg.client_nonce, nonce, 16);
	msg.session = session;
	send_to(&msg, sizeof(msg), to);
}

static void on_start(const struct pm_start *m, const struct sockaddr_in *from)
{
	struct stream *s = &s_stream;
	struct app apps[PM_MAX_APPS];
	const uint8_t *host_nonce = NULL;
	enum source source = s_source;
	uint8_t key[16], mac[32];
	char ip[32];
	int i, n;

	for (i = 0; i < NONCES; i++)
		if (!memcmp(s_nonces[i].client, m->client_id, 8) && !memcmp(s_nonces[i].nonce, m->client_nonce, 16))
			host_nonce = s_nonces[i].host_nonce;
	if (!host_nonce || !config_key(m->client_id, key))
		return;
	hmac_sha256(key, 16, host_nonce, 16, m, sizeof(*m) - sizeof(m->mac), mac);
	if (!same(mac, m->mac, 16))
		return;
	if (s->active && !memcmp(s->nonce, m->client_nonce, 16)) { /* our reply got lost */
		answer_start(PM_OK, m->client_nonce, s->id, from);
		return;
	}
	if (!valid(m) || !memcmp(s_failed_nonce, m->client_nonce, 16)) {
		answer_start(PM_FAILED, m->client_nonce, 0, from);
		return;
	}
	if (s->active) {
		if (s->addr.sin_addr.s_addr != from->sin_addr.s_addr) {
			answer_start(PM_BUSY, m->client_nonce, 0, from);
			return;
		}
		end_stream("The PS2 reconnected");
	}

	EnterCriticalSection(&s_lock);
	do
		random_bytes(&s->id, sizeof(s->id));
	while (!s->id);
	s->addr = *from;
	s->cfg = *m;
	memcpy(s->nonce, m->client_nonce, 16);
	hmac_sha256(key, 16, host_nonce, 16, m->client_nonce, 16, s->key);
	for (i = 0; i < HISTORY; i++) {
		s->history[i].frame = ~0u;
		s->history[i].data = malloc(PM_MAX_FRAGS * PM_MAX_PACKET);
	}
	s->running = 1;
	s->last_heard = s->rate_since = now();
	input_open();
	LeaveCriticalSection(&s_lock);

	SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED); /* no screen saver */
	SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
	s->sender = CreateThread(NULL, 0, send_thread, s, 0, NULL);
	if (m->flags & PM_START_TEST)
		source = SOURCE_SPEED;
	s->video = video_start(source, config_int(L"monitor", 0), m->width, m->height, m->fps, m->kbps, on_frame, s);
	if (!s->video) {
		log_line("Could not start: the screen cannot be captured (error %08lx)", GetLastError());
		close_stream();
		memcpy(s_failed_nonce, m->client_nonce, 16);
		answer_start(PM_FAILED, m->client_nonce, 0, from);
		return;
	}
	if (m->audio && s_audio_on)
		s->audio = audio_start(source == SOURCE_TEST || source == SOURCE_SPEED, on_audio, s);
	s->last_heard = now();
	s->active = 1;
	answer_start(PM_OK, m->client_nonce, s->id, from);
	inet_ntop(AF_INET, &from->sin_addr, ip, sizeof(ip));
	log_line("Streaming %dx%d at %d fps, %d kbps to %s", m->width, m->height, m->fps, m->kbps, ip);
	n = config_apps(apps, PM_MAX_APPS);
	if (!(m->flags & PM_START_TEST) && m->app < n && apps[m->app].command[0])
		launch(&apps[m->app]);
}

/* ---- other messages ---- */

static void on_discover(const struct sockaddr_in *from)
{
	struct pm_announce msg;

	memset(&msg, 0, sizeof(msg));
	head(&msg, PM_ANNOUNCE);
	strcpy(msg.name, s_name);
	send_to(&msg, sizeof(msg), from);
}

static void on_pair(const struct pm_pair *m, const struct sockaddr_in *from)
{
	struct pm_pair_result msg;
	char ip[32];

	EnterCriticalSection(&s_lock);
	if (!s_pairing.active) {
		s_pairing.active = 1;
		s_pairing.status = PM_PAIR_PENDING;
		s_pairing.until = now() + PAIR_TIMEOUT;
		memcpy(s_pairing.key, m->key, 16);
		memcpy(s_pairing.name, m->name, PM_NAME_LEN);
		s_pairing.name[PM_NAME_LEN - 1] = 0;
		printable(s_pairing.name);
		inet_ntop(AF_INET, &from->sin_addr, ip, sizeof(ip));
		log_line("%s at %s wants to pair. Type the PIN shown on the TV.", s_pairing.name, ip);
	}
	/* One at a time, so that nobody can race the real console. */
	if (!memcmp(s_pairing.key, m->key, 16)) {
		memset(&msg, 0, sizeof(msg));
		head(&msg, PM_PAIR_RESULT);
		msg.status = (uint8_t)s_pairing.status;
		send_to(&msg, sizeof(msg), from);
	}
	LeaveCriticalSection(&s_lock);
}

int server_enter_pin(const char *text)
{
	uint8_t d[32];
	uint32_t pin, typed = 0;
	int digits = 0, right = 0;

	for (; *text; text++)
		if (*text >= '0' && *text <= '9') {
			typed = typed * 10 + (*text - '0');
			digits++;
		}
	EnterCriticalSection(&s_lock);
	if (!s_pairing.active || s_pairing.status != PM_PAIR_PENDING) {
		log_line("Nothing is waiting to pair");
	} else {
		hash("pin", 3, s_pairing.key, 16, d);
		pin = (d[0] | d[1] << 8 | d[2] << 16 | (uint32_t)d[3] << 24) % 1000000;
		right = digits == 6 && typed == pin;
		s_pairing.status = right ? PM_PAIR_OK : PM_PAIR_DENIED;
		s_pairing.until = now() + 3; /* long enough to tell the client */
		if (right) {
			hash("", 0, s_pairing.key, 16, d);
			config_pair(d, s_pairing.key, s_pairing.name);
			log_line("Paired with %s", s_pairing.name);
		} else {
			log_line("Wrong PIN, pairing refused");
		}
	}
	LeaveCriticalSection(&s_lock);
	return right;
}

static void on_hello(const struct pm_hello *m, const struct sockaddr_in *from)
{
	static struct app apps[PM_MAX_APPS];
	struct pm_challenge msg;
	uint8_t key[16];
	int i, n;

	memset(&msg, 0, sizeof(msg));
	head(&msg, PM_CHALLENGE);
	memcpy(msg.client_nonce, m->client_nonce, 16);
	if (!config_key(m->client_id, key)) {
		msg.status = PM_NOT_PAIRED;
		send_to(&msg, sizeof(msg), from);
		return;
	}
	for (i = 0; i < NONCES; i++)
		if (!memcmp(s_nonces[i].client, m->client_id, 8) && !memcmp(s_nonces[i].nonce, m->client_nonce, 16))
			break;
	if (i == NONCES) {
		i = s_next_nonce++ % NONCES;
		memcpy(s_nonces[i].client, m->client_id, 8);
		memcpy(s_nonces[i].nonce, m->client_nonce, 16);
		random_bytes(s_nonces[i].host_nonce, 16);
	}
	memcpy(msg.host_nonce, s_nonces[i].host_nonce, 16);
	n = config_apps(apps, PM_MAX_APPS);
	msg.napps = (uint8_t)n;
	for (i = 0; i < n; i++)
		memcpy(msg.apps[i], apps[i].name, PM_NAME_LEN);
	send_to(&msg, sizeof(msg), from);
}

/* Is this signed by the console we are streaming to, and newer than the last? */
static int verified(const void *msg, int len, uint32_t session, uint32_t seq, uint32_t *last, const struct sockaddr_in *from)
{
	struct stream *s = &s_stream;
	uint8_t mac[32];

	if (!s->active || session != s->id || from->sin_addr.s_addr != s->addr.sin_addr.s_addr)
		return 0;
	hmac_sha256(s->key, 32, msg, len - PM_MAC_LEN, NULL, 0, mac);
	if (!same(mac, (const uint8_t *)msg + len - PM_MAC_LEN, PM_MAC_LEN) || seq <= *last)
		return 0;
	*last = seq;
	return 1;
}

static void on_input(const struct pm_input *m, const struct sockaddr_in *from)
{
	struct stream *s = &s_stream;
	struct pm_status msg;

	EnterCriticalSection(&s_lock);
	s->last_heard = now();
	s->decode_us = m->decode_us;
	s->lost = m->frames_lost;
	memcpy(s->pad, m->pad, sizeof(s->pad));
	input_update(0, &m->pad[0]);
	input_update(1, &m->pad[1]);
	if (m->seq % STATUS_EVERY == 0) {
		memset(&msg, 0, sizeof(msg));
		head(&msg, PM_STATUS);
		msg.session = s->id;
		msg.seq = m->seq;
		msg.flags = (uint8_t)input_flags();
		msg.buttons[0] = m->pad[0].buttons;
		msg.buttons[1] = m->pad[1].buttons;
		send_to(&msg, sizeof(msg), from);
	}
	LeaveCriticalSection(&s_lock);
}

static void on_nack(const struct pm_nack *m)
{
	struct stream *s = &s_stream;
	struct history *h;
	int i;

	if (m->flags & PM_NACK_IDR) {
		/* One is already on its way if it was asked for very recently. */
		if (now() - s->last_key > 0.1) {
			s->last_key = now();
			s->keys++;
			video_force_key(s->video);
		}
		return;
	}
	EnterCriticalSection(&s_lock);
	h = &s->history[m->frame % HISTORY];
	if (h->frame == m->frame)
		for (i = 0; i < h->sent; i++)
			if (m->flags & PM_NACK_WHOLE || m->missing[i / 32] >> (i % 32) & 1) {
				send_to(h->data + i * PM_MAX_PACKET, h->size[i], &s->addr);
				s->bytes += h->size[i];
				s->resent++;
			}
	LeaveCriticalSection(&s_lock);
}

/* ---- main loop ---- */

static void housekeeping(void)
{
	struct stream *s = &s_stream;
	double t = now();

	if (s->active && t - s->last_heard > CLIENT_TIMEOUT)
		end_stream("The PS2 stopped responding");
	EnterCriticalSection(&s_lock);
	if (s->active && t - s->rate_since > 1) {
		s->mbps = (s->bytes - s->rate_bytes) * 8 / (t - s->rate_since) / 1e6;
		s->rate_bytes = s->bytes;
		s->rate_since = t;
	}
	if (s_pairing.active && t > s_pairing.until) {
		if (s_pairing.status == PM_PAIR_PENDING)
			log_line("Pairing timed out");
		s_pairing.active = 0;
	}
	LeaveCriticalSection(&s_lock);
}

static DWORD WINAPI server_thread(void *arg)
{
	union {
		struct pm_header h;
		struct pm_pair pair;
		struct pm_hello hello;
		struct pm_start start;
		struct pm_input input;
		struct pm_nack nack;
		struct pm_stop stop;
		struct pm_report report;
		uint8_t raw[2048];
	} m;
	double checked = 0;

	(void)arg;
	while (s_running) {
		struct sockaddr_in from;
		int fromlen = sizeof(from);
		int n = recvfrom(s_sock, (char *)&m, sizeof(m), 0, (struct sockaddr *)&from, &fromlen);

		if (now() - checked > 0.5) {
			checked = now();
			housekeeping();
		}
		if (n < (int)sizeof(m.h) || m.h.magic[0] != 'P' || m.h.magic[1] != 'M' || m.h.version != PM_VERSION)
			continue;
		if (m.h.type == PM_DISCOVER)
			on_discover(&from);
		else if (m.h.type == PM_PAIR && n == sizeof(m.pair))
			on_pair(&m.pair, &from);
		else if (m.h.type == PM_HELLO && n == sizeof(m.hello))
			on_hello(&m.hello, &from);
		else if (m.h.type == PM_START && n == sizeof(m.start))
			on_start(&m.start, &from);
		else if (m.h.type == PM_INPUT && n == sizeof(m.input) &&
			 verified(&m, n, m.input.session, m.input.seq, &s_stream.input_seq, &from))
			on_input(&m.input, &from);
		else if (m.h.type == PM_NACK && n == sizeof(m.nack) &&
			 verified(&m, n, m.nack.session, m.nack.seq, &s_stream.nack_seq, &from))
			on_nack(&m.nack);
		else if (m.h.type == PM_REPORT && n == sizeof(m.report) &&
			 verified(&m, n, m.report.session, m.report.seq, &s_stream.report_seq, &from)) {
			m.report.text[sizeof(m.report.text) - 1] = 0;
			printable(m.report.text);
			log_line("PS2: %s", m.report.text);
		} else if (m.h.type == PM_STOP && n == sizeof(m.stop) &&
			   verified(&m, n, m.stop.session, m.stop.seq, &s_stream.input_seq, &from))
			end_stream("Stream ended by the PS2");
	}
	end_stream("Host shutting down");
	return 0;
}

const char *server_start(enum source source, int audio, const char *bind_to)
{
	struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(PM_PORT)};
	DWORD timeout = 250, n;
	BOOL off = FALSE;
	int size = 1 << 20;
	WSADATA wsa;

	InitializeCriticalSection(&s_lock);
	s_source = source;
	s_audio_on = audio;
	if (WSAStartup(MAKEWORD(2, 2), &wsa))
		return "Windows networking is not available.";
	gethostname(s_name, sizeof(s_name));
	s_name[sizeof(s_name) - 1] = 0;
	printable(s_name);
	if (bind_to)
		inet_pton(AF_INET, bind_to, &addr.sin_addr);
	s_sock = socket(AF_INET, SOCK_DGRAM, 0);
	setsockopt(s_sock, SOL_SOCKET, SO_SNDBUF, (char *)&size, sizeof(size));
	setsockopt(s_sock, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
	/* Otherwise recvfrom() fails after every packet to a console that is gone. */
	WSAIoctl(s_sock, SIO_UDP_CONNRESET, &off, sizeof(off), NULL, 0, &n, NULL, NULL);
	if (bind(s_sock, (struct sockaddr *)&addr, sizeof(addr)))
		return "UDP port 48100 is in use. Is PS2-EmotionStream already running?";
	s_running = 1;
	s_thread = CreateThread(NULL, 0, server_thread, NULL, 0, NULL);
	return NULL;
}

void server_state(struct server_state *out)
{
	struct stream *s = &s_stream;

	memset(out, 0, sizeof(*out));
	EnterCriticalSection(&s_lock);
	out->pairing = s_pairing.active && s_pairing.status == PM_PAIR_PENDING;
	strcpy(out->pairing_name, s_pairing.name);
	out->streaming = s->active;
	if (s->active) {
		inet_ntop(AF_INET, &s->addr.sin_addr, out->client, sizeof(out->client));
		out->width = s->cfg.width;
		out->height = s->cfg.height;
		out->fps = s->cfg.fps;
		out->kbps = s->cfg.kbps;
		out->sent_mbps = s->mbps;
		out->decode_us = s->decode_us;
		out->lost = s->lost;
		memcpy(out->pad, s->pad, sizeof(out->pad));
		out->input_flags = input_flags();
	}
	LeaveCriticalSection(&s_lock);
}

void server_stop(void)
{
	s_running = 0;
	WaitForSingleObject(s_thread, INFINITE);
	closesocket(s_sock);
}

/* Conversation with the host: discovery, pairing, starting a stream, and
   everything that goes over the socket while streaming. Portable: the same
   code is built for the PS2 and, by tests/, for the PC. */
#ifndef PM_SESSION_H
#define PM_SESSION_H

#include "proto.h"
#include "rx.h"

/* Provided by the platform. */
uint32_t plat_ms(void);
void plat_random(uint8_t *out, int len);
void plat_audio(const uint8_t *pcm, uint32_t len); /* called from session_pump */
void plat_ready(void); /* a picture can be decoded; called from session_direct */
uint32_t plat_looked(void); /* when everything that had arrived was last passed on */
void plat_look(void); /* do that as soon as possible, and then let session_pump() return */

struct host {
	uint32_t ip; /* network byte order */
	char name[PM_NAME_LEN];
};

struct stream_config {
	uint16_t width, height, kbps;
	uint8_t fps, app, audio, wide, flags;
};

struct session {
	int sock;
	uint32_t ip;
	uint32_t id;
	uint8_t key[32]; /* for this session only */
	uint32_t input_seq, nack_seq;
	uint32_t audio_seq;
	uint32_t last_packet_ms;
	volatile int ended;
	volatile uint8_t rumble[4];
	volatile uint16_t aspect;             /* see struct pm_video */
	struct pm_status status;              /* last one received */
	volatile uint32_t status_ms, rtt_ms;  /* when it came, and the input round trip */
	uint32_t input_ms[128];               /* when each input was sent */
	volatile uint32_t packets, bytes;
	struct rx rx;
	volatile int rx_busy; /* only one thread at a time */
};

enum { SESSION_OK = 0, SESSION_NOT_PAIRED = 1, SESSION_BUSY = 2, SESSION_FAILED = 3, SESSION_TIMEOUT = 4, SESSION_CANCELLED = 5 };

/* Return nonzero from a wait callback to cancel. Called every few milliseconds. */
typedef int (*wait_fn)(void *arg);

int session_socket(void);

/* Ask the network for hosts for `ms` milliseconds. Returns how many answered.
   Cancelling only ends it sooner. */
int session_discover(int sock, struct host *hosts, int max, uint32_t ms, wait_fn wait, void *arg);

/* The number the user has to type on the host. */
uint32_t session_pin(const uint8_t key[16]);
int session_pair(int sock, uint32_t ip, const uint8_t key[16], const char *name, wait_fn wait, void *arg);

/* First step of connecting: proves the host knows us and lists its apps. */
int session_hello(int sock, uint32_t ip, const uint8_t key[16], struct pm_challenge *reply, wait_fn wait, void *arg);

/* Second step. On success `s` is ready for session_pump(). */
int session_start(struct session *s, int sock, uint32_t ip, const uint8_t key[16],
		  const struct pm_challenge *challenge, const struct stream_config *cfg,
		  uint8_t *rx_memory, wait_fn wait, void *arg);

/* Receive and handle packets for up to `wait_ms` when none are waiting.
   Returns the number of video frames that became ready. */
int session_pump(struct session *s, int wait_ms);

/* The next picture for the decoder, or NULL. It may still be arriving, see rx_arrived(). */
struct rx_slot *session_take(struct session *s);

/* Takes a packet of the picture as soon as it arrives, in whatever thread that is,
   without the detour through session_pump(). */
enum { SESSION_NOT_DIRECT, SESSION_TAKEN, SESSION_INCOMPLETE /* some of the picture is lost, have session_pump() see to it */ };
int session_direct(const uint8_t *data, uint32_t len, uint32_t ip, uint16_t port);

void session_input(struct session *s, const struct pm_pad pad[2], uint32_t decode_us);
void session_report(struct session *s, const char *text);
void session_stop(struct session *s);

#endif

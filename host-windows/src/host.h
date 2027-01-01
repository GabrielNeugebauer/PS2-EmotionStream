/* PS2-EmotionStream host for Windows. One process, one stream at a time.

   main.c     window, command line
   server.c   protocol: pairing, starting, retransmission (see docs/PROTOCOL.md)
   video.c    frame pacing and MPEG-2 encoding
   capture.c  screen capture: Desktop Duplication, with GDI as a fallback
   audio.c    sound capture (WASAPI loopback)
   input.c    virtual Xbox 360 controllers (ViGEmBus) and mouse
   config.c   config.ini */
#ifndef PM_HOST_H
#define PM_HOST_H

#ifndef UNICODE
#define UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <stdint.h>

#include "proto.h"

void log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2))); /* any thread */
double now(void); /* seconds */
void sleep_until(double when); /* to well under a millisecond */

/* ---- config.c ---- */

struct app {
	char name[PM_NAME_LEN];
	WCHAR command[512]; /* empty for the desktop */
};

void config_init(const WCHAR *path); /* NULL for the default one */
const WCHAR *config_path(void);
int config_apps(struct app *apps, int max);
int config_key(const uint8_t id[8], uint8_t key[16]); /* returns 0 if unknown */
void config_pair(const uint8_t id[8], const uint8_t key[16], const char *name);
int config_int(const WCHAR *name, int fallback);
void config_set_int(const WCHAR *name, int value);

/* ---- capture.c ---- */

enum source { SOURCE_SCREEN, SOURCE_GDI, SOURCE_TEST, SOURCE_SPEED };

struct monitor {
	HMONITOR handle;
	RECT rect;
	WCHAR label[64];
};
int list_monitors(struct monitor *m, int max); /* the primary one comes first */

struct capture;
struct AVFrame;
struct capture *capture_open(enum source source, int monitor, int width, int height);
/* Waits up to `ms` for the picture to change. Returns 1 if it did, 0 if not,
   -1 if capturing has to be opened again (resolution changed, UAC prompt...). */
int capture_wait(struct capture *c, int ms);
/* Scales the latest picture into an I420 frame. Returns 0 on failure. */
int capture_read(struct capture *c, struct AVFrame *frame);
int capture_aspect(const struct capture *c); /* times 1000; 0 to fill the TV */
const char *capture_name(const struct capture *c);
void capture_close(struct capture *c);

/* ---- video.c ---- */

struct video;
/* `input` is what input_tag was when the picture was taken. */
typedef void (*frame_fn)(void *arg, const uint8_t *data, int size, int key, int aspect, int input);
struct video *video_start(enum source source, int monitor, int width, int height, int fps, int kbps, frame_fn fn, void *arg);
void video_force_key(struct video *v);
void video_stop(struct video *v);

/* ---- audio.c ---- */

typedef void (*audio_fn)(void *arg, const int16_t *pcm, int bytes);
struct audio;
struct audio *audio_start(int test, audio_fn fn, void *arg);
void audio_stop(struct audio *a);

/* ---- input.c ---- */

extern volatile uint8_t input_tag; /* for pm_video.input */
void input_open(void);
void input_update(int port, const struct pm_pad *pad);
void input_rumble(uint8_t out[4]);
int input_flags(void); /* PM_STATUS_* */
int input_driver(void); /* is ViGEmBus there? Cheap enough to ask every few seconds */
void input_close(void);
const char *button_names(char *out, int size, unsigned buttons);

/* ---- server.c ---- */

struct server_state {
	int pairing; /* somebody is waiting for a PIN to be typed */
	char pairing_name[PM_NAME_LEN];
	int streaming;
	char client[32];
	int width, height, fps, kbps;
	double sent_mbps;
	uint32_t decode_us, lost;
	struct pm_pad pad[2];
	int input_flags;
};

/* Returns NULL or what went wrong. */
const char *server_start(enum source source, int audio, const char *bind_to);
void server_state(struct server_state *out);
int server_enter_pin(const char *text); /* returns 1 if it was right */
void server_stop(void);

#endif

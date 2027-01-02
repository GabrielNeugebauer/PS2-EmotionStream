/* Wire format shared by the PS2 client and the PC host. See docs/PROTOCOL.md.
   Everything is little-endian, one message per UDP datagram. */
#ifndef PM_PROTO_H
#define PM_PROTO_H

#include <stdint.h>

#ifndef PM_PORT /* tests may need another one */
#define PM_PORT 48100
#endif
#define PM_VERSION 1

enum {
	/* client to host */
	PM_DISCOVER = 0x01,
	PM_PAIR = 0x02,
	PM_HELLO = 0x03,
	PM_START = 0x04,
	PM_INPUT = 0x05,
	PM_NACK = 0x06,
	PM_STOP = 0x07,
	PM_REPORT = 0x08,
	/* host to client */
	PM_ANNOUNCE = 0x81,
	PM_PAIR_RESULT = 0x82,
	PM_CHALLENGE = 0x83,
	PM_STARTED = 0x84,
	PM_VIDEO = 0x85,
	PM_AUDIO = 0x86,
	PM_END = 0x87,
	PM_STATUS = 0x88,
};

#define PM_NAME_LEN 24
#define PM_MAX_APPS 32
#define PM_VIDEO_PAYLOAD 1408 /* every fragment but the last is this long */
#define PM_MAX_FRAGS 256
#define PM_MAX_PACKET 1472
#define PM_MAC_LEN 8

struct pm_header {
	uint8_t magic[2]; /* "PM" */
	uint8_t version;
	uint8_t type;
};

struct pm_pair {
	struct pm_header h;
	uint8_t key[16];
	char name[PM_NAME_LEN];
};

struct pm_hello {
	struct pm_header h;
	uint8_t client_id[8]; /* SHA-256(key), truncated */
	uint8_t client_nonce[16];
};

#define PM_START_FIT 1  /* fill the frame; the client restores the proportions */
#define PM_START_TEST 2 /* send the test picture instead of the screen */

struct pm_start {
	struct pm_header h;
	uint8_t client_id[8];
	uint8_t client_nonce[16];
	uint16_t width, height;
	uint16_t kbps;
	uint8_t fps;
	uint8_t app;
	uint8_t audio;
	uint8_t wide; /* the TV shows a 16:9 picture */
	uint8_t flags;
	uint8_t reserved;
	uint8_t mac[16]; /* HMAC(key, host nonce | all of the above) */
};

#define PM_PAD_CONNECTED 1
#define PM_PAD_ANALOG 2
#define PM_PAD_ARROWS 4 /* the D-pad is to work as arrow keys, and not as part of the controller */

struct pm_pad {
	uint8_t flags;
	uint8_t l2, r2; /* pressure */
	uint8_t reserved;
	uint16_t buttons; /* libpad bit order, 1 = pressed */
	uint8_t lx, ly, rx, ry;
	uint8_t reserved2[2];
};

struct pm_input {
	struct pm_header h;
	uint32_t session;
	uint32_t seq;
	struct pm_pad pad[2];
	uint32_t decode_us;
	uint32_t frames_lost;
	uint8_t mac[PM_MAC_LEN];
};

#define PM_NACK_IDR 1   /* send a keyframe, the reference frames are gone */
#define PM_NACK_WHOLE 2 /* nothing of this frame arrived */

struct pm_nack {
	struct pm_header h;
	uint32_t session;
	uint32_t seq;
	uint32_t frame;
	uint8_t flags;
	uint8_t reserved[3];
	uint32_t missing[PM_MAX_FRAGS / 32];
	uint8_t mac[PM_MAC_LEN];
};

struct pm_stop {
	struct pm_header h;
	uint32_t session;
	uint32_t seq;
	uint8_t mac[PM_MAC_LEN];
};

/* A line of text for the host's log. */
struct pm_report {
	struct pm_header h;
	uint32_t session;
	uint32_t seq;
	char text[108];
	uint8_t mac[PM_MAC_LEN];
};

struct pm_announce {
	struct pm_header h;
	char name[PM_NAME_LEN];
};

enum { PM_PAIR_PENDING = 0, PM_PAIR_OK = 1, PM_PAIR_DENIED = 2 };

struct pm_pair_result {
	struct pm_header h;
	uint8_t status;
	uint8_t reserved[3];
};

enum { PM_OK = 0, PM_NOT_PAIRED = 1, PM_BUSY = 2, PM_FAILED = 3 };

struct pm_challenge {
	struct pm_header h;
	uint8_t status;
	uint8_t napps;
	uint8_t reserved[2];
	uint8_t client_nonce[16]; /* echoed, to match the request */
	uint8_t host_nonce[16];
	char apps[PM_MAX_APPS][PM_NAME_LEN];
};

struct pm_started {
	struct pm_header h;
	uint8_t status;
	uint8_t reserved[3];
	uint8_t client_nonce[16];
	uint32_t session;
};

#define PM_VIDEO_KEY 1

struct pm_video {
	struct pm_header h;
	uint32_t session;
	uint32_t frame;
	uint16_t frag, nfrags;
	uint32_t size; /* of the whole frame */
	uint8_t flags;
	uint8_t input; /* the last INPUT before the picture was taken: seq % 128 + 128, or 0 */
	uint8_t rumble[4]; /* pad 1 small, large, pad 2 small, large */
	uint16_t aspect; /* width / height of the original picture * 1000; 0: show as is */
	uint32_t sum; /* Adler-32 of the header up to here, then the payload */
};

struct pm_audio {
	struct pm_header h;
	uint32_t session;
	uint32_t seq;
	uint32_t sum;
	/* 48 kHz stereo signed 16-bit PCM follows */
};

struct pm_end {
	struct pm_header h;
	uint32_t session;
};

/* What became of the input. Sent about ten times a second while streaming. */
#define PM_STATUS_PAD(port) (1 << (port))   /* virtual controller is plugged in */
#define PM_STATUS_MOUSE(port) (4 << (port)) /* this controller moves the mouse */
#define PM_STATUS_BROKEN 16                 /* cannot create virtual controllers */
#define PM_STATUS_NO_DRIVER 32              /* ...because ViGEmBus is not installed */

#define PM_STATUS_DOUBLED 64                /* another program made arrow keys of the D-pad; blocked */

struct pm_status {
	struct pm_header h;
	uint32_t session;
	uint32_t seq; /* of the last input message */
	uint8_t flags;
	uint8_t reserved[3];
	uint16_t buttons[2]; /* as received */
};

_Static_assert(sizeof(struct pm_pad) == 12, "pm_pad");
_Static_assert(sizeof(struct pm_input) == 52, "pm_input");
_Static_assert(sizeof(struct pm_nack) == 60, "pm_nack");
_Static_assert(sizeof(struct pm_start) == 56, "pm_start");
_Static_assert(sizeof(struct pm_video) == 32, "pm_video");
_Static_assert(sizeof(struct pm_audio) == 16, "pm_audio");
_Static_assert(sizeof(struct pm_report) == 128, "pm_report");
_Static_assert(sizeof(struct pm_status) == 20, "pm_status");
_Static_assert(sizeof(struct pm_challenge) == 40 + PM_MAX_APPS * PM_NAME_LEN, "pm_challenge");

#endif

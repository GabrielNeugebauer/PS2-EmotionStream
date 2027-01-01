/* Display and MPEG-2 decoding. Main thread only, except video_vsync_sema. */
#ifndef PM_VIDEO_H
#define PM_VIDEO_H

#include <tamtypes.h>

#define UI_W 320
#define UI_H 224

/* Colours of the UI layer, which has one byte per pixel. */
enum { COL_NONE, COL_BACK, COL_BAR, COL_DIM, COL_TEXT, COL_TITLE, COL_BAD, COL_GLASS };

/* How the picture is laid out on the TV. */
#define FIT_MIN 70
#define FIT_SHIFT 32
struct video_fit {
	int tv43;      /* the TV is 4:3, not 16:9 */
	int fill;      /* stretch over the whole screen instead of keeping the proportions */
	int w, h;      /* size in percent, for TVs that cut off the edges */
	int x, y;      /* position, in pixels and lines */
};

/* Signalled on every vertical blank, for the input thread. */
extern int video_vsync_sema;

int video_init(void);
void video_max(int *w, int *h); /* the largest picture that can be shown */
int video_refresh(void);

/* Decode one complete MPEG-2 frame. `data` must be 64-byte aligned.
   With show = 0 it only updates the reference frame, which is quicker.
   Pictures too large to show are decoded all the same. */
int video_decode(const u8 *data, u32 size, int show);

/* `aspect` is that of the original picture times 1000, or 0 if the picture is
   to cover the whole screen. May be called at any time. */
void video_set_fit(const struct video_fit *fit, int aspect);

/* Upload a 320x224 canvas as the UI layer. */
void video_set_ui(const u8 *canvas);

/* Compose the next screen and show it at the next vertical blank. */
void video_present(int show_video, int show_ui);

#endif

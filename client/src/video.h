/* Display and MPEG-2 decoding. Main thread only, except video_vsync_sema. */
#ifndef PM_VIDEO_H
#define PM_VIDEO_H

#include <tamtypes.h>

/* What the console sends to the TV. 1080i needs component cables or an HDMI
   adapter; the normal signal works with everything. */
enum video_mode { VIDEO_1080I = 1, VIDEO_SD };

/* The screen in pixels. Menus are drawn one to one. */
#define UI_MAX_W 960
#define UI_MAX_H 540
extern int video_ui_w, video_ui_h;

/* A pixel of the UI layer: what is behind (UI_GROUND), what is drawn on it (enum color),
   and how much of the pixel that covers, from 0 to 7. */
enum ground { ON_SCREEN, ON_PANEL, ON_SELECT, ON_TRACK };
enum color { COL_TEXT, COL_DIM, COL_TITLE, COL_BAD, COL_GOOD, COL_PANEL, COL_SELECT, COL_PINK };
#define UI_PIXEL(ground, color, cover) ((ground) << 6 | (color) << 3 | (cover))

/* How the picture is laid out on the TV. */
#define FIT_MIN 70
#define FIT_SHIFT 32
struct video_fit {
	int tv43;      /* the TV is 4:3, not 16:9 */
	int fill;      /* stretch over the whole screen instead of keeping the proportions */
	int w, h;      /* size in percent, for TVs that cut off the edges */
	int x, y;      /* position, in pixels and lines */
};

/* Signalled on every vertical blank. */
extern int video_vsync_sema;

int video_init(enum video_mode mode);
void video_set_mode(enum video_mode mode);
int video_refresh(void); /* of the current mode, in Hz */
int video_fits(int w, int h); /* can pictures of this size be shown? */

/* Decode one complete MPEG-2 frame. `data` must be 64-byte aligned.
   With show = 0 it only serves as a reference for the next ones.
   Pictures too large to show are decoded all the same.

   If `wait` is not NULL, the picture may still be arriving, past the data cache. `wait`
   returns when at least `slices` begin in what is there, or all of it is, and how many
   bytes that are, or -1 to give up. `waited` says whether it took any time. */
typedef int (*video_wait)(void *arg, int slices, int *waited);
int video_decode(const u8 *data, u32 size, int show, video_wait wait, void *arg);

/* `aspect` is that of the original picture times 1000, or 0 if the picture is
   to cover the whole screen. May be called at any time. */
void video_set_fit(const struct video_fit *fit, int aspect);

/* What video_present() shows with show_ui: a menu, which covers the whole screen and has
   a moving background, or a box of `w` x `h` pixels in the top left corner, which goes over the
   video. `w` is a multiple of 16. The canvas must be 64-byte aligned, without gaps
   between its rows. */
#define UI_BOX_W 640
#define UI_BOX_H 192
#define UI_BOX_X 48
#define UI_BOX_Y 36
void video_set_menu(const u8 *canvas);
void video_set_box(const u8 *canvas, int w, int h);

/* In cpu_ticks(). */
struct video_timing {
	u32 done;   /* when enough is drawn to show it; this may be a little later than now */
	u32 first;  /* how long the GS took until then */
	u32 draw;   /* how long it takes for everything, which is not the time of the CPU */
	u32 waited; /* how much of the time went by because the last one was not visible yet */
	u32 vsync;  /* the vertical blank before the one that will show it */
};

/* Compose the next screen and show it at the next vertical blank. `timing` may be NULL. */
void video_present(int show_video, int show_ui, struct video_timing *timing);

/* How many screens the TV got while the GS was still busy with the lower part. */
extern volatile u32 video_early;

#endif

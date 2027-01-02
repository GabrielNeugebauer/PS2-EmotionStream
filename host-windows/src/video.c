/* Decides when a picture is taken and encodes it. */
#include "host.h"

#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>

/* The desktop only delivers pictures when something changes. Repeating the last
   one keeps the picture sharpening and rumble flowing. */
#define IDLE_MS 50

struct video {
	enum source source;
	int monitor, width, height, fps, kbps;
	frame_fn fn;
	void *arg;
	HANDLE thread, started;
	int ok;
	volatile int running;
	volatile LONG want_key;
	int input; /* see frame_fn */
	struct capture *capture;
	AVCodecContext *enc;
	AVFrame *frame;
	AVPacket *packet;
	double read, encode; /* seconds in all, for the log */
	int count;
};

static int open_encoder(struct video *v)
{
	const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO);
	AVCodecContext *c = v->enc = avcodec_alloc_context3(codec);
	SYSTEM_INFO system;

	c->width = v->width;
	c->height = v->height;
	c->pix_fmt = AV_PIX_FMT_YUV420P;
	c->time_base = (AVRational){1, v->fps};
	c->framerate = (AVRational){v->fps, 1};
	c->gop_size = v->fps * 2;
	c->max_b_frames = 0;
	c->flags |= AV_CODEC_FLAG_LOW_DELAY; /* removes a frame of delay */
	/* Each thread does a part of the same picture, which adds no delay. Leave the game
	   at least half of the processor. */
	GetSystemInfo(&system);
	c->thread_type = FF_THREAD_SLICE;
	c->thread_count = max(1, min(4, (int)system.dwNumberOfProcessors / 2));
	/* The small rate control buffer (two frames' worth) keeps frame sizes, and
	   so transmission times, even. */
	c->bit_rate = c->rc_max_rate = v->kbps * 1000;
	c->rc_buffer_size = max(v->kbps * 2000 / v->fps, 300000);
	if (avcodec_open2(c, codec, NULL) < 0)
		return 0;
	v->packet = av_packet_alloc();
	v->frame = av_frame_alloc();
	v->frame->format = c->pix_fmt;
	v->frame->width = v->width;
	v->frame->height = v->height;
	return av_frame_get_buffer(v->frame, 0) >= 0;
}

static void encode(struct video *v, int64_t pts)
{
	double start = now();

	v->frame->pts = pts;
	v->frame->pict_type = InterlockedExchange(&v->want_key, 0) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
	if (avcodec_send_frame(v->enc, v->frame) < 0)
		return;
	while (avcodec_receive_packet(v->enc, v->packet) >= 0) {
		v->encode += now() - start;
		v->count++;
		v->fn(v->arg, v->packet->data, v->packet->size, !!(v->packet->flags & AV_PKT_FLAG_KEY),
		      v->capture ? capture_aspect(v->capture) : 0, v->input);
		av_packet_unref(v->packet);
	}
}

static DWORD WINAPI video_thread(void *arg)
{
	struct video *v = arg;
	double interval = 1.0 / v->fps, due;
	int have = 0;
	int64_t pts = 0;

	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
	v->capture = capture_open(v->source, v->monitor, v->width, v->height);
	if (!v->capture && v->source == SOURCE_SCREEN) {
		log_line("Desktop Duplication is not available (error %08lx), using GDI", GetLastError());
		v->source = SOURCE_GDI;
		v->capture = capture_open(v->source, v->monitor, v->width, v->height);
	}
	v->ok = v->capture && open_encoder(v);
	if (v->ok)
		log_line("Picture source: %s", capture_name(v->capture));
	SetEvent(v->started);
	if (!v->ok)
		return 0;

	due = now();
	while (v->running) {
		int changed = v->capture ? capture_wait(v->capture, IDLE_MS) : 0;
		double early, t;

		v->input = input_tag;
		if (changed < 0 || !v->capture) {
			/* Another resolution, a game going full screen, a UAC prompt or the
			   lock screen. Keep sending the last picture until it is over. */
			capture_close(v->capture);
			v->capture = capture_open(v->source, v->monitor, v->width, v->height);
			if (!v->capture)
				Sleep(IDLE_MS);
			changed = 0;
		}
		/* Half a frame early is fine, or jitter would cost whole frames. */
		early = due - interval / 2;
		if (early > now()) {
			sleep_until(early);
			if (v->capture && v->source == SOURCE_SCREEN && capture_wait(v->capture, 0) > 0) {
				changed = 1;
				v->input = input_tag;
			}
		}
		t = now();
		due = max(due + interval, t + interval / 2);
		if (changed > 0 && av_frame_make_writable(v->frame) >= 0 && capture_read(v->capture, v->frame))
			have = 1;
		v->read += now() - t;
		if (have)
			encode(v, pts++);
	}
	return 0;
}

struct video *video_start(enum source source, int monitor, int width, int height, int fps, int kbps, frame_fn fn, void *arg)
{
	struct video *v = calloc(1, sizeof(*v));

	v->source = source;
	v->monitor = monitor;
	v->width = width;
	v->height = height;
	v->fps = fps;
	v->kbps = kbps;
	v->fn = fn;
	v->arg = arg;
	v->running = 1;
	v->started = CreateEventW(NULL, TRUE, FALSE, NULL);
	v->thread = CreateThread(NULL, 0, video_thread, v, 0, NULL);
	WaitForSingleObject(v->started, INFINITE);
	if (v->ok)
		return v;
	video_stop(v);
	return NULL;
}

void video_force_key(struct video *v)
{
	InterlockedExchange(&v->want_key, 1);
}

void video_stop(struct video *v)
{
	if (!v)
		return;
	v->running = 0;
	WaitForSingleObject(v->thread, INFINITE);
	CloseHandle(v->thread);
	CloseHandle(v->started);
	if (v->count)
		log_line("PC: reading a picture took %.1f ms, encoding it %.1f ms with %d threads",
			 v->read * 1000 / v->count, v->encode * 1000 / v->count, v->enc->thread_count);
	capture_close(v->capture);
	avcodec_free_context(&v->enc);
	av_frame_free(&v->frame);
	av_packet_free(&v->packet);
	free(v);
}

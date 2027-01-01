/* 48 kHz stereo PCM playback with bounded latency. */
#ifndef PM_AUDIO_H
#define PM_AUDIO_H

int audio_init(void);
/* plat_audio() from session.h queues sound; these bracket a stream. */
void audio_start(void);
void audio_stop(void);

#endif

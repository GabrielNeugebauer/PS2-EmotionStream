/*
# _____     ___ ____     ___ ____
#  ____|   |    ____|   |        | |____|
# |     ___|   |____ ___|    ____| |    \    PS2DEV Open Source Project.
#-----------------------------------------------------------------------
# Copyright (c) 2006-2007 Eugene Plotnikov <e-plotnikov@operamail.com>
# Licenced under Academic Free License version 2.0
# Review ps2sdk README & LICENSE files for further details.
*/

/**
 * @file
 * MPEG decoding functions.
 */

#ifndef __LIBMPEG_H__
#define __LIBMPEG_H__

#include <tamtypes.h>

#define MPEG_CHROMA_FORMAT_420 1
#define MPEG_CHROMA_FORMAT_422 2
#define MPEG_CHROMA_FORMAT_444 3

#define MPEG_PROFILE_422        133
#define MPEG_PROFILE_SIMPLE       5
#define MPEG_PROFILE_MAIN_        4
#define MPEG_PROFILE_SNR_SCALABLE 3
#define MPEG_PROFILE_SPT_SCALABLE 2
#define MPEG_PROFILE_HIGH         1

#define MPEG_LEVEL_MAIN      8
#define MPEG_LEVEL_LOW      12
#define MPEG_LEVEL_HIGH1440  6
#define MPEG_LEVEL_HIGH      4

#define MPEG_VIDEO_FORMAT_COMPONENT 0
#define MPEG_VIDEO_FORMAT_PAL       1
#define MPEG_VIDEO_FORMAT_NTSC      2
#define MPEG_VIDEO_FORMAT_SECAM     3
#define MPEG_VIDEO_FORMAT_MAC       4
#define MPEG_VIDEO_FORMAT_UNSPEC    5

typedef struct MPEGSequenceInfo {
	int m_Width;
	int m_Height;
	int m_FrameCnt;
	int m_Profile;
	int m_Level;
	int m_ChromaFmt;
	int m_VideoFmt;
	int m_fEOF;
	int m_MSPerFrame;
} MPEGSequenceInfo;

#ifdef __cplusplus
extern "C" {
#endif

extern void MPEG_Initialize(int (*apDataCB)(void *userdata), void *apDataCBParam, void *(*apInitCB)(void *userdata, MPEGSequenceInfo *si), void *apInitCBParam, s64 *apCurPTS);

/* PS2-EmotionStream: MPEG_Picture() is gone. It returned the previous picture so
   that B-pictures can be reordered, which costs one frame of latency. These decode
   exactly one access unit and return that same picture; B-pictures, field pictures
   and field prediction are not supported. */

/** Forget any unread input. Call before queueing a new access unit. */
extern void MPEG_BeginAccessUnit(void);

/** Decode the queued access unit.
 * @return 1 on success, 0 if the unit was damaged or not decodable. */
extern int MPEG_DecodeAccessUnit(void);

/** The picture that was decoded last, or with next = 1 the one that the next
 * picture will overwrite. Macroblocks from left to right and top to bottom, 384
 * bytes each: 16x16 Y, 8x8 Cb, 8x8 Cr. Not in the data cache. */
extern const void *MPEG_Frame(int next);

/** CPU cycles spent on the last access unit. m_Wait is time the CPU had nothing
 * to do because the IPU was still busy, m_Motion is motion compensation on the
 * CPU. The rest of m_Total is parsing. */
typedef struct {
	u32 m_Total, m_Wait, m_Motion;
	u32 m_Starved; /* waiting in the function of MPEG_SetGate(), not in m_Total */
} MPEGTimes;
extern const MPEGTimes *MPEG_LastTimes(void);

/* PS2-EmotionStream: what reading the next bits from IPU_TOP turned out to be like. */
typedef struct {
	int m_fTrusted;                     /* it is being used */
	u32 m_Blocks;                       /* that were compared; of these there were: */
	u32 m_Early, m_Wrong;               /* bits before the IPU was idle, right and wrong ones */
	u32 m_Stale, m_Late;                /* still those of the block before; not there when idle */
} MPEGTopCheck;
extern const MPEGTopCheck *MPEG_TopCheck(void);

/** Have this called about every so many CPU cycles while a picture is decoded. */
extern void MPEG_SetBreak(void (*apFunc)(void), u32 aCycles);

/** Have this called now and then while a picture is decoded. The first `rows` rows of
 * macroblocks of `frame` are complete and in memory. */
extern void MPEG_SetProgress(void (*apFunc)(const void *frame, int rows));

/** Have this called before every slice of a picture, which are counted from 1. It returns
 * once all of it is on its way to the IPU: 1 at once, 2 after waiting, 0 to give up. */
extern void MPEG_SetGate(int (*apFunc)(int slice));

/** For measurements: leave out everything that the CPU does after parsing, which
 * tells how long the IPU needs. The pictures are garbage from then on. */
extern void MPEG_SkipMotion(int skip);

#ifdef __cplusplus
}
#endif

#endif /* __LIBMPEG_H__ */

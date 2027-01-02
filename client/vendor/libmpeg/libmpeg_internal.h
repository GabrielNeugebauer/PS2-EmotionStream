/*
# _____     ___ ____     ___ ____
#  ____|   |    ____|   |        | |____|
# |     ___|   |____ ___|    ____| |    \    PS2DEV Open Source Project.
#-----------------------------------------------------------------------
# Copyright (c) 2006 Eugene Plotnikov <e-plotnikov@operamail.com>
# Licenced under Academic Free License version 2.0
# Review ps2sdk README & LICENSE files for further details.
*/

/**
 * @file
 * MPEG decoding internal functions.
 */

#ifndef __libmpeg_internal_H
#define __libmpeg_internal_H

#include <libmpeg.h>

#define TRACE0()                                          \
    do {                                                  \
        printf("%s:%d\n", __PRETTY_FUNCTION__, __LINE__); \
    } while (0)
#define TRACE1(val)                                                             \
    do {                                                                        \
        printf("%s:%d %s == %08x\n", __PRETTY_FUNCTION__, __LINE__, #val, val); \
    } while (0)

#define GET_MACRO(_0, _1, _2, NAME, ...) NAME
#define TRACE(...)                       GET_MACRO(_0, ##__VA_ARGS__, TRACE2, TRACE1, TRACE0)(__VA_ARGS__)

#define _MPEG_PT_I 1
#define _MPEG_PT_P 2
#define _MPEG_PT_B 3
#define _MPEG_PT_D 4

#define _MPEG_PS_TOP_FIELD    1
#define _MPEG_PS_BOTTOM_FIELD 2
#define _MPEG_PS_FRAME        3

#define _MPEG_MBT_INTRA           1
#define _MPEG_MBT_PATTERN         2
#define _MPEG_MBT_MOTION_BACKWARD 4
#define _MPEG_MBT_MOTION_FORWARD  8
#define _MPEG_MBT_QUANT           16

#define _MPEG_MC_FIELD 1
#define _MPEG_MC_FRAME 2
#define _MPEG_MC_16X8  2
#define _MPEG_MC_DMV   3

#define _MPEG_MV_FIELD 0
#define _MPEG_MV_FRAME 1

#define _MPEG_CODE_PIC_START 0x00000100
#define _MPEG_CODE_SLICE_MIN 0x00000101
#define _MPEG_CODE_SLICE_MAX 0x000001AF
#define _MPEG_CODE_USER_DATA 0x000001B2
#define _MPEG_CODE_SEQ_HDR   0x000001B3
#define _MPEG_CODE_EXTENSION 0x000001B5
#define _MPEG_CODE_SEQ_END   0x000001B7
#define _MPEG_CODE_GRP_START 0x000001B8

#define _MPEG_XID_0         0
#define _MPEG_XID_SEQUENCE  1
#define _MPEG_XID_DISPLAY   2
#define _MPEG_XID_QMATRIX   3
#define _MPEG_XID_COPYRIGHT 4
#define _MPEG_XID_SCALABLE  5
#define _MPEG_XID_6         6
#define _MPEG_XID_PIC_DSP   7
#define _MPEG_XID_PIC_COD   8
#define _MPEG_XID_PIC_SSC   9
#define _MPEG_XID_PIC_TSC   10

typedef struct _MPEGMBXY
{
    unsigned char m_X;
    unsigned char m_Y;
} _MPEGMBXY;

typedef struct _MPEGMacroBlock8
{
    unsigned char m_Y[16][16];
    unsigned char m_Cb[8][8];
    unsigned char m_Cr[8][8];
} _MPEGMacroBlock8;

/* PS2-EmotionStream: see libmpeg_mc.S. */
typedef void (*_MPEGMCOp)(const u8 *src, u8 *dst, const s16 *diff, int x, int rows, int rows_below);

typedef struct _MPEGMotions
{
    /* in the scratchpad */
    s16 *m_pSPRBlk; /* from the IPU */
    u8 *m_pSPRMC;   /* four macroblocks of the previous picture */
    u8 *m_pSPROut;  /* the result */
    enum { MC_NOTHING, MC_INTRA, MC_MOTION } m_What;
    struct
    {
        _MPEGMCOp m_Op;
        const u8 *m_pSrc;
        int m_X, m_Rows, m_RowsBelow;
    } m_Luma, m_Chroma;
    void *m_pDst; /* where the result goes after the scratchpad */
} _MPEGMotions;

/* PS2-EmotionStream: this many macroblocks can be at different stages. Each has
   its place in the scratchpad. */
#define MC_SLOTS 5
#define MC_SPR(slot, offset) ((void *)(0x70000000 + (slot) * 0xA80 + (offset)))
#define MC_SPR_BLK 0     /* from the IPU, 16 bits */
#define MC_SPR_REF 0x300 /* four macroblocks of the previous picture */
#define MC_SPR_OUT 0x900 /* the result */

typedef struct _MPEGContext
{
    MPEGSequenceInfo m_SI;
    s64 m_FwdPTS;
    s64 m_BckPTS;
    int m_MBWidth;
    int m_MBHeight;
    void *m_pFrameArena;
    _MPEGMacroBlock8 *m_pFwdFrame;
    _MPEGMacroBlock8 *m_pBckFrame;
    _MPEGMacroBlock8 *m_pCurFrame;
    _MPEGMBXY *m_pMBXY;
    int m_FRCode;
    int m_MBStride;
    int m_MBCount;
    int m_fProgSeq;
    int m_fMPEG2;
    int m_fRepFF;
    int m_fTopFF;
    int m_fFPFrmDCT;
    int m_fConsMV;
    int m_fSecField;
    int m_fError;
    int m_fDCRst;
    int m_QScale;
    int m_PictStruct;
    int m_PictCodingType;
    int m_FPFVector;
    int m_FwdFCode;
    int m_FPBVector;
    int m_BckFCode;
    int m_FCode[2][2];
    int m_MCFirst, m_MCCount; /* the oldest one that is not finished, and how many */
    _MPEGMotions m_MC[MC_SLOTS];
    _MPEGMotions *m_pRefMotions; /* whose reference may still be on its way */
    _MPEGMotions *m_pCurMotions;
} _MPEGContext;

extern void _MPEG_Initialize(_MPEGContext *mc, int (*data_cb)(void *userdata), void *cb_user, int *eof_flag);
extern void _MPEG_ResetInput(void);
extern void _MPEG_SetDefQM(int arg0);
extern void _MPEG_SetQM(int iqm);
extern int _MPEG_GetMBAI(void);
extern int _MPEG_GetMBType(void);
extern int _MPEG_GetMotionCode(void);
extern int _MPEG_GetDMVector(void);
extern unsigned int _MPEG_NextStartCode(void);
extern void _MPEG_AlignBits(void);
extern unsigned int _MPEG_GetBits(unsigned int bits);
extern unsigned int _MPEG_ShowBits(unsigned int bits);
extern void _MPEG_SetIDCP(void);
extern void _MPEG_SetQSTIVFAS(void);
extern void _MPEG_SetPCT(unsigned int arg0);
extern void _MPEG_BDEC(int mbi, int dcr, int dt, int qsc, void *spaddr);
extern int _MPEG_WaitBDEC(void);
extern void _MPEG_luma_full_put(const u8 *src, u8 *dst, const s16 *diff, int x, int rows, int rows_below);
extern void _MPEG_luma_full_add(const u8 *src, u8 *dst, const s16 *diff, int x, int rows, int rows_below);
extern void _MPEG_luma_x_put(const u8 *src, u8 *dst, const s16 *diff, int x, int rows, int rows_below);
extern void _MPEG_luma_x_add(const u8 *src, u8 *dst, const s16 *diff, int x, int rows, int rows_below);
extern void _MPEG_luma_y_put(const u8 *src, u8 *dst, const s16 *diff, int x, int rows, int rows_below);
extern void _MPEG_luma_y_add(const u8 *src, u8 *dst, const s16 *diff, int x, int rows, int rows_below);
extern void _MPEG_luma_xy_put(const u8 *src, u8 *dst, const s16 *diff, int x, int rows, int rows_below);
extern void _MPEG_luma_xy_add(const u8 *src, u8 *dst, const s16 *diff, int x, int rows, int rows_below);
extern void _MPEG_chroma_full_put(const u8 *src, u8 *dst, const s16 *diff, int x, int rows, int rows_below);
extern void _MPEG_chroma_full_add(const u8 *src, u8 *dst, const s16 *diff, int x, int rows, int rows_below);
extern void _MPEG_chroma_x_put(const u8 *src, u8 *dst, const s16 *diff, int x, int rows, int rows_below);
extern void _MPEG_chroma_x_add(const u8 *src, u8 *dst, const s16 *diff, int x, int rows, int rows_below);
extern void _MPEG_chroma_y_put(const u8 *src, u8 *dst, const s16 *diff, int x, int rows, int rows_below);
extern void _MPEG_chroma_y_add(const u8 *src, u8 *dst, const s16 *diff, int x, int rows, int rows_below);
extern void _MPEG_chroma_xy_put(const u8 *src, u8 *dst, const s16 *diff, int x, int rows, int rows_below);
extern void _MPEG_chroma_xy_add(const u8 *src, u8 *dst, const s16 *diff, int x, int rows, int rows_below);
extern void _MPEG_intra_put(u8 *dst, const s16 *src);

#endif /* __libmpeg_internal_H */

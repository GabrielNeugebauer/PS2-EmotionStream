/*
# _____     ___ ____     ___ ____
#  ____|   |    ____|   |        | |____|
# |     ___|   |____ ___|    ____| |    \    PS2DEV Open Source Project.
#-----------------------------------------------------------------------
# Copyright (c) 2006-2007 Eugene Plotnikov <e-plotnikov@operamail.com>
# Licenced under Academic Free License version 2.0
# Review ps2sdk README & LICENSE files for further details.
# Based on refernce software of MSSG
*/

#include <malloc.h>
#include <stdio.h>
#include <string.h>
#include <kernel.h>
#ifndef _EE
// for MIN / MAX macros
#include <sys/param.h>
#endif

#include "libmpeg.h"
#include "ee_regs.h"
#include "libmpeg_internal.h"

/* PS2-EmotionStream: as one unit, so that the small functions which read the
   bitstream are not called but built into the macroblock loop. */
#include "libmpeg_core.c"

static _MPEGContext s_MPEG12Ctx;
static s64 *s_pCurPTS;

/* PS2-EmotionStream: by half a pixel right (1) and down (2), and whether there is
   something to add. */
static const _MPEGMCOp LumaOp[4][2] = {
    {_MPEG_luma_full_put, _MPEG_luma_full_add},
    {_MPEG_luma_x_put, _MPEG_luma_x_add},
    {_MPEG_luma_y_put, _MPEG_luma_y_add},
    {_MPEG_luma_xy_put, _MPEG_luma_xy_add}};

static const _MPEGMCOp ChromaOp[4][2] = {
    {_MPEG_chroma_full_put, _MPEG_chroma_full_add},
    {_MPEG_chroma_x_put, _MPEG_chroma_x_add},
    {_MPEG_chroma_y_put, _MPEG_chroma_y_add},
    {_MPEG_chroma_xy_put, _MPEG_chroma_xy_add}};

static float s_FrameRate[16] = {
    0.0F, ((23.0F * 1000.0F) / 1001.0F),
    24.0F, 25.0F, ((30.0F * 1000.0F) / 1001.0F),
    30.0F, 50.0F, ((60.0F * 1000.0F) / 1001.0F),
    60.0F, 0.0F, 0.0F, 0.0F, 0.0F, 0.0F, 0.0F, 0.0F};

static void *(*_init_cb)(void *userdata, MPEGSequenceInfo *si);
static void *s_pInitCBParam;

static void *_init_seq(void);
static void _destroy_seq(void);

static int _get_hdr(void);

static void _seq_header(void);
static void _gop_header(void);
static void _pic_header(void);
static void _ext_and_ud(void);
static void _ext_unknown(void);
static void _ext_seq(void);
static void _ext_seq_dsp(void);
static void _ext_qnt_mtx(void);
static void _ext_cpy_rgt(void);
static void _ext_seq_scl(void);
static void _ext_pic_dsp(void);
static void _ext_pic_cod(void);
static void _ext_pic_ssc(void);
static void _ext_pic_tsc(void);
static void _xtra_bitinf(void);

static void _mpeg12_picture_data(void);
static int _mpeg12_slice(int aMBAMax);
static int _mpeg12_dec_mb(int *apMBType, int *apMotionType, int aPMV[2][2][2], int aMVFS[2][2], int aDMVector[2]);

void MPEG_Initialize(
    int (*apDataCB)(void *userdata), void *apDataCBParam,
    void *(*apInitCB)(void *userdata, MPEGSequenceInfo *si), void *apInitCBParam,
    s64 *apCurPTS)
{
    memset(&s_MPEG12Ctx, 0, sizeof(s_MPEG12Ctx));

    _MPEG_Initialize(&s_MPEG12Ctx, apDataCB, apDataCBParam, &s_MPEG12Ctx.m_SI.m_fEOF);

    _init_cb       = apInitCB;
    s_pInitCBParam = apInitCBParam;
    s_pCurPTS      = apCurPTS;

    s_MPEG12Ctx.m_SI.m_FrameCnt  = 0;
    s_MPEG12Ctx.m_SI.m_fEOF      = 0;
    s_MPEG12Ctx.m_SI.m_Profile   = -1;
    s_MPEG12Ctx.m_SI.m_Level     = -1;
    s_MPEG12Ctx.m_SI.m_ChromaFmt = MPEG_CHROMA_FORMAT_420;
    s_MPEG12Ctx.m_SI.m_VideoFmt  = MPEG_VIDEO_FORMAT_UNSPEC;
    s_MPEG12Ctx.m_fMPEG2         = 0;

    for (int i = 0; i < MC_SLOTS; i++) {
        _MPEGMotions *lpMotions = &s_MPEG12Ctx.m_MC[i];

        lpMotions->m_pSPRBlk = MC_SPR(i, MC_SPR_BLK);
        lpMotions->m_pSPRMC  = MC_SPR(i, MC_SPR_REF);
        lpMotions->m_pSPROut = MC_SPR(i, MC_SPR_OUT);
    }
}

void MPEG_BeginAccessUnit(void)
{
    _MPEG_ResetInput();
}

/* PS2-EmotionStream: where the time goes, in CPU cycles. */
static MPEGTimes s_Times;
static int s_SkipMotion;

static inline u32 _cycles(void)
{
    u32 lCount;
    __asm__ __volatile__("mfc0 %0, $9" : "=r"(lCount));
    return lCount;
}

const MPEGTimes *MPEG_LastTimes(void)
{
    return &s_Times;
}

static void (*s_pBreak)(void);
static u32 s_BreakCycles, s_LastBreak;

void MPEG_SetBreak(void (*apFunc)(void), u32 aCycles)
{
    s_pBreak      = apFunc;
    s_BreakCycles = aCycles;
}

static void (*s_pProgress)(const void *, int);

void MPEG_SetProgress(void (*apFunc)(const void *, int))
{
    s_pProgress = apFunc;
}

static int (*s_pGate)(int);

void MPEG_SetGate(int (*apFunc)(int))
{
    s_pGate = apFunc;
}

/* Returns whether to go on. */
static inline int _gate(int aSlice)
{
    u32 lTime = _cycles();
    int lGo   = s_pGate ? s_pGate(aSlice) : 1;

    if (lGo != 1) {
        s_LastBreak = _cycles(); /* others had their turn */
        s_Times.m_Starved += s_LastBreak - lTime;
    }
    if (!lGo)
        s_MPEG12Ctx.m_SI.m_fEOF = 1;
    return lGo;
}

void MPEG_SkipMotion(int afSkip)
{
    s_SkipMotion = afSkip;
}

const void *MPEG_Frame(int afNext)
{
    return afNext ? s_MPEG12Ctx.m_pFwdFrame : s_MPEG12Ctx.m_pBckFrame;
}

const MPEGTopCheck *MPEG_TopCheck(void)
{
    return &s_TopCheck;
}

int MPEG_DecodeAccessUnit(void)
{
    int lOK;
    u32 lStart = _cycles();

    s_LastBreak = lStart;

    memset(&s_Times, 0, sizeof(s_Times));

    if (!_get_hdr())
        return 0;
    if (s_MPEG12Ctx.m_PictCodingType != _MPEG_PT_I && s_MPEG12Ctx.m_PictCodingType != _MPEG_PT_P)
        return 0;
    if ((s_MPEG12Ctx.m_PictStruct != _MPEG_PS_FRAME || !s_MPEG12Ctx.m_fFPFrmDCT) && s_MPEG12Ctx.m_fMPEG2)
        return 0;
    if (((s_MPEG12Ctx.m_SI.m_Width + 15) >> 4) != s_MPEG12Ctx.m_MBWidth ||
        ((s_MPEG12Ctx.m_SI.m_Height + 15) >> 4) != s_MPEG12Ctx.m_MBHeight || !s_MPEG12Ctx.m_pFrameArena) {
        if (s_MPEG12Ctx.m_PictCodingType != _MPEG_PT_I || s_MPEG12Ctx.m_SI.m_Width <= 0 || s_MPEG12Ctx.m_SI.m_Height <= 0)
            return 0;
        if (!_init_seq())
            return 0;
    }

    s_MPEG12Ctx.m_fSecField = 0;
    _mpeg12_picture_data();
    lOK = !s_MPEG12Ctx.m_SI.m_fEOF;

    s_Times.m_Total = _cycles() - lStart - s_Times.m_Starved;
    return lOK;
}

static void *_init_seq(void)
{
    int lMBWidth, lMBHeight;
    char *pA;

    if (!s_MPEG12Ctx.m_fMPEG2) {
        s_MPEG12Ctx.m_fProgSeq   = 1;
        s_MPEG12Ctx.m_PictStruct = _MPEG_PS_FRAME;
        s_MPEG12Ctx.m_fFPFrmDCT  = 1;
    }

    lMBWidth = (s_MPEG12Ctx.m_SI.m_Width + 15) / 16;
    if (s_MPEG12Ctx.m_fMPEG2 && !s_MPEG12Ctx.m_fProgSeq) {
        lMBHeight = 2 * ((s_MPEG12Ctx.m_SI.m_Height + 31) / 32);
    } else {
        lMBHeight = (s_MPEG12Ctx.m_SI.m_Height + 15) / 16;
    }

    if (lMBWidth != s_MPEG12Ctx.m_MBWidth || lMBHeight != s_MPEG12Ctx.m_MBHeight) {
        unsigned int lAllocSize;
        int i, lSize;

        if (s_MPEG12Ctx.m_pFwdFrame)
            _destroy_seq();

        s_MPEG12Ctx.m_MBWidth     = lMBWidth;
        s_MPEG12Ctx.m_MBHeight    = lMBHeight;
        s_MPEG12Ctx.m_SI.m_Width  = lMBWidth << 4;
        s_MPEG12Ctx.m_SI.m_Height = lMBHeight << 4;

        s_MPEG12Ctx.m_MBStride = lMBWidth * sizeof(_MPEGMacroBlock8);

        lSize = lMBWidth * (lMBHeight + 1) * sizeof(_MPEGMacroBlock8) + sizeof(_MPEGMacroBlock8);

        s_MPEG12Ctx.m_MBCount = s_MPEG12Ctx.m_MBWidth * s_MPEG12Ctx.m_MBHeight;

        lAllocSize = (lSize * 2) + (s_MPEG12Ctx.m_MBCount * sizeof(_MPEGMBXY));

        pA = memalign(64, lAllocSize);
        if (!pA) {
            s_MPEG12Ctx.m_pFrameArena = NULL;
            /* PS2-EmotionStream: or the next keyframe would believe that there is one. */
            s_MPEG12Ctx.m_MBWidth = s_MPEG12Ctx.m_MBHeight = 0;
            return NULL;
        }
        /* The frames are only touched uncached or by DMA from here on. */
        memset(pA, 0, lAllocSize);
        SyncDCache(pA, pA + lAllocSize);

        s_MPEG12Ctx.m_pFrameArena = pA;
        s_MPEG12Ctx.m_pFwdFrame   = (_MPEGMacroBlock8 *)pA;
        pA += lSize;
        s_MPEG12Ctx.m_pBckFrame = (_MPEGMacroBlock8 *)pA;
        pA += lSize;
        s_MPEG12Ctx.m_pMBXY = (_MPEGMBXY *)pA;

        for (i = 0; i < s_MPEG12Ctx.m_MBCount; ++i) {
            s_MPEG12Ctx.m_pMBXY[i].m_X = i % lMBWidth;
            s_MPEG12Ctx.m_pMBXY[i].m_Y = i / lMBWidth;
        }
    }

    return _init_cb(s_pInitCBParam, &s_MPEG12Ctx.m_SI);
}

static void _destroy_seq(void)
{
    if (s_MPEG12Ctx.m_pFrameArena) {
        free(s_MPEG12Ctx.m_pFrameArena);
        s_MPEG12Ctx.m_pFrameArena = NULL;
        s_MPEG12Ctx.m_pBckFrame = NULL;
        s_MPEG12Ctx.m_pFwdFrame = NULL;
        s_MPEG12Ctx.m_pMBXY     = NULL;
    }

    s_MPEG12Ctx.m_MBWidth  = 0;
    s_MPEG12Ctx.m_MBHeight = 0;
}

/*
 * decode headers from one input stream
 * until an End of Sequence or picture start code
 * is found
 */
static int _get_hdr(void)
{
    while (1) {
        unsigned int lCode = _MPEG_NextStartCode();
        _MPEG_GetBits(32);

        switch (lCode) {
            case _MPEG_CODE_SEQ_HDR:
                _seq_header();
                break;
            case _MPEG_CODE_GRP_START:
                _gop_header();
                break;
            case _MPEG_CODE_PIC_START:
                _pic_header();
                return 1;
            case _MPEG_CODE_SEQ_END:
                return 0;
        }
    }
}

static void _seq_header(void)
{
    s_MPEG12Ctx.m_SI.m_Width  = _MPEG_GetBits(12);
    s_MPEG12Ctx.m_SI.m_Height = _MPEG_GetBits(12);

    _MPEG_GetBits(4); /* aspect_ratio_information    */
    s_MPEG12Ctx.m_SI.m_MSPerFrame = (int)((1000.0F / s_FrameRate[s_MPEG12Ctx.m_FRCode = _MPEG_GetBits(4)]) + 0.5F);
    _MPEG_GetBits(18); /* bit_rate_value              */
    _MPEG_GetBits(1);  /* marker_bit                  */
    _MPEG_GetBits(10); /* vbv_buffer_size             */
    _MPEG_GetBits(1);  /* constrained_parameters_flag */

    if (_MPEG_GetBits(1))
        _MPEG_SetQM(0);
    else
        _MPEG_SetDefQM(0);

    if (_MPEG_GetBits(1))
        _MPEG_SetQM(1);
    else
        _MPEG_SetDefQM(1);

    _ext_and_ud();
}

static void _gop_header(void)
{
#ifdef _DEBUG
    _MPEG_GetBits(1); /* drop_flag   */
    _MPEG_GetBits(5); /* hour        */
    _MPEG_GetBits(6); /* minute      */
    _MPEG_GetBits(1); /* marker_bit  */
    _MPEG_GetBits(6); /* sec         */
    _MPEG_GetBits(6); /* frame       */
    _MPEG_GetBits(1); /* closed_gop  */
    _MPEG_GetBits(1); /* broken_link */
#else
    _MPEG_GetBits(27);
#endif /* _DEBUG */
    _ext_and_ud();
}

static void _pic_header(void)
{
    unsigned int lPicCT;

    _MPEG_GetBits(10); /* temporal_reference */
    lPicCT = _MPEG_GetBits(3);
    _MPEG_GetBits(16); /* vbv_delay          */

    if (lPicCT == _MPEG_PT_P || lPicCT == _MPEG_PT_B) {
        s_MPEG12Ctx.m_FPFVector = _MPEG_GetBits(1);
        s_MPEG12Ctx.m_FwdFCode  = _MPEG_GetBits(3);
    }

    if (lPicCT == _MPEG_PT_B) {
        s_MPEG12Ctx.m_FPBVector = _MPEG_GetBits(1);
        s_MPEG12Ctx.m_BckFCode  = _MPEG_GetBits(3);
    }

    _xtra_bitinf();
    _ext_and_ud();

    _MPEG_SetPCT(s_MPEG12Ctx.m_PictCodingType = lPicCT);
}

static void _ext_and_ud(void)
{
    int lCode, lXID;
    lCode = _MPEG_NextStartCode();

    while (lCode == _MPEG_CODE_EXTENSION || lCode == _MPEG_CODE_USER_DATA) {
        if (lCode == _MPEG_CODE_EXTENSION) {
            _MPEG_GetBits(32);
            lXID = _MPEG_GetBits(4);

            switch (lXID) {
                case _MPEG_XID_0:
                    _ext_unknown();
                    break;
                case _MPEG_XID_SEQUENCE:
                    _ext_seq();
                    break;
                case _MPEG_XID_DISPLAY:
                    _ext_seq_dsp();
                    break;
                case _MPEG_XID_QMATRIX:
                    _ext_qnt_mtx();
                    break;
                case _MPEG_XID_COPYRIGHT:
                    _ext_cpy_rgt();
                    break;
                case _MPEG_XID_SCALABLE:
                    _ext_seq_scl();
                    break;
                case _MPEG_XID_6:
                    _ext_unknown();
                    break;
                case _MPEG_XID_PIC_DSP:
                    _ext_pic_dsp();
                    break;
                case _MPEG_XID_PIC_COD:
                    _ext_pic_cod();
                    break;
                case _MPEG_XID_PIC_SSC:
                    _ext_pic_ssc();
                    break;
                case _MPEG_XID_PIC_TSC:
                    _ext_pic_tsc();
                    break;
            }

            lCode = _MPEG_NextStartCode();
        } else {
            _MPEG_GetBits(32);
            lCode = _MPEG_NextStartCode();
        }
    }
}

static void _ext_unknown(void) {}

static void _ext_seq(void)
{
    int lHSzX;
    int lVSzX;
    int lProfLevel;
    int lFRXn, lFRXd;

    s_MPEG12Ctx.m_fMPEG2 = 1;

    *R_EE_IPU_CTRL &= 0xFF7FFFFF;

    lProfLevel                   = _MPEG_GetBits(8);
    s_MPEG12Ctx.m_fProgSeq       = _MPEG_GetBits(1);
    s_MPEG12Ctx.m_SI.m_ChromaFmt = _MPEG_GetBits(2);
    lHSzX                        = _MPEG_GetBits(2);
    lVSzX                        = _MPEG_GetBits(2);
#ifdef _DEBUG
    _MPEG_GetBits(12); /* bit_rate_extension        */
    _MPEG_GetBits(1);  /* marker_bit                */
    _MPEG_GetBits(8);  /* vbv_buffer_size_extension */
    _MPEG_GetBits(1);  /* low_delay                 */
    lFRXn = _MPEG_GetBits(2);
    lFRXd = _MPEG_GetBits(5);
#else
    _MPEG_GetBits(22);
    lFRXn = _MPEG_GetBits(2);
    lFRXd = _MPEG_GetBits(5);
#endif /* _DEBUG */
    s_MPEG12Ctx.m_SI.m_MSPerFrame = (int)((1000.0F / (s_FrameRate[s_MPEG12Ctx.m_FRCode] * ((lFRXn + 1.0F) / (lFRXd + 1.0F)))) + 0.5F);

    if ((lProfLevel >> 7) & 1) {
        if ((lProfLevel & 15) == 5) {
            s_MPEG12Ctx.m_SI.m_Profile = MPEG_PROFILE_422;
            s_MPEG12Ctx.m_SI.m_Level   = MPEG_LEVEL_MAIN;
        } else {
            s_MPEG12Ctx.m_SI.m_Profile = s_MPEG12Ctx.m_SI.m_Level = -1;
        }
    } else {
        s_MPEG12Ctx.m_SI.m_Profile = lProfLevel >> 4;
        s_MPEG12Ctx.m_SI.m_Level   = lProfLevel & 0xF;
    }

    s_MPEG12Ctx.m_SI.m_Width  = (lHSzX << 12) | (s_MPEG12Ctx.m_SI.m_Width & 0x0FFF);
    s_MPEG12Ctx.m_SI.m_Height = (lVSzX << 12) | (s_MPEG12Ctx.m_SI.m_Height & 0x0FFF);
}


static void _ext_seq_dsp(void)
{
    s_MPEG12Ctx.m_SI.m_VideoFmt = _MPEG_GetBits(3);

    if (_MPEG_GetBits(1)) { /* color_description */
#ifdef _DEBUG
        _MPEG_GetBits(8); /* color_primaries          */
        _MPEG_GetBits(8); /* transfer_characteristics */
        _MPEG_GetBits(8); /* matrix_coefficients      */
#else
        _MPEG_GetBits(24);
#endif /* _DEBUG */
    }
#ifdef _DEBUG
    _MPEG_GetBits(14); /* display_horizontal_size */
    _MPEG_GetBits(1);  /* marker_bit              */
    _MPEG_GetBits(14); /* display_vertical_size   */
#else
    _MPEG_GetBits(29);
#endif /* _DEBUG */
}

static void _ext_qnt_mtx(void)
{
    int i;

    if (_MPEG_GetBits(1))
        _MPEG_SetQM(0);

    if (_MPEG_GetBits(1))
        _MPEG_SetQM(1);

    if (_MPEG_GetBits(1)) {
        for (i = 0; i < 16; ++i)
            _MPEG_GetBits(32);
    }

    if (_MPEG_GetBits(1)) {
        for (i = 0; i < 16; ++i)
            _MPEG_GetBits(32);
    }
}

static void _ext_cpy_rgt(void)
{
#ifdef _DEBUG
    _MPEG_GetBits(1);  /* copyright_flag       */
    _MPEG_GetBits(8);  /* copyright_identifier */
    _MPEG_GetBits(1);  /* original_or_copy     */
    _MPEG_GetBits(7);  /* reserved_data        */
    _MPEG_GetBits(1);  /* marker_bit           */
    _MPEG_GetBits(20); /* copyright_number_1   */
    _MPEG_GetBits(1);  /* marker_bit           */
    _MPEG_GetBits(22); /* copyright_number_2   */
    _MPEG_GetBits(1);  /* marker_bit           */
    _MPEG_GetBits(22); /* copyright_number_3   */
#else
    _MPEG_GetBits(32);
    _MPEG_GetBits(32);
    _MPEG_GetBits(20);
#endif /* _DEBUG */
}

static void _ext_seq_scl(void) {}

static void _ext_pic_dsp(void)
{
    int i;
    int lnFCO;

    if (s_MPEG12Ctx.m_fProgSeq) {
        if (s_MPEG12Ctx.m_fRepFF)
            lnFCO = s_MPEG12Ctx.m_fTopFF ? 3 : 2;
        else
            lnFCO = 1;
    } else {
        if (s_MPEG12Ctx.m_PictStruct != _MPEG_PS_FRAME)
            lnFCO = 1;
        else
            lnFCO = s_MPEG12Ctx.m_fRepFF ? 3 : 2;
    }


    for (i = 0; i < lnFCO; ++i) {
        _MPEG_GetBits(16); /* frame_center_horizontal_offset[ i ] */
        _MPEG_GetBits(1);  /* marker_bit                          */
        _MPEG_GetBits(16); /* frame_center_vertical_offset [ i ]  */
        _MPEG_GetBits(1);  /* marker_bit                          */
    }
}

static void _ext_pic_cod(void)
{

    s_MPEG12Ctx.m_FCode[0][0] = _MPEG_GetBits(4);
    s_MPEG12Ctx.m_FCode[0][1] = _MPEG_GetBits(4);
    s_MPEG12Ctx.m_FCode[1][0] = _MPEG_GetBits(4);
    s_MPEG12Ctx.m_FCode[1][1] = _MPEG_GetBits(4);
    _MPEG_SetIDCP();
    s_MPEG12Ctx.m_PictStruct = _MPEG_GetBits(2);
    s_MPEG12Ctx.m_fTopFF     = _MPEG_GetBits(1);
    s_MPEG12Ctx.m_fFPFrmDCT  = _MPEG_GetBits(1);
    s_MPEG12Ctx.m_fConsMV    = _MPEG_GetBits(1);
    _MPEG_SetQSTIVFAS();
    s_MPEG12Ctx.m_fRepFF = _MPEG_GetBits(1);
#ifdef _DEBUG
    _MPEG_GetBits(1); /* chroma_420_type   */
    _MPEG_GetBits(1); /* progressive_frame */
#else
    _MPEG_GetBits(2);
#endif                      /* _DEBUG */
    if (_MPEG_GetBits(1)) { /* composite_display_flag */
#ifdef _DEBUG
        _MPEG_GetBits(1); /* v_axis            */
        _MPEG_GetBits(3); /* field_sequence    */
        _MPEG_GetBits(1); /* sub_carrier       */
        _MPEG_GetBits(7); /* burst_amplitude   */
        _MPEG_GetBits(8); /* sub_carrier_phase */
#else
        _MPEG_GetBits(20);
#endif /* _DEBUG */
    }
}

static void _ext_pic_ssc(void) {}


static void _ext_pic_tsc(void) {}

static void _xtra_bitinf(void)
{
    while (_MPEG_GetBits(1))
        _MPEG_GetBits(8);
}

static int s_Simple; /* _simple_dec_mb() is enough for this picture */

/* PS2-EmotionStream: finishes the oldest macroblock. It must be complete, apart
   from the reference. */
static void _mc_run(void)
{
    _MPEGMotions *lpMotions = &s_MPEG12Ctx.m_MC[s_MPEG12Ctx.m_MCFirst];

    /* It may be this one. If there is another on its way, this one is complete. */
    if (!s_BDECPending)
        _ipu_finish_block();

    if (s_MPEG12Ctx.m_pRefMotions == lpMotions) {
        _dma_to_spr_wait();
        s_MPEG12Ctx.m_pRefMotions = NULL;
    }
    if (!s_SkipMotion) {
        u8 *lpOut = lpMotions->m_pSPROut;
        s16 *lpBlk = lpMotions->m_pSPRBlk;

        if (lpMotions->m_What == MC_MOTION) {
            lpMotions->m_Luma.m_Op(lpMotions->m_Luma.m_pSrc, lpOut, lpBlk, lpMotions->m_Luma.m_X,
                                   lpMotions->m_Luma.m_Rows, lpMotions->m_Luma.m_RowsBelow);
            lpMotions->m_Chroma.m_Op(lpMotions->m_Chroma.m_pSrc, lpOut + 256, lpBlk + 256, lpMotions->m_Chroma.m_X,
                                     lpMotions->m_Chroma.m_Rows, lpMotions->m_Chroma.m_RowsBelow);
        } else if (lpMotions->m_What == MC_INTRA) {
            _MPEG_intra_put(lpOut, lpBlk);
        }
        _dma_from_spr(lpOut, lpMotions->m_pDst);
    }
    if (++s_MPEG12Ctx.m_MCFirst == MC_SLOTS)
        s_MPEG12Ctx.m_MCFirst = 0;
    --s_MPEG12Ctx.m_MCCount;
}

/* PS2-EmotionStream: while the IPU is busy with the newest macroblock, the CPU
   catches up with the others. But once the IPU is done, it gets something to do
   first: it is often the slower one, and there is room for some to wait. */
static inline void _mc_catch_up(void)
{
    int lReady = s_MPEG12Ctx.m_MCCount - s_BDECPending;
    u32 lTime  = _cycles();

    while (lReady > 0 && (s_MPEG12Ctx.m_MCCount == MC_SLOTS || _ipu_busy_with_block())) {
        _mc_run();
        --lReady;
    }
    s_Times.m_Motion += _cycles() - lTime;
}

/* Decode all macroblocks of the current picture */
static void _mpeg12_picture_data(void)
{
    int lMBAMax = s_MPEG12Ctx.m_MBWidth * s_MPEG12Ctx.m_MBHeight;
    _MPEGMacroBlock8 *lpMB = s_MPEG12Ctx.m_pFwdFrame;
    int lSlice = 0;
    u32 lTime;

    s_MPEG12Ctx.m_pFwdFrame = s_MPEG12Ctx.m_pBckFrame;
    s_MPEG12Ctx.m_pBckFrame = lpMB;
    s_MPEG12Ctx.m_pCurFrame = lpMB;

    s_MPEG12Ctx.m_MCFirst = s_MPEG12Ctx.m_MCCount = 0;
    s_MPEG12Ctx.m_pRefMotions = NULL;
    s_Simple = s_MPEG12Ctx.m_fMPEG2 && s_MPEG12Ctx.m_PictStruct == _MPEG_PS_FRAME && s_MPEG12Ctx.m_fFPFrmDCT && !s_MPEG12Ctx.m_fConsMV;

    while (_gate(++lSlice) && _mpeg12_slice(lMBAMax) >= 0) {
        if (s_pProgress && s_MPEG12Ctx.m_MCCount && s_MPEG12Ctx.m_PictStruct == _MPEG_PS_FRAME) {
            /* The one before the oldest in the queue may still be on its way to the memory. */
            int lDone = (_MPEGMacroBlock8 *)s_MPEG12Ctx.m_MC[s_MPEG12Ctx.m_MCFirst].m_pDst - s_MPEG12Ctx.m_pCurFrame - 1;

            if (lDone > 0)
                s_pProgress(s_MPEG12Ctx.m_pCurFrame, lDone / s_MPEG12Ctx.m_MBWidth);
        }
        if (s_pBreak && _cycles() - s_LastBreak > s_BreakCycles) {
            s_pBreak();
            s_LastBreak = _cycles();
        }
    }

    if (_MPEG_WaitBDEC())
        _ipu_finish();
    lTime = _cycles();
    while (s_MPEG12Ctx.m_MCCount)
        _mc_run();
    _dma_from_spr_wait();
    s_Times.m_Motion += _cycles() - lTime;
    if (s_pProgress && s_MPEG12Ctx.m_PictStruct == _MPEG_PS_FRAME)
        s_pProgress(s_MPEG12Ctx.m_pCurFrame, s_MPEG12Ctx.m_MBHeight);
}

/* calculate motion vector component */
/* ISO/IEC 13818-2 section 7.6.3.1: Decoding the motion vectors */
static void _mpeg12_decode_motion_vector(int *apPred, int aRSize, int aMotionCode,
                                         int aMotionResidual, int aFullPelVector)
{
    int lLim = 16 << aRSize;
    int lVec = aFullPelVector ? *apPred >> 1 : *apPred;

    if (aMotionCode > 0) {
        lVec += ((aMotionCode - 1) << aRSize) + aMotionResidual + 1;

        if (lVec >= lLim)
            lVec -= lLim + lLim;

    } else if (aMotionCode < 0) {
        lVec -= ((-aMotionCode - 1) << aRSize) + aMotionResidual + 1;

        if (lVec < -lLim)
            lVec += lLim + lLim;
    }

    *apPred = aFullPelVector ? lVec << 1 : lVec;
}

/* get and decode motion vector and differential motion vector
   for one prediction */
static void _mpeg12_motion_vector(int *apPMV, int *apDMVector, int aHRSize,
                                  int aVRSize, int aDMV, int aMVScale, int aFullPelVector)
{
    int lMotionCode;
    int lMotionResidual;

    /* horizontal component */
    lMotionCode     = _MPEG_GetMotionCode();
    lMotionResidual = aHRSize && lMotionCode ? _MPEG_GetBits(aHRSize) : 0;

    _mpeg12_decode_motion_vector(&apPMV[0], aHRSize, lMotionCode, lMotionResidual, aFullPelVector);

    if (aDMV)
        apDMVector[0] = _MPEG_GetDMVector();

    s_MPEG12Ctx.m_fError = lMotionCode == -32768;

    /* vertical component */
    lMotionCode     = _MPEG_GetMotionCode();
    lMotionResidual = aVRSize && lMotionCode ? _MPEG_GetBits(aVRSize) : 0;

    if (aMVScale)
        apPMV[1] >>= 1;

    _mpeg12_decode_motion_vector(&apPMV[1], aVRSize, lMotionCode, lMotionResidual, aFullPelVector);

    if (aMVScale)
        apPMV[1] <<= 1;

    if (aDMV)
        apDMVector[1] = _MPEG_GetDMVector();

    s_MPEG12Ctx.m_fError = lMotionCode == -32768;
}

static void _mpeg12_motion_vectors(
    int aPMV[2][2][2], int aDMVector[2], int aMVFS[2][2], int aS, int anMV,
    int aMVFmt, int aHRSize, int aVRSize, int aDMV, int aMVScale)
{
    if (anMV == 1) {
        if (aMVFmt == _MPEG_MV_FIELD && !aDMV)
            aMVFS[1][aS] = aMVFS[0][aS] = _MPEG_GetBits(1);

        _mpeg12_motion_vector(aPMV[0][aS], aDMVector, aHRSize, aVRSize, aDMV, aMVScale, 0);

        aPMV[1][aS][0] = aPMV[0][aS][0];
        aPMV[1][aS][1] = aPMV[0][aS][1];
    } else {
        aMVFS[0][aS] = _MPEG_GetBits(1);
        _mpeg12_motion_vector(aPMV[0][aS], aDMVector, aHRSize, aVRSize, aDMV, aMVScale, 0);

        aMVFS[1][aS] = _MPEG_GetBits(1);
        _mpeg12_motion_vector(aPMV[1][aS], aDMVector, aHRSize, aVRSize, aDMV, aMVScale, 0);
    }
}

static int _mpeg12_dec_mb(
    int *apMBType, int *apMotionType,
    int aPMV[2][2][2], int aMVFS[2][2], int aDMVector[2])
{

    int lMBType;
    int lDMV;
    int lMVScale;
    int lnMV;
    int lMVFmt;
    int lDCType;
    int lMotionType;
    int lfIntra;

    lMotionType = 0;
    lMBType     = _MPEG_GetMBType();

    if (!lMBType)
        return 0;

    lfIntra = lMBType & _MPEG_MBT_INTRA;

    if (lMBType & (_MPEG_MBT_MOTION_FORWARD | _MPEG_MBT_MOTION_BACKWARD)) {

        if (s_MPEG12Ctx.m_PictStruct == _MPEG_PS_FRAME)
            lMotionType = s_MPEG12Ctx.m_fFPFrmDCT ? _MPEG_MC_FRAME : _MPEG_GetBits(2);
        else
            lMotionType = _MPEG_GetBits(2);

    } else if (lfIntra && s_MPEG12Ctx.m_fConsMV)
        lMotionType = (s_MPEG12Ctx.m_PictStruct == _MPEG_PS_FRAME) ? _MPEG_MC_FRAME : _MPEG_MC_FIELD;

    if (s_MPEG12Ctx.m_PictStruct == _MPEG_PS_FRAME) {
        lnMV   = lMotionType == _MPEG_MC_FIELD ? 2 : 1;
        lMVFmt = lMotionType == _MPEG_MC_FRAME ? _MPEG_MV_FRAME : _MPEG_MV_FIELD;
    } else {
        lnMV   = (lMotionType == _MPEG_MC_16X8) ? 2 : 1;
        lMVFmt = _MPEG_MV_FIELD;
    }

    lDMV     = lMotionType == _MPEG_MC_DMV;
    lMVScale = lMVFmt == _MPEG_MV_FIELD && s_MPEG12Ctx.m_PictStruct == _MPEG_PS_FRAME;
    lDCType  = s_MPEG12Ctx.m_PictStruct == _MPEG_PS_FRAME && !s_MPEG12Ctx.m_fFPFrmDCT && lMBType & (_MPEG_MBT_PATTERN | _MPEG_MBT_INTRA) ? _MPEG_GetBits(1) : 0;

    if (lMBType & _MPEG_MBT_QUANT)
        s_MPEG12Ctx.m_QScale = _MPEG_GetBits(5);

    if ((lMBType & _MPEG_MBT_MOTION_FORWARD) || (lfIntra && s_MPEG12Ctx.m_fConsMV)) {
        if (s_MPEG12Ctx.m_fMPEG2)
            _mpeg12_motion_vectors(aPMV, aDMVector, aMVFS, 0, lnMV, lMVFmt, s_MPEG12Ctx.m_FCode[0][0] - 1, s_MPEG12Ctx.m_FCode[0][1] - 1, lDMV, lMVScale);
        else
            _mpeg12_motion_vector(aPMV[0][0], aDMVector, s_MPEG12Ctx.m_FwdFCode - 1, s_MPEG12Ctx.m_FwdFCode - 1, 0, 0, s_MPEG12Ctx.m_FPFVector);
    }

    if (s_MPEG12Ctx.m_fError)
        return 0;

    if (lMBType & _MPEG_MBT_MOTION_BACKWARD) {
        if (s_MPEG12Ctx.m_fMPEG2)
            _mpeg12_motion_vectors(aPMV, aDMVector, aMVFS, 1, lnMV, lMVFmt, s_MPEG12Ctx.m_FCode[1][0] - 1, s_MPEG12Ctx.m_FCode[1][1] - 1, 0, lMVScale);
        else
            _mpeg12_motion_vector(aPMV[0][1], aDMVector, s_MPEG12Ctx.m_BckFCode - 1, s_MPEG12Ctx.m_BckFCode - 1, 0, 0, s_MPEG12Ctx.m_FPBVector);
    }

    if (s_MPEG12Ctx.m_fError)
        return 0;

    if (lfIntra && s_MPEG12Ctx.m_fConsMV)
        _MPEG_GetBits(1);

    if (lMBType & (_MPEG_MBT_INTRA | _MPEG_MBT_PATTERN))
        _MPEG_BDEC(lfIntra, s_MPEG12Ctx.m_fDCRst, lDCType, s_MPEG12Ctx.m_QScale, s_MPEG12Ctx.m_pCurMotions->m_pSPRBlk);

    s_MPEG12Ctx.m_fDCRst = !lfIntra;

    if (lfIntra && !s_MPEG12Ctx.m_fConsMV) {
        aPMV[0][0][0] = 0;
        aPMV[0][0][1] = 0;
        aPMV[1][0][0] = 0;
        aPMV[1][0][1] = 0;
        aPMV[0][1][0] = 0;
        aPMV[0][1][1] = 0;
        aPMV[1][1][0] = 0;
        aPMV[1][1][1] = 0;
    }

    if ((s_MPEG12Ctx.m_PictCodingType == _MPEG_PT_P) && !(lMBType & (_MPEG_MBT_MOTION_FORWARD | _MPEG_MBT_INTRA))) {
        aPMV[0][0][0] = 0;
        aPMV[0][0][1] = 0;
        aPMV[1][0][0] = 0;
        aPMV[1][0][1] = 0;

        if (s_MPEG12Ctx.m_PictStruct == _MPEG_PS_FRAME) {
            lMotionType = _MPEG_MC_FRAME;
        } else {
            lMotionType = _MPEG_MC_FIELD;
            aMVFS[0][0] = s_MPEG12Ctx.m_PictStruct == _MPEG_PS_BOTTOM_FIELD;
        }
    }

    *apMBType     = lMBType;
    *apMotionType = lMotionType;

    return 1;
}

/* PS2-EmotionStream: one component of a motion vector. Returns the new prediction. */
static inline __attribute__((always_inline)) int _simple_vector(int aPred, int aRSize)
{
    int lCode = _motion_code();
    int lLim  = 16 << aRSize;
    int lSize;

    if (!lCode)
        return aPred;
    if (lCode == -32768) {
        s_MPEG12Ctx.m_fError = 1;
        return aPred;
    }
    lSize = ((lCode < 0 ? -lCode : lCode) - 1) << aRSize;
    if (aRSize) {
        _ipu_need_bits(aRSize);
        lSize += s_LocalBits >> (32 - aRSize);
        _ipu_drop_bits(aRSize);
    }
    ++lSize;
    if (lCode > 0) {
        aPred += lSize;
        return aPred >= lLim ? aPred - 2 * lLim : aPred;
    }
    aPred -= lSize;
    return aPred < -lLim ? aPred + 2 * lLim : aPred;
}

/* PS2-EmotionStream: _mpeg12_dec_mb() for what encoders for this program send:
   whole frames, without anything for interlaced pictures. The IPU has nothing to do
   until this has started the next block. */
static inline __attribute__((always_inline)) int _simple_dec_mb(int *apMBType, int aPMV[2][2][2])
{
    int lMBType = _mb_type();
    int lfIntra = lMBType & _MPEG_MBT_INTRA;

    if (!lMBType)
        return 0;
    if (lMBType & _MPEG_MBT_QUANT) {
        _ipu_need_bits(5);
        s_MPEG12Ctx.m_QScale = s_LocalBits >> 27;
        _ipu_drop_bits(5);
    }
    if (lMBType & _MPEG_MBT_MOTION_FORWARD) {
        aPMV[0][0][0] = _simple_vector(aPMV[0][0][0], s_MPEG12Ctx.m_FCode[0][0] - 1);
        aPMV[0][0][1] = _simple_vector(aPMV[0][0][1], s_MPEG12Ctx.m_FCode[0][1] - 1);
        if (s_MPEG12Ctx.m_fError)
            return 0;
    } else {
        aPMV[0][0][0] = aPMV[0][0][1] = 0;
    }
    if (lMBType & (_MPEG_MBT_INTRA | _MPEG_MBT_PATTERN))
        _ipu_bdec(lfIntra, s_MPEG12Ctx.m_fDCRst, 0, s_MPEG12Ctx.m_QScale, s_MPEG12Ctx.m_pCurMotions->m_pSPRBlk);
    s_MPEG12Ctx.m_fDCRst = !lfIntra;
    *apMBType            = lMBType;
    return 1;
}

/* PS2-EmotionStream: only whole macroblocks of P pictures are left of this. */
static void _mpeg12_get_ref(_MPEGMotions *apMotions, int aX, int anY, int aDX, int aDY, int afResidual)
{
    int lDXY              = ((aDY & 1) << 1) | (aDX & 1);
    /* PS2-EmotionStream: ISO/IEC 13818-2 section 7.6.3.7: the vector for the
       chrominance is half of this one, rounded towards zero. It was rounded down,
       and so the colours of whatever moved left or up were half a pixel off. They
       left a trail, as the encoder knew nothing about that. */
    int lUVX              = aDX / 2;
    int lUVY              = aDY / 2;
    int lUVXY             = ((lUVY & 1) << 1) | (lUVX & 1);
    int lSrcX             = aX + (aDX >> 1);
    int lSrcY             = anY + (aDY >> 1);
    int lMBX              = lSrcX >> 4;
    int lMBY              = lSrcY >> 4;
    int lUVSrcX, lUVSrcY;
    void *lpSrc;

#ifdef _EE
    __asm__ __volatile__(
        "pnor     $v1, $zero, $zero \n"
        "ld       $v0, %4           \n"
        "pextlw   %0, %3, %2        \n"
        "paddw    $v0, $v0, $v1     \n"
        "pmaxw    %0, %0, $zero     \n"
        "pminw    %0, %0, $v0       \n"
        "dsrl32   %1, %0, 0         \n"
        "sll      %0, %0, 0         \n"
        : "=r"(lMBX), "=r"(lMBY) : "r"(lMBX), "r"(lMBY), "m"(s_MPEG12Ctx.m_MBWidth)
        : "v0", "v1");
#else
    lMBX = MIN(MAX(lMBX, 0), s_MPEG12Ctx.m_MBWidth - 1);
    lMBY = MIN(MAX(lMBY, 0), s_MPEG12Ctx.m_MBWidth - 1);
#endif

    lpSrc = s_MPEG12Ctx.m_pFwdFrame + lMBX + lMBY * s_MPEG12Ctx.m_MBWidth;
    lSrcX &= 15;
    lSrcY &= 15;
    s_MPEG12Ctx.m_pRefMotions = apMotions;

    if (!(lDXY | lUVXY | lSrcX | lSrcY)) {
        if (!afResidual) {
            /* Nothing but a copy, which the DMA can do alone. */
            apMotions->m_What = MC_NOTHING;
            _dma_from_spr_wait(); /* the last result from there */
            _dma_to_spr(lpSrc, apMotions->m_pSPROut, 0x18, 0);
            return;
        }
        _dma_to_spr(lpSrc, apMotions->m_pSPRMC, 0x18, 0);
    } else {
        /* Without vertical motion there is no need for the lower half. */
        _dma_to_spr(lpSrc, apMotions->m_pSPRMC, 0x30, lSrcY | (lDXY & 2) ? s_MPEG12Ctx.m_MBStride : 0);
    }

    /* Half of where the luminance is, and maybe one more: 0 to 8, and 8 down is the
       first line of the macroblock below. */
    lUVSrcX = (lSrcX >> 1) + (lUVX >> 1) - (aDX >> 2);
    lUVSrcY = (lSrcY >> 1) + (lUVY >> 1) - (aDY >> 2);

    apMotions->m_What             = MC_MOTION;
    apMotions->m_Luma.m_Op        = LumaOp[lDXY][afResidual];
    apMotions->m_Luma.m_pSrc      = apMotions->m_pSPRMC + lSrcY * 16;
    apMotions->m_Luma.m_X         = lSrcX;
    apMotions->m_Luma.m_Rows      = 16 - lSrcY;
    apMotions->m_Luma.m_RowsBelow = lSrcY + (lDXY >> 1);

    apMotions->m_Chroma.m_Op        = ChromaOp[lUVXY][afResidual];
    apMotions->m_Chroma.m_pSrc      = apMotions->m_pSPRMC + 256 + (lUVSrcY & 7) * 8 + (lUVSrcY >> 3) * 768;
    apMotions->m_Chroma.m_X         = lUVSrcX;
    apMotions->m_Chroma.m_Rows      = 8 - (lUVSrcY & 7);
    apMotions->m_Chroma.m_RowsBelow = (lUVSrcY & 7) + (lUVXY >> 1);
}

/* Motion compensation */
static void _mpeg2_mc(int aMBA, int aMBType, int aPMV[2][2][2], int aMBAI)
{
    _MPEGMotions *lpMotions = s_MPEG12Ctx.m_pCurMotions;
    int lfResidual          = aMBAI == 1 && (aMBType & _MPEG_MBT_PATTERN) != 0;

    lpMotions->m_pDst = s_MPEG12Ctx.m_pCurFrame + aMBA;

    if (aMBType & _MPEG_MBT_INTRA) {
        lpMotions->m_What = MC_INTRA;
        return;
    }
    _mpeg12_get_ref(lpMotions, s_MPEG12Ctx.m_pMBXY[aMBA].m_X << 4, s_MPEG12Ctx.m_pMBXY[aMBA].m_Y << 4,
                    aPMV[0][0][0], aPMV[0][0][1], lfResidual);
}

/* decode all macroblocks of the current picture */
static int _mpeg12_slice(int aMBAMax)
{
    int lPMV[2][2][2];
    int lMVFS[2][2];
    int lDMVector[2];
    int lMBA, lMBAI, lMBType, lMotionType;
    int retVal;

    s_MPEG12Ctx.m_fError = 0;
    lMBType              = _MPEG_NextStartCode();

    /* only slice headers are allowed in picture_data */
    if (lMBType < _MPEG_CODE_SLICE_MIN || lMBType > _MPEG_CODE_SLICE_MAX)
        return -1;

    _MPEG_GetBits(32);

    s_MPEG12Ctx.m_QScale = _MPEG_GetBits(5);

    if (_MPEG_GetBits(1)) {
        _MPEG_GetBits(8);
        _xtra_bitinf();
    }

    lMBAI = _MPEG_GetMBAI();

    if (lMBAI) {
        lMBA = ((lMBType & 255) - 1) * s_MPEG12Ctx.m_MBWidth + lMBAI - 1;

        lMBAI = s_MPEG12Ctx.m_fDCRst = 1;

        lPMV[0][0][0] = lPMV[0][0][1] = lPMV[1][0][0] = lPMV[1][0][1] = 0;
        lPMV[0][1][0] = lPMV[0][1][1] = lPMV[1][1][0] = lPMV[1][1][1] = 0;
    } else {
        return 0;
    }

    while (1) {
        int lSlot;

        _mc_catch_up();
        lSlot                     = s_MPEG12Ctx.m_MCFirst + s_MPEG12Ctx.m_MCCount;
        s_MPEG12Ctx.m_pCurMotions = &s_MPEG12Ctx.m_MC[lSlot < MC_SLOTS ? lSlot : lSlot - MC_SLOTS];

        u32 lTime = _cycles();
        int lDone = lMBA < aMBAMax && _MPEG_WaitBDEC();
        s_Times.m_Wait += _cycles() - lTime;
        if (!lDone)
            return -1;

        if (!lMBAI && s_BitsBuffered && (s32)s_LocalBits < 0 && !s_MPEG12Ctx.m_fError) {
            _ipu_drop_bits(1); /* by far the most common one: the very next */
            lMBAI = 1;
        } else if (!lMBAI) {
            if (!_MPEG_ShowBits(23) || s_MPEG12Ctx.m_fError) {
            resync:
                s_MPEG12Ctx.m_fError = 0;
                return 0;
            } else {
                lMBAI = _MPEG_GetMBAI();

                if (!lMBAI)
                    goto resync;
            }
        }

        if (lMBA >= aMBAMax)
            return -1;

        if (lMBAI == 1) {
            retVal = s_Simple ? _simple_dec_mb(&lMBType, lPMV) :
                     _mpeg12_dec_mb(&lMBType, &lMotionType, lPMV, lMVFS, lDMVector);

            if (retVal < 0)
                return retVal;

            if (!retVal)
                goto resync;
        } else {
            /* skipped macroblock */
            s_MPEG12Ctx.m_fDCRst = 1;

            if (s_MPEG12Ctx.m_PictCodingType == _MPEG_PT_P) {
                lPMV[0][0][0] = 0;
                lPMV[0][0][1] = 0;
                lPMV[1][0][0] = 0;
                lPMV[1][0][1] = 0;
            }

            if (s_MPEG12Ctx.m_PictStruct == _MPEG_PS_FRAME) {
                lMotionType = _MPEG_MC_FRAME;
            } else {
                lMotionType = _MPEG_MC_FIELD;
                lMVFS[0][0] = s_MPEG12Ctx.m_PictStruct == _MPEG_PS_BOTTOM_FIELD;
                lMVFS[0][1] = s_MPEG12Ctx.m_PictStruct == _MPEG_PS_BOTTOM_FIELD;
            }

            lMBType &= ~_MPEG_MBT_INTRA;
        }

        _mpeg2_mc(lMBA, lMBType, lPMV, lMBAI);
        ++s_MPEG12Ctx.m_MCCount;

        ++lMBA;
        --lMBAI;

        if (lMBA >= aMBAMax)
            return -1;
    }
}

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

#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <kernel.h>
#include <ee_regs.h>
#include <dma_tags.h>

#include "libmpeg.h"
#include "libmpeg_internal.h"

#define READ_ONCE(x)       (*(const volatile typeof(x) *)(&x))
#define WRITE_ONCE(x, val) (*(volatile typeof(x) *)(&x) = (val))

struct IPUState
{
    u32 d4_chcr;
    u32 d4_madr;
    u32 d4_qwc;

    u32 d3_chcr;
    u32 d3_madr;
    u32 d3_qwc;

    u32 ipu_ctrl;
    u32 ipu_bp;
};

static u64 s_DMAPack[4] __attribute__((aligned(64)));
static int (*s_SetDMA_func)(void *userdata);
static void *s_SetDMA_arg;
static struct IPUState s_IPUState;
static int *s_pEOF;
static u32 s_BitsBuffered;
static u32 s_LocalBits;
/* PS2-EmotionStream: bits that were taken from s_LocalBits but which the IPU
   does not know about yet. Every command can skip up to 32 bits before it does
   its work, so this goes along with the next one instead of costing one more. */
static u32 s_Skip;
static int s_BDECPending; /* whether the IPU has finished the block is not known yet */
static int s_D3Pending;   /* nor whether all of it has arrived */
/* PS2-EmotionStream: IPU_TOP has the next 32 bits, and in bit 63 whether they are not
   known yet. So one read tells everything that parsing needs, and maybe before the
   IPU is idle, as it still has to write the end of the block. That is not documented
   well: first compare with what is there once IPU_CTRL says that it is done. */
static u64 s_Top;
static int s_TopValid;
static enum { TOP_UNKNOWN, TOP_TRUSTED, TOP_USELESS } s_TopState;
static int s_TopLooks;              /* at this block */
static int s_TopEarly;              /* there were bits before the IPU was idle: */
static u32 s_TopBits;
static MPEGTopCheck s_TopCheck;
#define R_TOP ((volatile u64 *)0x10002030)
#define TOP_CHECKS 1000
static int s_PCT;

static const u32 s_QmIntra[16] __attribute__((aligned(16))) = {
    0x13101008,
    0x16161310,
    0x16161616,
    0x1B1A181A,
    0x1A1A1B1B,
    0x1B1B1A1A,
    0x1D1D1D1B,
    0x1D222222,
    0x1B1B1D1D,
    0x20201D1D,
    0x26252222,
    0x22232325,
    0x28262623,
    0x30302828,
    0x38382E2E,
    0x5345453A,
};

static const u32 s_QmNonIntra[16] __attribute__((aligned(16))) = {
    0x10101010,
    0x10101010,
    0x10101010,
    0x10101010,
    0x10101010,
    0x10101010,
    0x10101010,
    0x10101010,
    0x10101010,
    0x10101010,
    0x10101010,
    0x10101010,
    0x10101010,
    0x10101010,
    0x10101010,
    0x10101010,
};


#define IPU_CMD_BUSY (1ull << 63)

#define IPU_CTRL_BUSY (1 << 31)
#define IPU_CTRL_RST  (1 << 30)
#define IPU_CTRL_MP1  (1 << 23)
#define IPU_CTRL_ECD  (1 << 14)

// clang-format off
#define IPU_COMMAND_BCLR         0x00000000
#define IPU_COMMAND_IDEC         0x10000000
#define IPU_COMMAND_BDEC         0x20000000
#define IPU_COMMAND_VDEC         0x30000000
#define  IPU_COMMAND_VDEC_MBAI   0x00000000
#define  IPU_COMMAND_VDEC_MBTYPE 0x04000000
#define  IPU_COMMAND_VDEC_MCODE  0x08000000
#define  IPU_COMMAND_VDEC_DMV    0x0C000000
#define IPU_COMMAND_FDEC         0x40000000
#define IPU_COMMAND_SETIQ        0x50000000
#define IPU_COMMAND_SETVQ        0x60000000
#define IPU_COMMAND_CSC          0x70000000
#define IPU_COMMAND_PACK         0x80000000
#define IPU_COMMAND_SETTH        0x90000000
// clang-format on

void _MPEG_Initialize(_MPEGContext *mc, int (*data_cb)(void *userdata), void *cb_user, int *eof_flag)
{
    (void)mc;

    *R_EE_IPU_CTRL = IPU_CTRL_RST;
    while (*R_EE_IPU_CTRL & IPU_CTRL_BUSY)
        ;
    *R_EE_IPU_CMD = IPU_COMMAND_BCLR;
    while (*R_EE_IPU_CTRL & IPU_CTRL_BUSY)
        ;
    *R_EE_IPU_CTRL |= IPU_CTRL_MP1;
    *R_EE_D3_QWC  = 0;
    *R_EE_D4_QWC  = 0;
    s_SetDMA_func = data_cb;
    s_SetDMA_arg  = cb_user;
    s_pEOF        = eof_flag;
    *s_pEOF       = 0;

    s_BitsBuffered  = 0;
    s_LocalBits     = 0;
    s_Skip          = 0;
    s_BDECPending   = 0;
    s_D3Pending     = 0;
}

void _ipu_suspend(void)
{
    int oldintr;
    u32 enabler;

    /* Stop ch 4 */
    oldintr = DIntr();
    enabler = *R_EE_D_ENABLER;

    *R_EE_D_ENABLEW = enabler | 0x10000;
    EE_SYNCL();

    *R_EE_D4_CHCR &= ~0x100;
    s_IPUState.d4_chcr = *R_EE_D4_CHCR;
    s_IPUState.d4_madr = *R_EE_D4_MADR;
    s_IPUState.d4_qwc  = *R_EE_D4_QWC;

    *R_EE_D_ENABLEW = enabler;
    if (oldintr) {
        EIntr();
    }

    /* Wait for IPU output fifo to drain */
    while (*R_EE_IPU_CTRL & 0xf0)
        ;

    /* Stop ch 3 */
    oldintr = DIntr();
    enabler = *R_EE_D_ENABLER;

    *R_EE_D_ENABLEW = enabler | 0x10000;
    EE_SYNCL();

    *R_EE_D3_CHCR &= ~0x100;
    s_IPUState.d3_chcr  = *R_EE_D3_CHCR;
    s_IPUState.d3_madr  = *R_EE_D3_MADR;
    s_IPUState.d3_qwc   = *R_EE_D3_QWC;
    s_IPUState.ipu_ctrl = *R_EE_IPU_CTRL;
    s_IPUState.ipu_bp   = *R_EE_IPU_BP;

    *R_EE_D_ENABLEW = enabler;
    if (oldintr) {
        EIntr();
    }
}

void _ipu_resume(void)
{
    if (s_IPUState.d3_qwc != 0) {
        *R_EE_D3_MADR = s_IPUState.d3_madr;
        *R_EE_D3_QWC  = s_IPUState.d3_qwc;
        *R_EE_D3_CHCR = s_IPUState.d3_chcr | 0x100;
    }
    u32 qw_to_reinsert = (s_IPUState.ipu_bp >> 16 & 3) + (s_IPUState.ipu_bp >> 8 & 0xf);
    u32 actual_qwc     = s_IPUState.d4_qwc + qw_to_reinsert;
    if (actual_qwc != 0) {
        *R_EE_IPU_CMD = IPU_COMMAND_BCLR | (s_IPUState.ipu_bp & 0x7f);
        while (*R_EE_IPU_CMD & IPU_CMD_BUSY)
            ;
        *R_EE_IPU_CTRL = s_IPUState.ipu_ctrl;
        *R_EE_D4_MADR  = s_IPUState.d4_madr - (qw_to_reinsert * 16);
        *R_EE_D4_QWC   = actual_qwc;
        *R_EE_D4_CHCR  = s_IPUState.d4_chcr | 0x100;
    }
}

/* PS2-EmotionStream: drop whatever is left of the previous access unit, so each
   one starts from an empty FIFO and an error never outlives its frame. */
void _MPEG_ResetInput(void)
{
    int oldintr = DIntr();
    u32 enabler = *R_EE_D_ENABLER;

    *R_EE_D_ENABLEW = enabler | 0x10000;
    EE_SYNCL();
    *R_EE_D4_CHCR &= ~0x100;
    *R_EE_D3_CHCR &= ~0x100;
    *R_EE_D4_QWC    = 0;
    *R_EE_D3_QWC    = 0;
    *R_EE_D_ENABLEW = enabler;
    if (oldintr) {
        EIntr();
    }

    /* A reset is only needed to get out of an error or a stuck command, or to
       empty the output FIFO (bits 4-7), which _ipu_suspend() would wait for. */
    if (*R_EE_IPU_CTRL & (IPU_CTRL_ECD | IPU_CTRL_BUSY | 0xf0)) {
        *R_EE_IPU_CTRL = IPU_CTRL_RST;
        while (*R_EE_IPU_CTRL & IPU_CTRL_BUSY)
            ;
    }
    *R_EE_IPU_CMD = IPU_COMMAND_BCLR;
    while (*R_EE_IPU_CTRL & IPU_CTRL_BUSY)
        ;
    s_BitsBuffered = 0;
    s_LocalBits    = 0;
    s_Skip         = 0;
    s_BDECPending  = 0;
    s_D3Pending    = 0;
    *s_pEOF        = 0;
}

/* PS2-EmotionStream: give up on a command that never completes. This many looks take
   some 10 ms, and a block some 5 us. */
#define IPU_SPIN_LIMIT 20000

static void _ipu_give_up(void)
{
    s_BitsBuffered = 32;
    s_LocalBits    = _MPEG_CODE_SEQ_END;
    *s_pEOF        = 1;
}

static int _ipu_bits_in_fifo()
{
    u32 bp_reg;
    u32 bp, ifc, fp;

    bp_reg = *R_EE_IPU_BP;
    bp     = bp_reg & 0x7f;
    ifc    = (bp_reg >> 8) & 0xf;
    fp     = (bp_reg >> 16) & 0x3;

    return (ifc << 7) + (fp << 7) - bp;
}

static int _ipu_needs_bits()
{
    return _ipu_bits_in_fifo() < 32;
}

static int _req_data()
{
    if (*R_EE_D4_QWC == 0) {
        if (s_SetDMA_func(s_SetDMA_arg) == 0) {
            s_BitsBuffered = 32;
            s_LocalBits    = _MPEG_CODE_SEQ_END;
            *s_pEOF        = 1;
            return 1;
        }
    }

    return 0;
}

static void _ipu_sync_busy(void)
{
    u32 ctrl = *R_EE_IPU_CTRL;
    int i    = 0;

    while ((ctrl & IPU_CTRL_ECD) == 0) {
        if (_ipu_needs_bits()) {
            if (_req_data()) {
                return;
            }
        }

        // Are we stuck? try throwing more data at the problem
        if (i > 500) {
            if (_req_data()) {
                return;
            }
        }

        if ((ctrl & IPU_CTRL_BUSY) == 0) {
            return;
        }
        if (i > IPU_SPIN_LIMIT) {
            _ipu_give_up();
            return;
        }

        ctrl = *R_EE_IPU_CTRL;
        i++;
    }
}

/* PS2-EmotionStream: every read of an IPU register stalls the CPU for dozens of
   cycles, and these two run about ten times per macroblock. As in the original
   assembly of Simple Media System, look at the FIFO and the DMA channel only
   while the IPU is really busy. */
static inline void _ipu_sync(void)
{
    if (*R_EE_IPU_CTRL & IPU_CTRL_BUSY)
        _ipu_sync_busy();
}

static u32 _ipu_sync_data_busy(void)
{
    u32 ctrl = *R_EE_IPU_CTRL;
    u64 cmd  = *R_EE_IPU_CMD;
    int i    = 0;

    while ((ctrl & IPU_CTRL_ECD) == 0) {
        if (_ipu_needs_bits()) {
            if (_req_data()) {
                return _MPEG_CODE_SEQ_END;
            }
        }

        // Are we stuck? try throwing more data at the problem
        if (i > 500) {
            if (_req_data()) {
                return _MPEG_CODE_SEQ_END;
            }
        }

        if ((cmd & IPU_CMD_BUSY) == 0) {
            return cmd;
        }
        if (i > IPU_SPIN_LIMIT) {
            _ipu_give_up();
            return _MPEG_CODE_SEQ_END;
        }

        cmd  = *R_EE_IPU_CMD;
        ctrl = *R_EE_IPU_CTRL;
        i++;
    }

    return cmd;
}

static inline u32 _ipu_sync_data(void)
{
    u64 cmd = *R_EE_IPU_CMD;

    return cmd & IPU_CMD_BUSY ? _ipu_sync_data_busy() : (u32)cmd;
}

/* Starts a command that first skips what has been used up. */
static inline void _ipu_command(u32 cmd)
{
    *R_EE_IPU_CMD = cmd | s_Skip;
    s_Skip        = 0;
}

static inline void _ipu_need_bits(unsigned int bits)
{
    if (s_BitsBuffered < bits) {
        _ipu_sync();
        _ipu_command(IPU_COMMAND_FDEC);
        s_LocalBits    = _ipu_sync_data();
        s_BitsBuffered = 32;
    }
}

/* Only for bits that are known to be there, and fewer than 32. */
static inline void _ipu_drop_bits(unsigned int bits)
{
    s_BitsBuffered -= bits;
    s_LocalBits <<= bits;
    s_Skip += bits;
}

unsigned int _MPEG_GetBits(unsigned int bits)
{
    u32 ret;

    _ipu_need_bits(bits);
    ret = s_LocalBits >> ((32 - bits) & 0x1f);
    s_BitsBuffered -= bits;
    s_LocalBits = s_LocalBits << (bits & 0x1f);
    s_Skip += bits;

    return ret;
}

unsigned int _MPEG_ShowBits(unsigned int bits)
{
    _ipu_need_bits(bits);

    return s_LocalBits >> ((32 - bits) & 0x1f);
}

void _MPEG_AlignBits(void)
{
    _ipu_sync();
    u32 var3 = -((*R_EE_IPU_BP & 0x7f) + s_Skip) & 7;
    if (var3 != 0) {
        _MPEG_GetBits(var3);
    }
}

/* For what accesses the IPU in other ways. */
static void _ipu_flush(void)
{
    _ipu_sync();
    if (s_Skip) {
        _ipu_command(IPU_COMMAND_FDEC);
        _ipu_sync();
    }
}

unsigned int _MPEG_NextStartCode(void)
{
    _MPEG_AlignBits();
    while (_MPEG_ShowBits(24) != 1) {
        _MPEG_GetBits(8);
    }

    return _MPEG_ShowBits(32);
}

void _MPEG_SetDefQM(int arg0)
{
    (void)arg0;
    const qword_t *q;
    int i;

    _ipu_flush();
    _ipu_suspend();
    *R_EE_IPU_CMD = IPU_COMMAND_BCLR;
    while (*R_EE_IPU_CTRL & IPU_CTRL_BUSY)
        ;

    q = (const qword_t *)s_QmIntra;
    for (i = 0; i < 4; i++) {
#ifdef _EE
        __asm__ __volatile__(
            "lq $2, 0(%0)    \n"
            "sq $2, 0(%1)    \n"
            :
            : "d"(&q[i]), "d"(A_EE_IPU_in_FIFO)
            : "2");
#else
        *(qword_t *)A_EE_IPU_in_FIFO = q[i];
#endif
    }

    *R_EE_IPU_CMD = IPU_COMMAND_SETIQ;
    while (*R_EE_IPU_CTRL & IPU_CTRL_BUSY)
        ;

    q = (const qword_t *)s_QmNonIntra;
    for (i = 0; i < 4; i++) {
#ifdef _EE
        __asm__ __volatile__(
            "lq $2, 0(%0)    \n"
            "sq $2, 0(%1)    \n"
            :
            : "d"(&q[i]), "d"(A_EE_IPU_in_FIFO)
            : "2");
#else
        *(qword_t *)A_EE_IPU_in_FIFO = q[i];
#endif
    }

    *R_EE_IPU_CMD = IPU_COMMAND_SETIQ | 0x08000000;
    while (*R_EE_IPU_CTRL & IPU_CTRL_BUSY)
        ;

    _ipu_resume();
}

void _MPEG_SetQM(int iqm)
{
    _ipu_sync();
    _ipu_command(IPU_COMMAND_SETIQ | iqm << 27);
    s_BitsBuffered = 0;
}

int _MPEG_GetMBAI(void)
{
    u32 mbai = 0, ret;

    /* PS2-EmotionStream: asking the IPU takes hundreds of cycles, and nearly all
       codes are short. ISO/IEC 13818-2 table B-1, up to 5 bits. */
    _ipu_need_bits(5);
    ret = s_LocalBits >> 27;
    if (ret >= 2) {
        int len = ret >= 16 ? 1 : ret >= 8 ? 3 : ret >= 4 ? 4 : 5;
        _ipu_drop_bits(len);
        return len == 1 ? 1 : len == 3 ? 5 - (ret >> 2) : len == 4 ? 7 - (ret >> 1) : 9 - ret;
    }

    _ipu_sync();
    while (1) {
        _ipu_command(IPU_COMMAND_VDEC | IPU_COMMAND_VDEC_MBAI);
        ret           = _ipu_sync_data() & 0xffff;

        /* PS2-EmotionStream: without an end to the input, this would never stop. */
        if (ret == 0 || *s_pEOF) {
            return 0;
        }

        // Stuffing
        if (ret == 0x22) {
        }

        // MB escape
        if (ret == 0x23) {
            mbai += 0x21;
        }

        if (ret < 0x22) {
            mbai += ret;
            break;
        }
    }

    s_BitsBuffered = 32;
    s_LocalBits    = *R_EE_IPU_TOP;
    return mbai;
}

static int _ipu_mb_type(void);

/* PS2-EmotionStream */
static inline __attribute__((always_inline)) int _mb_type(void)
{
    /* PS2-EmotionStream: tables B-2 and B-3, by the number of leading zeros.
       The fourth one has one more bit. */
    static const u8 s_TypeP[6] = {
        _MPEG_MBT_MOTION_FORWARD | _MPEG_MBT_PATTERN, _MPEG_MBT_PATTERN, _MPEG_MBT_MOTION_FORWARD, 0,
        _MPEG_MBT_QUANT | _MPEG_MBT_PATTERN, _MPEG_MBT_QUANT | _MPEG_MBT_INTRA};
    u32 top;

    _ipu_need_bits(6);
    top = s_LocalBits >> 26;
    if (s_PCT == _MPEG_PT_P && top) {
        int zeros = top >= 32 ? 0 : top >= 16 ? 1 : top >= 8 ? 2 : top >= 4 ? 3 : top >= 2 ? 4 : 5;

        if (zeros == 3) {
            _ipu_drop_bits(5);
            return top >= 6 ? _MPEG_MBT_INTRA : _MPEG_MBT_QUANT | _MPEG_MBT_MOTION_FORWARD | _MPEG_MBT_PATTERN;
        }
        _ipu_drop_bits(zeros + 1);
        return s_TypeP[zeros];
    }
    if (s_PCT == _MPEG_PT_I && top >= 16) {
        _ipu_drop_bits(top >= 32 ? 1 : 2);
        return top >= 32 ? _MPEG_MBT_INTRA : _MPEG_MBT_QUANT | _MPEG_MBT_INTRA;
    }
    return _ipu_mb_type();
}

int _MPEG_GetMBType(void)
{
    return _mb_type();
}

static __attribute__((noinline)) int _ipu_mb_type(void)
{
    _ipu_sync();
    _ipu_command(IPU_COMMAND_VDEC | IPU_COMMAND_VDEC_MBTYPE);
    u32 ret = _ipu_sync_data();
    if (ret != 0) {
        ret &= 0xffff;
        s_BitsBuffered = 32;
        s_LocalBits    = *R_EE_IPU_TOP;
    }
    return ret;
}

static int _ipu_motion_code(void);

/* PS2-EmotionStream */
static inline __attribute__((always_inline)) int _motion_code(void)
{
    u32 ret;

    /* This one does not need more bits, which would have to come from the IPU. */
    if (s_BitsBuffered && (s32)s_LocalBits < 0) {
        _ipu_drop_bits(1);
        return 0;
    }

    /* PS2-EmotionStream: table B-10, up to 8 bits. The last one is the sign. */
    _ipu_need_bits(8);
    ret = s_LocalBits >> 24;
    if (ret >= 128) {
        _ipu_drop_bits(1);
        return 0;
    }
    if (ret >= 6) {
        int len, size;

        if (ret >= 16) {
            len  = ret >= 64 ? 3 : ret >= 32 ? 4 : 5;
            size = len - 2;
        } else if (ret >= 12) {
            len  = 7;
            size = 4;
        } else {
            len  = 8;
            size = 10 - (ret >> 1);
        }
        ret >>= 8 - len;
        _ipu_drop_bits(len);
        return ret & 1 ? -size : size;
    }
    return _ipu_motion_code();
}

int _MPEG_GetMotionCode(void)
{
    return _motion_code();
}

static __attribute__((noinline)) int _ipu_motion_code(void)
{
    short mcode;
    u32 ret;

    _ipu_sync();
    _ipu_command(IPU_COMMAND_VDEC | IPU_COMMAND_VDEC_MCODE);
    ret = _ipu_sync_data();

    if (ret == 0) {
        return -32768;
    }

    s_BitsBuffered = 32;
    s_LocalBits    = *R_EE_IPU_TOP;

    mcode = (short)ret;

    return mcode;
}
int _MPEG_GetDMVector(void)
{
    u32 ret;

    _ipu_sync();
    _ipu_command(IPU_COMMAND_VDEC | IPU_COMMAND_VDEC_DMV);
    ret            = _ipu_sync_data() & 0xffff;
    s_BitsBuffered = 32;
    s_LocalBits    = *R_EE_IPU_TOP;
    return ret;
}

void _MPEG_SetIDCP(void)
{
    unsigned int var1 = _MPEG_GetBits(2);
    *R_EE_IPU_CTRL    = (*R_EE_IPU_CTRL & ~0x30000) | var1 << 0x10;
}

void _MPEG_SetQSTIVFAS(void)
{
    unsigned int qst = _MPEG_GetBits(1);
    unsigned int ivf = _MPEG_GetBits(1);
    unsigned int as  = _MPEG_GetBits(1);
    *R_EE_IPU_CTRL   = (*R_EE_IPU_CTRL & ~0x700000) | qst << 22 | ivf << 21 | as << 20;
}

void _MPEG_SetPCT(unsigned int arg0)
{
    s_PCT = arg0;
    _ipu_sync();
    *R_EE_IPU_CTRL = (*R_EE_IPU_CTRL & ~0x07000000) | arg0 << 0x18;
}

/* PS2-EmotionStream: the block is damaged or will not arrive any more. This picture is
   lost; _MPEG_ResetInput() clears everything up before the next one. */
static __attribute__((noinline)) int _ipu_broken(void)
{
    _ipu_give_up();
    s_BDECPending = 0;
    s_D3Pending   = 0;
    return 0;
}

/* PS2-EmotionStream: waits until all of the last block is in the scratchpad. That
   is soon after the IPU is idle, and the next bits can be used before. */
static inline int _ipu_finish_block(void)
{
    int lSpins = 0;

    if (!s_D3Pending)
        return 1;
    s_D3Pending = 0;
    while (*R_EE_D3_QWC) {
        if (*R_EE_IPU_CTRL & IPU_CTRL_ECD || ++lSpins > IPU_SPIN_LIMIT)
            return _ipu_broken();
    }
    return 1;
}

static inline void _ipu_bdec(int mbi, int dcr, int dt, int qsc, void *spaddr)
{
    u32 ctrl;
    int i;

    if (!_ipu_finish_block() || *s_pEOF)
        return;
    ctrl = *R_EE_IPU_CTRL;
    if (ctrl & (IPU_CTRL_BUSY | IPU_CTRL_ECD)) {
        if (ctrl & IPU_CTRL_ECD) {
            _ipu_broken();
            return;
        }
        /* It is only about to finish, unless something is wrong. */
        for (i = 0; i < 16 && *R_EE_IPU_CTRL & IPU_CTRL_BUSY; i++)
            ;
        _ipu_sync();
        if (*s_pEOF)
            return;
    }
    *R_EE_D3_MADR = ((u32)spaddr & ~0xf0000000) | 0x80000000;
    *R_EE_D3_QWC  = 0x30;
    *R_EE_D3_CHCR = 0x100;
    _ipu_command(IPU_COMMAND_BDEC | mbi << 27 | dcr << 26 | dt << 25 | qsc << 16);
    s_BDECPending = 1;
    s_D3Pending   = 1;
    s_TopValid    = 0;
    s_TopLooks    = 0;
    s_TopEarly    = 0;
}

void _MPEG_BDEC(int mbi, int dcr, int dt, int qsc, void *spaddr)
{
    _ipu_bdec(mbi, dcr, dt, qsc, spaddr);
}

static __attribute__((noinline)) int _ipu_block_done_checked(void)
{
    int lSpins = 0;

    s_Top = *R_TOP;
    if (*R_EE_IPU_CTRL & IPU_CTRL_BUSY) {
        if (s_TopState == TOP_UNKNOWN && (s64)s_Top >= 0) {
            /* Right after the command it may not know of it yet. */
            if (!s_TopLooks) {
                s_TopCheck.m_Stale++;
            } else if (!s_TopEarly) {
                s_TopEarly = 1;
                s_TopBits  = (u32)s_Top;
            }
        }
        s_TopLooks++;
        return 0;
    }
    s_Top = *R_TOP;
    if (s_TopState == TOP_UNKNOWN) {
        if ((s64)s_Top < 0) {
            s_TopCheck.m_Late++;
            while ((s64)s_Top < 0 && ++lSpins < 100)
                s_Top = *R_TOP;
        }
        if (s_TopEarly) {
            if (s_TopBits == (u32)s_Top)
                s_TopCheck.m_Early++;
            else
                s_TopCheck.m_Wrong++;
        }
        if (++s_TopCheck.m_Blocks >= TOP_CHECKS || lSpins == 100)
            s_TopState = s_TopCheck.m_Wrong || lSpins == 100 ? TOP_USELESS : TOP_TRUSTED;
        s_TopCheck.m_fTrusted = s_TopState == TOP_TRUSTED;
    }
    return s_TopValid = 1;
}

/* PS2-EmotionStream: after _MPEG_BDEC(), whether the next bits are there. The IPU may
   still be busy with the end of the block. */
static inline int _ipu_block_done(void)
{
    if (s_TopValid)
        return 1;
    if (s_TopState != TOP_TRUSTED)
        return _ipu_block_done_checked();
    s_Top = *R_TOP;
    if ((s64)s_Top < 0 || (!s_TopLooks && *R_EE_IPU_CTRL & IPU_CTRL_BUSY)) {
        s_TopLooks = 1;
        return 0;
    }
    return s_TopValid = 1;
}

/* PS2-EmotionStream: at the end of a picture: whether the last block was all right. */
static int _ipu_finish(void)
{
    if (*s_pEOF || !_ipu_finish_block())
        return 0;
    _ipu_sync();
    return *R_EE_IPU_CTRL & IPU_CTRL_ECD ? _ipu_broken() : !*s_pEOF;
}

/* PS2-EmotionStream: whether a block is on its way and there is time for other things. */
static inline int _ipu_busy_with_block(void)
{
    return s_BDECPending && !_ipu_block_done();
}

/* PS2-EmotionStream: looks often whether the block is done, as the IPU has nothing
   to do from then on, and only now and then at what else may be wrong. */
static __attribute__((noinline)) int _ipu_wait_block(void)
{
    int i, n;

    for (n = 0;; n++) {
        for (i = 0; i < 8; i++) {
            if (_ipu_block_done())
                return 1;
        }
        if (*R_EE_IPU_CTRL & IPU_CTRL_ECD)
            return _ipu_broken();
        if ((_ipu_needs_bits() || n > 60) && _req_data())
            return _ipu_broken();
        if (n > IPU_SPIN_LIMIT / 8) {
            _ipu_give_up();
            return 0;
        }
    }
}

int _MPEG_WaitBDEC(void)
{
    /* PS2-EmotionStream: the bits at hand are still good if there was no block. */
    if (!s_BDECPending)
        return !*s_pEOF;
    if (!_ipu_block_done() && !_ipu_wait_block())
        return 0;
    s_BDECPending  = 0;
    s_BitsBuffered = 32;
    s_LocalBits    = (u32)s_Top;
    return !*s_pEOF;
}

/* PS2-EmotionStream: into the scratchpad. Two macroblocks of `qwc` / 24 each, or
   with `stride` also the two below them, which are that many bytes further on. */
static inline void _dma_to_spr(const void *from, void *to, int qwc, int stride)
{
    u32 src = (u32)from & 0x1fffffff;

    while (*R_EE_D9_CHCR & 0x100)
        ;
    *R_EE_D9_SADR = (u32)to & 0x3fff;
    if (!stride) {
        *R_EE_D9_MADR = src;
        *R_EE_D9_QWC  = qwc;
        *R_EE_D9_CHCR = 0x101;
    } else {
        volatile u64 *tag = (volatile u64 *)UNCACHED_SEG(s_DMAPack);

        tag[0]        = DMATAG(qwc, 0, DMA_TAG_REF, 0, src, 0);
        tag[2]        = DMATAG(qwc, 0, DMA_TAG_REFE, 0, src + stride, 0);
        *R_EE_D9_QWC  = 0;
        *R_EE_D9_TADR = (u32)s_DMAPack;
        EE_SYNCL();
        *R_EE_D9_CHCR = 0x105;
    }
}

static inline void _dma_to_spr_wait(void)
{
    while (*R_EE_D9_CHCR & 0x100)
        ;
}

/* A finished macroblock out of it. The CPU would have to wait for every 16 bytes
   that it writes to the memory itself, and longer while others use it too. */
static inline void _dma_from_spr(const void *from, void *to)
{
    while (*R_EE_D8_CHCR & 0x100)
        ;
    *R_EE_D8_SADR = (u32)from & 0x3fff;
    *R_EE_D8_MADR = (u32)to & 0x1fffffff;
    *R_EE_D8_QWC  = sizeof(_MPEGMacroBlock8) >> 4;
    *R_EE_D8_CHCR = 0x100;
}

static inline void _dma_from_spr_wait(void)
{
    while (*R_EE_D8_CHCR & 0x100)
        ;
}

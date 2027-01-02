/* PS2-EmotionStream: motion compensation in one pass, for frame pictures with one
   forward vector per macroblock. It replaces libmpeg_op.s, which made a prediction
   of 16 bits per pixel in memory first and added the difference in a second pass.

   void _MPEG_<luma|chroma>_<full|x|y|xy>_<put|add>(const u8 *src, u8 *dst,
       const s16 *diff, int x, int rows, int rows_below);

   All of it is in the scratchpad. `src` is the first row in the left one of two
   macroblocks (384 bytes each) next to each other, and the two below follow. `x` is
   where in that row to begin, 0 to 15, or 0 to 8 for chroma. `rows` are read there
   and `rows_below` from the two below; with vertical interpolation (y, xy) that is
   one more in all than are written. "put" does not use `diff`.

   Chroma does Cb and Cr together: a register has 8 pixels of each.

   The R5900 issues a load or store together with a 128-bit operation, but never two
   of those, so they are mixed where possible. */

#define SRC $a0
#define DST $a1
#define DIFF $a2
#define X $a3
#define ROWS $a4
#define BELOW $a5
#define A $a6
#define B $a7
#define T0 $v0
#define T1 $v1
#define T2 $t2
#define T3 $t3
#define PREV0 $t0
#define PREV1 $t1
#define K0 $at
#define K1 $t9
#define K2 $t8

.set push
.set noreorder
.set nomacro
.set noat
.text

/* A = the pixels from x on; with \next also B = those from x + 1 on. The place is
   set by mtsab, just once if it is always the same. */
.macro LOAD kind, next
.ifc \kind, luma
    lq      T0, 0(SRC)
    addiu   ROWS, ROWS, -1
    lq      T1, 384(SRC)
    addiu   SRC, SRC, 16
.if \next
    mtsab   X, 0
    qfsrv   A, T1, T0
    qfsrv   B, T0, T1
    mtsab   $zero, 1
    qfsrv   B, B, A
.else
    qfsrv   A, T1, T0
.endif
.else
    ld      T0, 0(SRC)
    addiu   ROWS, ROWS, -1
    ld      T1, 384(SRC)
    ld      T2, 64(SRC)
    ld      T3, 448(SRC)
    addiu   SRC, SRC, 8
    pcpyld  T0, T1, T0
    pcpyld  T2, T3, T2
.if \next
    mtsab   X, 0
    qfsrv   T0, T0, T0
    qfsrv   T2, T2, T2
    mtsab   $zero, 1
    pcpyld  A, T2, T0
    qfsrv   T0, T0, T0
    qfsrv   T2, T2, T2
    pcpyld  B, T2, T0
.else
    qfsrv   T0, T0, T0
    qfsrv   T2, T2, T2
    pcpyld  A, T2, T0
.endif
.endif
.endm

/* T0 = (A + \b + 1) / 2 for 16 bytes. There is no instruction for that, but it is the
   same as (a | b) - ((a ^ b) / 2). K2 = 0xfe in every byte. */
.macro AVERAGE b
    pxor    T1, A, \b
    por     T0, A, \b
    pand    T1, T1, K2
    psrlh   T1, T1, 1
    psubb   T0, T0, T1
.endm

/* Writes the 16 pixels in \p. */
.macro STORE kind, p
.ifc \kind, luma
    sq      \p, 0(DST)
    addiu   DST, DST, 16
.else
    pcpyud  T1, \p, \p
    sd      \p, 0(DST)
    sd      T1, 64(DST)
    addiu   DST, DST, 8
.endif
.endm

.macro LOAD_DIFF kind
.ifc \kind, luma
    lq      T2, 0(DIFF)
    lq      T3, 16(DIFF)
    addiu   DIFF, DIFF, 32
.else
    lq      T2, 0(DIFF)
    lq      T3, 128(DIFF)
    addiu   DIFF, DIFF, 16
.endif
.endm

/* Adds the difference to the 16 pixels in \p and writes them. With 0x7f00 added, more
   than 255 is where the signed addition saturates, and less than 0 is where the
   unsigned subtraction of it does. K0 = 0x7f in every byte, K1 = 0x7f00. */
.macro ADD_STORE kind, p
    LOAD_DIFF \kind
    pextlb  T1, K0, \p
    pextub  T0, K0, \p
    paddsh  T1, T1, T2
    paddsh  T0, T0, T3
    psubuh  T1, T1, K1
    psubuh  T0, T0, K1
    ppacb   T0, T0, T1
    STORE   \kind, T0
.endm

/* The next row, or the first one below, or the end. */
.macro NEXT kind, loop
    bgtz    ROWS, \loop
    nop
    addu    ROWS, BELOW, $zero
.ifc \kind, luma
    addiu   SRC, SRC, 512
.else
    addiu   SRC, SRC, 704
.endif
    bgtz    ROWS, \loop
    addu    BELOW, $zero, $zero
    jr      $ra
    nop
.endm

.macro CONSTANTS
    pnor    K0, $zero, $zero
    psrlh   K1, K0, 9
    psllh   K2, K1, 8
    por     K0, K1, K2          /* 0x7f7f */
    por     K1, K2, $zero       /* 0x7f00 */
    psllh   K2, K0, 1           /* 0xfefe */
.endm

.macro FUNCTION name
.globl \name
.ent \name
.p2align 6
\name:
.endm

.macro FULL kind
FUNCTION _MPEG_\kind\()_full_put
    mtsab   X, 0
1:
    LOAD    \kind, 0
    STORE   \kind, A
    NEXT    \kind, 1b
.end _MPEG_\kind\()_full_put

FUNCTION _MPEG_\kind\()_full_add
    mtsab   X, 0
    CONSTANTS
1:
    LOAD    \kind, 0
    ADD_STORE \kind, A
    NEXT    \kind, 1b
.end _MPEG_\kind\()_full_add
.endm

.macro HALF_X kind
FUNCTION _MPEG_\kind\()_x_put
    CONSTANTS
1:
    LOAD    \kind, 1
    AVERAGE B
    STORE   \kind, T0
    NEXT    \kind, 1b
.end _MPEG_\kind\()_x_put

FUNCTION _MPEG_\kind\()_x_add
    CONSTANTS
1:
    LOAD    \kind, 1
    AVERAGE B
    ADD_STORE \kind, T0
    NEXT    \kind, 1b
.end _MPEG_\kind\()_x_add
.endm

/* The first row only is the upper one of two. PREV0 = the row before. */
.macro HALF_Y kind
FUNCTION _MPEG_\kind\()_y_put
    mtsab   X, 0
    CONSTANTS
    LOAD    \kind, 0
    blez    ROWS, 2f
    por     PREV0, A, $zero
1:
    LOAD    \kind, 0
    AVERAGE PREV0
    por     PREV0, A, $zero
    STORE   \kind, T0
2:
    NEXT    \kind, 1b
.end _MPEG_\kind\()_y_put

FUNCTION _MPEG_\kind\()_y_add
    mtsab   X, 0
    CONSTANTS
    LOAD    \kind, 0
    blez    ROWS, 2f
    por     PREV0, A, $zero
1:
    LOAD    \kind, 0
    AVERAGE PREV0
    por     PREV0, A, $zero
    ADD_STORE \kind, T0
2:
    NEXT    \kind, 1b
.end _MPEG_\kind\()_y_add
.endm

/* T2, T3 = A + B with 16 bits. */
.macro SUM
    pextlb  T0, $zero, A
    pextub  T1, $zero, A
    pextlb  T2, $zero, B
    pextub  T3, $zero, B
    paddh   T2, T2, T0
    paddh   T3, T3, T1
.endm

/* T0, T1 = (the sums of this row and the one before + 2) / 4. PREV0 and PREV1 have
   the 2 in them already. K1 = 2. */
.macro QUARTER
    paddh   T0, T2, PREV0
    paddh   T1, T3, PREV1
    psrlh   T0, T0, 2
    psrlh   T1, T1, 2
    paddh   PREV0, T2, K1
    paddh   PREV1, T3, K1
.endm

.macro HALF_XY kind
FUNCTION _MPEG_\kind\()_xy_put
    pnor    K1, $zero, $zero
    psrlh   K1, K1, 15
    psllh   K1, K1, 1
    LOAD    \kind, 1
    SUM
    paddh   PREV0, T2, K1
    blez    ROWS, 2f
    paddh   PREV1, T3, K1
1:
    LOAD    \kind, 1
    SUM
    QUARTER
    ppacb   T0, T1, T0
    STORE   \kind, T0
2:
    NEXT    \kind, 1b
.end _MPEG_\kind\()_xy_put

FUNCTION _MPEG_\kind\()_xy_add
    pnor    K0, $zero, $zero
    psrlh   K1, K0, 15
    psrlh   K0, K0, 8           /* 255 */
    psllh   K1, K1, 1
    LOAD    \kind, 1
    SUM
    paddh   PREV0, T2, K1
    blez    ROWS, 2f
    paddh   PREV1, T3, K1
1:
    LOAD    \kind, 1
    SUM
    QUARTER
    LOAD_DIFF \kind
    paddh   T0, T0, T2
    paddh   T1, T1, T3
    pmaxh   T0, $zero, T0
    pmaxh   T1, $zero, T1
    pminh   T0, K0, T0
    pminh   T1, K0, T1
    ppacb   T0, T1, T0
    STORE   \kind, T0
2:
    NEXT    \kind, 1b
.end _MPEG_\kind\()_xy_add
.endm

FULL    luma
HALF_X  luma
HALF_Y  luma
HALF_XY luma
FULL    chroma
HALF_X  chroma
HALF_Y  chroma
HALF_XY chroma

/* void _MPEG_intra_put(u8 *dst, const s16 *src): a whole macroblock without prediction. */
FUNCTION _MPEG_intra_put
    pnor    K0, $zero, $zero
    addiu   $a2, $zero, 12
    lq      $v0, 0($a1)
    psrlh   K0, K0, 8
1:
    lq      $v1, 16($a1)
    pmaxh   $v0, $zero, $v0
    lq      $a6, 32($a1)
    pminh   $v0, K0, $v0
    lq      $a7, 48($a1)
    pmaxh   $v1, $zero, $v1
    addiu   $a1, $a1, 64
    addiu   $a2, $a2, -1
    pminh   $v1, K0, $v1
    pmaxh   $a6, $zero, $a6
    ppacb   $v1, $v1, $v0
    pmaxh   $a7, $zero, $a7
    sq      $v1, 0($a0)
    pminh   $a6, K0, $a6
    pminh   $a7, K0, $a7
    lq      $v0, 0($a1)         /* of the next round; after the last one it is not used */
    ppacb   $a7, $a7, $a6
    addiu   $a0, $a0, 32
    bgtz    $a2, 1b
    sq      $a7, -16($a0)
    jr      $ra
    nop
.end _MPEG_intra_put

.set pop

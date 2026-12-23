/*
 * draw.c - drawing jobs: check, then commands for the Adreno 306
 *
 * The chip works with physical addresses, so a job of a program is never trusted: every size, index and instruction
 * is checked here, and every address in the commands comes from the kernel. The order of the commands and all values
 * follow Mesa's freedreno driver for this family (fd3_emit.c, fd3_program.c, fd3_draw.c, fd3_texture.c; MIT licence);
 * the names of registers and fields come from its description of the chip (common/a3xx.h).
 *
 * No calls into Windows: the same file runs on the PC with a simulated chip.
 */
#ifdef T550_ON_PC
#include "pc.h"
#else
#include "disp.h"
#endif
#include "draw.h"
#include "../common/a3xx.h"
#include "tile_gen.h"

/* ---- programs ---- */

#define HI_SS       0x00001000u         /* wait for slow arithmetic / for textures */
#define HI_SY       0x10000000u
#define REG_LIMIT   192                 /* 48 registers of 4 numbers */
#define REG_P0      248                 /* condition of kill */
#define REG_A0      244                 /* index for constants */

static VOID UseReg(DRAW_CODE *C, ULONG Num)
{
    if (Num / 4 + 1 > C->Regs)
        C->Regs = Num / 4 + 1;
}

/* a source with File 0 register, 2 constant, 4 small number; Limit = the bits its number may have */
static BOOLEAN Source(DRAW_CODE *C, ULONG File, ULONG Num)
{
    if (File == 0) {
        if (Num >= REG_LIMIT)
            return FALSE;
        UseReg(C, Num);
        return TRUE;
    }
    if (File == 2) {
        if (Num / 4 + 1 > C->Consts)
            C->Consts = Num / 4 + 1;
        return Num / 4 < T550_CONSTS;
    }
    return File == 4;
}

static BOOLEAN Source2(DRAW_CODE *C, ULONG W)       /* 16 bits: number 0-10, file 11-13, minus 14, absolute 15 */
{
    return Source(C, W >> 11 & 7, W & 0x7FF);
}

static BOOLEAN Source3(DRAW_CODE *C, ULONG W)       /* 13 bits: number 0-10, 11 has to be 0, 12 constant */
{
    return (W & 0x800) == 0 && Source(C, W & 0x1000 ? 2 : 0, W & 0x7FF);
}

static BOOLEAN Target(DRAW_CODE *C, ULONG Num)
{
    if (Num >= REG_LIMIT)
        return FALSE;
    UseReg(C, Num);
    return TRUE;
}

/* one instruction; exactly the forms that sm2.c makes, everything else is refused */
static BOOLEAN Instruction(ULONGLONG Word, DRAW_CODE *C, BOOLEAN *End)
{
    const ULONG lo = (ULONG)Word, hi = (ULONG)(Word >> 32) & ~(HI_SS | HI_SY), dst = hi & 0xFF;
    ULONG       op, k;

    switch (hi >> 29) {
    case 0:                             /* flow */
        if (lo != 0)
            return FALSE;
        if ((hi & ~0x700u) == 0)        /* nop, with a repeat */
            return TRUE;
        if (hi == 5u << 23) {
            C->Kills = TRUE;
            return C->Pixel;
        }
        *End = hi == 6u << 23;
        return *End;
    case 1:                             /* move and convert */
        switch (hi & ~0xFFu) {
        case 0x20000000u | 1u << 14 | 1u << 18:                         /* number, or an indexed constant */
            if ((lo & ~0x3FFu) == 0xC00) {
                C->Indexed = TRUE;
                return Target(C, dst);
            }
            return lo < REG_LIMIT && Source(C, 0, lo) && Target(C, dst);
        case 0x20000000u | 1u << 14 | 1u << 18 | 1u << 21:              /* constant */
            return lo < 0x800 && Source(C, 2, lo) && Target(C, dst);
        case 0x20000000u | 1u << 14 | 3u << 18:                         /* whole number -> number */
            return lo < REG_LIMIT && Source(C, 0, lo) && Target(C, dst);
        case 0x20000000u | 4u << 14 | 1u << 18:                         /* number -> hr0.x */
            C->Half = 1;
            return dst == 0 && lo < REG_LIMIT && Source(C, 0, lo);
        case 0x20000000u | 4u << 14 | 4u << 18:                         /* hr0.x -> a0.x */
            C->Half = 1;
            return dst == REG_A0 && lo == 0;
        default:
            return FALSE;
        }
    case 2:                             /* two sources */
        op = hi >> 21 & 63;
        if ((hi & 0x18100000u) != 0x00100000u || (hi & 0x00086B00u) != 0)       /* full size; no repeat, no other flag */
            return FALSE;
        if (op == 0x39) {               /* a value from the corners: bary.f dst, #n, r0.x */
            const ULONG n = lo & 0x7FF;

            if (!C->Pixel || (lo & ~0x7FFu) != 4u << 11 || (hi & 0x00070400u) != 0)
                return FALSE;
            if (n + 1 > C->Values)
                C->Values = n + 1;
            UseReg(C, 0);
            return n < 64 && Target(C, dst);
        }
        if ((hi & 0x00008000u) != 0 || (op != 5 && (hi & 0x00070000u) != 0) || (hi >> 16 & 7) > 5)
            return FALSE;
        switch (op) {
        case 0: case 1: case 2: case 3:                                 /* add min max mul */
            return Source2(C, lo & 0xFFFF) && Source2(C, lo >> 16) && Target(C, dst);
        case 5:                                                         /* cmps, also into p0.x */
            return Source2(C, lo & 0xFFFF) && Source2(C, lo >> 16) && (dst == REG_P0 || Target(C, dst));
        case 4: case 6: case 9: case 11:                                /* sign absneg floor rndne */
            return (lo >> 16) == 0 && Source2(C, lo) && Target(C, dst);
        default:
            return FALSE;
        }
    case 3:                             /* mad and select; bits 13 and 29: repeat and half forms that are not used */
        op = hi >> 23 & 15;
        if ((op != 7 && op != 9) || (hi & 0x18007B00u) != 0 || (lo & 1u << 13) != 0 || (lo & 1u << 29) != 0)
            return FALSE;
        return Source3(C, lo & 0x1FFF) && Source3(C, lo >> 16 & 0x1FFF) && Source(C, 0, hi >> 15 & 0xFF) && Target(C, dst);
    case 4:                             /* 1/x, 1/sqrt, log2, exp2, sin, cos; a register only */
        op = hi >> 21 & 63;
        if (op > 5 || (hi & 0x181FFF00u) != 0x00100000u || (lo & 0xFFFF3F00u) != 0)
            return FALSE;
        return Source(C, 0, lo & 0xFF) && Target(C, dst);
    case 5:                             /* sam, samb, saml: full size, the same unit for both parts; HI_SS is part of the type here */
        op = hi >> 22 & 31;
        if (op == 14 || op == 15) {     /* dsx, dsy: one number in, one out */
            if (((ULONG)(Word >> 32) & 0x083FFF00u) != 0x00001100u || (lo & 0xFFFFFE01u) != 1 || !C->Pixel)
                return FALSE;
            C->Slopes = TRUE;
            return Source(C, 0, lo >> 1 & 0xFF) && Target(C, dst);
        }
        if (op < 3 || op > 5 || ((ULONG)(Word >> 32) & 0x083EF000u) != 0x00001000u || (lo & 1) != 1 || (lo & 0x001E0000u) != 0 || lo >> 29 != 0)
            return FALSE;
        if ((lo >> 21 & 15) != (lo >> 25 & 15) || (hi >> 8 & 15) == 0 || !C->Pixel)
            return FALSE;
        for (k = 0; k < (hi >> 16 & 1 ? 3u : 2u); k++) {
            if (!Source(C, 0, (lo >> 1 & 0xFF) + k))
                return FALSE;
        }
        if (op != 3 ? !Source(C, 0, lo >> 9 & 0xFF) : (lo & 0x1FE00u) != 0)
            return FALSE;
        C->Samplers |= 1u << (lo >> 21 & 15);
        return Target(C, dst) && Target(C, dst + 3);
    default:
        return FALSE;
    }
}

BOOLEAN DrawReadCode(const ULONGLONG *Code, ULONG Bytes, BOOLEAN Pixel, DRAW_CODE *C)
{
    const ULONG n = Bytes / 8;
    BOOLEAN     end = FALSE;
    ULONG       i;

    RtlZeroMemory(C, sizeof(*C));
    C->Pixel = Pixel;
    if (n == 0 || (Bytes & 31) != 0 || n > 2048)
        return FALSE;
    for (i = 0; i < n; i++) {
        BOOLEAN e = FALSE;

        if (!Instruction(Code[i], C, &e))
            return FALSE;
        if (end && Code[i] != 0)        /* only empty ones after the end: the chip reads ahead */
            return FALSE;
        end |= e;
    }
    C->Units = n / 4;
    if (C->Regs == 0)
        C->Regs = 1;
    return end && Code[n - 1] == 0 && Code[n - 2] == 0 && Code[n - 3] == 0;
}

/* ---- formats ---- */

#define X_ A3XX_TEX_X
#define Y_ A3XX_TEX_Y
#define Z_ A3XX_TEX_Z
#define W_ A3XX_TEX_W
#define O_ A3XX_TEX_ZERO
#define I_ A3XX_TEX_ONE
#define SW(x, y, z, w) (A3_TEX_CONST0_SWIZ_X(x) | A3_TEX_CONST0_SWIZ_Y(y) | A3_TEX_CONST0_SWIZ_Z(z) | A3_TEX_CONST0_SWIZ_W(w))
#define NO 0xFF
#define RAW_88 0x38385752u              /* no format of Direct3D */

/* fd3_format.c; Out = what the pixel program writes (fd3_fs_output_format) */
static const struct {
    ULONG Format;                       /* D3DFORMAT */
    UCHAR Unit, Block, Tex, Color, Swap, Out;
    ULONG Swiz;
} g_Fmt[] = {
    {21, 4, 1, TFMT_8_8_8_8_UNORM, RB_R8G8B8A8_UNORM, A3_WXYZ, RB_R8G8B8A8_UNORM, SW(Z_, Y_, X_, W_)},  /* A8R8G8B8 */
    {22, 4, 1, TFMT_8_8_8_8_UNORM, RB_R8G8B8A8_UNORM, A3_WXYZ, RB_R8G8B8A8_UNORM, SW(Z_, Y_, X_, I_)},  /* X8R8G8B8 */
    {32, 4, 1, TFMT_8_8_8_8_UNORM, RB_R8G8B8A8_UNORM, A3_WZYX, RB_R8G8B8A8_UNORM, SW(X_, Y_, Z_, W_)},  /* A8B8G8R8 */
    {33, 4, 1, TFMT_8_8_8_8_UNORM, RB_R8G8B8A8_UNORM, A3_WZYX, RB_R8G8B8A8_UNORM, SW(X_, Y_, Z_, I_)},  /* X8B8G8R8 */
    {23, 2, 1, TFMT_5_6_5_UNORM, RB_R5G6B5_UNORM, A3_WXYZ, RB_R5G6B5_UNORM, SW(Z_, Y_, X_, I_)},        /* R5G6B5 */
    {25, 2, 1, TFMT_5_5_5_1_UNORM, NO, 0, 0, SW(Z_, Y_, X_, W_)},                                       /* A1R5G5B5 */
    {26, 2, 1, TFMT_4_4_4_4_UNORM, NO, 0, 0, SW(Z_, Y_, X_, W_)},                                       /* A4R4G4B4 */
    {24, 2, 1, TFMT_5_5_5_1_UNORM, NO, 0, 0, SW(Z_, Y_, X_, I_)},                                       /* X1R5G5B5 */
    {30, 2, 1, TFMT_4_4_4_4_UNORM, NO, 0, 0, SW(Z_, Y_, X_, I_)},                                       /* X4R4G4B4 */
    {28, 1, 1, TFMT_8_UNORM, RB_A8_UNORM, A3_WZYX, RB_A8_UNORM, SW(O_, O_, O_, X_)},                    /* A8 */
    {50, 1, 1, TFMT_8_UNORM, RB_R8_UNORM, A3_WZYX, RB_R8G8B8A8_UNORM, SW(X_, X_, X_, I_)},              /* L8 */
    {51, 2, 1, TFMT_8_8_UNORM, RB_R8G8_UNORM, A3_WZYX, RB_R8G8_UNORM, SW(X_, X_, X_, Y_)},              /* A8L8 */
    {60, 2, 1, TFMT_8_8_SNORM, NO, 0, 0, SW(X_, Y_, I_, I_)},                                           /* V8U8 */
    {63, 4, 1, TFMT_8_8_8_8_SNORM, NO, 0, 0, SW(X_, Y_, Z_, W_)},                                       /* Q8W8V8U8 */
    {64, 4, 1, TFMT_16_16_SNORM, NO, 0, 0, SW(X_, Y_, I_, I_)},                                         /* V16U16 */
    {34, 4, 1, TFMT_16_16_UNORM, RB_R16G16_UNORM, A3_WZYX, RB_R16G16_UNORM, SW(X_, Y_, I_, I_)},        /* G16R16 */
    {112, 4, 1, TFMT_16_16_FLOAT, RB_R16G16_FLOAT, A3_WZYX, RB_R16G16B16A16_FLOAT, SW(X_, Y_, I_, I_)}, /* G16R16F */
    {113, 8, 1, TFMT_16_16_16_16_FLOAT, RB_R16G16B16A16_FLOAT, A3_WZYX, RB_R16G16B16A16_FLOAT, SW(X_, Y_, Z_, W_)}, /* A16B16G16R16F */
    {36, 8, 1, TFMT_16_16_16_16_UNORM, RB_R16G16B16A16_UNORM, A3_WZYX, RB_R16G16B16A16_UNORM, SW(X_, Y_, Z_, W_)},  /* A16B16G16R16 */
    {81, 2, 1, TFMT_16_UNORM, NO, 0, 0, SW(X_, X_, X_, I_)},                                            /* L16 */
    {114, 4, 1, TFMT_32_FLOAT, RB_R32_FLOAT, A3_WZYX, RB_R32_FLOAT, SW(X_, I_, I_, I_)},                /* R32F */
    {115, 8, 1, TFMT_32_32_FLOAT, RB_R32G32_FLOAT, A3_WZYX, RB_R32G32_FLOAT, SW(X_, Y_, I_, I_)},       /* G32R32F */
    {116, 16, 1, TFMT_32_32_32_32_FLOAT, RB_R32G32B32A32_FLOAT, A3_WZYX, RB_R32G32B32A32_FLOAT, SW(X_, Y_, Z_, W_)},        /* A32B32G32R32F */
    {RAW_88, 2, 1, TFMT_8_8_UNORM, RB_R8G8_UNORM, A3_WZYX, RB_R8G8_UNORM, SW(X_, Y_, I_, I_)},          /* two bytes as they are */
    {0x31545844, 8, 4, TFMT_DXT1, NO, 0, 0, SW(X_, Y_, Z_, W_)},
    {0x32545844, 16, 4, TFMT_DXT3, NO, 0, 0, SW(X_, Y_, Z_, W_)},       /* DXT2 is stored like DXT3, 4 like 5 */
    {0x33545844, 16, 4, TFMT_DXT3, NO, 0, 0, SW(X_, Y_, Z_, W_)},
    {0x34545844, 16, 4, TFMT_DXT5, NO, 0, 0, SW(X_, Y_, Z_, W_)},
    {0x35545844, 16, 4, TFMT_DXT5, NO, 0, 0, SW(X_, Y_, Z_, W_)},
};

static ULONG Format(ULONG D3d)
{
    ULONG i;

    for (i = 0; i < ARRAYSIZE(g_Fmt) && g_Fmt[i].Format != D3d; i++) {
    }
    return i;                           /* ARRAYSIZE = unknown */
}

/* its numbers may be larger than 1 */
static BOOLEAN IsFloat(ULONG Fmt)
{
    const ULONG c = g_Fmt[Fmt].Color;

    return c == RB_R16G16_FLOAT || c == RB_R16G16B16A16_FLOAT || c == RB_R32_FLOAT || c == RB_R32G32_FLOAT || c == RB_R32G32B32A32_FLOAT;
}

/* types of the corners' values, by D3DDECLTYPE */
static const struct { UCHAR Bytes, Format, Swap; } g_Type[] = {
    {4, VFMT_32_FLOAT, A3_WZYX}, {8, VFMT_32_32_FLOAT, A3_WZYX}, {12, VFMT_32_32_32_FLOAT, A3_WZYX}, {16, VFMT_32_32_32_32_FLOAT, A3_WZYX},
    {4, VFMT_8_8_8_8_UNORM, A3_WXYZ},                                                       /* D3DCOLOR: blue first */
    {4, VFMT_8_8_8_8_UINT, A3_WZYX}, {4, VFMT_16_16_SINT, A3_WZYX}, {8, VFMT_16_16_16_16_SINT, A3_WZYX},    /* as whole numbers */
    {4, VFMT_8_8_8_8_UNORM, A3_WZYX}, {4, VFMT_16_16_SNORM, A3_WZYX}, {8, VFMT_16_16_16_16_SNORM, A3_WZYX},
    {4, VFMT_16_16_UNORM, A3_WZYX}, {8, VFMT_16_16_16_16_UNORM, A3_WZYX},
    {4, VFMT_10_10_10_2_UINT, A3_WZYX}, {4, VFMT_10_10_10_2_SNORM, A3_WZYX},
    {4, VFMT_16_16_FLOAT, A3_WZYX}, {8, VFMT_16_16_16_16_FLOAT, A3_WZYX},
};

static ULONG Log2(ULONG V)
{
    ULONG n = 0;

    while (V >>= 1)
        n++;
    return n;
}

/* ---- checks ---- */

#define SIZE_LIMIT 4096                 /* longest side of a picture */

static ULONGLONG PictureEnd(ULONG F, ULONG Width, ULONG Height, ULONG Pitch, ULONG Offset)
{
    const ULONG f = Format(F);

    if (f == ARRAYSIZE(g_Fmt) || g_Fmt[f].Color == NO || Width == 0 || Width > SIZE_LIMIT || Height == 0 || Height > SIZE_LIMIT ||
        Pitch < T550_PITCH(Width * g_Fmt[f].Unit, g_Fmt[f].Unit) || Pitch > 0x20000 || (Pitch & (T550_PITCH_UNIT(g_Fmt[f].Unit) - 1)) != 0 ||
        (Offset & 127) != 0)
        return 0;
    return Offset + (ULONGLONG)Pitch * Height;
}

ULONGLONG DrawTargetEnd(const T550_CMD_DRAW_DATA *D)
{
    return PictureEnd(D->Format, D->Width, D->Height, D->Pitch, D->Offset);
}

const T550_TARGET *DrawOthers(const T550_CMD_DRAW_DATA *D)
{
    return (const T550_TARGET *)((const T550_TEXTURE *)(D + 1) + D->Textures);
}

ULONGLONG DrawOtherEnd(const T550_CMD_DRAW_DATA *D, ULONG N)
{
    const T550_TARGET *t = DrawOthers(D) + N;

    return PictureEnd(t->Format, D->Width, D->Height, t->Pitch, t->Offset);
}

/* the clip planes: a * x + b * y + c * z + d * w >= 0 for every place that is drawn */
static const ULONG *Planes(const T550_CMD_DRAW_DATA *D)
{
    return (const ULONG *)(DrawOthers(D) + D->More);
}

ULONGLONG DrawDepthEnd(const T550_CMD_DRAW_DATA *D)
{
    const ULONG unit = T550_DEPTH_BYTES(D->ZFormat);

    if (unit == 0 || D->ZPitch < T550_PITCH(D->Width * unit, unit) || D->ZPitch > 0x20000 || (D->ZPitch & (T550_PITCH_UNIT(unit) - 1)) != 0 ||
        (D->ZOffset & 255) != 0)
        return 0;
    return D->ZOffset + (ULONGLONG)D->ZPitch * D->Height;
}

ULONGLONG DrawTextureEnd(const T550_TEXTURE *T)
{
    const ULONG f = Format(T->Format);
    ULONGLONG   end = 0;
    ULONG       i, unit, block;

    if (f == ARRAYSIZE(g_Fmt) || T->Width == 0 || T->Width > SIZE_LIMIT || T->Height == 0 || T->Height > SIZE_LIMIT || T->Levels == 0 || T->Levels > T550_LEVELS ||
        (T->Levels > 1 && Log2(max(T->Width, T->Height)) < T->Levels - 1) || T->Cube > 1 || (T->Cube && T->Width != T->Height))
        return 0;
    unit = g_Fmt[f].Unit;
    block = g_Fmt[f].Block;
    if (T->Pitch < T550_PITCH((T->Width + block - 1) / block * unit, unit) || T->Pitch > 0x20000 || (T->Pitch & (T550_PITCH_UNIT(unit) - 1)) != 0)
        return 0;
    for (i = 0; i < T->Levels; i++) {
        const ULONG     rows = (max(T->Height >> i, 1u) + block - 1) / block;
        const ULONGLONG e = T->Offset[i] + (ULONGLONG)T550_LEVEL_PITCH(T->Pitch, i, unit) * rows * (T->Cube ? 6 : 1);

        if ((T->Offset[i] & (T550_TEXTURE_UNIT - 1)) != 0)
            return 0;
        if (e > end)
            end = e;
    }
    return end;
}

static const DRAW_ITEM *Item(const DRAW_ITEM *Items, ULONG Count, ULONG N, BOOLEAN Code)
{
    return N < Count && Items[N].IsCode == Code ? &Items[N] : NULL;
}

static BOOLEAN Free4(ULONG Reg)         /* the first number of a whole register */
{
    return Reg < REG_LIMIT && (Reg & 3) == 0;
}

static BOOLEAN Consts(const DRAW_ITEM *Items, ULONG Count, ULONG N, ULONG Num, const DRAW_CODE *C)
{
    const DRAW_ITEM *i;

    if (Num == 0)
        return C->Consts == 0 && !C->Indexed;
    i = Item(Items, Count, N, FALSE);
    return i && Num <= T550_CONSTS && C->Consts <= Num && (ULONGLONG)Num * 16 <= i->Bytes;
}

static ULONG LinkValues(const T550_CMD_DRAW_DATA *D)
{
    ULONG i, k, n = 0;

    for (i = 0; i < D->Links; i++)
        for (k = 0; k < 4; k++)
            n += D->Link[i].Mask >> k & 1;
    return n;
}

BOOLEAN DrawCheck(const T550_CMD_DRAW_DATA *D, ULONG Bytes, const DRAW_ITEM *Items, ULONG Count)
{
    const T550_TEXTURE *t = (const T550_TEXTURE *)(D + 1);
    const DRAW_ITEM    *vs, *ps, *ix;
    ULONG               i, k, seen = 0;

    if (Bytes < sizeof(*D) || D->Textures > T550_TEXTURES || D->More >= T550_TARGETS || D->Shape >> 4 > T550_PLANES || (D->Shape & 15) > T550_SHAPE_POINTS ||
        Bytes != sizeof(*D) + D->Textures * sizeof(T550_TEXTURE) + D->More * sizeof(T550_TARGET) + (D->Shape >> 4) * 16u ||
        D->Streams == 0 || D->Streams > T550_STREAMS || D->Links > T550_LINKS)
        return FALSE;
    vs = Item(Items, Count, D->VsCode, TRUE);
    ps = Item(Items, Count, D->PsCode, TRUE);
    if (!vs || !ps || vs->Code.Pixel || !ps->Code.Pixel || ps->Code.Indexed)
        return FALSE;
    if (!Consts(Items, Count, D->VsConst, D->VsConsts, &vs->Code) || !Consts(Items, Count, D->PsConst, D->PsConsts, &ps->Code) ||
        D->VsConsts + D->PsConsts > T550_CONSTS)
        return FALSE;
    if (D->Prim < 1 || D->Prim > 6 || D->Count == 0 || D->Count > 0x100000 || D->Vertices == 0 || D->Vertices > 0x10000)
        return FALSE;
    /* corners: the highest one that can be asked for has to be inside every stream */
    for (i = 0; i < D->Streams; i++) {
        const T550_STREAM *s = &D->Stream[i];
        const DRAW_ITEM   *data = Item(Items, Count, s->Item, FALSE);

        if (!data || s->Type >= ARRAYSIZE(g_Type) || s->Stride > 511 || !Free4(s->Reg) ||
            s->Offset + (ULONGLONG)s->Stride * (D->Vertices - 1) + g_Type[s->Type].Bytes > data->Bytes)
            return FALSE;
    }
    if (D->IndexItem == T550_NO_ITEM) {
        if (D->Count > D->Vertices)
            return FALSE;
    } else {
        ix = Item(Items, Count, D->IndexItem, FALSE);
        if (!ix || (D->IndexBytes != 2 && D->IndexBytes != 4) || (D->IndexOffset & 3) != 0 ||
            D->IndexOffset + (ULONGLONG)D->Count * D->IndexBytes > ix->Bytes)
            return FALSE;
        for (i = 0; i < D->Count; i++) {
            const UCHAR *p = ix->Data + D->IndexOffset;

            if ((D->IndexBytes == 2 ? ((const USHORT *)p)[i] : ((const ULONG *)p)[i]) >= D->Vertices)
                return FALSE;
        }
    }
    /* the programs fit together */
    if (!Free4(D->Position) || !Free4(D->Color) || (D->PointReg != T550_NO_REG && D->PointReg >= REG_LIMIT))
        return FALSE;
    for (i = 0; i < D->More; i++) {
        if (!Free4(DrawOthers(D)[i].Reg))
            return FALSE;
    }
    for (i = 0; i < D->Links; i++) {
        if ((D->Link[i].Reg != T550_NO_REG && !Free4(D->Link[i].Reg)) || D->Link[i].Mask == 0 || D->Link[i].Mask > 15)
            return FALSE;
    }
    if (ps->Code.Values > LinkValues(D))
        return FALSE;
    if (D->Clip.Left < 0 || D->Clip.Top < 0 || D->Clip.Left >= D->Clip.Right || D->Clip.Top >= D->Clip.Bottom ||
        (ULONG)D->Clip.Right > D->Width || (ULONG)D->Clip.Bottom > D->Height)
        return FALSE;
    for (i = 0; i < D->Textures; i++) {
        if (t[i].Unit >= T550_TEXTURES || (seen >> t[i].Unit & 1) != 0)
            return FALSE;
        seen |= 1u << t[i].Unit;
        for (k = 0; k < 3; k++) {
            if ((t[i].Samp0 >> (6 + 3 * k) & 7) > A3XX_TEX_MIRROR_CLAMP)
                return FALSE;
        }
        if ((t[i].Samp0 >> 2 & 3) == 3 || (t[i].Samp0 >> 4 & 3) == 3 || (t[i].Samp0 >> 15 & 7) > 4)
            return FALSE;
    }
    return (ps->Code.Samplers & ~seen) == 0;    /* no texture without a place */
}

/* ---- commands ---- */

#define P0(reg, n) (((ULONG)(n) - 1) << 16 | (reg))
#define P3(op, n)  (0xC0000000u | ((ULONG)(n) - 1) << 16 | (ULONG)(op) << 8)
#define UNUSED     252                  /* r63.x */

static ULONG *One(ULONG *o, ULONG Reg, ULONG V)
{
    o[0] = P0(Reg, 1);
    o[1] = V;
    return o + 2;
}

static ULONG *Two(ULONG *o, ULONG Reg, ULONG A, ULONG B)
{
    o[0] = P0(Reg, 2);
    o[1] = A;
    o[2] = B;
    return o + 3;
}

static ULONG *Zeros(ULONG *o, ULONG Reg, ULONG N)
{
    *o++ = P0(Reg, N);
    while (N--)
        *o++ = 0;
    return o;
}

static ULONG *Cmd(ULONG *o, ULONG Op, ULONG V)
{
    o[0] = P3(Op, 1);
    o[1] = V;
    return o + 2;
}

static ULONG *Load(ULONG *o, ULONG Block, ULONG Type, ULONG Units, ULONG Pa)
{
    o[0] = P3(CP_LOAD_STATE, 2);
    o[1] = A3_SS_INDIRECT << 16 | Block << 19 | Units << 22;
    o[2] = Pa | Type;
    return o + 3;
}

static ULONG *LoadHere(ULONG *o, ULONG Block, ULONG Type, ULONG Off, ULONG Units, ULONG Words)    /* the words follow */
{
    o[0] = P3(CP_LOAD_STATE, 2 + Words);
    o[1] = Off | A3_SS_DIRECT << 16 | Block << 19 | Units << 22;
    o[2] = Type;
    return o + 3;
}

static ULONG *DrawInit(ULONG *o, ULONG Prim, ULONG Src, ULONG Size, ULONG Seen, ULONG Count, ULONG Words)
{
    o[0] = P3(CP_DRAW_INDX, Words);
    o[1] = 0;
    o[2] = Prim | Src << 6 | Seen << 9 | (Size & 1) << 11 | (Size >> 1) << 13 | 1u << 14;
    o[3] = Count;
    return o + 4;
}

static ULONG *Invalidate(ULONG *o)      /* what the chip remembers of the memory */
{
    return Two(o, REG_UCHE_CACHE_INVALIDATE0_REG, 0,
               A3_UCHE_CACHE_INVALIDATE1_REG_OPCODE(A3_INVALIDATE) | A3_UCHE_CACHE_INVALIDATE1_REG_ENTIRE_CACHE);
}

ULONG DrawBegin(ULONG *Out)             /* fd3_emit_restore */
{
    ULONG *o = Out, i;

    o = Cmd(o, CP_WAIT_FOR_IDLE, 0);
    o = Cmd(o, CP_INVALIDATE_STATE, 0x7FFF);
    o = One(o, REG_PC_VERTEX_REUSE_BLOCK_CNTL, 0xB);
    o = One(o, REG_GRAS_SC_CONTROL, A3_GRAS_SC_CONTROL_RENDER_MODE(RB_RENDERING_PASS) | A3_GRAS_SC_CONTROL_MSAA_SAMPLES(A3_MSAA_ONE));
    o = Two(o, REG_RB_MSAA_CONTROL, A3_RB_MSAA_CONTROL_DISABLE | A3_RB_MSAA_CONTROL_SAMPLES(A3_MSAA_ONE) | A3_RB_MSAA_CONTROL_SAMPLE_MASK(0xFFFF), 0);
    o = One(o, REG_GRAS_CL_GB_CLIP_ADJ, 0);
    o = One(o, REG_GRAS_TSE_DEBUG_ECO, 1);
    o = One(o, REG_TPL1_TP_VS_TEX_OFFSET, 0);
    o = One(o, REG_TPL1_TP_FS_TEX_OFFSET, A3_TPL1_TP_FS_TEX_OFFSET_SAMPLEROFFSET(16) | A3_TPL1_TP_FS_TEX_OFFSET_MEMOBJOFFSET(16) |
            A3_TPL1_TP_FS_TEX_OFFSET_BASETABLEPTR(14 * 16));
    o = Zeros(o, REG_VPC_VARY_CYLWRAP_ENABLE_0, 2);
    o = One(o, REG_UNKNOWN_0E43, 1);
    o = One(o, REG_UNKNOWN_0F03, 1);
    o = One(o, REG_SP_MODE_CONTROL, A3_SP_MODE_CONTROL_UNK0 | A3_SP_MODE_CONTROL_CONSTANT_DEMOTION_ENABLE);
    o = One(o, REG_UNKNOWN_0C3D, 1);
    o = One(o, REG_HLSQ_PERFCOUNTER0_SELECT, 0);
    o = Zeros(o, REG_HLSQ_CONST_VSPRESV_RANGE_REG, 2);
    o = Cmd(o, CP_WAIT_FOR_IDLE, 0);
    o = Invalidate(o);
    o = One(o, REG_GRAS_CL_CLIP_CNTL, 0);
    o = Two(o, REG_GRAS_SU_POINT_MINMAX, 0xFFC00010, 0x00000008);
    o = One(o, REG_PC_RESTART_INDEX, 0xFFFFFFFF);
    o = One(o, REG_RB_WINDOW_OFFSET, 0);
    for (i = 0; i < 6; i++)
        o = Zeros(o, REG_GRAS_CL_USER_PLANE0_X + 4 * i, 4);
    o = One(o, REG_PC_VSTREAM_CONTROL, 0);
    o = Cmd(o, CP_EVENT_WRITE, EV_CACHE_FLUSH);
    o = DrawInit(o, DI_PT_POINTLIST_PSIZE, DI_SRC_SEL_AUTO_INDEX, 0, A3_IGNORE_VISIBILITY, 0, 3);     /* this version of the chip needs an empty one */
    *o++ = P3(CP_NOP, 4);
    *o++ = 0;
    *o++ = 0;
    *o++ = 0;
    *o++ = 0;
    o = Cmd(o, CP_WAIT_FOR_IDLE, 0);
    return (ULONG)(o - Out);
}

ULONG DrawSync(ULONG *Out)
{
    ULONG *o = Out;

    o = Cmd(o, CP_EVENT_WRITE, EV_CACHE_FLUSH);
    o = Cmd(o, CP_WAIT_FOR_IDLE, 0);
    o = Invalidate(o);
    return (ULONG)(o - Out);
}

/* fd3_program_emit */
static ULONG *Programs(ULONG *o, const T550_CMD_DRAW_DATA *D, const DRAW_ITEM *Vs, const DRAW_ITEM *Fs)
{
    const DRAW_CODE *v = &Vs->Code, *f = &Fs->Code;
    const ULONG      values = LinkValues(D), mode = D->VsConsts + D->PsConsts > 256;
    ULONG            vbuf = A3_BUFFER, fbuf = A3_BUFFER, vsize = v->Units, fsize = f->Units, foff, vregs = v->Regs, fregs = max(f->Regs, D->Color / 4u + 1), i, k, at;
    ULONG            interp[4] = {0}, flat[2] = {0}, sprite[4] = {0};

    /* the memory for programs holds 256 units; long ones are read as they run */
    if (fsize + vsize > 128) {
        if (fsize < 112) {
            vbuf = A3_CACHE;
            vsize = 256 - fsize;
        } else if (vsize < 112) {
            fbuf = A3_CACHE;
            fsize = 256 - vsize;
        } else {
            vbuf = fbuf = A3_CACHE;
            vsize = fsize = 192;
        }
    }
    foff = fbuf == A3_BUFFER ? 128 - fsize : 256 - fsize;
    for (i = 0; i < D->More; i++)
        fregs = max(fregs, DrawOthers(D)[i].Reg / 4 + 1);
    vregs = max(vregs, D->Position / 4u + 1);
    for (i = 0; i < D->Streams; i++)
        vregs = max(vregs, D->Stream[i].Reg / 4u + 1);
    for (i = 0; i < D->Links; i++) {
        if (D->Link[i].Reg != T550_NO_REG)
            vregs = max(vregs, D->Link[i].Reg / 4u + 1);
    }
    if (D->PointReg != T550_NO_REG)
        vregs = max(vregs, D->PointReg / 4u + 1);

    *o++ = P0(REG_HLSQ_CONTROL_0_REG, 6);
    *o++ = A3_HLSQ_CONTROL_0_REG_FSTHREADSIZE(A3_FOUR_QUADS) | A3_HLSQ_CONTROL_0_REG_FSSUPERTHREADENABLE | A3_HLSQ_CONTROL_0_REG_CONSTMODE(mode) |
           A3_HLSQ_CONTROL_0_REG_SPSHADERRESTART | A3_HLSQ_CONTROL_0_REG_SPCONSTFULLUPDATE;
    *o++ = A3_HLSQ_CONTROL_1_REG_VSTHREADSIZE(A3_TWO_QUADS) | A3_HLSQ_CONTROL_1_REG_VSSUPERTHREADENABLE |
           A3_HLSQ_CONTROL_1_REG_FRAGCOORDXYREGID(UNUSED) | A3_HLSQ_CONTROL_1_REG_FRAGCOORDZWREGID(UNUSED);
    *o++ = A3_HLSQ_CONTROL_2_REG_PRIMALLOCTHRESHOLD(31) | A3_HLSQ_CONTROL_2_REG_FACENESSREGID(UNUSED);
    *o++ = A3_HLSQ_CONTROL_3_REG_IJPERSPCENTERREGID(values ? 0 : UNUSED) | A3_HLSQ_CONTROL_3_REG_IJNONPERSPCENTERREGID(UNUSED) |
           A3_HLSQ_CONTROL_3_REG_IJPERSPCENTROIDREGID(UNUSED) | A3_HLSQ_CONTROL_3_REG_IJNONPERSPCENTROIDREGID(UNUSED);
    *o++ = A3_HLSQ_VS_CONTROL_REG_CONSTLENGTH(D->VsConsts) | A3_HLSQ_VS_CONTROL_REG_CONSTSTARTOFFSET(0) | A3_HLSQ_VS_CONTROL_REG_INSTRLENGTH(vsize);
    *o++ = A3_HLSQ_FS_CONTROL_REG_CONSTLENGTH(D->PsConsts) | A3_HLSQ_FS_CONTROL_REG_CONSTSTARTOFFSET(128) | A3_HLSQ_FS_CONTROL_REG_INSTRLENGTH(fsize);
    o = One(o, REG_SP_SP_CTRL_REG, A3_SP_SP_CTRL_REG_CONSTMODE(mode) | A3_SP_SP_CTRL_REG_SLEEPMODE(1) | A3_SP_SP_CTRL_REG_L0MODE(0));
    o = One(o, REG_SP_VS_LENGTH_REG, A3_SP_VS_LENGTH_REG_SHADERLENGTH(v->Units));
    *o++ = P0(REG_SP_VS_CTRL_REG0, 3);
    *o++ = A3_SP_VS_CTRL_REG0_THREADMODE(A3_MULTI) | A3_SP_VS_CTRL_REG0_INSTRBUFFERMODE(vbuf) | (vbuf == A3_CACHE ? A3_SP_VS_CTRL_REG0_CACHEINVALID : 0) |
           A3_SP_VS_CTRL_REG0_HALFREGFOOTPRINT(v->Half) | A3_SP_VS_CTRL_REG0_FULLREGFOOTPRINT(vregs) | A3_SP_VS_CTRL_REG0_THREADSIZE(A3_TWO_QUADS) |
           A3_SP_VS_CTRL_REG0_SUPERTHREADMODE | A3_SP_VS_CTRL_REG0_LENGTH(vsize);
    *o++ = A3_SP_VS_CTRL_REG1_CONSTLENGTH(D->VsConsts) | A3_SP_VS_CTRL_REG1_INITIALOUTSTANDING(4u * D->Streams) |
           A3_SP_VS_CTRL_REG1_CONSTMAXID(D->VsConsts ? D->VsConsts - 1 : 0);
    *o++ = A3_SP_VS_PARAM_REG_POSREGID(D->Position) | A3_SP_VS_PARAM_REG_PSIZEREGID(D->PointReg != T550_NO_REG ? D->PointReg : UNUSED) |
           A3_SP_VS_PARAM_REG_TOTALVSOUTVAR(D->Links);
    for (i = 0; i < D->Links; i += 2) {
        ULONG w = 0;

        for (k = 0; k < 2; k++) {
            const T550_LINK *l = &D->Link[i + k];
            const ULONG      reg = i + k < D->Links && l->Reg != T550_NO_REG ? l->Reg : 0, mask = i + k < D->Links ? l->Mask : 0;    /* not worked out: any register (ir3_link_shaders) */

            w |= k == 0 ? A3_SP_VS_OUT0_REG_A_REGID(reg) | A3_SP_VS_OUT0_REG_A_COMPMASK(mask)
                        : A3_SP_VS_OUT0_REG_B_REGID(reg) | A3_SP_VS_OUT0_REG_B_COMPMASK(mask);
        }
        o = One(o, REG_SP_VS_OUT0_REG + i / 2, w);
    }
    for (i = 0, at = 0; i < D->Links; i += 4) {
        ULONG w = 0;

        for (k = 0; k < 4; k++) {       /* places of the values; 8 = after the position */
            const ULONG mask = i + k < D->Links ? D->Link[i + k].Mask : 0;
            ULONG       c, loc = mask ? at : 0;

            w |= (loc + 8) << (8 * k);
            for (c = 0; c < 4; c++) {
                if (!(mask >> c & 1))
                    continue;
                if (D->Link[i + k].Flat == T550_LINK_FLAT) {
                    interp[at / 16] |= (ULONG)A3_FLAT << (at % 16 * 2);
                    flat[at / 32] |= 1u << (at % 32);
                } else if (D->Link[i + k].Flat == T550_LINK_SPRITE) {   /* fd3_program.c: 1 = across, 2 = down; the others are fixed */
                    if (c < 2)
                        sprite[at / 16] |= (c + 1) << (at % 16 * 2);
                    else
                        interp[at / 16] |= (ULONG)(c == 2 ? A3_ZERO : A3_ONE) << (at % 16 * 2);
                }
                at++;
            }
        }
        o = One(o, REG_SP_VS_VPC_DST0_REG + i / 4, w);
    }
    o = Two(o, REG_SP_VS_OBJ_OFFSET_REG, 0, Vs->Pa);
    o = Zeros(o, REG_SP_VS_PVT_MEM_PARAM, 3);
    o = One(o, REG_SP_FS_LENGTH_REG, A3_SP_FS_LENGTH_REG_SHADERLENGTH(f->Units));
    *o++ = P0(REG_SP_FS_CTRL_REG0, 2);
    *o++ = A3_SP_FS_CTRL_REG0_THREADMODE(A3_MULTI) | A3_SP_FS_CTRL_REG0_INSTRBUFFERMODE(fbuf) | (fbuf == A3_CACHE ? A3_SP_FS_CTRL_REG0_CACHEINVALID : 0) |
           A3_SP_FS_CTRL_REG0_HALFREGFOOTPRINT(0) | A3_SP_FS_CTRL_REG0_FULLREGFOOTPRINT(fregs) | A3_SP_FS_CTRL_REG0_INOUTREGOVERLAP |
           A3_SP_FS_CTRL_REG0_THREADSIZE(A3_FOUR_QUADS) | A3_SP_FS_CTRL_REG0_SUPERTHREADMODE | (f->Samplers || f->Slopes ? A3_SP_FS_CTRL_REG0_PIXLODENABLE : 0) |
           A3_SP_FS_CTRL_REG0_LENGTH(fsize);
    *o++ = A3_SP_FS_CTRL_REG1_CONSTLENGTH(D->PsConsts) | A3_SP_FS_CTRL_REG1_INITIALOUTSTANDING(values ? 2 : 0) |
           A3_SP_FS_CTRL_REG1_CONSTMAXID(D->PsConsts ? D->PsConsts - 1 : 0) | A3_SP_FS_CTRL_REG1_HALFPRECVAROFFSET(63);
    o = Two(o, REG_SP_FS_OBJ_OFFSET_REG, A3_SP_FS_OBJ_OFFSET_REG_CONSTOBJECTOFFSET(max(128u, D->VsConsts)) | A3_SP_FS_OBJ_OFFSET_REG_SHADEROBJOFFSET(foff), Fs->Pa);
    o = Zeros(o, REG_SP_FS_PVT_MEM_PARAM, 3);
    o = One(o, REG_SP_FS_OUTPUT_REG, A3_SP_FS_OUTPUT_REG_DEPTH_REGID(UNUSED) | A3_SP_FS_OUTPUT_REG_MRT(D->More));
    *o++ = P0(REG_SP_FS_MRT0_REG, 4);
    *o++ = A3_SP_FS_MRT0_REG_REGID(D->Color + (D->Format == 28 ? 3 : 0));       /* A8: the chip writes "red" */
    for (i = 0; i < 3; i++)
        *o++ = A3_SP_FS_MRT0_REG_REGID(i < D->More ? DrawOthers(D)[i].Reg + (DrawOthers(D)[i].Format == 28 ? 3 : 0) : UNUSED);
    o = Two(o, REG_VPC_ATTR, A3_VPC_ATTR_TOTALATTR(values) | A3_VPC_ATTR_THRDASSIGN(1) | A3_VPC_ATTR_LMSIZE(1) | (D->PointReg != T550_NO_REG ? A3_VPC_ATTR_PSIZE : 0),
            A3_VPC_PACK_NUMFPNONPOSVAR(values) | A3_VPC_PACK_NUMNONPOSVSVAR(values));
    *o++ = P0(REG_VPC_VARYING_INTERP0_MODE, 4);
    for (i = 0; i < 4; i++)
        *o++ = interp[i];
    *o++ = P0(REG_VPC_VARYING_PS_REPL0_MODE, 4);
    for (i = 0; i < 4; i++)
        *o++ = sprite[i];
    o = Two(o, REG_SP_FS_FLAT_SHAD_MODE_REG_0, flat[0], flat[1]);
    if (vbuf == A3_BUFFER)
        o = Load(o, A3_SB_VERT_SHADER, A3_ST_SHADER, v->Units, Vs->Pa);
    o = One(o, REG_VFD_PERFCOUNTER0_SELECT, 0);
    if (fbuf == A3_BUFFER)
        o = Load(o, A3_SB_FRAG_SHADER, A3_ST_SHADER, f->Units, Fs->Pa);
    return One(o, REG_VFD_PERFCOUNTER0_SELECT, 0);
}

/* V / 255 as a floating point number, without calculating with one */
static ULONG Part255(ULONG V)
{
    ULONGLONG m;
    ULONG     e = 127;

    if (V == 0)
        return 0;
    if (V >= 255)
        return 0x3F800000;
    m = ((ULONGLONG)V << 40) / 255;     /* 40 bits after the point */
    while (m < 1ull << 40) {
        m <<= 1;
        e--;
    }
    return e << 23 | ((ULONG)(m >> 17) & 0x7FFFFF);
}

static USHORT Half(ULONG F)             /* a number from 0 to 1 in 16 bits */
{
    const ULONG e = F >> 23;

    return e < 113 ? 0 : (USHORT)(((e - 112) << 10) + ((F >> 12 & 0x7FF) + 1) / 2);
}

static BOOLEAN Bordered(ULONG Samp0)
{
    return (Samp0 >> 6 & 7) == A3XX_TEX_CLAMP_TO_BORDER || (Samp0 >> 9 & 7) == A3XX_TEX_CLAMP_TO_BORDER || (Samp0 >> 12 & 7) == A3XX_TEX_CLAMP_TO_BORDER;
}

/* fd_setup_border_colors: 64 bytes per texture unit, those of the pixel programs after the first 16; the parts in the order in which they lie in memory */
BOOLEAN DrawBorders(const T550_CMD_DRAW_DATA *D, ULONG *Table)
{
    const T550_TEXTURE *t = (const T550_TEXTURE *)(D + 1);
    BOOLEAN             any = FALSE;
    ULONG               i, k;

    C_ASSERT(DRAW_BORDER_BYTES == 32 * 64);
    for (i = 0; i < D->Textures; i++) {
        ULONG *entry = Table + (16 + t[i].Unit) * 16;
        USHORT small[4] = {0};

        if (!Bordered(t[i].Samp0))
            continue;
        if (!any)
            RtlZeroMemory(Table, DRAW_BORDER_BYTES);
        any = TRUE;
        for (k = 0; k < 4; k++) {       /* red, green, blue, alpha */
            const ULONG from = g_Fmt[Format(t[i].Format)].Swiz >> (4 + 3 * k) & 7, v = Part255(t[i].Border >> (k == 3 ? 24 : 16 - 8 * k) & 255);

            if (from > 3)
                continue;               /* a part that the format does not have */
            entry[8 + from] = v;
            small[from] = Half(v);
        }
        entry[0] = small[0] | (ULONG)small[1] << 16;
        entry[1] = small[2] | (ULONG)small[3] << 16;
    }
    return any;
}

/* emit_textures: samplers, textures, addresses of the levels; a unit that is left out is not read by the program. Border: 0 = no table */
static ULONG *Textures(ULONG *o, const T550_CMD_DRAW_DATA *D, const ULONG *Tex, ULONG Border)
{
    const T550_TEXTURE *t = (const T550_TEXTURE *)(D + 1), *at[T550_TEXTURES] = {0};
    ULONG               i, k, n = 0, pa[T550_TEXTURES] = {0};

    for (i = 0; i < D->Textures; i++) {
        at[t[i].Unit] = &t[i];
        pa[t[i].Unit] = Tex[i];
        n = max(n, t[i].Unit + 1);
    }
    if (n == 0)
        return o;
    o = LoadHere(o, A3_SB_FRAG_TEX, A3_ST_SHADER, 16, n, 2 * n);
    for (i = 0; i < n; i++) {
        *o++ = at[i] ? at[i]->Samp0 & (A3_TEX_SAMP0_CLAMPENABLE | A3_TEX_SAMP0_MIPFILTER_LINEAR | A3_TEX_SAMP0_XY_MAG_MASK | A3_TEX_SAMP0_XY_MIN_MASK |
                                       A3_TEX_SAMP0_WRAP_S_MASK | A3_TEX_SAMP0_WRAP_T_MASK | A3_TEX_SAMP0_WRAP_R_MASK | A3_TEX_SAMP0_ANISO_MASK |
                                       A3_TEX_SAMP0_CUBEMAPSEAMLESSFILTOFF) : 0;
        *o++ = at[i] ? at[i]->Samp1 & (A3_TEX_SAMP1_LOD_BIAS_MASK | A3_TEX_SAMP1_MAX_LOD_MASK | A3_TEX_SAMP1_MIN_LOD_MASK) : 0;
    }
    o = LoadHere(o, A3_SB_FRAG_TEX, A3_ST_CONSTANTS, 16, n, 4 * n);
    for (i = 0; i < n; i++) {
        const ULONG f = at[i] ? Format(at[i]->Format) : 0;

        *o++ = !at[i] ? 0 : A3_TEX_CONST0_TILE_MODE(A3_LINEAR) | (at[i]->Srgb ? A3_TEX_CONST0_SRGB : 0) | g_Fmt[f].Swiz | A3_TEX_CONST0_MIPLVLS(at[i]->Levels - 1) |
                            A3_TEX_CONST0_FMT(g_Fmt[f].Tex) | A3_TEX_CONST0_TYPE(at[i]->Cube ? A3XX_TEX_CUBE : A3XX_TEX_2D);
        *o++ = !at[i] ? 0 : A3_TEX_CONST1_WIDTH(at[i]->Width) | A3_TEX_CONST1_HEIGHT(at[i]->Height) |
                            A3_TEX_CONST1_PITCHALIGN(Log2(T550_PITCH_UNIT(g_Fmt[f].Unit)) - 4);
        *o++ = A3_TEX_CONST2_INDX(14 * i) | (at[i] ? A3_TEX_CONST2_PITCH(at[i]->Pitch) : 0);
        *o++ = 0;
    }
    o = LoadHere(o, A3_SB_FRAG_MIPADDR, A3_ST_CONSTANTS, 14 * 16, 14 * n, 14 * n);
    for (i = 0; i < n; i++)
        for (k = 0; k < 14; k++)
            *o++ = at[i] && k < at[i]->Levels ? pa[i] + at[i]->Offset[k] : 0;
    return Border != 0 ? One(o, REG_TPL1_TP_FS_BORDER_COLOR_BASE_ADDR, Border) : o;
}

/* fd3_emit_vertex_bufs */
static ULONG *Corners(ULONG *o, const T550_CMD_DRAW_DATA *D, const DRAW_ITEM *Items)
{
    ULONG i;

    for (i = 0; i < D->Streams; i++) {
        const T550_STREAM *s = &D->Stream[i];
        const ULONG        bytes = g_Type[s->Type].Bytes, more = i + 1 < D->Streams;

        o = Two(o, REG_VFD_FETCH0_INSTR_0 + 2 * i, A3_VFD_FETCH0_INSTR_0_FETCHSIZE(bytes - 1) | A3_VFD_FETCH0_INSTR_0_BUFSTRIDE(s->Stride) |
                (more ? A3_VFD_FETCH0_INSTR_0_SWITCHNEXT : 0) | A3_VFD_FETCH0_INSTR_0_INDEXCODE(i) | A3_VFD_FETCH0_INSTR_0_STEPRATE(1),
                Items[s->Item].Pa + s->Offset);
        o = One(o, REG_VFD_DECODE0_INSTR + i, A3_VFD_DECODE0_INSTR_CONSTFILL | A3_VFD_DECODE0_INSTR_WRITEMASK(15) | A3_VFD_DECODE0_INSTR_FORMAT(g_Type[s->Type].Format) |
                A3_VFD_DECODE0_INSTR_SWAP(g_Type[s->Type].Swap) | A3_VFD_DECODE0_INSTR_REGID(s->Reg) | A3_VFD_DECODE0_INSTR_SHIFTCNT(bytes) |
                A3_VFD_DECODE0_INSTR_LASTCOMPVALID | (more ? A3_VFD_DECODE0_INSTR_SWITCHNEXT : 0));
    }
    o = Two(o, REG_VFD_CONTROL_0, A3_VFD_CONTROL_0_TOTALATTRTOVS(4u * D->Streams) | A3_VFD_CONTROL_0_PACKETSIZE(2) | A3_VFD_CONTROL_0_STRMDECINSTRCNT(D->Streams) |
            A3_VFD_CONTROL_0_STRMFETCHINSTRCNT(D->Streams),
            A3_VFD_CONTROL_1_MAXSTORAGE(1) | A3_VFD_CONTROL_1_REGID4VTX(UNUSED) | A3_VFD_CONTROL_1_REGID4INST(UNUSED));
    return One(o, REG_VFD_VS_THREADING_THRESHOLD, A3_VFD_VS_THREADING_THRESHOLD_REGID_THRESHOLD(15) | A3_VFD_VS_THREADING_THRESHOLD_REGID_VTXCNT(UNUSED));
}

/* does the job need the depth buffer? */
BOOLEAN DrawDepth(const T550_CMD_DRAW_DATA *D)
{
    return D->ZFormat != 0 && ((D->DepthControl & (A3_RB_DEPTH_CONTROL_Z_TEST_ENABLE | A3_RB_DEPTH_CONTROL_Z_WRITE_ENABLE)) != 0 ||
                               (D->ZFormat == 75 && (D->StencilControl & A3_RB_STENCIL_CONTROL_STENCIL_ENABLE) != 0));
}

/*
 * emit_mrt. Tiled: in the chip's own small memory; Base is a place there and Pitch the length of a tile's line. Others,
 * OtherPa: the further pictures of a job that goes straight into memory
 */
static ULONG *Surface(ULONG *o, ULONG Fmt, ULONG Srgb, BOOLEAN Tiled, ULONG Pitch, ULONG Base, ULONG More, const T550_TARGET *Others, const ULONG *OtherPa)
{
    ULONG i;

    for (i = 0; i < 4; i++) {
        if (i != 0 && i <= More) {
            const ULONG f = Format(Others[i - 1].Format);

            o = Two(o, REG_RB_MRT0_BUF_INFO + 4 * i, A3_RB_MRT0_BUF_INFO_COLOR_FORMAT(g_Fmt[f].Color) | A3_RB_MRT0_BUF_INFO_COLOR_TILE_MODE(A3_LINEAR) |
                    A3_RB_MRT0_BUF_INFO_COLOR_BUF_PITCH(Others[i - 1].Pitch) | A3_RB_MRT0_BUF_INFO_COLOR_SWAP(g_Fmt[f].Swap),
                    A3_RB_MRT0_BUF_BASE_COLOR_BUF_BASE(OtherPa[i - 1] + Others[i - 1].Offset));
            o = One(o, REG_SP_FS_IMAGE_OUTPUT0_REG + i, A3_SP_FS_IMAGE_OUTPUT0_REG_MRTFORMAT(g_Fmt[f].Out));
            continue;
        }
        o = Two(o, REG_RB_MRT0_BUF_INFO + 4 * i, i != 0 ? 0 : A3_RB_MRT0_BUF_INFO_COLOR_FORMAT(g_Fmt[Fmt].Color) | A3_RB_MRT0_BUF_INFO_COLOR_TILE_MODE(Tiled ? A3_TILE_32X32 : A3_LINEAR) |
                A3_RB_MRT0_BUF_INFO_COLOR_BUF_PITCH(Pitch) | A3_RB_MRT0_BUF_INFO_COLOR_SWAP(g_Fmt[Fmt].Swap) | (Srgb ? A3_RB_MRT0_BUF_INFO_COLOR_SRGB : 0),
                i != 0 ? 0 : A3_RB_MRT0_BUF_BASE_COLOR_BUF_BASE(Base));
        o = One(o, REG_SP_FS_IMAGE_OUTPUT0_REG + i, i != 0 ? 0 : A3_SP_FS_IMAGE_OUTPUT0_REG_MRTFORMAT(Srgb ? RB_R16G16B16A16_FLOAT : g_Fmt[Fmt].Out));
    }
    return o;
}

static ULONG *State(ULONG *o, const T550_CMD_DRAW_DATA *D, const DRAW_ITEM *Items, const ULONG *Tex, ULONG Border, ULONG BinW);

ULONG DrawWords(ULONG *Out, const T550_CMD_DRAW_DATA *D, const DRAW_ITEM *Items, ULONG Target, const ULONG *Tex, const ULONG *Others, ULONG Border)
{
    ULONG *o = Out;

    /* fd3_emit_sysmem_prep: straight into memory, not through the small memory on the chip */
    o = One(o, REG_RB_FRAME_BUFFER_DIMENSION, A3_RB_FRAME_BUFFER_DIMENSION_WIDTH(D->Width) | A3_RB_FRAME_BUFFER_DIMENSION_HEIGHT(D->Height));
    o = Surface(o, Format(D->Format), D->Srgb, FALSE, D->Pitch, Target + D->Offset, D->More, DrawOthers(D), Others);
    o = One(o, REG_RB_WINDOW_OFFSET, 0);
    o = Two(o, REG_GRAS_SC_SCREEN_SCISSOR_TL, 0, A3_GRAS_SC_SCREEN_SCISSOR_BR_X(D->Width - 1) | A3_GRAS_SC_SCREEN_SCISSOR_BR_Y(D->Height - 1));
    o = One(o, REG_RB_MODE_CONTROL, A3_RB_MODE_CONTROL_RENDER_MODE(RB_RENDERING_PASS) | A3_RB_MODE_CONTROL_GMEM_BYPASS | A3_RB_MODE_CONTROL_MARB_CACHE_SPLIT_MODE |
            A3_RB_MODE_CONTROL_MRT(D->More));
    return (ULONG)(State(o, D, Items, Tex, Border, 0) - Out);
}

/* the empty draw for this version of the chip, then the real one (draw_impl, fd_draw) */
static ULONG *Kick(ULONG *o, ULONG Prim, const T550_CMD_DRAW_DATA *D, const DRAW_ITEM *Items)
{
    o = DrawInit(o, DI_PT_POINTLIST_PSIZE, DI_SRC_SEL_AUTO_INDEX, 0, A3_USE_VISIBILITY, 0, 3);
    o = One(o, REG_HLSQ_CONST_VSPRESV_RANGE_REG, 0);
    if (D->IndexItem == T550_NO_ITEM)
        return DrawInit(o, Prim, DI_SRC_SEL_AUTO_INDEX, 0, A3_IGNORE_VISIBILITY, D->Count, 3);
    o = DrawInit(o, Prim, DI_SRC_SEL_DMA, D->IndexBytes == 4 ? INDEX_SIZE_32_BIT : INDEX_SIZE_16_BIT, A3_IGNORE_VISIBILITY, D->Count, 5);
    *o++ = Items[D->IndexItem].Pa + D->IndexOffset;
    *o++ = D->Count * D->IndexBytes;
    return o;
}

/* fd3_emit_state and the drawing itself. BinW: width of a tile in the small memory, 0 = straight into memory: there the chip has no depth test */
static ULONG *State(ULONG *o, const T550_CMD_DRAW_DATA *D, const DRAW_ITEM *Items, const ULONG *Tex, ULONG Border, ULONG BinW)
{
    static const UCHAR prim[7] = {0, DI_PT_POINTLIST, DI_PT_LINELIST, DI_PT_LINESTRIP, DI_PT_TRILIST, DI_PT_TRISTRIP, DI_PT_TRIFAN};     /* by D3DPRIMITIVETYPE */
    const ULONG        fmt = Format(D->Format), values = LinkValues(D);
    const DRAW_ITEM   *vs = &Items[D->VsCode], *ps = &Items[D->PsCode];
    const BOOLEAN      sized = D->PointReg != T550_NO_REG;
    const ULONG        planes = D->Shape >> 4, form = (D->Shape & 15) == T550_SHAPE_LINES ? A3_PC_DRAW_LINES : (D->Shape & 15) == T550_SHAPE_POINTS ? A3_PC_DRAW_POINTS : A3_PC_DRAW_TRIANGLES;
    const BOOLEAN      depth = BinW != 0 && DrawDepth(D), stencil = depth && D->ZFormat == 75 && (D->StencilControl & A3_RB_STENCIL_CONTROL_STENCIL_ENABLE) != 0;
    ULONG              i;

    o = One(o, REG_RB_MSAA_CONTROL, A3_RB_MSAA_CONTROL_DISABLE | A3_RB_MSAA_CONTROL_SAMPLES(A3_MSAA_ONE) | A3_RB_MSAA_CONTROL_SAMPLE_MASK(0xFFFF));
    o = One(o, REG_RB_RENDER_CONTROL, (BinW ? A3_RB_RENDER_CONTROL_ENABLE_GMEM | A3_RB_RENDER_CONTROL_BIN_WIDTH(BinW) : A3_RB_RENDER_CONTROL_BIN_WIDTH((D->Width + 31) & ~31u)) |
            (D->RenderControl & (A3_RB_RENDER_CONTROL_ALPHA_TEST | A3_RB_RENDER_CONTROL_ALPHA_TEST_FUNC_MASK)));
    o = One(o, REG_RB_ALPHA_REF, D->AlphaRef & (A3_RB_ALPHA_REF_UINT_MASK | A3_RB_ALPHA_REF_FLOAT_MASK));
    o = One(o, REG_RB_STENCIL_CONTROL, stencil ? D->StencilControl : 0);
    o = Two(o, REG_RB_STENCILREFMASK, stencil ? 0xFF000000 | D->StencilMask[0] : 0, stencil ? 0xFF000000 | D->StencilMask[1] : 0);
    o = One(o, REG_RB_DEPTH_CONTROL, (depth ? D->DepthControl & (A3_RB_DEPTH_CONTROL_Z_TEST_ENABLE | A3_RB_DEPTH_CONTROL_Z_WRITE_ENABLE | A3_RB_DEPTH_CONTROL_Z_READ_ENABLE |
                                                                 A3_RB_DEPTH_CONTROL_ZFUNC_MASK) : A3_RB_DEPTH_CONTROL_ZFUNC(FUNC_NEVER)) |
            (ps->Code.Kills || (D->RenderControl & A3_RB_RENDER_CONTROL_ALPHA_TEST) ? A3_RB_DEPTH_CONTROL_EARLY_Z_DISABLE : 0));
    o = One(o, REG_GRAS_SU_MODE_CONTROL, A3_GRAS_SU_MODE_CONTROL_LINEHALFWIDTH(2) |      /* half a pixel, two bits after the point */
            (D->SuMode & (A3_GRAS_SU_MODE_CONTROL_CULL_FRONT | A3_GRAS_SU_MODE_CONTROL_CULL_BACK | A3_GRAS_SU_MODE_CONTROL_FRONT_CW | A3_GRAS_SU_MODE_CONTROL_POLY_OFFSET)));
    o = Two(o, REG_GRAS_SU_POINT_MINMAX, sized ? D->PointSize : (D->PointSize & 0xFFFF) * 0x10001u, D->PointSize & 0xFFFF);
    o = Two(o, REG_GRAS_SU_POLY_OFFSET_SCALE, D->PolyOffset[0] & A3_GRAS_SU_POLY_OFFSET_SCALE_VAL_MASK, D->PolyOffset[1]);
    o = One(o, REG_GRAS_CL_CLIP_CNTL, A3_GRAS_CL_CLIP_CNTL_ZERO_GB_SCALE_Z | (values ? A3_GRAS_CL_CLIP_CNTL_IJ_PERSP_CENTER : 0) |
            A3_GRAS_CL_CLIP_CNTL_NUM_USER_CLIP_PLANES(planes));
    if (planes) {
        *o++ = P0(REG_GRAS_CL_USER_PLANE0_X, planes * 4);
        for (i = 0; i < planes * 4; i++)
            *o++ = Planes(D)[i];
    }
    o = One(o, REG_PC_PRIM_VTX_CNTL, A3_PC_PRIM_VTX_CNTL_STRIDE_IN_VPC(values ? max(2u, (values + 3) / 4) : 0) |
            A3_PC_PRIM_VTX_CNTL_POLYMODE_FRONT_PTYPE(form) | A3_PC_PRIM_VTX_CNTL_POLYMODE_BACK_PTYPE(form) | (form != A3_PC_DRAW_TRIANGLES ? A3_PC_PRIM_VTX_CNTL_POLYMODE_ENABLE : 0) |
            (sized ? A3_PC_PRIM_VTX_CNTL_PSIZE : 0));
    o = Two(o, REG_GRAS_SC_WINDOW_SCISSOR_TL, A3_GRAS_SC_WINDOW_SCISSOR_TL_X(D->Clip.Left) | A3_GRAS_SC_WINDOW_SCISSOR_TL_Y(D->Clip.Top),
            A3_GRAS_SC_WINDOW_SCISSOR_BR_X(D->Clip.Right - 1) | A3_GRAS_SC_WINDOW_SCISSOR_BR_Y(D->Clip.Bottom - 1));
    o = Cmd(o, CP_WAIT_FOR_IDLE, 0);
    *o++ = P0(REG_GRAS_CL_VPORT_XOFFSET, 6);
    for (i = 0; i < 6; i++)
        *o++ = D->View[i];
    o = Two(o, REG_RB_Z_CLAMP_MIN, 0, 0xFFFFFF);

    o = Programs(o, D, vs, ps);
    o = Cmd(o, CP_EVENT_WRITE, EV_HLSQ_FLUSH);
    if (D->VsConsts) {                  /* fd3_emit_const_bo: some chips hang without the pause */
        o = Cmd(o, CP_WAIT_FOR_IDLE, 0);
        o = Load(o, A3_SB_VERT_SHADER, A3_ST_CONSTANTS, D->VsConsts * 2, Items[D->VsConst].Pa);
    }
    if (D->PsConsts) {
        o = Cmd(o, CP_WAIT_FOR_IDLE, 0);
        o = Load(o, A3_SB_FRAG_SHADER, A3_ST_CONSTANTS, D->PsConsts * 2, Items[D->PsConst].Pa);
    }
    for (i = 0; i < 4; i++) {
        const BOOLEAN isfloat = IsFloat(i == 0 || i > D->More ? fmt : Format(DrawOthers(D)[i - 1].Format));

        o = One(o, REG_RB_MRT0_CONTROL + 4 * i, i > D->More ? 0 : A3_RB_MRT0_CONTROL_ROP_CODE(ROP_COPY) |
                ((i == 0 ? D->Blend : DrawOthers(D)[i - 1].Blend) & (A3_RB_MRT0_CONTROL_READ_DEST_ENABLE | A3_RB_MRT0_CONTROL_BLEND | A3_RB_MRT0_CONTROL_BLEND2 | A3_RB_MRT0_CONTROL_DITHER_MODE_MASK |
                             A3_RB_MRT0_CONTROL_COMPONENT_ENABLE_MASK)));
        o = One(o, REG_RB_MRT0_BLEND_CONTROL + 4 * i, i > D->More ? 0 : (isfloat ? 0 : A3_RB_MRT0_BLEND_CONTROL_CLAMP_ENABLE) |
                (D->BlendControl & (A3_RB_MRT0_BLEND_CONTROL_RGB_SRC_FACTOR_MASK | A3_RB_MRT0_BLEND_CONTROL_RGB_BLEND_OPCODE_MASK | A3_RB_MRT0_BLEND_CONTROL_RGB_DEST_FACTOR_MASK |
                                    A3_RB_MRT0_BLEND_CONTROL_ALPHA_SRC_FACTOR_MASK | A3_RB_MRT0_BLEND_CONTROL_ALPHA_BLEND_OPCODE_MASK |
                                    A3_RB_MRT0_BLEND_CONTROL_ALPHA_DEST_FACTOR_MASK)));
    }
    *o++ = P0(REG_RB_BLEND_RED, 4);
    for (i = 0; i < 4; i++)
        *o++ = D->BlendColor[i] & 0xFFFF00FF;
    if (D->Textures) {
        o = Cmd(o, CP_WAIT_FOR_IDLE, 0);
        o = Textures(o, D, Tex, Border);
    }
    o = Corners(o, D, Items);

    o = One(o, REG_PC_VERTEX_REUSE_BLOCK_CNTL, 0xB);
    *o++ = P0(REG_VFD_INDEX_MIN, 4);
    *o++ = 0;
    *o++ = D->Vertices - 1;
    *o++ = 0;
    *o++ = 0;
    o = One(o, REG_PC_RESTART_INDEX, 0xFFFFFFFF);
    return Kick(o, D->Prim == 1 && sized ? DI_PT_POINTLIST_PSIZE : prim[D->Prim], D, Items);
}

/* ---- depth: through the chip's own small memory (fd3_gmem.c) ---- */

#define SMALL_MEMORY    0x20000         /* 128 KB: a306 */
#define TILE_LIST_OF_JOBS 2             /* of the four lists of a tile */
#define SMALL_ALIGN     0x4000

/* N / 2 as a floating point number; 0 < N < 2^24. The kernel part does without floating point */
static ULONG HalfOf(ULONG N)
{
    const ULONG k = Log2(N);

    return N == 0 ? 0 : (126 + k) << 23 | (N << (23 - k) & 0x7FFFFF);
}

#define F_ONE   0x3F800000u
#define F_MINUS 0xBF800000u

BOOLEAN DrawOwn(volatile UCHAR *Mem, ULONG Pa, DRAW_ITEM *Own)
{
    static const DECLSPEC_ALIGN(16) ULONG zero[4] = {0};
    static const DECLSPEC_ALIGN(16) ULONG quad[32] = {                  /* place, then place in the texture */
        F_MINUS, F_MINUS, 0, F_ONE, 0, 0, 0, 0,             F_ONE, F_MINUS, 0, F_ONE, F_ONE, 0, 0, 0,
        F_MINUS, F_ONE, 0, F_ONE, 0, F_ONE, 0, 0,           F_ONE, F_ONE, 0, F_ONE, F_ONE, F_ONE, 0, 0};
    static const DECLSPEC_ALIGN(16) ULONG rect[16] = {                  /* a rectangle by two corners */
        F_MINUS, F_ONE, F_ONE, F_ONE, 0, 0, 0, 0,           F_ONE, F_MINUS, F_ONE, F_ONE, 0, 0, 0, 0};
    static const struct { const ULONG *Data; ULONG Bytes; BOOLEAN IsCode, Pixel; } own[TILE_OWN] = {
        {s_TileVs, sizeof(s_TileVs), TRUE, FALSE}, {s_TileCopy, sizeof(s_TileCopy), TRUE, TRUE}, {s_TileFill, sizeof(s_TileFill), TRUE, TRUE},
        {zero, sizeof(zero), FALSE, FALSE}, {quad, sizeof(quad), FALSE, FALSE}, {rect, sizeof(rect), FALSE, FALSE}};
    ULONG i, k, at = 0;

    for (i = 0; i < TILE_OWN; i++) {
        volatile ULONG *to = (volatile ULONG *)(Mem + at);

        if (at + own[i].Bytes > TILE_OWN_BYTES)
            return FALSE;
        for (k = 0; k < own[i].Bytes / 4; k++)
            to[k] = own[i].Data[k];
        Own[i].Data = (const UCHAR *)own[i].Data;
        Own[i].Bytes = own[i].Bytes;
        Own[i].Pa = Pa + at;
        Own[i].IsCode = own[i].IsCode;
        if (own[i].IsCode && !DrawReadCode((const ULONGLONG *)own[i].Data, own[i].Bytes, own[i].Pixel, &Own[i].Code))
            return FALSE;
        at = (at + own[i].Bytes + 255) & ~255u;
    }
    return TRUE;
}

BOOLEAN DrawBlends(const T550_CMD_DRAW_DATA *D)
{
    return (D->Blend & A3_RB_MRT0_CONTROL_READ_DEST_ENABLE) != 0;
}

/* only the shape comes from the program (Solid): whether the job really writes every pixel of it is checked here */
BOOLEAN DrawSolid(const T550_CMD_DRAW_DATA *D, const DRAW_CODE *Ps)
{
    return D->Shape == 0 && D->Solid.Left >= D->Clip.Left && D->Solid.Top >= D->Clip.Top && D->Solid.Left < D->Solid.Right && D->Solid.Top < D->Solid.Bottom &&
           D->Solid.Right <= D->Clip.Right && D->Solid.Bottom <= D->Clip.Bottom && D->More == 0 && !Ps->Kills && !DrawDepth(D) && !(D->RenderControl & A3_RB_RENDER_CONTROL_ALPHA_TEST) &&
           (D->Blend & (A3_RB_MRT0_CONTROL_READ_DEST_ENABLE | A3_RB_MRT0_CONTROL_BLEND | A3_RB_MRT0_CONTROL_BLEND2 | A3_RB_MRT0_CONTROL_COMPONENT_ENABLE_MASK)) ==
           A3_RB_MRT0_CONTROL_COMPONENT_ENABLE(15);
}

BOOLEAN DrawTilesFor(DRAW_TILES *T, const T550_CMD_DRAW_DATA *D, ULONG Target, ULONG Depth, BOOLEAN Deep, const DRAW_ITEM *Own, TILE_JOB *Job)
{
    const ULONG c = g_Fmt[Format(D->Format)].Unit, z = Deep ? T550_DEPTH_BYTES(D->ZFormat) : 0;
    ULONG       w, h, best = ~0u;

    if (Deep && z == 0)
        return FALSE;
    RtlZeroMemory(T, sizeof(*T));
    T->Own = Own;
    T->Job = Job;
    T->Format = D->Format;
    T->Srgb = D->Srgb != 0;
    T->Width = D->Width;
    T->Height = D->Height;
    T->Pitch = D->Pitch;
    T->Pa = Target + D->Offset;
    if (Deep) {
        T->ZFormat = D->ZFormat;
        T->ZPitch = D->ZPitch;
        T->ZPa = Depth + D->ZOffset;
    }
    T->Box.Left = T->Box.Top = SIZE_LIMIT;
    /* the size of tile that needs the fewest; both sides are multiples of 32 */
    for (w = 32; w <= 512; w += 32) {
        for (h = 32; h <= 512; h += 32) {
            const ULONG base = (w * h * c + SMALL_ALIGN - 1) & ~(SMALL_ALIGN - 1), n = ((D->Width + w - 1) / w) * ((D->Height + h - 1) / h);

            if (base + w * h * z > SMALL_MEMORY || n >= best)
                continue;
            best = n;
            T->BinW = w;
            T->BinH = h;
            T->ZBase = base;
        }
    }
    return TRUE;
}

ULONG DrawTilesCount(const DRAW_TILES *T, const T550_BOX *Box)
{
    if (Box->Left < 0 || Box->Top < 0 || Box->Left >= Box->Right || Box->Top >= Box->Bottom)
        return 0;
    return (((ULONG)Box->Right - 1) / T->BinW + 1 - (ULONG)Box->Left / T->BinW) * (((ULONG)Box->Bottom - 1) / T->BinH + 1 - (ULONG)Box->Top / T->BinH);
}

BOOLEAN DrawTilesSame(const DRAW_TILES *T, const T550_CMD_DRAW_DATA *D, ULONG Target, ULONG Depth)
{
    return Target + D->Offset == T->Pa && D->Format == T->Format && (D->Srgb != 0) == (T->Srgb != 0) && D->Width == T->Width && D->Height == T->Height &&
           D->Pitch == T->Pitch && (!DrawDepth(D) || (Depth + D->ZOffset == T->ZPa && D->ZFormat == T->ZFormat && D->ZPitch == T->ZPitch));
}

/* a job of the driver itself, over the whole picture */
VOID DrawOwnJob(T550_CMD_DRAW_DATA *D, ULONG Width, ULONG Height, ULONG Fmt, ULONG Ps, ULONG Corners, ULONG Count, const DRAW_ITEM *Own)
{
    ULONG i;

    RtlZeroMemory(D, sizeof(*D));
    D->Prim = 5;
    D->Count = D->Vertices = Count;
    D->IndexItem = T550_NO_ITEM;
    D->PsCode = (USHORT)Ps;
    D->VsConst = T550_NO_ITEM;
    D->PsConst = 3;
    D->PsConsts = Own[Ps].Code.Consts;
    D->Format = Fmt;
    D->Width = Width;
    D->Height = Height;
    D->Clip.Right = (int)Width;
    D->Clip.Bottom = (int)Height;
    D->SuMode = A3_GRAS_SU_MODE_CONTROL_FRONT_CW;
    D->Blend = A3_RB_MRT0_CONTROL_COMPONENT_ENABLE(15);
    D->BlendControl = A3_RB_MRT0_BLEND_CONTROL_RGB_SRC_FACTOR(FACTOR_ONE) | A3_RB_MRT0_BLEND_CONTROL_ALPHA_SRC_FACTOR(FACTOR_ONE);
    D->PointSize = 16;
    D->View[0] = HalfOf(Width - 1);  /* the corners lie on the edges of the pixels, the chip counts from their centres */
    D->View[1] = HalfOf(Width);
    D->View[2] = HalfOf(Height - 1);
    D->View[3] = HalfOf(Height);
    D->View[5] = F_ONE;
    D->Position = TILE_POS_OUT;
    D->PointReg = T550_NO_REG;
    D->Streams = 2;
    for (i = 0; i < 2; i++) {
        D->Stream[i].Item = (USHORT)Corners;
        D->Stream[i].Stride = 32;
        D->Stream[i].Offset = 16 * i;
        D->Stream[i].Type = 3;          /* four floating point numbers */
        D->Stream[i].Reg = i ? TILE_UV_IN : TILE_POS_IN;
    }
}

/* the format that moves all bits of a picture unchanged */
static ULONG Plain(ULONG F)
{
    return F == 22 ? 21 : F == 33 || F == 75 || F == 77 ? 32 : F == 51 || F == 80 ? RAW_88 : F;
}

VOID DrawTilesHead(ULONG *List, DRAW_TILES *T)
{
    ULONG      *o = List;
    const ULONG f = Format(T->Format);

    o = Two(o, REG_RB_DEPTH_INFO, T->ZFormat == 0 ? 0 : A3_RB_DEPTH_INFO_DEPTH_BASE(T->ZBase) | A3_RB_DEPTH_INFO_DEPTH_FORMAT(T->ZFormat == 80 ? A3_DEPTHX_16 : A3_DEPTHX_24_8),
            T->BinW * T550_DEPTH_BYTES(T->ZFormat) >> 3);
    o = Two(o, REG_RB_STENCIL_INFO, 0, 0);
    o = Surface(o, f, T->Srgb, TRUE, T->BinW * g_Fmt[f].Unit, 0, 0, NULL, NULL);
    T->Words = (ULONG)(o - List);
}

VOID DrawTilesJob(ULONG *List, DRAW_TILES *T, const T550_CMD_DRAW_DATA *D, const DRAW_ITEM *Items, const ULONG *Tex, ULONG Border)
{
    TILE_JOB *j = &T->Job[T->Jobs++];

    j->L = (USHORT)D->Clip.Left;
    j->T = (USHORT)D->Clip.Top;
    j->R = (USHORT)D->Clip.Right;
    j->B = (USHORT)D->Clip.Bottom;
    j->At = T->Words;
    j->SolidL = j->SolidT = j->SolidR = j->SolidB = 0;
    if (T->ZFormat == 0 && DrawSolid(D, &Items[D->PsCode].Code)) {
        j->SolidL = (USHORT)D->Solid.Left;
        j->SolidT = (USHORT)D->Solid.Top;
        j->SolidR = (USHORT)D->Solid.Right;
        j->SolidB = (USHORT)D->Solid.Bottom;
    }
    T->Box.Left = min(T->Box.Left, D->Clip.Left);
    T->Box.Top = min(T->Box.Top, D->Clip.Top);
    T->Box.Right = max(T->Box.Right, D->Clip.Right);
    T->Box.Bottom = max(T->Box.Bottom, D->Clip.Bottom);
    if ((D->Blend & A3_RB_MRT0_CONTROL_COMPONENT_ENABLE_MASK) != 0)
        T->Color = TRUE;
    if (DrawDepth(D) && ((D->DepthControl & A3_RB_DEPTH_CONTROL_Z_WRITE_ENABLE) != 0 || (D->StencilControl & A3_RB_STENCIL_CONTROL_STENCIL_ENABLE) != 0))
        T->Deep = TRUE;
    T->Words = (ULONG)(State(List + T->Words, D, Items, Tex, Border, T->BinW) - List);
}

/* a picture as a texture over a whole picture of the same size, without changing a bit */
static VOID Layer(T550_CMD_DRAW_DATA *D, T550_TEXTURE *T, ULONG Width, ULONG Height, ULONG Fmt, ULONG Pitch, const DRAW_ITEM *Own)
{
    DrawOwnJob(D, Width, Height, Fmt, 1, 4, 4, Own);
    D->Pitch = Pitch;
    D->Color = TILE_COPY_COLOR;
    D->Links = 1;
    D->Link[0].Reg = TILE_UV_OUT;
    D->Link[0].Mask = 3;
    D->Textures = 1;
    RtlZeroMemory(T, sizeof(*T));
    T->Format = Fmt;
    T->Width = Width;
    T->Height = Height;
    T->Pitch = Pitch;
    T->Levels = 1;
    T->Samp0 = A3_TEX_SAMP0_WRAP_S(A3XX_TEX_CLAMP_TO_EDGE) | A3_TEX_SAMP0_WRAP_T(A3XX_TEX_CLAMP_TO_EDGE) | A3_TEX_SAMP0_WRAP_R(A3XX_TEX_CLAMP_TO_EDGE);
    T->Samp1 = A3_TEX_SAMP1_MAX_LOD(8);
}

VOID DrawLayer(T550_CMD_DRAW_DATA *D, T550_TEXTURE *T, ULONG Width, ULONG Height, ULONG Pitch, const DRAW_ITEM *Own)
{
    Layer(D, T, Width, Height, 21, Pitch, Own);
}

/* the whole picture as a texture onto itself; of it only the tile gets through. The depth buffer goes in as if it were a picture (fd3_emit_tile_mem2gmem) */
ULONG DrawTilesLoad(ULONG *Out, const DRAW_TILES *T, BOOLEAN Depth)
{
    struct { T550_CMD_DRAW_DATA D; T550_TEXTURE T; } q;
    const ULONG plain = Plain(Depth ? T->ZFormat : T->Format), f = Format(plain), pa = Depth ? T->ZPa : T->Pa;
    ULONG      *o = Out;

    Layer(&q.D, &q.T, T->Width, T->Height, plain, Depth ? T->ZPitch : T->Pitch, T->Own);
    o = Two(o, REG_RB_DEPTH_INFO, 0, 0);
    o = Surface(o, f, 0, TRUE, T->BinW * g_Fmt[f].Unit, Depth ? T->ZBase : 0, 0, NULL, NULL);
    return (ULONG)(State(o, &q.D, T->Own, &pa, 0, T->BinW) - Out);
}

static ULONG *Save(ULONG *o, const T550_CMD_DRAW_DATA *D, const DRAW_TILES *T, ULONG Mode, ULONG Small, ULONG Pa, ULONG Pitch, ULONG F)
{
    *o++ = P0(REG_RB_COPY_CONTROL, 4);
    *o++ = A3_RB_COPY_CONTROL_MSAA_RESOLVE(A3_MSAA_ONE) | A3_RB_COPY_CONTROL_MODE(Mode) | A3_RB_COPY_CONTROL_GMEM_BASE(Small);
    *o++ = A3_RB_COPY_DEST_BASE_BASE(Pa);
    *o++ = A3_RB_COPY_DEST_PITCH_PITCH(Pitch);
    *o++ = A3_RB_COPY_DEST_INFO_TILE(A3_LINEAR) | A3_RB_COPY_DEST_INFO_FORMAT(g_Fmt[F].Color) | A3_RB_COPY_DEST_INFO_COMPONENT_ENABLE(15) | A3_RB_COPY_DEST_INFO_SWAP(g_Fmt[F].Swap);
    return Kick(o, DI_PT_RECTLIST, D, T->Own);
}

/* fd3_emit_tile_gmem2mem */
ULONG DrawTilesSave(ULONG *Out, const DRAW_TILES *T)
{
    const ULONG        keep = A3_RB_STENCIL_CONTROL_FUNC(FUNC_NEVER) | A3_RB_STENCIL_CONTROL_FAIL(A3_STENCIL_KEEP) | A3_RB_STENCIL_CONTROL_ZPASS(A3_STENCIL_KEEP) |
                              A3_RB_STENCIL_CONTROL_ZFAIL(A3_STENCIL_KEEP) | A3_RB_STENCIL_CONTROL_FUNC_BF(FUNC_NEVER) | A3_RB_STENCIL_CONTROL_FAIL_BF(A3_STENCIL_KEEP) |
                              A3_RB_STENCIL_CONTROL_ZPASS_BF(A3_STENCIL_KEEP) | A3_RB_STENCIL_CONTROL_ZFAIL_BF(A3_STENCIL_KEEP);
    const ULONG        mask = 0xFF000000 | A3_RB_STENCILREFMASK_STENCILWRITEMASK(0xFF);
    T550_CMD_DRAW_DATA d;
    ULONG             *o = Out, i;

    DrawOwnJob(&d, T->Width, T->Height, T->Format, 2, 5, 2, T->Own);
    d.Color = TILE_FILL_COLOR;
    d.View[3] |= 0x80000000;            /* y upwards */
    o = One(o, REG_RB_DEPTH_CONTROL, A3_RB_DEPTH_CONTROL_ZFUNC(FUNC_NEVER));
    o = One(o, REG_RB_STENCIL_CONTROL, keep);
    o = Two(o, REG_RB_STENCILREFMASK, mask, mask);
    o = One(o, REG_GRAS_SU_MODE_CONTROL, A3_GRAS_SU_MODE_CONTROL_LINEHALFWIDTH(0));
    o = One(o, REG_GRAS_CL_CLIP_CNTL, 0);
    o = Cmd(o, CP_WAIT_FOR_IDLE, 0);
    *o++ = P0(REG_GRAS_CL_VPORT_XOFFSET, 6);
    for (i = 0; i < 6; i++)
        *o++ = d.View[i];
    o = One(o, REG_RB_MODE_CONTROL, A3_RB_MODE_CONTROL_RENDER_MODE(RB_RESOLVE_PASS) | A3_RB_MODE_CONTROL_MARB_CACHE_SPLIT_MODE | A3_RB_MODE_CONTROL_MRT(0));
    o = One(o, REG_RB_RENDER_CONTROL, A3_RB_RENDER_CONTROL_DISABLE_COLOR_PIPE | A3_RB_RENDER_CONTROL_ENABLE_GMEM | A3_RB_RENDER_CONTROL_ALPHA_TEST_FUNC(FUNC_NEVER) |
            A3_RB_RENDER_CONTROL_BIN_WIDTH(T->BinW));
    o = One(o, REG_GRAS_SC_CONTROL, A3_GRAS_SC_CONTROL_RENDER_MODE(RB_RESOLVE_PASS) | A3_GRAS_SC_CONTROL_MSAA_SAMPLES(A3_MSAA_ONE) | A3_GRAS_SC_CONTROL_RASTER_MODE(1));
    o = One(o, REG_PC_PRIM_VTX_CNTL, A3_PC_PRIM_VTX_CNTL_STRIDE_IN_VPC(0) | A3_PC_PRIM_VTX_CNTL_POLYMODE_FRONT_PTYPE(A3_PC_DRAW_TRIANGLES) |
            A3_PC_PRIM_VTX_CNTL_POLYMODE_BACK_PTYPE(A3_PC_DRAW_TRIANGLES) | A3_PC_PRIM_VTX_CNTL_PROVOKING_VTX_LAST);
    /* only the part that some job may have changed: what lies around it need not be loaded then */
    o = Two(o, REG_GRAS_SC_WINDOW_SCISSOR_TL, A3_GRAS_SC_WINDOW_SCISSOR_TL_X(T->Box.Left) | A3_GRAS_SC_WINDOW_SCISSOR_TL_Y(T->Box.Top),
            A3_GRAS_SC_WINDOW_SCISSOR_BR_X(T->Box.Right - 1) | A3_GRAS_SC_WINDOW_SCISSOR_BR_Y(T->Box.Bottom - 1));
    *o++ = P0(REG_VFD_INDEX_MIN, 4);
    *o++ = 0;
    *o++ = 2;
    *o++ = 0;
    *o++ = 0;
    o = Programs(o, &d, &T->Own[0], &T->Own[2]);
    o = Cmd(o, CP_EVENT_WRITE, EV_HLSQ_FLUSH);
    o = Cmd(o, CP_WAIT_FOR_IDLE, 0);
    o = Load(o, A3_SB_FRAG_SHADER, A3_ST_CONSTANTS, d.PsConsts * 2, T->Own[3].Pa);
    o = Corners(o, &d, T->Own);
    if (T->Deep)
        o = Save(o, &d, T, RB_COPY_DEPTH_STENCIL, T->ZBase, T->ZPa, T->ZPitch, Format(Plain(T->ZFormat)));
    if (T->Color)
        o = Save(o, &d, T, RB_COPY_RESOLVE, 0, T->Pa, T->Pitch, Format(T->Format));
    o = One(o, REG_RB_MODE_CONTROL, A3_RB_MODE_CONTROL_RENDER_MODE(RB_RENDERING_PASS) | A3_RB_MODE_CONTROL_MARB_CACHE_SPLIT_MODE | A3_RB_MODE_CONTROL_MRT(0));
    o = One(o, REG_GRAS_SC_CONTROL, A3_GRAS_SC_CONTROL_RENDER_MODE(RB_RENDERING_PASS) | A3_GRAS_SC_CONTROL_MSAA_SAMPLES(A3_MSAA_ONE) | A3_GRAS_SC_CONTROL_RASTER_MODE(0));
    return (ULONG)(o - Out);
}

/* fd3_emit_tile_init */
ULONG DrawTilesBegin(ULONG *Out, const DRAW_TILES *T)
{
    ULONG *o = Out;

    o = One(o, REG_VSC_BIN_SIZE, A3_VSC_BIN_SIZE_WIDTH(T->BinW) | A3_VSC_BIN_SIZE_HEIGHT(T->BinH));
    o = Cmd(o, CP_WAIT_FOR_IDLE, 0);
    o = One(o, REG_RB_FRAME_BUFFER_DIMENSION, A3_RB_FRAME_BUFFER_DIMENSION_WIDTH(T->Width) | A3_RB_FRAME_BUFFER_DIMENSION_HEIGHT(T->Height));
    return (ULONG)(o - Out);
}

/* tiles outside of what the jobs can change are not counted */
BOOLEAN DrawTilesPlace(const DRAW_TILES *T, ULONG N, T550_BOX *Box)
{
    ULONG left, top, across;

    if (T->Box.Left < 0 || T->Box.Top < 0 || T->Box.Left >= T->Box.Right || T->Box.Top >= T->Box.Bottom || (ULONG)T->Box.Right > T->Width || (ULONG)T->Box.Bottom > T->Height)
        return FALSE;
    left = (ULONG)T->Box.Left / T->BinW;
    top = (ULONG)T->Box.Top / T->BinH;
    across = ((ULONG)T->Box.Right - 1) / T->BinW + 1 - left;
    if (N >= across * (((ULONG)T->Box.Bottom - 1) / T->BinH + 1 - top))
        return FALSE;
    Box->Left = (int)((left + N % across) * T->BinW);
    Box->Top = (int)((top + N / across) * T->BinH);
    Box->Right = (int)min((ULONG)Box->Left + T->BinW, T->Width);
    Box->Bottom = (int)min((ULONG)Box->Top + T->BinH, T->Height);
    return TRUE;
}

static ULONG *Call(ULONG *o, ULONG Pa, ULONG Words)
{
    *o++ = P3(CP_INDIRECT_BUFFER_PFE, 2);
    *o++ = Pa;
    *o++ = Words;
    *o++ = 0x80000000;                  /* OUT_PKT2 */
    return o;
}

/* every job sets everything that it needs: one that is left out does not matter to those after it */
ULONG DrawTilesPieces(ULONG *Out, const DRAW_TILES *T, const T550_BOX *Box, ULONG Pa, BOOLEAN *Hidden)
{
    const int left = max(Box->Left, T->Box.Left), top = max(Box->Top, T->Box.Top), right = min(Box->Right, T->Box.Right), bottom = min(Box->Bottom, T->Box.Bottom);
    ULONG from = 0, n = 0, some = 0, first = 0, i;

    C_ASSERT(TILE_PIECE == 4);
    *Hidden = FALSE;
    for (i = T->Jobs; i-- > 0 && !*Hidden;) {   /* the last one that hides the whole tile: what comes before it cannot be seen */
        const TILE_JOB *j = &T->Job[i];

        if (j->SolidL <= left && j->SolidT <= top && j->SolidR >= right && j->SolidB >= bottom && j->SolidL < j->SolidR) {
            *Hidden = TRUE;
            first = i;
        }
    }
    for (i = 0; i <= T->Jobs; i++) {
        const TILE_JOB *j = i < T->Jobs ? &T->Job[i] : NULL;
        const ULONG     to = j ? j->At : T->Words;

        if (j && i >= first && j->L < Box->Right && j->R > Box->Left && j->T < Box->Bottom && j->B > Box->Top) {
            some++;
            continue;
        }
        if (to > from) {
            if (Out)
                (VOID)Call(Out + n * TILE_PIECE, Pa + from * 4, to - from);
            n++;
        }
        from = i + 1 < T->Jobs ? T->Job[i + 1].At : T->Words;
    }
    return some ? n : 0;
}

/* fd3_emit_tile_prep, fd3_emit_tile_renderprep */
ULONG DrawTilesOne(ULONG *Out, const DRAW_TILES *T, const T550_BOX *Box, const ULONG *Pa, const ULONG *Words, BOOLEAN Hidden)
{
    const ULONG x1 = (ULONG)Box->Left, y1 = (ULONG)Box->Top, x2 = (ULONG)Box->Right - 1, y2 = (ULONG)Box->Bottom - 1;
    ULONG      *o = Out, i;
    BOOLEAN     h;

    o = One(o, REG_RB_MODE_CONTROL, A3_RB_MODE_CONTROL_RENDER_MODE(RB_RENDERING_PASS) | A3_RB_MODE_CONTROL_MARB_CACHE_SPLIT_MODE | A3_RB_MODE_CONTROL_MRT(0));
    o = One(o, REG_PC_VSTREAM_CONTROL, 0);
    *o++ = P3(CP_SET_BIN, 3);
    *o++ = 0;
    *o++ = x1 | y1 << 16;
    *o++ = x2 | y2 << 16;
    o = One(o, REG_RB_WINDOW_OFFSET, A3_RB_WINDOW_OFFSET_X(x1) | A3_RB_WINDOW_OFFSET_Y(y1));
    o = Two(o, REG_GRAS_SC_SCREEN_SCISSOR_TL, A3_GRAS_SC_SCREEN_SCISSOR_TL_X(x1) | A3_GRAS_SC_SCREEN_SCISSOR_TL_Y(y1),
            A3_GRAS_SC_SCREEN_SCISSOR_BR_X(x2) | A3_GRAS_SC_SCREEN_SCISSOR_BR_Y(y2));
    for (i = 0; i < TILE_LISTS; i++) {
        if (i == TILE_LIST_OF_JOBS)
            o += DrawTilesPieces(o, T, Box, Pa[i], &h) * TILE_PIECE;
        else if (Words[i] != 0 && !(i == 0 && Hidden && T->Trust))
            o = Call(o, Pa[i], Words[i]);
    }
    o = Cmd(o, CP_WAIT_FOR_IDLE, 0);
    return (ULONG)(o - Out);
}

VOID DrawTilesLists(UCHAR *Mem, ULONG Pa, const DRAW_TILES *T, ULONG *ListPa, ULONG *ListWords)
{
    C_ASSERT(TILE_LOAD_MAX * 4 <= TILE_LIST_DEPTH - TILE_LIST_COLOR && TILE_LOAD_MAX * 4 <= TILE_LIST_SAVE - TILE_LIST_DEPTH && TILE_SAVE_MAX * 4 <= TILE_LIST_DRAW - TILE_LIST_SAVE);
    ListPa[0] = Pa + TILE_LIST_COLOR;
    ListPa[1] = Pa + TILE_LIST_DEPTH;
    ListPa[2] = Pa + TILE_LIST_DRAW;
    ListPa[3] = Pa + TILE_LIST_SAVE;
    ListWords[0] = T->Color ? DrawTilesLoad((ULONG *)(Mem + TILE_LIST_COLOR), T, FALSE) : 0;
    ListWords[1] = T->ZFormat != 0 ? DrawTilesLoad((ULONG *)(Mem + TILE_LIST_DEPTH), T, TRUE) : 0;
    ListWords[TILE_LIST_OF_JOBS] = T->Words;
    ListWords[3] = T->Color || T->Deep ? DrawTilesSave((ULONG *)(Mem + TILE_LIST_SAVE), T) : 0;
}

ULONG DrawTilesRing(ULONG *Out, ULONG Room, DRAW_TILES *T, ULONG *Tile, const ULONG *ListPa, const ULONG *ListWords)
{
    ULONG    n = DrawBegin(Out), some = 0, pieces;
    BOOLEAN  hidden;
    T550_BOX box;

    n += DrawTilesBegin(Out + n, T);
    for (; DrawTilesPlace(T, *Tile, &box); (*Tile)++) {
        pieces = DrawTilesPieces(NULL, T, &box, 0, &hidden);
        if (pieces == 0)
            continue;                   /* no job touches it */
        if (n + TILE_ONE_MAX + pieces * TILE_PIECE + 3 > Room)
            break;
        n += DrawTilesOne(Out + n, T, &box, ListPa, ListWords, hidden);
        T->Unloaded += hidden && T->Trust;
        some++;
    }
    T->Drawn += some;
    if (some)                           /* later drawing goes straight into memory and has no depth buffer */
        n = (ULONG)(Two(Out + n, REG_RB_DEPTH_INFO, 0, 0) - Out);
    return some ? n : 0;
}

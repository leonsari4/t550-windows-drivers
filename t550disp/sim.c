/*
 * sim.c - runs a command list of the Adreno 306 in software, for tests on the PC and in the emulator
 *
 * Only what draw.c uses, but strict: an unknown packet, memory outside of what the kernel allows, a program that does
 * not fit to the registers or a missing pause is an error. Slow and simple on purpose. No C library: the test build of
 * the kernel driver uses it too.
 */
typedef int SIM_ONLY_FOR_TESTS;         /* a release contains nothing else of this file */
#if defined(T550_ON_PC) || defined(T550_SIM)
#ifdef T550_SIM
int _fltused;                             /* the linker asks for it as soon as there is a floating point number */
#endif
#include "sim.h"
#include "../common/a3xx.h"

typedef unsigned int U32;
typedef unsigned char U8;
typedef unsigned short U16;
typedef unsigned long long U64;

#define FL(v, lo, hi) ((U32)(v) >> (lo) & ((2u << ((hi) - (lo))) - 1))
#define GET(v, F) (((v) & F##_MASK) / (F##_MASK & (0u - F##_MASK)))     /* a field, without its shift */

typedef union { float f; U32 u; } FU;
static float F(U32 u) { FU x; x.u = u; return x.f; }
static U32 B(float f) { FU x; x.f = f; return x.u; }

/* ---- mathematics ---- */

static double Inf(void) { volatile double b = 1e300; return b * b; }
static double Floor(double x) { double t; if (!(x > -4e15 && x < 4e15)) return x; t = (double)(long long)x; return t > x ? t - 1 : t; }
static double Abs(double x) { return x < 0 ? -x : x; }
static double Exp2(double x)
{
    double n = Floor(x + 0.5), r = (x - n) * 0.6931471805599453, t = 1, s = 1; int i, e = (int)n;
    if (x != x) return x;
    if (x > 1000) return Inf();
    if (x < -1000) return 0;
    for (i = 1; i < 18; i++) { t *= r / i; s += t; }
    for (; e > 0; e--) s *= 2;
    for (; e < 0; e++) s /= 2;
    return s;
}
static double Log2(double x)
{
    double y, z, s; int n = 0, i;
    if (x != x || x < 0) return Inf() - Inf();
    if (x == 0) return -Inf();
    if (x > 1e300) return x;
    while (x >= 1.5) { x /= 2; n++; }
    while (x < 0.75) { x *= 2; n--; }
    y = (x - 1) / (x + 1); z = y * y; s = 0;
    for (i = 41; i > 0; i -= 2) s = s * z + 1.0 / i;
    return n + 2 * y * s * 1.4426950408889634;
}
static double Sin(double x)
{
    double s, t; int i;
    x -= Floor(x / 6.283185307179586 + 0.5) * 6.283185307179586;
    s = t = x;
    for (i = 2; i < 32; i += 2) { t *= -x * x / (i * (i + 1)); s += t; }
    return s;
}
static double Sqrt(double x) { double r = x > 1 ? x : 1; int i; if (x <= 0) return 0; if (x > 1e300) return x; for (i = 0; i < 90; i++) { double q = (r + x / r) / 2; if (q == r) break; r = q; } return r; }
static int a_neg(double x) { return (B((float)x) >> 31) != 0; }
static double Clamp(double x, double a, double b) { return x < a ? a : x > b ? b : x == x ? x : a; }
static double Half(U32 h)
{
    const U32 e = h >> 10 & 31, m = h & 1023; double v = e == 0 ? m / 16777216.0 : e == 31 ? 65536.0 : (1024 + m) / 1024.0;
    int i; if (e != 0 && e != 31) { for (i = 15; i < (int)e; i++) v *= 2; for (i = 15; i > (int)e; i--) v /= 2; }
    return h & 0x8000 ? -v : v;
}
static U32 ToHalf(double v)
{
    const U32 s = v < 0 ? 0x8000 : 0; int e = 15; U32 m; v = Abs(v);
    if (v >= 65504) return s | 0x7BFF;
    if (v < 1 / 16777216.0) return s;
    while (v >= 2) { v /= 2; e++; }
    while (v < 1 && e > 1) { v *= 2; e--; }
    m = (U32)(v * 1024 + 0.5);
    return s | (m < 1024 ? m : (U32)((e - 1) * 1024) + m);
}
static double ToLinear(double c) { return c <= 0.04045 ? c / 12.92 : Exp2(2.4 * Log2((c + 0.055) / 1.055)); }
static double ToSrgb(double c) { return c <= 0.0031308 ? c * 12.92 : 1.055 * Exp2(Log2(c) / 2.4) - 0.055; }

/* ---- textures ---- */

static U32 Le(const U8 *p, U32 n) { U32 v = 0; while (n--) v = v << 8 | p[n]; return v; }
static double Sn(int v, int m) { return v <= -m ? -1.0 : (double)v / m; }

static const char *Texel(SIM *S, U32 Unit, U32 Face, U32 L, int x, int y, double *c)
{
    const U32 *t = S->Tex[Unit], fmt = GET(t[0], A3_TEX_CONST0_FMT), w0 = GET(t[1], A3_TEX_CONST1_WIDTH), h0 = GET(t[1], A3_TEX_CONST1_HEIGHT);
    const U32 al = 16u << GET(t[1], A3_TEX_CONST1_PITCHALIGN), p0 = GET(t[2], A3_TEX_CONST2_PITCH), samp0 = S->Samp[Unit][0];
    const int w = (int)(w0 >> L ? w0 >> L : 1), h = (int)(h0 >> L ? h0 >> L : 1);
    U32 unit, block = 1, pitch, rows, base, v; int i, at[2], wh[2], around = 0; double r[4] = {0, 0, 0, 1}, out[6]; const U8 *p;

    switch (fmt) {
    case TFMT_8_UNORM: unit = 1; break;
    case TFMT_8_8_UNORM: case TFMT_8_8_SNORM: case TFMT_5_6_5_UNORM: case TFMT_5_5_5_1_UNORM: case TFMT_4_4_4_4_UNORM: unit = 2; break;
    case TFMT_8_8_8_8_UNORM: case TFMT_8_8_8_8_SNORM: case TFMT_16_16_UNORM: case TFMT_16_16_SNORM: case TFMT_16_16_FLOAT: unit = 4; break;
    case TFMT_16_UNORM: unit = 2; break;
    case TFMT_32_FLOAT: unit = 4; break;
    case TFMT_16_16_16_16_FLOAT: case TFMT_16_16_16_16_UNORM: case TFMT_32_32_FLOAT: unit = 8; break;
    case TFMT_32_32_32_32_FLOAT: unit = 16; break;
    case TFMT_DXT1: unit = 8; block = 4; break;
    case TFMT_DXT3: case TFMT_DXT5: unit = 16; block = 4; break;
    default: return "texture format";
    }
    if (al < 32 * unit || p0 % al) return "texture pitch";
    pitch = ((p0 >> L ? p0 >> L : 1) + al - 1) / al * al;
    rows = ((U32)h + block - 1) / block;
    at[0] = x; at[1] = y; wh[0] = w; wh[1] = h;
    for (i = 0; i < 2; i++) {
        const U32 how = i ? GET(samp0, A3_TEX_SAMP0_WRAP_T) : GET(samp0, A3_TEX_SAMP0_WRAP_S); int n = wh[i], a = at[i];
        if (GET(t[0], A3_TEX_CONST0_TYPE) == A3XX_TEX_CUBE || how == A3XX_TEX_CLAMP_TO_EDGE) a = a < 0 ? 0 : a >= n ? n - 1 : a;
        else if (how == A3XX_TEX_REPEAT) a = (a % n + n) % n;
        else if (how == A3XX_TEX_MIRROR_REPEAT) { a = (a % (2 * n) + 2 * n) % (2 * n); if (a >= n) a = 2 * n - 1 - a; }
        else if (how == A3XX_TEX_MIRROR_CLAMP) { a = a < 0 ? -1 - a : a; if (a >= n) a = n - 1; }
        else if (how == A3XX_TEX_CLAMP_TO_BORDER) { if (a < 0 || a >= n) { around = 1; a = 0; } }
        else return "texture border";
        at[i] = a;
    }
    base = S->Mip[14 * Unit + L] + Face * pitch * rows;
    if (around) {                                       /* 64 bytes per unit, the pixel programs' after the first 16; floating point numbers in the second half */
        const U32 table = S->Reg[REG_TPL1_TP_FS_BORDER_COLOR_BASE_ADDR]; if (table & 0x7FF) return "table of border colours";
        p = S->Mem(S->Context, table + (16 + Unit) * 64, 64); if (!p) return "border colour outside the memory";
        for (i = 0; i < 4; i++) { r[i] = F(Le(p + 32 + 4 * i, 4)); if (Abs(r[i] - Half(Le(p + 2 * i, 2))) > 0.001) return "the two border colours differ"; }
        goto swizzle;
    }
    p = S->Mem(S->Context, base + (U32)at[1] / block * pitch + (U32)at[0] / block * unit, unit);
    if (!p) return "texture outside the memory";
    v = Le(p, unit < 4 ? unit : 4);
    switch (fmt) {
    case TFMT_8_UNORM: r[0] = v / 255.0; break;
    case TFMT_8_8_UNORM: r[0] = p[0] / 255.0; r[1] = p[1] / 255.0; break;
    case TFMT_8_8_SNORM: r[0] = Sn((signed char)p[0], 127); r[1] = Sn((signed char)p[1], 127); break;
    case TFMT_8_8_8_8_UNORM: for (i = 0; i < 4; i++) r[i] = p[i] / 255.0; break;
    case TFMT_8_8_8_8_SNORM: for (i = 0; i < 4; i++) r[i] = Sn((signed char)p[i], 127); break;
    case TFMT_5_6_5_UNORM: r[0] = (v & 31) / 31.0; r[1] = (v >> 5 & 63) / 63.0; r[2] = (v >> 11) / 31.0; break;
    case TFMT_5_5_5_1_UNORM: r[0] = (v & 31) / 31.0; r[1] = (v >> 5 & 31) / 31.0; r[2] = (v >> 10 & 31) / 31.0; r[3] = v >> 15; break;
    case TFMT_4_4_4_4_UNORM: for (i = 0; i < 4; i++) r[i] = (v >> 4 * i & 15) / 15.0; break;
    case TFMT_16_16_UNORM: r[0] = (v & 65535) / 65535.0; r[1] = (v >> 16) / 65535.0; break;
    case TFMT_16_16_SNORM: r[0] = Sn((short)v, 32767); r[1] = Sn((short)(v >> 16), 32767); break;
    case TFMT_16_16_FLOAT: r[0] = Half(v & 65535); r[1] = Half(v >> 16); break;
    case TFMT_16_16_16_16_FLOAT: for (i = 0; i < 4; i++) r[i] = Half(Le(p + 2 * i, 2)); break;
    case TFMT_16_16_16_16_UNORM: for (i = 0; i < 4; i++) r[i] = Le(p + 2 * i, 2) / 65535.0; break;
    case TFMT_16_UNORM: r[0] = v / 65535.0; break;
    case TFMT_32_FLOAT: case TFMT_32_32_FLOAT: case TFMT_32_32_32_32_FLOAT: for (i = 0; i < (int)unit / 4; i++) r[i] = F(Le(p + 4 * i, 4)); break;
    default: {
        const U8 *q = fmt == TFMT_DXT1 ? p : p + 8; const U32 a = Le(q, 2), b = Le(q + 2, 2), k = Le(q + 4, 4) >> 2 * ((at[1] & 3) * 4 + (at[0] & 3)) & 3;
        const double ca[3] = {(a >> 11) / 31.0, (a >> 5 & 63) / 63.0, (a & 31) / 31.0}, cb[3] = {(b >> 11) / 31.0, (b >> 5 & 63) / 63.0, (b & 31) / 31.0};
        const int n = (at[1] & 3) * 4 + (at[0] & 3), four = fmt != TFMT_DXT1 || a > b;
        for (i = 0; i < 3; i++) r[i] = k == 0 ? ca[i] : k == 1 ? cb[i] : four ? (k == 2 ? (2 * ca[i] + cb[i]) / 3 : (ca[i] + 2 * cb[i]) / 3) : k == 2 ? (ca[i] + cb[i]) / 2 : 0;
        if (!four && k == 3) r[3] = 0;
        if (fmt == TFMT_DXT3) r[3] = (Le(p, 4) * 0 + (p[n / 2] >> 4 * (n & 1) & 15)) / 15.0;
        if (fmt == TFMT_DXT5) { const double x0 = p[0] / 255.0, x1 = p[1] / 255.0; const U64 bits = (U64)Le(p + 2, 4) | (U64)Le(p + 6, 2) << 32; const int j = (int)(bits >> 3 * n & 7);
            r[3] = j == 0 ? x0 : j == 1 ? x1 : p[0] > p[1] ? ((8 - j) * x0 + (j - 1) * x1) / 7 : j == 6 ? 0 : j == 7 ? 1 : ((6 - j) * x0 + (j - 1) * x1) / 5; }
        break; }
    }
    if ((t[0] & A3_TEX_CONST0_SRGB)) for (i = 0; i < 3; i++) r[i] = ToLinear(r[i]);
swizzle:
    for (i = 0; i < 4; i++) out[i] = r[i];
    out[4] = 0; out[5] = 1;
    for (i = 0; i < 4; i++) { const U32 s = t[0] >> (4 + 3 * i) & 7; if (s > 5) return "texture swizzle"; c[i] = out[s]; }
    return 0;
}

static const char *Level(SIM *S, U32 Unit, U32 Face, U32 L, U32 Smooth, double u, double v, double *c)
{
    const U32 *t = S->Tex[Unit], w0 = GET(t[1], A3_TEX_CONST1_WIDTH), h0 = GET(t[1], A3_TEX_CONST1_HEIGHT); const char *e; int i, k;
    const double w = w0 >> L ? w0 >> L : 1, h = h0 >> L ? h0 >> L : 1; double x = Clamp(u, -1e6, 1e6) * w, y = Clamp(v, -1e6, 1e6) * h, fx, fy, q[4];

    if (!Smooth) return Texel(S, Unit, Face, L, (int)Floor(x), (int)Floor(y), c);
    x -= 0.5; y -= 0.5; fx = x - Floor(x); fy = y - Floor(y);
    for (k = 0; k < 4; k++) c[k] = 0;
    for (i = 0; i < 4; i++) {
        const double g = (i & 1 ? fx : 1 - fx) * (i & 2 ? fy : 1 - fy);
        e = Texel(S, Unit, Face, L, (int)Floor(x) + (i & 1), (int)Floor(y) + (i >> 1), q); if (e) return e;
        for (k = 0; k < 4; k++) c[k] += g * q[k];
    }
    return 0;
}

/* four neighbouring pixels at a time, for the size of the level */
static const char *Sample(SIM *S, U32 Unit, int Three, double P[4][3], const double *Bias, int Named, double Out[4][4])       /* Named: Bias is the level itself */
{
    const U32 *t = S->Tex[Unit], *s = S->Samp[Unit], type = GET(t[0], A3_TEX_CONST0_TYPE), last = GET(t[0], A3_TEX_CONST0_MIPLVLS);
    const double w = GET(t[1], A3_TEX_CONST1_WIDTH), h = GET(t[1], A3_TEX_CONST1_HEIGHT); double uv[4][2], q[4]; U32 face[4], i, k; const char *e;

    if (FL(t[2], 0, 8) != 14 * Unit || (t[0] & 3) != A3_LINEAR || t[3] != 0 || w == 0 || h == 0 || Three != (type == A3XX_TEX_CUBE) || (type != A3XX_TEX_CUBE && type != A3XX_TEX_2D))
        return "texture words";
    for (i = 0; i < 4; i++) {
        face[i] = 0; uv[i][0] = P[i][0]; uv[i][1] = P[i][1];
        if (Three) {
            const double x = P[i][0], y = P[i][1], z = P[i][2], ax = Abs(x), ay = Abs(y), az = Abs(z); double m, a, b;
            if (ax >= ay && ax >= az) { m = ax; face[i] = x < 0; a = x < 0 ? z : -z; b = -y; }
            else if (ay >= az) { m = ay; face[i] = 2 + (y < 0); a = x; b = y < 0 ? -z : z; }
            else { m = az; face[i] = 4 + (z < 0); a = z < 0 ? -x : x; b = -y; }
            uv[i][0] = m > 0 ? (a / m + 1) / 2 : 0; uv[i][1] = m > 0 ? (b / m + 1) / 2 : 0;
        }
    }
    for (i = 0; i < 4; i++) {
        const double dx = (uv[i | 1][0] - uv[i & 2][0]) * w, dy = (uv[i | 1][1] - uv[i & 2][1]) * h, ex = (uv[i | 2][0] - uv[i & 1][0]) * w, ey = (uv[i | 2][1] - uv[i & 1][1]) * h;
        const double a = dx * dx + dy * dy, b = ex * ex + ey * ey, m = a > b ? a : b;
        double lod = (Named ? 0 : m > 0 ? Log2(m) / 2 : -20) + Bias[i] + (double)((int)(FL(s[1], 0, 10) << 21) >> 21) / 64, lo = FL(s[1], 22, 31) / 64.0, hi = FL(s[1], 12, 21) / 64.0;
        const U32 mag = GET(s[0], A3_TEX_SAMP0_XY_MAG), min = GET(s[0], A3_TEX_SAMP0_XY_MIN); U32 smooth, l; double f;

        lod = Clamp(lod, lo, hi < last + 0.0 || last == 0 ? hi : last);
        smooth = lod <= 0 ? mag : min;
        lod = Clamp(lod, 0, last);
        l = (U32)(s[0] & A3_TEX_SAMP0_MIPFILTER_LINEAR ? Floor(lod) : Floor(lod + 0.5)); f = lod - l;
        e = Level(S, Unit, face[i], l, smooth, uv[i][0], uv[i][1], Out[i]); if (e) return e;
        if ((s[0] & A3_TEX_SAMP0_MIPFILTER_LINEAR) && f > 0 && l < last) {
            e = Level(S, Unit, face[i], l + 1, smooth, uv[i][0], uv[i][1], q); if (e) return e;
            for (k = 0; k < 4; k++) Out[i][k] += f * (q[k] - Out[i][k]);
        }
    }
    return 0;
}

/* ---- programs: N threads side by side ---- */

typedef struct _TH { U32 R[256]; int H0, A0, P0, Dead; double V[64]; } TH;

static const char *Arg(const SIM *S, const TH *t, int Pixel, U32 File, U32 Num, U32 *o)
{
    const U32 n = GET(S->Reg[Pixel ? REG_SP_FS_CTRL_REG1 : REG_SP_VS_CTRL_REG1], A3_SP_VS_CTRL_REG1_CONSTLENGTH);

    if (File == 0) { *o = t->R[Num & 255]; return Num < 192 ? 0 : "register"; }
    if (File == 2) { *o = B((Pixel ? S->ConstF : S->ConstV)[Num / 4 % 512][Num & 3]); return Num / 4 < n ? 0 : "constant beyond those that were loaded"; }
    if (File == 4) { *o = Num; return 0; }
    return "kind of source";
}

static const char *Run(SIM *S, const U32 *Code, U32 Units, int Pixel, TH *T, U32 N)
{
    const U32 foot = GET(S->Reg[Pixel ? REG_SP_FS_CTRL_REG0 : REG_SP_VS_CTRL_REG0], A3_SP_VS_CTRL_REG0_FULLREGFOOTPRINT) * 4; U32 pc, i, k; const char *e = 0;

    for (pc = 0; pc < Units * 4; pc++) {
        const U32 lo = Code[2 * pc], hi = Code[2 * pc + 1], cat = hi >> 29, d = hi & 255; U32 a, b, c, op;

        if (cat == 0) {
            op = hi >> 23 & 15;
            if (op == 6) return 0;
            if (op == 5) { for (i = 0; i < N; i++) T[i].Dead |= T[i].P0; }
            else if (op != 0) return "flow instruction";
            continue;
        }
        if (cat == 5) {
            double P[4][3], bias[4], out[4][4]; const U32 s = lo >> 1 & 255, unit = lo >> 21 & 15; const int three = hi >> 16 & 1;
            if (N != 4 || !Pixel) return "texture in a vertex program";
            op = hi >> 22 & 31;
            if (op == 14 || op == 15) {                 /* dsx, dsy: right minus left, lower minus upper */
                if (d >= foot || (hi >> 8 & 15) != 1) return "gradient";
                if (!(S->Reg[REG_SP_FS_CTRL_REG0] & A3_SP_FS_CTRL_REG0_PIXLODENABLE)) return "gradient without the switch for it";
                { const float g = op == 14 ? (float)(F(T[1].R[s]) - F(T[0].R[s])) : (float)(F(T[2].R[s]) - F(T[0].R[s])); for (i = 0; i < 4; i++) T[i].R[d] = B(g); }
                continue;
            }
            for (i = 0; i < 4; i++) { for (k = 0; k < 3; k++) P[i][k] = F(T[i].R[(s + k) & 255]); bias[i] = op == 4 || op == 5 ? F(T[i].R[lo >> 9 & 255]) : 0; }
            e = Sample(S, unit, three, P, bias, op == 5, out); if (e) return e;
            if (d + 4 > foot) return "register beyond the footprint";
            for (i = 0; i < 4; i++) for (k = 0; k < 4; k++) if (hi >> (8 + k) & 1) T[i].R[d + k] = B((float)out[i][k]);
            continue;
        }
        if (d >= foot && d != 244 && d != 248) return "register beyond the footprint";
        for (i = 0; i < N; i++) {
            TH *t = &T[i]; double x, y, z, r = 0; U32 w; const U32 sat = hi >> 10 & 1;

            if (cat == 1) {
                const U32 st = hi >> 18 & 7, dt = hi >> 14 & 7;
                if (st == 1 && dt == 1 && (hi >> 22 & 1)) t->R[d] = lo;
                else if (st == 1 && dt == 1 && (hi >> 21 & 1)) { e = Arg(S, t, Pixel, 2, lo, &w); if (e) return e; t->R[d] = w; }
                else if (st == 1 && dt == 1 && (lo >> 10 & 3) == 3) { const int n = t->A0 + (int)(lo & 1023) - (lo & 512 ? 1024 : 0); if (n < 0 || n >= 2048 || Arg(S, t, Pixel, 2, (U32)n, &w)) w = 0; t->R[d] = w; }
                else if (st == 1 && dt == 1) t->R[d] = t->R[lo & 255];
                else if (st == 3 && dt == 1) t->R[d] = B((float)t->R[lo & 255]);
                else if (st == 1 && dt == 4) t->H0 = (int)Clamp(F(t->R[lo & 255]), -32768, 32767);
                else if (st == 4 && dt == 4 && d == 244) t->A0 = t->H0;
                else return "move";
                continue;
            }
            if (cat == 2) {
                op = hi >> 21 & 63;
                if (op == 0x39) { t->R[d] = B((float)t->V[lo & 63]); continue; }
                e = Arg(S, t, Pixel, lo >> 11 & 7, lo & 0x7FF, &a); if (e) return e;
                e = Arg(S, t, Pixel, lo >> 27 & 7, lo >> 16 & 0x7FF, &b); if (e) return e;
                x = F(a); y = F(b);
                if ((lo >> 11 & 7) == 4) x = a;
                if ((lo >> 27 & 7) == 4) y = b;
                if (lo >> 15 & 1) x = Abs(x);
                if (lo >> 14 & 1) x = -x;
                if (lo >> 31 & 1) y = Abs(y);
                if (lo >> 30 & 1) y = -y;
                if (op == 5) { const U32 q = hi >> 16 & 7; w = q == 0 ? x < y : q == 1 ? x <= y : q == 2 ? x > y : q == 3 ? x >= y : q == 4 ? x == y : x != y; if (d == 248) t->P0 = (int)w; else t->R[d] = w; continue; }
                switch (op) { case 0: r = x + y; break; case 1: r = x < y ? x : y; break; case 2: r = x > y ? x : y; break; case 3: r = x * y; break; case 4: r = x > 0 ? 1 : x < 0 ? -1 : 0; break;
                case 6: r = x; break; case 9: r = Floor(x); break; case 11: r = Floor(x + 0.5); break; default: return "arithmetic"; }
            } else if (cat == 3) {
                op = hi >> 23 & 15;
                e = Arg(S, t, Pixel, lo >> 12 & 1 ? 2 : 0, lo & 0x7FF, &a); if (e) return e;
                b = t->R[hi >> 15 & 255];
                e = Arg(S, t, Pixel, lo >> 28 & 1 ? 2 : 0, lo >> 16 & 0x7FF, &c); if (e) return e;
                if (op == 9) { t->R[d] = b ? a : c; continue; }
                if (op != 7) return "arithmetic with three sources";
                x = F(a); y = F(b); z = F(c); r = (double)(float)((lo >> 14 & 1 ? -x : x) * (lo >> 30 & 1 ? -y : y)) + (lo >> 31 & 1 ? -z : z);
            } else if (cat == 4) {
                op = hi >> 21 & 63; x = F(t->R[lo & 255]); if (lo >> 15 & 1) x = Abs(x); if (lo >> 14 & 1) x = -x;
                r = op == 0 ? (x == 0 ? (a_neg(x) ? -Inf() : Inf()) : 1 / x) : op == 1 ? (x < 0 || x != x ? Inf() - Inf() : x == 0 ? Inf() : 1 / Sqrt(x)) : op == 2 ? Log2(x) : op == 3 ? Exp2(x) : op == 4 ? Sin(x) : Sin(x + 1.5707963267948966);
            } else return "instruction";
            if (sat) r = Clamp(r, 0, 1);
            t->R[d] = B((float)r);
        }
    }
    return "program without an end";
}

/* ---- drawing ---- */

typedef struct _CORNER { double P[4], V[64], Size; } CORNER;
static int g_Sprite;                    /* the triangles at hand are the two halves of a point: V[0], V[1] of Uv are the place inside */
static double g_Uv[3][2];

static const char *Corner(SIM *S, U32 Index, CORNER *C)
{
    static TH t; const U32 *r = S->Reg; const U32 n = GET(r[REG_VFD_CONTROL_0], A3_VFD_CONTROL_0_STRMFETCHINSTRCNT); U32 i, k, j, at; const char *e;

    for (i = 0; i < 256; i++) t.R[i] = 0x7FC00000;
    t.H0 = t.A0 = t.P0 = t.Dead = 0;
    if (Index > r[REG_VFD_INDEX_MIN + 1]) return "corner beyond the highest one";
    if (n == 0 || n > 16 || n != GET(r[REG_VFD_CONTROL_0], A3_VFD_CONTROL_0_STRMDECINSTRCNT) || GET(r[REG_VFD_CONTROL_0], A3_VFD_CONTROL_0_TOTALATTRTOVS) != 4 * n ||
        GET(r[REG_SP_VS_CTRL_REG1], A3_SP_VS_CTRL_REG1_INITIALOUTSTANDING) != 4 * n) return "number of inputs";
    for (i = 0; i < n; i++) {
        const U32 f = r[REG_VFD_FETCH0_INSTR_0 + 2 * i], q = r[REG_VFD_DECODE0_INSTR + i], bytes = GET(f, A3_VFD_FETCH0_INSTR_0_FETCHSIZE) + 1, fmt = GET(q, A3_VFD_DECODE0_INSTR_FORMAT), d = GET(q, A3_VFD_DECODE0_INSTR_REGID);
        const U8 *p = S->Mem(S->Context, r[REG_VFD_FETCH0_INSTR_0 + 2 * i + 1] + Index * GET(f, A3_VFD_FETCH0_INSTR_0_BUFSTRIDE), bytes); double v[4] = {0, 0, 0, 1}; U32 comps;

        if (!p) return "corners outside the memory";
        if (GET(q, A3_VFD_DECODE0_INSTR_SHIFTCNT) != bytes || GET(f, A3_VFD_FETCH0_INSTR_0_INDEXCODE) != i || !(q & A3_VFD_DECODE0_INSTR_SWITCHNEXT) != (i + 1 == n) || !(f & A3_VFD_FETCH0_INSTR_0_SWITCHNEXT) != (i + 1 == n) ||
            GET(q, A3_VFD_DECODE0_INSTR_WRITEMASK) != 15) return "input words";
        switch (fmt) {
        case VFMT_32_FLOAT: case VFMT_32_32_FLOAT: case VFMT_32_32_32_FLOAT: case VFMT_32_32_32_32_FLOAT: comps = fmt + 1; for (k = 0; k < comps; k++) v[k] = F(Le(p + 4 * k, 4)); if (bytes != 4 * comps) return "input size"; break;
        case VFMT_16_16_FLOAT: case VFMT_16_16_16_16_FLOAT: comps = fmt - VFMT_16_FLOAT + 1; for (k = 0; k < comps; k++) v[k] = Half(Le(p + 2 * k, 2)); if (bytes != 2 * comps) return "input size"; break;
        case VFMT_8_8_8_8_UNORM: for (k = 0; k < 4; k++) v[k] = p[k] / 255.0; if (bytes != 4) return "input size"; break;
        case VFMT_8_8_8_8_UINT: for (k = 0; k < 4; k++) v[k] = p[k]; if (bytes != 4) return "input size"; break;
        case VFMT_16_16_SINT: case VFMT_16_16_16_16_SINT: case VFMT_16_16_SNORM: case VFMT_16_16_16_16_SNORM: case VFMT_16_16_UNORM: case VFMT_16_16_16_16_UNORM:
            comps = (fmt & 3) + 1; for (k = 0; k < comps; k++) { const U32 h = Le(p + 2 * k, 2); v[k] = fmt < VFMT_16_SNORM ? (double)(short)h : fmt < VFMT_16_UNORM ? Sn((short)h, 32767) : h / 65535.0; } if (bytes != 2 * comps) return "input size"; break;
        default: return "input format";
        }
        if (GET(q, A3_VFD_DECODE0_INSTR_SWAP) == A3_WXYZ) { const double x = v[0]; v[0] = v[2]; v[2] = x; } else if (GET(q, A3_VFD_DECODE0_INSTR_SWAP) != A3_WZYX) return "input order";
        for (k = 0; k < 4; k++) t.R[(d + k) & 255] = B((float)v[k]);
    }
    e = Run(S, S->Vs, GET(r[REG_SP_VS_LENGTH_REG], A3_SP_VS_LENGTH_REG_SHADERLENGTH), 0, &t, 1); if (e) return e;
    k = GET(r[REG_SP_VS_PARAM_REG], A3_SP_VS_PARAM_REG_POSREGID);
    for (i = 0; i < 4; i++) C->P[i] = F(t.R[(k + i) & 255]);
    k = GET(r[REG_SP_VS_PARAM_REG], A3_SP_VS_PARAM_REG_PSIZEREGID); C->Size = k == 252 ? 0 : F(t.R[k]);
    for (i = 0; i < 64; i++) C->V[i] = 0;
    for (i = 0; i < GET(r[REG_SP_VS_PARAM_REG], A3_SP_VS_PARAM_REG_TOTALVSOUTVAR); i++) {
        const U32 w = r[REG_SP_VS_OUT0_REG + i / 2] >> 16 * (i & 1), loc = (r[REG_SP_VS_VPC_DST0_REG + i / 4] >> 8 * (i & 3) & 127) - 8;
        for (j = 0, at = loc; j < 4; j++) if (w >> (9 + j) & 1) { at = loc + j + 1; if (at > 64) return "place of a value"; C->V[loc + j] = F(t.R[((w & 255) + j) & 255]); }
        if (at > GET(r[REG_VPC_ATTR], A3_VPC_ATTR_TOTALATTR)) return "more values than announced";
    }
    return 0;
}

static double Factor(U32 f, const double *s, const double *d, const double *c, int k)
{
    double v;
    switch (f & ~1u) {
    case 0: return f;
    case FACTOR_SRC_COLOR: v = s[k]; break;
    case FACTOR_SRC_ALPHA: v = s[3]; break;
    case FACTOR_DST_COLOR: v = d[k]; break;
    case FACTOR_DST_ALPHA: v = d[3]; break;
    case FACTOR_CONSTANT_COLOR: v = c[k]; break;
    case FACTOR_CONSTANT_ALPHA: v = c[3]; break;
    default: v = s[3] < 1 - d[3] ? s[3] : 1 - d[3]; return k == 3 ? 1 : v;
    }
    return f & 1 ? 1 - v : v;
}

static double Op(U32 op, double s, double d, double fs, double fd)
{
    return op == BLEND_DST_PLUS_SRC ? s * fs + d * fd : op == BLEND_SRC_MINUS_DST ? s * fs - d * fd : op == BLEND_DST_MINUS_SRC ? d * fd - s * fs : op == BLEND_MIN_DST_SRC ? (s < d ? s : d) : (s > d ? s : d);
}

/* place of a pixel in the small memory, NULL = not in this tile */
static U8 *Small(SIM *S, int x, int y, U32 Base, U32 Pitch, U32 Unit)
{
    const U32 *r = S->Reg; const int ox = (int)GET(r[REG_RB_WINDOW_OFFSET], A3_RB_WINDOW_OFFSET_X), oy = (int)GET(r[REG_RB_WINDOW_OFFSET], A3_RB_WINDOW_OFFSET_Y);
    const U32 at = Base + (U32)(y - oy) * Pitch + (U32)(x - ox) * Unit;

    if (x < ox || y < oy || (U32)(x - ox) >= GET(r[REG_RB_RENDER_CONTROL], A3_RB_RENDER_CONTROL_BIN_WIDTH) << 5 || at + Unit > sizeof(S->Small)) return 0;
    return S->Small + at;
}

static int Compare(U32 f, U32 a, U32 b) { return (f & 1 && a < b) || (f & 2 && a == b) || (f & 4 && a > b); }
static U32 StencilOp(U32 op, U32 v, U32 ref)
{
    switch (op) { case A3_STENCIL_ZERO: return 0; case A3_STENCIL_REPLACE: return ref; case A3_STENCIL_INCR_CLAMP: return v < 255 ? v + 1 : 255; case A3_STENCIL_DECR_CLAMP: return v ? v - 1 : 0;
    case A3_STENCIL_INVERT: return ~v & 255; case A3_STENCIL_INCR_WRAP: return (v + 1) & 255; case A3_STENCIL_DECR_WRAP: return (v - 1) & 255; default: return v; }
}

/* the depth and stencil test of one pixel; *Pass = it is drawn. In memory: 24 bits of depth, below them 8 bits of stencil */
static const char *DepthTest(SIM *S, int x, int y, double Z, int Back, int *Pass)
{
    const U32 *r = S->Reg, dc = r[REG_RB_DEPTH_CONTROL], sc = r[REG_RB_STENCIL_CONTROL], di = r[REG_RB_DEPTH_INFO], fmt = GET(di, A3_RB_DEPTH_INFO_DEPTH_FORMAT), unit = fmt == A3_DEPTHX_16 ? 2 : 4;
    const U32 base = (di >> 11) << 12, pitch = r[REG_RB_DEPTH_PITCH] << 3, bf = Back && (sc & A3_RB_STENCIL_CONTROL_STENCIL_ENABLE_BF), rm = r[bf ? REG_RB_STENCILREFMASK_BF : REG_RB_STENCILREFMASK], ops = bf ? sc >> 12 : sc;
    U32 max = fmt == A3_DEPTHX_16 ? 0xFFFF : 0xFFFFFF, z, old, st, v; int ok, sten = (sc & A3_RB_STENCIL_CONTROL_STENCIL_ENABLE) != 0; U8 *p;

    *Pass = 1;
    if (!(dc & (A3_RB_DEPTH_CONTROL_Z_TEST_ENABLE | A3_RB_DEPTH_CONTROL_Z_WRITE_ENABLE)) && !sten) return 0;
    if (r[REG_RB_MODE_CONTROL] & A3_RB_MODE_CONTROL_GMEM_BYPASS) return "depth test without the small memory";
    if (fmt > A3_DEPTHX_24_8 || pitch != (GET(r[REG_RB_RENDER_CONTROL], A3_RB_RENDER_CONTROL_BIN_WIDTH) << 5) * unit || (sten && fmt != A3_DEPTHX_24_8)) return "depth words";
    p = Small(S, x, y, base, pitch, unit); if (!p) return "depth outside the small memory";
    v = Le(p, unit); old = unit == 4 ? v >> 8 : v; st = v & 255; z = (U32)(Clamp(Z, 0, 1) * max + 0.5);
    if (sten) {
        const U32 mask = rm >> 8 & 255, wr = rm >> 16 & 255, ref = rm & 255;
        if ((rm >> 24) != 255) return "stencil masks";
        if (!Compare(ops >> 8 & 7, ref & mask, st & mask)) { st = (st & ~wr) | (StencilOp(ops >> 11 & 7, st, ref) & wr); *Pass = 0; }
        else {
            ok = !(dc & A3_RB_DEPTH_CONTROL_Z_TEST_ENABLE) || Compare(GET(dc, A3_RB_DEPTH_CONTROL_ZFUNC), z, old);
            st = (st & ~wr) | (StencilOp(ok ? ops >> 14 & 7 : ops >> 17 & 7, st, ref) & wr); *Pass = ok;
        }
    } else *Pass = !(dc & A3_RB_DEPTH_CONTROL_Z_TEST_ENABLE) || Compare(GET(dc, A3_RB_DEPTH_CONTROL_ZFUNC), z, old);
    if (*Pass && (dc & A3_RB_DEPTH_CONTROL_Z_WRITE_ENABLE)) old = z;
    v = unit == 4 ? old << 8 | st : old;
    for (z = 0; z < unit; z++) p[z] = (U8)(v >> 8 * z);
    return 0;
}

static U32 ColorUnit(U32 fmt)
{
    switch (fmt) {
    case RB_A8_UNORM: case RB_R8_UNORM: return 1;
    case RB_R5G6B5_UNORM: case RB_R8G8_UNORM: return 2;
    case RB_R8G8B8A8_UNORM: case RB_R16G16_UNORM: case RB_R16G16_FLOAT: case RB_R32_FLOAT: return 4;
    case RB_R16G16B16A16_FLOAT: case RB_R16G16B16A16_UNORM: case RB_R32G32_FLOAT: return 8;
    case RB_R32G32B32A32_FLOAT: return 16;
    default: return 0;
    }
}

/* one of the pictures, N = 0..3 */
static const char *Pixel(SIM *S, U32 N, int x, int y, const double *Color)
{
    const U32 *r = S->Reg + 4 * N, *g = S->Reg, info = r[REG_RB_MRT0_BUF_INFO], fmt = GET(info, A3_RB_MRT0_BUF_INFO_COLOR_FORMAT), ctl = r[REG_RB_MRT0_CONTROL], bc = r[REG_RB_MRT0_BLEND_CONTROL];
    const U32 base = GET(r[REG_RB_MRT0_BUF_BASE], A3_RB_MRT0_BUF_BASE_COLOR_BUF_BASE) << 5, pitch = GET(info, A3_RB_MRT0_BUF_INFO_COLOR_BUF_PITCH) << 5, en = GET(ctl, A3_RB_MRT0_CONTROL_COMPONENT_ENABLE);
    const int wide = fmt == RB_R32_FLOAT || fmt == RB_R32G32_FLOAT || fmt == RB_R32G32B32A32_FLOAT, isfloat = wide || fmt == RB_R16G16_FLOAT || fmt == RB_R16G16B16A16_FLOAT, srgb = (info & A3_RB_MRT0_BUF_INFO_COLOR_SRGB) != 0; double s[4], d[4] = {0, 0, 0, 1}, bcolor[4], o[4]; U32 unit, v = 0, swap = GET(info, A3_RB_MRT0_BUF_INFO_COLOR_SWAP); int i; U8 *p;

    unit = ColorUnit(fmt);
    if (!unit) return "target format";
    if (g[REG_RB_MODE_CONTROL] & A3_RB_MODE_CONTROL_GMEM_BYPASS ? pitch % (32 * unit < 128 ? 128 : 32 * unit) : pitch != (GET(g[REG_RB_RENDER_CONTROL], A3_RB_RENDER_CONTROL_BIN_WIDTH) << 5) * unit) return "target pitch";
    if (g[REG_RB_MODE_CONTROL] & A3_RB_MODE_CONTROL_GMEM_BYPASS) {
        if ((info & A3_RB_MRT0_BUF_INFO_COLOR_TILE_MODE_MASK) != A3_RB_MRT0_BUF_INFO_COLOR_TILE_MODE(A3_LINEAR)) return "target order in memory";
        p = S->Mem(S->Context, base + (U32)y * pitch + (U32)x * unit, unit); if (!p) return "target outside the memory";
    } else {
        if ((info & A3_RB_MRT0_BUF_INFO_COLOR_TILE_MODE_MASK) != A3_RB_MRT0_BUF_INFO_COLOR_TILE_MODE(A3_TILE_32X32)) return "target order in the small memory";
        p = Small(S, x, y, base, pitch, unit); if (!p) return "target outside the small memory";
    }
    switch (fmt) {
    case RB_R8G8B8A8_UNORM: for (i = 0; i < 4; i++) d[i] = p[i] / 255.0; break;
    case RB_R5G6B5_UNORM: v = Le(p, 2); d[0] = (v & 31) / 31.0; d[1] = (v >> 5 & 63) / 63.0; d[2] = (v >> 11) / 31.0; break;
    case RB_R8G8_UNORM: d[1] = p[1] / 255.0; d[0] = p[0] / 255.0; break;
    case RB_A8_UNORM: case RB_R8_UNORM: d[0] = p[0] / 255.0; break;
    case RB_R16G16_UNORM: case RB_R16G16B16A16_UNORM: for (i = 0; i < (int)unit / 2; i++) d[i] = Le(p + 2 * i, 2) / 65535.0; break;
    case RB_R32_FLOAT: case RB_R32G32_FLOAT: case RB_R32G32B32A32_FLOAT: for (i = 0; i < (int)unit / 4; i++) d[i] = F(Le(p + 4 * i, 4)); break;
    default: for (i = 0; i < (int)unit / 2; i++) d[i] = Half(Le(p + 2 * i, 2)); break;
    }
    if (swap != A3_WXYZ && swap != A3_WZYX) return "target order";
    if (!(g[REG_RB_MODE_CONTROL] & A3_RB_MODE_CONTROL_GMEM_BYPASS)) swap = A3_WZYX;     /* turned round when it is saved */
    if (swap == A3_WXYZ) { const double q = d[0]; d[0] = d[2]; d[2] = q; }
    if (srgb) for (i = 0; i < 3; i++) d[i] = ToLinear(d[i]);
    for (i = 0; i < 4; i++) { s[i] = isfloat ? Color[i] : Clamp(Color[i], 0, 1); bcolor[i] = Half(g[REG_RB_BLEND_RED + i] >> 16); }
    if ((ctl & A3_RB_MRT0_CONTROL_BLEND) != 0 && !(ctl & A3_RB_MRT0_CONTROL_READ_DEST_ENABLE)) return "blending without the old picture";
    for (i = 0; i < 4; i++) {
        const U32 sf = i < 3 ? bc & 31 : bc >> 16 & 31, op = i < 3 ? bc >> 5 & 7 : bc >> 21 & 7, df = i < 3 ? bc >> 8 & 31 : bc >> 24 & 31;
        o[i] = !(en >> i & 1) ? d[i] : (ctl & A3_RB_MRT0_CONTROL_BLEND) && (i < 3 || (ctl & A3_RB_MRT0_CONTROL_BLEND2)) ? Op(op, s[i], d[i], Factor(sf, s, d, bcolor, i), Factor(df, s, d, bcolor, i)) : s[i];
        if (!isfloat) o[i] = Clamp(o[i], 0, 1);
    }
    if (srgb) for (i = 0; i < 3; i++) o[i] = ToSrgb(o[i]);
    if (swap == A3_WXYZ) { const double q = o[0]; o[0] = o[2]; o[2] = q; }
#define N8(v) ((U8)((v) * 255 + 0.5))
    switch (fmt) {
    case RB_R8G8B8A8_UNORM: for (i = 0; i < 4; i++) p[i] = N8(o[i]); break;
    case RB_R5G6B5_UNORM: v = (U32)(o[0] * 31 + 0.5) | (U32)(o[1] * 63 + 0.5) << 5 | (U32)(o[2] * 31 + 0.5) << 11; p[0] = (U8)v; p[1] = (U8)(v >> 8); break;
    case RB_R8G8_UNORM: p[1] = N8(o[1]); p[0] = N8(o[0]); break;
    case RB_A8_UNORM: case RB_R8_UNORM: p[0] = N8(o[0]); break;
    case RB_R32_FLOAT: case RB_R32G32_FLOAT: case RB_R32G32B32A32_FLOAT: for (i = 0; i < (int)unit / 4; i++) { int k; v = B((float)o[i]); for (k = 0; k < 4; k++) p[4 * i + k] = (U8)(v >> 8 * k); } break;
    default: for (i = 0; i < (int)unit / 2; i++) { v = fmt == RB_R16G16_UNORM || fmt == RB_R16G16B16A16_UNORM ? (U32)(o[i] * 65535 + 0.5) : ToHalf(o[i]); p[2 * i] = (U8)v; p[2 * i + 1] = (U8)(v >> 8); } break;
    }
    S->Pixels += N == 0;
    return 0;
}

/* works in homogeneous coordinates, so corners behind the eye need no clipping */
static const char *Triangle(SIM *S, const CORNER *a, const CORNER *b, const CORNER *c)
{
    static TH t[4]; const U32 *r = S->Reg; const CORNER *v[3]; double X[3], Y[3], W[3], E[3][3], det, zz[4], bias = 0; int i, x, y, k, q, x0, y0, x1, y1, back; const char *e;
    const U32 su = r[REG_GRAS_SU_MODE_CONTROL], n = GET(r[REG_VPC_ATTR], A3_VPC_ATTR_TOTALATTR), cr = GET(r[REG_SP_FS_MRT0_REG], A3_SP_FS_MRT0_REG_REGID), more = GET(r[REG_RB_MODE_CONTROL], A3_RB_MODE_CONTROL_MRT), units = GET(r[REG_SP_FS_LENGTH_REG], A3_SP_FS_LENGTH_REG_SHADERLENGTH);

    v[0] = a; v[1] = b; v[2] = c;
    for (i = 0; i < 3; i++) { W[i] = v[i]->P[3]; X[i] = v[i]->P[0] * F(r[REG_GRAS_CL_VPORT_XOFFSET + 1]) + W[i] * F(r[REG_GRAS_CL_VPORT_XOFFSET]); Y[i] = v[i]->P[1] * F(r[REG_GRAS_CL_VPORT_XOFFSET + 3]) + W[i] * F(r[REG_GRAS_CL_VPORT_XOFFSET + 2]); }
    /* the chip counts in fractions of a pixel: without that, rounding decides about pixels whose centre lies exactly on an edge */
    if (W[0] > 0 && W[1] > 0 && W[2] > 0) for (i = 0; i < 3; i++) if (Abs(X[i] / W[i]) < 30000 && Abs(Y[i] / W[i]) < 30000) { X[i] = Floor(X[i] / W[i] * 256 + 0.5) / 256 * W[i]; Y[i] = Floor(Y[i] / W[i] * 256 + 0.5) / 256 * W[i]; }   /* like Microsoft's; the real one rounds to 1/16 (measured) */
    for (i = 0; i < 3; i++) { const int j = (i + 1) % 3, l = (i + 2) % 3; E[i][0] = Y[j] * W[l] - Y[l] * W[j]; E[i][1] = X[l] * W[j] - X[j] * W[l]; E[i][2] = X[j] * Y[l] - X[l] * Y[j]; }
    if (more != GET(r[REG_SP_FS_OUTPUT_REG], A3_SP_FS_OUTPUT_REG_MRT) || (more != 0 && !(r[REG_RB_MODE_CONTROL] & A3_RB_MODE_CONTROL_GMEM_BYPASS))) return "number of pictures";
    det = X[0] * E[0][0] + Y[0] * E[0][1] + W[0] * E[0][2];
    if (det == 0 || det != det) return 0;
    /* y points down on the screen: a positive area is clockwise */
    if ((det > 0) == ((su & A3_GRAS_SU_MODE_CONTROL_FRONT_CW) != 0) ? (su & A3_GRAS_SU_MODE_CONTROL_CULL_FRONT) != 0 : (su & A3_GRAS_SU_MODE_CONTROL_CULL_BACK) != 0) return 0;
    back = (det > 0) != ((su & A3_GRAS_SU_MODE_CONTROL_FRONT_CW) != 0);
    if (su & A3_GRAS_SU_MODE_CONTROL_POLY_OFFSET) {     /* units of half a step of the depth buffer */
        double g[2]; const double f = F(r[REG_GRAS_CL_VPORT_XOFFSET + 5]);
        for (k = 0; k < 2; k++) { double a0 = 0; for (i = 0; i < 3; i++) a0 += E[i][k] * v[i]->P[2]; g[k] = Abs(a0 / det * f); }
        bias = (g[0] > g[1] ? g[0] : g[1]) * ((int)(r[REG_GRAS_SU_POLY_OFFSET_SCALE] << 8) >> 8) / 1048576.0 + (int)r[REG_GRAS_SU_POLY_OFFSET_SCALE + 1] / 64.0 / 2 / (GET(r[REG_RB_DEPTH_INFO], A3_RB_DEPTH_INFO_DEPTH_FORMAT) == A3_DEPTHX_16 ? 65535.0 : 16777215.0);
    }
    x0 = (int)FL(r[REG_GRAS_SC_WINDOW_SCISSOR_TL], 0, 14); y0 = (int)FL(r[REG_GRAS_SC_WINDOW_SCISSOR_TL], 16, 30); x1 = (int)FL(r[REG_GRAS_SC_WINDOW_SCISSOR_BR], 0, 14); y1 = (int)FL(r[REG_GRAS_SC_WINDOW_SCISSOR_BR], 16, 30);
    { const int a0 = (int)FL(r[REG_GRAS_SC_SCREEN_SCISSOR_TL], 0, 14), b0 = (int)FL(r[REG_GRAS_SC_SCREEN_SCISSOR_TL], 16, 30), a1 = (int)FL(r[REG_GRAS_SC_SCREEN_SCISSOR_BR], 0, 14), b1 = (int)FL(r[REG_GRAS_SC_SCREEN_SCISSOR_BR], 16, 30);
      if (x0 < a0) x0 = a0; if (y0 < b0) y0 = b0; if (x1 > a1) x1 = a1; if (y1 > b1) y1 = b1; }
    for (y = y0 & ~1; y <= y1; y += 2) for (x = x0 & ~1; x <= x1; x += 2) {
        int in = 0;
        for (q = 0; q < 4; q++) {
            const double px = x + (q & 1), py = y + (q >> 1); double l[3], w = 0; int ok = px >= x0 && px <= x1 && py >= y0 && py <= y1;
            for (i = 0; i < 3; i++) {
                const double A = det > 0 ? E[i][0] : -E[i][0], C = det > 0 ? E[i][1] : -E[i][1]; l[i] = (E[i][0] * px + E[i][1] * py + E[i][2]) / det;
                if (l[i] < -1e-12 || (Abs(l[i]) <= 1e-12 && !(A > 0 || (A == 0 && C > 0)))) ok = 0;      /* left and top edges belong to it */
            }
            for (i = 0; i < 3; i++) w += l[i];
            if (!(w > 0)) ok = 0;
            for (k = 0; k < (int)GET(r[REG_GRAS_CL_CLIP_CNTL], A3_GRAS_CL_CLIP_CNTL_NUM_USER_CLIP_PLANES); k++) { double s = 0; int j; for (i = 0; i < 3; i++) for (j = 0; j < 4; j++) s += l[i] * v[i]->P[j] * F(r[REG_GRAS_CL_USER_PLANE0_X + 4 * k + j]); if (!(s >= 0)) ok = 0; }
            { double zc = 0, wc = 0; for (i = 0; i < 3; i++) { zc += l[i] * v[i]->P[2]; wc += l[i] * v[i]->P[3]; } if (zc < -1e-9 * Abs(wc) || zc > wc * (1 + 1e-9)) ok = 0; zz[q] = wc != 0 ? zc / wc * F(r[REG_GRAS_CL_VPORT_XOFFSET + 5]) + F(r[REG_GRAS_CL_VPORT_XOFFSET + 4]) + bias : 0; }
            for (i = 0; i < 256; i++) t[q].R[i] = 0x7FC00000;
            t[q].H0 = t[q].A0 = t[q].P0 = 0; t[q].Dead = !ok; in |= ok;
            for (k = 0; k < (int)n; k++) {
                double s = 0; const U32 mode = r[REG_VPC_VARYING_INTERP0_MODE + k / 16] >> 2 * (k % 16) & 3, repl = r[REG_VPC_VARYING_PS_REPL0_MODE + k / 16] >> 2 * (k % 16) & 3;
                for (i = 0; i < 3; i++) s += l[i] * v[i]->V[k];
                t[q].V[k] = mode == A3_FLAT ? a->V[k] : mode == A3_ZERO ? 0 : mode == A3_ONE ? 1 : w != 0 ? s / w : 0;
                if (g_Sprite && repl) { s = 0; for (i = 0; i < 3; i++) s += l[i] * v[i]->P[3] * g_Uv[i][repl == 1 ? 0 : 1]; s /= w; t[q].V[k] = repl == 3 ? 1 - s : s; }
            }
            for (; k < 64; k++) t[q].V[k] = 1e30;
        }
        if (!in) continue;
        e = Run(S, S->Fs, units, 1, t, 4); if (e) return e;
        for (q = 0; q < 4; q++) if (!t[q].Dead) {
            double o[4]; int pass; for (k = 0; k < 4; k++) o[k] = F(t[q].R[(cr + k) & 255]);
            if (r[REG_RB_RENDER_CONTROL] & A3_RB_RENDER_CONTROL_ALPHA_TEST) { const double a = o[3], lim = Half(r[REG_RB_ALPHA_REF] >> 16); const U32 f = GET(r[REG_RB_RENDER_CONTROL], A3_RB_RENDER_CONTROL_ALPHA_TEST_FUNC); if (!((f & 1 && a < lim) || (f & 2 && a == lim) || (f & 4 && a > lim))) continue; }
            e = DepthTest(S, x + (q & 1), y + (q >> 1), zz[q], back, &pass); if (e) return e;
            if (!pass) continue;
            e = Pixel(S, 0, x + (q & 1), y + (q >> 1), o); if (e) return e;
            for (i = 1; i <= (int)more; i++) { const U32 reg = GET(r[REG_SP_FS_MRT0_REG + i], A3_SP_FS_MRT0_REG_REGID); if (reg >= 192) return "no colour for another picture"; for (k = 0; k < 4; k++) o[k] = F(t[q].R[(reg + k) & 255]); e = Pixel(S, (U32)i, x + (q & 1), y + (q >> 1), o); if (e) return e; }
        }
    }
    return 0;
}

/* a square around the corner, Size pixels wide */
static const char *Point(SIM *S, const CORNER *a, double Size)
{
    static CORNER q[4]; const U32 *r = S->Reg; const double w = a->P[3], dx = Size / 2 * w / F(r[REG_GRAS_CL_VPORT_XOFFSET + 1]), dy = Size / 2 * w / Abs(F(r[REG_GRAS_CL_VPORT_XOFFSET + 3])); const char *e; int i, k;

    if (!(w > 0)) return 0;
    for (i = 0; i < 4; i++) { q[i] = *a; q[i].P[0] += i & 1 ? dx : -dx; q[i].P[1] += i & 2 ? -dy : dy; }        /* the y axis points up here */
    g_Sprite = 1;
    for (k = 0; k < 2; k++) {
        const int n[3] = {k ? 1 : 0, k ? 3 : 1, 2};
        for (i = 0; i < 3; i++) { g_Uv[i][0] = n[i] & 1; g_Uv[i][1] = n[i] >> 1; }
        e = Triangle(S, &q[n[0]], &q[n[1]], &q[n[2]]); if (e) { g_Sprite = 0; return e; }
    }
    g_Sprite = 0;
    return 0;
}

/* one pixel wide: along the longer axis one pixel in every column or row. The corners lie on whole pixels, so half a pixel to each side of it covers just that */
static const char *Line(SIM *S, const CORNER *a, const CORNER *b)
{
    static CORNER q[4]; const U32 *r = S->Reg; const double sx = F(r[REG_GRAS_CL_VPORT_XOFFSET + 1]), sy = F(r[REG_GRAS_CL_VPORT_XOFFSET + 3]); double X[2], Y[2]; int i, flat; const char *e;

    if (!(a->P[3] > 0) || !(b->P[3] > 0)) return 0;             /* behind the eye: not needed for the tests */
    X[0] = a->P[0] / a->P[3] * sx; Y[0] = a->P[1] / a->P[3] * sy; X[1] = b->P[0] / b->P[3] * sx; Y[1] = b->P[1] / b->P[3] * sy;
    flat = Abs(X[1] - X[0]) >= Abs(Y[1] - Y[0]);
    for (i = 0; i < 4; i++) { const double d = i & 1 ? 0.5 : -0.5; q[i] = i & 2 ? *b : *a; if (flat) q[i].P[1] += d / sy * q[i].P[3]; else q[i].P[0] += d / sx * q[i].P[3]; }
    e = Triangle(S, &q[0], &q[1], &q[2]); if (e) return e;
    return Triangle(S, &q[2], &q[1], &q[3]);
}

/* from the small memory to the real one; what is under the rectangle and inside the tile */
static const char *Resolve(SIM *S, U32 Count)
{
    static CORNER c[2]; const U32 *r = S->Reg, cc = r[REG_RB_COPY_CONTROL], info = r[REG_RB_COPY_DEST_INFO], fmt = GET(info, A3_RB_COPY_DEST_INFO_FORMAT), swap = GET(info, A3_RB_COPY_DEST_INFO_SWAP), mode = GET(cc, A3_RB_COPY_CONTROL_MODE);
    const U32 base = cc & 0xFFFFC000, to = (r[REG_RB_COPY_DEST_BASE] >> 4) << 5, tp = r[REG_RB_COPY_DEST_PITCH] << 5, bw = GET(r[REG_RB_RENDER_CONTROL], A3_RB_RENDER_CONTROL_BIN_WIDTH) << 5, mrt = r[REG_RB_MRT0_BUF_INFO], di = r[REG_RB_DEPTH_INFO];
    const U32 unit = ColorUnit(fmt);
    const int x0 = (int)FL(r[REG_GRAS_SC_SCREEN_SCISSOR_TL], 0, 14), y0 = (int)FL(r[REG_GRAS_SC_SCREEN_SCISSOR_TL], 16, 30), x1 = (int)FL(r[REG_GRAS_SC_SCREEN_SCISSOR_BR], 0, 14), y1 = (int)FL(r[REG_GRAS_SC_SCREEN_SCISSOR_BR], 16, 30);
    double X[2], Y[2]; const char *e; U32 i; int x, y, wx0, wy0, wx1, wy1;

    if (Count != 2 || !unit || !(r[REG_RB_RENDER_CONTROL] & A3_RB_RENDER_CONTROL_DISABLE_COLOR_PIPE) || GET(info, A3_RB_COPY_DEST_INFO_COMPONENT_ENABLE) != 15 || (info & 3) != A3_LINEAR) return "words for saving";
    if (mode == RB_COPY_RESOLVE) { if (fmt != GET(mrt, A3_RB_MRT0_BUF_INFO_COLOR_FORMAT) || swap != GET(mrt, A3_RB_MRT0_BUF_INFO_COLOR_SWAP) || base != GET(r[REG_RB_MRT0_BUF_BASE], A3_RB_MRT0_BUF_BASE_COLOR_BUF_BASE) << 5) return "saving another picture"; }
    else if (mode == RB_COPY_DEPTH_STENCIL) { if (base != (di >> 11) << 12 || r[REG_RB_DEPTH_PITCH] << 3 != bw * unit || unit != (GET(di, A3_RB_DEPTH_INFO_DEPTH_FORMAT) == A3_DEPTHX_16 ? 2u : 4u) || swap != A3_WZYX) return "saving another depth buffer"; }
    else return "way of saving";
    for (i = 0; i < 2; i++) { e = Corner(S, i, &c[i]); if (e) return e; X[i] = c[i].P[0] / c[i].P[3] * F(r[REG_GRAS_CL_VPORT_XOFFSET + 1]) + F(r[REG_GRAS_CL_VPORT_XOFFSET]); Y[i] = c[i].P[1] / c[i].P[3] * F(r[REG_GRAS_CL_VPORT_XOFFSET + 3]) + F(r[REG_GRAS_CL_VPORT_XOFFSET + 2]); }
    if (X[0] > x0 || Y[0] > y0 || X[1] <= x1 || Y[1] <= y1 || 0) return "rectangle does not cover the tile";
    wx0 = (int)FL(r[REG_GRAS_SC_WINDOW_SCISSOR_TL], 0, 14); wy0 = (int)FL(r[REG_GRAS_SC_WINDOW_SCISSOR_TL], 16, 30); wx1 = (int)FL(r[REG_GRAS_SC_WINDOW_SCISSOR_BR], 0, 14); wy1 = (int)FL(r[REG_GRAS_SC_WINDOW_SCISSOR_BR], 16, 30);
    for (y = y0; y <= y1; y++) for (x = x0; x <= x1; x++) if (x >= wx0 && x <= wx1 && y >= wy0 && y <= wy1) {
        const U8 *p = Small(S, x, y, base, bw * unit, unit); U8 *q = S->Mem(S->Context, to + (U32)y * tp + (U32)x * unit, unit); U8 b[16];
        if (!p || !q) return "saving outside the memory";
        for (i = 0; i < unit; i++) b[i] = p[i];
        if (swap == A3_WXYZ && unit == 4) { b[0] = p[2]; b[2] = p[0]; }
        else if (swap == A3_WXYZ && fmt == RB_R5G6B5_UNORM) { const U32 v = Le(p, 2), w = v >> 11 | (v & 0x7E0) | (v & 31) << 11; b[0] = (U8)w; b[1] = (U8)(w >> 8); }
        else if (swap != A3_WZYX) return "order for saving";
        for (i = 0; i < unit; i++) q[i] = b[i];
    }
    S->Tiles++;
    return 0;
}

static const char *Draw(SIM *S, U32 Init, U32 Count, U32 Pa, U32 Bytes)
{
    static CORNER c[3]; const U32 *r = S->Reg; const U32 prim = Init & 63, src = Init >> 6 & 3, two = Init >> 11 & 1 ? 4 : 2; const char *e; U32 i, k, tris;
    const U32 W = FL(r[REG_RB_FRAME_BUFFER_DIMENSION], 0, 13), H = FL(r[REG_RB_FRAME_BUFFER_DIMENSION], 14, 27), vl = GET(r[REG_SP_VS_LENGTH_REG], A3_SP_VS_LENGTH_REG_SHADERLENGTH), fl = GET(r[REG_SP_FS_LENGTH_REG], A3_SP_FS_LENGTH_REG_SHADERLENGTH);
    const U8 *ix = 0; const U32 *p; int resolve = 0;

    if (Count == 0) return 0;
    if (r[REG_RB_MODE_CONTROL] & A3_RB_MODE_CONTROL_GMEM_BYPASS) {
        if (GET(r[REG_RB_RENDER_CONTROL], A3_RB_RENDER_CONTROL_BIN_WIDTH) != (W + 31) / 32 || (r[REG_RB_RENDER_CONTROL] & A3_RB_RENDER_CONTROL_ENABLE_GMEM) || r[REG_RB_WINDOW_OFFSET]) return "render mode";
        if (FL(r[REG_GRAS_SC_SCREEN_SCISSOR_BR], 0, 14) != W - 1 || FL(r[REG_GRAS_SC_SCREEN_SCISSOR_BR], 16, 30) != H - 1 || r[REG_GRAS_SC_SCREEN_SCISSOR_TL]) return "scissor";
    } else {
        const U32 bw = GET(r[REG_RB_RENDER_CONTROL], A3_RB_RENDER_CONTROL_BIN_WIDTH), ox = GET(r[REG_RB_WINDOW_OFFSET], A3_RB_WINDOW_OFFSET_X), oy = GET(r[REG_RB_WINDOW_OFFSET], A3_RB_WINDOW_OFFSET_Y), bh = GET(r[REG_VSC_BIN_SIZE], A3_VSC_BIN_SIZE_HEIGHT);
        if (!(r[REG_RB_RENDER_CONTROL] & A3_RB_RENDER_CONTROL_ENABLE_GMEM) || bw == 0 || bh == 0 || bw != GET(r[REG_VSC_BIN_SIZE], A3_VSC_BIN_SIZE_WIDTH) || ox % (32 * bw) || oy % (32 * bh)) return "tile";
        if (FL(r[REG_GRAS_SC_SCREEN_SCISSOR_TL], 0, 14) != ox || FL(r[REG_GRAS_SC_SCREEN_SCISSOR_TL], 16, 30) != oy || FL(r[REG_GRAS_SC_SCREEN_SCISSOR_BR], 0, 14) != (ox + 32 * bw < W ? ox + 32 * bw : W) - 1 ||
            FL(r[REG_GRAS_SC_SCREEN_SCISSOR_BR], 16, 30) != (oy + 32 * bh < H ? oy + 32 * bh : H) - 1) return "scissor of a tile";
        if (GET(r[REG_RB_MODE_CONTROL], A3_RB_MODE_CONTROL_RENDER_MODE) == RB_RESOLVE_PASS) resolve = 1;
        if (GET(r[REG_GRAS_SC_CONTROL], A3_GRAS_SC_CONTROL_RENDER_MODE) != (resolve ? RB_RESOLVE_PASS : RB_RENDERING_PASS) || GET(r[REG_GRAS_SC_CONTROL], A3_GRAS_SC_CONTROL_RASTER_MODE) != (U32)resolve) return "raster mode";
    }
    if (resolve != (prim == DI_PT_RECTLIST)) return "rectangle";
    if (FL(r[REG_GRAS_SC_WINDOW_SCISSOR_BR], 0, 14) >= W || FL(r[REG_GRAS_SC_WINDOW_SCISSOR_BR], 16, 30) >= H) return "scissor";
    if (GET(r[REG_SP_VS_PARAM_REG], A3_SP_VS_PARAM_REG_TOTALVSOUTVAR) > 16 || !FL(r[REG_GRAS_CL_CLIP_CNTL], 12, 12) != !GET(r[REG_VPC_ATTR], A3_VPC_ATTR_TOTALATTR)) return "values";
    /* long programs are read from memory while they run */
    for (k = 0; k < 2; k++) {
        const U32 c0 = r[k ? REG_SP_FS_CTRL_REG0 : REG_SP_VS_CTRL_REG0], units = k ? fl : vl, len = GET(c0, A3_SP_VS_CTRL_REG0_LENGTH);
        if (units == 0 || units > 512 || (c0 & 2 ? len != units : len < 128)) return "program length";
        if (c0 & 2) continue;
        p = (const U32 *)S->Mem(S->Context, r[k ? REG_SP_FS_OBJ_OFFSET_REG + 1 : REG_SP_VS_OBJ_OFFSET_REG + 1], units * 32); if (!p) return "program outside the memory";
        for (i = 0; i < units * 8; i++) (k ? S->Fs : S->Vs)[i] = p[i];
    }
    if (src == DI_SRC_SEL_DMA) { if (Bytes != Count * two || (Pa & 3)) return "index words"; ix = S->Mem(S->Context, Pa, Bytes); if (!ix) return "indices outside the memory"; }
    S->Draws++; S->Drawn = 1;
#define IX(n) (ix ? Le(ix + (n) * two, two) : (n))
    if (resolve) return Resolve(S, Count);
    if (prim == DI_PT_TRILIST) tris = Count / 3;
    else if (prim == DI_PT_TRISTRIP || prim == DI_PT_TRIFAN) tris = Count < 3 ? 0 : Count - 2;
    else {
        const U32 su = S->Reg[REG_GRAS_SU_MODE_CONTROL]; const U32 mm = r[REG_GRAS_SU_POINT_MINMAX];

        if (prim != DI_PT_POINTLIST && prim != DI_PT_LINELIST && prim != DI_PT_LINESTRIP && prim != DI_PT_POINTLIST_PSIZE) return "primitive";
        S->Reg[REG_GRAS_SU_MODE_CONTROL] &= ~(A3_GRAS_SU_MODE_CONTROL_CULL_FRONT | A3_GRAS_SU_MODE_CONTROL_CULL_BACK);
        for (i = 0, e = 0; i < Count && !e; i++) {
            e = Corner(S, IX(i), &c[i & 1]); if (e) break;
            if (prim == DI_PT_POINTLIST || prim == DI_PT_POINTLIST_PSIZE) {
                double s = prim == DI_PT_POINTLIST ? (r[REG_GRAS_SU_POINT_MINMAX + 1] & 0xFFFF) / 16.0 : c[i & 1].Size;
                if (!(s >= (mm & 0xFFFF) / 16.0)) s = (mm & 0xFFFF) / 16.0;
                if (s > (mm >> 16) / 16.0) s = (mm >> 16) / 16.0;
                e = Point(S, &c[i & 1], s);
            } else if (i != 0 && (prim == DI_PT_LINESTRIP || (i & 1))) e = Line(S, &c[(i - 1) & 1], &c[i & 1]);
        }
        S->Reg[REG_GRAS_SU_MODE_CONTROL] = su;
        return e;
    }
    for (i = 0; i < tris; i++) {
        U32 a, b, d;
        if (prim == DI_PT_TRILIST) { a = 3 * i; b = a + 1; d = a + 2; } else if (prim == DI_PT_TRIFAN) { a = i + 1; b = i + 2; d = 0; } else { a = i; b = i + 1 + (i & 1); d = i + 2 - (i & 1); }
        if ((e = Corner(S, IX(a), &c[0])) || (e = Corner(S, IX(b), &c[1])) || (e = Corner(S, IX(d), &c[2]))) return e;
        if (r[REG_PC_PRIM_VTX_CNTL] & A3_PC_PRIM_VTX_CNTL_POLYMODE_ENABLE && FL(r[REG_PC_PRIM_VTX_CNTL], 5, 7) == A3_PC_DRAW_LINES) {
            const U32 su = r[REG_GRAS_SU_MODE_CONTROL]; double x[3], y[3], det; int hidden = 1;
            for (k = 0; k < 3; k++) { x[k] = c[k].P[0] / c[k].P[3] * F(r[REG_GRAS_CL_VPORT_XOFFSET + 1]); y[k] = c[k].P[1] / c[k].P[3] * F(r[REG_GRAS_CL_VPORT_XOFFSET + 3]); if (!(c[k].P[3] > 0)) hidden = 0; }
            det = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
            if (hidden && ((det > 0) == ((su & A3_GRAS_SU_MODE_CONTROL_FRONT_CW) != 0) ? (su & A3_GRAS_SU_MODE_CONTROL_CULL_FRONT) != 0 : (su & A3_GRAS_SU_MODE_CONTROL_CULL_BACK) != 0)) continue;
            S->Reg[REG_GRAS_SU_MODE_CONTROL] = su & ~(A3_GRAS_SU_MODE_CONTROL_CULL_FRONT | A3_GRAS_SU_MODE_CONTROL_CULL_BACK);
            for (k = 0, e = 0; k < 3 && !e; k++) { static CORNER from, to; from = c[k]; to = c[(k + 1) % 3]; e = Line(S, &from, &to); }
            S->Reg[REG_GRAS_SU_MODE_CONTROL] = su;
            if (e) return e;
            continue;
        }
        e = Triangle(S, &c[0], &c[1], &c[2]); if (e) return e;
    }
    return 0;
}

const char *SimRun(SIM *S, const U32 *Words, U32 N)
{
    U32 at = 0, i, idle = 0; const char *e;

    while (at < N) {
        const U32 h = Words[at], n = FL(h, 16, 29) + 1, *d = &Words[at + 1], op = h >> 8 & 255;

        if (h == 0x80000000) { at++; continue; }
        if (n > N - at - 1) return "packet longer than the list";
        at += n + 1;
        if (h >> 30 == 0) {
            const U32 reg = h & 0x7FFF;
            if (h & 0x8000 || reg + n > 0x4000) return "register packet";
            if (reg >= REG_GRAS_CL_VPORT_XOFFSET && reg < REG_GRAS_CL_VPORT_XOFFSET + 6 && !idle) return "view without a pause";
            for (i = 0; i < n; i++) S->Reg[reg + i] = d[i];
            if (reg == REG_UCHE_CACHE_INVALIDATE0_REG && idle) S->Drawn = 0;
            continue;
        }
        if (h >> 30 != 3 || h & 0x80FF) return "packet";
        switch (op) {
        case CP_WAIT_FOR_IDLE: idle = 1; break;
        case CP_NOP: case CP_INVALIDATE_STATE: case CP_EVENT_WRITE: break;
        case CP_SET_BIN: if (n != 3 || d[0]) return "bin packet"; break;
        case CP_INDIRECT_BUFFER_PFE: {
            const U32 *list = n == 2 && d[1] ? (const U32 *)S->Mem(S->Context, d[0], d[1] * 4) : 0;
            if (!list || (d[0] & 3) || S->Depth) return "list in memory";
            S->Depth = 1; e = SimRun(S, list, d[1]); S->Depth = 0; if (e) return e;
            idle = 0;
            break; }
        case CP_DRAW_INDX:
            if ((n != 3 && n != 5) || d[0] || (d[1] >> 6 & 3) != (n == 5 ? DI_SRC_SEL_DMA : DI_SRC_SEL_AUTO_INDEX)) return "draw packet";
            e = Draw(S, d[1], d[2], n == 5 ? d[3] : 0, n == 5 ? d[4] : 0); if (e) return e;
            if (d[2]) idle = 0;
            break;
        case CP_LOAD_STATE: {
            const U32 off = d[0] & 0xFFFF, src = FL(d[0], 16, 18), sb = FL(d[0], 19, 21), units = d[0] >> 22, type = d[1] & 3;
            if (src == A3_SS_INDIRECT && (sb == A3_SB_VERT_SHADER || sb == A3_SB_FRAG_SHADER) && n == 2 && off == 0 && units) {
                const U32 words = type == A3_ST_SHADER ? units * 8 : units * 2; const U32 *p = (const U32 *)S->Mem(S->Context, d[1] & ~3u, words * 4); U32 *to = type == A3_ST_SHADER ? (sb == A3_SB_VERT_SHADER ? S->Vs : S->Fs) : (U32 *)(sb == A3_SB_VERT_SHADER ? S->ConstV : S->ConstF);
                if (!p || (d[1] & 0x1C)) return "program or constants outside the memory";
                if (words > 2048 || type > 1 || (type == A3_ST_CONSTANTS && !idle)) return "size of a program or of constants";
                for (i = 0; i < words; i++) to[i] = p[i];
            } else if (src == A3_SS_DIRECT && sb == A3_SB_FRAG_TEX && type == A3_ST_SHADER && off == 16 && units <= 16 && n == 2 + 2 * units) for (i = 0; i < 2 * units; i++) S->Samp[i / 2][i & 1] = d[2 + i];
            else if (src == A3_SS_DIRECT && sb == A3_SB_FRAG_TEX && type == A3_ST_CONSTANTS && off == 16 && units <= 16 && n == 2 + 4 * units) for (i = 0; i < 4 * units; i++) S->Tex[i / 4][i & 3] = d[2 + i];
            else if (src == A3_SS_DIRECT && sb == A3_SB_FRAG_MIPADDR && type == A3_ST_CONSTANTS && off == 14 * 16 && units <= 224 && n == 2 + units) for (i = 0; i < units; i++) S->Mip[i] = d[2 + i];
            else return "load packet";
            break; }
        default: return "opcode";
        }
    }
    return 0;
}
#endif

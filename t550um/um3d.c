/*
 * um3d.c - drawing for the Direct3D part (t550um.dll)
 *
 * Keeps the state that Direct3D 9 sets and turns every drawing call into jobs of t550gpu.h. A job brings along
 * everything it needs: the corners that are really used, indices, constants and the translated programs. What the
 * jobs of one buffer have in common goes into the buffer only once.
 *
 * Not yet: volume textures, textures for corners, the depth test together with several targets.
 */
#define D3D_UMD_INTERFACE_VERSION D3D_UMD_INTERFACE_VERSION_WIN8
#include <windows.h>
#include <d3d9types.h>
#include <d3d9caps.h>
#include <d3dumddi.h>
#include "../common/t550gpu.h"
#include "../common/a3xx.h"
#include "um.h"
#include "fast.h"
#include "look.h"

#define ALIGN8(n) (((n) + 7) & ~7u)

typedef struct _PLAN {                  /* a drawing job before it goes into the buffer */
    T550_CMD_DRAW_DATA D;
    T550_TEXTURE       T[T550_TEXTURES];
    UM_RESOURCE       *Tex[T550_TEXTURES];
    T550_TARGET        Other[T550_TARGETS - 1];         /* D.More of them */
    UM_RESOURCE       *OtherRes[T550_TARGETS - 1];
    UM_RESOURCE       *Target, *Depth;
    BOOL               NoColor;         /* there is no picture, only a depth buffer: it stands for the target and no colour is written */
    UM_SHADER         *Vs, *Ps;
    BOOL               Direct;          /* Vs is one of Direct's */
    const FLOAT      (*Vc)[4], (*Pc)[4];
    const BOOL        *Vb, *Pb;         /* NULL = no on/off constants */
    FLOAT              Plane[T550_PLANES][4];           /* clip planes, D.Shape >> 4 of them */
} PLAN;

typedef struct _SOURCE {                /* corners of one stream */
    const UCHAR *Mem;                   /* NULL: 0, 0, 0, 1 */
    UINT64       Bytes;                 /* from there on */
    UINT         Stride;
} SOURCE;

static float AsFloat(UINT V)
{
    union { UINT U; float F; } x;

    x.U = V;
    return x.F;
}

static UINT AsWord(float V)
{
    union { UINT U; float F; } x;

    x.F = V;
    return x.U;
}

/* 0..1 as a number of 16 bits */
static UINT AsHalf(float V)
{
    const UINT w = AsWord(V), e = w >> 23 & 255;

    if (e < 113)
        return 0;
    return ((e - 112) << 10) + ((w >> 12 & 0x7FF) + 1) / 2;     /* rounded; may carry into the exponent, which is right */
}

/* ---- programs ---- */

static SRWLOCK g_Lock = SRWLOCK_INIT;           /* the translator works in one place */

static UM_SHADER *Translate(CONST UINT *Tokens, UINT Bytes, BOOL Pixel, const SH_STATE *State)
{
    static SH_PROGRAM p;
    UM_SHADER *s;
    UINT i, k;
    int e;

    AcquireSRWLockExclusive(&g_Lock);
    e = ShTranslate(Tokens, Bytes / 4, State, &p);
    if (e != SH_OK)
        p.Count = p.Consts = 0;
    s = UmZero(sizeof(*s) + 16 + p.Count * sizeof(p.Code[0]) + p.Consts * sizeof(s->Const[0]) + Bytes);
    if (s) {
        s->Pixel = Pixel;
        s->Error = e;
        s->Words = p.Count;
        s->Consts = p.Consts;
        s->Position = p.Position;
        s->PointSize = p.PointSize;
        CopyMemory(s->Color, p.Color, sizeof(s->Color));
        CopyMemory(s->Key, p.Key, sizeof(s->Key));
        s->Kills = p.Kills;
        s->Faces = p.Faces;
        s->Ints = p.Ints;
        s->Samplers = p.Samplers;
        s->Inputs = p.Inputs;
        CopyMemory(s->Link, p.Link, sizeof(s->Link));
        CopyMemory(s->LinkMask, p.LinkMask, sizeof(s->LinkMask));
        if (Pixel)
            Trace("  links: places %u %u %u %u %u %u %u %u %u %u, masks %x %x %x %x %x %x %x %x %x %x\r\n", p.Link[0], p.Link[1], p.Link[2], p.Link[3], p.Link[4], p.Link[5], p.Link[6], p.Link[7], p.Link[8], p.Link[9],
                  p.LinkMask[0], p.LinkMask[1], p.LinkMask[2], p.LinkMask[3], p.LinkMask[4], p.LinkMask[5], p.LinkMask[6], p.LinkMask[7], p.LinkMask[8], p.LinkMask[9]);
        CopyMemory(s->SamplerKind, p.SamplerKind, sizeof(s->SamplerKind));
        for (i = 0; i < p.Inputs; i++) {
            s->Input[i].Usage = p.Input[i].Usage;
            s->Input[i].Index = p.Input[i].Index;
            s->Input[i].Reg = p.Input[i].Reg;
            s->Input[i].Number = p.Input[i].Number;
        }
        s->Code = (unsigned long long *)(((ULONG_PTR)(s + 1) + 15) & ~(ULONG_PTR)15);
        CopyMemory(s->Code, p.Code, p.Count * sizeof(p.Code[0]));
        s->Const = (PVOID)(s->Code + p.Count);
        for (i = 0; i < p.Consts; i++) {
            s->Const[i].From = p.Const[i].From;
            s->Own |= Pixel && p.Const[i].From >= SH_OWN_CONSTS && p.Const[i].From < 256;
            for (k = 0; k < 4; k++)
                s->Const[i].Num[k] = p.Const[i].Num[k];
        }
        s->Tokens = (UINT *)(s->Const + p.Consts);
        s->Bytes = Bytes;
        s->Model = Bytes >= 4 ? Tokens[0] >> 8 & 255 : 0;
        CopyMemory(s->Tokens, Tokens, Bytes);
        if (State)
            s->State = *State;
        if (!Pixel && e == SH_OK)
            ShPlaceFind(s->Tokens, Bytes / 4, &s->Place);
    }
    ReleaseSRWLockExclusive(&g_Lock);
    return s;
}

/* which fog has to be mixed into the colours after a pixel program of model 1 or 2: SH_FOG_* */
static UINT FogKind(const UM_DEVICE *D, const UM_SHADER *Vs)
{
    static const UCHAR kind[4] = {SH_FOG_CORNER, SH_FOG_EXP, SH_FOG_EXP2, SH_FOG_LINEAR};       /* D3DFOGMODE */
    const UINT mode = D->Rs[D3DDDIRS_FOGTABLEMODE];

    if (!D->Rs[D3DDDIRS_FOGENABLE] || mode > 3 || (mode == 0 && Vs->Link[SH_LINK_FOG] == SH_NONE))
        return SH_FOG_NONE;
    return kind[mode] | (mode != 0 && D->Wide ? SH_FOG_W : 0);
}

static BOOL Same(const SH_STATE *A, const SH_STATE *B)
{
    const UINT *a = (const UINT *)A, *b = (const UINT *)B;
    UINT i;

    for (i = 0; i < sizeof(*A) / 4 && a[i] == b[i]; i++) {
    }
    return i == sizeof(*A) / 4;
}

/*
 * The program for the state that is set, translated when first needed: pixel programs with fog, for the kinds of textures
 * (model 1) and for the side of the triangles; loops that run as often as a constant says. Vs: for a pixel program.
 */
static UM_SHADER *Fitting(const UM_DEVICE *D, const UM_SHADER *Vs, UM_SHADER *S)
{
    UM_SHADER *v;
    SH_STATE st;
    UINT i;

    if (S->Error || (!S->Pixel && S->Ints == 0))
        return S;
    ZeroMemory(&st, sizeof(st));
    if (S->Pixel && S->Model < 3)
        st.Fog = FogKind(D, Vs);
    for (i = 0; i < 6 && S->Pixel && S->Model == 1; i++) {
        const UM_RESOURCE *t = D->Tex[i];

        if (t && t->Count == 6 * t->Levels)
            st.Cube |= 1u << i;
        else if (t && (S->Tokens[0] & 0xFF) < 4 && (D->Tss[i][D3DDDITSS_TEXTURETRANSFORMFLAGS] & D3DTTFF_PROJECTED))
            st.Divide |= 1u << i;
    }
    st.Back = S->Faces && D->Back;
    for (i = 0; i < 16 && S->Ints != 0; i++) {
        if (S->Ints >> i & 1)
            CopyMemory(st.Int[i], S->Pixel ? D->Pi[i] : D->Vi[i], sizeof(st.Int[i]));
    }
    for (v = S; v && !Same(&v->State, &st); v = v->Next) {
    }
    if (!v) {
        v = Translate(S->Tokens, S->Bytes, S->Pixel, &st);
        if (!v)
            return S;
        v->Next = S->Next;
        S->Next = v;
    }
    return v->Error ? S : v;            /* too long with it: better without fog than not at all */
}

/* the constants that stand for states: bump matrices or the sizes of the textures, fog, view */
static VOID OwnConsts(UM_DEVICE *D, const UM_SHADER *S, const UINT *View)
{
    const float range = D->MaxZ - D->MinZ, density = AsFloat(D->Rs[D3DDDIRS_FOGDENSITY]), from = AsFloat(D->Rs[D3DDDIRS_FOGSTART]), to = AsFloat(D->Rs[D3DDDIRS_FOGEND]);
    const UINT mode = D->Rs[D3DDDIRS_FOGTABLEMODE], color = D->Rs[D3DDDIRS_FOGCOLOR];
    const UINT *now = (const UINT *)D->Pc[SH_OWN_CONSTS];
    float c[SH_VIEW + 1 - SH_OWN_CONSTS][4], scale, offset = 0;
    UINT i;

    ZeroMemory(c, sizeof(c));
    for (i = 0; i < 16 && S->Model > 1; i++) {
        const UM_RESOURCE *t = D->Tex[i];
        const UINT first = t ? min(D->Tss[i][D3DDDITSS_MAXMIPLEVEL], t->Levels - 1) : 0;

        c[SH_TEX_SIZE - SH_OWN_CONSTS + i][0] = t ? (float)t->Surf[first].Width : 1.0f;
        c[SH_TEX_SIZE - SH_OWN_CONSTS + i][1] = t ? (float)t->Surf[first].Height : 1.0f;
    }
    for (i = 0; i < 6 && S->Model == 1; i++) {
        const UINT *t = D->Tss[i];
        float *m = c[SH_BUMP - SH_OWN_CONSTS + 2 * i];

        m[0] = AsFloat(t[D3DDDITSS_BUMPENVMAT00]);
        m[1] = AsFloat(t[D3DDDITSS_BUMPENVMAT01]);
        m[2] = AsFloat(t[D3DDDITSS_BUMPENVMAT10]);
        m[3] = AsFloat(t[D3DDDITSS_BUMPENVMAT11]);
        m[4] = AsFloat(t[D3DDDITSS_BUMPENVLSCALE]);
        m[5] = AsFloat(t[D3DDDITSS_BUMPENVLOFFSET]);
    }
    for (i = 0; i < 3; i++)
        c[SH_FOG_COLOR - SH_OWN_CONSTS][i] = (float)(color >> (16 - 8 * i) & 255) / 255.0f;
    if (mode == D3DFOG_LINEAR) {        /* (end - d) / (end - start) */
        scale = to != from ? -1.0f / (to - from) : 0;
        offset = to != from ? to / (to - from) : 1.0f;
    } else {                            /* the program works out 2^-x or 2^-(x * x) */
        scale = density * (mode == D3DFOG_EXP ? 1.442695041f : 1.201122409f);
    }
    if (!D->Wide) {                     /* the program knows the depth before the view: 0..1 */
        offset += scale * D->MinZ;
        scale *= range;
    }
    c[SH_VIEW - SH_OWN_CONSTS][0] = AsFloat(View[1]);
    c[SH_VIEW - SH_OWN_CONSTS][1] = AsFloat(View[0]);
    c[SH_VIEW - SH_OWN_CONSTS][2] = AsFloat(View[3]);
    c[SH_VIEW - SH_OWN_CONSTS][3] = AsFloat(View[2]);
    c[SH_FOG_NUM - SH_OWN_CONSTS][0] = scale;
    c[SH_FOG_NUM - SH_OWN_CONSTS][1] = offset;
    for (i = 0; i < sizeof(c) / 4 && now[i] == ((const UINT *)c)[i]; i++) {
    }
    if (i < sizeof(c) / 4) {
        CopyMemory(D->Pc[SH_OWN_CONSTS], c, sizeof(c));
        D->PcSerial++;
    }
}

/* a long pixel program of Windows' desktop: shorter, and in two parts if one of them belongs to a small picture (fast.c) */
static UM_SHADER *Quicken(const UM_DEVICE *D, UM_SHADER *S, CONST UINT *Code, UINT Bytes)
{
    const UINT words = Bytes / 4, room = words + 100;
    FAST_SPLIT f;
    UM_SHADER *q;
    UINT *t, now;

    if (!D->Desk || D->Plain || S->Error || S->Words <= T550_LONG_FROM || words > T550_LONG_WORDS)
        return S;
    t = UmZero((SIZE_T)room * 3 * sizeof(UINT));
    if (!t)
        return S;
    CopyMemory(t, Code, (SIZE_T)words * sizeof(UINT));
    now = FastNoise(t, words);
    if (now != words) {
        q = Translate(t, now * 4, TRUE, NULL);
        if (q && !q->Error && q->Words < S->Words) {
            Trace("quicker: %u instructions instead of %u\r\n", q->Words, S->Words);
            UmDrop(S);
            S = q;
        } else {
            UmDrop(q);
            CopyMemory(t, Code, (SIZE_T)words * sizeof(UINT));
            now = words;
        }
    }
    if (FastSplit(t, now, t + room, t + 2 * room, room, &f)) {
        S->Part = Translate(t + room, f.WordsA * 4, TRUE, NULL);
        S->Rest = Translate(t + 2 * room, f.WordsB * 4, TRUE, NULL);
        S->Unit = f.Sampler;
        if (!S->Part || !S->Rest || S->Part->Error || S->Rest->Error || S->Rest->Words + 20 > S->Words) {
            UmDrop(S->Part);
            UmDrop(S->Rest);
            S->Part = S->Rest = NULL;
        } else {
            Trace("in two: %u instructions for each point of texture %u, then %u instead of %u\r\n", S->Part->Words, S->Unit, S->Rest->Words, S->Words);
        }
    }
    UmDrop(t);
    return S;
}

static HRESULT Make(UM_DEVICE *D, CONST UINT *Code, UINT Bytes, BOOL Pixel, HANDLE *Out)
{
    UM_SHADER *s = Translate(Code, Bytes, Pixel, NULL);

    if (!s)
        return E_OUTOFMEMORY;
    D->Stat.Programs++;
    if (s->Error) {
        D->Stat.BadPrograms++;
        D->Stat.LastProgram = (UINT)s->Error;
        UmTellBad(D, Code, Bytes / 4, (UINT)s->Error);
    }
#ifdef UM_TRACE
    {
        UINT i;

        Trace("  shader %u bytes:", Bytes);
        for (i = 0; i < Bytes / 4 && i < 220; i++)
            Trace(" %08x", Code[i]);
        Trace("\r\n  -> error %d, %u instructions, %u constants, samplers %x\r\n", s->Error, s->Words, s->Consts, s->Samplers);
    }
#endif
    if (Pixel)
        s = Quicken(D, s, Code, Bytes);
    *Out = s;                           /* one that cannot be translated draws nothing */
    return S_OK;
}

static HRESULT APIENTRY CreateVertexShaderFunc(HANDLE Device, D3DDDIARG_CREATEVERTEXSHADERFUNC *A, CONST UINT *Code)
{
    return Make(Device, Code, A->Size, FALSE, &A->ShaderHandle);
}

static HRESULT APIENTRY CreatePixelShader(HANDLE Device, D3DDDIARG_CREATEPIXELSHADER *A, CONST UINT *Code)
{
    return Make(Device, Code, A->CodeSize, TRUE, &A->ShaderHandle);
}

static HRESULT APIENTRY CreateVertexShaderDecl(HANDLE Device, D3DDDIARG_CREATEVERTEXSHADERDECL *A, CONST D3DDDIVERTEXELEMENT *E)
{
    UM_DECL *d = UmZero(sizeof(*d) + (SIZE_T)A->NumVertexElements * sizeof(*E));
    UINT i;

    (VOID)Device;
    if (!d)
        return E_OUTOFMEMORY;
    for (i = 0; i < A->NumVertexElements && E[i].Stream != 0xFF; i++) {
        Trace("  element stream %u offset %u type %u usage %u.%u\r\n", E[i].Stream, E[i].Offset, E[i].Type, E[i].Usage, E[i].UsageIndex);
        d->E[d->Count++] = E[i];
    }
    A->ShaderHandle = d;
    return S_OK;
}

static HRESULT APIENTRY DropShader(HANDLE Device, HANDLE Shader)
{
    UM_SHADER *s = Shader, *next;

    UmForget(Device, Shader);
    for (; s; s = next) {
        next = s->Next;
        if (s->Part)
            (VOID)DropShader(Device, s->Part);
        if (s->Rest)
            (VOID)DropShader(Device, s->Rest);
        UmDrop(s);
    }
    return S_OK;
}

static HRESULT APIENTRY DropDecl(HANDLE Device, HANDLE Decl)
{
    UmForget(Device, Decl);
    if (Decl)
        (VOID)DropShader(Device, ((UM_DECL *)Decl)->Direct);
    UmDrop(Decl);
    return S_OK;
}

VOID UmForget(UM_DEVICE *D, const VOID *Thing)
{
    UINT i;

    if (!Thing)
        return;
    for (i = 0; i < 16; i++) {
        if (D->Tex[i] == Thing)
            D->Tex[i] = NULL;
        if (D->Stream[i].Buffer == Thing)
            D->Stream[i].Buffer = NULL;
    }
    if (D->Index == Thing)
        D->Index = NULL;
    if (D->Target == Thing)
        D->Target = NULL;
    if (D->Depth == Thing)
        D->Depth = NULL;
    for (i = 0; i < T550_TARGETS - 1; i++) {
        if (D->Other[i] == Thing)
            D->Other[i] = NULL;
    }
    if (D->Vs == Thing)
        D->Vs = NULL;
    if (D->Ps == Thing)
        D->Ps = NULL;
    if (D->Decl == Thing)
        D->Decl = NULL;
}

/* ---- state ---- */

static HRESULT APIENTRY SetRenderState(HANDLE Device, CONST D3DDDIARG_RENDERSTATE *A)
{
    if ((UINT)A->State < 256)
        ((UM_DEVICE *)Device)->Rs[A->State] = A->Value;
    return S_OK;
}

static HRESULT APIENTRY SetTextureStageState(HANDLE Device, CONST D3DDDIARG_TEXTURESTAGESTATE *A)
{
    if (A->Stage < 16 && (UINT)A->State < 36)
        ((UM_DEVICE *)Device)->Tss[A->Stage][A->State] = A->Value;
    return S_OK;
}

static HRESULT APIENTRY SetTexture(HANDLE Device, UINT Stage, HANDLE Texture)
{
    if (Stage < 16)
        ((UM_DEVICE *)Device)->Tex[Stage] = Texture;
    return S_OK;
}

static HRESULT APIENTRY SetPixelShader(HANDLE Device, HANDLE Shader)
{
    ((UM_DEVICE *)Device)->Ps = Shader;
    return S_OK;
}

static HRESULT APIENTRY SetVertexShaderFunc(HANDLE Device, HANDLE Shader)
{
    ((UM_DEVICE *)Device)->Vs = Shader;
    return S_OK;
}

static HRESULT APIENTRY SetVertexShaderDecl(HANDLE Device, HANDLE Decl)
{
    ((UM_DEVICE *)Device)->Decl = Decl;
    return S_OK;
}

static HRESULT Consts(FLOAT (*To)[4], UINT First, UINT Count, CONST VOID *From)
{
    if (First >= 256 || Count > 256 - First)
        return E_INVALIDARG;
    CopyMemory(To[First], From, (SIZE_T)Count * 16);
    return S_OK;
}

static HRESULT APIENTRY SetVertexShaderConst(HANDLE Device, CONST D3DDDIARG_SETVERTEXSHADERCONST *A, CONST VOID *Data)
{
    UM_DEVICE *d = Device;

    d->VcSerial++;
    return Consts(d->Vc, A->Register, A->Count, Data);
}

static HRESULT APIENTRY SetPixelShaderConst(HANDLE Device, CONST D3DDDIARG_SETPIXELSHADERCONST *A, CONST FLOAT *Data)
{
    UM_DEVICE *d = Device;

    d->PcSerial++;
    return Consts(d->Pc, A->Register, A->Count, Data);
}

static HRESULT Bools(BOOL *To, UINT First, UINT Count, CONST BOOL *From)
{
    if (First >= 16 || Count > 16 - First)
        return E_INVALIDARG;
    CopyMemory(To + First, From, Count * sizeof(BOOL));
    return S_OK;
}

static HRESULT APIENTRY SetVertexShaderConstB(HANDLE Device, CONST D3DDDIARG_SETVERTEXSHADERCONSTB *A, CONST BOOL *Data)
{
    UM_DEVICE *d = Device;

    d->VcSerial++;
    return Bools(d->Vb, A->Register, A->Count, Data);
}

static HRESULT APIENTRY SetPixelShaderConstB(HANDLE Device, CONST D3DDDIARG_SETPIXELSHADERCONSTB *A, CONST BOOL *Data)
{
    UM_DEVICE *d = Device;

    d->PcSerial++;
    return Bools(d->Pb, A->Register, A->Count, Data);
}

static HRESULT Whole(INT (*To)[4], UINT First, UINT Count, CONST INT *From)
{
    if (First >= 16 || Count > 16 - First)
        return E_INVALIDARG;
    CopyMemory(To[First], From, (SIZE_T)Count * 16);
    return S_OK;
}

static HRESULT APIENTRY SetVertexShaderConstI(HANDLE Device, CONST D3DDDIARG_SETVERTEXSHADERCONSTI *A, CONST INT *Data)
{
    return Whole(((UM_DEVICE *)Device)->Vi, A->Register, A->Count, Data);
}

static HRESULT APIENTRY SetPixelShaderConstI(HANDLE Device, CONST D3DDDIARG_SETPIXELSHADERCONSTI *A, CONST INT *Data)
{
    return Whole(((UM_DEVICE *)Device)->Pi, A->Register, A->Count, Data);
}

static HRESULT APIENTRY SetStreamSourceFreq(HANDLE Device, CONST D3DDDIARG_SETSTREAMSOURCEFREQ *A)
{
    if (A->Stream < 16)
        ((UM_DEVICE *)Device)->Freq[A->Stream] = A->Divider;
    return S_OK;
}

static HRESULT APIENTRY SetStreamSource(HANDLE Device, CONST D3DDDIARG_SETSTREAMSOURCE *A)
{
    if (A->Stream < 16) {
        UM_STREAM *s = &((UM_DEVICE *)Device)->Stream[A->Stream];

        s->Buffer = A->hVertexBuffer;
        s->User = NULL;
        s->Offset = A->Offset;
        s->Stride = A->Stride;
    }
    return S_OK;
}

static HRESULT APIENTRY SetStreamSourceUm(HANDLE Device, CONST D3DDDIARG_SETSTREAMSOURCEUM *A, CONST VOID *Data)
{
    if (A->Stream < 16) {
        UM_STREAM *s = &((UM_DEVICE *)Device)->Stream[A->Stream];

        s->Buffer = NULL;
        s->User = Data;
        s->Offset = 0;
        s->Stride = A->Stride;
    }
    return S_OK;
}

static HRESULT APIENTRY SetIndices(HANDLE Device, CONST D3DDDIARG_SETINDICES *A)
{
    UM_DEVICE *d = Device;

    d->Index = A->hIndexBuffer;
    d->IndexUser = NULL;
    d->IndexBytes = A->Stride;
    return S_OK;
}

static HRESULT APIENTRY SetIndicesUm(HANDLE Device, UINT Bytes, CONST VOID *Data)
{
    UM_DEVICE *d = Device;

    d->Index = NULL;
    d->IndexUser = Data;
    d->IndexBytes = Bytes;
    return S_OK;
}

static HRESULT APIENTRY SetDepthStencil(HANDLE Device, CONST D3DDDIARG_SETDEPTHSTENCIL *A)
{
    ((UM_DEVICE *)Device)->Depth = A->hZBuffer;
    return S_OK;
}

static HRESULT APIENTRY SetZRange(HANDLE Device, CONST D3DDDIARG_ZRANGE *A)
{
    ((UM_DEVICE *)Device)->MinZ = A->MinZ;
    ((UM_DEVICE *)Device)->MaxZ = A->MaxZ;
    return S_OK;
}

/* the projection's nearest and farthest distance; 1 and 1 = a parallel one */
static HRESULT APIENTRY UpdateWInfo(HANDLE Device, CONST D3DDDIARG_WINFO *A)
{
    ((UM_DEVICE *)Device)->Wide = A->WNear != 1.0f || A->WFar != 1.0f;
    return S_OK;
}

static HRESULT APIENTRY SetClipPlane(HANDLE Device, CONST D3DDDIARG_SETCLIPPLANE *A)
{
    if (A->Index < T550_PLANES)
        CopyMemory(((UM_DEVICE *)Device)->Plane[A->Index], A->Plane, sizeof(A->Plane));
    return S_OK;
}

static HRESULT APIENTRY SetScissorRect(HANDLE Device, CONST RECT *A)
{
    ((UM_DEVICE *)Device)->Scissor = *A;
    return S_OK;
}

/* ---- from Direct3D's states to the chip's words ---- */

static UINT Factor(UINT B, BOOL NoAlpha)        /* D3DBLEND; NoAlpha: the target has none, it counts as 1 */
{
    static const UCHAR f[16] = {FACTOR_ONE, FACTOR_ZERO, FACTOR_ONE, FACTOR_SRC_COLOR, FACTOR_ONE_MINUS_SRC_COLOR, FACTOR_SRC_ALPHA, FACTOR_ONE_MINUS_SRC_ALPHA,
        FACTOR_DST_ALPHA, FACTOR_ONE_MINUS_DST_ALPHA, FACTOR_DST_COLOR, FACTOR_ONE_MINUS_DST_COLOR, FACTOR_SRC_ALPHA_SATURATE, FACTOR_SRC_ALPHA,
        FACTOR_ONE_MINUS_SRC_ALPHA, FACTOR_CONSTANT_COLOR, FACTOR_ONE_MINUS_CONSTANT_COLOR};
    const UINT r = f[B < 16 ? B : 0];

    if (NoAlpha && r == FACTOR_DST_ALPHA)
        return FACTOR_ONE;
    if (NoAlpha && r == FACTOR_ONE_MINUS_DST_ALPHA)
        return FACTOR_ZERO;
    return r;
}

/* the chip handles the only number of an A8 picture as "red" */
static UINT AlphaAsRed(UINT F)
{
    return F == FACTOR_SRC_ALPHA ? FACTOR_SRC_COLOR : F == FACTOR_ONE_MINUS_SRC_ALPHA ? FACTOR_ONE_MINUS_SRC_COLOR : F == FACTOR_DST_ALPHA ? FACTOR_DST_COLOR :
           F == FACTOR_ONE_MINUS_DST_ALPHA ? FACTOR_ONE_MINUS_DST_COLOR : F == FACTOR_SRC_ALPHA_SATURATE ? FACTOR_ONE : F;
}

static UINT Opcode(UINT O)              /* D3DBLENDOP */
{
    static const UCHAR f[6] = {BLEND_DST_PLUS_SRC, BLEND_DST_PLUS_SRC, BLEND_SRC_MINUS_DST, BLEND_DST_MINUS_SRC, BLEND_MIN_DST_SRC, BLEND_MAX_DST_SRC};

    return f[O < 6 ? O : 0];
}

static VOID SetBlend(T550_CMD_DRAW_DATA *D, const UINT *Rs)
{
    const UINT fmt = D->Format, c = Rs[D3DDDIRS_BLENDFACTOR], mask = Rs[D3DDDIRS_COLORWRITEENABLE] & 15;
    const BOOL none = fmt == D3DDDIFMT_X8R8G8B8 || fmt == D3DDDIFMT_X8B8G8R8 || fmt == D3DDDIFMT_R5G6B5 || fmt == D3DDDIFMT_L8 || fmt == D3DDDIFMT_G16R16 || fmt == D3DDDIFMT_G16R16F ||
                      fmt == D3DDDIFMT_R32F || fmt == D3DDDIFMT_G32R32F;
    UINT sc = Factor(Rs[D3DDDIRS_SRCBLEND], none), dc = Factor(Rs[D3DDDIRS_DESTBLEND], none), oc = Opcode(Rs[D3DDDIRS_BLENDOP]), sa = sc, da = dc, oa = oc, i;

    if (Rs[D3DDDIRS_SEPARATEALPHABLENDENABLE]) {
        sa = Factor(Rs[D3DDDIRS_SRCBLENDALPHA], none);
        da = Factor(Rs[D3DDDIRS_DESTBLENDALPHA], none);
        oa = Opcode(Rs[D3DDDIRS_BLENDOPALPHA]);
    }
    for (i = 0; i < 4; i++) {
        const UINT v = i == 3 || fmt == D3DDDIFMT_A8 ? c >> 24 : c >> (16 - 8 * i) & 255;

        D->BlendColor[i] = v | AsHalf((float)v / 255.0f) << 16;
    }
    if (fmt == D3DDDIFMT_A8) {
        sc = AlphaAsRed(sa);
        dc = AlphaAsRed(da);
        oc = oa;
        D->Blend = A3_RB_MRT0_CONTROL_COMPONENT_ENABLE(mask & 8 ? 15 : 0);
    } else {
        D->Blend = A3_RB_MRT0_CONTROL_COMPONENT_ENABLE(mask);
        if (fmt == D3DDDIFMT_R5G6B5 && (mask & 7) != 7)
            D->Blend |= A3_RB_MRT0_CONTROL_READ_DEST_ENABLE;
    }
    D->BlendControl = A3_RB_MRT0_BLEND_CONTROL_RGB_SRC_FACTOR(FACTOR_ONE) | A3_RB_MRT0_BLEND_CONTROL_ALPHA_SRC_FACTOR(FACTOR_ONE);
    if (Rs[D3DDDIRS_ALPHABLENDENABLE]) {
        D->Blend |= A3_RB_MRT0_CONTROL_READ_DEST_ENABLE | A3_RB_MRT0_CONTROL_BLEND | (none ? 0 : A3_RB_MRT0_CONTROL_BLEND2);
        D->BlendControl = A3_RB_MRT0_BLEND_CONTROL_RGB_SRC_FACTOR(sc) | A3_RB_MRT0_BLEND_CONTROL_RGB_BLEND_OPCODE(oc) | A3_RB_MRT0_BLEND_CONTROL_RGB_DEST_FACTOR(dc) |
                          A3_RB_MRT0_BLEND_CONTROL_ALPHA_SRC_FACTOR(sa) | A3_RB_MRT0_BLEND_CONTROL_ALPHA_BLEND_OPCODE(oa) | A3_RB_MRT0_BLEND_CONTROL_ALPHA_DEST_FACTOR(da);
    }
}

static VOID SetSampler(T550_TEXTURE *T, const UINT *S, UINT Levels)
{
    static const UCHAR wrap[6] = {A3XX_TEX_REPEAT, A3XX_TEX_REPEAT, A3XX_TEX_MIRROR_REPEAT, A3XX_TEX_CLAMP_TO_EDGE, A3XX_TEX_CLAMP_TO_BORDER, A3XX_TEX_MIRROR_CLAMP};
    static const UCHAR filter[4] = {A3XX_TEX_NEAREST, A3XX_TEX_NEAREST, A3XX_TEX_LINEAR, A3XX_TEX_ANISO};
#define WRAP(n) wrap[S[n] < 6 ? S[n] : 0]
#define FILTER(n) filter[S[n] < 4 ? S[n] : 2]
    float bias = AsFloat(S[D3DDDITSS_MIPMAPLODBIAS]) * 64.0f;
    UINT aniso = 0, n = S[D3DDDITSS_MAXANISOTROPY];

    if (FILTER(D3DDDITSS_MINFILTER) == A3XX_TEX_ANISO || FILTER(D3DDDITSS_MAGFILTER) == A3XX_TEX_ANISO) {
        while (n >= 2 && aniso < 4) {
            n /= 2;
            aniso++;
        }
    }
    T->Samp0 = A3_TEX_SAMP0_XY_MAG(FILTER(D3DDDITSS_MAGFILTER)) | A3_TEX_SAMP0_XY_MIN(FILTER(D3DDDITSS_MINFILTER)) | A3_TEX_SAMP0_WRAP_S(WRAP(D3DDDITSS_ADDRESSU)) |
               A3_TEX_SAMP0_WRAP_T(WRAP(D3DDDITSS_ADDRESSV)) | A3_TEX_SAMP0_WRAP_R(WRAP(D3DDDITSS_ADDRESSW)) | A3_TEX_SAMP0_ANISO(aniso) |
               (S[D3DDDITSS_MIPFILTER] >= 2 ? A3_TEX_SAMP0_MIPFILTER_LINEAR : 0);
    if (!(bias > -1000.0f && bias < 1000.0f))
        bias = 0;
    T->Border = S[D3DDDITSS_BORDERCOLOR];
    /* without levels the chip still needs a little room, to know "smaller" from "larger" */
    T->Samp1 = A3_TEX_SAMP1_LOD_BIAS((INT)bias) | A3_TEX_SAMP1_MAX_LOD(S[D3DDDITSS_MIPFILTER] != 0 && Levels > 1 ? (Levels - 1) * 64 : 8);
#undef WRAP
#undef FILTER
}

/* texture R from level First on, for unit Unit */
static BOOL AddTexture(PLAN *P, UINT Unit, UM_RESOURCE *R, UINT First, UINT Levels, BOOL Cube, BOOL Srgb, const UINT *Sampler)
{
    T550_TEXTURE *t = &P->T[P->D.Textures];
    UINT i;

    if (P->D.Textures >= T550_TEXTURES || !R->Alloc)
        return FALSE;
    for (i = 0; i < min(Levels, T550_LEVELS); i++) {
        if (R->Surf[First + i].Offset & (T550_TEXTURE_UNIT - 1))
            return FALSE;               /* a small side of a cube with an odd size: the chip cannot begin there */
    }
    P->Tex[P->D.Textures++] = R;
    ZeroMemory(t, sizeof(*t));
    t->Unit = Unit;
    t->Format = R->Format;
    t->Width = R->Surf[First].Width;
    t->Height = R->Surf[First].Height;
    t->Pitch = R->Surf[First].Pitch;
    t->Levels = min(Levels, T550_LEVELS);
    t->Cube = Cube;
    t->Srgb = Srgb;
    for (i = 0; i < t->Levels; i++)
        t->Offset[i] = R->Surf[First + i].Offset;
    if (Sampler)
        SetSampler(t, Sampler, t->Levels);
    return TRUE;
}

/* formats that the chip can write (draw.c in t550disp) */
static BOOL Renderable(UINT F)
{
    return F == D3DDDIFMT_A8R8G8B8 || F == D3DDDIFMT_X8R8G8B8 || F == D3DDDIFMT_A8B8G8R8 || F == D3DDDIFMT_X8B8G8R8 || F == D3DDDIFMT_R5G6B5 || F == D3DDDIFMT_A8 ||
           F == D3DDDIFMT_L8 || F == D3DDDIFMT_A8L8 || F == D3DDDIFMT_G16R16 || F == D3DDDIFMT_G16R16F || F == D3DDDIFMT_A16B16G16R16F ||
           F == D3DDDIFMT_A16B16G16R16 || F == D3DDDIFMT_R32F || F == D3DDDIFMT_G32R32F || F == D3DDDIFMT_A32B32G32R32F;
}

static BOOL SetTarget(PLAN *P, UM_RESOURCE *T, UINT Sub)
{
    if (!T || !T->Alloc || Sub >= T->Count || T->Surf[Sub].Depth > 1 || !Renderable(T->Format))
        return FALSE;
    P->Target = T;
    P->D.Format = T->Format;
    P->D.Offset = T->Surf[Sub].Offset;
    P->D.Pitch = T->Surf[Sub].Pitch;
    P->D.Width = T->Surf[Sub].Width;
    P->D.Height = T->Surf[Sub].Height;
    return TRUE;
}

/* ---- depth and stencil ---- */

static UINT Compare(UINT F)             /* D3DCMPFUNC */
{
    return F >= 1 && F <= 8 ? F - 1 : FUNC_ALWAYS;
}

static UINT StencilOp(UINT O)           /* D3DSTENCILOP: the same order as in the chip */
{
    return O >= 1 && O <= 8 ? O - 1 : A3_STENCIL_KEEP;
}

/* names the depth buffer in the job. Also when the job does not use it: then the kernel part can keep the jobs of a picture together */
static BOOL UseDepth(PLAN *P, UM_RESOURCE *Z)
{
    if (!Z || !Z->Alloc || T550_DEPTH_BYTES(Z->Format) == 0 || Z->Surf[0].Width < P->D.Width || Z->Surf[0].Height < P->D.Height)
        return FALSE;
    P->Depth = Z;
    P->D.ZFormat = Z->Format;
    P->D.ZOffset = Z->Surf[0].Offset;
    P->D.ZPitch = Z->Surf[0].Pitch;
    return TRUE;
}

static VOID SetDepth(PLAN *P, UM_RESOURCE *Z, const UINT *Rs)
{
    T550_CMD_DRAW_DATA *d = &P->D;

    if (!UseDepth(P, Z))
        return;
    if (Rs[D3DDDIRS_ZENABLE]) {
        float slope = AsFloat(Rs[D3DDDIRS_SLOPESCALEDEPTHBIAS]), bias = AsFloat(Rs[D3DDDIRS_DEPTHBIAS]);

        d->DepthControl = A3_RB_DEPTH_CONTROL_Z_TEST_ENABLE | A3_RB_DEPTH_CONTROL_Z_READ_ENABLE | A3_RB_DEPTH_CONTROL_ZFUNC(Compare(Rs[D3DDDIRS_ZFUNC])) |
                          (Rs[D3DDDIRS_ZWRITEENABLE] ? A3_RB_DEPTH_CONTROL_Z_WRITE_ENABLE : 0);
        if (d->Prim >= D3DPT_TRIANGLELIST) {
            if (bias > -1.0f && bias < 1.0f)    /* the chip's own constant would only reach 256 steps: the view has room for all */
                d->View[4] = AsWord(AsFloat(d->View[4]) + bias);
            if (slope != 0.0f && slope > -8.0f && slope < 8.0f) {
                d->SuMode |= A3_GRAS_SU_MODE_CONTROL_POLY_OFFSET;
                d->PolyOffset[0] = (UINT)(INT)(slope * 1048576.0f) & A3_GRAS_SU_POLY_OFFSET_SCALE_VAL_MASK;
            }
        }
    }
    if (Rs[D3DDDIRS_STENCILENABLE] && Z->Format == D3DDDIFMT_D24S8) {
        d->StencilControl = A3_RB_STENCIL_CONTROL_STENCIL_ENABLE | A3_RB_STENCIL_CONTROL_STENCIL_READ | A3_RB_STENCIL_CONTROL_FUNC(Compare(Rs[D3DDDIRS_STENCILFUNC])) |
                            A3_RB_STENCIL_CONTROL_FAIL(StencilOp(Rs[D3DDDIRS_STENCILFAIL])) | A3_RB_STENCIL_CONTROL_ZPASS(StencilOp(Rs[D3DDDIRS_STENCILPASS])) |
                            A3_RB_STENCIL_CONTROL_ZFAIL(StencilOp(Rs[D3DDDIRS_STENCILZFAIL]));
        if (Rs[D3DDDIRS_TWOSIDEDSTENCILMODE])       /* the other side of the triangles: corners against the clock */
            d->StencilControl |= A3_RB_STENCIL_CONTROL_STENCIL_ENABLE_BF | A3_RB_STENCIL_CONTROL_FUNC_BF(Compare(Rs[D3DDDIRS_CCW_STENCILFUNC])) |
                                 A3_RB_STENCIL_CONTROL_FAIL_BF(StencilOp(Rs[D3DDDIRS_CCW_STENCILFAIL])) | A3_RB_STENCIL_CONTROL_ZPASS_BF(StencilOp(Rs[D3DDDIRS_CCW_STENCILPASS])) |
                                 A3_RB_STENCIL_CONTROL_ZFAIL_BF(StencilOp(Rs[D3DDDIRS_CCW_STENCILZFAIL]));
        d->StencilMask[0] = d->StencilMask[1] = A3_RB_STENCILREFMASK_STENCILREF(Rs[D3DDDIRS_STENCILREF]) | A3_RB_STENCILREFMASK_STENCILMASK(Rs[D3DDDIRS_STENCILMASK]) |
                                                A3_RB_STENCILREFMASK_STENCILWRITEMASK(Rs[D3DDDIRS_STENCILWRITEMASK]);
    }
}

/* only a depth buffer, no picture (shadows): it takes the target's place */
static BOOL DepthOnly(PLAN *P, UM_RESOURCE *Z)
{
    const UINT bytes = Z ? T550_DEPTH_BYTES(Z->Format) : 0;

    if (bytes == 0 || !Z->Alloc)
        return FALSE;
    P->Target = Z;
    P->NoColor = TRUE;
    P->D.Format = bytes == 4 ? D3DDDIFMT_A8B8G8R8 : D3DDDIFMT_A8L8;
    P->D.Offset = Z->Surf[0].Offset;
    P->D.Pitch = Z->Surf[0].Pitch;
    P->D.Width = Z->Surf[0].Width;
    P->D.Height = Z->Surf[0].Height;
    return TRUE;
}

static VOID SetColorOff(T550_CMD_DRAW_DATA *D)
{
    D->Blend = 0;
    D->BlendControl = A3_RB_MRT0_BLEND_CONTROL_RGB_SRC_FACTOR(FACTOR_ONE) | A3_RB_MRT0_BLEND_CONTROL_ALPHA_SRC_FACTOR(FACTOR_ONE);
}

/* which values go from the corners to the pixels: in the order in which the pixel program numbers them */
static VOID SetLinks(PLAN *P, BOOL Flat, BOOL Sprite)
{
    UINT at = 0, i, k, use;

    for (;;) {
        for (i = 0; i < SH_LINKS && P->Ps->Link[i] != at; i++) {
        }
        if (i == SH_LINKS || P->D.Links >= T550_LINKS)
            break;
        for (k = 0; k < SH_LINKS && (P->Vs->Link[k] == SH_NONE || P->Vs->Key[k] != P->Ps->Key[i]); k++) {
        }
        use = P->Ps->Key[i] >> 4;
        P->D.Link[P->D.Links].Reg = k < SH_LINKS ? P->Vs->Link[k] : T550_NO_REG;
        P->D.Link[P->D.Links].Mask = P->Ps->LinkMask[i];
        P->D.Link[P->D.Links].Flat = Sprite && use == D3DDECLUSAGE_TEXCOORD ? T550_LINK_SPRITE : Flat && use == D3DDECLUSAGE_COLOR ? T550_LINK_FLAT : 0;
        P->D.Links++;
        for (k = 0; k < 4; k++)
            at += P->Ps->LinkMask[i] >> k & 1;
    }
    P->D.Position = P->Vs->Position;
    P->D.Color = P->Ps->Color[0];
}

static BOOL Cut(T550_BOX *B, LONG L, LONG T, LONG R, LONG M)
{
    B->Left = max(B->Left, L);
    B->Top = max(B->Top, T);
    B->Right = min(B->Right, R);
    B->Bottom = min(B->Bottom, M);
    return B->Left < B->Right && B->Top < B->Bottom;
}

/* the pictures after the first one: those that are set and that the pixel program has a colour for */
static BOOL SetOthers(UM_DEVICE *D, PLAN *P)
{
    static const UINT mask[T550_TARGETS - 1] = {D3DDDIRS_COLORWRITEENABLE1, D3DDDIRS_COLORWRITEENABLE2, D3DDDIRS_COLORWRITEENABLE3};
    UINT i;

    for (i = 0; i < T550_TARGETS - 1 && !P->NoColor; i++) {
        const UM_RESOURCE *t = D->Other[i];
        const UINT s = D->OtherSub[i], m = D->Rs[mask[i]] & 15;
        T550_TARGET *o = &P->Other[P->D.More];

        if (!t || P->Ps->Color[i + 1] == SH_NONE)
            continue;
        if (!t->Alloc || s >= t->Count || t->Surf[s].Depth > 1 || !Renderable(t->Format) || t->Surf[s].Width != P->D.Width || t->Surf[s].Height != P->D.Height)
            return FALSE;
        o->Format = t->Format;
        o->Offset = t->Surf[s].Offset;
        o->Pitch = t->Surf[s].Pitch;
        o->Reg = P->Ps->Color[i + 1];
        o->Blend = (P->D.Blend & ~A3_RB_MRT0_CONTROL_COMPONENT_ENABLE_MASK) | A3_RB_MRT0_CONTROL_COMPONENT_ENABLE(t->Format == D3DDDIFMT_A8 ? (m & 8 ? 15 : 0) : m);
        P->OtherRes[P->D.More++] = D->Other[i];
    }
    return TRUE;
}

/*
 * Corners that lie on the screen already (POSITIONT: x, y in pixels, depth, 1/w): Direct3D has no program for them, so
 * here is one that only passes the values on. Route: which coordinates each texture stage gets, 3 bits for each; pixel
 * programs that Windows makes from texture stages (they begin with a comment "TEXT$FF") read t# by stage.
 */
static UM_SHADER *Direct(const UM_DEVICE *D)
{
#define VT(t, n)   (0x80000000u | (UINT)(t) << 28 | (n))
#define VD(t, n, m) (VT(t, n) | (UINT)(m) << 16)
#define VS_(t, n, s) (VT(t, n) | (UINT)(s) << 16)
    UM_DECL *const d = D->Decl;
    const UINT *t = D->Ps ? D->Ps->Tokens : NULL;
    const BOOL stages = t && D->Ps->Bytes > 16 && t[1] == 0x0002FFFE && t[2] == 0x54584554 && t[3] == 0x00464624;
    UINT route = 0, i, n = 0, v = 0, c[160], color[2] = {0, 0}, coord[8] = {0}, fog = 0, size = 0;
    UM_SHADER *s;

    for (i = 0; i < 8; i++)
        route |= (stages ? min(D->Tss[i][D3DDDITSS_TEXCOORDINDEX] & 0xFFFF, 7u) : i) << 3 * i;
    for (s = d->Direct; s && s->Route != route; s = s->Next) {
    }
    if (s)
        return s;
    c[n++] = 0xFFFE0200;
    for (i = 0; i < d->Count && v < 16; i++) {
        const UINT use = d->E[i].Usage, k = d->E[i].UsageIndex;

        if (use == D3DDECLUSAGE_POSITIONT && k == 0)
            ;                           /* always v0 */
        else if (use == D3DDECLUSAGE_COLOR && k < 2 && !color[k])
            color[k] = ++v;
        else if (use == D3DDECLUSAGE_TEXCOORD && k < 8 && !coord[k])
            coord[k] = ++v;
        else if (use == D3DDECLUSAGE_FOG && k == 0 && !fog)
            fog = ++v;
        else if (use == D3DDECLUSAGE_PSIZE && k == 0 && !size)
            size = ++v;
        else
            continue;
        c[n++] = 0x0200001F;            /* dcl */
        c[n++] = 0x80000000u | k << 16 | use;
        c[n++] = VD(1, use == D3DDECLUSAGE_POSITIONT ? 0 : v, 15);
    }
#define INS3(op, d_, a, b) (c[n++] = 0x03000000u | (op), c[n++] = (d_), c[n++] = (a), c[n++] = (b))
#define INS2(op, d_, a)    (c[n++] = 0x02000000u | (op), c[n++] = (d_), c[n++] = (a))
    INS3(5, VD(0, 1, 1), VS_(1, 0, 0xFF), VS_(1, 0, 0xFF));                     /* mul r1.x, v0.w, v0.w */
    INS3(13, VD(0, 1, 1), VS_(2, 1, 0x00), VS_(0, 1, 0x00));                    /* sge r1.x, 0, r1.x: 1/w = 0 counts as 1 */
    INS3(2, VD(0, 1, 1), VS_(0, 1, 0x00), VS_(1, 0, 0xFF));                     /* add r1.x, r1.x, v0.w */
    INS2(6, VD(0, 0, 8), VS_(0, 1, 0x00));                                      /* rcp r0.w, r1.x */
    c[n++] = 0x04000004;                                                        /* mad r0.xy, v0, c0.xyxx, c0.zwxx */
    c[n++] = VD(0, 0, 3);
    c[n++] = VS_(1, 0, 0xE4);
    c[n++] = VS_(2, 0, 0x04);
    c[n++] = VS_(2, 0, 0x0E);
    INS2(1, VD(0, 0, 4), VS_(1, 0, 0xE4));                                      /* mov r0.z, v0 */
    INS3(5, VD(0, 0, 7), VS_(0, 0, 0xE4), VS_(0, 0, 0xFF));                     /* mul r0.xyz, r0, r0.w */
    INS2(1, VD(4, 0, 15), VS_(0, 0, 0xE4));                                     /* mov oPos, r0 */
    INS2(1, VD(5, 0, 15), color[0] ? VS_(1, color[0], 0xE4) : VS_(2, 1, 0x55)); /* oD0: without a colour white */
    INS2(1, VD(5, 1, 15), color[1] ? VS_(1, color[1], 0xE4) : VS_(2, 1, 0x00)); /* oD1: ... and black */
    INS2(1, VD(4, 1, 15), fog ? VS_(1, fog, 0x00) : color[1] ? VS_(1, color[1], 0xFF) : VS_(2, 1, 0x55));       /* oFog */
    if (size)
        INS2(1, VD(4, 2, 15), VS_(1, size, 0x00));
    for (i = 0; i < 8; i++) {
        const UINT k = coord[route >> 3 * i & 7];

        if (k)
            INS2(1, VD(6, i, 15), VS_(1, k, 0xE4));
    }
    c[n++] = 0x0000FFFF;
#undef INS2
#undef INS3
#undef VS_
#undef VD
#undef VT
    s = Translate(c, n * 4, FALSE, NULL);
    if (s) {
        s->Route = route;
        s->Next = d->Direct;
        d->Direct = s;
    }
    return s;
}

/* the constants of those programs: from pixels to the chip's -1..1 over the whole view of the job; 0 and 1 */
static VOID DirectConsts(UM_DEVICE *D, const UINT *View)
{
    const float c[2][4] = {{1.0f / AsFloat(View[1]), 1.0f / AsFloat(View[3]), -AsFloat(View[0]) / AsFloat(View[1]), -AsFloat(View[2]) / AsFloat(View[3])}, {0, 1.0f, 0, 0}};
    UINT i;

    for (i = 0; i < 8 && ((const UINT *)c)[i] == ((const UINT *)D->Dc)[i]; i++) {
    }
    if (i < 8) {
        CopyMemory(D->Dc, c, sizeof(c));
        D->DcSerial++;
    }
}

/* are the corners of this declaration on the screen already? */
static BOOL OnScreen(const UM_DECL *D)
{
    UINT i;

    for (i = 0; D && i < D->Count; i++) {
        if (D->E[i].Usage == D3DDECLUSAGE_POSITIONT)
            return TRUE;
    }
    return FALSE;
}

/* the size of a point in 1/16 pixel; not larger than the capabilities say */
static UINT Sixteenth(UINT V)
{
    const float f = AsFloat(V);

    return f >= 1.0f ? (UINT)(min(f, 64.0f) * 16.0f) : 16;
}

/* everything but the corners; FALSE = nothing to draw */
static BOOL PlanState(UM_DEVICE *D, PLAN *P, UINT Prim)
{
    const UINT *rs = D->Rs;
    T550_CMD_DRAW_DATA *d = &P->D;
    const BOOL direct = !D->Vs && OnScreen(D->Decl);
    UINT i, k;

    d->Prim = Prim;
    P->Vs = direct ? Direct(D) : D->Vs ? Fitting(D, NULL, D->Vs) : NULL;
    P->Ps = P->Vs && D->Ps && !P->Vs->Error ? Fitting(D, P->Vs, D->Ps) : D->Ps;
    P->Vc = direct ? (const FLOAT (*)[4])D->Dc : (const FLOAT (*)[4])D->Vc;
    P->Direct = direct;
    P->Pc = (const FLOAT (*)[4])D->Pc;
    P->Vb = D->Vb;
    P->Pb = D->Pb;
    if (!P->Vs || !P->Ps || !D->Decl || P->Vs->Error || P->Ps->Error || P->Vs->Inputs == 0 || P->Vs->Position == SH_NONE || P->Ps->Color[0] == SH_NONE ||
        !(D->Target ? SetTarget(P, D->Target, D->TargetSub) : DepthOnly(P, D->Depth)))
        return FALSE;
    d->Clip.Right = (int)d->Width;
    d->Clip.Bottom = (int)d->Height;
    if (!Cut(&d->Clip, (LONG)D->View.X, (LONG)D->View.Y, (LONG)(D->View.X + D->View.Width), (LONG)(D->View.Y + D->View.Height)) ||
        (rs[D3DDDIRS_SCISSORTESTENABLE] && !Cut(&d->Clip, D->Scissor.left, D->Scissor.top, D->Scissor.right, D->Scissor.bottom)))
        return FALSE;
    d->Srgb = !P->NoColor && rs[D3DDDIRS_SRGBWRITEENABLE] != 0 && P->Target->Bits == 32 && P->Target->Format <= D3DDDIFMT_X8B8G8R8;
    d->View[0] = AsWord((float)D->View.X + (float)D->View.Width * 0.5f);        /* Direct3D 9: pixel centres at whole numbers, as in the chip */
    d->View[1] = AsWord((float)D->View.Width * 0.5f);
    d->View[2] = AsWord((float)D->View.Y + (float)D->View.Height * 0.5f);
    d->View[3] = AsWord((float)D->View.Height * -0.5f);
    d->View[4] = AsWord(D->MinZ);
    d->View[5] = AsWord(D->MaxZ - D->MinZ);
    if (direct) {                       /* the depth is ready, too */
        d->View[4] = 0;
        d->View[5] = AsWord(1.0f);
        DirectConsts(D, d->View);
    }
    if (rs[D3DDDIRS_ALPHATESTENABLE]) {
        const UINT v = rs[D3DDDIRS_ALPHAREF] & 255, f = rs[D3DDDIRS_ALPHAFUNC];

        d->RenderControl = A3_RB_RENDER_CONTROL_ALPHA_TEST | A3_RB_RENDER_CONTROL_ALPHA_TEST_FUNC(f >= 1 && f <= 8 ? f - 1 : FUNC_ALWAYS);
        d->AlphaRef = A3_RB_ALPHA_REF_UINT(v) | A3_RB_ALPHA_REF_FLOAT(AsHalf((float)v / 255.0f));
    }
    d->SuMode = A3_GRAS_SU_MODE_CONTROL_FRONT_CW | (rs[D3DDDIRS_CULLMODE] == D3DCULL_CW ? A3_GRAS_SU_MODE_CONTROL_CULL_FRONT : rs[D3DDDIRS_CULLMODE] == D3DCULL_CCW ? A3_GRAS_SU_MODE_CONTROL_CULL_BACK : 0);
    d->PointReg = Prim == D3DPT_POINTLIST ? P->Vs->PointSize : T550_NO_REG;
    d->PointSize = d->PointReg == T550_NO_REG ? Sixteenth(rs[D3DDDIRS_POINTSIZE]) : Sixteenth(rs[D3DDDIRS_POINTSIZE_MIN]) | Sixteenth(rs[D3DDDIRS_POINTSIZE_MAX]) << 16;
    if (Prim >= D3DPT_TRIANGLELIST)
        d->Shape = (UCHAR)(rs[D3DDDIRS_FILLMODE] == D3DFILL_WIREFRAME ? T550_SHAPE_LINES : rs[D3DDDIRS_FILLMODE] == D3DFILL_POINT ? T550_SHAPE_POINTS : 0);
    for (i = 0, k = 0; i < T550_PLANES; i++) {
        if (rs[D3DDDIRS_CLIPPLANEENABLE] >> i & 1)
            CopyMemory(P->Plane[k++], D->Plane[i], sizeof(P->Plane[0]));
    }
    d->Shape |= (UCHAR)T550_SHAPE_PLANES(k);
    if (P->Ps->Own)
        OwnConsts(D, P->Ps, d->View);
    SetBlend(d, rs);
    if (P->NoColor)
        SetColorOff(d);
    if (!SetOthers(D, P))
        return FALSE;
    SetLinks(P, rs[D3DDDIRS_SHADEMODE] == D3DSHADE_FLAT, Prim == D3DPT_POINTLIST && rs[D3DDDIRS_POINTSPRITEENABLE] != 0);
    for (i = 0; i < 16; i++) {
        UM_RESOURCE *t = D->Tex[i];
        const BOOL cube = P->Ps->SamplerKind[i] == 3;
        UINT first = D->Tss[i][D3DDDITSS_MAXMIPLEVEL];

        if (!(P->Ps->Samplers >> i & 1))
            continue;
        if (!t || !t->Alloc || (t->Count == 6 * t->Levels) != cube || t->Surf[0].Depth > 1 || P->Ps->SamplerKind[i] == 4 || t->Format == D3DDDIFMT_D16 || t->Format == D3DDDIFMT_D24S8 || t->Format == D3DDDIFMT_D24X8) {
            t = UmEmpty(D, cube);
            first = 0;
        }
        if (!t)
            return FALSE;
        first = min(first, t->Levels - 1);
        if (!AddTexture(P, i, t, first, t->Levels - first, cube, D->Tss[i][D3DDDITSS_SRGBTEXTURE] & 1, D->Tss[i]))
            return FALSE;
    }
    return TRUE;
}

/* ---- into the buffer ---- */

static UCHAR *Item(UM_DEVICE *D, UINT Kind, BOOL Pixel, UINT Bytes, UINT *Number)
{
    T550_CMD_ITEM_DATA *c = UmJob(D, Kind, (UINT)sizeof(*c) + ALIGN8(Bytes));

    c->Bytes = Bytes;
    c->Pixel = Pixel;
    *Number = D->Items++;
    return (UCHAR *)(c + 1);
}

static VOID PutCode(UM_DEVICE *D, UM_SHADER *S)
{
    if (S->Buffer == D->Buffer)
        return;
    CopyMemory(Item(D, T550_CMD_CODE, S->Pixel, S->Words * 8, &S->Item), S->Code, S->Words * 8);
    S->Buffer = D->Buffer;
}

static VOID PutConsts(UM_DEVICE *D, UM_SHADER *S, const FLOAT (*C)[4], const BOOL *B, UINT Serial)
{
    UINT i, k, *w;

    if (S->Consts == 0 || (S->ConstBuffer == D->Buffer && S->ConstSerial == Serial))
        return;
    w = (UINT *)Item(D, T550_CMD_DATA, FALSE, S->Consts * 16, &S->ConstItem);
    for (i = 0; i < S->Consts; i++) {
        const UINT from = S->Const[i].From;
        const UINT *four = from == SH_CONST_NUM ? S->Const[i].Num : (const UINT *)C[from & 255];

        for (k = 0; k < 4; k++)
            *w++ = from != SH_CONST_NUM && from >= SH_CONST_BOOL ? AsWord(B && B[from & 15] ? 1.0f : 0.0f) : four[k];
    }
    S->ConstBuffer = D->Buffer;
    S->ConstSerial = Serial;
}

/* bytes that a job may bring along without corners and indices */
static UINT Fixed(const PLAN *P)
{
    return (UINT)(sizeof(P->D) + P->D.Textures * sizeof(T550_TEXTURE) + P->D.More * sizeof(T550_TARGET) + (P->D.Shape >> 4) * sizeof(P->Plane[0])) + (P->Vs->Words + P->Ps->Words) * 8 + (P->Vs->Consts + P->Ps->Consts) * 16 + 8 * (UINT)sizeof(T550_CMD_ITEM_DATA);
}

/*
 * One job. Streams[i] belongs to input i of the vertex program (P->D.Stream[i] has the type, Offset inside a corner
 * and the register); inputs may share a stream. Order: which corner of the source is corner n of the job (NULL =
 * First + n). Index: 16 bit numbers, or NULL.
 */
static HRESULT Emit(UM_DEVICE *D, PLAN *P, const SOURCE *Streams, UINT First, const UINT *Order, UINT Corners, const USHORT *Index, UINT Count, UINT VcSerial, UINT PcSerial)
{
    const UINT inputs = P->D.Streams;
    UINT bytes = Fixed(P) + (Index ? Count * 2 + 32 : 0), i, k, n, item[T550_STREAMS] = {0};
    T550_CMD_DRAW_DATA *c;

    for (i = 0; i < inputs; i++) {
        for (k = 0; k < i && (Streams[k].Mem != Streams[i].Mem || Streams[k].Stride != Streams[i].Stride); k++) {
        }
        if (k == i)
            bytes += (Streams[i].Mem && Streams[i].Stride ? Streams[i].Stride * Corners : 16) + 48;
    }
    if (!UmRoom(D, bytes, inputs + 6, inputs + 5, P->D.Textures + 2 + P->D.More)) {
        Trace("draw: %u bytes do not fit into a buffer\r\n", bytes);
        return S_OK;
    }
    PutCode(D, P->Vs);
    PutCode(D, P->Ps);
    PutConsts(D, P->Vs, P->Vc, P->Vb, VcSerial);
    PutConsts(D, P->Ps, P->Pc, P->Pb, PcSerial);
    for (i = 0; i < inputs; i++) {
        const SOURCE *s = &Streams[i];
        const UINT stride = s->Mem ? s->Stride : 0;
        UCHAR *to;

        for (k = 0; k < i && (Streams[k].Mem != s->Mem || Streams[k].Stride != s->Stride); k++) {
        }
        if (k < i) {
            item[i] = item[k];
            continue;
        }
        if (stride == 0) {              /* the same for every corner */
            float *f = (float *)Item(D, T550_CMD_DATA, FALSE, 32, &item[i]);

            if (s->Mem)
                CopyMemory(f, s->Mem, (SIZE_T)min(s->Bytes, 32));
            else
                f[3] = 1.0f;
            continue;
        }
        to = Item(D, T550_CMD_DATA, FALSE, stride * Corners + 16, &item[i]);    /* a value of the last corner may be longer than the corner */
        if (!Order) {
            const UINT64 at = (UINT64)First * stride;

            if (at < s->Bytes)          /* beyond the end: zeros */
                CopyMemory(to, s->Mem + at, (SIZE_T)min(s->Bytes - at, (UINT64)stride * Corners));
            continue;
        }
        for (n = 0; n < Corners; n++) {
            const UINT64 at = (UINT64)Order[n] * stride;

            if (at < s->Bytes)
                CopyMemory(to + (SIZE_T)n * stride, s->Mem + at, (SIZE_T)min(s->Bytes - at, stride));
        }
    }
    P->D.IndexItem = T550_NO_ITEM;
    if (Index) {
        UINT number;

        CopyMemory(Item(D, T550_CMD_DATA, FALSE, Count * 2, &number), Index, (SIZE_T)Count * 2);
        P->D.IndexItem = (USHORT)number;
        P->D.IndexBytes = 2;
    }
    P->D.Count = Count;
    P->D.Vertices = Corners;
    P->D.VsCode = (USHORT)P->Vs->Item;
    P->D.PsCode = (USHORT)P->Ps->Item;
    P->D.VsConst = P->Vs->Consts ? (USHORT)P->Vs->ConstItem : (USHORT)T550_NO_ITEM;
    P->D.PsConst = P->Ps->Consts ? (USHORT)P->Ps->ConstItem : (USHORT)T550_NO_ITEM;
    P->D.VsConsts = P->Vs->Consts;
    P->D.PsConsts = P->Ps->Consts;
    P->D.Index = UmListed(D, P->Target, TRUE);
    if (P->Depth)
        P->D.ZIndex = UmListed(D, P->Depth, TRUE);
    for (i = 0; i < P->D.Textures; i++)
        P->T[i].Index = UmListed(D, P->Tex[i], FALSE);
    for (i = 0; i < P->D.More; i++)
        P->Other[i].Index = UmListed(D, P->OtherRes[i], TRUE);
    c = UmJob(D, T550_CMD_DRAW, (UINT)(sizeof(*c) + P->D.Textures * sizeof(T550_TEXTURE) + P->D.More * sizeof(T550_TARGET) + (P->D.Shape >> 4) * sizeof(P->Plane[0])));
    P->D.Head = c->Head;
    *c = P->D;
    for (i = 0; i < inputs; i++) {
        c->Stream[i].Item = (USHORT)item[i];
        c->Stream[i].Stride = (USHORT)(Streams[i].Mem ? Streams[i].Stride : 0);
        if (!Streams[i].Mem)
            c->Stream[i].Offset = 0;
    }
    CopyMemory(c + 1, P->T, P->D.Textures * sizeof(T550_TEXTURE));
    CopyMemory((T550_TEXTURE *)(c + 1) + P->D.Textures, P->Other, P->D.More * sizeof(T550_TARGET));
    CopyMemory((T550_TARGET *)((T550_TEXTURE *)(c + 1) + P->D.Textures) + P->D.More, P->Plane, (P->D.Shape >> 4) * sizeof(P->Plane[0]));
    return S_OK;
}

/* ---- drawing calls ---- */

static UINT CornersOf(UINT Prim, UINT Count)
{
    switch (Prim) {
    case D3DPT_POINTLIST:     return Count;
    case D3DPT_LINELIST:      return Count * 2;
    case D3DPT_LINESTRIP:     return Count + 1;
    case D3DPT_TRIANGLELIST:  return Count * 3;
    case D3DPT_TRIANGLESTRIP:
    case D3DPT_TRIANGLEFAN:   return Count + 2;
    default:                  return 0;
    }
}

/* place k of the corners of primitive n */
static UINT Place(UINT Prim, UINT N, UINT K)
{
    switch (Prim) {
    case D3DPT_LINELIST:      return 2 * N + K;
    case D3DPT_LINESTRIP:     return N + K;
    case D3DPT_TRIANGLELIST:  return 3 * N + K;
    case D3DPT_TRIANGLESTRIP: return N + ((N & 1) != 0 && K != 0 ? 3 - K : K);  /* every second one the other way round */
    case D3DPT_TRIANGLEFAN:   return K == 2 ? 0 : N + 1 + K;                    /* the first corner gives the flat colour */
    default:                  return N;
    }
}

typedef struct _CALL {
    UINT         Prim, Count;           /* primitives */
    INT          Base;                  /* corner that belongs to index 0; without indices: the first one */
    const UCHAR *Index;                 /* NULL = none */
    UINT64       IndexBytesLeft;
    UINT         IndexSize;
} CALL;

static UINT Number(const CALL *C, UINT N)       /* corner at place N */
{
    UINT i = N;

    if (C->Index) {
        if (((UINT64)N + 1) * C->IndexSize > C->IndexBytesLeft)
            i = 0;
        else
            i = C->IndexSize == 4 ? ((const UINT *)C->Index)[N] : ((const USHORT *)C->Index)[N];
    }
    return i + (UINT)C->Base;           /* a wrong number ends up beyond the buffer: zeros */
}

/* ---- where does a drawing end up on the screen? ---- */

static float FromHalf(UINT V)
{
    union { UINT U; float F; } x;
    const UINT e = V >> 10 & 31;

    if (e == 0)
        return 0;                       /* too small to matter here */
    x.U = (V & 0x8000) << 16 | (e == 31 ? 255 : e + 112) << 23 | (V & 0x3FF) << 13;
    return x.F;
}

/* one input of a vertex program as four numbers, like the chip reads it (draw.c, g_Type). FALSE = a kind that is not known here, or beyond the end */
static BOOL Fetch(const UCHAR *P, UINT64 Left, UINT Type, float *Out)
{
    static const UCHAR bytes[17] = {4, 8, 12, 16, 4, 4, 4, 8, 4, 4, 8, 4, 8, 0, 0, 4, 8};
    SHORT  s[4];
    float  f[4];
    UINT   i, n;

    if (Type >= ARRAYSIZE(bytes) || bytes[Type] == 0 || Left < bytes[Type])
        return FALSE;
    Out[0] = Out[1] = Out[2] = 0;
    Out[3] = 1.0f;
    switch (Type) {
    case D3DDECLTYPE_FLOAT1: case D3DDECLTYPE_FLOAT2: case D3DDECLTYPE_FLOAT3: case D3DDECLTYPE_FLOAT4:
        CopyMemory(f, P, bytes[Type]);
        for (i = 0; i <= Type; i++)
            Out[i] = f[i];
        break;
    case D3DDECLTYPE_D3DCOLOR:
        for (i = 0; i < 4; i++)
            Out[i] = (float)P[i == 3 ? 3 : 2 - i] / 255.0f;
        break;
    case D3DDECLTYPE_UBYTE4: case D3DDECLTYPE_UBYTE4N:
        for (i = 0; i < 4; i++)
            Out[i] = (float)P[i] / (Type == D3DDECLTYPE_UBYTE4 ? 1.0f : 255.0f);
        break;
    default:                            /* two or four numbers of 16 bits */
        n = bytes[Type] / 2;
        CopyMemory(s, P, bytes[Type]);
        for (i = 0; i < n; i++)
            Out[i] = Type == D3DDECLTYPE_FLOAT16_2 || Type == D3DDECLTYPE_FLOAT16_4 ? FromHalf((USHORT)s[i]) :
                     Type == D3DDECLTYPE_USHORT2N || Type == D3DDECLTYPE_USHORT4N ? (float)(USHORT)s[i] / 65535.0f :
                     Type == D3DDECLTYPE_SHORT2N || Type == D3DDECLTYPE_SHORT4N ? max((float)s[i] / 32767.0f, -1.0f) : (float)s[i];
        break;
    }
    return TRUE;
}

#define PLACE_CORNERS   64              /* larger drawings are not worth the processor's time */

typedef struct _CORNER { float X, Y; BOOL Inside; } CORNER;     /* pixels, their centres at whole numbers; Inside: not cut off in front or behind */

static BOOL Near(float A, float B)
{
    return A - B < 0.01f && B - A < 0.01f;
}

/* are A, B, C three of the four corners of the rectangle, and which one is missing (bit 0 right, bit 1 below)? 4 = no. Also: does the chip draw this side? */
static UINT HalfRect(const PLAN *P, const CORNER *A, const CORNER *B, const CORNER *C, const float *R)
{
    const CORNER *v[3];
    UINT i, seen = 0;
    const BOOL clockwise = (B->X - A->X) * (C->Y - A->Y) - (C->X - A->X) * (B->Y - A->Y) > 0;

    if (P->D.SuMode & (clockwise ? A3_GRAS_SU_MODE_CONTROL_CULL_FRONT : A3_GRAS_SU_MODE_CONTROL_CULL_BACK))     /* FRONT_CW is always set */
        return 4;
    v[0] = A;
    v[1] = B;
    v[2] = C;
    for (i = 0; i < 3; i++) {
        const BOOL right = Near(v[i]->X, R[2]), below = Near(v[i]->Y, R[3]);

        if (!v[i]->Inside || !(right || Near(v[i]->X, R[0])) || !(below || Near(v[i]->Y, R[1])))
            return 4;
        seen |= 1u << (right + 2 * below);
    }
    for (i = 0; i < 4 && seen != (15u ^ 1u << i); i++) {
    }
    return i;
}

static LONG Floor(float V)              /* |V| below 2^23 */
{
    const LONG n = (LONG)V;

    return (float)n > V ? n - 1 : n;
}

/*
 * The processor works out where the corners of a small drawing end up: Windows often gives the whole screen as the area
 * of a narrow strip, and the chip would look at it in every tile. Clip gets as small as it can be; Solid is what the
 * drawing hides for sure. FALSE = it lies completely outside.
 */
static DECLSPEC_NOINLINE BOOL Tighten(PLAN *P, const SOURCE *S, const CALL *C, UINT Low, UINT Corners, UINT Count)
{
    T550_CMD_DRAW_DATA *d = &P->D;
    float   view[4];
    CORNER  c[PLACE_CORNERS];
    float   in[16][4] = {{0}}, p[4], r[4] = {1e6f, 1e6f, -1e6f, -1e6f};
    const T550_BOX was = d->Clip;
    UINT    n, i;

    if (P->Vs->Place.Count == 0 || Corners > PLACE_CORNERS || d->Prim == D3DPT_POINTLIST)
        return TRUE;
    for (i = 0; i < 4; i++)
        view[i] = AsFloat(d->View[i]);
    for (n = 0; n < Corners; n++) {
        for (i = 0; i < d->Streams; i++) {
            float *to = in[P->Vs->Input[i].Number & 15];
            const UINT64 at = (UINT64)(Low + n) * S[i].Stride + d->Stream[i].Offset;

            if (!S[i].Mem) {
                to[3] = 1.0f;
                continue;
            }
            if (S[i].Bytes < at || !Fetch(S[i].Mem + at, S[i].Bytes - at, d->Stream[i].Type, to))
                return TRUE;
        }
        if (!ShPlace(&P->Vs->Place, P->Vs->Tokens, in, P->Vc, p) || !(p[3] > 1e-4f))
            return TRUE;                /* not known, or behind the eye */
        c[n].X = view[0] + view[1] * p[0] / p[3];
        c[n].Y = view[2] + view[3] * p[1] / p[3];
        c[n].Inside = p[2] == 0 || (p[2] > 1e-5f * p[3] && p[2] < 0.99999f * p[3]) || p[2] == p[3];
        r[0] = min(r[0], c[n].X);
        r[1] = min(r[1], c[n].Y);
        r[2] = max(r[2], c[n].X);
        r[3] = max(r[3], c[n].Y);
    }
    if (!(r[0] >= -1e6f && r[1] >= -1e6f && r[2] <= 1e6f && r[3] <= 1e6f && r[0] <= r[2] && r[1] <= r[3]))
        return TRUE;
    /* one pixel more on every side: the chip rounds a little differently */
    if (!Cut(&d->Clip, Floor(r[0]) - 1, Floor(r[1]) - 1, Floor(r[2]) + 3, Floor(r[3]) + 3)) {
        d->Clip = was;
        return FALSE;
    }
    if ((d->Blend & (A3_RB_MRT0_CONTROL_READ_DEST_ENABLE | A3_RB_MRT0_CONTROL_COMPONENT_ENABLE_MASK)) == A3_RB_MRT0_CONTROL_COMPONENT_ENABLE(15) &&
        !(d->RenderControl & A3_RB_RENDER_CONTROL_ALPHA_TEST) && !P->Ps->Kills && d->DepthControl == 0 && d->StencilControl == 0 && d->More == 0 &&
        ((d->Prim == D3DPT_TRIANGLESTRIP && Count == 4) || (d->Prim == D3DPT_TRIANGLELIST && Count == 6))) {
        static const UCHAR strip[6] = {0, 1, 2, 1, 3, 2};
        const CORNER *v[6];
        UINT a, b;

        for (i = 0; i < 6; i++)
            v[i] = &c[Number(C, Count == 4 ? strip[i] : i) - Low];
        a = HalfRect(P, v[0], v[1], v[2], r);
        b = HalfRect(P, v[3], v[4], v[5], r);
        if (a < 4 && b < 4 && (a ^ b) == 3) {           /* two halves with the missing corners opposite each other */
            d->Solid = d->Clip;
            if (d->Shape != 0 || !Cut(&d->Solid, Floor(r[0] + 0.04f) + 1, Floor(r[1] + 0.04f) + 1, -Floor(0.04f - r[2]), -Floor(0.04f - r[3])))       /* the chip rounds to 1/16 */
                ZeroMemory(&d->Solid, sizeof(d->Solid));
        }
    }
    return TRUE;
}

/* ---- the long pixel programs of Windows' desktop (blur, acrylic): some of their drawings with everything that belongs to them into the report ---- */

static BOOL Peek32(UM_DEVICE *D, UM_RESOURCE *R, UINT Sub, UM_SEE *See, PVOID Context)
{
    return R && R->Bits == 32 && UmPeek(D, R, Sub, See, Context);
}

typedef struct _FOUR {
    const T550_BOX *Box;
    UINT           *Out;
} FOUR;

static VOID SeeFour(PVOID Context, const UCHAR *Bits, const UM_SURFACE *S)      /* one pixel in every quarter of the drawing */
{
    const FOUR *f = Context;
    UINT i;

    for (i = 0; i < 4; i++) {
        const LONG x = f->Box->Left + (f->Box->Right - f->Box->Left) * ((i & 1) != 0 ? 3 : 1) / 4;
        const LONG y = f->Box->Top + (f->Box->Bottom - f->Box->Top) * ((i & 2) != 0 ? 3 : 1) / 4;

        if (x >= 0 && y >= 0 && x < (LONG)S->Width && y < (LONG)S->Height)
            f->Out[i] = *(const UINT *)(Bits + (SIZE_T)y * S->Pitch + (SIZE_T)x * 4);
    }
}

static VOID SeeAll(PVOID Context, const UCHAR *Bits, const UM_SURFACE *S)       /* 64 x 64 pixels all over the picture */
{
    UINT *o = Context, x, y, k, sum[4] = {0, 0, 0, 0}, low = 255, high = 0;

    for (y = 0; y < 64; y++) {
        const UINT *line = (const UINT *)(Bits + (SIZE_T)(y * S->Height / 64) * S->Pitch);

        for (x = 0; x < 64; x++) {
            const UINT p = line[x * S->Width / 64], a = p >> 24;

            for (k = 0; k < 4; k++)
                sum[k] += p >> 8 * k & 255;
            low = min(low, a);
            high = max(high, a);
        }
    }
    o[0] = low;
    o[1] = sum[3] / 4096;
    o[2] = high;
    o[3] = sum[2] / 4096 << 16 | sum[1] / 4096 << 8 | sum[0] / 4096;
}

/* everything before the drawing. NULL = this one is not told */
static DECLSPEC_NOINLINE T550_LONG *LongBefore(UM_DEVICE *D, const PLAN *P, const SOURCE *S, const CALL *C, UINT Corners)
{
    static volatile LONG many;
    static const char desk[] = "dwm.exe";
    const T550_CMD_DRAW_DATA *d = &P->D;
    T550_LONG *l;
    FOUR four;
    UINT i, k, n;

    Trace("long program: %s, %u instructions, %u bytes, drawing %u\r\n", D->Stat.Name, P->Ps->Words, P->Ps->Bytes, P->Ps->Drawn);
    for (i = 0; i < sizeof(desk) && (D->Stat.Name[i] | 32) == (desk[i] | 32); i++) {
    }
#ifndef UM_TRACE
    if (i < sizeof(desk) - 1)
        return NULL;
#endif
    if (!P->Ps->Tokens || InterlockedIncrement(&many) > 6 * T550_LONGS)
        return NULL;
    l = UmZero(sizeof(*l));
    if (!l)
        return NULL;
    l->Magic = T550_LONG_MAGIC;
    l->Words = P->Ps->Bytes / 4;
    l->Chip = P->Ps->Words;
    l->Draw = P->Ps->Drawn;
    CopyMemory(l->Name, D->Stat.Name, sizeof(l->Name));
    l->Target[0] = d->Width;
    l->Target[1] = d->Height;
    l->Target[2] = d->Format;
    l->Target[3] = d->Blend;
    l->Target[4] = (UINT)(d->Clip.Right - d->Clip.Left);
    l->Target[5] = (UINT)(d->Clip.Bottom - d->Clip.Top);
    for (i = 0; i < d->Textures && i < ARRAYSIZE(l->Tex); i++) {
        const T550_TEXTURE *t = &P->T[i];
        const UINT *s = D->Tss[t->Unit & 15];

        l->Tex[i].Width = t->Width;
        l->Tex[i].Height = t->Height;
        l->Tex[i].Format = t->Format;
        l->Tex[i].Levels = t->Levels;
        l->Tex[i].Address = s[D3DDDITSS_ADDRESSU] | s[D3DDDITSS_ADDRESSV] << 4 | t->Unit << 16;
        l->Tex[i].Filter = s[D3DDDITSS_MINFILTER] | s[D3DDDITSS_MAGFILTER] << 4 | s[D3DDDITSS_MIPFILTER] << 8;
        l->Tex[i].Linear = s[D3DDDITSS_SRGBTEXTURE];
    }
    CopyMemory(l->Const, D->Pc, sizeof(l->Const));
    k = min(l->Words, T550_LONG_WORDS);
    CopyMemory(l->Token, P->Ps->Tokens, k * sizeof(UINT));
    for (i = 0; i < k; i++)
        l->Key = l->Key * 31 + l->Token[i];
    CopyMemory(l->VsConst, D->Vc, sizeof(l->VsConst));
    if (P->Vs->Tokens) {
        l->VsWords = P->Vs->Bytes / 4;
        CopyMemory(l->VsToken, P->Vs->Tokens, min(l->VsWords, T550_LONG_VS) * sizeof(UINT));
    }
    l->Inputs = d->Streams;
    for (i = 0; i < d->Streams && i < ARRAYSIZE(l->In); i++) {
        l->In[i].Kind = P->Vs->Input[i].Usage | (UINT)P->Vs->Input[i].Index << 8 | (UINT)d->Stream[i].Type << 16;
        for (n = 0; n < 2; n++) {
            const UINT64 at = (UINT64)Number(C, n ? Corners - 1 : 0) * S[i].Stride + d->Stream[i].Offset;
            float v[4] = {0, 0, 0, 0};

            if (S[i].Mem && S[i].Bytes > at)
                (VOID)Fetch(S[i].Mem + at, S[i].Bytes - at, d->Stream[i].Type, v);
            CopyMemory(n ? l->In[i].Last : l->In[i].First, v, sizeof(v));
        }
    }
    for (i = 0; i < d->Textures && i < ARRAYSIZE(l->Seen); i++)
        (VOID)Peek32(D, P->Tex[i], 0, SeeAll, &l->Seen[i]);
    four.Box = &d->Clip;
    four.Out = l->Before;
    (VOID)Peek32(D, P->Target, D->TargetSub, SeeFour, &four);
    return l;
}

/* and what it has done */
static DECLSPEC_NOINLINE VOID LongAfter(UM_DEVICE *D, const PLAN *P, T550_LONG *L)
{
    FOUR four;

    four.Box = &P->D.Clip;
    four.Out = L->After;
    (VOID)Peek32(D, P->Target, D->TargetSub, SeeFour, &four);
    Trace("long program: before %08x %08x %08x %08x, after %08x %08x %08x %08x, texture %u..%u\r\n", L->Before[0], L->Before[1], L->Before[2], L->Before[3], L->After[0], L->After[1], L->After[2], L->After[3],
          L->Seen[0].Low, L->Seen[0].High);
    UmEscape(D, L, sizeof(*L));
    UmDrop(L);
}

/* the first ones are still see-through on purpose (a menu fades in): later ones replace them */
static BOOL LongTurn(UM_SHADER *S)
{
    const UINT n = S->Words > T550_LONG_FROM && S->Drawn < 1000 ? ++S->Drawn : 0;

    return n == 2 || n == 12 || n == 40 || n == 120 || n == 400;
}

/* ---- a record of what the desktop draws, on request (look.c) ---- */

/* before the drawing: everything that belongs to it, and what is in its pictures. Returns its number, 0 = no memory */
static DECLSPEC_NOINLINE UINT LookBefore(UM_DEVICE *D, const PLAN *P, const SOURCE *S, const CALL *C, UINT Corners)
{
    const T550_CMD_DRAW_DATA *d = &P->D;
    const UINT number = UmLookNumber(), inputs = min((UINT)d->Streams, 8u), corners = min(Corners, T550_LOOK_CORNERS), bytes = (UINT)sizeof(T550_LOOK_DRAWING) + corners * inputs * 16;
    T550_LOOK_DRAWING *l = UmZero(bytes);
    float (*v)[4];
    UINT i, k, n;

    if (!l)
        return 0;
    l->Vs = UmLookCode(D, P->Vs);
    l->Ps = UmLookCode(D, P->Ps);
    l->Prim = d->Prim;
    l->Count = Corners;
    l->Corners = corners;
    l->Inputs = inputs;
    CopyMemory(l->Clip, &d->Clip, sizeof(l->Clip));
    CopyMemory(l->Scissor, &D->Scissor, sizeof(l->Scissor));
    l->View[0] = D->View.X;
    l->View[1] = D->View.Y;
    l->View[2] = D->View.Width;
    l->View[3] = D->View.Height;
    l->Depth[0] = D->MinZ;
    l->Depth[1] = D->MaxZ;
    l->Blend = d->Blend;
    l->RenderControl = d->RenderControl;
    l->Srgb = d->Srgb;
    l->Samplers = P->Ps->Samplers;
    UmLookPic(&l->Target, P->Target, D->TargetSub);
    for (i = 0; i < d->Textures && i < T550_LOOK_TEX; i++) {
        const UINT unit = P->T[i].Unit & 15, *s = D->Tss[unit];

        UmLookPic(&l->Tex[i], P->Tex[i], 0);
        l->Unit[i] = unit;
        l->State[i][0] = s[D3DDDITSS_ADDRESSU];
        l->State[i][1] = s[D3DDDITSS_ADDRESSV];
        l->State[i][2] = s[D3DDDITSS_MAGFILTER];
        l->State[i][3] = s[D3DDDITSS_MINFILTER];
        l->State[i][4] = s[D3DDDITSS_MIPFILTER];
        l->State[i][5] = s[D3DDDITSS_SRGBTEXTURE];
        l->State[i][6] = s[D3DDDITSS_MAXMIPLEVEL];
        l->State[i][7] = s[D3DDDITSS_BORDERCOLOR];
    }
    for (i = 0; i < 16; i++) {
        l->Bools[0] |= (UINT)(D->Vb[i] != 0) << i;
        l->Bools[1] |= (UINT)(D->Pb[i] != 0) << i;
    }
    CopyMemory(l->Rs, D->Rs, sizeof(l->Rs));
    CopyMemory(l->Vc, D->Vc, sizeof(l->Vc));
    CopyMemory(l->Pc, D->Pc, sizeof(l->Pc));
    for (i = 0; i < inputs; i++)
        l->Input[i] = P->Vs->Input[i].Usage | (UINT)P->Vs->Input[i].Index << 8 | (UINT)d->Stream[i].Type << 16;
    v = (float (*)[4])(l + 1);
    for (n = 0; n < corners; n++) {
        for (k = 0; k < inputs; k++, v++) {
            const UINT64 at = (UINT64)Number(C, n) * S[k].Stride + d->Stream[k].Offset;

            (*v)[3] = 1.0f;
            if (S[k].Mem && S[k].Bytes > at)
                (VOID)Fetch(S[k].Mem + at, S[k].Bytes - at, d->Stream[k].Type, *v);
        }
    }
    UmLookPut(D, T550_LOOK_DRAW, number, l, bytes);
    UmDrop(l);
    for (i = 0; i < d->Textures && i < T550_LOOK_TEX; i++)
        UmLookGrid(D, number, i, P->Tex[i], 0, NULL, 32);
    UmLookGrid(D, number, T550_LOOK_BEFORE, P->Target, D->TargetSub, &d->Clip, 64);
    return number;
}

/* a drawing that brings nothing: 1 the state cannot be drawn, 2 it lies outside, 3 in pieces */
static DECLSPEC_NOINLINE VOID LookSkip(UM_DEVICE *D, UINT Why, const CALL *C)
{
    T550_LOOK_MOVE m;

    ZeroMemory(&m, sizeof(m));
    m.What = Why;
    m.Color = D->Vs ? UmLookCode(D, D->Vs) : 0;
    m.Flags = D->Ps ? UmLookCode(D, D->Ps) : 0;
    m.Result = C->Count;
    UmLookPic(&m.To, D->Target, D->TargetSub);
    UmLookPut(D, T550_LOOK_SKIP, UmLookNumber(), &m, sizeof(m));
}

/* ---- a program in two parts (fast.c) ---- */

struct _ZCLEAR;
static HRESULT Quad(UM_DEVICE *D, UM_RESOURCE *T, UINT Ts, const RECT *To, UM_RESOURCE *S, UINT Ss, const RECT *From, BOOL Smooth, const UINT *Color, const struct _ZCLEAR *Clear, UM_SHADER *Own,
                    UINT OwnUnit);
static HRESULT Draw(UM_DEVICE *D, const CALL *C, UINT Stream0Offset);

/* the first part into a picture as large as the one it depends on, then the rest. FALSE = not worth it, or it does not work: the program as a whole */
static BOOL InTwo(UM_DEVICE *D, const PLAN *P, const CALL *C, UINT Stream0Offset, HRESULT *Hr)
{
    UM_SHADER *const ps = D->Ps;
    UM_RESOURCE *from, *to;
    const T550_BOX *c = &P->D.Clip;
    const UINT *s;
    RECT all = {0};

    if (P->Ps != ps || !ps->Rest)       /* a variant of it, with fog for example */
        return FALSE;
    from = D->Tex[ps->Unit];
    s = D->Tss[ps->Unit];
    if (!from || from == D->Target || from->Count != 1 || from->Bits != 32 || from->Surf[0].Depth > 1 || s[D3DDDITSS_SRGBTEXTURE] || s[D3DDDITSS_MAGFILTER] != D3DTEXF_LINEAR ||
        s[D3DDDITSS_ADDRESSU] != D3DTADDRESS_CLAMP || s[D3DDDITSS_ADDRESSV] != D3DTADDRESS_CLAMP)
        return FALSE;
    /* only if it is shown much larger than it is: then there is nothing between its points that the chip could not mix */
    if ((UINT64)from->Surf[0].Width * from->Surf[0].Height * 8 > (UINT64)(c->Right - c->Left) * (UINT)(c->Bottom - c->Top))
        return FALSE;
    to = UmSmall(D, from->Surf[0].Width, from->Surf[0].Height);
    all.right = (LONG)from->Surf[0].Width;
    all.bottom = (LONG)from->Surf[0].Height;
    if (!to || FAILED(Quad(D, to, 0, &all, from, 0, &all, TRUE, NULL, NULL, ps->Part, ps->Unit)))
        return FALSE;
    D->Ps = ps->Rest;
    D->Tex[ps->Unit] = to;
    D->Stat.Draws--;                    /* it is the same drawing */
    *Hr = Draw(D, C, Stream0Offset);
    D->Tex[ps->Unit] = from;
    D->Ps = ps;
    return TRUE;
}

#define BYTES_MOST  40000               /* corners and indices of one job; a buffer has 64 KB */

static HRESULT Draw(UM_DEVICE *D, const CALL *C, UINT Stream0Offset)
{
    UINT *const order = D->Order;
    PLAN p;
    SOURCE s[T550_STREAMS];
    UINT corners = CornersOf(C->Prim, C->Count), i, k, low = ~0u, high = 0, stride = 0, each, n;
    HRESULT hr = S_OK;
    BOOL told;

    if (C->Count == 0 || corners == 0 || C->Count > 0x100000)
        return S_OK;
    for (i = 0; i < 16; i++) {
        if (D->Tex[i] && D->Tex[i]->Stale && D->Tex[i]->Auto)
            (VOID)UmLevels(D, D->Tex[i]);
    }
    ZeroMemory(&p, sizeof(p));
    D->Stat.Draws++;
    if (D->Rs[D3DDDIRS_ZENABLE] && D->Depth)
        D->Stat.Depth++;
    if (!PlanState(D, &p, C->Prim)) {
        D->Stat.Skipped++;
        if (UmLooking(D))
            LookSkip(D, 1, C);
        Trace("draw: nothing (vs %p error %d, ps %p error %d, target %p)\r\n", D->Vs, D->Vs ? D->Vs->Error : 0, D->Ps, D->Ps ? D->Ps->Error : 0, D->Target);
        return S_OK;
    }
    told = LongTurn(p.Ps);
    SetDepth(&p, D->Depth, D->Rs);
    /* where every input of the vertex program comes from */
    for (i = 0; i < p.Vs->Inputs && i < T550_STREAMS; i++) {
        const D3DDDIVERTEXELEMENT *e = NULL;

        s[i].Mem = NULL;
        s[i].Bytes = 0;
        s[i].Stride = 0;
        p.D.Stream[i].Type = D3DDECLTYPE_FLOAT4;
        p.D.Stream[i].Reg = p.Vs->Input[i].Reg;
        for (k = 0; k < D->Decl->Count; k++) {
            if (D->Decl->E[k].Usage == p.Vs->Input[i].Usage && D->Decl->E[k].UsageIndex == p.Vs->Input[i].Index)
                e = &D->Decl->E[k];
        }
        if (e && e->Stream < 16 && e->Type <= D3DDECLTYPE_FLOAT16_4 && e->Offset + 16u <= 1024) {
            const UM_STREAM *u = &D->Stream[e->Stream];
            const UINT f = D->Freq[e->Stream], own = f >> 31;   /* one value for a whole copy of the object */
            const UINT step = own ? 0 : u->Stride, copy = own ? D->Instance / max(f & 0x3FFFFFFF, 1u) * u->Stride : 0;
            const UINT at = (e->Stream == 0 ? u->Offset + Stream0Offset : u->Offset) + copy;

            if (u->Buffer && u->Buffer->Surf[0].Mem && at < max(u->Buffer->Surf[0].Pitch, u->Buffer->Surf[0].Width)) {
                s[i].Mem = u->Buffer->Surf[0].Mem + at;
                s[i].Bytes = max(u->Buffer->Surf[0].Pitch, u->Buffer->Surf[0].Width) - at;
            } else if (u->User) {
                s[i].Mem = u->User + (e->Stream == 0 ? Stream0Offset : 0) + copy;
                s[i].Bytes = ~0ull >> 1;        /* the program's own; Windows has checked the call */
            }
            if (s[i].Mem) {
                s[i].Stride = step;
                p.D.Stream[i].Type = e->Type;
                p.D.Stream[i].Offset = e->Offset;
                if (step == 0) {        /* one value for all corners */
                    if (s[i].Bytes <= e->Offset)
                        return S_OK;
                    s[i].Mem += e->Offset;
                    s[i].Bytes -= e->Offset;
                    p.D.Stream[i].Offset = 0;
                }
                if (step > 508 || (step != 0 && e->Offset + 4u > step))
                    return S_OK;
            }
        }
        for (k = 0; k < i && s[k].Mem != s[i].Mem; k++) {
        }
        if (k == i)
            stride += s[i].Stride;
    }
    p.D.Streams = (UCHAR)i;
    if (stride == 0)
        stride = 1;
    for (n = 0; n < corners; n++) {
        const UINT v = Number(C, n);

        low = min(low, v);
        high = max(high, v);
    }
    /* in one piece: only the corners between the lowest and the highest number */
    if (high - low < 65536 && (UINT64)(high - low + 1) * stride + (C->Index ? 2ull * corners : 0) <= BYTES_MOST) {
        USHORT *ix = NULL;

        if (C->Index) {
            ix = UmZero((SIZE_T)corners * 2);
            if (!ix)
                return E_OUTOFMEMORY;
            for (n = 0; n < corners; n++)
                ix[n] = (USHORT)(Number(C, n) - low);
        }
#ifdef UM_TRACE
        if (D->NoPlace || Tighten(&p, s, C, low, high - low + 1, corners))
#else
        if (Tighten(&p, s, C, low, high - low + 1, corners))
#endif
        {
            T550_LONG *l = told ? LongBefore(D, &p, s, C, corners) : NULL;
            const UINT look = UmLooking(D) ? LookBefore(D, &p, s, C, corners) : 0;

            if (!InTwo(D, &p, C, Stream0Offset, &hr))
                hr = Emit(D, &p, s, low, NULL, high - low + 1, ix, corners, p.Direct ? D->DcSerial : D->VcSerial, D->PcSerial);
            if (l)
                LongAfter(D, &p, l);
            if (look)
                UmLookGrid(D, look, T550_LOOK_AFTER, p.Target, D->TargetSub, &p.D.Clip, 64);
        } else if (UmLooking(D)) {
            LookSkip(D, 2, C);
        }
        UmDrop(ix);
        Trace("draw: type %u, %u corners of %u..%u -> %08lx\r\n", C->Prim, corners, low, high, hr);
        return hr;
    }
    /* too much for one job: single primitives, as many as fit */
    if (UmLooking(D))
        LookSkip(D, 3, C);
    k = C->Prim == D3DPT_POINTLIST ? 1 : C->Prim == D3DPT_LINELIST || C->Prim == D3DPT_LINESTRIP ? 2 : 3;
    p.D.Prim = k == 1 ? D3DPT_POINTLIST : k == 2 ? D3DPT_LINELIST : D3DPT_TRIANGLELIST;
    each = min(BYTES_MOST / (stride * k), (UINT)ARRAYSIZE(D->Order) / k);
    for (n = 0; n < C->Count && each != 0 && SUCCEEDED(hr); n += each) {
        const UINT now = min(each, C->Count - n);
        UINT a, b;

        for (a = 0; a < now; a++)
            for (b = 0; b < k; b++)
                order[a * k + b] = Number(C, Place(C->Prim, n + a, b));
        hr = Emit(D, &p, s, 0, order, now * k, NULL, now * k, p.Direct ? D->DcSerial : D->VcSerial, D->PcSerial);
    }
    Trace("draw: type %u, %u primitives in pieces of %u -> %08lx\r\n", C->Prim, C->Count, each, hr);
    return hr;
}

/* pixel programs that ask for the side (vFace): it is the same for a whole job, so both sides are drawn one after the other */
static HRESULT Sides(UM_DEVICE *D, const CALL *C, UINT Stream0Offset)
{
    const UINT cull = D->Rs[D3DDDIRS_CULLMODE];
    HRESULT hr;

    D->Back = C->Prim >= D3DPT_TRIANGLELIST && cull == D3DCULL_CW;
    if (!D->Ps || !D->Ps->Faces || C->Prim < D3DPT_TRIANGLELIST || cull == D3DCULL_CW || cull == D3DCULL_CCW)
        return Draw(D, C, Stream0Offset);
    D->Rs[D3DDDIRS_CULLMODE] = D3DCULL_CCW;
    hr = Draw(D, C, Stream0Offset);
    D->Rs[D3DDDIRS_CULLMODE] = D3DCULL_CW;
    D->Back = TRUE;
    if (SUCCEEDED(hr))
        hr = Draw(D, C, Stream0Offset);
    D->Rs[D3DDDIRS_CULLMODE] = cull;
    return hr;
}

/* the object once, or as many copies of it as the streams say (D3DSTREAMSOURCE_INDEXEDDATA) */
static HRESULT Copies(UM_DEVICE *D, const CALL *C)
{
    const UINT many = D->Freq[0] >> 30 == 1 ? min(D->Freq[0] & 0x3FFFFFFF, 0x10000u) : 1;
    HRESULT hr = S_OK;

    for (D->Instance = 0; D->Instance < many && SUCCEEDED(hr); D->Instance++)
        hr = Sides(D, C, 0);
    D->Instance = 0;
    return hr;
}

static HRESULT APIENTRY DrawPrimitive(HANDLE Device, CONST D3DDDIARG_DRAWPRIMITIVE *A, CONST UINT *Flags)
{
    CALL c = {0};

    (VOID)Flags;
    c.Prim = A->PrimitiveType;
    c.Count = A->PrimitiveCount;
    c.Base = (INT)A->VStart;
    return Draw(Device, &c, 0);
}

static HRESULT APIENTRY DrawPrimitive2(HANDLE Device, CONST D3DDDIARG_DRAWPRIMITIVE2 *A)
{
    CALL c = {0};

    c.Prim = A->PrimitiveType;
    c.Count = A->PrimitiveCount;
    return Draw(Device, &c, A->FirstVertexOffset);
}

/* the indices of the call from place At (in bytes) on */
static BOOL Indices(const UM_DEVICE *D, CALL *C, UINT64 At)
{
    C->IndexSize = D->IndexBytes;
    if (D->IndexBytes != 2 && D->IndexBytes != 4)
        return FALSE;
    if (D->IndexUser) {
        C->Index = D->IndexUser + At;
        C->IndexBytesLeft = ~0ull >> 1;
        return TRUE;
    }
    if (!D->Index || !D->Index->Surf[0].Mem || At >= max(D->Index->Surf[0].Pitch, D->Index->Surf[0].Width))
        return FALSE;
    C->Index = D->Index->Surf[0].Mem + At;
    C->IndexBytesLeft = max(D->Index->Surf[0].Pitch, D->Index->Surf[0].Width) - At;
    return TRUE;
}

static HRESULT APIENTRY DrawIndexedPrimitive(HANDLE Device, CONST D3DDDIARG_DRAWINDEXEDPRIMITIVE *A)
{
    UM_DEVICE *d = Device;
    CALL c = {0};

    c.Prim = A->PrimitiveType;
    c.Count = A->PrimitiveCount;
    c.Base = A->BaseVertexIndex;
    return Indices(d, &c, (UINT64)A->StartIndex * d->IndexBytes) ? Copies(d, &c) : S_OK;
}

static HRESULT APIENTRY DrawIndexedPrimitive2(HANDLE Device, CONST D3DDDIARG_DRAWINDEXEDPRIMITIVE2 *A, UINT IndexSize, CONST VOID *Index, CONST UINT *Flags)
{
    UM_DEVICE *d = Device;
    CALL c = {0};

    (VOID)Flags;
    c.Prim = A->PrimitiveType;
    c.Count = A->PrimitiveCount;
    c.Base = d->Stream[0].Stride ? A->BaseVertexOffset / (INT)d->Stream[0].Stride : 0;
    if (Index && (IndexSize == 2 || IndexSize == 4)) {
        c.Index = (const UCHAR *)Index + A->StartIndexOffset;
        c.IndexBytesLeft = ~0ull >> 1;
        c.IndexSize = IndexSize;
    } else if (!Indices(d, &c, A->StartIndexOffset)) {
        return S_OK;
    }
    return Copies(d, &c);
}

/* ---- our own drawing: a rectangle with a part of a texture or in one colour ---- */

/* vs_2_0: dcl_position v0; dcl_texcoord v1; mov oPos, v0; mov oT0, v1 */
static const UINT g_QuadVs[] = {0xFFFE0200, 0x0200001F, 0x80000000, 0x900F0000, 0x0200001F, 0x80000005, 0x900F0001, 0x02000001, 0xC00F0000, 0x90E40000, 0x02000001, 0xE00F0000, 0x90E40001, 0x0000FFFF};
/* ps_2_0: dcl t0.xy; dcl_2d s0; texld r0, t0, s0; mov oC0, r0 */
static const UINT g_QuadCopy[] = {0xFFFF0200, 0x0200001F, 0x80000000, 0xB0030000, 0x0200001F, 0x90000000, 0xA00F0800, 0x03000042, 0x800F0000, 0xB0E40000, 0xA0E40800, 0x02000001, 0x800F0800, 0x80E40000, 0x0000FFFF};
/* ps_2_0: mov oC0, c0 */
static const UINT g_QuadFill[] = {0xFFFF0200, 0x02000001, 0x800F0800, 0xA0E40000, 0x0000FFFF};

typedef struct _ZCLEAR {                /* clear the depth buffer that is set as well */
    UINT  Flags, Stencil;               /* D3DCLEAR_* */
    FLOAT Z;
} ZCLEAR;

/* Own: a program that reads S as its texture OwnUnit, with the state and the constants that are set now */
static HRESULT Quad(UM_DEVICE *D, UM_RESOURCE *T, UINT Ts, const RECT *To, UM_RESOURCE *S, UINT Ss, const RECT *From, BOOL Smooth, const UINT *Color, const ZCLEAR *Clear, UM_SHADER *Own,
                    UINT OwnUnit)
{
    static const UINT rs[256] = {[D3DDDIRS_COLORWRITEENABLE] = 15};
    float v[4][8] = {{0}}, c[1][4];
    UINT sampler[36] = {0}, i;
    SOURCE s[2];
    PLAN p;

    if (!D->QuadVs)
        D->QuadVs = Translate(g_QuadVs, sizeof(g_QuadVs), FALSE, NULL);
    if (!D->QuadCopy)
        D->QuadCopy = Translate(g_QuadCopy, sizeof(g_QuadCopy), TRUE, NULL);
    if (!D->QuadFill)
        D->QuadFill = Translate(g_QuadFill, sizeof(g_QuadFill), TRUE, NULL);
    ZeroMemory(&p, sizeof(p));
    p.Vs = D->QuadVs;
    p.Ps = Own ? Own : Color ? D->QuadFill : D->QuadCopy;
    if (!p.Vs || !p.Ps || p.Vs->Error || p.Ps->Error || p.Vs->Inputs != 2)
        return E_FAIL;
    if (!(T ? SetTarget(&p, T, Ts) : Clear && DepthOnly(&p, D->Depth)))
        return E_NOTIMPL;
    if (Clear) {
        if (!UseDepth(&p, D->Depth))
            return E_NOTIMPL;
        if (Clear->Flags & D3DCLEAR_ZBUFFER)
            p.D.DepthControl = A3_RB_DEPTH_CONTROL_Z_TEST_ENABLE | A3_RB_DEPTH_CONTROL_Z_READ_ENABLE | A3_RB_DEPTH_CONTROL_Z_WRITE_ENABLE | A3_RB_DEPTH_CONTROL_ZFUNC(FUNC_ALWAYS);
        if ((Clear->Flags & D3DCLEAR_STENCIL) && p.D.ZFormat == D3DDDIFMT_D24S8) {
            p.D.StencilControl = A3_RB_STENCIL_CONTROL_STENCIL_ENABLE | A3_RB_STENCIL_CONTROL_STENCIL_READ | A3_RB_STENCIL_CONTROL_FUNC(FUNC_ALWAYS) |
                                 A3_RB_STENCIL_CONTROL_FAIL(A3_STENCIL_REPLACE) | A3_RB_STENCIL_CONTROL_ZPASS(A3_STENCIL_REPLACE) | A3_RB_STENCIL_CONTROL_ZFAIL(A3_STENCIL_REPLACE);
            p.D.StencilMask[0] = p.D.StencilMask[1] = A3_RB_STENCILREFMASK_STENCILREF(Clear->Stencil) | A3_RB_STENCILREFMASK_STENCILMASK(0xFF) | A3_RB_STENCILREFMASK_STENCILWRITEMASK(0xFF);
        }
    }
    p.D.Clip.Right = (int)p.D.Width;
    p.D.Clip.Bottom = (int)p.D.Height;
    if (!Cut(&p.D.Clip, To->left, To->top, To->right, To->bottom))
        return S_OK;
    if (Color) {
        for (i = 0; i < 4; i++)
            c[0][i] = (float)(*Color >> (i == 3 ? 24 : 16 - 8 * i) & 255) / 255.0f;
        p.Pc = (const FLOAT (*)[4])c;
    } else {
        sampler[D3DDDITSS_ADDRESSU] = sampler[D3DDDITSS_ADDRESSV] = sampler[D3DDDITSS_ADDRESSW] = D3DTADDRESS_CLAMP;
        sampler[D3DDDITSS_MAGFILTER] = sampler[D3DDDITSS_MINFILTER] = Smooth ? D3DTEXF_LINEAR : D3DTEXF_POINT;
        if (!S || Ss >= S->Count || S->Surf[Ss].Depth > 1 || !AddTexture(&p, Own ? OwnUnit : 0, S, Ss, 1, FALSE, FALSE, Own ? D->Tss[OwnUnit] : sampler))
            return E_NOTIMPL;
        if (Own) {
            p.Pc = (const FLOAT (*)[4])D->Pc;
            p.Pb = D->Pb;
        }
    }
    /* corners at the edges of the pixels; the chip counts from their centres */
    p.D.View[0] = AsWord((float)p.D.Width * 0.5f - 0.5f);
    p.D.View[1] = AsWord((float)p.D.Width * 0.5f);
    p.D.View[2] = AsWord((float)p.D.Height * 0.5f - 0.5f);
    p.D.View[3] = AsWord((float)p.D.Height * 0.5f);
    p.D.View[5] = AsWord(1.0f);
    for (i = 0; i < 4; i++) {
        v[i][0] = (float)(i & 1 ? To->right : To->left) * 2.0f / (float)p.D.Width - 1.0f;
        v[i][1] = (float)(i & 2 ? To->bottom : To->top) * 2.0f / (float)p.D.Height - 1.0f;
        v[i][2] = Clear ? (Clear->Z < 0.0f ? 0.0f : Clear->Z > 1.0f ? 1.0f : Clear->Z) : 0.0f;
        v[i][3] = 1.0f;
        if (S && From) {
            v[i][4] = (float)(i & 1 ? From->right : From->left) / (float)S->Surf[Ss].Width;
            v[i][5] = (float)(i & 2 ? From->bottom : From->top) / (float)S->Surf[Ss].Height;
        }
    }
    p.D.Prim = D3DPT_TRIANGLESTRIP;
    p.D.PointReg = T550_NO_REG;
    p.D.PointSize = 16;
    p.D.SuMode = A3_GRAS_SU_MODE_CONTROL_FRONT_CW;
    SetBlend(&p.D, rs);
    if (p.NoColor || (Clear && !(Clear->Flags & D3DCLEAR_TARGET)))
        SetColorOff(&p.D);
    if (p.D.Blend == A3_RB_MRT0_CONTROL_COMPONENT_ENABLE(15) && p.D.DepthControl == 0 && p.D.StencilControl == 0)
        p.D.Solid = p.D.Clip;           /* the rectangle has whole numbers as its edges */
    SetLinks(&p, FALSE, FALSE);
    p.D.Streams = 2;
    for (i = 0; i < 2; i++) {
        s[i].Mem = (const UCHAR *)v;
        s[i].Bytes = sizeof(v);
        s[i].Stride = sizeof(v[0]);
        p.D.Stream[i].Type = D3DDECLTYPE_FLOAT4;
        p.D.Stream[i].Reg = p.Vs->Input[i].Reg;
        p.D.Stream[i].Offset = p.Vs->Input[i].Usage == D3DDECLUSAGE_POSITION ? 0 : 16;
    }
    p.Ps->ConstBuffer = 0;
    return Emit(D, &p, s, 0, NULL, 4, NULL, 4, 0, 0);
}

HRESULT UmQuad(UM_DEVICE *D, UM_RESOURCE *T, UINT Ts, const RECT *To, UM_RESOURCE *S, UINT Ss, const RECT *From, BOOL Smooth, const UINT *Color)
{
    return Quad(D, T, Ts, To, S, Ss, From, Smooth, Color, NULL, NULL, 0);
}

HRESULT UmClear(UM_DEVICE *D, const RECT *To, UINT Flags, UINT Color, FLOAT Z, UINT Stencil)
{
    ZCLEAR c;

    c.Flags = Flags;
    c.Stencil = Stencil;
    c.Z = Z;
    return Quad(D, D->Target, D->TargetSub, To, NULL, 0, NULL, FALSE, &Color, &c, NULL, 0);
}

HRESULT UmLevels(UM_DEVICE *D, UM_RESOURCE *R)
{
    UM_RESOURCE *r = R;
    HRESULT hr = S_OK;
    UINT side, i;

    r->Stale = FALSE;
    for (side = 0; side < r->Count / r->Levels; side++) {
        for (i = 1; i < r->Levels && SUCCEEDED(hr); i++) {
            const UINT s = side * r->Levels + i - 1;
            RECT from = {0}, to = {0};

            from.right = (LONG)r->Surf[s].Width;
            from.bottom = (LONG)r->Surf[s].Height;
            to.right = (LONG)r->Surf[s + 1].Width;
            to.bottom = (LONG)r->Surf[s + 1].Height;
            if (r->Surf[s].Offset & (T550_TEXTURE_UNIT - 1))
                hr = UmSlow(D, r, s + 1, &to, r, s, &from);
            else
                hr = UmQuad(D, r, s + 1, &to, r, s, &from, TRUE, NULL);
        }
    }
    Trace("Levels: %u -> %08lx\r\n", r->Levels, hr);
    return hr;
}

static HRESULT APIENTRY GenerateMips(HANDLE Device, CONST D3DDDIARG_GENERATEMIPSUBLEVELS *A)
{
    return UmLevels(Device, A->hResource);
}

/* ---- start and end ---- */

VOID UmDrawInit(UM_DEVICE *D)
{
    UINT i;

    D->VcSerial = D->PcSerial = D->DcSerial = 1;
    D->MaxZ = 1.0f;
    D->Rs[D3DDDIRS_COLORWRITEENABLE] = D->Rs[D3DDDIRS_COLORWRITEENABLE1] = D->Rs[D3DDDIRS_COLORWRITEENABLE2] = D->Rs[D3DDDIRS_COLORWRITEENABLE3] = 15;
    D->Rs[D3DDDIRS_SRCBLEND] = D->Rs[D3DDDIRS_SRCBLENDALPHA] = D3DBLEND_ONE;
    D->Rs[D3DDDIRS_DESTBLEND] = D->Rs[D3DDDIRS_DESTBLENDALPHA] = D3DBLEND_ZERO;
    D->Rs[D3DDDIRS_BLENDOP] = D->Rs[D3DDDIRS_BLENDOPALPHA] = D3DBLENDOP_ADD;
    D->Rs[D3DDDIRS_CULLMODE] = D3DCULL_CCW;
    D->Rs[D3DDDIRS_SHADEMODE] = D3DSHADE_GOURAUD;
    D->Rs[D3DDDIRS_ALPHAFUNC] = D3DCMP_ALWAYS;
    D->Rs[D3DDDIRS_ZWRITEENABLE] = TRUE;
    D->Rs[D3DDDIRS_ZFUNC] = D3DCMP_LESSEQUAL;
    D->Rs[D3DDDIRS_STENCILFUNC] = D->Rs[D3DDDIRS_CCW_STENCILFUNC] = D3DCMP_ALWAYS;
    D->Rs[D3DDDIRS_STENCILFAIL] = D->Rs[D3DDDIRS_STENCILZFAIL] = D->Rs[D3DDDIRS_STENCILPASS] = D3DSTENCILOP_KEEP;
    D->Rs[D3DDDIRS_CCW_STENCILFAIL] = D->Rs[D3DDDIRS_CCW_STENCILZFAIL] = D->Rs[D3DDDIRS_CCW_STENCILPASS] = D3DSTENCILOP_KEEP;
    D->Rs[D3DDDIRS_STENCILMASK] = D->Rs[D3DDDIRS_STENCILWRITEMASK] = 0xFFFFFFFF;
    D->Rs[D3DDDIRS_BLENDFACTOR] = 0xFFFFFFFF;
    D->Rs[D3DDDIRS_FILLMODE] = D3DFILL_SOLID;
    D->Rs[D3DDDIRS_POINTSIZE] = D->Rs[D3DDDIRS_POINTSIZE_MIN] = D->Rs[D3DDDIRS_FOGEND] = D->Rs[D3DDDIRS_FOGDENSITY] = AsWord(1.0f);
    D->Rs[D3DDDIRS_POINTSIZE_MAX] = AsWord(64.0f);
    for (i = 0; i < 16; i++) {
        D->Tss[i][D3DDDITSS_ADDRESSU] = D->Tss[i][D3DDDITSS_ADDRESSV] = D->Tss[i][D3DDDITSS_ADDRESSW] = D3DTADDRESS_WRAP;
        D->Tss[i][D3DDDITSS_MAGFILTER] = D->Tss[i][D3DDDITSS_MINFILTER] = D3DTEXF_POINT;
        D->Tss[i][D3DDDITSS_MAXANISOTROPY] = 1;
    }
}

VOID UmDrawFuncs(D3DDDI_DEVICEFUNCS *F)
{
    F->pfnCreateVertexShaderFunc = CreateVertexShaderFunc;
    F->pfnDeleteVertexShaderFunc = DropShader;
    F->pfnCreateVertexShaderDecl = CreateVertexShaderDecl;
    F->pfnDeleteVertexShaderDecl = DropDecl;
    F->pfnCreatePixelShader = CreatePixelShader;
    F->pfnDeletePixelShader = DropShader;
    F->pfnSetRenderState = SetRenderState;
    F->pfnSetTextureStageState = SetTextureStageState;
    F->pfnSetTexture = SetTexture;
    F->pfnSetPixelShader = SetPixelShader;
    F->pfnSetPixelShaderConst = SetPixelShaderConst;
    F->pfnSetVertexShaderFunc = SetVertexShaderFunc;
    F->pfnSetVertexShaderDecl = SetVertexShaderDecl;
    F->pfnSetVertexShaderConst = SetVertexShaderConst;
    F->pfnSetVertexShaderConstB = SetVertexShaderConstB;
    F->pfnSetPixelShaderConstB = SetPixelShaderConstB;
    F->pfnSetVertexShaderConstI = SetVertexShaderConstI;
    F->pfnSetPixelShaderConstI = SetPixelShaderConstI;
    F->pfnSetStreamSourceFreq = SetStreamSourceFreq;
    F->pfnSetStreamSource = SetStreamSource;
    F->pfnSetStreamSourceUm = SetStreamSourceUm;
    F->pfnSetIndices = SetIndices;
    F->pfnSetIndicesUm = SetIndicesUm;
    F->pfnSetZRange = SetZRange;
    F->pfnSetDepthStencil = SetDepthStencil;
    F->pfnSetScissorRect = SetScissorRect;
    F->pfnUpdateWInfo = UpdateWInfo;
    F->pfnSetClipPlane = SetClipPlane;
    F->pfnDrawPrimitive = DrawPrimitive;
    F->pfnDrawPrimitive2 = DrawPrimitive2;
    F->pfnDrawIndexedPrimitive = DrawIndexedPrimitive;
    F->pfnDrawIndexedPrimitive2 = DrawIndexedPrimitive2;
    F->pfnGenerateMipSubLevels = GenerateMips;
}

VOID UmDrawEnd(UM_DEVICE *D)
{
    UmDrop(D->QuadVs);
    UmDrop(D->QuadCopy);
    UmDrop(D->QuadFill);
}

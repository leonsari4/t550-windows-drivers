/*
 * um.c - t550um.dll, the Direct3D part of the SM-T550 graphics driver (user mode)
 *
 * WORK IN PROGRESS. Windows' Direct3D 11 reaches chips of this class through its own layer for feature level 9
 * (d3d10level9.dll), which talks to a Direct3D 9 driver: this file. It keeps textures and buffers, translates the
 * small programs of Direct3D (shader model 2) for the Adreno 306 and sends the work to t550disp.sys.
 *
 * So far: answers all questions, keeps everything in ordinary memory, does not draw yet.
 */
#define D3D_UMD_INTERFACE_VERSION D3D_UMD_INTERFACE_VERSION_WIN8
#include <windows.h>
#include <d3d9types.h>
#include <d3d9caps.h>
#include <d3dumddi.h>
#include "um.h"

#define NFUNC (sizeof(D3DDDI_DEVICEFUNCS) / sizeof(void *))

/* ---- trace: what Windows calls (test builds only) ---- */

#ifdef UM_TRACE
static VOID Trace(PCSTR Format, ...)
{
    static HANDLE f;
    static LONG lines;
    char t[1100];
    va_list a;
    DWORD n;

    if (InterlockedIncrement(&lines) > 4000)
        return;
    if (!f)
        f = CreateFileW(L"X:\\um.log", FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL);
    va_start(a, Format);
    n = (DWORD)wvsprintfA(t, Format, a);
    va_end(a);
    (VOID)WriteFile(f, t, n, &n, NULL);
}
static const char *const g_Name[] = {
#define X(i, n) #n,
#include "names.h"
#undef X
};
#else
#define Trace(...) ((void)0)
#endif

static PVOID Zero(SIZE_T Bytes)
{
    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, Bytes);
}

static VOID Drop(PVOID P)
{
    if (P)
        (VOID)HeapFree(GetProcessHeap(), 0, P);
}

/* ---- formats ---- */

#define T_TEX   (FORMATOP_TEXTURE | FORMATOP_VOLUMETEXTURE | FORMATOP_CUBETEXTURE | FORMATOP_OFFSCREENPLAIN)
#define T_DEPTH (FORMATOP_TEXTURE | FORMATOP_ZSTENCIL | FORMATOP_ZSTENCIL_WITH_ARBITRARY_COLOR_DEPTH)
#define T_RT    (FORMATOP_OFFSCREEN_RENDERTARGET | FORMATOP_SAME_FORMAT_RENDERTARGET)
#define T_SHOW  (FORMATOP_DISPLAYMODE | FORMATOP_3DACCELERATION | FORMATOP_SAME_FORMAT_UP_TO_ALPHA_RENDERTARGET)
#define T_SRGB  (FORMATOP_SRGBREAD | FORMATOP_SRGBWRITE)

static const struct {
    UINT Format, Ops, Bits, Block;      /* Block: pixels per side of one compressed block, 1 = not compressed */
} g_Format[] = {
    {D3DDDIFMT_A8R8G8B8, T_TEX | T_RT | T_SRGB | FORMATOP_AUTOGENMIPMAP | FORMATOP_MEMBEROFGROUP_ARGB, 32, 1},
    {D3DDDIFMT_X8R8G8B8, T_TEX | T_RT | T_SHOW | T_SRGB | FORMATOP_AUTOGENMIPMAP | FORMATOP_MEMBEROFGROUP_ARGB, 32, 1},
    {D3DDDIFMT_A8B8G8R8, T_TEX | T_RT | T_SRGB | FORMATOP_AUTOGENMIPMAP, 32, 1},
    {D3DDDIFMT_X8B8G8R8, T_TEX | T_RT | T_SRGB | FORMATOP_AUTOGENMIPMAP, 32, 1},
    {D3DDDIFMT_R5G6B5, T_TEX | T_RT | FORMATOP_AUTOGENMIPMAP, 16, 1},
    {D3DDDIFMT_A1R5G5B5, T_TEX, 16, 1},
    {D3DDDIFMT_A4R4G4B4, T_TEX, 16, 1},
    {D3DDDIFMT_A8, T_TEX | T_RT, 8, 1},
    {D3DDDIFMT_L8, T_TEX | T_RT | FORMATOP_SRGBREAD, 8, 1},
    {D3DDDIFMT_A8L8, T_TEX | T_RT, 16, 1},
    {D3DDDIFMT_V8U8, T_TEX | FORMATOP_BUMPMAP, 16, 1},
    {D3DDDIFMT_Q8W8V8U8, T_TEX | FORMATOP_BUMPMAP, 32, 1},
    {D3DDDIFMT_V16U16, T_TEX | FORMATOP_BUMPMAP, 32, 1},
    {D3DDDIFMT_G16R16, T_TEX | T_RT, 32, 1},
    {D3DDDIFMT_G16R16F, T_TEX | T_RT, 32, 1},
    {D3DDDIFMT_A16B16G16R16F, T_TEX | T_RT, 64, 1},
    {D3DDDIFMT_DXT1, T_TEX | FORMATOP_SRGBREAD, 4, 4},
    {D3DDDIFMT_DXT2, T_TEX | FORMATOP_SRGBREAD, 8, 4},        /* Windows' level 9 layer asks for 2 and 4, */
    {D3DDDIFMT_DXT3, T_TEX | FORMATOP_SRGBREAD, 8, 4},
    {D3DDDIFMT_DXT4, T_TEX | FORMATOP_SRGBREAD, 8, 4},        /* stored like 3 and 5 */
    {D3DDDIFMT_DXT5, T_TEX | FORMATOP_SRGBREAD, 8, 4},
    {D3DDDIFMT_D16, T_DEPTH, 16, 1},
    {D3DDDIFMT_D24S8, T_DEPTH, 32, 1},
    {D3DDDIFMT_D24X8, T_DEPTH, 32, 1},
};

static BOOL FormatSize(UINT Format, UINT *Bits, UINT *Block)
{
    UINT i;

    *Block = 1;
    for (i = 0; i < ARRAYSIZE(g_Format); i++) {
        if (g_Format[i].Format == Format) {
            *Bits = g_Format[i].Bits;
            *Block = g_Format[i].Block;
            return TRUE;
        }
    }
    *Bits = Format == D3DDDIFMT_INDEX32 ? 32 : Format == D3DDDIFMT_INDEX16 ? 16 : 8;     /* buffers: bytes */
    return Format == D3DDDIFMT_VERTEXDATA || Format == D3DDDIFMT_INDEX16 || Format == D3DDDIFMT_INDEX32;
}

/* ---- what the chip can do ---- */

static VOID Caps9(D3DCAPS9 *c)
{
    ZeroMemory(c, sizeof(*c));
    c->DeviceType = D3DDEVTYPE_HAL;
    c->Caps2 = D3DCAPS2_DYNAMICTEXTURES | D3DCAPS2_CANAUTOGENMIPMAP | D3DCAPS2_CANSHARERESOURCE | D3DCAPS2_FULLSCREENGAMMA;
    c->Caps3 = D3DCAPS3_ALPHA_FULLSCREEN_FLIP_OR_DISCARD | D3DCAPS3_COPY_TO_VIDMEM | D3DCAPS3_COPY_TO_SYSTEMMEM | D3DCAPS3_LINEAR_TO_SRGB_PRESENTATION;
    c->PresentationIntervals = D3DPRESENT_INTERVAL_ONE | D3DPRESENT_INTERVAL_IMMEDIATE;
    c->DevCaps = D3DDEVCAPS_EXECUTESYSTEMMEMORY | D3DDEVCAPS_EXECUTEVIDEOMEMORY | D3DDEVCAPS_TLVERTEXSYSTEMMEMORY | D3DDEVCAPS_TLVERTEXVIDEOMEMORY |
        D3DDEVCAPS_TEXTUREVIDEOMEMORY | D3DDEVCAPS_DRAWPRIMTLVERTEX | D3DDEVCAPS_CANRENDERAFTERFLIP | D3DDEVCAPS_DRAWPRIMITIVES2 |
        D3DDEVCAPS_DRAWPRIMITIVES2EX | D3DDEVCAPS_HWTRANSFORMANDLIGHT | D3DDEVCAPS_HWRASTERIZATION | D3DDEVCAPS_PUREDEVICE;
    c->PrimitiveMiscCaps = D3DPMISCCAPS_MASKZ | D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW | D3DPMISCCAPS_COLORWRITEENABLE |
        D3DPMISCCAPS_CLIPTLVERTS | D3DPMISCCAPS_TSSARGTEMP | D3DPMISCCAPS_BLENDOP | D3DPMISCCAPS_SEPARATEALPHABLEND | D3DPMISCCAPS_POSTBLENDSRGBCONVERT;
    c->RasterCaps = D3DPRASTERCAPS_DITHER | D3DPRASTERCAPS_ZTEST | D3DPRASTERCAPS_SCISSORTEST | D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS | D3DPRASTERCAPS_DEPTHBIAS |
        D3DPRASTERCAPS_MIPMAPLODBIAS | D3DPRASTERCAPS_ANISOTROPY;
    c->ZCmpCaps = c->AlphaCmpCaps = D3DPCMPCAPS_NEVER | D3DPCMPCAPS_LESS | D3DPCMPCAPS_EQUAL | D3DPCMPCAPS_LESSEQUAL | D3DPCMPCAPS_GREATER | D3DPCMPCAPS_NOTEQUAL |
        D3DPCMPCAPS_GREATEREQUAL | D3DPCMPCAPS_ALWAYS;
    c->SrcBlendCaps = c->DestBlendCaps = D3DPBLENDCAPS_ZERO | D3DPBLENDCAPS_ONE | D3DPBLENDCAPS_SRCCOLOR | D3DPBLENDCAPS_INVSRCCOLOR | D3DPBLENDCAPS_SRCALPHA |
        D3DPBLENDCAPS_INVSRCALPHA | D3DPBLENDCAPS_DESTALPHA | D3DPBLENDCAPS_INVDESTALPHA | D3DPBLENDCAPS_DESTCOLOR | D3DPBLENDCAPS_INVDESTCOLOR |
        D3DPBLENDCAPS_SRCALPHASAT | D3DPBLENDCAPS_BLENDFACTOR;
    c->ShadeCaps = D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_SPECULARGOURAUDRGB | D3DPSHADECAPS_ALPHAGOURAUDBLEND | D3DPSHADECAPS_FOGGOURAUD;
    c->TextureCaps = D3DPTEXTURECAPS_PERSPECTIVE | D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_PROJECTED | D3DPTEXTURECAPS_CUBEMAP | D3DPTEXTURECAPS_MIPMAP | D3DPTEXTURECAPS_MIPCUBEMAP | D3DPTEXTURECAPS_VOLUMEMAP |
        D3DPTEXTURECAPS_MIPVOLUMEMAP;
    c->TextureFilterCaps = c->CubeTextureFilterCaps = c->VolumeTextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MINFANISOTROPIC | D3DPTFILTERCAPS_MIPFPOINT |
        D3DPTFILTERCAPS_MIPFLINEAR | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
    c->StretchRectFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
    c->TextureAddressCaps = c->VolumeTextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR | D3DPTADDRESSCAPS_CLAMP | D3DPTADDRESSCAPS_BORDER | D3DPTADDRESSCAPS_INDEPENDENTUV;
    c->LineCaps = D3DLINECAPS_TEXTURE | D3DLINECAPS_ZTEST | D3DLINECAPS_BLEND | D3DLINECAPS_ALPHACMP;
    c->MaxTextureWidth = c->MaxTextureHeight = 4096;
    c->MaxVolumeExtent = 256;
    c->MaxTextureRepeat = 8192;
    c->MaxTextureAspectRatio = 4096;
    c->MaxAnisotropy = 16;
    c->MaxVertexW = 1e10f;
    c->GuardBandLeft = c->GuardBandTop = -32768.0f;
    c->GuardBandRight = c->GuardBandBottom = 32768.0f;
    c->StencilCaps = D3DSTENCILCAPS_KEEP | D3DSTENCILCAPS_ZERO | D3DSTENCILCAPS_REPLACE | D3DSTENCILCAPS_INCRSAT | D3DSTENCILCAPS_DECRSAT | D3DSTENCILCAPS_INVERT |
        D3DSTENCILCAPS_INCR | D3DSTENCILCAPS_DECR | D3DSTENCILCAPS_TWOSIDED;
    c->FVFCaps = 8 | D3DFVFCAPS_PSIZE;
    c->TextureOpCaps = D3DTEXOPCAPS_DISABLE | D3DTEXOPCAPS_SELECTARG1 | D3DTEXOPCAPS_SELECTARG2 | D3DTEXOPCAPS_MODULATE;
    c->MaxTextureBlendStages = c->MaxSimultaneousTextures = 8;
    c->VertexProcessingCaps = D3DVTXPCAPS_TEXGEN | D3DVTXPCAPS_MATERIALSOURCE7;
    c->MaxPointSize = 64.0f;
    c->MaxPrimitiveCount = c->MaxVertexIndex = 0xFFFFF;
    c->MaxStreams = 16;
    c->MaxStreamStride = 255;
    c->VertexShaderVersion = D3DVS_VERSION(2, 0);
    c->PixelShaderVersion = D3DPS_VERSION(2, 0);
    c->MaxVertexShaderConst = 256;
    c->PixelShader1xMaxValue = 1e10f;
    c->DevCaps2 = D3DDEVCAPS2_STREAMOFFSET | D3DDEVCAPS2_CAN_STRETCHRECT_FROM_TEXTURES | D3DDEVCAPS2_VERTEXELEMENTSCANSHARESTREAMOFFSET;
    c->NumberOfAdaptersInGroup = 1;
    c->DeclTypes = D3DDTCAPS_UBYTE4 | D3DDTCAPS_UBYTE4N | D3DDTCAPS_SHORT2N | D3DDTCAPS_SHORT4N | D3DDTCAPS_USHORT2N | D3DDTCAPS_USHORT4N | D3DDTCAPS_FLOAT16_2 | D3DDTCAPS_FLOAT16_4;
    c->NumSimultaneousRTs = 1;
    c->VS20Caps.NumTemps = 12;
    c->PS20Caps.NumTemps = 12;
    c->PS20Caps.NumInstructionSlots = 96;
    c->VertexTextureFilterCaps = 0;
    c->MaxVShaderInstructionsExecuted = c->MaxPShaderInstructionsExecuted = 65535;
}

static const UINT g_Query[] = {D3DDDIQUERYTYPE_EVENT, D3DDDIQUERYTYPE_OCCLUSION, D3DDDIQUERYTYPE_TIMESTAMP, D3DDDIQUERYTYPE_TIMESTAMPDISJOINT, D3DDDIQUERYTYPE_TIMESTAMPFREQ};

static HRESULT APIENTRY GetCaps(HANDLE Adapter, CONST D3DDDIARG_GETCAPS *A)
{
    HRESULT hr = S_OK;
    UINT i;

    (VOID)Adapter;
    switch (A->Type) {
    case D3DDDICAPS_GETD3D9CAPS:
        if (A->DataSize < sizeof(D3DCAPS9))
            hr = E_INVALIDARG;
        else
            Caps9(A->pData);
        break;
    case D3DDDICAPS_GETFORMATCOUNT:
        *(UINT *)A->pData = ARRAYSIZE(g_Format);
        break;
    case D3DDDICAPS_GETFORMATDATA:
        for (i = 0; i < ARRAYSIZE(g_Format) && (i + 1) * sizeof(FORMATOP) <= A->DataSize; i++) {
            FORMATOP *f = (FORMATOP *)A->pData + i;

            ZeroMemory(f, sizeof(*f));
            f->Format = (D3DDDIFORMAT)g_Format[i].Format;
            f->Operations = g_Format[i].Ops;
        }
        break;
    case D3DDDICAPS_GETD3DQUERYCOUNT:
        *(UINT *)A->pData = ARRAYSIZE(g_Query);
        break;
    case D3DDDICAPS_GETD3DQUERYDATA:
        for (i = 0; i < ARRAYSIZE(g_Query) && (i + 1) * sizeof(UINT) <= A->DataSize; i++)
            ((UINT *)A->pData)[i] = g_Query[i];
        break;
    case D3DDDICAPS_GETMULTISAMPLEQUALITYLEVELS: {
        DDIMULTISAMPLEQUALITYLEVELSDATA *m = A->pData;

        m->QualityLevels = m->MsType == D3DDDIMULTISAMPLE_NONE ? 1 : 0;
        break;
    }
    case D3DDDICAPS_GET_ARCHITECTURE_INFO:
        ((D3DDDICAPS_ARCHITECTURE_INFO *)A->pData)->TileBasedDeferredRenderer = FALSE;     /* it draws directly into memory */
        break;
    default:                            /* video, old Direct3D versions, content protection: nothing */
        if (A->pData)
            ZeroMemory(A->pData, A->DataSize);
        break;
    }
    Trace("GetCaps type %u size %u -> %08lx\r\n", A->Type, A->DataSize, hr);
    return hr;
}

/* ---- textures and buffers ---- */

static HRESULT APIENTRY CreateResource(HANDLE Device, D3DDDIARG_CREATERESOURCE *A)
{
    UM_RESOURCE *r;
    UINT i, bits, block;

    (VOID)Device;
    Trace("CreateResource fmt %u pool %u flags %08x surf %u mip %u %ux%ux%u sys %p pitch %u source %u\r\n", A->Format, A->Pool, A->Flags.Value, A->SurfCount, A->MipLevels,
          A->pSurfList[0].Width, A->pSurfList[0].Height, A->pSurfList[0].Depth, A->pSurfList[0].pSysMem, A->pSurfList[0].SysMemPitch, A->VidPnSourceId);
    if (!FormatSize(A->Format, &bits, &block) || A->SurfCount == 0 || A->SurfCount > 4096)
        return E_INVALIDARG;
    r = Zero(FIELD_OFFSET(UM_RESOURCE, Surf) + (SIZE_T)A->SurfCount * sizeof(UM_SURFACE));
    if (!r)
        return E_OUTOFMEMORY;
    r->Runtime = A->hResource;
    r->Format = A->Format;
    r->Flags = A->Flags.Value;
    r->Count = A->SurfCount;
    r->Block = block;
    r->Bits = bits;
    for (i = 0; i < A->SurfCount; i++) {
        const D3DDDI_SURFACEINFO *in = &A->pSurfList[i];
        UM_SURFACE *s = &r->Surf[i];
        const UINT w = (in->Width + block - 1) / block, h = (max(in->Height, 1) + block - 1) / block;

        s->Width = in->Width;
        s->Height = max(in->Height, 1);
        s->Rows = h;
        if (in->pSysMem) {              /* the program's own memory */
            s->Depth = max(in->Depth, 1);
            s->Slice = in->SysMemSlicePitch;
            s->Mem = (UCHAR *)in->pSysMem;
            s->Pitch = in->SysMemPitch;
            s->Foreign = TRUE;
            continue;
        }
        s->Slice = 0;
        s->Pitch = (w * block * block * bits / 8 + 63) & ~63u;
        s->Depth = max(in->Depth, 1);
        s->Mem = Zero((SIZE_T)s->Pitch * h * s->Depth);
        if (!s->Mem) {
            while (i-- > 0) {
                if (!r->Surf[i].Foreign)
                    Drop(r->Surf[i].Mem);
            }
            Drop(r);
            return E_OUTOFMEMORY;
        }
    }
    A->hResource = r;
    return S_OK;
}

static HRESULT APIENTRY DestroyResource(HANDLE Device, HANDLE Resource)
{
    UM_RESOURCE *r = Resource;
    UINT i;

    (VOID)Device;
    for (i = 0; i < r->Count; i++) {
        if (!r->Surf[i].Foreign)
            Drop(r->Surf[i].Mem);
    }
    Drop(r);
    return S_OK;
}

static HRESULT APIENTRY Lock(HANDLE Device, D3DDDIARG_LOCK *A)
{
    UM_RESOURCE *r = A->hResource;
    UM_SURFACE *s;
    SIZE_T at = 0;

    (VOID)Device;
    if (A->SubResourceIndex >= r->Count)
        return E_INVALIDARG;
    s = &r->Surf[A->SubResourceIndex];
    if (A->Flags.RangeValid)
        at = A->Range.Offset;
    else if (A->Flags.AreaValid)
        at = (SIZE_T)(A->Area.top / r->Block) * s->Pitch + (SIZE_T)(A->Area.left / r->Block) * r->Block * r->Block * r->Bits / 8;
    else if (A->Flags.BoxValid)
        at = (SIZE_T)A->Box.Front * (s->Slice ? s->Slice : s->Pitch * s->Rows) + (SIZE_T)(A->Box.Top / r->Block) * s->Pitch +
             (SIZE_T)(A->Box.Left / r->Block) * r->Block * r->Block * r->Bits / 8;
    A->pSurfData = s->Mem + at;
    A->Pitch = s->Pitch;
    A->SlicePitch = s->Slice ? s->Slice : s->Pitch * s->Rows;
    Trace("Lock sub %u flags %08x\r\n", A->SubResourceIndex, A->Flags.Value);
    return S_OK;
}

static HRESULT APIENTRY Unlock(HANDLE Device, CONST D3DDDIARG_UNLOCK *A)
{
    (VOID)Device; (VOID)A;
    return S_OK;
}

/* a rectangle from one surface to another of the same format */
static VOID CopyArea(const UM_RESOURCE *D, UINT Ds, LONG X, LONG Y, const UM_RESOURCE *S, UINT Ss, const RECT *R)
{
    const UM_SURFACE *d = &D->Surf[Ds], *s = &S->Surf[Ss];
    const LONG b = (LONG)S->Block, size = b * b * (LONG)S->Bits / 8;
    LONG w = min(R->right, (LONG)s->Width) - R->left, h = min(R->bottom, (LONG)s->Height) - R->top, y;

    w = min(w, (LONG)d->Width - X);
    h = min(h, (LONG)d->Height - Y);
    if (w <= 0 || h <= 0 || D->Bits != S->Bits || D->Block != S->Block || R->left < 0 || R->top < 0 || X < 0 || Y < 0)
        return;
    for (y = 0; y < (h + b - 1) / b; y++)
        CopyMemory(d->Mem + (SIZE_T)(Y / b + y) * d->Pitch + (SIZE_T)(X / b) * size,
                   s->Mem + (SIZE_T)(R->top / b + y) * s->Pitch + (SIZE_T)(R->left / b) * size, (SIZE_T)((w + b - 1) / b) * size);
}

static HRESULT APIENTRY Blt(HANDLE Device, CONST D3DDDIARG_BLT *A)
{
    (VOID)Device;
    Trace("Blt sub %u (%ld,%ld,%ld,%ld) -> sub %u (%ld,%ld,%ld,%ld) flags %08x\r\n", A->SrcSubResourceIndex, A->SrcRect.left, A->SrcRect.top, A->SrcRect.right, A->SrcRect.bottom,
          A->DstSubResourceIndex, A->DstRect.left, A->DstRect.top, A->DstRect.right, A->DstRect.bottom, A->Flags.Value);
    CopyArea(A->hDstResource, A->DstSubResourceIndex, A->DstRect.left, A->DstRect.top, A->hSrcResource, A->SrcSubResourceIndex, &A->SrcRect);
    return S_OK;
}

static HRESULT APIENTRY TexBlt(HANDLE Device, CONST D3DDDIARG_TEXBLT *A)
{
    const UM_RESOURCE *d = A->hDstResource, *s = A->hSrcResource;
    UINT i;

    (VOID)Device;
    Trace("TexBlt %u -> %u levels, (%ld,%ld,%ld,%ld) to %ld,%ld\r\n", s->Count, d->Count, A->SrcRect.left, A->SrcRect.top, A->SrcRect.right, A->SrcRect.bottom, A->DstPoint.x, A->DstPoint.y);
    for (i = 0; i < min(d->Count, s->Count); i++) {
        RECT r;

        r.left = A->SrcRect.left >> i;
        r.top = A->SrcRect.top >> i;
        r.right = max(A->SrcRect.right >> i, r.left + 1);
        r.bottom = max(A->SrcRect.bottom >> i, r.top + 1);
        CopyArea(d, i, A->DstPoint.x >> i, A->DstPoint.y >> i, s, i, &r);
    }
    return S_OK;
}

static HRESULT APIENTRY BufBlt(HANDLE Device, CONST D3DDDIARG_BUFFERBLT *A)
{
    const UM_RESOURCE *d = A->hDstResource, *s = A->hSrcResource;
    const UINT n = A->SrcRange.Size;

    (VOID)Device;
    Trace("BufBlt %u+%u -> %u\r\n", A->SrcRange.Offset, n, A->Offset);
    if (A->SrcRange.Offset + (SIZE_T)n <= s->Surf[0].Width && A->Offset + (SIZE_T)n <= d->Surf[0].Width)
        CopyMemory(d->Surf[0].Mem + A->Offset, s->Surf[0].Mem + A->SrcRange.Offset, n);
    return S_OK;
}

static HRESULT APIENTRY VolBlt(HANDLE Device, CONST D3DDDIARG_VOLUMEBLT *A)
{
    (VOID)Device; (VOID)A;
    return E_NOTIMPL;                   /* no volume textures at this level */
}

/* ---- programs ---- */

static HRESULT Keep(CONST UINT *Code, UINT Bytes, HANDLE *Out)
{
    UM_SHADER *s = Zero(FIELD_OFFSET(UM_SHADER, Code) + (SIZE_T)Bytes);

    if (!s)
        return E_OUTOFMEMORY;
    s->Bytes = Bytes;
    CopyMemory(s->Code, Code, Bytes);
    *Out = s;
#ifdef UM_TRACE
    {
        UINT i;

        Trace("  shader %u bytes:", Bytes);
        for (i = 0; i < Bytes / 4 && i < 220; i++)
            Trace(" %08x", Code[i]);
        Trace("\r\n");
    }
#endif
    return S_OK;
}

static HRESULT APIENTRY CreateVertexShaderFunc(HANDLE Device, D3DDDIARG_CREATEVERTEXSHADERFUNC *A, CONST UINT *Code)
{
    (VOID)Device;
    return Keep(Code, A->Size, &A->ShaderHandle);
}

static HRESULT APIENTRY CreatePixelShader(HANDLE Device, D3DDDIARG_CREATEPIXELSHADER *A, CONST UINT *Code)
{
    (VOID)Device;
    return Keep(Code, A->CodeSize, &A->ShaderHandle);
}

static HRESULT APIENTRY CreateVertexShaderDecl(HANDLE Device, D3DDDIARG_CREATEVERTEXSHADERDECL *A, CONST D3DDDIVERTEXELEMENT *E)
{
    UINT i;

    (VOID)Device;
    for (i = 0; i < A->NumVertexElements; i++)
        Trace("  element stream %u offset %u type %u usage %u.%u\r\n", E[i].Stream, E[i].Offset, E[i].Type, E[i].Usage, E[i].UsageIndex);
    return Keep((CONST UINT *)E, A->NumVertexElements * sizeof(*E), &A->ShaderHandle);
}

static HRESULT APIENTRY DropShader(HANDLE Device, HANDLE Shader)
{
    (VOID)Device;
    Drop(Shader);
    return S_OK;
}

/* ---- questions about the progress ---- */

static HRESULT APIENTRY CreateQuery(HANDLE Device, D3DDDIARG_CREATEQUERY *A)
{
    UINT *q = Zero(sizeof(UINT));

    (VOID)Device;
    if (!q)
        return E_OUTOFMEMORY;
    *q = (UINT)A->QueryType;
    A->hQuery = q;
    Trace("CreateQuery type %u\r\n", *q);
    return S_OK;
}

static HRESULT APIENTRY DestroyQuery(HANDLE Device, HANDLE Query)
{
    (VOID)Device;
    Drop(Query);
    return S_OK;
}

static HRESULT APIENTRY GetQueryData(HANDLE Device, CONST D3DDDIARG_GETQUERYDATA *A)
{
    LARGE_INTEGER t;

    (VOID)Device;
    if (!A->pData)
        return S_OK;
    switch (*(UINT *)A->hQuery) {
    case D3DDDIQUERYTYPE_EVENT:
        *(BOOL *)A->pData = TRUE;
        break;
    case D3DDDIQUERYTYPE_TIMESTAMP:
        QueryPerformanceCounter(&t);
        *(UINT64 *)A->pData = (UINT64)t.QuadPart;
        break;
    case D3DDDIQUERYTYPE_TIMESTAMPFREQ:
        QueryPerformanceFrequency(&t);
        *(UINT64 *)A->pData = (UINT64)t.QuadPart;
        break;
    case D3DDDIQUERYTYPE_TIMESTAMPDISJOINT:
        *(BOOL *)A->pData = FALSE;
        break;
    default:
        *(UINT *)A->pData = 0;
        break;
    }
    return S_OK;
}

/* ---- the device ---- */

/* everything without a function of its own: remembered in the trace, accepted */
#ifdef UM_TRACE
#define X(i, n) static HRESULT APIENTRY Rest##i(HANDLE D, UINT64 A, UINT64 B, UINT64 C) { (VOID)D; Trace("%s %I64x %I64x %I64x\r\n", g_Name[i], A, B, C); return S_OK; }
#include "names.h"
#undef X
static PVOID const g_Rest[] = {
#define X(i, n) (PVOID)Rest##i,
#include "names.h"
#undef X
};
C_ASSERT(ARRAYSIZE(g_Rest) == NFUNC);
#else
static HRESULT APIENTRY Rest(HANDLE D)
{
    (VOID)D;
    return S_OK;
}
#endif

static HRESULT APIENTRY DestroyDevice(HANDLE Device)
{
    UM_DEVICE *d = Device;

    Trace("DestroyDevice\r\n");
    if (d->Context) {
        D3DDDICB_DESTROYCONTEXT c;

        c.hContext = d->Context;
        (VOID)d->Cb.pfnDestroyContextCb(d->Runtime, &c);
    }
    Drop(d);
    return S_OK;
}

static HRESULT APIENTRY CreateDevice(HANDLE Adapter, D3DDDIARG_CREATEDEVICE *A)
{
    D3DDDICB_CREATECONTEXT c;
    D3DDDI_DEVICEFUNCS *f = A->pDeviceFuncs;
    UM_DEVICE *d = Zero(sizeof(*d));
    HRESULT hr;
    UINT i;

    (VOID)Adapter;
    if (!d)
        return E_OUTOFMEMORY;
    d->Runtime = A->hDevice;
    d->Cb = *A->pCallbacks;
    ZeroMemory(&c, sizeof(c));
    hr = d->Cb.pfnCreateContextCb(d->Runtime, &c);
    Trace("CreateDevice interface %x version %x flags %x -> context %08lx, command buffer %p %u, lists %u %u\r\n", A->Interface, A->Version, A->Flags.Value, hr,
          c.pCommandBuffer, c.CommandBufferSize, c.AllocationListSize, c.PatchLocationListSize);
    if (FAILED(hr)) {
        Drop(d);
        return hr;
    }
    d->Context = c.hContext;
    for (i = 0; i < NFUNC; i++)
#ifdef UM_TRACE
        ((PVOID *)f)[i] = g_Rest[i];
#else
        ((PVOID *)f)[i] = (PVOID)Rest;
#endif
    /* newer forms that this driver does not have: Windows then uses the old ones */
    f->pfnVolBlt1 = NULL;
    f->pfnBufBlt1 = NULL;
    f->pfnTexBlt1 = NULL;
    f->pfnCreateResource2 = NULL;
    f->pfnCheckMultiPlaneOverlaySupport = NULL;
    f->pfnPresentMultiPlaneOverlay = NULL;
    f->pfnCreateResource = CreateResource;
    f->pfnDestroyResource = DestroyResource;
    f->pfnLock = Lock;
    f->pfnUnlock = Unlock;
    f->pfnBlt = Blt;
    f->pfnTexBlt = TexBlt;
    f->pfnBufBlt = BufBlt;
    f->pfnVolBlt = VolBlt;
    f->pfnCreateVertexShaderFunc = CreateVertexShaderFunc;
    f->pfnDeleteVertexShaderFunc = DropShader;
    f->pfnCreateVertexShaderDecl = CreateVertexShaderDecl;
    f->pfnDeleteVertexShaderDecl = DropShader;
    f->pfnCreatePixelShader = CreatePixelShader;
    f->pfnDeletePixelShader = DropShader;
    f->pfnCreateQuery = CreateQuery;
    f->pfnDestroyQuery = DestroyQuery;
    f->pfnGetQueryData = GetQueryData;
    f->pfnDestroyDevice = DestroyDevice;
    A->hDevice = d;
    return S_OK;
}

static HRESULT APIENTRY CloseAdapter(HANDLE Adapter)
{
    Trace("CloseAdapter\r\n");
    Drop(Adapter);
    return S_OK;
}

HRESULT APIENTRY OpenAdapter(D3DDDIARG_OPENADAPTER *A)
{
    UM_ADAPTER *a = Zero(sizeof(*a));

    Trace("OpenAdapter interface %x version %x\r\n", A->Interface, A->Version);
    if (!a)
        return E_OUTOFMEMORY;
    a->Runtime = A->hAdapter;
    A->hAdapter = a;
    A->pAdapterFuncs->pfnGetCaps = GetCaps;
    A->pAdapterFuncs->pfnCreateDevice = CreateDevice;
    A->pAdapterFuncs->pfnCloseAdapter = CloseAdapter;
    A->DriverVersion = D3D_UMD_INTERFACE_VERSION;
    return S_OK;
}

BOOL WINAPI DllMain(HINSTANCE Dll, DWORD Reason, LPVOID Reserved)
{
    (VOID)Reserved;
    if (Reason == DLL_PROCESS_ATTACH)
        (VOID)DisableThreadLibraryCalls(Dll);
    return TRUE;
}

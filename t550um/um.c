/*
 * um.c - t550um.dll, the Direct3D part of the SM-T550 graphics driver (user mode)
 *
 * Windows' Direct3D 11 reaches chips of this class through its own layer for feature level 9 (up to 9.3)
 * (d3d10level9.dll), which talks to a Direct3D 9 driver: this file. It keeps textures and buffers, translates the
 * small programs of Direct3D (shader model 2) for the Adreno 306 and sends the work to t550disp.sys.
 *
 * Textures and pictures live in graphics memory, one allocation each. Jobs are collected and sent together; whatever
 * the chip cannot do yet, the processor does in the same memory after the chip is done with it.
 *
 * Two builds: t550um.dll for ARM64 programs (System32) and t550um32.dll for normal PC programs (x86, SysWOW64); the jobs
 * for the driver look the same in both.
 *
 * This file: resources, copies, clearing, showing. um3d.c: drawing. sm2.c, sm1.c: the translator.
 */
#define D3D_UMD_INTERFACE_VERSION D3D_UMD_INTERFACE_VERSION_WIN8
#include <windows.h>
#include <d3d9types.h>
#include <d3d9caps.h>
#include <d3dumddi.h>
#include "../common/t550gpu.h"
#include "um.h"
#include "look.h"

#define NFUNC (sizeof(D3DDDI_DEVICEFUNCS) / sizeof(void *))

/* ---- trace: what Windows calls (test builds only) ---- */

#ifdef UM_TRACE
VOID UmTrace(PCSTR Format, ...)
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
#define X(i, n, p) #n,
#include "names.h"
#undef X
};
#endif

PVOID UmZero(SIZE_T Bytes)
{
    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, Bytes);
}

VOID UmDrop(PVOID P)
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
    /* only for feature level 9.2 and 9.3 */
    {D3DDDIFMT_L16, T_TEX, 16, 1},
    {D3DDDIFMT_A16B16G16R16, T_TEX | T_RT | FORMATOP_AUTOGENMIPMAP | FORMATOP_NOALPHABLEND, 64, 1},
    {D3DDDIFMT_R32F, T_TEX | T_RT | FORMATOP_AUTOGENMIPMAP | FORMATOP_NOALPHABLEND | FORMATOP_NOFILTER, 32, 1},
    {D3DDDIFMT_G32R32F, T_TEX | T_RT | FORMATOP_AUTOGENMIPMAP | FORMATOP_NOALPHABLEND | FORMATOP_NOFILTER, 64, 1},
    {D3DDDIFMT_A32B32G32R32F, T_TEX | T_RT | FORMATOP_AUTOGENMIPMAP | FORMATOP_NOALPHABLEND | FORMATOP_NOFILTER, 128, 1},
    /* only for Direct3D 9 itself: Direct3D 11 has no names for them */
    {D3DDDIFMT_X1R5G5B5, T_TEX, 16, 1},
    {D3DDDIFMT_X4R4G4B4, T_TEX, 16, 1},
};
#define LATE_FORMATS 5
#define OLD_FORMATS  2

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

/* Low: feature level 9.1 and no more. Old: for Direct3D 9 itself, whose rules (IsD3DHALSupported in d3d9.dll) are others than those of the level 9 layer */
static VOID Caps9(D3DCAPS9 *c, BOOL Low, BOOL Old)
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
        D3DPMISCCAPS_CLIPTLVERTS | D3DPMISCCAPS_TSSARGTEMP | D3DPMISCCAPS_BLENDOP | D3DPMISCCAPS_SEPARATEALPHABLEND | D3DPMISCCAPS_POSTBLENDSRGBCONVERT |
        D3DPMISCCAPS_INDEPENDENTWRITEMASKS | D3DPMISCCAPS_MRTPOSTPIXELSHADERBLENDING;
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
    c->TextureAddressCaps = c->VolumeTextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR | D3DPTADDRESSCAPS_CLAMP | D3DPTADDRESSCAPS_BORDER | D3DPTADDRESSCAPS_INDEPENDENTUV |
        D3DPTADDRESSCAPS_MIRRORONCE;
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
    c->VertexShaderVersion = D3DVS_VERSION(3, 0);       /* Windows wants this number for feature level 9.3; its programs are 2.x */
    c->PixelShaderVersion = D3DPS_VERSION(2, 0);
    c->MaxVertexShaderConst = 256;
    c->PixelShader1xMaxValue = 1e10f;
    c->DevCaps2 = D3DDEVCAPS2_STREAMOFFSET | D3DDEVCAPS2_CAN_STRETCHRECT_FROM_TEXTURES | D3DDEVCAPS2_VERTEXELEMENTSCANSHARESTREAMOFFSET;
    c->NumberOfAdaptersInGroup = 1;
    c->DeclTypes = D3DDTCAPS_UBYTE4 | D3DDTCAPS_UBYTE4N | D3DDTCAPS_SHORT2N | D3DDTCAPS_SHORT4N | D3DDTCAPS_USHORT2N | D3DDTCAPS_USHORT4N | D3DDTCAPS_FLOAT16_2 | D3DDTCAPS_FLOAT16_4;
    c->NumSimultaneousRTs = T550_TARGETS;
    c->VS20Caps.Caps = D3DVS20CAPS_PREDICATION;
    c->VS20Caps.DynamicFlowControlDepth = 24;
    c->VS20Caps.StaticFlowControlDepth = 1;
    c->VS20Caps.NumTemps = 32;
    c->PS20Caps.Caps = D3DPS20CAPS_ARBITRARYSWIZZLE | D3DPS20CAPS_GRADIENTINSTRUCTIONS | D3DPS20CAPS_NODEPENDENTREADLIMIT | D3DPS20CAPS_NOTEXINSTRUCTIONLIMIT;
    c->PS20Caps.NumTemps = 32;
    c->PS20Caps.NumInstructionSlots = 512;
    c->MaxVertexShader30InstructionSlots = 512;
    c->VertexTextureFilterCaps = 0;
    c->MaxVShaderInstructionsExecuted = c->MaxPShaderInstructionsExecuted = 65535;
    if (Old) {                          /* shader model 3; Windows turns light, fog and texture stages of old games into programs by itself */
        c->PrimitiveMiscCaps |= 0x2000 /* D3DPMISCCAPS_FOGINFVF */ | D3DPMISCCAPS_CLIPPLANESCALEDPOINTS | D3DPMISCCAPS_PERSTAGECONSTANT;
        c->RasterCaps |= D3DPRASTERCAPS_FOGVERTEX | D3DPRASTERCAPS_FOGTABLE | D3DPRASTERCAPS_ZFOG | D3DPRASTERCAPS_WFOG | D3DPRASTERCAPS_FOGRANGE | D3DPRASTERCAPS_COLORPERSPECTIVE;
        c->TextureOpCaps = 0x03FEFFFF;                  /* everything but D3DTOP_PREMODULATE */
        c->VertexProcessingCaps = D3DVTXPCAPS_TEXGEN | D3DVTXPCAPS_MATERIALSOURCE7 | D3DVTXPCAPS_DIRECTIONALLIGHTS | D3DVTXPCAPS_POSITIONALLIGHTS | D3DVTXPCAPS_LOCALVIEWER |
            D3DVTXPCAPS_TEXGEN_SPHEREMAP;
        c->MaxActiveLights = 8;
        c->MaxUserClipPlanes = T550_PLANES;
        c->MaxVertexBlendMatrices = 4;
        c->MaxVertexBlendMatrixIndex = 8;
        /* model 3 needs these bits; that there are no such textures yet is said by the list of formats */
        c->TextureCaps |= D3DPTEXTURECAPS_TEXREPEATNOTSCALEDBYSIZE;
        c->VertexTextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MAGFPOINT;
        c->SrcBlendCaps |= D3DPBLENDCAPS_BOTHSRCALPHA | D3DPBLENDCAPS_BOTHINVSRCALPHA;
        c->VertexShaderVersion = D3DVS_VERSION(3, 0);
        c->PixelShaderVersion = D3DPS_VERSION(3, 0);
        c->VS20Caps.StaticFlowControlDepth = 4;
        c->PS20Caps.Caps |= D3DPS20CAPS_PREDICATION;
        c->PS20Caps.DynamicFlowControlDepth = 24;
        c->PS20Caps.StaticFlowControlDepth = 4;
        c->MaxVertexShader30InstructionSlots = c->MaxPixelShader30InstructionSlots = 512;
    }
    if (Low) {
        c->PrimitiveMiscCaps &= ~(DWORD)(D3DPMISCCAPS_INDEPENDENTWRITEMASKS | D3DPMISCCAPS_MRTPOSTPIXELSHADERBLENDING);
        c->TextureAddressCaps &= ~(DWORD)D3DPTADDRESSCAPS_MIRRORONCE;
        c->VolumeTextureAddressCaps &= ~(DWORD)D3DPTADDRESSCAPS_MIRRORONCE;
        c->VertexShaderVersion = D3DVS_VERSION(2, 0);
        c->NumSimultaneousRTs = 1;
        ZeroMemory(&c->VS20Caps, sizeof(c->VS20Caps));
        ZeroMemory(&c->PS20Caps, sizeof(c->PS20Caps));
        c->VS20Caps.NumTemps = c->PS20Caps.NumTemps = 12;
        c->PS20Caps.NumInstructionSlots = 96;
        c->MaxVertexShader30InstructionSlots = 0;
    }
}

static volatile LONG g_Devices;
#define D_SHOWS(d) (++(d)->Stat.Shows)

static const UINT g_Query[] = {D3DDDIQUERYTYPE_EVENT, D3DDDIQUERYTYPE_OCCLUSION, D3DDDIQUERYTYPE_TIMESTAMP, D3DDDIQUERYTYPE_TIMESTAMPDISJOINT, D3DDDIQUERYTYPE_TIMESTAMPFREQ};

static HRESULT APIENTRY GetCaps(HANDLE Adapter, CONST D3DDDIARG_GETCAPS *A)
{
    const BOOL low = ((UM_ADAPTER *)Adapter)->Level < 0x9300, old = ((UM_ADAPTER *)Adapter)->Old;
    const UINT formats = ARRAYSIZE(g_Format) - (old ? 0 : low ? LATE_FORMATS + OLD_FORMATS : OLD_FORMATS);
    HRESULT hr = S_OK;
    UINT i;

    switch (A->Type) {
    case D3DDDICAPS_GETD3D9CAPS:
        if (A->DataSize < sizeof(D3DCAPS9))
            hr = E_INVALIDARG;
        else
            Caps9(A->pData, low && !old, old);
        break;
    case D3DDDICAPS_GETFORMATCOUNT:
        *(UINT *)A->pData = formats;
        break;
    case D3DDDICAPS_GETFORMATDATA:
        for (i = 0; i < formats && (i + 1) * sizeof(FORMATOP) <= A->DataSize; i++) {
            FORMATOP *f = (FORMATOP *)A->pData + i;

            ZeroMemory(f, sizeof(*f));
            f->Format = (D3DDDIFORMAT)g_Format[i].Format;
            f->Operations = g_Format[i].Ops;
            if (old)                    /* no volume textures yet; a depth buffer that is read would have to compare by itself */
                f->Operations &= ~(DWORD)(FORMATOP_VOLUMETEXTURE | (f->Operations & FORMATOP_ZSTENCIL ? FORMATOP_TEXTURE : 0));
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

/* ---- sending jobs ---- */

static VOID DropPrivate(UM_DEVICE *D, UM_RESOURCE *R);
static VOID Unmap(UM_DEVICE *D, UM_RESOURCE *R);

HRESULT UmSend(UM_DEVICE *D)
{
    D3DDDICB_RENDER c;
    HRESULT hr;
    UINT i;

    if (D->CmdUsed == 0)
        return S_OK;
    for (i = 0; i < UM_UPLOADS; i++) {              /* no job may use a surface that is still mapped */
        if (D->Up[i].R)
            Unmap(D, D->Up[i].R);
    }
    ZeroMemory(&c, sizeof(c));
    c.CommandLength = D->CmdUsed;
    c.NumAllocations = D->ListUsed;
    c.hContext = D->Context;
    hr = D->Cb.pfnRenderCb(D->Runtime, &c);
    Trace("send: %u jobs, %u bytes, %u allocations -> %08lx\r\n", D->Cmds, D->CmdUsed, D->ListUsed, hr);
    if (FAILED(hr)) {
        D->Stat.SendErrors++;
        D->Stat.LastError = (UINT)hr;
    }
    D->CmdUsed = D->Cmds = D->Items = D->ListUsed = 0;
    if (++D->Buffer == 0)
        D->Buffer = 1;
    if (SUCCEEDED(hr)) {                /* Windows gives new buffers for the next jobs */
        D->Cmd = c.pNewCommandBuffer;
        D->CmdSize = c.NewCommandBufferSize;
        D->List = c.pNewAllocationList;
        D->ListSize = c.NewAllocationListSize;
        D->Patch = c.pNewPatchLocationList;
        D->PatchSize = c.NewPatchLocationListSize;
    }
    if ((D->Buffer & 127) == 0) {
        for (i = 0; i < UM_UPLOADS; i++) {
            if (D->Up[i].R && D->Buffer - D->Up[i].Last > UM_UPLOAD_KEEP) {
                DropPrivate(D, D->Up[i].R);
                D->Up[i].R = NULL;
            }
        }
    }
    return hr;
}

VOID UmTell(UM_DEVICE *D)
{
    D3DDDICB_ESCAPE e;

    ZeroMemory(&e, sizeof(e));
    e.pPrivateDriverData = &D->Stat;
    e.PrivateDriverDataSize = sizeof(D->Stat);
    (VOID)D->Cb.pfnEscapeCb(D->Adapter, &e);
}

VOID UmEscape(UM_DEVICE *D, PVOID Data, UINT Bytes)
{
    D3DDDICB_ESCAPE e;
    HRESULT hr;

    ZeroMemory(&e, sizeof(e));
    e.pPrivateDriverData = Data;
    e.PrivateDriverDataSize = Bytes;
    hr = D->Cb.pfnEscapeCb(D->Adapter, &e);
    Trace("escape %u bytes -> %08lx\r\n", Bytes, hr);
    (VOID)hr;
}

VOID UmTellBad(UM_DEVICE *D, const UINT *Code, UINT Words, UINT Error)
{
    static volatile LONG once;
    T550_BAD *b;

    if (InterlockedExchange(&once, 1))  /* one is enough to find the reason */
        return;
    b = UmZero(sizeof(*b));
    if (!b)
        return;
    b->Magic = T550_BAD_MAGIC;
    b->Error = Error;
    b->Words = Words;
    CopyMemory(b->Name, D->Stat.Name, sizeof(b->Name));
    CopyMemory(b->Token, Code, min(Words, T550_BAD_WORDS) * sizeof(UINT));
    UmEscape(D, b, sizeof(*b));
    UmDrop(b);
}

BOOL UmRoom(UM_DEVICE *D, UINT Bytes, UINT Jobs, UINT Items, UINT Allocations)
{
#define FITS (D->Cmds + Jobs <= T550_CMDS_MAX && D->Items + Items <= T550_ITEMS_MAX && D->CmdUsed + Bytes <= D->CmdSize && D->ListUsed + Allocations <= D->ListSize)
    if (!FITS)
        (VOID)UmSend(D);
    return FITS;
#undef FITS
}

/* the next job; there has to be room for it */
PVOID UmJob(UM_DEVICE *D, UINT Kind, UINT Bytes)
{
    T550_CMD *c = (T550_CMD *)(D->Cmd + D->CmdUsed);

    ZeroMemory(c, Bytes);
    c->Kind = Kind;
    c->Size = Bytes;
    D->CmdUsed += Bytes;
    D->Cmds++;
    return c;
}

static PVOID Job(UM_DEVICE *D, UINT Kind, UINT Bytes)
{
    return UmRoom(D, Bytes, 1, 0, 2) ? UmJob(D, Kind, Bytes) : NULL;
}

/* the place of an allocation in the list of the current buffer */
UINT UmListed(UM_DEVICE *D, const UM_RESOURCE *R, BOOL Write)
{
    UINT i;

    for (i = 0; i < D->ListUsed && D->List[i].hAllocation != R->Alloc; i++) {
    }
    if (i == D->ListUsed) {
        D->List[i].hAllocation = R->Alloc;
        D->List[i].Value = 0;
        D->ListUsed++;
    }
    if (Write) {
        D->List[i].WriteOperation = 1;
        ((UM_RESOURCE *)R)->TwinState = TWIN_OFF;
    }
    return i;
}

static BOOL Waiting(const UM_DEVICE *D, const UM_RESOURCE *R)
{
    UINT i;

    for (i = 0; i < D->ListUsed; i++) {
        if (D->List[i].hAllocation == R->Alloc)
            return TRUE;
    }
    return FALSE;
}

/* ---- textures and buffers ---- */

/* bytes in one line of blocks that starts at the left edge */
static UINT LineBytes(const UM_RESOURCE *R, UINT Width)
{
    return (Width + R->Block - 1) / R->Block * R->Block * R->Block * R->Bits / 8;
}

/* the driver's number of the surface that Windows calls Sub */
static UINT Surface(const UM_RESOURCE *R, UINT Sub)
{
    return R->Auto ? Sub * R->Levels : Sub;
}

static HRESULT APIENTRY CreateResource(HANDLE Device, D3DDDIARG_CREATERESOURCE *A)
{
    UM_DEVICE *d = Device;
    UM_RESOURCE *r;
    UINT64 total = 0;
    UINT i, bits, block, count, levels;
    BOOL own;

    Trace("CreateResource fmt %u pool %u flags %08x surf %u mip %u %ux%ux%u sys %p pitch %u source %u rotation %u\r\n", A->Format, A->Pool, A->Flags.Value, A->SurfCount, A->MipLevels,
          A->pSurfList[0].Width, A->pSurfList[0].Height, A->pSurfList[0].Depth, A->pSurfList[0].pSysMem, A->pSurfList[0].SysMemPitch, A->VidPnSourceId, (UINT)A->Rotation);
    if (!FormatSize(A->Format, &bits, &block) || A->SurfCount == 0 || A->SurfCount > 4096)
        return E_INVALIDARG;
    count = A->SurfCount;
    levels = A->Flags.CubeMap ? max(count / 6, 1) : count;
    own = d->Old && A->Flags.AutogenMipmap && A->Flags.Texture && levels == 1 && A->Pool != D3DDDIPOOL_SYSTEMMEM && !A->pSurfList[0].pSysMem && !A->Flags.SharedResource && !A->Flags.Primary && block == 1;
    if (own) {                          /* down to one pixel */
        while (max(A->pSurfList[0].Width, A->pSurfList[0].Height) >> levels != 0)
            levels++;
        count *= levels;
    }
    r = UmZero(FIELD_OFFSET(UM_RESOURCE, Surf) + (SIZE_T)count * sizeof(UM_SURFACE));
    if (!r)
        return E_OUTOFMEMORY;
    r->Runtime = A->hResource;
    r->Format = A->Format;
    r->Flags = A->Flags.Value;
    r->Count = count;
    r->Block = block;
    r->Bits = bits;
    r->Levels = levels;
    r->Auto = own;
    for (i = 0; i < count; i++) {
        const D3DDDI_SURFACEINFO *in = &A->pSurfList[own ? i / levels : i];
        const UINT down = own ? i % levels : 0;
        UM_SURFACE *s = &r->Surf[i];

        s->Width = max(in->Width >> down, 1);
        s->Height = max(in->Height >> down, 1);
        s->Depth = max(in->Depth, 1);
        s->Rows = (s->Height + block - 1) / block;
        if (in->pSysMem) {              /* the program's own memory */
            s->Mem = (UCHAR *)in->pSysMem;
            s->Pitch = in->SysMemPitch;
            s->Slice = in->SysMemSlicePitch;
        }
    }
    /* the order in memory: level by level, because the chip finds the sides of a cube by itself inside each one */
    for (i = 0; i < count; i++) {
        const UINT sides = count / r->Levels, level = i / sides, side = i % sides, unit = block * block * bits / 8;
        UM_SURFACE *s = &r->Surf[side * r->Levels + level];

        if (s->Mem)
            continue;
        s->Pitch = level == 0 ? T550_PITCH(LineBytes(r, s->Width), unit) : T550_LEVEL_PITCH(r->Surf[0].Mem ? LineBytes(r, r->Surf[0].Width) : r->Surf[0].Pitch, level, unit);
        s->Offset = (UINT)total;
        total += (UINT64)s->Pitch * s->Rows * s->Depth;
        if (side + 1 == sides)
            total = T550_SURF(total);
        if (total > 0x7FFFFFFF) {
            UmDrop(r);
            return E_OUTOFMEMORY;
        }
    }
    r->Bytes = (UINT)total;
    /* corners and indices stay in ordinary memory: every drawing job brings along what it needs (um3d.c) */
    if (total != 0 && (A->Pool == D3DDDIPOOL_SYSTEMMEM || A->Flags.VertexBuffer || A->Flags.IndexBuffer)) {
        r->Own = UmZero((SIZE_T)total);
        if (!r->Own) {
            UmDrop(r);
            return E_OUTOFMEMORY;
        }
        for (i = 0; i < r->Count; i++) {
            if (!r->Surf[i].Mem)
                r->Surf[i].Mem = r->Own + r->Surf[i].Offset;
        }
    } else if (total != 0) {
        T550_ALLOC_INFO info;
        D3DDDI_ALLOCATIONINFO a;
        D3DDDICB_ALLOCATE c;
        HRESULT hr;

        ZeroMemory(&info, sizeof(info));
        info.Magic = T550_ALLOC_MAGIC;
        info.Kind = A->Flags.Primary ? T550_ALLOC_PRIMARY : T550_ALLOC_OWN;
        info.Width = r->Surf[0].Width;
        info.Height = r->Surf[0].Height;
        info.Pitch = r->Surf[0].Pitch;
        info.Format = A->Format;
        info.Rotation = A->Flags.Primary ? (UINT)A->Rotation : 0;
        info.Shared = A->Flags.SharedResource != 0;
        info.Bytes = (total + 4095) & ~4095ull;
        ZeroMemory(&a, sizeof(a));
        a.pPrivateDriverData = &info;
        a.PrivateDriverDataSize = sizeof(info);
        a.VidPnSourceId = A->VidPnSourceId;
        a.Flags.Primary = A->Flags.Primary;
        ZeroMemory(&c, sizeof(c));
        c.hResource = A->hResource;
        c.NumAllocations = 1;
        c.pAllocationInfo = &a;
        hr = d->Cb.pfnAllocateCb(d->Runtime, &c);
        Trace("  allocate %u bytes -> %08lx, handle %x\r\n", (UINT)info.Bytes, hr, a.hAllocation);
        if (FAILED(hr)) {
            UmDrop(r);
            return hr;
        }
        r->Alloc = a.hAllocation;
        r->Far = info.Shared != 0;
    }
    A->hResource = r;
    return S_OK;
}

/* a picture shared by another program or made by Windows itself */
static HRESULT APIENTRY OpenResource(HANDLE Device, D3DDDIARG_OPENRESOURCE *A)
{
    T550_ALLOC_INFO info;
    UM_RESOURCE *r;
    UINT bits, block;

    (VOID)Device;
    Trace("OpenResource %u allocations, private %u bytes\r\n", A->NumAllocations, A->pOpenAllocationInfo[0].PrivateDriverDataSize);
    if (A->NumAllocations != 1 || A->pOpenAllocationInfo[0].PrivateDriverDataSize < sizeof(info))
        return E_INVALIDARG;
    CopyMemory(&info, A->pOpenAllocationInfo[0].pPrivateDriverData, sizeof(info));
    if (info.Magic != T550_ALLOC_MAGIC || !FormatSize(info.Format, &bits, &block))
        return E_INVALIDARG;
    r = UmZero(sizeof(*r));
    if (!r)
        return E_OUTOFMEMORY;
    r->Runtime = A->hResource;
    r->Format = info.Format;
    r->Bits = bits;
    r->Block = block;
    r->Count = r->Levels = 1;
    r->Bytes = (UINT)info.Bytes;
    r->Alloc = A->pOpenAllocationInfo[0].hAllocation;
    r->Opened = TRUE;
    r->Far = info.Shared != 0;
    r->Surf[0].Width = info.Width;
    r->Surf[0].Height = info.Height;
    r->Surf[0].Depth = 1;
    r->Surf[0].Rows = (info.Height + block - 1) / block;
    r->Surf[0].Pitch = info.Pitch;
    A->hResource = r;
    return S_OK;
}

static HRESULT APIENTRY DestroyResource(HANDLE Device, HANDLE Resource)
{
    UM_DEVICE *d = Device;
    UM_RESOURCE *r = Resource;

    UmForget(d, r);
    if (r->Alloc && Waiting(d, r))
        (VOID)UmSend(d);
    DropPrivate(d, r->Near);
    if (r->Alloc && !r->Opened) {
        D3DDDICB_DEALLOCATE c;

        ZeroMemory(&c, sizeof(c));
        c.hResource = r->Runtime;
        (VOID)d->Cb.pfnDeallocateCb(d->Runtime, &c);
    }
    UmDrop(r->Own);
    UmDrop(r->Twin);
    UmDrop(r);
    return S_OK;
}

/* an allocation of our own that belongs to no resource of Direct3D: Count surfaces of 128 bytes, or one of Bytes */
static UM_RESOURCE *Private(UM_DEVICE *D, UINT Bytes, UINT Count)
{
    T550_ALLOC_INFO info;
    D3DDDI_ALLOCATIONINFO a;
    D3DDDICB_ALLOCATE c;
    UM_RESOURCE *r = UmZero(FIELD_OFFSET(UM_RESOURCE, Surf) + (SIZE_T)Count * sizeof(UM_SURFACE));

    if (!r)
        return NULL;
    r->Format = D3DDDIFMT_X8R8G8B8;
    r->Bits = 32;
    r->Block = r->Levels = 1;
    r->Count = Count;
    r->Bytes = (Bytes + 4095) & ~4095u;
    ZeroMemory(&info, sizeof(info));
    info.Magic = T550_ALLOC_MAGIC;
    info.Kind = T550_ALLOC_OWN;
    info.Width = info.Height = 1;
    info.Pitch = 128;
    info.Format = r->Format;
    info.Bytes = r->Bytes;
    ZeroMemory(&a, sizeof(a));
    a.pPrivateDriverData = &info;
    a.PrivateDriverDataSize = sizeof(info);
    ZeroMemory(&c, sizeof(c));
    c.NumAllocations = 1;
    c.pAllocationInfo = &a;
    if (FAILED(D->Cb.pfnAllocateCb(D->Runtime, &c))) {
        UmDrop(r);
        return NULL;
    }
    r->Alloc = a.hAllocation;
    return r;
}

static VOID DropPrivate(UM_DEVICE *D, UM_RESOURCE *R)
{
    D3DDDICB_DEALLOCATE c;

    if (!R)
        return;
    while (R->Locks != 0)
        Unmap(D, R);
    if (Waiting(D, R))
        (VOID)UmSend(D);
    ZeroMemory(&c, sizeof(c));
    c.NumAllocations = 1;
    c.HandleList = &R->Alloc;
    (VOID)D->Cb.pfnDeallocateCb(D->Runtime, &c);
    UmDrop(R);
}

/* a whole allocation into another one of the same size, by the chip */
static HRESULT CopyAll(UM_DEVICE *D, const UM_RESOURCE *To, const UM_RESOURCE *From, UINT Bytes)
{
    const UINT rows = (Bytes + 4095) / 4096;
    UINT at;

    for (at = 0; at < rows; at += 4096) {
        T550_CMD_COPY_DATA *c = Job(D, T550_CMD_COPY, sizeof(*c));

        if (!c)
            return E_OUTOFMEMORY;
        c->Src.Index = UmListed(D, From, FALSE);
        c->Dst.Index = UmListed(D, To, TRUE);
        c->Src.Offset = c->Dst.Offset = at * 4096;
        c->Src.Pitch = c->Dst.Pitch = 4096;
        c->Src.Width = c->Dst.Width = 1024;
        c->Src.Height = c->Dst.Height = min(rows - at, 4096);
        c->SrcRect.Right = c->DstRect.Right = 1024;
        c->SrcRect.Bottom = c->DstRect.Bottom = (int)c->Src.Height;
    }
    return S_OK;
}

/* the processor's view of a resource; several at a time are counted */
static HRESULT Map(UM_DEVICE *D, UM_RESOURCE *R, D3DDDI_LOCKFLAGS F)
{
    D3DDDICB_LOCK c;
    HRESULT hr;

    if (!F.ReadOnly)
        R->TwinState = TWIN_OFF;
    if (!R->Alloc || R->Locks > 0) {
        R->Locks++;
        R->Changed |= !F.ReadOnly;
        return S_OK;
    }
    if (R->Far) {
        D3DDDI_LOCKFLAGS f;

        if (!R->Near)
            R->Near = Private(D, R->Bytes, 1);
        if (!R->Near)
            return E_OUTOFMEMORY;
        hr = CopyAll(D, R->Near, R, R->Bytes);
        f.Value = 0;
        f.ReadOnly = F.ReadOnly;
        if (SUCCEEDED(hr))
            hr = Map(D, R->Near, f);
        if (FAILED(hr))
            return hr;
        R->Map = R->Near->Map;
        R->Changed = !F.ReadOnly;
        R->Locks = 1;
        return S_OK;
    }
    if (!F.NoOverwrite && Waiting(D, R)) {
        hr = UmSend(D);
        if (FAILED(hr))
            return hr;
    }
    ZeroMemory(&c, sizeof(c));
    c.hAllocation = R->Alloc;
    c.Flags.LockEntire = 1;
    c.Flags.ReadOnly = F.ReadOnly;
    c.Flags.WriteOnly = F.WriteOnly;
    c.Flags.DonotWait = F.DoNotWait;
    c.Flags.IgnoreSync = F.NoOverwrite;
    hr = D->Cb.pfnLockCb(D->Runtime, &c);
    if (FAILED(hr))
        return hr;
    R->Map = c.pData;
    R->Locks = 1;
    return S_OK;
}

static VOID Unmap(UM_DEVICE *D, UM_RESOURCE *R)
{
    D3DDDICB_UNLOCK c;

    if (R->Locks == 0 || --R->Locks > 0 || !R->Alloc)
        return;
    if (R->Far) {
        Unmap(D, R->Near);
        R->Map = NULL;
        if (R->Changed)
            (VOID)CopyAll(D, R, R->Near, R->Bytes);
        R->Changed = FALSE;
        return;
    }
    c.NumAllocations = 1;
    c.phAllocations = &R->Alloc;
    (VOID)D->Cb.pfnUnlockCb(D->Runtime, &c);
    R->Map = NULL;
}

static UCHAR *At(const UM_RESOURCE *R, UINT Sub)
{
    return R->Surf[Sub].Mem ? R->Surf[Sub].Mem : R->Map + R->Surf[Sub].Offset;
}

/* only for the report */
BOOL UmPeek(UM_DEVICE *D, UM_RESOURCE *R, UINT Sub, UM_SEE *See, PVOID Context)
{
    D3DDDI_LOCKFLAGS f;

    f.Value = 0;
    f.ReadOnly = 1;
    if (!R || Sub >= R->Count || FAILED(Map(D, R, f)))
        return FALSE;
    See(Context, At(R, Sub), &R->Surf[Sub]);
    Unmap(D, R);
    return TRUE;
}

static HRESULT APIENTRY Lock(HANDLE Device, D3DDDIARG_LOCK *A)
{
    UM_DEVICE *d = Device;
    UM_RESOURCE *r = A->hResource;
    const UM_SURFACE *s;
    SIZE_T at = 0, slice;
    HRESULT hr;
    UINT sub;

    if (A->SubResourceIndex >= r->Count || (sub = Surface(r, A->SubResourceIndex)) >= r->Count)
        return E_INVALIDARG;
    s = &r->Surf[sub];
    if (!A->Flags.ReadOnly)
        r->Stale = r->Auto;
    slice = s->Slice ? s->Slice : (SIZE_T)s->Pitch * s->Rows;
    if (A->Flags.RangeValid)
        at = A->Range.Offset;
    else if (A->Flags.AreaValid)
        at = (SIZE_T)(A->Area.top / r->Block) * s->Pitch + LineBytes(r, A->Area.left);
    else if (A->Flags.BoxValid)
        at = A->Box.Front * slice + (SIZE_T)(A->Box.Top / r->Block) * s->Pitch + LineBytes(r, A->Box.Left);
    hr = A->Flags.NotifyOnly ? S_OK : Map(d, r, A->Flags);
    Trace("Lock sub %u flags %08x -> %08lx\r\n", A->SubResourceIndex, A->Flags.Value, hr);
    if (FAILED(hr))
        return hr;
    A->pSurfData = A->Flags.NotifyOnly && !s->Mem ? NULL : At(r, sub) + at;
    A->Pitch = s->Pitch;
    A->SlicePitch = (UINT)slice;
    return S_OK;
}

static HRESULT APIENTRY Unlock(HANDLE Device, CONST D3DDDIARG_UNLOCK *A)
{
    if (!A->Flags.NotifyOnly)
        Unmap(Device, A->hResource);
    return S_OK;
}

/* without waiting: not possible here, then Windows waits for the thread that draws and asks Lock */
static HRESULT APIENTRY LockAsync(HANDLE Device, D3DDDIARG_LOCKASYNC *A)
{
    (VOID)Device;
    (VOID)A;
    return E_NOTIMPL;
}

/* a surface as the kernel part sees it: 4 bytes per pixel, whatever they mean */
static VOID Pic(UM_DEVICE *D, const UM_RESOURCE *R, UINT Sub, BOOL Write, T550_PIC *P)
{
    const UM_SURFACE *s = &R->Surf[Sub];

    P->Index = UmListed(D, R, Write);
    P->Offset = s->Offset;
    P->Pitch = s->Pitch;
    P->Width = s->Pitch / 4;        /* the kernel part wants a multiple of 128 bytes; every unit gives one */
    P->Height = s->Rows;
}

/* the first call notes the time, the second one adds what has passed since to the waits for the chip */
static VOID Clock(UM_DEVICE *D, LARGE_INTEGER *T)
{
    LARGE_INTEGER now, f;

    QueryPerformanceCounter(&now);
    if (T->QuadPart != 0) {
        QueryPerformanceFrequency(&f);
        D->Stat.Waited++;
        D->Stat.WaitedUs += (UINT)((now.QuadPart - T->QuadPart) * 1000000 / f.QuadPart);
        Trace("upload: WAITED %ld us\r\n", (LONG)((now.QuadPart - T->QuadPart) * 1000000 / f.QuadPart));
    }
    *T = now;
}

/*
 * A place where the processor can write Bytes at once although the chip is at work: in the surface that collects the new
 * pictures of the buffer being filled, or in one that the chip is done with; if all of them are on their way, it waits for
 * the oldest. NULL = no memory.
 * One surface serves one buffer: Windows neither takes a job that uses a locked surface (C0262111), nor does it lock one
 * without waiting while the chip uses it (IgnoreSync), unless it may lie in an aperture segment
 */
static UM_RESOURCE *UploadRoom(UM_DEVICE *D, UINT Bytes, UINT *At)
{
    UM_UPLOAD *u = &D->Up[D->UpNow];
    D3DDDI_LOCKFLAGS f;
    UINT n;

    Bytes = (Bytes + 255) & ~255u;
    f.Value = 0;
    f.WriteOnly = 1;
    if (!u->R || u->R->Locks == 0 || u->Used + Bytes > u->R->Bytes) {
        if (u->R)
            Unmap(D, u->R);
        for (n = 1; n <= UM_UPLOADS; n++) {         /* the current one comes last: it may be free again, too */
            const UINT i = (D->UpNow + n) % UM_UPLOADS;

            u = &D->Up[i];
            if (u->R && Waiting(D, u->R))
                continue;
            if (u->R && u->R->Bytes < Bytes) {      /* too small: Windows keeps it until the chip is done */
                DropPrivate(D, u->R);
                u->R = NULL;
            }
            f.DoNotWait = u->R != NULL;
            if (!u->R)
                u->R = Private(D, max(Bytes, UM_UPLOAD_LEAST), 1);
            if (!u->R)
                return NULL;
            if (SUCCEEDED(Map(D, u->R, f))) {
                D->UpNow = i;
                break;
            }
        }
        if (n > UM_UPLOADS) {
            LARGE_INTEGER t = {0};

            for (n = 0, u = NULL; n < UM_UPLOADS; n++) {
                UM_UPLOAD *v = &D->Up[n];

                if (v->R && v->R->Bytes >= Bytes && !Waiting(D, v->R) && (!u || D->Buffer - v->Last > D->Buffer - u->Last))
                    u = v;
            }
            if (!u)
                return NULL;
            f.DoNotWait = 0;
            Clock(D, &t);
            if (FAILED(Map(D, u->R, f)))
                return NULL;
            Clock(D, &t);
            D->UpNow = (UINT)(u - D->Up);
        }
        u->Used = 0;
    }
    *At = u->Used;
    u->Used += Bytes;
    u->Last = D->Buffer;
    return u->R;
}

/*
 * A new picture for a surface that the chip may still be reading, as for every window whose content changes: Lock would
 * wait until all the work before is done (32 ms, when a window opens). If the surface is free, the processor writes
 * into it; if not, the picture goes into memory of its own and the chip copies it when its turn comes. FALSE = neither works
 */
static BOOL Upload(UM_DEVICE *Dev, UM_RESOURCE *D, UINT Ds, LONG To, LONG Row, const UCHAR *From, UINT Pitch, LONG Bytes, LONG Rows)
{
    const UM_SURFACE *d = &D->Surf[Ds];
    T550_CMD_COPY_DATA *c;
    D3DDDI_LOCKFLAGS f;
    UM_RESOURCE *u;
    UINT at, pitch;
    UCHAR twin;
    LONG y, wide;

    /* the chip copies 4 bytes at a time: for pieces that begin or end between them it needs the bytes beside them */
    if (D->Bits < 32 && D->Block == 1 && D->TwinState != TWIN_GOOD && !D->Far && !D->Auto) {
        const BOOL whole = Bytes >= (LONG)LineBytes(D, d->Width) && Rows >= (LONG)d->Rows;

        /* known are the bytes of a surface that nobody has written to (Windows clears it), and those of one that is written as a whole */
        if (D->TwinState == TWIN_NONE || (whole && D->Count == 1)) {
            if (!D->Twin && D->Bytes <= (whole ? TWIN_WHOLE : TWIN_MOST))
                D->Twin = UmZero(D->Bytes);
            D->TwinState = D->Twin ? TWIN_GOOD : TWIN_OFF;
        }
    }
    twin = D->TwinState;
    if (twin == TWIN_GOOD) {
        for (y = 0; y < Rows; y++)
            CopyMemory(D->Twin + d->Offset + (SIZE_T)(Row + y) * d->Pitch + To, From + (SIZE_T)y * Pitch, Bytes);
    } else if (D->Twin) {
        UmDrop(D->Twin);
        D->Twin = NULL;
    }
    f.Value = 0;
    f.DoNotWait = 1;
    if (!D->Far && (D->Locks > 0 || !Waiting(Dev, D)) && SUCCEEDED(Map(Dev, D, f))) {
        for (y = 0; y < Rows; y++)
            CopyMemory(At(D, Ds) + (SIZE_T)(Row + y) * d->Pitch + To, From + (SIZE_T)y * Pitch, Bytes);
        Unmap(Dev, D);
        D->TwinState = twin;
        Dev->Stat.Straight++;
        Trace("upload %ld bytes x %ld: written at once\r\n", Bytes, Rows);
        return TRUE;
    }
    D->TwinState = twin;
    wide = (Bytes + 3) & ~3;            /* a line has room for it: its length is a multiple of 128 */
    if (((Bytes | To) & 3) != 0 && twin == TWIN_GOOD) {
        const LONG left = To & ~3, right = (To + Bytes + 3) & ~3;

        From = D->Twin + d->Offset + (SIZE_T)Row * d->Pitch + left;
        Pitch = d->Pitch;
        To = left;
        wide = Bytes = right - left;
    } else if ((To & 3) != 0 || (wide != Bytes && (UINT)(To + Bytes) < LineBytes(D, d->Width)))
        return FALSE;                   /* only up to the right edge nothing lies beside it */
    pitch = ((UINT)wide + 127) & ~127u;
    if ((UINT64)pitch * (UINT)Rows > UM_UPLOAD_MOST)
        return FALSE;
    u = UploadRoom(Dev, pitch * (UINT)Rows, &at);
    if (!u)
        return FALSE;
    for (y = 0; y < Rows; y++)
        CopyMemory(u->Map + at + (SIZE_T)y * pitch, From + (SIZE_T)y * Pitch, Bytes);
    MemoryBarrier();                    /* written before the job that reads it is on its way */
    c = Job(Dev, T550_CMD_COPY, sizeof(*c));
    if (!c)
        return FALSE;
    c->Src.Index = UmListed(Dev, u, FALSE);
    c->Src.Offset = at;
    c->Src.Pitch = pitch;
    c->Src.Width = pitch / 4;
    c->Src.Height = (UINT)Rows;
    Pic(Dev, D, Ds, TRUE, &c->Dst);
    D->TwinState = twin;                /* that was the same picture */
    c->SrcRect.Right = wide / 4;
    c->SrcRect.Bottom = Rows;
    c->DstRect.Left = To / 4;
    c->DstRect.Top = Row;
    c->DstRect.Right = (To + wide) / 4;
    c->DstRect.Bottom = Row + Rows;
    Dev->Stat.Past++;
    Trace("upload %ld bytes x %ld: by the chip, memory %u at %u of %u\r\n", Bytes, Rows, Dev->UpNow, at, u->Bytes);
    return TRUE;
}

/* a rectangle, slice by slice for volumes; same format, no stretching. The chip does it if both are in its memory */
static HRESULT CopyArea(UM_DEVICE *Dev, UM_RESOURCE *D, UINT Ds, LONG X, LONG Y, UM_RESOURCE *S, UINT Ss, const RECT *R)
{
    const UM_SURFACE *d = &D->Surf[Ds], *s = &S->Surf[Ss];
    const LONG b = (LONG)S->Block, size = b * b * (LONG)S->Bits / 8;
    LONG w = min(R->right, (LONG)s->Width) - R->left, h = min(R->bottom, (LONG)s->Height) - R->top, y, rows, bytes, from, to;
    LARGE_INTEGER t0 = {0};
    D3DDDI_LOCKFLAGS f;
    UCHAR twin = TWIN_OFF;
    HRESULT hr;
    UINT z;

    w = min(w, (LONG)d->Width - X);
    h = min(h, (LONG)d->Height - Y);
    if (w <= 0 || h <= 0 || D->Bits != S->Bits || D->Block != S->Block || R->left < 0 || R->top < 0 || X < 0 || Y < 0)
        return S_OK;
    rows = (h + b - 1) / b;
    bytes = (w + b - 1) / b * size;
    from = R->left / b * size;
    to = X / b * size;
    if (S->Alloc && D->Alloc && (S != D || Ds != Ss) && s->Depth == 1 && d->Depth == 1 && ((bytes | from | to) & 3) == 0) {
        T550_CMD_COPY_DATA *c = Job(Dev, T550_CMD_COPY, sizeof(*c));

        if (!c)
            return E_OUTOFMEMORY;
        Pic(Dev, S, Ss, FALSE, &c->Src);
        Pic(Dev, D, Ds, TRUE, &c->Dst);
        c->SrcRect.Left = from / 4;
        c->SrcRect.Top = R->top / b;
        c->SrcRect.Right = (from + bytes) / 4;
        c->SrcRect.Bottom = R->top / b + rows;
        c->DstRect.Left = to / 4;
        c->DstRect.Top = Y / b;
        c->DstRect.Right = (to + bytes) / 4;
        c->DstRect.Bottom = Y / b + rows;
        return S_OK;
    }
    if (!S->Alloc && D->Alloc && s->Depth == 1 && d->Depth == 1) {
        if (Upload(Dev, D, Ds, to, Y / b, At(S, Ss) + (SIZE_T)(R->top / b) * s->Pitch + from, s->Pitch, bytes, rows))
            return S_OK;
        Clock(Dev, &t0);
        twin = D->TwinState;            /* has got the picture already */
    }
    f.Value = 0;
    f.ReadOnly = S != D;
    hr = Map(Dev, S, f);
    if (FAILED(hr))
        return hr;
    f.Value = 0;
    hr = Map(Dev, D, f);
    if (t0.QuadPart != 0)
        Clock(Dev, &t0);
    if (FAILED(hr)) {
        Unmap(Dev, S);
        return hr;
    }
    for (z = 0; z < min(s->Depth, d->Depth); z++) {
        const SIZE_T sz = z * (s->Slice ? s->Slice : (SIZE_T)s->Pitch * s->Rows), dz = z * (d->Slice ? d->Slice : (SIZE_T)d->Pitch * d->Rows);

        for (y = 0; y < rows; y++)
            MoveMemory(At(D, Ds) + dz + (SIZE_T)(Y / b + y) * d->Pitch + to, At(S, Ss) + sz + (SIZE_T)(R->top / b + y) * s->Pitch + from, bytes);
    }
    Unmap(Dev, D);
    if (t0.QuadPart != 0)
        D->TwinState = twin;
    Unmap(Dev, S);
    return S_OK;
}

/*
 * A picture into one of another size, by the processor: only for what the chip cannot do. Formats with 8 bits per colour
 * get the average of the pixels, others the nearest one.
 */
HRESULT UmSlow(UM_DEVICE *D, UM_RESOURCE *T, UINT Ts, const RECT *To, UM_RESOURCE *S, UINT Ss, const RECT *From)
{
    const UM_SURFACE *t = &T->Surf[Ts], *s = &S->Surf[Ss];
    const LONG w = From->right - From->left, h = From->bottom - From->top, W = To->right - To->left, H = To->bottom - To->top, unit = (LONG)T->Bits / 8;
    const BOOL mix = T->Bits == 32 && T->Format <= D3DDDIFMT_X8B8G8R8;
    D3DDDI_LOCKFLAGS f;
    HRESULT hr;
    LONG x, y, i;

    if (T->Bits != S->Bits || T->Block != 1 || S->Block != 1 || unit == 0 || w <= 0 || h <= 0 || W <= 0 || H <= 0 || From->left < 0 || From->top < 0 || To->left < 0 || To->top < 0 ||
        From->right > (LONG)s->Width || From->bottom > (LONG)s->Height || To->right > (LONG)t->Width || To->bottom > (LONG)t->Height)
        return S_OK;
    f.Value = 0;
    f.ReadOnly = S != T;
    hr = Map(D, S, f);
    if (FAILED(hr))
        return hr;
    f.Value = 0;
    hr = Map(D, T, f);
    if (SUCCEEDED(hr)) {
        for (y = 0; y < H; y++) {
            for (x = 0; x < W; x++) {
                const LONG x0 = From->left + x * w / W, y0 = From->top + y * h / H, x1 = max(From->left + (x + 1) * w / W, x0 + 1), y1 = max(From->top + (y + 1) * h / H, y0 + 1);
                UCHAR *to = At(T, Ts) + (SIZE_T)(To->top + y) * t->Pitch + (SIZE_T)(To->left + x) * unit;
                LONG a, b;

                for (i = 0; i < unit; i++) {
                    UINT sum = 0;

                    if (!mix) {
                        to[i] = At(S, Ss)[(SIZE_T)((y0 + y1) / 2) * s->Pitch + (SIZE_T)((x0 + x1) / 2) * unit + i];
                        continue;
                    }
                    for (b = y0; b < y1; b++)
                        for (a = x0; a < x1; a++)
                            sum += At(S, Ss)[(SIZE_T)b * s->Pitch + (SIZE_T)a * unit + i];
                    to[i] = (UCHAR)((sum + (UINT)((x1 - x0) * (y1 - y0)) / 2) / (UINT)((x1 - x0) * (y1 - y0)));
                }
            }
        }
        Unmap(D, T);
    }
    Unmap(D, S);
    return hr;
}

static BOOL Turned(UINT A, UINT B)      /* the same but for the place of red and blue */
{
    const BOOL a = A == D3DDDIFMT_A8B8G8R8 || A == D3DDDIFMT_X8B8G8R8, b = B == D3DDDIFMT_A8B8G8R8 || B == D3DDDIFMT_X8B8G8R8;

    return a != b;
}

static HRESULT APIENTRY Blt(HANDLE Device, CONST D3DDDIARG_BLT *A)
{
    UM_DEVICE *d = Device;
    UM_RESOURCE *s = A->hSrcResource, *t = A->hDstResource;
    const RECT *a = &A->SrcRect, *b = &A->DstRect;
    HRESULT hr;
    UINT from, to;

    if (A->SrcSubResourceIndex >= s->Count || A->DstSubResourceIndex >= t->Count)
        return E_INVALIDARG;
    from = Surface(s, A->SrcSubResourceIndex);
    to = Surface(t, A->DstSubResourceIndex);
    if (from >= s->Count || to >= t->Count)
        return E_INVALIDARG;
    t->Stale = t->Auto;
    if (s->Surf[from].Offset & (T550_TEXTURE_UNIT - 1)) {
        if (a->right - a->left != b->right - b->left || a->bottom - a->top != b->bottom - b->top || s->Format != t->Format)
            return UmSlow(d, t, to, b, s, from, a);
    }
    if (a->right - a->left == b->right - b->left && a->bottom - a->top == b->bottom - b->top) {
        if (s->Format == t->Format || (s->Bits == 32 && t->Bits == 32 && s->Block == 1 && t->Block == 1 && !Turned(s->Format, t->Format)))
            hr = CopyArea(d, t, to, b->left, b->top, s, from, a);
        else
            hr = UmQuad(d, t, to, b, s, from, a, FALSE, NULL);
    } else if (s->Alloc && t->Alloc && s->Bits == 32 && t->Bits == 32 && !Turned(s->Format, t->Format) && !A->Flags.Linear) {
        T550_CMD_COPY_DATA *c = Job(d, T550_CMD_COPY, sizeof(*c));

        if (!c)
            return E_OUTOFMEMORY;
        Pic(d, s, from, FALSE, &c->Src);
        Pic(d, t, to, TRUE, &c->Dst);
        CopyMemory(&c->SrcRect, a, sizeof(*a));
        CopyMemory(&c->DstRect, b, sizeof(*b));
        hr = S_OK;
    } else {
        hr = UmQuad(d, t, to, b, s, from, a, A->Flags.Linear, NULL);
    }
    Trace("Blt sub %u (%ld,%ld,%ld,%ld) -> sub %u (%ld,%ld,%ld,%ld) flags %08x -> %08lx\r\n", from, a->left, a->top, a->right, a->bottom,
          to, b->left, b->top, b->right, b->bottom, A->Flags.Value, hr);
    if (UmLooking(d))
        UmLookMove(d, 1, t, to, b, s, from, a, 0, A->Flags.Value, hr);
    return hr;
}

static HRESULT APIENTRY TexBlt(HANDLE Device, CONST D3DDDIARG_TEXBLT *A)
{
    UM_RESOURCE *d = A->hDstResource, *s = A->hSrcResource;
    HRESULT hr = S_OK;
    UINT i;

    Trace("TexBlt %u -> %u levels, (%ld,%ld,%ld,%ld) to %ld,%ld\r\n", s->Count, d->Count, A->SrcRect.left, A->SrcRect.top, A->SrcRect.right, A->SrcRect.bottom, A->DstPoint.x, A->DstPoint.y);
    d->Stale = d->Auto;
    for (i = 0; i < min(d->Levels, s->Levels) && SUCCEEDED(hr); i++) {
        const UINT face = A->CubeMapFace < 6 && d->Count == 6 * d->Levels && s->Count == 6 * s->Levels ? A->CubeMapFace : 0;
        RECT r;

        r.left = A->SrcRect.left >> i;
        r.top = A->SrcRect.top >> i;
        r.right = max(A->SrcRect.right >> i, r.left + 1);
        r.bottom = max(A->SrcRect.bottom >> i, r.top + 1);
        hr = CopyArea(Device, d, face * d->Levels + i, A->DstPoint.x >> i, A->DstPoint.y >> i, s, face * s->Levels + i, &r);
        if (UmLooking(Device)) {
            RECT to;

            to.left = A->DstPoint.x >> i;
            to.top = A->DstPoint.y >> i;
            to.right = to.left + r.right - r.left;
            to.bottom = to.top + r.bottom - r.top;
            UmLookMove(Device, 2, d, face * d->Levels + i, &to, s, face * s->Levels + i, &r, 0, 0, hr);
        }
    }
    return hr;
}

static HRESULT APIENTRY BufBlt(HANDLE Device, CONST D3DDDIARG_BUFFERBLT *A)
{
    UM_RESOURCE *d = A->hDstResource, *s = A->hSrcResource;
    const UINT n = A->SrcRange.Size;
    D3DDDI_LOCKFLAGS f;
    HRESULT hr;

    Trace("BufBlt %u+%u -> %u\r\n", A->SrcRange.Offset, n, A->Offset);
    if (A->SrcRange.Offset + (UINT64)n > s->Surf[0].Width || A->Offset + (UINT64)n > d->Surf[0].Width)
        return E_INVALIDARG;
    f.Value = 0;
    hr = Map(Device, s, f);
    if (FAILED(hr))
        return hr;
    hr = Map(Device, d, f);
    if (SUCCEEDED(hr)) {
        MoveMemory(At(d, 0) + A->Offset, At(s, 0) + A->SrcRange.Offset, n);
        Unmap(Device, d);
    }
    Unmap(Device, s);
    return hr;
}

static HRESULT APIENTRY VolBlt(HANDLE Device, CONST D3DDDIARG_VOLUMEBLT *A)
{
    (VOID)Device; (VOID)A;
    return E_NOTIMPL;                   /* volume textures: later */
}

/* ---- pictures ---- */

static HRESULT FillArea(UM_DEVICE *D, UM_RESOURCE *R, UINT Sub, const RECT *Rect, UINT Color)
{
    const UM_SURFACE *s = &R->Surf[Sub];
    T550_CMD_FILL_DATA *c;
    RECT r;

    r.left = max(Rect->left, 0);
    r.top = max(Rect->top, 0);
    r.right = min(Rect->right, (LONG)s->Width);
    r.bottom = min(Rect->bottom, (LONG)s->Height);
    if (r.left >= r.right || r.top >= r.bottom)
        return S_OK;
    /* drawn by the chip together with what follows; as a job of its own the processor would do it while the chip waits */
    if (R->Alloc && SUCCEEDED(UmQuad(D, R, Sub, &r, NULL, 0, NULL, FALSE, &Color)))
        return S_OK;
    if (R->Bits != 32 || (R->Format != D3DDDIFMT_A8R8G8B8 && R->Format != D3DDDIFMT_X8R8G8B8 && R->Format != D3DDDIFMT_A8B8G8R8 && R->Format != D3DDDIFMT_X8B8G8R8) || !R->Alloc)
        return E_NOTIMPL;
    if (R->Format == D3DDDIFMT_A8B8G8R8 || R->Format == D3DDDIFMT_X8B8G8R8)
        Color = (Color & 0xFF00FF00) | (Color >> 16 & 0xFF) | (Color & 0xFF) << 16;
    c = Job(D, T550_CMD_FILL, sizeof(*c));
    if (!c)
        return E_OUTOFMEMORY;
    Pic(D, R, Sub, TRUE, &c->Dst);
    CopyMemory(&c->Rect, &r, sizeof(r));
    c->Color = Color;
    return S_OK;
}

static HRESULT Fill(UM_DEVICE *D, UM_RESOURCE *R, UINT Sub, const RECT *Rect, UINT Color)
{
    const HRESULT hr = FillArea(D, R, Sub, Rect, Color);

    if (UmLooking(D))
        UmLookMove(D, 3, R, Sub, Rect, NULL, 0, NULL, Color, 0, hr);
    return hr;
}

static HRESULT APIENTRY SetRenderTarget(HANDLE Device, CONST D3DDDIARG_SETRENDERTARGET *A)
{
    UM_DEVICE *d = Device;

    if (A->RenderTargetIndex == 0) {
        d->Target = A->hRenderTarget;
        d->TargetSub = d->Target ? Surface(d->Target, A->SubResourceIndex) : 0;
        if (d->Target)
            d->Target->Stale = d->Target->Auto;
    } else if (A->RenderTargetIndex < T550_TARGETS) {
        UM_RESOURCE *const o = A->hRenderTarget;

        d->Other[A->RenderTargetIndex - 1] = o;
        d->OtherSub[A->RenderTargetIndex - 1] = o ? Surface(o, A->SubResourceIndex) : 0;
        if (o)
            o->Stale = o->Auto;
    }
    return S_OK;
}

static HRESULT APIENTRY SetViewport(HANDLE Device, CONST D3DDDIARG_VIEWPORTINFO *A)
{
    ((UM_DEVICE *)Device)->View = *A;
    return S_OK;
}

static HRESULT APIENTRY Clear(HANDLE Device, CONST D3DDDIARG_CLEAR *A, UINT Count, CONST RECT *Rects)
{
    UM_DEVICE *d = Device;
    HRESULT hr = S_OK;
    RECT all;
    UINT i, k;

    Trace("Clear flags %x colour %08x, %u rectangles\r\n", A->Flags, A->FillColor, Count);
    if (Count == 0) {
        all.left = (LONG)d->View.X;
        all.top = (LONG)d->View.Y;
        all.right = all.left + (LONG)d->View.Width;
        all.bottom = all.top + (LONG)d->View.Height;
        Rects = &all;
        Count = 1;
    }
    for (i = 0; i < Count && SUCCEEDED(hr); i++) {
        for (k = 0; k < T550_TARGETS - 1 && (A->Flags & D3DCLEAR_TARGET); k++) {
            if (d->Other[k])
                (VOID)Fill(d, d->Other[k], d->OtherSub[k], &Rects[i], A->FillColor);
        }
        if ((A->Flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) && d->Depth && SUCCEEDED(UmClear(d, &Rects[i], A->Flags, A->FillColor, A->FillDepth, A->FillStencil)))
            continue;                   /* picture and depth together */
        if ((A->Flags & D3DCLEAR_TARGET) && d->Target)
            hr = Fill(d, d->Target, d->TargetSub, &Rects[i], A->FillColor);
    }
    return hr;
}

static HRESULT APIENTRY ColorFill(HANDLE Device, CONST D3DDDIARG_COLORFILL *A)
{
    UM_RESOURCE *const r = A->hResource;

    r->Stale = r->Auto;
    return Fill(Device, r, Surface(r, A->SubResourceIndex), &A->DstRect, A->Color);
}

static HRESULT APIENTRY Flush(HANDLE Device)
{
    return UmSend(Device);
}

static HRESULT APIENTRY Present(HANDLE Device, CONST D3DDDIARG_PRESENT *A)
{
    UM_DEVICE *d = Device;
    const UM_RESOURCE *s = A->hSrcResource, *t = A->hDstResource;
    D3DDDICB_PRESENT c;
    HRESULT hr;

    UmLookShow(d, s, A->Flags.Value);
    hr = UmSend(d);
    if (FAILED(hr))
        return hr;
    ZeroMemory(&c, sizeof(c));
    if ((D_SHOWS(d) & 63) == 1)
        UmTell(d);
    c.hSrcAllocation = s ? s->Alloc : 0;
    c.hDstAllocation = t ? t->Alloc : 0;
    c.hContext = d->Context;
    hr = d->Cb.pfnPresentCb(d->Runtime, &c);
    Trace("Present flags %x -> %08lx\r\n", A->Flags.Value, hr);
    return hr;
}

static HRESULT APIENTRY SetDisplayMode(HANDLE Device, CONST D3DDDIARG_SETDISPLAYMODE *A)
{
    UM_DEVICE *d = Device;
    D3DDDICB_SETDISPLAYMODE c;
    HRESULT hr;

    ZeroMemory(&c, sizeof(c));
    c.hPrimaryAllocation = ((UM_RESOURCE *)A->hResource)->Alloc;
    hr = d->Cb.pfnSetDisplayModeCb(d->Runtime, &c);
    Trace("SetDisplayMode -> %08lx\r\n", hr);
    return hr;
}

static HRESULT APIENTRY QueryResidency(HANDLE Device, CONST D3DDDIARG_QUERYRESOURCERESIDENCY *A)
{
    (VOID)Device; (VOID)A;
    return S_OK;                        /* Windows brings everything back by itself */
}

/* a black texture of one pixel, for programs that read where nothing is set */
UM_RESOURCE *UmEmpty(UM_DEVICE *D, BOOL Cube)
{
    D3DDDI_LOCKFLAGS f;
    UM_RESOURCE *r;
    UINT i;

    if (D->Empty[Cube])
        return D->Empty[Cube];
    r = Private(D, 4096, Cube ? 6 : 1);
    if (!r)
        return NULL;
    for (i = 0; i < r->Count; i++) {
        r->Surf[i].Width = r->Surf[i].Height = r->Surf[i].Depth = r->Surf[i].Rows = 1;
        r->Surf[i].Pitch = 128;
        r->Surf[i].Offset = i * 128;
    }
    D->Empty[Cube] = r;
    f.Value = 0;
    if (SUCCEEDED(Map(D, r, f))) {
        ZeroMemory(r->Map, r->Bytes);
        Unmap(D, r);
    }
    return r;
}

/* numbers of 16 bits: what lies between the two parts of a program does not have to be a colour */
UM_RESOURCE *UmSmall(UM_DEVICE *D, UINT Width, UINT Height)
{
    const UINT pitch = T550_PITCH(Width * 8, 8);
    UM_RESOURCE *r;
    UINT i;

    for (i = 0; i < UM_SMALLS; i++) {
        if (D->Small[i] && D->Small[i]->Surf[0].Width == Width && D->Small[i]->Surf[0].Height == Height)
            return D->Small[i];
    }
    r = Private(D, pitch * Height, 1);
    if (!r)
        return NULL;
    r->Format = D3DDDIFMT_A16B16G16R16F;
    r->Bits = 64;
    r->Surf[0].Width = Width;
    r->Surf[0].Height = r->Surf[0].Rows = Height;
    r->Surf[0].Depth = 1;
    r->Surf[0].Pitch = pitch;
    D->SmallNow = (D->SmallNow + 1) % UM_SMALLS;
    DropPrivate(D, D->Small[D->SmallNow]);
    D->Small[D->SmallNow] = r;
    Trace("small picture %ux%u\r\n", Width, Height);
    return r;
}

/* ---- questions about the progress ---- */

typedef struct _QUERY {
    UINT Type, Since, Drawn;            /* occlusion: drawings before it, drawings while it was open */
} QUERY;

static HRESULT APIENTRY CreateQuery(HANDLE Device, D3DDDIARG_CREATEQUERY *A)
{
    QUERY *q = UmZero(sizeof(*q));

    (VOID)Device;
    if (!q)
        return E_OUTOFMEMORY;
    q->Type = (UINT)A->QueryType;
    A->hQuery = q;
    Trace("CreateQuery type %u\r\n", q->Type);
    return S_OK;
}

static HRESULT APIENTRY IssueQuery(HANDLE Device, CONST D3DDDIARG_ISSUEQUERY *A)
{
    const T550_STAT *s = &((UM_DEVICE *)Device)->Stat;
    QUERY *q = A->hQuery;

    if (A->Flags.Begin)
        q->Since = s->Draws - s->Skipped;
    if (A->Flags.End)
        q->Drawn = s->Draws - s->Skipped - q->Since;
    return S_OK;
}

static HRESULT APIENTRY DestroyQuery(HANDLE Device, HANDLE Query)
{
    (VOID)Device;
    UmDrop(Query);
    return S_OK;
}

static HRESULT APIENTRY GetQueryData(HANDLE Device, CONST D3DDDIARG_GETQUERYDATA *A)
{
    const QUERY *q = A->hQuery;
    LARGE_INTEGER t;

    if (!A->pData)
        return S_OK;
    switch (q->Type) {
    case D3DDDIQUERYTYPE_EVENT:         /* a lock waits for the chip by itself, so "all sent" is enough here */
        (VOID)UmSend(Device);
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
    case D3DDDIQUERYTYPE_OCCLUSION:     /* the chip does not count yet: what was drawn counts as visible, so that no program leaves it out */
        *(UINT *)A->pData = q->Drawn != 0 ? 0x10000 : 0;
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
#define X(i, n, p) static HRESULT APIENTRY Rest##i(HANDLE D, UINT64 A, UINT64 B, UINT64 C) { (VOID)D; Trace("%s %I64x %I64x %I64x\r\n", g_Name[i], A, B, C); return S_OK; }
#include "names.h"
#undef X
static PVOID const g_Rest[] = {
#define X(i, n, p) (PVOID)Rest##i,
#include "names.h"
#undef X
};
#else
/* under x86 the function that is called takes its parameters off the stack: there is one for every number of them */
static HRESULT APIENTRY Rest1(PVOID a) { (VOID)a; return S_OK; }
static HRESULT APIENTRY Rest2(PVOID a, PVOID b) { (VOID)a; (VOID)b; return S_OK; }
static HRESULT APIENTRY Rest3(PVOID a, PVOID b, PVOID c) { (VOID)a; (VOID)b; (VOID)c; return S_OK; }
static HRESULT APIENTRY Rest4(PVOID a, PVOID b, PVOID c, PVOID d) { (VOID)a; (VOID)b; (VOID)c; (VOID)d; return S_OK; }
static HRESULT APIENTRY Rest5(PVOID a, PVOID b, PVOID c, PVOID d, PVOID e) { (VOID)a; (VOID)b; (VOID)c; (VOID)d; (VOID)e; return S_OK; }
static PVOID const g_Rest[] = {
#define X(i, n, p) (PVOID)Rest##p,
#include "names.h"
#undef X
};
#endif
C_ASSERT(ARRAYSIZE(g_Rest) == NFUNC);
#define X(i, n, p) C_ASSERT(FIELD_OFFSET(D3DDDI_DEVICEFUNCS, pfn##n) == (i) * sizeof(PVOID));
#include "names.h"
#undef X

static HRESULT APIENTRY DestroyDevice(HANDLE Device)
{
    UM_DEVICE *d = Device;

    UINT i;

    Trace("DestroyDevice\r\n");
    UmTell(d);
    UmDrawEnd(d);
    for (i = 0; i < 2; i++)
        DropPrivate(d, d->Empty[i]);
    for (i = 0; i < UM_UPLOADS; i++)
        DropPrivate(d, d->Up[i].R);
    for (i = 0; i < UM_SMALLS; i++)
        DropPrivate(d, d->Small[i]);
    if (d->Context) {
        D3DDDICB_DESTROYCONTEXT c;

        c.hContext = d->Context;
        (VOID)d->Cb.pfnDestroyContextCb(d->Runtime, &c);
    }
    UmDrop(d);
    return S_OK;
}

/* Windows' desktop itself; in test builds every program */
static BOOL Desktop(const T550_STAT *S)
{
#ifdef UM_TRACE
    (VOID)S;
    return TRUE;
#else
    static const char desk[] = "dwm.exe";
    UINT i;

    for (i = 0; i < sizeof(desk) && (S->Name[i] | 32) == (desk[i] | 32); i++) {
    }
    return i >= sizeof(desk) - 1;
#endif
}

static HRESULT APIENTRY CreateDevice(HANDLE Adapter, D3DDDIARG_CREATEDEVICE *A)
{
    D3DDDICB_CREATECONTEXT c;
    D3DDDI_DEVICEFUNCS *f = A->pDeviceFuncs;
    UM_DEVICE *d = UmZero(sizeof(*d));
    HRESULT hr;
    UINT i;

    if (!d)
        return E_OUTOFMEMORY;
    d->Adapter = ((UM_ADAPTER *)Adapter)->Runtime;
    d->Old = ((UM_ADAPTER *)Adapter)->Old;
    d->Stat.Magic = T550_STAT_MAGIC;
#ifdef UM_TRACE
    {
        char x[4];

        d->NoPlace = GetEnvironmentVariableA("T550_NOPLACE", x, sizeof(x)) != 0;
        d->Plain = GetEnvironmentVariableA("T550_PLAIN", x, sizeof(x)) != 0;
    }
#endif
    d->Plain |= ((UM_ADAPTER *)Adapter)->Plain;
    d->Stat.Devices = (UINT)InterlockedIncrement(&g_Devices);
    {
        WCHAR path[MAX_PATH];
        DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH), at;

        for (at = n; at > 0 && path[at - 1] != L'\\'; at--) {
        }
        for (i = 0; i + 1 < sizeof(d->Stat.Name) && at + i < n; i++)
            d->Stat.Name[i] = path[at + i] < 127 ? (char)path[at + i] : '?';
    }
    d->Desk = Desktop(&d->Stat);
#ifdef UM_TRACE
    {
        char x[4];

        if (GetEnvironmentVariableA("T550_LOOK", x, sizeof(x)) != 0)
            UmLookNow();                /* test: a program that shows nothing */
    }
#endif
    d->Runtime = A->hDevice;
    d->Cb = *A->pCallbacks;
    d->Buffer = 1;
    UmDrawInit(d);
    ZeroMemory(&c, sizeof(c));
    hr = d->Cb.pfnCreateContextCb(d->Runtime, &c);
    Trace("CreateDevice interface %x version %x flags %x -> context %08lx, command buffer %p %u, lists %u %u\r\n", A->Interface, A->Version, A->Flags.Value, hr,
          c.pCommandBuffer, c.CommandBufferSize, c.AllocationListSize, c.PatchLocationListSize);
    if (FAILED(hr)) {
        UmDrop(d);
        return hr;
    }
    d->Context = c.hContext;
    d->Cmd = c.pCommandBuffer;
    d->CmdSize = c.CommandBufferSize;
    d->List = c.pAllocationList;
    d->ListSize = c.AllocationListSize;
    d->Patch = c.pPatchLocationList;
    d->PatchSize = c.PatchLocationListSize;
    for (i = 0; i < NFUNC; i++)
        ((PVOID *)f)[i] = g_Rest[i];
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
    f->pfnLockAsync = LockAsync;
    f->pfnOpenResource = OpenResource;
    f->pfnQueryResourceResidency = QueryResidency;
    f->pfnSetRenderTarget = SetRenderTarget;
    f->pfnSetViewport = SetViewport;
    f->pfnClear = Clear;
    f->pfnColorFill = ColorFill;
    f->pfnFlush = Flush;
    f->pfnPresent = Present;
    f->pfnSetDisplayMode = SetDisplayMode;
    f->pfnBlt = Blt;
    f->pfnTexBlt = TexBlt;
    f->pfnBufBlt = BufBlt;
    f->pfnVolBlt = VolBlt;
    UmDrawFuncs(f);
    f->pfnCreateQuery = CreateQuery;
    f->pfnIssueQuery = IssueQuery;
    f->pfnDestroyQuery = DestroyQuery;
    f->pfnGetQueryData = GetQueryData;
    f->pfnDestroyDevice = DestroyDevice;
    A->hDevice = d;
    return S_OK;
}

static HRESULT APIENTRY CloseAdapter(HANDLE Adapter)
{
    Trace("CloseAdapter\r\n");
    UmDrop(Adapter);
    return S_OK;
}

HRESULT APIENTRY OpenAdapter(D3DDDIARG_OPENADAPTER *A)
{
    UM_ADAPTER *a = UmZero(sizeof(*a));
    D3DDDICB_QUERYADAPTERINFO q;
    T550_OFFER o;

    Trace("OpenAdapter interface %x version %x\r\n", A->Interface, A->Version);
    if (!a)
        return E_OUTOFMEMORY;
    a->Runtime = A->hAdapter;
    ZeroMemory(&o, sizeof(o));
    q.pPrivateDriverData = &o;
    q.PrivateDriverDataSize = sizeof(o);
    /* no answer: a kernel part from before level 9.3 */
    a->Level = SUCCEEDED(A->pAdapterCallbacks->pfnQueryAdapterInfoCb(A->hAdapter, &q)) && o.Magic == T550_OFFER_MAGIC ? o.Level : 0x9100;
    a->Plain = o.Plain != 0;
    a->Old = A->Version != D3D_UMD_INTERFACE_VERSION_WDDM2_0;     /* the level 9 layer has stayed with this one, Direct3D 9 names Windows' own */
    Trace("  level %x\r\n", a->Level);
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

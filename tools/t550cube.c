/*
 * t550cube.c - small 3D test for the SM-T550: a turning cube, drawn with Direct3D 11 at feature level 9, or (/9) with
 * Direct3D 9 the way old games do it: without programs of its own, Windows does light and textures
 *
 * The title of the window says who draws (the graphics chip or the processor), the level and the pictures per second.
 * There are two builds, for ARM64 and as a normal PC program (x86, t550cube32.exe): both kinds of programs reach the
 * graphics chip through their own part of the driver (t550um.dll, t550um32.dll).
 *
 * t550cube.exe [/9] /test SECONDS LOG: runs that long, writes the results into LOG and ends (the report of the app does this).
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <d3d9.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#endif

#ifdef _WIN64
#define KIND L"ARM64 program"
#else
#define KIND L"normal PC program (x86)"
#endif

typedef struct { float P[3], N[3], T[2]; } CORNER;

static ID3D11Device           *g_Dev;
static ID3D11DeviceContext    *g_Ctx;
static IDXGISwapChain         *g_Swap;
static ID3D11RenderTargetView *g_Rt;
static ID3D11DepthStencilView *g_Zv;
static ID3D11Buffer           *g_Consts;
static IDirect3DDevice9       *g_Dev9;
static UINT                    g_W, g_H;
static wchar_t                 g_Who[160];

static const char g_Vs[] =
    "float4x4 m; float4x4 r;"
    "struct O { float4 p : SV_Position; float3 n : NORMAL; float2 t : TEXCOORD; };"
    "O main(float3 p : POSITION, float3 n : NORMAL, float2 t : TEXCOORD) { O o; o.p = mul(m, float4(p, 1)); o.n = mul((float3x3)r, n); o.t = t; return o; }";
static const char g_Ps[] =
    "Texture2D x : register(t0); SamplerState s : register(s0);"
    "float4 main(float4 p : SV_Position, float3 n : NORMAL, float2 t : TEXCOORD) : SV_Target {"
    " float3 l = normalize(float3(0.4, 0.7, -0.9)), k = normalize(n); float d = saturate(dot(k, l)), h = pow(saturate(dot(k, normalize(l + float3(0, 0, -1)))), 24);"
    " return float4(x.Sample(s, t).rgb * (0.25 + 0.75 * d) + h * 0.5, 1); }";

static void Mul(float *O, const float *A, const float *B)
{
    float r[16];
    int   i, j, k;

    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            r[4 * i + j] = 0;
            for (k = 0; k < 4; k++) {
                r[4 * i + j] += A[4 * i + k] * B[4 * k + j];
            }
        }
    }
    memcpy(O, r, sizeof(r));
}

static BOOL Device(HWND Wnd)
{
    static const D3D_FEATURE_LEVEL level[] = {D3D_FEATURE_LEVEL_9_3, D3D_FEATURE_LEVEL_9_2, D3D_FEATURE_LEVEL_9_1};
    HMODULE                                h = LoadLibraryW(L"d3d11.dll");
    PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN mk = h ? (PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN)(void *)GetProcAddress(h, "D3D11CreateDeviceAndSwapChain") : NULL;
    DXGI_SWAP_CHAIN_DESC d;
    D3D_FEATURE_LEVEL    got = 0;
    IDXGIDevice         *xd;
    IDXGIAdapter        *xa, *la;
    IDXGIFactory1       *xf;
    DXGI_ADAPTER_DESC    ad, ld;
    HRESULT              hr = E_FAIL;
    int                  i;

    if (!mk) {
        return FALSE;
    }
    memset(&d, 0, sizeof(d));
    d.BufferDesc.Width = g_W;
    d.BufferDesc.Height = g_H;
    d.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 1;
    d.OutputWindow = Wnd;
    d.Windowed = TRUE;
    d.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    for (i = 0; i < 2 && FAILED(hr); i++) {
        hr = mk(NULL, i ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, level, ARRAYSIZE(level), D3D11_SDK_VERSION, &d, &g_Swap, &g_Dev, &got,
                &g_Ctx);
    }
    if (FAILED(hr)) {
        return FALSE;
    }
    wcscpy(g_Who, L"?");
    if (SUCCEEDED(ID3D11Device_QueryInterface(g_Dev, &IID_IDXGIDevice, (void **)&xd)) && SUCCEEDED(IDXGIDevice_GetAdapter(xd, &xa)) && SUCCEEDED(IDXGIAdapter_GetDesc(xa, &ad))) {
        const BOOL chip = ad.VendorId != 0x1414;        /* Microsoft: the processor draws */

        /* asked this way, Windows calls every chip of level 9 "Software Adapter"; its list of adapters has the name */
        if (SUCCEEDED(IDXGIAdapter_GetParent(xa, &IID_IDXGIFactory1, (void **)&xf))) {
            for (i = 0; SUCCEEDED(IDXGIFactory1_EnumAdapters(xf, (UINT)i, &la)); i++) {
                if (SUCCEEDED(IDXGIAdapter_GetDesc(la, &ld)) && memcmp(&ld.AdapterLuid, &ad.AdapterLuid, sizeof(LUID)) == 0) {
                    ad = ld;
                }
                IDXGIAdapter_Release(la);
            }
        }

        swprintf(g_Who, ARRAYSIZE(g_Who), L"%ls, Direct3D level %d.%d", chip ? ad.Description : L"PROCESSOR (no 3D acceleration)", got >> 12, got >> 8 & 15);
    }
    return TRUE;
}

static const signed char g_Face[6][4][3] = {
    {{-1, -1, -1}, {-1, 1, -1}, {1, -1, -1}, {1, 1, -1}}, {{1, -1, 1}, {1, 1, 1}, {-1, -1, 1}, {-1, 1, 1}}, {{-1, -1, 1}, {-1, 1, 1}, {-1, -1, -1}, {-1, 1, -1}},
    {{1, -1, -1}, {1, 1, -1}, {1, -1, 1}, {1, 1, 1}}, {{-1, 1, -1}, {-1, 1, 1}, {1, 1, -1}, {1, 1, 1}}, {{-1, -1, 1}, {-1, -1, -1}, {1, -1, 1}, {1, -1, -1}}};
static const signed char g_Normal[6][3] = {{0, 0, -1}, {0, 0, 1}, {-1, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, -1, 0}};
static CORNER g_Corner[24];
static WORD   g_Index[36];
static DWORD  g_Pixel[128 * 128];

static void Shape(void)
{
    int i, k;

    for (i = 0; i < 24; i++) {
        for (k = 0; k < 3; k++) {
            g_Corner[i].P[k] = g_Face[i / 4][i % 4][k];
            g_Corner[i].N[k] = g_Normal[i / 4][k];
        }
        g_Corner[i].T[0] = (float)(i % 4 >> 1);
        g_Corner[i].T[1] = (float)(1 - (i & 1));
    }
    for (i = 0; i < 36; i++) {
        static const BYTE o[6] = {0, 1, 2, 2, 1, 3};

        g_Index[i] = (WORD)(4 * (i / 6) + o[i % 6]);
    }
    for (i = 0; i < 128 * 128; i++) {   /* wooden boards with a frame */
        const int x = i % 128, y = i / 128, edge = x < 6 || y < 6 || x > 121 || y > 121, grain = (x * 7 + (y / 32) * 53 + ((x * y) >> 5)) & 15;

        g_Pixel[i] = edge ? 0xFF304050 : 0xFF000000 | (DWORD)(150 + grain * 4 - (y % 32 == 0) * 70) << 16 | (DWORD)(100 + grain * 3 - (y % 32 == 0) * 60) << 8 | (DWORD)(55 + grain * 2);
    }
}

static BOOL Things(void)
{
    static const D3D11_INPUT_ELEMENT_DESC l[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0}};
    HMODULE       h = LoadLibraryW(L"d3dcompiler_47.dll");
    pD3DCompile   cc = h ? (pD3DCompile)(void *)GetProcAddress(h, "D3DCompile") : NULL;
    ID3DBlob     *b = NULL, *p = NULL, *e = NULL;
    ID3D11InputLayout  *il;
    ID3D11VertexShader *vs;
    ID3D11PixelShader  *ps;
    ID3D11Texture2D    *t, *back;
    ID3D11ShaderResourceView *tv;
    ID3D11SamplerState *sm;
    ID3D11RasterizerState *rs;
    ID3D11Buffer       *vb, *ib;
    D3D11_BUFFER_DESC   bd;
    D3D11_TEXTURE2D_DESC td;
    D3D11_SUBRESOURCE_DATA sr;
    D3D11_SAMPLER_DESC  sd;
    D3D11_RASTERIZER_DESC rd;
    UINT                stride = sizeof(CORNER), zero = 0;

    if (!cc || FAILED(cc(g_Vs, sizeof(g_Vs) - 1, "vs", NULL, NULL, "main", "vs_4_0_level_9_1", 0, 0, &b, &e)) ||
        FAILED(cc(g_Ps, sizeof(g_Ps) - 1, "ps", NULL, NULL, "main", "ps_4_0_level_9_1", 0, 0, &p, &e))) {
        return FALSE;
    }
    if (FAILED(ID3D11Device_CreateVertexShader(g_Dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &vs)) ||
        FAILED(ID3D11Device_CreateInputLayout(g_Dev, l, ARRAYSIZE(l), ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), &il)) ||
        FAILED(ID3D11Device_CreatePixelShader(g_Dev, ID3D10Blob_GetBufferPointer(p), ID3D10Blob_GetBufferSize(p), NULL, &ps))) {
        return FALSE;
    }
    memset(&bd, 0, sizeof(bd));
    memset(&sr, 0, sizeof(sr));
    bd.ByteWidth = sizeof(g_Corner);
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    sr.pSysMem = g_Corner;
    if (FAILED(ID3D11Device_CreateBuffer(g_Dev, &bd, &sr, &vb))) {
        return FALSE;
    }
    bd.ByteWidth = sizeof(g_Index);
    bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    sr.pSysMem = g_Index;
    if (FAILED(ID3D11Device_CreateBuffer(g_Dev, &bd, &sr, &ib))) {
        return FALSE;
    }
    bd.ByteWidth = 128;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(ID3D11Device_CreateBuffer(g_Dev, &bd, NULL, &g_Consts))) {
        return FALSE;
    }
    memset(&td, 0, sizeof(td));
    td.Width = td.Height = 128;
    td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    sr.pSysMem = g_Pixel;
    sr.SysMemPitch = 512;
    if (FAILED(ID3D11Device_CreateTexture2D(g_Dev, &td, &sr, &t)) || FAILED(ID3D11Device_CreateShaderResourceView(g_Dev, (ID3D11Resource *)t, NULL, &tv))) {
        return FALSE;
    }
    if (FAILED(IDXGISwapChain_GetBuffer(g_Swap, 0, &IID_ID3D11Texture2D, (void **)&back)) || FAILED(ID3D11Device_CreateRenderTargetView(g_Dev, (ID3D11Resource *)back, NULL, &g_Rt))) {
        return FALSE;
    }
    td.Width = g_W;
    td.Height = g_H;
    td.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(ID3D11Device_CreateTexture2D(g_Dev, &td, NULL, &t)) || FAILED(ID3D11Device_CreateDepthStencilView(g_Dev, (ID3D11Resource *)t, NULL, &g_Zv))) {
        return FALSE;
    }
    memset(&sd, 0, sizeof(sd));
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxAnisotropy = 1;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    memset(&rd, 0, sizeof(rd));
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;      /* the depth test alone has to sort the sides */
    rd.DepthClipEnable = TRUE;
    if (FAILED(ID3D11Device_CreateSamplerState(g_Dev, &sd, &sm)) || FAILED(ID3D11Device_CreateRasterizerState(g_Dev, &rd, &rs))) {
        return FALSE;
    }
    ID3D11DeviceContext_RSSetState(g_Ctx, rs);
    ID3D11DeviceContext_IASetInputLayout(g_Ctx, il);
    ID3D11DeviceContext_IASetVertexBuffers(g_Ctx, 0, 1, &vb, &stride, &zero);
    ID3D11DeviceContext_IASetIndexBuffer(g_Ctx, ib, DXGI_FORMAT_R16_UINT, 0);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_Ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(g_Ctx, vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(g_Ctx, 0, 1, &g_Consts);
    ID3D11DeviceContext_PSSetShader(g_Ctx, ps, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(g_Ctx, 0, 1, &tv);
    ID3D11DeviceContext_PSSetSamplers(g_Ctx, 0, 1, &sm);
    return TRUE;
}

/* where a cube is: turned by A and B, its size and place, then what the eye sees. All in Direct3D 9's order (corner times matrix) */
static void Place(float *R, float *M, float *Eye, float A, float B, float X, float Y, float Z, float Size)
{
    const float ca = cosf(A), sa = sinf(A), cb = cosf(B), sb = sinf(B);
    const float ry[16] = {ca, 0, -sa, 0, 0, 1, 0, 0, sa, 0, ca, 0, 0, 0, 0, 1}, rx[16] = {1, 0, 0, 0, 0, cb, sb, 0, 0, -sb, cb, 0, 0, 0, 0, 1};
    const float mv[16] = {Size, 0, 0, 0, 0, Size, 0, 0, 0, 0, Size, 0, X, Y, Z, 1};
    const float f = 1.9f, pr[16] = {f * (float)g_H / (float)g_W, 0, 0, 0, 0, f, 0, 0, 0, 0, 20.0f / 19.0f, 1, 0, 0, -20.0f / 19.0f, 0};

    Mul(R, ry, rx);
    Mul(M, R, mv);
    memcpy(Eye, pr, sizeof(pr));
}

/* two cubes, the small one flies around and through the large one: without a depth test that looks wrong at once */
static void Cube(float A, float B, float X, float Y, float Z, float Size)
{
    float r[16], m[16], eye[16], c[32];

    if (g_Dev9) {
        Place(r, m, eye, A, B, X, Y, Z, Size);
        (void)IDirect3DDevice9_SetTransform(g_Dev9, D3DTS_WORLD, (const D3DMATRIX *)m);
        (void)IDirect3DDevice9_SetTransform(g_Dev9, D3DTS_PROJECTION, (const D3DMATRIX *)eye);
        (void)IDirect3DDevice9_DrawIndexedPrimitiveUP(g_Dev9, D3DPT_TRIANGLELIST, 0, 24, 12, g_Index, D3DFMT_INDEX16, g_Corner, sizeof(CORNER));
        return;
    }
    Place(r, m, eye, A, B, X, Y, Z, Size);
    Mul(m, m, eye);
    memcpy(c, m, sizeof(m));            /* rows here are columns there: that turns "corner times matrix" into mul(matrix, corner) */
    memcpy(c + 16, r, sizeof(r));
    ID3D11DeviceContext_UpdateSubresource(g_Ctx, (ID3D11Resource *)g_Consts, 0, NULL, c, 0, 0);
    ID3D11DeviceContext_DrawIndexed(g_Ctx, 36, 0, 0);
}

static void Both(float T)
{
    Cube(T * 0.9f, T * 0.6f, 0, 0, 5, 1);
    Cube(-T * 1.7f, T * 1.1f, 1.6f * cosf(T * 0.8f), 0.7f * sinf(T * 1.3f), 5 + 1.6f * sinf(T * 0.8f), 0.4f);
}

static HRESULT Picture(double Time)
{
    const float    bg[4] = {0.05f, 0.09f, 0.16f, 1};
    const float    t = (float)fmod(Time, 1000.0);
    D3D11_VIEWPORT vp;

    if (g_Dev9) {
        HRESULT hr;

        (void)IDirect3DDevice9_Clear(g_Dev9, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF0D1729, 1, 0);
        hr = IDirect3DDevice9_BeginScene(g_Dev9);
        if (SUCCEEDED(hr)) {
            Both(t);
            hr = IDirect3DDevice9_EndScene(g_Dev9);
        }
        return FAILED(hr) ? hr : IDirect3DDevice9_Present(g_Dev9, NULL, NULL, NULL, NULL);
    }
    memset(&vp, 0, sizeof(vp));
    vp.Width = (float)g_W;
    vp.Height = (float)g_H;
    vp.MaxDepth = 1;
    ID3D11DeviceContext_OMSetRenderTargets(g_Ctx, 1, &g_Rt, g_Zv);
    ID3D11DeviceContext_RSSetViewports(g_Ctx, 1, &vp);
    ID3D11DeviceContext_ClearRenderTargetView(g_Ctx, g_Rt, bg);
    ID3D11DeviceContext_ClearDepthStencilView(g_Ctx, g_Zv, D3D11_CLEAR_DEPTH, 1, 0);
    Both(t);
    return IDXGISwapChain_Present(g_Swap, 1, 0);
}

/* the old way: light, texture and fog by Windows' fixed pipeline */
static BOOL Old(HWND Wnd)
{
    HMODULE               h = LoadLibraryW(L"d3d9.dll");
    IDirect3D9 *(WINAPI  *mk)(UINT) = h ? (IDirect3D9 *(WINAPI *)(UINT))(void *)GetProcAddress(h, "Direct3DCreate9") : NULL;
    IDirect3D9            *d = mk ? mk(D3D_SDK_VERSION) : NULL;
    IDirect3DTexture9     *t;
    D3DADAPTER_IDENTIFIER9 id;
    D3DPRESENT_PARAMETERS  p;
    D3DLOCKED_RECT         l;
    D3DMATERIAL9           m;
    D3DLIGHT9              g;
    D3DCAPS9               c;
    const float            near_ = 3.5f, far_ = 9.0f;
    int                    y;

    if (!d) {
        return FALSE;
    }
    memset(&p, 0, sizeof(p));
    p.BackBufferWidth = g_W;
    p.BackBufferHeight = g_H;
    p.BackBufferFormat = D3DFMT_X8R8G8B8;
    p.BackBufferCount = 1;
    p.SwapEffect = D3DSWAPEFFECT_DISCARD;
    p.hDeviceWindow = Wnd;
    p.Windowed = TRUE;
    p.EnableAutoDepthStencil = TRUE;
    p.AutoDepthStencilFormat = D3DFMT_D24S8;
    p.PresentationInterval = D3DPRESENT_INTERVAL_ONE;
    if (FAILED(IDirect3D9_CreateDevice(d, 0, D3DDEVTYPE_HAL, Wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &p, &g_Dev9)) ||
        FAILED(IDirect3DDevice9_CreateTexture(g_Dev9, 128, 128, 1, 0, D3DFMT_X8R8G8B8, D3DPOOL_MANAGED, &t, NULL)) || FAILED(IDirect3DTexture9_LockRect(t, 0, &l, NULL, 0))) {
        return FALSE;
    }
    for (y = 0; y < 128; y++) {
        memcpy((BYTE *)l.pBits + y * l.Pitch, &g_Pixel[128 * y], 512);
    }
    (void)IDirect3DTexture9_UnlockRect(t, 0);
    memset(&id, 0, sizeof(id));
    memset(&c, 0, sizeof(c));
    (void)IDirect3D9_GetAdapterIdentifier(d, 0, 0, &id);
    (void)IDirect3D9_GetDeviceCaps(d, 0, D3DDEVTYPE_HAL, &c);
    swprintf(g_Who, ARRAYSIZE(g_Who), L"%hs (%hs), Direct3D 9, shader model %u", _strnicmp(id.Driver, "d3d10warp", 9) == 0 ? "PROCESSOR (no 3D acceleration)" : id.Description, id.Driver,
             (unsigned)(c.PixelShaderVersion >> 8 & 255));
    memset(&m, 0, sizeof(m));
    m.Diffuse.r = m.Diffuse.g = m.Diffuse.b = m.Diffuse.a = 1;
    m.Ambient = m.Diffuse;
    memset(&g, 0, sizeof(g));
    g.Type = D3DLIGHT_DIRECTIONAL;
    g.Diffuse.r = g.Diffuse.g = g.Diffuse.b = 0.8f;
    g.Direction.x = -0.4f;
    g.Direction.y = -0.7f;
    g.Direction.z = 0.9f;
    (void)IDirect3DDevice9_SetMaterial(g_Dev9, &m);
    (void)IDirect3DDevice9_SetLight(g_Dev9, 0, &g);
    (void)IDirect3DDevice9_LightEnable(g_Dev9, 0, TRUE);
    (void)IDirect3DDevice9_SetRenderState(g_Dev9, D3DRS_LIGHTING, TRUE);
    (void)IDirect3DDevice9_SetRenderState(g_Dev9, D3DRS_AMBIENT, 0x404040);
    (void)IDirect3DDevice9_SetRenderState(g_Dev9, D3DRS_CULLMODE, D3DCULL_NONE);
    (void)IDirect3DDevice9_SetRenderState(g_Dev9, D3DRS_NORMALIZENORMALS, TRUE);
    (void)IDirect3DDevice9_SetRenderState(g_Dev9, D3DRS_FOGENABLE, TRUE);
    (void)IDirect3DDevice9_SetRenderState(g_Dev9, D3DRS_FOGCOLOR, 0x0D1729);
    (void)IDirect3DDevice9_SetRenderState(g_Dev9, D3DRS_FOGTABLEMODE, D3DFOG_LINEAR);
    (void)IDirect3DDevice9_SetRenderState(g_Dev9, D3DRS_FOGSTART, *(const DWORD *)&near_);
    (void)IDirect3DDevice9_SetRenderState(g_Dev9, D3DRS_FOGEND, *(const DWORD *)&far_);
    (void)IDirect3DDevice9_SetFVF(g_Dev9, D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_TEX1);
    (void)IDirect3DDevice9_SetTexture(g_Dev9, 0, (IDirect3DBaseTexture9 *)t);
    (void)IDirect3DDevice9_SetSamplerState(g_Dev9, 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    (void)IDirect3DDevice9_SetSamplerState(g_Dev9, 0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    return TRUE;
}

static BOOL Tell(const wchar_t *File, const wchar_t *Text)
{
    FILE *f = _wfopen(File, L"a");

    if (f) {
        fprintf(f, "%ls", Text);
        return fclose(f) == 0;
    }
    return FALSE;
}

static LRESULT CALLBACK Proc(HWND Wnd, UINT Msg, WPARAM W, LPARAM L)
{
    if (Msg == WM_DESTROY || (Msg == WM_KEYDOWN && W == VK_ESCAPE)) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(Wnd, Msg, W, L);
}

int WINAPI wWinMain(HINSTANCE Inst, HINSTANCE Prev, LPWSTR Line, int Show)
{
    const wchar_t *file = wcsstr(Line, L"/test ");
    wchar_t        t[320];
    double         limit = 0, freq, now, last = 0, start;
    LARGE_INTEGER  q;
    WNDCLASSW      wc;
    RECT           r;
    HWND           w;
    MSG            m;
    int            n = 0, total = 0, side;
    HRESULT        hr = S_OK;

    (void)Prev;
    if (file) {
        wchar_t *end;

        limit = (double)wcstol(file + 6, &end, 10);
        file = *end == L' ' ? end + 1 : L"";
    }
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = Proc;
    wc.hInstance = Inst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = L"T550Cube";
    RegisterClassW(&wc);
    side = min(GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)) * 3 / 4;
    g_W = g_H = (UINT)side;
    r.left = r.top = 0;
    r.right = r.bottom = side;
    AdjustWindowRect(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
    w = CreateWindowW(L"T550Cube", limit > 0 ? L"3D test for the T550 report: closes by itself" : L"T550 3D test", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, Inst, NULL);
    ShowWindow(w, Show ? Show : SW_SHOWNORMAL);
    Shape();
    if (wcsstr(Line, L"/9") ? !Old(w) : !Device(w) || !Things()) {
        if (limit > 0) {
            (void)Tell(file, L"Direct3D does not start\n");
        } else {
            MessageBoxW(w, L"Direct3D does not start.", L"T550 3D test", MB_ICONERROR);
        }
        return 1;
    }
    QueryPerformanceFrequency(&q);
    freq = (double)q.QuadPart;
    QueryPerformanceCounter(&q);
    start = last = (double)q.QuadPart / freq;
    for (;;) {
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) {
                return limit > 0 ? 4 : 0;       /* a test that somebody has closed */
            }
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        QueryPerformanceCounter(&q);
        now = (double)q.QuadPart / freq;
        hr = Picture(now - start);
        n++;
        total++;
        if (FAILED(hr) || (limit > 0 && now - start > limit)) {
            break;
        }
        if (now - last >= 1.0) {
            swprintf(t, ARRAYSIZE(t), L"%.1f pictures/s - %ls (" KIND L")", (double)n / (now - last), g_Who);
            if (limit == 0) {
                SetWindowTextW(w, t);
            }
            n = 0;
            last = now;
        }
        if (hr == DXGI_STATUS_OCCLUDED) {
            Sleep(100);
        }
    }
    if (limit > 0) {
        swprintf(t, ARRAYSIZE(t), L"%.1f pictures/s, %ls, last result %08lx\n", (double)total / max(now - start, 0.001), g_Who, (unsigned long)hr);
        if (!Tell(file, t)) {
            return 2;
        }
    } else if (FAILED(hr)) {
        swprintf(t, ARRAYSIZE(t), L"The graphics driver has stopped (0x%08lx).", (unsigned long)hr);
        MessageBoxW(w, t, L"T550 3D test", MB_ICONERROR);
    }
    return 0;
}

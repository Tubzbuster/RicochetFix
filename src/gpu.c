/* RicochetFix - GPU renderer (Direct3D 11).
 *
 * Each frame:
 *   1. upload the captured 800x600 frame into a texture
 *   2. draw the ambient border bars (bilinear-scaled, seam kept dark)
 *   3. upscale the picture with the chosen filter:
 *        fsr     AMD FSR 1.0: EASU into an intermediate, then RCAS sharpening
 *        smooth  Catmull-Rom bicubic        sharp   sharp-bilinear
 *        integer nearest neighbour          stretch Catmull-Rom, full window
 *   4. with Resolution= set, all of this renders into a canvas of exactly
 *      that size, which is then fitted to the window (mipmapped, so a canvas
 *      bigger than the screen is downsampled cleanly - supersampling)
 *   5. present, waiting for vsync if VSync=1
 *
 * Direct3D and the HLSL compiler are loaded at runtime (the compiler ships
 * with Windows 10/11 as d3dcompiler_47.dll). If anything is missing or fails,
 * RF_GpuPresent returns 0 and present.c switches to the GDI renderer.
 *
 * Resources are created once and only recreated when a size changes; a lost
 * GPU (driver update, TDR) is handled by rebuilding everything, and after
 * repeated failures the GPU renderer gives up and GDI takes over.
 */
#define COBJMACROS
#include "rf.h"
#include <initguid.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <math.h>
#include <stdio.h>
#include "shaders_gen.h"

typedef HRESULT (WINAPI *CreateDeviceFn)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
                                         const D3D_FEATURE_LEVEL *, UINT, UINT,
                                         ID3D11Device **, D3D_FEATURE_LEVEL *,
                                         ID3D11DeviceContext **);
typedef HRESULT (WINAPI *CompileFn)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *,
                                    ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT,
                                    ID3DBlob **, ID3DBlob **);

enum { PS_BILINEAR, PS_NEAREST, PS_SHARP, PS_CATMULL, PS_EASU, PS_RCAS, PS_COUNT };
static const char *const g_psNames[PS_COUNT] = {
    "PS_Bilinear", "PS_Nearest", "PS_SharpBilinear", "PS_CatmullRom", "PS_Easu", "PS_Rcas"
};

enum { TEX_DYNAMIC, TEX_TARGET, TEX_TARGET_MIPS };

typedef struct {
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
    ID3D11RenderTargetView *rtv;
    int w, h, kind;
} Tex;

typedef struct {
    float src[4], dst[4], origin[4];
} Params;

static struct {
    HMODULE d3d11, compiler;
    CompileFn compile;
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    IDXGISwapChain *sc;
    ID3D11RenderTargetView *bbRtv;
    HWND hwnd;
    int scW, scH;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps[PS_COUNT];
    ID3D11SamplerState *linear, *point;
    ID3D11RasterizerState *rast;
    ID3D11Buffer *cb;
    Tex frame, easu, canvas, bars[4];
    DWORD barVersion[4];
    int failures;            /* consecutive lost-device rebuilds */
    int unavailable;         /* gave up: GDI from now on */
    char desc[192];
} G;

#define RELEASE(p) do { if (p) { IUnknown_Release((IUnknown *)(p)); (p) = NULL; } } while (0)

/* ---- resources --------------------------------------------------------- */

static void FreeTex(Tex *t)
{
    RELEASE(t->rtv);
    RELEASE(t->srv);
    RELEASE(t->tex);
    t->w = t->h = 0;
}

/* (Re)create a texture of exactly w x h. Returns 1 ok, 2 recreated, 0 failed. */
static int EnsureTex(Tex *t, int w, int h, int kind)
{
    D3D11_TEXTURE2D_DESC d;

    if (t->tex && t->w == w && t->h == h && t->kind == kind)
        return 1;
    FreeTex(t);
    if (w <= 0 || h <= 0)
        return 0;
    ZeroMemory(&d, sizeof(d));
    d.Width = w;
    d.Height = h;
    d.MipLevels = kind == TEX_TARGET_MIPS ? 0 : 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    if (kind == TEX_DYNAMIC) {
        d.Usage = D3D11_USAGE_DYNAMIC;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    } else {
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (kind == TEX_TARGET_MIPS)
            d.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    }
    if (FAILED(ID3D11Device_CreateTexture2D(G.dev, &d, NULL, &t->tex)) ||
        FAILED(ID3D11Device_CreateShaderResourceView(G.dev, (ID3D11Resource *)t->tex, NULL, &t->srv)) ||
        (kind != TEX_DYNAMIC &&
         FAILED(ID3D11Device_CreateRenderTargetView(G.dev, (ID3D11Resource *)t->tex, NULL, &t->rtv)))) {
        FreeTex(t);
        return 0;
    }
    t->w = w;
    t->h = h;
    t->kind = kind;
    return 2;
}

/* Copy w x h pixels (pitch in pixels) into a dynamic texture. */
static int Upload(Tex *t, const DWORD *px, int w, int h, int pitch)
{
    D3D11_MAPPED_SUBRESOURCE m;
    int y;

    if (FAILED(ID3D11DeviceContext_Map(G.ctx, (ID3D11Resource *)t->tex, 0,
                                       D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return 0;
    for (y = 0; y < h; y++)
        CopyMemory((BYTE *)m.pData + (size_t)y * m.RowPitch, px + (size_t)y * pitch, (size_t)w * 4);
    ID3D11DeviceContext_Unmap(G.ctx, (ID3D11Resource *)t->tex, 0);
    return 1;
}

static void ReleaseDevice(void)
{
    int i;

    if (G.ctx) {
        ID3D11DeviceContext_ClearState(G.ctx);
        ID3D11DeviceContext_Flush(G.ctx);
    }
    FreeTex(&G.frame);
    FreeTex(&G.easu);
    FreeTex(&G.canvas);
    for (i = 0; i < 4; i++) {
        FreeTex(&G.bars[i]);
        G.barVersion[i] = 0;
    }
    for (i = 0; i < PS_COUNT; i++)
        RELEASE(G.ps[i]);
    RELEASE(G.vs);
    RELEASE(G.linear);
    RELEASE(G.point);
    RELEASE(G.rast);
    RELEASE(G.cb);
    RELEASE(G.bbRtv);
    RELEASE(G.sc);
    RELEASE(G.ctx);
    RELEASE(G.dev);
    G.hwnd = NULL;
    G.scW = G.scH = 0;
}

void RF_GpuShutdown(void)
{
    ReleaseDevice();
}

const char *RF_GpuDescription(void)
{
    return G.desc;
}

/* ---- set-up ------------------------------------------------------------ */

static ID3DBlob *Compile(const char *entry, const char *profile)
{
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = G.compile(g_shaderSource, sizeof(g_shaderSource) - 1, "rf.hlsl", NULL, NULL,
                           entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr) || !code) {
        RF_Log("GPU: shader %s failed to compile (%08lx): %s", entry, (unsigned long)hr,
               err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "");
        RELEASE(code);
    }
    RELEASE(err);
    return code;
}

static int LoadLibraries(void)
{
    static const char *const compilers[] = {
        "d3dcompiler_47.dll", "d3dcompiler_46.dll", "d3dcompiler_45.dll", "d3dcompiler_43.dll"
    };
    int i;

    if (!G.d3d11)
        G.d3d11 = LoadLibraryA("d3d11.dll");
    for (i = 0; !G.compiler && i < 4; i++)
        G.compiler = LoadLibraryA(compilers[i]);
    G.compile = G.compiler ? (CompileFn)GetProcAddress(G.compiler, "D3DCompile") : NULL;
    if (!G.d3d11 || !G.compile) {
        RF_Log("GPU: %s not available", !G.d3d11 ? "Direct3D 11" : "the HLSL compiler (d3dcompiler_47.dll)");
        return 0;
    }
    return 1;
}

static int CreateSwapChain(HWND hwnd, IDXGIFactory *factory)
{
    /* flip model first (Windows 10: lowest latency, no tearing), then the
     * older models for Windows 7/8 */
    static const struct { int effect, buffers; const char *name; } models[] = {
        { 4 /* FLIP_DISCARD */, 2, "flip-discard" },
        { 3 /* FLIP_SEQUENTIAL */, 2, "flip-sequential" },
        { DXGI_SWAP_EFFECT_DISCARD, 1, "discard" },
    };
    DXGI_SWAP_CHAIN_DESC sd;
    int i;

    for (i = 0; i < 3; i++) {
        ZeroMemory(&sd, sizeof(sd));
        sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = models[i].buffers;
        sd.OutputWindow = hwnd;
        sd.Windowed = TRUE;
        sd.SwapEffect = (DXGI_SWAP_EFFECT)models[i].effect;
        if (SUCCEEDED(IDXGIFactory_CreateSwapChain(factory, (IUnknown *)G.dev, &sd, &G.sc))) {
            size_t n = strlen(G.desc);
            snprintf(G.desc + n, sizeof(G.desc) - n, ", %s swap chain", models[i].name);
            return 1;
        }
    }
    return 0;
}

static int Init(HWND hwnd)
{
    static const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
    };
    CreateDeviceFn create;
    D3D_FEATURE_LEVEL got;
    IDXGIDevice *dxgiDev = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIFactory *factory = NULL;
    DXGI_ADAPTER_DESC ad;
    D3D11_SAMPLER_DESC smp;
    D3D11_RASTERIZER_DESC rs;
    D3D11_BUFFER_DESC bd;
    ID3DBlob *code;
    char name[128] = "unknown GPU";
    int i, ok = 0;

    if (!LoadLibraries())
        return 0;
    create = (CreateDeviceFn)GetProcAddress(G.d3d11, "D3D11CreateDevice");
    if (!create ||
        FAILED(create(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                      levels, 3, D3D11_SDK_VERSION, &G.dev, &got, &G.ctx))) {
        RF_Log("GPU: no Direct3D 11 hardware device (feature level 10.0 or newer needed)");
        return 0;
    }

    if (SUCCEEDED(ID3D11Device_QueryInterface(G.dev, &IID_IDXGIDevice, (void **)&dxgiDev)) &&
        SUCCEEDED(IDXGIDevice_GetAdapter(dxgiDev, &adapter)) &&
        SUCCEEDED(IDXGIAdapter_GetParent(adapter, &IID_IDXGIFactory, (void **)&factory))) {
        if (SUCCEEDED(IDXGIAdapter_GetDesc(adapter, &ad)))
            WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, name, sizeof(name), NULL, NULL);
        snprintf(G.desc, sizeof(G.desc), "%s, feature level %d.%d", name,
                 (got >> 12) & 0xF, (got >> 8) & 0xF);
        if (CreateSwapChain(hwnd, factory)) {
            /* we handle Alt+Enter and window changes ourselves */
            IDXGIFactory_MakeWindowAssociation(factory, hwnd,
                                               DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
            ok = 1;
        } else {
            RF_Log("GPU: could not create a swap chain for the game window");
        }
    }
    RELEASE(factory);
    RELEASE(adapter);
    RELEASE(dxgiDev);
    if (!ok)
        return 0;

    code = Compile("VS_Main", "vs_4_0");
    if (!code || FAILED(ID3D11Device_CreateVertexShader(G.dev, ID3D10Blob_GetBufferPointer(code),
                                                       ID3D10Blob_GetBufferSize(code), NULL, &G.vs))) {
        RELEASE(code);
        return 0;
    }
    RELEASE(code);
    for (i = 0; i < PS_COUNT; i++) {
        code = Compile(g_psNames[i], "ps_4_0");
        if (!code || FAILED(ID3D11Device_CreatePixelShader(G.dev, ID3D10Blob_GetBufferPointer(code),
                                                          ID3D10Blob_GetBufferSize(code), NULL, &G.ps[i]))) {
            RELEASE(code);
            return 0;
        }
        RELEASE(code);
    }

    ZeroMemory(&smp, sizeof(smp));
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smp.MaxLOD = D3D11_FLOAT32_MAX;
    smp.ComparisonFunc = D3D11_COMPARISON_NEVER;
    if (FAILED(ID3D11Device_CreateSamplerState(G.dev, &smp, &G.linear)))
        return 0;
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    if (FAILED(ID3D11Device_CreateSamplerState(G.dev, &smp, &G.point)))
        return 0;

    ZeroMemory(&rs, sizeof(rs));
    rs.FillMode = D3D11_FILL_SOLID;
    rs.CullMode = D3D11_CULL_NONE;
    rs.DepthClipEnable = TRUE;
    rs.ScissorEnable = TRUE;
    if (FAILED(ID3D11Device_CreateRasterizerState(G.dev, &rs, &G.rast)))
        return 0;

    ZeroMemory(&bd, sizeof(bd));
    bd.ByteWidth = sizeof(Params);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(G.dev, &bd, NULL, &G.cb)))
        return 0;

    G.hwnd = hwnd;
    return 1;
}

/* Match the swap chain to the window's client area. */
static int ResizeIfNeeded(int w, int h)
{
    ID3D11Texture2D *bb = NULL;
    HRESULT hr;

    DXGI_SWAP_CHAIN_DESC sd;

    if (G.bbRtv && G.scW == w && G.scH == h)
        return 1;
    RELEASE(G.bbRtv);
    ID3D11DeviceContext_OMSetRenderTargets(G.ctx, 0, NULL, NULL);
    /* the swap chain took the window's size when it was made, which may not
     * be the size now */
    if (FAILED(IDXGISwapChain_GetDesc(G.sc, &sd)) ||
        (int)sd.BufferDesc.Width != w || (int)sd.BufferDesc.Height != h) {
        hr = IDXGISwapChain_ResizeBuffers(G.sc, 0, w, h, DXGI_FORMAT_UNKNOWN, 0);
        if (FAILED(hr))
            return 0;
    }
    if (FAILED(IDXGISwapChain_GetBuffer(G.sc, 0, &IID_ID3D11Texture2D, (void **)&bb)))
        return 0;
    hr = ID3D11Device_CreateRenderTargetView(G.dev, (ID3D11Resource *)bb, NULL, &G.bbRtv);
    RELEASE(bb);
    if (FAILED(hr))
        return 0;
    G.scW = w;
    G.scH = h;
    return 1;
}

/* ---- drawing ----------------------------------------------------------- */

/* One full-viewport pass: read srv (srcW x srcH), write rtv inside vp. */
static void Pass(ID3D11RenderTargetView *rtv, const RECT *vp, const RECT *scissor,
                 ID3D11ShaderResourceView *srv, int srcW, int srcH, int ps, float sharp)
{
    D3D11_MAPPED_SUBRESOURCE m;
    D3D11_VIEWPORT v;
    ID3D11ShaderResourceView *none = NULL;
    D3D11_RECT sr;
    Params p;
    int w = vp->right - vp->left, h = vp->bottom - vp->top;

    if (w <= 0 || h <= 0 || srcW <= 0 || srcH <= 0)
        return;
    p.src[0] = (float)srcW; p.src[1] = (float)srcH; p.src[2] = 1.0f / srcW; p.src[3] = 1.0f / srcH;
    p.dst[0] = (float)w;    p.dst[1] = (float)h;    p.dst[2] = 1.0f / w;    p.dst[3] = 1.0f / h;
    p.origin[0] = (float)vp->left;
    p.origin[1] = (float)vp->top;
    p.origin[2] = sharp;
    p.origin[3] = 0.0f;
    if (FAILED(ID3D11DeviceContext_Map(G.ctx, (ID3D11Resource *)G.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return;
    CopyMemory(m.pData, &p, sizeof(p));
    ID3D11DeviceContext_Unmap(G.ctx, (ID3D11Resource *)G.cb, 0);

    v.TopLeftX = (float)vp->left;
    v.TopLeftY = (float)vp->top;
    v.Width = (float)w;
    v.Height = (float)h;
    v.MinDepth = 0.0f;
    v.MaxDepth = 1.0f;
    sr.left = scissor->left;
    sr.top = scissor->top;
    sr.right = scissor->right;
    sr.bottom = scissor->bottom;

    ID3D11DeviceContext_OMSetRenderTargets(G.ctx, 1, &rtv, NULL);
    ID3D11DeviceContext_RSSetViewports(G.ctx, 1, &v);
    ID3D11DeviceContext_RSSetScissorRects(G.ctx, 1, &sr);
    ID3D11DeviceContext_PSSetShader(G.ctx, G.ps[ps], NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(G.ctx, 0, 1, &srv);
    ID3D11DeviceContext_Draw(G.ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(G.ctx, 0, 1, &none);
}

static void Clear(ID3D11RenderTargetView *rtv)
{
    static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    ID3D11DeviceContext_ClearRenderTargetView(G.ctx, rtv, black);
}

static float RcasSharpness(void)
{
    /* Sharpness 0 = off, 50 = 1 stop below maximum, 100 = maximum */
    if (g_cfg.sharpness <= 0)
        return 0.0f;
    return (float)pow(2.0, -(100 - g_cfg.sharpness) / 50.0);
}

/* The 4:3 picture: frame -> rtv at L->view, with the configured filter. */
static void DrawPicture(ID3D11RenderTargetView *rtv, const RFLayout *L, int fw, int fh)
{
    const RECT *v = &L->view;
    int vw = v->right - v->left, vh = v->bottom - v->top;
    int ps = PS_CATMULL;

    switch (g_cfg.scaling) {
    case SCALE_SHARP:   ps = PS_SHARP;   break;
    case SCALE_INTEGER: ps = PS_NEAREST; break;
    case SCALE_FSR:
        /* FSR only makes sense when enlarging */
        if (vw > fw && vh > fh && EnsureTex(&G.easu, vw, vh, TEX_TARGET)) {
            RECT full;
            SetRect(&full, 0, 0, vw, vh);
            Pass(G.easu.rtv, &full, &full, G.frame.srv, fw, fh, PS_EASU, 0.0f);
            Pass(rtv, v, v, G.easu.srv, vw, vh, PS_RCAS, RcasSharpness());
            return;
        }
        break;
    }
    if (vw == fw && vh == fh)
        ps = PS_NEAREST;                          /* 1:1, nothing to filter */
    Pass(rtv, v, v, G.frame.srv, fw, fh, ps, 0.0f);
}

int RF_GpuPresent(HWND hwnd, const DWORD *frame, int fw, int fh, int pitch,
                  const RFLayout *L, int vsync)
{
    ID3D11RenderTargetView *target;
    const RFBar *bars;
    int nbars, i, useCanvas;
    HRESULT hr;

    if (G.unavailable)
        return 0;
    if (G.dev && G.hwnd != hwnd)
        ReleaseDevice();                          /* the game made a new window */
    if (!G.dev && !Init(hwnd)) {
        ReleaseDevice();
        G.unavailable = 1;
        return 0;
    }
    if (!ResizeIfNeeded(L->clientW, L->clientH) ||
        !EnsureTex(&G.frame, fw, fh, TEX_DYNAMIC) || !Upload(&G.frame, frame, fw, fh, pitch))
        goto lost;

    /* the ambient bars: re-upload only the ones whose image changed */
    nbars = RF_BorderBars(&bars);
    for (i = 0; i < nbars && i < 4; i++) {
        int r = EnsureTex(&G.bars[i], bars[i].w, bars[i].h, TEX_DYNAMIC);
        if (!r)
            goto lost;
        if (r == 2 || G.barVersion[i] != bars[i].version) {
            if (!Upload(&G.bars[i], bars[i].pixels, bars[i].w, bars[i].h, bars[i].w))
                goto lost;
            G.barVersion[i] = bars[i].version;
        }
    }

    /* render straight to the window, or into the Resolution= canvas */
    useCanvas = L->canvasW != L->clientW || L->canvasH != L->clientH;
    if (useCanvas) {
        if (!EnsureTex(&G.canvas, L->canvasW, L->canvasH, TEX_TARGET_MIPS))
            goto lost;
        target = G.canvas.rtv;
    } else {
        FreeTex(&G.canvas);
        target = G.bbRtv;
    }

    ID3D11DeviceContext_IASetPrimitiveTopology(G.ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_IASetInputLayout(G.ctx, NULL);
    ID3D11DeviceContext_VSSetShader(G.ctx, G.vs, NULL, 0);
    ID3D11DeviceContext_RSSetState(G.ctx, G.rast);
    ID3D11DeviceContext_PSSetConstantBuffers(G.ctx, 0, 1, &G.cb);
    {
        ID3D11SamplerState *s[2] = { G.linear, G.point };
        ID3D11DeviceContext_PSSetSamplers(G.ctx, 0, 2, s);
    }

    Clear(target);
    for (i = 0; i < nbars && i < 4; i++)
        Pass(target, &bars[i].dst, &bars[i].inner, G.bars[i].srv, bars[i].w, bars[i].h,
             PS_BILINEAR, 0.0f);
    DrawPicture(target, L, fw, fh);

    if (useCanvas) {
        /* fit the canvas to the window; mipmaps make downsampling clean */
        ID3D11DeviceContext_GenerateMips(G.ctx, G.canvas.srv);
        Clear(G.bbRtv);
        Pass(G.bbRtv, &L->canvasRect, &L->canvasRect, G.canvas.srv, L->canvasW, L->canvasH,
             PS_BILINEAR, 0.0f);
    }

    hr = IDXGISwapChain_Present(G.sc, vsync ? 1 : 0, 0);
    if (FAILED(hr))
        goto lost;
    G.failures = 0;
    return 1;

lost:
    /* lost GPU (driver reset, TDR) or a resource we couldn't make: rebuild
     * from scratch next frame, and give up after repeated failures */
    if (G.dev) {
        HRESULT why = ID3D11Device_GetDeviceRemovedReason(G.dev);
        RF_Log("GPU: device problem (%08lx) - rebuilding", (unsigned long)why);
    }
    ReleaseDevice();
    if (++G.failures > 3) {
        RF_Log("GPU: too many failures - switching to GDI");
        G.unavailable = 1;
        return 0;
    }
    return 1;
}
